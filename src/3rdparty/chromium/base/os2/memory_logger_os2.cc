// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "base/os2/memory_logger_os2.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <process.h>
#include <string.h>
#include <time.h>
#include <umalloc.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <string>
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
#include "partition_alloc/page_allocator.h"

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

// The first bytes of a memory object, as hex and text, if its first page is
// committed and readable; the contents often tell which code owns it.
// (Another thread could free the object between the check and the read;
// the dump runs at most a few times, so that risk is accepted.)
std::string SampleBytes(uintptr_t base) {
  constexpr size_t kBytes = 48;
  ULONG length = 4096;
  ULONG flags = 0;
  if (DosQueryMem(reinterpret_cast<PVOID>(base), &length, &flags) !=
      NO_ERROR) {
    return "(query failed)";
  }
  if (!(flags & PAG_COMMIT) || !(flags & PAG_READ) ||
      (flags & (PAG_GUARD | PAG_FREE)) || length < kBytes) {
    return "(first page not readable)";
  }
  const auto* bytes = reinterpret_cast<const unsigned char*>(base);
  std::string hex;
  std::string text;
  for (size_t i = 0; i < kBytes; ++i) {
    char buf[4];
    snprintf(buf, sizeof(buf), "%02x", bytes[i]);
    hex += buf;
    if (i % 4 == 3) {
      hex += ' ';
    }
    text += (bytes[i] >= 0x20 && bytes[i] < 0x7f) ? static_cast<char>(bytes[i])
                                                    : '.';
  }
  return hex + "|" + text + "|";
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
    std::vector<uintptr_t> samples;  // Committed objects of unknown source.
  };
  // Key: size in KB, any page committed, flags of the first region, owner
  // (plus where gin's allocator last left it, if it came from there).
  std::map<std::tuple<uint64_t, bool, ULONG, std::string>, Group> groups;
  for (const MemObject& o : objects) {
    std::string owner = OwnerOf(o.base);
    const auto gin = gin_regions.find(o.base);
    const bool known = gin != gin_regions.end();
    owner += " src=";
    owner += known ? GinTag(gin->second) : "-";
    Group& g = groups[{o.size / 1024, o.committed != 0, o.flags,
                       std::move(owner)}];
    if (!known && o.committed && g.samples.size() < 3) {
      g.samples.push_back(o.base);
    }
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
    for (uintptr_t base : g.samples) {
      LOG(WARNING) << "OS2MEM-GROUPS type=" << process_type << "   sample 0x"
                   << std::hex << base << std::dec << ": "
                   << SampleBytes(base);
    }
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

// Logs the layout of the low arena (the first 512 MB, where thread stacks,
// 16-bit code and data and everything allocated without OBJ_ANY live):
// totals for private, shared, free and inaccessible ranges (the latter
// are usually shared memory of other processes), the largest free gaps,
// and the objects grouped by size, kind, flags and owner.
void DumpLowArena(const std::string& process_type, const char* reason) {
  constexpr uintptr_t kLowEnd = 0x20000000;
  struct Range {
    uintptr_t base;
    uintptr_t size;
  };
  struct Obj {
    uintptr_t base = 0;
    uint64_t size = 0;
    uint64_t committed = 0;
    ULONG flags = 0;
    bool shared = false;
  };
  std::vector<Range> free_ranges;
  std::vector<Range> blocked_ranges;
  std::vector<Obj> objs;
  uint64_t priv = 0, shared = 0, free_total = 0, blocked = 0;
  uintptr_t addr = 0x10000;
  while (addr < kLowEnd) {
    ULONG size = kLowEnd - addr;
    ULONG flags = 0;
    if (DosQueryMem(reinterpret_cast<PVOID>(addr), &size, &flags) !=
            NO_ERROR ||
        size == 0) {
      const uintptr_t next = (addr + 0x10000) & ~uintptr_t{0xFFFF};
      if (!blocked_ranges.empty() &&
          blocked_ranges.back().base + blocked_ranges.back().size == addr) {
        blocked_ranges.back().size += next - addr;
      } else {
        blocked_ranges.push_back({addr, next - addr});
      }
      blocked += next - addr;
      addr = next;
      continue;
    }
    if (size > kLowEnd - addr) {
      size = kLowEnd - addr;
    }
    if (flags & PAG_FREE) {
      free_ranges.push_back({addr, size});
      free_total += size;
    } else {
      const bool is_shared = flags & PAG_SHARED;
      (is_shared ? shared : priv) += size;
      if ((flags & PAG_BASE) || objs.empty() ||
          objs.back().base + objs.back().size != addr ||
          objs.back().shared != is_shared) {
        objs.push_back({addr, 0, 0, flags, is_shared});
      }
      objs.back().size += size;
      if (flags & PAG_COMMIT) {
        objs.back().committed += size;
      }
    }
    addr += size;
  }
  LOG(WARNING) << "OS2MEM-LOW type=" << process_type << " begin (" << reason
               << "): private=" << MB(priv) << "MB shared=" << MB(shared)
               << "MB free=" << MB(free_total)
               << "MB inaccessible=" << MB(blocked) << "MB, " << objs.size()
               << " objects";
  std::sort(free_ranges.begin(), free_ranges.end(),
            [](const Range& a, const Range& b) { return a.size > b.size; });
  for (size_t i = 0; i < free_ranges.size() && i < 8; ++i) {
    char line[160];
    snprintf(line, sizeof(line),
             "OS2MEM-LOW type=%s free gap 0x%08lx-0x%08lx %luKB",
             process_type.c_str(),
             static_cast<unsigned long>(free_ranges[i].base),
             static_cast<unsigned long>(free_ranges[i].base +
                                        free_ranges[i].size),
             static_cast<unsigned long>(free_ranges[i].size / 1024));
    LOG(WARNING) << line;
  }
  std::sort(blocked_ranges.begin(), blocked_ranges.end(),
            [](const Range& a, const Range& b) { return a.size > b.size; });
  for (size_t i = 0; i < blocked_ranges.size() && i < 8; ++i) {
    char line[160];
    snprintf(line, sizeof(line),
             "OS2MEM-LOW type=%s inaccessible 0x%08lx-0x%08lx %luKB",
             process_type.c_str(),
             static_cast<unsigned long>(blocked_ranges[i].base),
             static_cast<unsigned long>(blocked_ranges[i].base +
                                        blocked_ranges[i].size),
             static_cast<unsigned long>(blocked_ranges[i].size / 1024));
    LOG(WARNING) << line;
  }
  struct Group {
    size_t count = 0;
    uint64_t total = 0;
    uint64_t committed = 0;
    uintptr_t lowest = UINTPTR_MAX;
    uintptr_t highest = 0;
  };
  std::map<std::tuple<uint64_t, bool, ULONG, std::string>, Group> groups;
  for (const Obj& o : objs) {
    Group& g = groups[{o.size / 1024, o.shared, o.flags, OwnerOf(o.base)}];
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
  for (size_t i = 0; i < sorted.size() && i < 30; ++i) {
    const auto& [size_kb, is_shared, flags, owner] = *sorted[i].first;
    const Group& g = *sorted[i].second;
    char line[400];
    snprintf(line, sizeof(line),
             "OS2MEM-LOW type=%s %ux %luKB %s total=%luMB com=%luKB "
             "flags=0x%05lx owner=%s range=0x%08lx-0x%08lx",
             process_type.c_str(), static_cast<unsigned>(g.count),
             static_cast<unsigned long>(size_kb),
             is_shared ? "shared" : "private",
             static_cast<unsigned long>((g.total + kMB / 2) / kMB),
             static_cast<unsigned long>(g.committed / 1024),
             static_cast<unsigned long>(flags), owner.c_str(),
             static_cast<unsigned long>(g.lowest),
             static_cast<unsigned long>(g.highest));
    LOG(WARNING) << line;
  }
  LOG(WARNING) << "OS2MEM-LOW type=" << process_type << " end";
}

class MemoryLogger : public PlatformThread::Delegate {
 public:
  MemoryLogger(std::string process_type,
               int interval_seconds,
               uint64_t dump_threshold,
               uint64_t low_threshold)
      : process_type_(process_type.empty() ? "browser" : process_type),
        interval_(Seconds(interval_seconds)),
        dump_threshold_(dump_threshold),
        low_threshold_(low_threshold) {}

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

    const uint64_t free_low = QuerySysInfo(QSV_MAXPRMEM);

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
                 << " free prv lo/hi=" << MB(free_low)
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

    // Lay out the low arena when its largest free block gets small or
    // shrinks suddenly (twice at most; the second time only after it
    // shrank by another 16 MB).
    const bool sudden_drop =
        last_free_low_ && last_free_low_ >= free_low + 48 * kMB;
    const bool below = free_low < low_threshold_;
    if (low_dumps_left_ > 0 && (sudden_drop || below) &&
        (!last_low_dumped_ || last_low_dumped_ >= free_low + 16 * kMB)) {
      DumpLowArena(process_type_, sudden_drop
                                      ? "largest free low block shrank by "
                                        ">= 48 MB"
                                      : "largest free low block is small");
      last_low_dumped_ = free_low;
      --low_dumps_left_;
    }
    last_free_low_ = free_low;
  }

  const std::string process_type_;
  const TimeDelta interval_;
  const uint64_t dump_threshold_;
  const uint64_t low_threshold_;
  int dumps_left_ = 3;
  uint64_t last_dumped_ = 0;
  int low_dumps_left_ = 2;
  uint64_t last_free_low_ = 0;
  uint64_t last_low_dumped_ = 0;
};

std::atomic<bool> g_started{false};

// Hang watchdog state. 0 = no heartbeat seen yet (not armed).
std::atomic<int64_t> g_last_ui_heartbeat_us{0};
// Last time the UI thread ran Chromium work from Qt's event loop (posted
// events as well as timers), see NoteUiWork().
std::atomic<int64_t> g_last_ui_work_us{0};
// Set by the embedder: posts a call of NoteUiPing() to the UI thread's event
// queue. The watchdog calls it every 2 s; a UI thread that runs its event loop
// answers within moments, whether it has other work or not.
std::atomic<UiPingFunction> g_ui_ping_function{nullptr};
std::atomic<int64_t> g_last_ui_ping_us{0};
std::atomic<bool> g_watchdog_running{false};

int64_t NowMicroseconds() {
  return (TimeTicks::Now() - TimeTicks()).InMicroseconds();
}

// Dumps this process: with the command in QTWEBENGINE_OS2_HANGDUMP_CMD
// (run by cmd.exe; "%p" becomes the process id), e.g.
// "pdumpctl f d dooble c:\Dumps", otherwise with DosDumpProcess().
void RequestDump(ULONG pid) {
  const char* cmd_env = getenv("QTWEBENGINE_OS2_HANGDUMP_CMD");
  if (cmd_env && *cmd_env) {
    std::string cmd = cmd_env;
    const std::string pid_str = NumberToString(pid);
    for (size_t pos; (pos = cmd.find("%p")) != std::string::npos;) {
      cmd.replace(pos, 2, pid_str);
    }
    LOG(ERROR) << "OS2MEM-HANG running: " << cmd;
    const int rc = spawnlp(P_WAIT, "cmd.exe", "cmd.exe", "/c", cmd.c_str(),
                           nullptr);
    LOG(ERROR) << "OS2MEM-HANG dump command returned " << rc;
    return;
  }
  const ULONG rc = DosDumpProcess(DDP_PERFORMPROCDUMP, 0, pid);
  LOG(ERROR) << "OS2MEM-HANG requested a process dump of pid " << pid
             << ": rc=" << rc
             << (rc ? " (set QTWEBENGINE_OS2_HANGDUMP_CMD to a dump command, "
                      "e.g. pdumpctl)"
                    : "");
}

class HangWatchdog : public PlatformThread::Delegate {
 public:
  explicit HangWatchdog(int threshold_seconds)
      : threshold_(Seconds(threshold_seconds)) {}

  void ThreadMain() override {
    PlatformThread::SetName("OS2HangWatchdog");
    bool hung = false;
    bool timers_stalled = false;
    bool dumped = false;
    for (;;) {
      PlatformThread::Sleep(Seconds(2));
      const int64_t last = g_last_ui_heartbeat_us.load(std::memory_order_relaxed);
      if (!last) {
        continue;  // The UI thread has not started its heartbeat yet.
      }
      const int64_t now = NowMicroseconds();
      const TimeDelta silent = Microseconds(now - last);
      const UiPingFunction ping =
          g_ui_ping_function.load(std::memory_order_relaxed);
      // How long the UI thread has not run its event loop.
      TimeDelta ui_silent;
      if (ping) {
        // Measured by unanswered pings (posted events).
        const int64_t last_ping =
            g_last_ui_ping_us.load(std::memory_order_relaxed);
        ui_silent = last_ping ? Microseconds(now - last_ping) : TimeDelta();
        ping();
      } else {
        // Without pings: the timer heartbeat, unless Chromium work still
        // runs on the UI thread (then only Qt's timers have stopped).
        const int64_t last_work =
            g_last_ui_work_us.load(std::memory_order_relaxed);
        const bool working =
            last_work && Microseconds(now - last_work) < Seconds(5);
        ui_silent = working ? TimeDelta() : silent;
      }
      const int64_t last_work_us =
          g_last_ui_work_us.load(std::memory_order_relaxed);
      const TimeDelta work_silent =
          last_work_us ? Microseconds(now - last_work_us) : TimeDelta::Max();
      // What each signal last saw of the UI thread: answered pings (posted
      // events to the application object), Chromium work (posted events
      // and timers of the message pump) and the Qt timer heartbeat.
      auto describe = [&] {
        std::string text = "ping " + NumberToString(ui_silent.InSeconds()) +
                           " s, chromium work ";
        text += work_silent.is_max()
                    ? std::string("never")
                    : NumberToString(work_silent.InSeconds()) + " s";
        text += ", heartbeat " + NumberToString(silent.InSeconds()) + " s ago";
        return text;
      };
      if (!hung && ui_silent >= threshold_) {
        hung = true;
        hung_reports_ = 0;
        // Chromium work still running means the thread runs its event loop
        // and only our pings are not delivered: report, but do not dump.
        const bool really_stuck = work_silent >= threshold_;
        LOG(ERROR) << "OS2MEM-HANG the UI thread has not answered pings for "
                   << ui_silent.InSeconds() << " s (" << describe() << ")"
                   << (really_stuck ? "" : "; Chromium work still runs, no dump");
      } else if (hung && ui_silent < threshold_) {
        hung = false;
        LOG(ERROR) << "OS2MEM-HANG the UI thread answers pings again ("
                   << describe() << ")";
      } else if (hung && ++hung_reports_ % 5 == 0 && hung_reports_ <= 150) {
        // Every 10 s for the first 5 minutes.
        LOG(ERROR) << "OS2MEM-HANG still no ping answer: " << describe();
      }
      // Dump once, when Chromium work has stopped as well (now or later).
      if (hung && !dumped && work_silent >= threshold_) {
        dumped = true;
        LOG(ERROR) << "OS2MEM-HANG Chromium work has stopped too ("
                   << describe() << "), dumping";
        PPIB ppib = nullptr;
        PTIB ptib = nullptr;
        DosGetInfoBlocks(&ptib, &ppib);
        const ULONG pid = ppib ? ppib->pib_ulpid : 0;
        RequestDump(pid);
      }
      if (!hung && !timers_stalled && silent >= threshold_) {
        timers_stalled = true;
        LOG(ERROR) << "OS2MEM-HANG Qt timers on the UI thread have not fired "
                      "for "
                   << silent.InSeconds()
                   << " s, but the thread still runs its event loop (no dump)";
      } else if (timers_stalled && silent < threshold_) {
        timers_stalled = false;
        LOG(ERROR) << "OS2MEM-HANG Qt timers on the UI thread fire again";
      }
    }
  }

 private:
  const TimeDelta threshold_;
  int hung_reports_ = 0;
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

std::string DescribeClocksAndQueue() {
  ULONG ms_count = 0;
  DosQuerySysInfo(QSV_MS_COUNT, QSV_MS_COUNT, &ms_count, sizeof(ms_count));
  struct timespec mono = {0, 0};
  clock_gettime(CLOCK_MONOTONIC, &mono);
  // Low word: message types in this thread's queue now; high word: types
  // added since the last WinQueryQueueStatus() call.
  const ULONG queue = WinQueryQueueStatus(HWND_DESKTOP);
  char line[200];
  snprintf(line, sizeof(line),
           "ticks=%lld ms monotonic=%lld.%03ld s ms_count=%lu time=%ld "
           "queue=0x%08lx",
           static_cast<long long>(
               (TimeTicks::Now() - TimeTicks()).InMilliseconds()),
           static_cast<long long>(mono.tv_sec), mono.tv_nsec / 1000000,
           ms_count, static_cast<long>(time(nullptr)), queue);
  return line;
}

void SetUiPingFunction(UiPingFunction function) {
  g_ui_ping_function.store(function, std::memory_order_relaxed);
}

void NoteUiPing() {
  g_last_ui_ping_us.store(NowMicroseconds(), std::memory_order_relaxed);
}

void NoteUiWork() {
  if (g_watchdog_running.load(std::memory_order_relaxed)) {
    g_last_ui_work_us.store(NowMicroseconds(), std::memory_order_relaxed);
  }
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
  // PartitionAlloc's low-level notes also cover gin's blocks (gin allocates
  // through it), so count operations for gin and V8 only.
  if (strcmp(source, "pa") != 0) {
    ++registry.ops[static_cast<int>(op)];
  }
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
  // Also tag blocks PartitionAlloc reserves for itself (gin's own note,
  // made right after, renames gin's blocks to src=gin).
  partition_alloc::g_os2_page_op_hook = [](int op, uintptr_t address,
                                           size_t length) {
    NotePageAllocatorOp(static_cast<PageAllocatorOp>(op),
                        reinterpret_cast<const void*>(address), length, "pa");
  };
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
  int low_mb = 64;
  if (const char* low_env = getenv("QTWEBENGINE_OS2_MEMLOG_LOWMB")) {
    if (!StringToInt(low_env, &low_mb) || low_mb <= 0) {
      low_mb = 64;
    }
  }
  // Leaked on purpose: the thread runs until the process exits.
  auto* logger = new MemoryLogger(process_type, seconds, dump_mb * kMB,
                                  low_mb * kMB);
  if (!PlatformThread::CreateNonJoinable(0, logger)) {
    LOG(ERROR) << "OS2MEM: could not start the memory logger thread";
  }
}

}  // namespace base::os2
