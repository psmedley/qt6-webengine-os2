// Copyright 2020 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#define INCL_BASE
#define INCL_EXAPIS
#include <os2.h>
#include <sys/mman.h>
#include <cstdlib>

#include "src/base/macros.h"
#include "src/base/platform/platform-posix-time.h"
#include "src/base/platform/platform-posix.h"
#include "src/base/platform/platform.h"

namespace v8 {
namespace base {

// Optional diagnostics hook (set by the embedder, e.g. gin, while Qt
// WebEngine's OS/2 memory logger runs): called with 0 = allocated,
// 1 = freed, 2 = decommitted, 3 = recommitted.
V8_BASE_EXPORT void (*g_os2_page_op_hook)(int op, void* address,
                                          size_t length) = nullptr;

namespace {

void NotePageOp(int op, void* address, size_t length) {
  if (auto* hook = g_os2_page_op_hook) {
    hook(op, address, length);
  }
}

ULONG GetOS2FlagsFromMemoryPermission(OS::MemoryPermission access) {
  switch (access) {
    case OS::MemoryPermission::kNoAccess:
    case OS::MemoryPermission::kNoAccessWillJitLater:
      return 0;  // no permissions
    case OS::MemoryPermission::kRead:
      return PAG_READ;
    case OS::MemoryPermission::kReadWrite:
      return PAG_READ | PAG_WRITE;
    case OS::MemoryPermission::kReadWriteExecute:
      return PAG_READ | PAG_WRITE | PAG_EXECUTE;
    case OS::MemoryPermission::kReadExecute:
      return PAG_READ | PAG_EXECUTE;
  }
  UNREACHABLE();
}

int GetProtectionFromMemoryPermissionPosix(OS::MemoryPermission access) {
  switch (access) {
    case OS::MemoryPermission::kNoAccess:
    case OS::MemoryPermission::kNoAccessWillJitLater:
      return PROT_NONE;
    case OS::MemoryPermission::kRead:
      return PROT_READ;
    case OS::MemoryPermission::kReadWrite:
      return PROT_READ | PROT_WRITE;
    case OS::MemoryPermission::kReadWriteExecute:
      return PROT_READ | PROT_WRITE | PROT_EXEC;
    case OS::MemoryPermission::kReadExecute:
      return PROT_READ | PROT_EXEC;
  }
  UNREACHABLE();
}

}  // namespace

TimezoneCache* OS::CreateTimezoneCache() {
  return new PosixDefaultTimezoneCache();
}

namespace {
void* AllocateImpl(void* address, size_t size, size_t alignment,
                   OS::MemoryPermission access, size_t page_size);
}  // namespace

// static
void* OS::Allocate(void* address, size_t size, size_t alignment,
                   OS::MemoryPermission access) {
  // OS::AllocatePageSize() is private, so pass it to the helper.
  void* result =
      AllocateImpl(address, size, alignment, access, OS::AllocatePageSize());
  if (result) {
    NotePageOp(0, result, size);
  }
  return result;
}

namespace {
// Header stored in the page just below an aligned block that does not start
// at its reservation's base (see AllocateImpl()), so OS::Free() can free the
// whole reservation.
struct AlignedBlockHeader {
  uint32_t magic;
  void* base;
};
constexpr uint32_t kAlignedBlockMagic = 0x38563241;  // "A2V8"
constexpr size_t kHeaderPageSize = 4096;

void* AllocateImpl(void* address, size_t size, size_t alignment,
                   OS::MemoryPermission access, size_t page_size) {
  DCHECK_EQ(0, size % page_size);
  DCHECK_EQ(0, alignment % page_size);
  // |address| is only a hint and is ignored: OS/2 cannot allocate at a given
  // address, and kLIBC's DosAllocMemEx(OBJ_LOCATION) emulates it by
  // reserving 1 MB blocks one after another until it reaches the address
  // (up to 3000 DosAllocMem calls, each slower the more fragmented the
  // arena is).
  USE(address);

  const ULONG perm = GetOS2FlagsFromMemoryPermission(access);
  // OS/2 requires at least one permission bit.
  const ULONG reserve_flags = perm ? perm : PAG_READ;

  // Try a plain allocation first; it is often suitably aligned.
  void* base = nullptr;
  ULONG flags = reserve_flags | (perm ? PAG_COMMIT : 0);
  APIRET arc = DosAllocMemEx(&base, size, flags | OBJ_ANY);
  if (arc != NO_ERROR) arc = DosAllocMemEx(&base, size, flags);  // Low mem.
  if (arc != NO_ERROR) return nullptr;  // Can't allocate, we're OOM.
  if (reinterpret_cast<uintptr_t>(base) % alignment == 0) return base;
  CHECK_EQ(NO_ERROR, DosFreeMemEx(base));

  // Reserve enough for an aligned block, uncommitted, and use its aligned
  // part. The slack stays reserved until the block is freed.
  const size_t padded_size = size + alignment - kHeaderPageSize;
  arc = DosAllocMemEx(&base, padded_size, reserve_flags | OBJ_ANY);
  if (arc != NO_ERROR) arc = DosAllocMemEx(&base, padded_size, reserve_flags);
  if (arc != NO_ERROR) return nullptr;
  const uintptr_t base_address = reinterpret_cast<uintptr_t>(base);
  const uintptr_t user = RoundUp(base_address, alignment);
  if (user != base_address) {
    // DosAllocMem() returns 64 KB aligned addresses, so there is at least
    // one page of slack below |user|.
    CHECK_GE(user - base_address, kHeaderPageSize);
    void* header_page = reinterpret_cast<void*>(user - kHeaderPageSize);
    CHECK_EQ(NO_ERROR, DosSetMem(header_page, kHeaderPageSize,
                                 PAG_COMMIT | PAG_READ | PAG_WRITE));
    auto* header = static_cast<AlignedBlockHeader*>(header_page);
    header->magic = kAlignedBlockMagic;
    header->base = base;
    DosSetMem(header_page, kHeaderPageSize, PAG_READ);
  }
  if (perm) {
    arc = DosSetMem(reinterpret_cast<void*>(user), size, PAG_COMMIT | perm);
    if (arc != NO_ERROR) {
      DosFreeMemEx(base);
      return nullptr;
    }
  }
  return reinterpret_cast<void*>(user);
}

// The reservation that |address| (returned by AllocateImpl()) belongs to.
void* ReservationBase(void* address) {
  ULONG size = kHeaderPageSize;
  ULONG flags = 0;
  if (DosQueryMem(address, &size, &flags) != NO_ERROR || (flags & PAG_BASE)) {
    return address;
  }
  void* header_page = static_cast<char*>(address) - kHeaderPageSize;
  size = kHeaderPageSize;
  CHECK(DosQueryMem(header_page, &size, &flags) == NO_ERROR &&
        (flags & PAG_COMMIT));
  const auto* header = static_cast<const AlignedBlockHeader*>(header_page);
  CHECK(header->magic == kAlignedBlockMagic && header->base < address);
  return header->base;
}
}  // namespace

void* OS::AllocateShared(void* hint, size_t size, MemoryPermission access,
                         PlatformSharedMemoryHandle handle, uint64_t offset) {

  // TODO: Use map/unmap for the moment (port to native later).
  DCHECK_EQ(0, size % AllocatePageSize());
  int prot = GetProtectionFromMemoryPermissionPosix(access);
  int fd = FileDescriptorFromSharedMemoryHandle(handle);
  void* result = mmap(hint, size, prot, MAP_SHARED, fd, offset);
  if (result == MAP_FAILED) return nullptr;
  return result;
}

// static
void OS::FreeShared(void* address, size_t size) {
  // TODO: Use map/unmap for the moment (port to native later).
  DCHECK_EQ(0, size % AllocatePageSize());
  CHECK_EQ(0, munmap(address, size));
}

// static
void OS::Free(void* address, const size_t size) {
  DCHECK_EQ(0, reinterpret_cast<uintptr_t>(address) % AllocatePageSize());
  DCHECK_EQ(0, size % AllocatePageSize());
  USE(size);
  NotePageOp(1, address, size);
  CHECK_EQ(NO_ERROR, DosFreeMemEx(ReservationBase(address)));
}

// static
void OS::Release(void* address, size_t size) {
  DCHECK_EQ(0, reinterpret_cast<uintptr_t>(address) % CommitPageSize());
  DCHECK_EQ(0, size % CommitPageSize());
  NotePageOp(2, address, size);
  CHECK_EQ(NO_ERROR, DosSetMem(address, size, PAG_DECOMMIT));
}

// static
bool OS::SetPermissions(void* address, size_t size, MemoryPermission access) {
  DCHECK_EQ(0, reinterpret_cast<uintptr_t>(address) % CommitPageSize());
  DCHECK_EQ(0, size % CommitPageSize());
  ULONG flags = GetOS2FlagsFromMemoryPermission(access);
  // Query real page flags as OS/2 doesn't let committing committed pages
  // and decommitting decommitted ones.
  ULONG realSize = size, realFlags = 0;
  APIRET arc = DosQueryMem(address, &realSize, &realFlags);
  if (arc == NO_ERROR) {
    if (flags == 0) { // kNoAcess
      if (realFlags & PAG_COMMIT)
        arc = DosSetMem(address, size, PAG_DECOMMIT);
    } else {
      if (!(realFlags & PAG_COMMIT))
        flags |= PAG_COMMIT;
      arc = DosSetMem(address, size, flags);
    }
  }
  if (arc == NO_ERROR) {
    NotePageOp(flags == 0 ? 2 : 3, address, size);
  }
  return arc == NO_ERROR;
}

// static
void OS::SetDataReadOnly(void* address, size_t size) {
  DCHECK_EQ(0, reinterpret_cast<uintptr_t>(address) % CommitPageSize());
  DCHECK_EQ(0, size % CommitPageSize());

  CHECK_EQ(static_cast<APIRET>(NO_ERROR),
           DosSetMem(address, size, PAG_READ));
}

// static
bool OS::RecommitPages(void* address, size_t size, MemoryPermission access) {
  DCHECK_EQ(0, reinterpret_cast<uintptr_t>(address) % CommitPageSize());
  DCHECK_EQ(0, size % CommitPageSize());
  return SetPermissions(address, size, access);
}

bool OS::DiscardSystemPages(void* address, size_t size) {
  // OS/2 does not seem to support this function.
  return true;
}

// static
bool OS::DecommitPages(void* address, size_t size) {
  return SetPermissions(address, size, MemoryPermission::kNoAccess);
}

// static
bool OS::SealPages(void* address, size_t size) { return false; }

// static
bool OS::CanReserveAddressSpace() {
  // TODO: Implement on OS/2.
  return false;
}

// static
bool AddressSpaceReservation::AllocateShared(void* address, size_t size,
                                             OS::MemoryPermission access,
                                             PlatformSharedMemoryHandle handle,
                                             uint64_t offset) {
  DCHECK(Contains(address, size));
  int prot = GetProtectionFromMemoryPermissionPosix(access);
  int fd = FileDescriptorFromSharedMemoryHandle(handle);
  return mmap(address, size, prot, MAP_SHARED | MAP_FIXED, fd, offset) !=
         MAP_FAILED;
}

// static
std::optional<AddressSpaceReservation> OS::CreateAddressSpaceReservation(
    void* hint, size_t size, size_t alignment,
    MemoryPermission max_permission) {
  CHECK(CanReserveAddressSpace());
  UNREACHABLE();  // TODO: Port to OS/2.
  return {};
}

// static
void OS::FreeAddressSpaceReservation(AddressSpaceReservation reservation) {
  UNREACHABLE();  // TODO: Port to OS/2.
}

// static
bool OS::HasLazyCommits() {
  // TODO: OS/2 doen't seem to have lazy commits.
  return false;
}

std::vector<OS::SharedLibraryAddress> OS::GetSharedLibraryAddresses() {
  UNREACHABLE();  // TODO: Port to OS/2.
}

void OS::SignalCodeMovingGC() {
  // Nothing to do on OS/2.
}

void OS::AdjustSchedulingParams() {}

// static
Stack::StackSlot Stack::ObtainCurrentThreadStackStart() {
  PTIB ptib;
  if (DosGetInfoBlocks(&ptib, NULL))
    return nullptr;
  // The stack grows down, and V8 expects the stack start to be its highest
  // address. tib_pstack is the lowest address (the stack base), while
  // tib_pstacklimit is the highest one (see also WTF::GetStackStart()).
  // Returning tib_pstack makes conservative stack scanning in cppgc (Blink's
  // Oilpan) scan nothing, and makes GlobalHandles treat on-stack
  // TracedReferences as heap ones.
  return ptib->tib_pstacklimit;
}

}  // namespace base
}  // namespace v8
