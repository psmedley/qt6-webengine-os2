// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "base/os2/memory_logger_os2.h"

#include <stdint.h>
#include <stdlib.h>
#include <umalloc.h>

#include <atomic>

#include "base/logging.h"
#include "base/memory/discardable_memory_allocator.h"
#include "base/os2/os2_toolkit.h"
#include "base/strings/string_number_conversions.h"
#include "base/threading/platform_thread.h"
#include "base/time/time.h"

namespace base::os2 {

namespace {

constexpr uint64_t kMB = 1024 * 1024;

struct ArenaUsage {
  uint64_t priv_reserved = 0;
  uint64_t priv_committed = 0;
  uint64_t shared_reserved = 0;
  uint64_t shared_committed = 0;
};

ULONG QuerySysInfo(ULONG index) {
  ULONG value = 0;
  if (DosQuerySysInfo(index, index, &value, sizeof(value)) != NO_ERROR) {
    return 0;
  }
  return value;
}

// Walks this process' address space with DosQueryMem() and adds up the
// reserved and committed ranges, split into private and shared memory.
ArenaUsage WalkAddressSpace() {
  ArenaUsage usage;
  const ULONG limit_mb = QuerySysInfo(QSV_VIRTUALADDRESSLIMIT);
  // 512 MB is the limit without high memory; cap at 4 GB - 64 KB.
  const uint64_t end64 = limit_mb ? uint64_t{limit_mb} * kMB : 512 * kMB;
  const uintptr_t end =
      static_cast<uintptr_t>(end64 > 0xFFFF0000ull ? 0xFFFF0000ull : end64);
  uintptr_t addr = 0x10000;
  while (addr < end) {
    ULONG size = end - addr;
    ULONG flags = 0;
    APIRET arc = DosQueryMem(reinterpret_cast<PVOID>(addr), &size, &flags);
    if (arc != NO_ERROR || size == 0) {
      // Not queryable (e.g. a range belonging to the system); skip 64 KB.
      addr = (addr + 0x10000) & ~uintptr_t{0xFFFF};
      continue;
    }
    if (!(flags & PAG_FREE)) {
      const bool shared = flags & PAG_SHARED;
      (shared ? usage.shared_reserved : usage.priv_reserved) += size;
      if (flags & PAG_COMMIT) {
        (shared ? usage.shared_committed : usage.priv_committed) += size;
      }
    }
    if (size > end - addr) {
      break;
    }
    addr += size;
  }
  return usage;
}

std::string MB(uint64_t bytes) {
  return NumberToString((bytes + kMB / 2) / kMB);
}

class MemoryLogger : public PlatformThread::Delegate {
 public:
  MemoryLogger(std::string process_type, int interval_seconds)
      : process_type_(process_type.empty() ? "browser" : process_type),
        interval_(Seconds(interval_seconds)) {}

  void ThreadMain() override {
    PlatformThread::SetName("OS2MemoryLogger");
    for (;;) {
      LogOnce();
      PlatformThread::Sleep(interval_);
    }
  }

 private:
  void LogOnce() {
    const ArenaUsage usage = WalkAddressSpace();

    _HEAPSTATS heap = {};
    const bool have_heap = _ustats(_um_regular_heap, &heap) == 0;

    uint64_t discardable = 0;
    if (DiscardableMemoryAllocator::HasInstance()) {
      discardable = DiscardableMemoryAllocator::GetInstance()
                        ->GetBytesAllocated();
    }

    LOG(WARNING) << "OS2MEM type=" << process_type_                       //
                 << " priv res/com=" << MB(usage.priv_reserved) << "/"
                 << MB(usage.priv_committed) << "MB"                      //
                 << " shared res/com=" << MB(usage.shared_reserved) << "/"
                 << MB(usage.shared_committed) << "MB"                    //
                 << " free prv lo/hi=" << MB(QuerySysInfo(QSV_MAXPRMEM))
                 << "/" << MB(QuerySysInfo(QSV_MAXHPRMEM)) << "MB"
                 << " shr lo/hi=" << MB(QuerySysInfo(QSV_MAXSHMEM)) << "/"
                 << MB(QuerySysInfo(QSV_MAXHSHMEM)) << "MB"               //
                 << " heap prov/used/maxfree="
                 << (have_heap ? MB(heap._provided) + "/" + MB(heap._used) +
                                     "/" + MB(heap._max_free)
                               : std::string("?"))
                 << "MB"
                 << " discardable=" << MB(discardable) << "MB";
  }

  const std::string process_type_;
  const TimeDelta interval_;
};

std::atomic<bool> g_started{false};

}  // namespace

void StartMemoryLoggerIfRequested(const std::string& process_type) {
  const char* env = getenv("QTWEBENGINE_OS2_MEMLOG");
  int seconds = 0;
  if (!env || !StringToInt(env, &seconds) || seconds <= 0) {
    return;
  }
  if (g_started.exchange(true)) {
    return;
  }
  if (seconds < 5) {
    seconds = 5;
  }
  // Leaked on purpose: the thread runs until the process exits.
  auto* logger = new MemoryLogger(process_type, seconds);
  if (!PlatformThread::CreateNonJoinable(0, logger)) {
    LOG(ERROR) << "OS2MEM: could not start the memory logger thread";
  }
}

}  // namespace base::os2
