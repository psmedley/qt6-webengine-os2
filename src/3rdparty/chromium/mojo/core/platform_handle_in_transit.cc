// Copyright 2018 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "mojo/core/platform_handle_in_transit.h"

#include <utility>

#include "base/debug/alias.h"
#include "base/logging.h"
#include "base/process/process_handle.h"
#include "build/build_config.h"

#if BUILDFLAG(IS_WIN)
#include <windows.h>

#include <ntstatus.h>

#include "base/win/nt_status.h"
#include "base/win/scoped_handle.h"
#include "base/win/win_util.h"
#include "mojo/public/cpp/platform/platform_handle_security_util_win.h"
#endif

#if defined(OS_OS2)
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <unistd.h>

#include "base/notreached.h"
#include "base/os2/os2_toolkit.h"
#include "base/os2/scoped_shmem_handle.h"
#include "base/posix/eintr_wrapper.h"

// kLIBC internals (__libc_FH, F_SOCKET), the same way LIBCx uses them.
#include <InnoTekLIBC/tcpip.h>
#endif

namespace mojo {
namespace core {

namespace {

#if BUILDFLAG(IS_WIN)
HANDLE TransferHandle(HANDLE handle,
                      base::ProcessHandle from_process,
                      base::ProcessHandle to_process,
                      PlatformHandleInTransit::TransferTargetTrustLevel trust) {
  if (trust == PlatformHandleInTransit::kUntrustedTarget) {
    MaybeCheckIfHandleIsUnsafe(handle);
  }

  // Duplicating INVALID_HANDLE_VALUE passes a process handle. If you intend to
  // do this, you must open a valid process handle, not pass the result of
  // GetCurrentProcess() or GetCurrentThread(). e.g. https://crbug.com/243339.
  CHECK(!base::win::IsPseudoHandle(handle));

  HANDLE out_handle;
  BOOL result =
      ::DuplicateHandle(from_process, handle, to_process, &out_handle, 0, FALSE,
                        DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE);
  if (result) {
    return out_handle;
  }

  const DWORD error = ::GetLastError();

  // ERROR_ACCESS_DENIED may indicate that the remote process (which could be
  // either the source or destination process here) is already terminated or has
  // begun termination and therefore no longer has a handle table. We don't want
  // these cases to crash because we know they happen in practice and are
  // largely unavoidable.
  if (error == ERROR_ACCESS_DENIED &&
      base::win::GetLastNtStatus() == STATUS_PROCESS_IS_TERMINATING) {
    DVLOG(1) << "DuplicateHandle from " << from_process << " to " << to_process
             << " for handle " << handle
             << " failed due to process termination";
    return INVALID_HANDLE_VALUE;
  }

  base::debug::Alias(&handle);
  base::debug::Alias(&from_process);
  base::debug::Alias(&to_process);
  base::debug::Alias(&error);
  PLOG(FATAL) << "DuplicateHandle failed from " << from_process << " to "
              << to_process << " for handle " << handle;
  return INVALID_HANDLE_VALUE;
}

void CloseHandleInProcess(HANDLE handle, const base::Process& process) {
  DCHECK_NE(handle, INVALID_HANDLE_VALUE);
  DCHECK(process.IsValid());

  // The handle lives in |process|, so we close it there using a special
  // incantation of |DuplicateHandle()|.
  //
  // See https://msdn.microsoft.com/en-us/library/windows/desktop/ms724251 for
  // this usage of |DuplicateHandle()|, particularly where it says "to close a
  // handle from the source process...". Note that although the documentation
  // says that the target *handle* address must be NULL, it seems that the
  // target process handle being NULL is what really matters here.
  BOOL result = ::DuplicateHandle(process.Handle(), handle, nullptr, &handle, 0,
                                  FALSE, DUPLICATE_CLOSE_SOURCE);
  if (!result) {
    DPLOG(ERROR) << "DuplicateHandle failed";
  }
}
#endif

}  // namespace

PlatformHandleInTransit::PlatformHandleInTransit() = default;

PlatformHandleInTransit::PlatformHandleInTransit(PlatformHandle handle)
    : handle_(std::move(handle)) {}

PlatformHandleInTransit::PlatformHandleInTransit(
    PlatformHandleInTransit&& other) {
  *this = std::move(other);
}

PlatformHandleInTransit::~PlatformHandleInTransit() {
#if BUILDFLAG(IS_WIN)
  if (!owning_process_.IsValid()) {
    DCHECK_EQ(remote_handle_, INVALID_HANDLE_VALUE);
    return;
  }

  CloseHandleInProcess(remote_handle_, owning_process_);
#endif
}

PlatformHandleInTransit& PlatformHandleInTransit::operator=(
    PlatformHandleInTransit&& other) {
#if BUILDFLAG(IS_WIN)
  if (owning_process_.IsValid()) {
    DCHECK_NE(remote_handle_, INVALID_HANDLE_VALUE);
    CloseHandleInProcess(remote_handle_, owning_process_);
  }

  remote_handle_ = INVALID_HANDLE_VALUE;
  std::swap(remote_handle_, other.remote_handle_);
#endif
  handle_ = std::move(other.handle_);
  owning_process_ = std::move(other.owning_process_);
#if defined(OS_OS2)
  os2_sent_by_path_ = other.os2_sent_by_path_;
  other.os2_sent_by_path_ = false;
#endif
  return *this;
}

PlatformHandle PlatformHandleInTransit::TakeHandle() {
  DCHECK(!owning_process_.IsValid());
  return std::move(handle_);
}

void PlatformHandleInTransit::CompleteTransit() {
#if BUILDFLAG(IS_WIN)
  remote_handle_ = INVALID_HANDLE_VALUE;
#endif
  handle_.release();
  owning_process_ = base::Process();
}

bool PlatformHandleInTransit::TransferToProcess(
    base::Process target_process,
    TransferTargetTrustLevel trust) {
  DCHECK(target_process.IsValid());
  DCHECK(!owning_process_.IsValid());
  DCHECK(handle_.is_valid());
#if BUILDFLAG(IS_WIN)
  remote_handle_ =
      TransferHandle(handle_.ReleaseHandle(), base::GetCurrentProcessHandle(),
                     target_process.Handle(), trust);
  if (remote_handle_ == INVALID_HANDLE_VALUE)
    return false;
#endif
  owning_process_ = std::move(target_process);
  return true;
}

#if BUILDFLAG(IS_WIN)
// static
bool PlatformHandleInTransit::IsPseudoHandle(HANDLE handle) {
  return base::win::IsPseudoHandle(handle);
}

// static
PlatformHandle PlatformHandleInTransit::TakeIncomingRemoteHandle(
    HANDLE handle,
    base::ProcessHandle owning_process) {
  return PlatformHandle(base::win::ScopedHandle(
      TransferHandle(handle, owning_process, base::GetCurrentProcessHandle(),
                     kTrustedTarget)));
}
#endif

#if defined(OS_OS2)
namespace {

// Contents of the SHMEM block used to send a regular file by path.
struct OS2FileByPath {
  static constexpr uint32_t kMagic = 0x46503253;  // 'S2PF'
  uint32_t magic;
  int32_t open_flags;
  int64_t offset;
  char path[PATH_MAX];
};

bool IsSocket(int fd) {
  __LIBC_PFH pFH = __libc_FH(fd);
  return pFH && (pFH->fFlags & __LIBC_FH_TYPEMASK) == F_SOCKET;
}

// Creates a SHMEM block describing |fd|. Returns SHMEM_INVALID on failure.
SHMEM CreateFileByPathBlock(int fd) {
  SHMEM shm = shmem_create(sizeof(OS2FileByPath), 0);
  if (shm == SHMEM_INVALID) {
    DPLOG(ERROR) << "shmem_create";
    return SHMEM_INVALID;
  }
  auto* info = static_cast<OS2FileByPath*>(
      shmem_map(shm, 0, sizeof(OS2FileByPath)));
  if (!info) {
    DPLOG(ERROR) << "shmem_map";
    shmem_close(shm);
    return SHMEM_INVALID;
  }
  memset(info, 0, sizeof(*info));
  info->magic = OS2FileByPath::kMagic;

  __LIBC_PFH pFH = __libc_FH(fd);
  if (pFH && pFH->pszNativePath &&
      strlen(pFH->pszNativePath) < sizeof(info->path)) {
    strcpy(info->path, pFH->pszNativePath);
    int fl = fcntl(fd, F_GETFL);
    info->open_flags = fl == -1 ? O_RDONLY : (fl & (O_ACCMODE | O_APPEND));
    off_t pos = lseek(fd, 0, SEEK_CUR);
    info->offset = pos < 0 ? 0 : pos;
  } else {
    // E.g. an anonymous pipe: there is no way to give it to another process.
    // The receiver will get an invalid handle.
    LOG(ERROR) << "Cannot send fd " << fd
               << " to another process: not a socket and no path";
  }

  shmem_unmap(info);
  return shm;
}

// Reopens the file described by the SHMEM block |shm| and closes |shm|.
PlatformHandle OpenFileByPathBlock(SHMEM shm) {
  base::os2::ScopedShmemHandle scoped_shm(shm);
  auto* info = static_cast<const OS2FileByPath*>(
      shmem_map(shm, 0, sizeof(OS2FileByPath)));
  if (!info) {
    DPLOG(ERROR) << "shmem_map";
    return PlatformHandle();
  }

  PlatformHandle result;
  if (info->magic == OS2FileByPath::kMagic && info->path[0]) {
    int fd = HANDLE_EINTR(open(info->path, info->open_flags | O_BINARY));
    if (fd < 0) {
      PLOG(ERROR) << "Cannot reopen file passed by path: " << info->path;
    } else {
      if (info->offset > 0)
        lseek(fd, static_cast<off_t>(info->offset), SEEK_SET);
      result = PlatformHandle(base::ScopedFD(fd));
    }
  }

  shmem_unmap(const_cast<OS2FileByPath*>(info));
  return result;
}

}  // namespace

// static
PlatformHandle PlatformHandleInTransit::CreateFromLIBCxHandle(
    const LIBCX_HANDLE &handle)
{
  switch(handle.type) {
    case LIBCX_HANDLE_SHMEM:
      if (handle.flags & kOS2FileByPathFlag)
        return OpenFileByPathBlock(handle.value);
      return PlatformHandle(base::os2::ScopedShmemHandle(handle.value));
    case LIBCX_HANDLE_FD:
      return PlatformHandle(base::ScopedFD(handle.value));
    default:
      NOTREACHED();
      return PlatformHandle();
  }
}

// static
void PlatformHandleInTransit::ReleaseSentLIBCxHandle(
    const LIBCX_HANDLE &handle) {
  // The receiver got its own access to the block with shmem_give(); drop ours.
  if (handle.type == LIBCX_HANDLE_SHMEM && (handle.flags & kOS2FileByPathFlag))
    shmem_close(handle.value);
}

void PlatformHandleInTransit::to_libcx_handle(LIBCX_HANDLE &handle)
{
  os2_sent_by_path_ = false;
  switch(handle_.type()) {
    case PlatformHandle::Type::kShmemHandle:
      handle.type = LIBCX_HANDLE_SHMEM;
      handle.value = handle_.GetShmemHandle().get();
      break;
    case PlatformHandle::Type::kFd: {
      int fd = handle_.GetFD().get();
      if (!IsSocket(fd)) {
        SHMEM shm = CreateFileByPathBlock(fd);
        if (shm != SHMEM_INVALID) {
          handle.type = LIBCX_HANDLE_SHMEM;
          handle.flags = kOS2FileByPathFlag;
          handle.value = shm;
          os2_sent_by_path_ = true;
          break;
        }
      }
      handle.type = LIBCX_HANDLE_FD;
      handle.value = fd;
      break;
    }
    default:
      NOTREACHED();
  }
}

#endif

}  // namespace core
}  // namespace mojo
