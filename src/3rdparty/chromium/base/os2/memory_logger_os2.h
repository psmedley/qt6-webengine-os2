// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef BASE_OS2_MEMORY_LOGGER_OS2_H_
#define BASE_OS2_MEMORY_LOGGER_OS2_H_

#include <stddef.h>

#include <string>

#include "base/base_export.h"

namespace base::os2 {

// Diagnostics for 32-bit address-space and memory use on OS/2.
//
// If the QTWEBENGINE_OS2_MEMLOG environment variable is set to a number of
// seconds (minimum 5), starts a background thread that logs one line every
// that many seconds (LOG(WARNING), so it needs --enable-logging=stderr):
//
//   OS2MEM type=<process type> priv res/com=...MB shared res/com=...MB
//          free prv lo/hi=...MB shr lo/hi=...MB heap prov/used/maxfree=...MB
//          discardable=...MB
//
// - priv/shared res: address space reserved by this process (committed or
//   not) in the private and shared arenas; com: the committed part.
// - free prv/shr lo/hi: what OS/2 reports as still available
//   (QSV_MAX[H]PRMEM / QSV_MAX[H]SHMEM; the shared values are system-wide).
// - heap: kLIBC regular heap (_ustats) provided / used / largest free block.
// - discardable: bytes held by the process' DiscardableMemoryAllocator.
//
// When the largest free low-arena block (free prv lo) falls below
// QTWEBENGINE_OS2_MEMLOG_LOWMB (default 64) or shrinks by 48 MB or more
// between two samples, it also logs the low arena's layout as OS2MEM-LOW
// lines (at most twice per process).
//
// Does nothing when the variable is unset. Safe to call more than once.
BASE_EXPORT void StartMemoryLoggerIfRequested(const std::string& process_type);

// Hang watchdog for the browser process. If QTWEBENGINE_OS2_HANGDUMP is set
// to a number of seconds (minimum 10) and |process_type| is the browser,
// starts a thread that watches the UI thread's heartbeat (see
// NoteUiHeartbeat()). When no heartbeat arrives for that long, it logs an
// "OS2MEM-HANG" line (LOG(ERROR)) and, once per run, dumps the process: by
// running QTWEBENGINE_OS2_HANGDUMP_CMD with cmd.exe if set ("%p" becomes the
// process id; e.g. "pdumpctl f d dooble c:\Dumps"), otherwise with
// DosDumpProcess(DDP_PERFORMPROCDUMP). It logs again when the UI thread recovers.
BASE_EXPORT void StartHangWatchdogIfRequested(const std::string& process_type);

// True once StartHangWatchdogIfRequested() started the watchdog.
BASE_EXPORT bool IsHangWatchdogRunning();

// Called regularly (e.g. every second by a timer) on the UI thread. The
// watchdog arms itself with the first call.
BASE_EXPORT void NoteUiHeartbeat();

// Called on the UI thread whenever Qt's event loop runs Chromium work. Lets
// the watchdog tell a stuck UI thread from Qt timers that stopped firing.
BASE_EXPORT void NoteUiWork();

// The embedder's way to ask the UI thread for a sign of life: the function,
// called on the watchdog thread, must post a call of NoteUiPing() to the UI
// thread's event queue. With it set, the watchdog treats the UI thread as hung
// only when pings go unanswered, not when Qt timers stop or it is just idle.
using UiPingFunction = void (*)();
BASE_EXPORT void SetUiPingFunction(UiPingFunction function);
BASE_EXPORT void NoteUiPing();

// One line with the clocks (TimeTicks, CLOCK_MONOTONIC, QSV_MS_COUNT, time())
// and the calling thread's PM queue status, for timer diagnostics.
BASE_EXPORT std::string DescribeClocksAndQueue();

// Operations of gin's V8/Oilpan page allocator, recorded while the logger
// runs so that its dumps can tell which reserved blocks came from it and
// whether they were last decommitted ("owner=... src=gin-decommit").
enum class PageAllocatorOp { kAlloc, kFree, kDecommit, kRecommit };
// |source| must be a string literal ("gin", "v8os", ...).
BASE_EXPORT void NotePageAllocatorOp(PageAllocatorOp op,
                                     const void* address,
                                     size_t length,
                                     const char* source = "gin");

}  // namespace base::os2

#endif  // BASE_OS2_MEMORY_LOGGER_OS2_H_
