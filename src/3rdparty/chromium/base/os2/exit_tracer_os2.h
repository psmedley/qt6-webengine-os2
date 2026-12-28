// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef BASE_OS2_EXIT_TRACER_OS2_H_
#define BASE_OS2_EXIT_TRACER_OS2_H_

#include <string>

#include "base/base_export.h"

namespace base::os2 {

// In the browser process, logs how the process ends (exit() and its caller,
// a terminating signal, a kill from another process, a trap). Opt-in: only
// when QTWEBENGINE_OS2_EXIT_TRACE is set. QTWEBENGINE_OS2_EXIT_DUMP also
// takes a process dump (QTWEBENGINE_OS2_HANGDUMP_CMD, else DosDumpProcess)
// at the first exit with no known cause, or kill() aimed at this process or
// its process group.
BASE_EXPORT void InstallExitTracer(const std::string& process_type);

}  // namespace base::os2

#endif  // BASE_OS2_EXIT_TRACER_OS2_H_
