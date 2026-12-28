// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Records in the log how the browser process ends. Some sites (LinkedIn)
// make it disappear with no trap, no POPUPLOG entry and no log message, so
// this reports which of these happened, with the code on the stack:
//  - exit() was called (atexit handler; the caller is on the stack),
//  - _exit() was called from code in this module (Chromium, V8, Qt WebEngine;
//    see the _exit() definition at the end),
//  - a signal whose default action ends the process arrived (the handler
//    logs, then re-raises it with the default action),
//  - the process ended any other way (OS/2 exit list: DosExit, _exit(),
//    DosKillProcess from another process, an unhandled trap).
// Writes go straight to handle 2 with DosWrite: these paths may run while
// the C runtime or Chromium's logging is half torn down.

#include "base/os2/exit_tracer_os2.h"

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>

#include <unistd.h>

#include "base/os2/os2_toolkit.h"

namespace base::os2 {

namespace {

std::atomic<bool> g_installed{false};
std::atomic<bool> g_exit_called{false};

void Write(const char* text) {
  ULONG written = 0;
  DosWrite(2, const_cast<char*>(text), strlen(text), &written);
}

ULONG CurrentTid() {
  PTIB tib = nullptr;
  PPIB pib = nullptr;
  DosGetInfoBlocks(&tib, &pib);
  return tib && tib->tib_ptib2 ? tib->tib_ptib2->tib2_ultid : 0;
}

// Return addresses on this thread's stack: every dword between here and
// the stack top that points into an executable object of a loaded module.
// Stale values show up too, but the innermost real callers come first.
void WriteStack(const char* tag) {
  PTIB tib = nullptr;
  PPIB pib = nullptr;
  if (DosGetInfoBlocks(&tib, &pib) != NO_ERROR || !tib) {
    return;
  }
  char marker = 0;
  const uintptr_t top = reinterpret_cast<uintptr_t>(tib->tib_pstacklimit);
  uintptr_t p = reinterpret_cast<uintptr_t>(&marker) & ~uintptr_t{3};
  char line[CCHMAXPATH + 96];
  int found = 0;
  for (; p + 4 <= top && found < 40; p += 4) {
    const ULONG value = *reinterpret_cast<const ULONG*>(p);
    if (value < 0x10000) {
      continue;
    }
    ULONG size = 1;
    ULONG flags = 0;
    if (DosQueryMem(reinterpret_cast<PVOID>(value), &size, &flags) !=
            NO_ERROR ||
        !(flags & PAG_EXECUTE) || !(flags & PAG_COMMIT)) {
      continue;
    }
    HMODULE hmod = NULLHANDLE;
    ULONG obj = 0;
    ULONG offset = 0;
    char module[CCHMAXPATH] = "";
    if (DosQueryModFromEIP(&hmod, &obj, sizeof(module), module, &offset,
                           value) != NO_ERROR ||
        !module[0]) {
      continue;
    }
    snprintf(line, sizeof(line), "OS2EXIT %s   %08lx: %08lx %s:%lu+%lx\n",
             tag, static_cast<unsigned long>(p),
             static_cast<unsigned long>(value), module,
             static_cast<unsigned long>(obj + 1),
             static_cast<unsigned long>(offset));
    Write(line);
    ++found;
  }
}

void OnExit() {
  g_exit_called.store(true);
  char line[96];
  snprintf(line, sizeof(line),
           "OS2EXIT exit() called on thread %lu; stack:\n", CurrentTid());
  Write(line);
  WriteStack("exit");
}

const char* SignalName(int sig) {
  switch (sig) {
    case SIGHUP: return "SIGHUP";
    case SIGINT: return "SIGINT";
    case SIGQUIT: return "SIGQUIT";
    case SIGABRT: return "SIGABRT";
    case SIGALRM: return "SIGALRM";
    case SIGTERM: return "SIGTERM";
    case SIGUSR1: return "SIGUSR1";
    case SIGUSR2: return "SIGUSR2";
#ifdef SIGXCPU
    case SIGXCPU: return "SIGXCPU";
#endif
#ifdef SIGXFSZ
    case SIGXFSZ: return "SIGXFSZ";
#endif
#ifdef SIGVTALRM
    case SIGVTALRM: return "SIGVTALRM";
#endif
#ifdef SIGPROF
    case SIGPROF: return "SIGPROF";
#endif
    default: return "signal";
  }
}

void OnSignal(int sig) {
  char line[128];
  snprintf(line, sizeof(line),
           "OS2EXIT %s (%d) arrived on thread %lu, default action ends the "
           "process; stack:\n",
           SignalName(sig), sig, CurrentTid());
  Write(line);
  WriteStack("signal");
  signal(sig, SIG_DFL);
  raise(sig);
}

VOID APIENTRY OnExitList(ULONG term_code) {
  static const char* const kCodes[] = {
      "normal exit (exit(), _exit() or DosExit)", "hard error",
      "trap", "killed by another process (DosKillProcess)",
      "unhandled exception"};
  char line[160];
  snprintf(line, sizeof(line),
           "OS2EXIT process ends: %s (termination code %lu)%s, on thread "
           "%lu\n",
           term_code < 5 ? kCodes[term_code] : "unknown",
           static_cast<unsigned long>(term_code),
           g_exit_called.load() ? " after exit()" : ", exit() was not called",
           CurrentTid());
  Write(line);
  if (!g_exit_called.load()) {
    WriteStack("exitlist");
  }
  DosExitList(EXLST_EXIT, nullptr);
}

}  // namespace

void InstallExitTracer(const std::string& process_type) {
  if (!process_type.empty() || !getenv("QTWEBENGINE_OS2_EXIT_TRACE")) {
    return;  // Opt-in, and browser process only.
  }
  if (g_installed.exchange(true)) {
    return;
  }
  atexit(OnExit);
  // Order 0x10: run before most other exit-list routines.
  DosExitList(EXLST_ADD | (0x10 << 8), OnExitList);
  // SIGPIPE is left alone: WebEngineContext ignores it. Faults (SIGSEGV,
  // SIGILL, SIGFPE, SIGBUS) are left to the trap handlers.
  const int signals[] = {
      SIGHUP, SIGQUIT, SIGABRT, SIGALRM, SIGTERM, SIGUSR1, SIGUSR2,
#ifdef SIGXCPU
      SIGXCPU,
#endif
#ifdef SIGXFSZ
      SIGXFSZ,
#endif
#ifdef SIGVTALRM
      SIGVTALRM,
#endif
#ifdef SIGPROF
      SIGPROF,
#endif
  };
  for (int sig : signals) {
    struct sigaction current;
    if (sigaction(sig, nullptr, &current) == 0 &&
        current.sa_handler == SIG_DFL) {
      signal(sig, OnSignal);
    }
  }
}

}  // namespace base::os2

// Chromium, V8 and Qt WebEngine end the process with _exit() in several
// places (Process::TerminateCurrentProcessImmediately(), V8's OS::Abort()
// and OS::ExitProcess(), ...); exit() and the exit list cannot show who did.
// This definition takes the place of kLIBC's _exit() for every call made
// from inside this module: with the tracer installed it logs the caller's
// stack, then it hands over to kLIBC's own _exit() in LIBCN0.
extern "C" void _exit(int code) {
  if (base::os2::g_installed.load()) {
    char line[96];
    snprintf(line, sizeof(line),
             "OS2EXIT _exit(%d) called on thread %lu; stack:\n", code,
             base::os2::CurrentTid());
    base::os2::Write(line);
    base::os2::WriteStack("_exit");
  }
  static void (*real_exit)(int) = nullptr;
  if (!real_exit) {
    HMODULE libc = NULLHANDLE;
    PFN proc = nullptr;
    if (DosQueryModuleHandle(const_cast<char*>("LIBCN0"), &libc) ==
            NO_ERROR &&
        DosQueryProcAddr(libc, 0, const_cast<char*>("__exit"), &proc) ==
            NO_ERROR) {
      real_exit = reinterpret_cast<void (*)(int)>(proc);
    }
  }
  if (real_exit) {
    real_exit(code);
  }
  DosExit(EXIT_PROCESS, static_cast<ULONG>(code));
  for (;;) {
  }
}
