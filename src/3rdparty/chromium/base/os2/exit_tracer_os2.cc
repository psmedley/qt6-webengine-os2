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
//  - which thread ends the process, with its registers and stack (a watcher
//    thread catches XCPT_ASYNC_PROCESS_TERMINATE; this also covers code
//    outside this module, such as kLIBC, Qt or the application),
//  - kill() calls from this module (any process), with the stack when they
//    target this process (a SIGKILL ends it with no other trace),
//  - optionally (QTWEBENGINE_OS2_EXIT_DUMP), one process dump at the first
//    unexplained exit, refused kill() or kill() of the calling process,
//  - the process ended any other way (OS/2 exit list: DosExit, _exit(),
//    DosKillProcess from another process, an unhandled trap).
// Writes go straight to handle 2 with DosWrite: these paths may run while
// the C runtime or Chromium's logging is half torn down.

#include "base/os2/exit_tracer_os2.h"

#include <process.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>

#include <errno.h>
#include <sys/types.h>

#include <unistd.h>

#include "base/os2/os2_toolkit.h"

namespace base::os2 {

namespace {

std::atomic<bool> g_installed{false};
std::atomic<bool> g_exit_called{false};
std::atomic<bool> g_underscore_exit_called{false};
std::atomic<bool> g_dumped{false};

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

// With QTWEBENGINE_OS2_EXIT_DUMP set, takes one process dump of this
// process (the first event only): with the command in
// QTWEBENGINE_OS2_HANGDUMP_CMD (run by cmd.exe, "%p" becomes the process
// id, e.g. "pdumpctl f d dooble c:\Dumps"), else, or when that command
// cannot be started, with DosDumpProcess().
void MaybeDump(const char* why) {
  if (!getenv("QTWEBENGINE_OS2_EXIT_DUMP") || g_dumped.exchange(true)) {
    return;
  }
  const int pid = getpid();
  char line[512];
  const char* cmd_env = getenv("QTWEBENGINE_OS2_HANGDUMP_CMD");
  if (cmd_env && *cmd_env) {
    char cmd[400];
    size_t out = 0;
    for (const char* in = cmd_env; *in && out + 12 < sizeof(cmd); ++in) {
      if (in[0] == '%' && in[1] == 'p') {
        out += snprintf(cmd + out, sizeof(cmd) - out, "%d", pid);
        ++in;
      } else {
        cmd[out++] = *in;
      }
    }
    cmd[out] = 0;
    snprintf(line, sizeof(line), "OS2EXIT dump (%s): running %s\n", why, cmd);
    Write(line);
    const int rc = spawnlp(P_WAIT, "cmd.exe", "cmd.exe", "/c", cmd, nullptr);
    snprintf(line, sizeof(line), "OS2EXIT dump command returned %d\n", rc);
    Write(line);
    if (rc != -1) {
      return;
    }
  }
  const ULONG rc = DosDumpProcess(DDP_PERFORMPROCDUMP, 0, pid);
  snprintf(line, sizeof(line),
           "OS2EXIT dump (%s): DosDumpProcess(pid %d) rc=%lu\n", why, pid,
           static_cast<unsigned long>(rc));
  Write(line);
}

// Return addresses on this thread's stack: every dword between here and
// the stack top that points into an executable object of a loaded module.
// Stale values show up too, but the innermost real callers come first.
void WriteStackRange(const char* tag, uintptr_t p, uintptr_t top) {
  p &= ~uintptr_t{3};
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

void WriteStack(const char* tag) {
  PTIB tib = nullptr;
  PPIB pib = nullptr;
  if (DosGetInfoBlocks(&tib, &pib) != NO_ERROR || !tib) {
    return;
  }
  char marker = 0;
  WriteStackRange(tag, reinterpret_cast<uintptr_t>(&marker),
                  reinterpret_cast<uintptr_t>(tib->tib_pstacklimit));
}

// End of the committed memory that starts at |p| (a thread's stack above
// its ESP), at most |limit| bytes on.
uintptr_t CommittedEnd(uintptr_t p, uintptr_t limit) {
  const uintptr_t end = p + limit;
  while (p < end) {
    ULONG size = end - p;
    ULONG flags = 0;
    if (DosQueryMem(reinterpret_cast<PVOID>(p), &size, &flags) != NO_ERROR ||
        !(flags & PAG_COMMIT) || !(flags & PAG_READ) || !size) {
      break;
    }
    p += size;
  }
  return p < end ? p : end;
}

// When any thread ends the process (DosExit(EXIT_PROCESS), also from code
// outside this module such as kLIBC, Qt or the application, or when thread
// 1 ends), every other thread gets XCPT_ASYNC_PROCESS_TERMINATE with the id
// of that thread. This otherwise idle thread catches it, then suspends that
// thread and logs its registers and stack.
ULONG APIENTRY OnWatcherException(PEXCEPTIONREPORTRECORD report,
                                  PEXCEPTIONREGISTRATIONRECORD,
                                  PCONTEXTRECORD,
                                  PVOID) {
  if (report->ExceptionNum != XCPT_ASYNC_PROCESS_TERMINATE) {
    return XCPT_CONTINUE_SEARCH;
  }
  const TID tid = static_cast<TID>(report->ExceptionInfo[0]);
  char line[160];
  snprintf(line, sizeof(line),
           "OS2EXIT thread %lu is ending the process (seen by the watcher "
           "thread %lu)\n",
           static_cast<unsigned long>(tid), CurrentTid());
  Write(line);
  if (tid == CurrentTid()) {
    return XCPT_CONTINUE_SEARCH;
  }
  const APIRET suspend_rc = DosSuspendThread(tid);
  CONTEXTRECORD context;
  memset(&context, 0, sizeof(context));
  context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
  const APIRET context_rc = DosQueryThreadContext(tid, CONTEXT_FULL, &context);
  snprintf(line, sizeof(line),
           "OS2EXIT thread %lu: suspend rc=%lu context rc=%lu eip=%08lx "
           "esp=%08lx ebp=%08lx; stack:\n",
           static_cast<unsigned long>(tid),
           static_cast<unsigned long>(suspend_rc),
           static_cast<unsigned long>(context_rc), context.ctx_RegEip,
           context.ctx_RegEsp, context.ctx_RegEbp);
  Write(line);
  if (context_rc == NO_ERROR && context.ctx_RegEsp) {
    const uintptr_t esp = context.ctx_RegEsp;
    WriteStackRange("ender", esp, CommittedEnd(esp, 256 * 1024));
  }
  // Not for the normal ways out (exit(), our _exit()), which log their
  // own caller: only for an exit nothing else explains.
  if (!g_exit_called.load() && !g_underscore_exit_called.load()) {
    MaybeDump("process ending");
  }
  if (suspend_rc == NO_ERROR) {
    DosResumeThread(tid);
  }
  return XCPT_CONTINUE_SEARCH;
}

void WatcherThread(void*) {
  EXCEPTIONREGISTRATIONRECORD registration = {nullptr, OnWatcherException};
  DosSetExceptionHandler(&registration);
  HEV never = NULLHANDLE;
  DosCreateEventSem(nullptr, &never, 0, FALSE);
  for (;;) {
    DosWaitEventSem(never, SEM_INDEFINITE_WAIT);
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
  // A kLIBC thread, so snprintf() and friends work on it.
  _beginthread(WatcherThread, nullptr, 64 * 1024, nullptr);
  // Order 0x10: run before most other exit-list routines.
  DosExitList(EXLST_ADD | (0x10 << 8), OnExitList);
  // SIGPIPE is left alone: WebEngineContext ignores it. Faults (SIGSEGV,
  // SIGILL, SIGFPE, SIGBUS) are left to the trap handlers.
  const int signals[] = {
      SIGHUP, SIGINT,
#ifdef SIGBREAK
      SIGBREAK,
#endif
      SIGQUIT, SIGABRT, SIGALRM, SIGTERM, SIGUSR1, SIGUSR2,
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
  base::os2::g_underscore_exit_called.store(true);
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

// kLIBC delivers a signal to its target as an exception on thread 1, whose
// handler then applies the default action: for SIGKILL, which no handler
// can catch, that ends the process with termination code 0 and no trace.
// This definition takes the place of kLIBC's kill() for calls from inside
// this module. It refuses pid <= 0 (a process group or all processes). With
// QTWEBENGINE_OS2_EXIT_TRACE set (in any process) it logs each call, with
// the stack when it targets this process, then hands over to kLIBC's kill()
// in LIBCN0.
extern "C" int kill(pid_t pid, int sig) {
  static const bool trace = getenv("QTWEBENGINE_OS2_EXIT_TRACE") != nullptr;
  // Chromium only ever signals single child processes. pid 0 (an unset
  // ProcessHandle) or a negative pid would signal a whole process group,
  // the browser included, or every process: refuse it, always.
  if (pid <= 0) {
    char line[160];
    snprintf(line, sizeof(line),
             "OS2EXIT pid %d thread %lu: refused kill(%d, %d); stack:\n",
             static_cast<int>(getpid()), base::os2::CurrentTid(),
             static_cast<int>(pid), sig);
    base::os2::Write(line);
    base::os2::WriteStack("kill");
    base::os2::MaybeDump("refused kill");
    errno = EINVAL;
    return -1;
  }
  if (trace) {
    const pid_t self = getpid();
    const bool at_self = pid == self;
    char line[160];
    snprintf(line, sizeof(line),
             "OS2EXIT pid %d thread %lu: kill(%d, %d)%s\n",
             static_cast<int>(self), base::os2::CurrentTid(),
             static_cast<int>(pid), sig,
             at_self ? " TARGETS THIS PROCESS; stack:" : "");
    base::os2::Write(line);
    if (at_self) {
      base::os2::WriteStack("kill");
      base::os2::MaybeDump("kill of this process");
    }
  }
  static int (*real_kill)(pid_t, int) = nullptr;
  if (!real_kill) {
    HMODULE libc = NULLHANDLE;
    PFN proc = nullptr;
    if (DosQueryModuleHandle(const_cast<char*>("LIBCN0"), &libc) ==
            NO_ERROR &&
        DosQueryProcAddr(libc, 0, const_cast<char*>("__std_kill"), &proc) ==
            NO_ERROR) {
      real_kill = reinterpret_cast<int (*)(pid_t, int)>(proc);
    }
  }
  if (!real_kill) {
    errno = ENOSYS;
    return -1;
  }
  return real_kill(pid, sig);
}
