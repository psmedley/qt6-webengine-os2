// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "base/threading/platform_thread_metrics.h"

#include <memory>
#include <optional>

#include "base/time/time.h"

namespace base {

// Per-thread CPU usage is not implemented on OS/2 (nothing in Qt WebEngine
// uses PlatformThreadMetrics yet). Report it as unavailable, which callers
// must already handle for platforms where the query fails.

// static
std::unique_ptr<PlatformThreadMetrics>
PlatformThreadMetrics::CreateForCurrentThread() {
  return nullptr;
}

std::optional<TimeDelta> PlatformThreadMetrics::GetCumulativeCPUUsage() {
  return std::nullopt;
}

}  // namespace base
