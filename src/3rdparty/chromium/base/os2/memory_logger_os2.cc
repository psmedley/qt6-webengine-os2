// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "base/os2/memory_logger_os2.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <umalloc.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <tuple>
#include <vector>

#include "base/logging.h"
#include "base/memory/discardable_memory_allocator.h"
#include "base/no_destructor.h"
#include "base/os2/os2_toolkit.h"
#include "base/strings/string_number_conversions.h"
#include "base/synchronization/lock.h"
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

// One private allocation object (DosAllocMem() call, DLL data object, thread
// stack, ...), as found by WalkAddressSpace().
struct MemObject {
  uintptr_t base = 0;
  uint64_t size = 0;
  uint64_t committed = 0;
  ULONG flags = 0;  // Attributes of the object's first region.
};

// Blocks handed out by gin's page allocator, keyed by base address.
struct GinRegion {
  size_t size = 0;
  const char* source = "gin";
  PageAllocatorOp last_op = PageAllocatorOp::kAlloc;
  bool last_op_whole = true;  // Last decommit/recommit covered all of it.
};

struct GinRegistry {
  Lock lock;
  std::map<uintptr_t, GinRegion> regions;
  uint64_t ops[4] = {};
};

std::atomic<bool> g_track_gin{false};

GinRegistry& Registry() {
  static NoDestructor<GinRegistry> registry;
  return *registry;
}

std::string GinTag(const GinRegion& r) {
  std::string tag = r.source;
  switch (r.last_op) {
    case PageAllocatorOp::kAlloc:
      break;
    case PageAllocatorOp::kDecommit:
      tag += r.last_op_whole ? "-decommit" : "-partdecommit";
      break;
    case PageAllocatorOp::kRecommit:
      tag += r.last_op_whole ? "-recommit" : "-partrecommit";
      break;
    case PageAllocatorOp::kFree:
      tag += "-?";
      break;
  }
  return tag;
}

ULONG QuerySysInfo(ULONG index) {
  ULONG value = 0;
  if (DosQuerySysInfo(index, index, &value, sizeof(value)) != NO_ERROR) {
    return 0;
  }
  return value;
}

// Walks this process' address space with DosQueryMem() and adds up the
// reserved and committed ranges, split into private and shared memory.
// If |objects| is given, also collects the private allocation objects.
ArenaUsage WalkAddressSpace(std::vector<MemObject>* objects = nullptr) {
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
      if (objects && !shared) {
        // DosQueryMem() returns runs of pages with the same attributes;
        // PAG_BASE marks the first run of an allocation object.
        if ((flags & PAG_BASE) || objects->empty() ||
            objects->back().base + objects->back().size != addr) {
          objects->push_back({addr, 0, 0, flags});
        }
        objects->back().size += size;
        if (flags & PAG_COMMIT) {
          objects->back().committed += size;
        }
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

// Name of the module (EXE/DLL) OS/2 associates with |address|, or "-".
std::string OwnerOf(uintptr_t address) {
  HMODULE hmod = NULLHANDLE;
  ULONG obj = 0;
  ULONG offset = 0;
  char module[CCHMAXPATH] = "";
  if (DosQueryModFromEIP(&hmod, &obj, sizeof(module), module, &offset,
                         static_cast<ULONG>(address)) != NO_ERROR ||
      !module[0]) {
    return "-";
  }
  return module;
}

// Logs the private allocation objects grouped by size, committed or not,
// flags and owner, largest total first, so that many equal objects (e.g.
// hundreds of 1 MB reservations) show up as one line with a count.
void DumpObjectGroups(const std::string& process_type,
                      const std::vector<MemObject>& objects) {
  constexpr size_t kMaxGroups = 25;
  std::map<uintptr_t, GinRegion> gin_regions;
  uint64_t gin_ops[4] = {};
  if (g_track_gin.load(std::memory_order_relaxed)) {
    GinRegistry& registry = Registry();
    AutoLock guard(registry.lock);
    gin_regions = registry.regions;
    std::copy(std::begin(registry.ops), std::end(registry.ops), gin_ops);
  }
  struct Group {
    size_t count = 0;
    uint64_t total = 0;
    uint64_t committed = 0;
    uintptr_t lowest = UINTPTR_MAX;
    uintptr_t highest = 0;
  };
  // Key: size in KB, any page committed, flags of the first region, owner
  // (plus where gin's allocator last left it, if it came from there).
  std::map<std::tuple<uint64_t, bool, ULONG, std::string>, Group> groups;
  for (const MemObject& o : objects) {
    std::string owner = OwnerOf(o.base);
    const auto gin = gin_regions.find(o.base);
    owner += " src=";
    owner += gin != gin_regions.end() ? GinTag(gin->second) : "-";
    Group& g = groups[{o.size / 1024, o.committed != 0, o.flags,
                       std::move(owner)}];
    ++g.count;
    g.total += o.size;
    g.committed += o.committed;
    g.lowest = std::min(g.lowest, o.base);
    g.highest = std::max(g.highest, o.base);
  }
  std::vector<std::pair<const decltype(groups)::key_type*, const Group*>>
      sorted;
  for (const auto& [key, group] : groups) {
    sorted.push_back({&key, &group});
  }
  std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
    return a.second->total > b.second->total;
  });
  LOG(WARNING) << "OS2MEM-GROUPS type=" << process_type << " begin: "
               << groups.size() << " groups";
  for (size_t i = 0; i < sorted.size() && i < kMaxGroups; ++i) {
    const auto& [size_kb, any_committed, flags, owner] = *sorted[i].first;
    const Group& g = *sorted[i].second;
    char line[400];
    snprintf(line, sizeof(line),
             "OS2MEM-GROUPS type=%s %ux %luKB total=%luMB com=%luKB "
             "flags=0x%05lx owner=%s range=0x%08lx-0x%08lx",
             process_type.c_str(), static_cast<unsigned>(g.count),
             static_cast<unsigned long>(size_kb),
             static_cast<unsigned long>((g.total + kMB / 2) / kMB),
             static_cast<unsigned long>(g.committed / 1024),
             static_cast<unsigned long>(flags), owner.c_str(),
             static_cast<unsigned long>(g.lowest),
             static_cast<unsigned long>(g.highest));
    LOG(WARNING) << line;
    (void)any_committed;
  }
  std::map<std::string, std::pair<size_t, uint64_t>> live_by_source;
  for (const auto& [base, region] : gin_regions) {
    auto& entry = live_by_source[region.source];
    ++entry.first;
    entry.second += region.size;
  }
  std::string live;
  for (const auto& [source, entry] : live_by_source) {
    live += " " + source + "=" + NumberToString(entry.first) + "/" +
            MB(entry.second) + "MB";
  }
  LOG(WARNING) << "OS2MEM-GROUPS type=" << process_type
               << " end: tracked live blocks:" << (live.empty() ? " none" : live)
               << " ops alloc/free/decommit/recommit=" << gin_ops[0] << "/"
               << gin_ops[1] << "/" << gin_ops[2] << "/" << gin_ops[3];
}

// Logs the largest private allocation objects of this process, with the
// module (EXE/DLL) an object belongs to when OS/2 knows it.
void DumpLargestObjects(const std::string& process_type,
                        std::vector<MemObject>& objects) {
  DumpObjectGroups(process_type, objects);
  constexpr size_t kMaxListed = 10;
  std::sort(objects.begin(), objects.end(),
            [](const MemObject& a, const MemObject& b) {
              return a.size > b.size;
            });
  uint64_t total = 0;
  for (const MemObject& o : objects) {
    total += o.size;
  }
  LOG(WARNING) << "OS2MEM-DUMP type=" << process_type << " begin: "
               << objects.size() << " private objects, " << MB(total)
               << "MB reserved";
  uint64_t listed = 0;
  for (size_t i = 0; i < objects.size() && i < kMaxListed; ++i) {
    const MemObject& o = objects[i];
    listed += o.size;
    const std::string owner = OwnerOf(o.base);
    char line[400];
    snprintf(line, sizeof(line),
             "OS2MEM-DUMP type=%s #%u base=0x%08lx size=%luKB com=%luKB "
             "flags=0x%05lx owner=%s",
             process_type.c_str(), static_cast<unsigned>(i + 1),
             static_cast<unsigned long>(o.base),
             static_cast<unsigned long>(o.size / 1024),
             static_cast<unsigned long>(o.committed / 1024),
             static_cast<unsigned long>(o.flags), owner.c_str());
    LOG(WARNING) << line;
  }
  LOG(WARNING) << "OS2MEM-DUMP type=" << process_type << " end: "
               << (objects.size() > kMaxListed ? objects.size() - kMaxListed
                                               : 0)
               << " smaller objects, " << MB(total - listed) << "MB";
}

class MemoryLogger : public PlatformThread::Delegate {
 public:
  MemoryLogger(std::string process_type,
               int interval_seconds,
               uint64_t dump_threshold)
      : process_type_(process_type.empty() ? "browser" : process_type),
        interval_(Seconds(interval_seconds)),
        dump_threshold_(dump_threshold) {}

  void ThreadMain() override {
    PlatformThread::SetName("OS2MemoryLogger");
    // Sample every second for the first 10 seconds to catch short-lived
    // startup reservations, then at the requested interval.
    for (int i = 0;; ++i) {
      LogOnce();
      PlatformThread::Sleep(i < 10 ? Seconds(1) : interval_);
    }
  }

 private:
  void LogOnce() {
    std::vector<MemObject> objects;
    const ArenaUsage usage =
        WalkAddressSpace(dumps_left_ > 0 ? &objects : nullptr);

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

    // Once private reservations pass the threshold, list the largest
    // objects; repeat only if they grow by another 128 MB (a few times).
    if (dumps_left_ > 0 && usage.priv_reserved >= dump_threshold_ &&
        usage.priv_reserved >= last_dumped_ + 128 * kMB) {
      DumpLargestObjects(process_type_, objects);
      last_dumped_ = usage.priv_reserved;
      --dumps_left_;
    }
  }

  const std::string process_type_;
  const TimeDelta interval_;
  const uint64_t dump_threshold_;
  int dumps_left_ = 3;
  uint64_t last_dumped_ = 0;
};

std::atomic<bool> g_started{false};

// Hang watchdog state. 0 = no heartbeat seen yet (not armed).
std::atomic<int64_t> g_last_ui_heartbeat_us{0};
std::atomic<bool> g_watchdog_running{false};

int64_t NowMicroseconds() {
  return (TimeTicks::Now() - TimeTicks()).InMicroseconds();
}

class HangWatchdog : public PlatformThread::Delegate {
 public:
  explicit HangWatchdog(int threshold_seconds)
      : threshold_(Seconds(threshold_seconds)) {}

  void ThreadMain() override {
    PlatformThread::SetName("OS2HangWatchdog");
    bool hung = false;
    bool dumped = false;
    for (;;) {
      PlatformThread::Sleep(Seconds(2));
      const int64_t last = g_last_ui_heartbeat_us.load(std::memory_order_relaxed);
      if (!last) {
        continue;  // The UI thread has not started its heartbeat yet.
      }
      const TimeDelta silent = Microseconds(NowMicroseconds() - last);
      if (!hung && silent >= threshold_) {
        hung = true;
        LOG(ERROR) << "OS2MEM-HANG the UI thread has not run for "
                   << silent.InSeconds() << " s";
        if (!dumped) {
          dumped = true;
          PPIB ppib = nullptr;
          PTIB ptib = nullptr;
          DosGetInfoBlocks(&ptib, &ppib);
          const ULONG pid = ppib ? ppib->pib_ulpid : 0;
          const ULONG rc = DosDumpProcess(DDP_PERFORMPROCDUMP, 0, pid);
          LOG(ERROR) << "OS2MEM-HANG requested a process dump of pid " << pid
                     << ": rc=" << rc
                     << (rc ? " (are process dumps enabled?)" : "");
        }
      } else if (hung && silent < threshold_) {
        hung = false;
        LOG(ERROR) << "OS2MEM-HANG the UI thread is running again";
      }
    }
  }

 private:
  const TimeDelta threshold_;
};

}  // namespace

void StartHangWatchdogIfRequested(const std::string& process_type) {
  if (!process_type.empty()) {
    return;  // Browser process only: that is where the UI thread runs.
  }
  const char* env = getenv("QTWEBENGINE_OS2_HANGDUMP");
  int seconds = 0;
  if (!env || !StringToInt(env, &seconds) || seconds <= 0) {
    return;
  }
  if (g_watchdog_running.exchange(true)) {
    return;
  }
  if (seconds < 10) {
    seconds = 10;
  }
  // Leaked on purpose: the thread runs until the process exits.
  if (!PlatformThread::CreateNonJoinable(0, new HangWatchdog(seconds))) {
    LOG(ERROR) << "OS2MEM-HANG: could not start the watchdog thread";
    g_watchdog_running.store(false);
    return;
  }
  LOG(WARNING) << "OS2MEM-HANG watchdog running, threshold " << seconds
               << " s";
}

bool IsHangWatchdogRunning() {
  return g_watchdog_running.load(std::memory_order_relaxed);
}

void NoteUiHeartbeat() {
  g_last_ui_heartbeat_us.store(NowMicroseconds(), std::memory_order_relaxed);
}

void NotePageAllocatorOp(PageAllocatorOp op,
                         const void* address,
                         size_t length,
                         const char* source) {
  if (!g_track_gin.load(std::memory_order_relaxed) || !address) {
    return;
  }
  const uintptr_t addr = reinterpret_cast<uintptr_t>(address);
  GinRegistry& registry = Registry();
  AutoLock guard(registry.lock);
  ++registry.ops[static_cast<int>(op)];
  if (op == PageAllocatorOp::kAlloc) {
    registry.regions[addr] = GinRegion{length, source};
    return;
  }
  // Find the block containing |addr|.
  auto it = registry.regions.upper_bound(addr);
  if (it == registry.regions.begin()) {
    return;
  }
  --it;
  if (addr >= it->first + it->second.size) {
    return;  // Allocated before tracking started, or not gin's.
  }
  if (op == PageAllocatorOp::kFree) {
    registry.regions.erase(it);
    return;
  }
  it->second.last_op = op;
  it->second.last_op_whole = addr == it->first && length >= it->second.size;
}

void StartMemoryLoggerIfRequested(const std::string& process_type) {
  const char* env = getenv("QTWEBENGINE_OS2_MEMLOG");
  int seconds = 0;
  if (!env || !StringToInt(env, &seconds) || seconds <= 0) {
    return;
  }
  if (g_started.exchange(true)) {
    return;
  }
  g_track_gin.store(true, std::memory_order_relaxed);
  if (seconds < 5) {
    seconds = 5;
  }
  // Private reservation (in MB) that triggers a dump of the largest
  // objects; default 256 MB.
  int dump_mb = 256;
  if (const char* dump_env = getenv("QTWEBENGINE_OS2_MEMLOG_DUMPMB")) {
    if (!StringToInt(dump_env, &dump_mb) || dump_mb <= 0) {
      dump_mb = 256;
    }
  }
  // Leaked on purpose: the thread runs until the process exits.
  auto* logger = new MemoryLogger(process_type, seconds, dump_mb * kMB);
  if (!PlatformThread::CreateNonJoinable(0, logger)) {
    LOG(ERROR) << "OS2MEM: could not start the memory logger thread";
  }
}

}  // namespace base::os2
