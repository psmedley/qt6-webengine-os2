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
// Does nothing when the variable is unset. Safe to call more than once.
BASE_EXPORT void StartMemoryLoggerIfRequested(const std::string& process_type);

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
