// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Records in the log how the browser process ends. Some sites (LinkedIn)
// make it disappear with no trap, no POPUPLOG entry and no log message, so
// this reports which of these happened, with the code on the stack:
//  - exit() was called (atexit handler; the caller is on the stack),
//  - _exit() was called from code in this module (Chromium, V8, Qt WebEngine;
//    see the _exit() definition at the end),
//  - a signal whose default action ends the process arrived, with the
//    sender's pid (the handler logs, then re-raises it with the default
//    action; kLIBC then ends the process with DosExit(EXIT_PROCESS, 127)),
//  - which signals have a handler or are ignored, at start;
//    a handler installed earlier (Dooble's main() has one that only calls
//    _Exit(signal)) is wrapped: the signal is logged first, and for fault
//    signals the handler is skipped so the trap reaches POPUPLOG/exceptq,
//  - which thread ends the process, with its registers and stack (a watcher
//    thread catches XCPT_ASYNC_PROCESS_TERMINATE; this also covers code
//    outside this module, such as kLIBC, Qt or the application),
//  - kill() calls from this module (any process), with the stack when they
//    target this process (a SIGKILL ends it with no other trace),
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
#include <algorithm>
#include <iterator>

#include <errno.h>
#include <sys/types.h>

#include <unistd.h>

#include "base/os2/os2_toolkit.h"

namespace base::os2 {

namespace {

std::atomic<bool> g_installed{false};
std::atomic<bool> g_exit_called{false};

void WriteSignalDispositions(const char* when);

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
// Logs the code addresses among |count| stack words that were read from
// |address| on (|words| may be a copy of that stack).
void WriteStackWords(const char* tag,
                     const ULONG* words,
                     size_t count,
                     uintptr_t address) {
  char line[CCHMAXPATH + 96];
  int found = 0;
  for (size_t i = 0; i < count && found < 40; ++i) {
    const uintptr_t p = address + i * 4;
    const ULONG value = words[i];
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

void WriteStackRange(const char* tag, uintptr_t p, uintptr_t top) {
  p &= ~uintptr_t{3};
  if (top > p) {
    WriteStackWords(tag, reinterpret_cast<const ULONG*>(p), (top - p) / 4, p);
  }
}

// The ending thread's stack, copied while that thread is suspended.
ULONG g_ender_stack[16 * 1024];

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
  // While the thread is suspended, do nothing that takes a kLIBC lock: it may
  // hold one. When it ends the process from a signal it holds the signal
  // mutex, so sigaction() here blocked for ever, with the thread (Dooble's
  // PM thread) suspended: the whole desktop hung. Copy its stack with plain
  // memory reads and system calls only, resume it, then log the copy.
  // Signal dispositions are not logged at the end for the same reason.
  size_t count = 0;
  uintptr_t esp = 0;
  if (context_rc == NO_ERROR && context.ctx_RegEsp) {
    esp = context.ctx_RegEsp & ~uintptr_t{3};
    const uintptr_t top = CommittedEnd(esp, 256 * 1024);
    if (top > esp) {
      count = std::min<size_t>((top - esp) / 4, std::size(g_ender_stack));
      memcpy(g_ender_stack, reinterpret_cast<const void*>(esp), count * 4);
    }
  }
  if (suspend_rc == NO_ERROR) {
    DosResumeThread(tid);
  }
  snprintf(line, sizeof(line),
           "OS2EXIT thread %lu: suspend rc=%lu context rc=%lu eip=%08lx "
           "esp=%08lx ebp=%08lx; stack:\n",
           static_cast<unsigned long>(tid),
           static_cast<unsigned long>(suspend_rc),
           static_cast<unsigned long>(context_rc), context.ctx_RegEip,
           context.ctx_RegEsp, context.ctx_RegEbp);
  Write(line);
  WriteStackWords("ender", g_ender_stack, count, esp);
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
  // kLIBC numbering (sys/signal.h).
  static const char* const kNames[] = {
      "0",       "SIGHUP",  "SIGINT",    "SIGQUIT", "SIGILL",  "SIGTRAP",
      "SIGABRT", "SIGEMT",  "SIGFPE",    "SIGKILL", "SIGBUS",  "SIGSEGV",
      "SIGSYS",  "SIGPIPE", "SIGALRM",   "SIGTERM", "SIGURG",  "SIGSTOP",
      "SIGTSTP", "SIGCONT", "SIGCHLD",   "SIGTTIN", "SIGTTOU", "SIGIO",
      "SIGXCPU", "SIGXFSZ", "SIGVTALRM", "SIGPROF", "SIGWINCH", "SIGINFO",
      "SIGUSR1", "SIGUSR2", "SIGBREAK"};
  if (sig >= 0 && sig < static_cast<int>(std::size(kNames))) {
    return kNames[sig];
  }
  return "SIGRT";
}

// Whether kLIBC's default action for |sig| ends the process and a handler
// can be installed for it. Left out: SIGKILL and SIGSTOP (cannot be
// caught), signals whose default is to ignore, stop or continue, and the
// fault signals (SIGILL, SIGTRAP, SIGFPE, SIGBUS, SIGSEGV), which must stay
// at the default so that a real fault still reaches the trap handlers.
bool IsTracedSignal(int sig) {
  switch (sig) {
    case SIGKILL: case SIGSTOP:
    case SIGILL: case SIGTRAP: case SIGFPE: case SIGBUS: case SIGSEGV:
    case SIGURG: case SIGTSTP: case SIGCONT: case SIGCHLD: case SIGTTIN:
    case SIGTTOU: case SIGIO: case SIGWINCH:
      return false;
    default:
      return sig > 0 && sig < NSIG;
  }
}

void OnSignal(int sig, siginfo_t* info, void*) {
  char line[192];
  snprintf(line, sizeof(line),
           "OS2EXIT %s (%d) arrived on thread %lu from pid %d (si_code %d), "
           "default action ends the process; stack:\n",
           SignalName(sig), sig, CurrentTid(), info ? info->si_pid : -1,
           info ? info->si_code : 0);
  Write(line);
  WriteStack("signal");
  signal(sig, SIG_DFL);
  raise(sig);
}

// Writes "MODULE:obj+offset" for |address| into |out|, or "?".
void DescribeAddress(uintptr_t address, char* out, size_t size) {
  HMODULE hmod = NULLHANDLE;
  ULONG obj = 0;
  ULONG offset = 0;
  char module[CCHMAXPATH] = "";
  if (address &&
      DosQueryModFromEIP(&hmod, &obj, sizeof(module), module, &offset,
                         address) == NO_ERROR &&
      module[0]) {
    snprintf(out, size, "%s:%lu+%lx", module,
             static_cast<unsigned long>(obj + 1),
             static_cast<unsigned long>(offset));
  } else {
    snprintf(out, size, "?");
  }
}

bool IsFaultSignal(int sig) {
  return sig == SIGSEGV || sig == SIGILL || sig == SIGFPE || sig == SIGBUS ||
         sig == SIGTRAP;
}

// Handlers that were installed before the tracer (by the application, e.g.
// Dooble's main() installs one for SIGABRT, SIGFPE, SIGILL, SIGINT, SIGSEGV
// and SIGTERM that only calls _Exit(signal), which ends the process with
// no trace at all, real faults included).
struct sigaction g_previous[NSIG];

void OnForeignSignal(int sig, siginfo_t* info, void* context) {
  char handler[CCHMAXPATH + 32];
  const struct sigaction& previous = g_previous[sig];
  DescribeAddress(
      (previous.sa_flags & SA_SIGINFO)
          ? reinterpret_cast<uintptr_t>(previous.sa_sigaction)
          : reinterpret_cast<uintptr_t>(previous.sa_handler),
      handler, sizeof(handler));
  char fault[CCHMAXPATH + 32];
  DescribeAddress(info ? reinterpret_cast<uintptr_t>(info->si_addr) : 0,
                  fault, sizeof(fault));
  char line[CCHMAXPATH * 2 + 256];
  snprintf(line, sizeof(line),
           "OS2EXIT %s (%d) arrived on thread %lu from pid %d (si_code %d, "
           "si_addr %p %s); the application's handler at %s %s; stack:\n",
           SignalName(sig), sig, CurrentTid(), info ? info->si_pid : -1,
           info ? info->si_code : 0, info ? info->si_addr : nullptr, fault,
           handler,
           IsFaultSignal(sig) ? "is skipped so the fault reaches the trap "
                                "handlers (POPUPLOG, exceptq)"
                              : "runs next");
  Write(line);
  WriteStack("signal");
  if (IsFaultSignal(sig)) {
    // Back to kLIBC's default, then return: a real fault happens again on
    // the same instruction and now ends as a normal trap with a report.
    signal(sig, SIG_DFL);
    return;
  }
  if (previous.sa_flags & SA_SIGINFO) {
    previous.sa_sigaction(sig, info, context);
  } else if (previous.sa_handler != SIG_DFL && previous.sa_handler != SIG_IGN) {
    previous.sa_handler(sig);
  }
}

// Logs the signals that are not at their default action (a handler, or
// ignored), other than our own handler.
void WriteSignalDispositions(const char* when) {
  char line[640];
  int used = snprintf(line, sizeof(line),
                      "OS2EXIT signals not at default %s:", when);
  for (int sig = 1; sig < NSIG && used < static_cast<int>(sizeof(line)) - 40;
       ++sig) {
    struct sigaction current;
    if (sigaction(sig, nullptr, &current) != 0) {
      continue;
    }
    const bool ours = (current.sa_flags & SA_SIGINFO) &&
                      (current.sa_sigaction == OnSignal ||
                       current.sa_sigaction == OnForeignSignal);
    if (ours || current.sa_handler == SIG_DFL) {
      continue;
    }
    used += snprintf(line + used, sizeof(line) - used, " %s=%s",
                     SignalName(sig),
                     current.sa_handler == SIG_IGN ? "ignored" : "handler");
  }
  snprintf(line + used, sizeof(line) - used, "\n");
  Write(line);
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

// Always on, in the browser process: an application handler for a fault
// signal (Dooble's main() installs one that only calls _Exit(signal)) turns
// every crash into a silent exit with no trap report. Put the default back
// for those, so kLIBC reports the trap and exceptq writes a .TRP file.
// Handlers for other signals (SIGINT, SIGTERM, SIGABRT) are left alone.
void RestoreDefaultFaultSignals() {
  static const int kFaultSignals[] = {SIGSEGV, SIGILL, SIGFPE, SIGBUS};
  for (const int sig : kFaultSignals) {
    struct sigaction current;
    if (sigaction(sig, nullptr, &current) == 0 &&
        current.sa_handler != SIG_DFL && current.sa_handler != SIG_IGN) {
      signal(sig, SIG_DFL);
    }
  }
}

void InstallExitTracer(const std::string& process_type) {
  if (!process_type.empty()) {
    return;  // Browser process only.
  }
  if (!getenv("QTWEBENGINE_OS2_EXIT_TRACE")) {
    // Not tracing: no logging, but still let crashes be reported. (With the
    // trace on, the handlers are wrapped below instead, which logs first.)
    RestoreDefaultFaultSignals();
    return;
  }
  if (g_installed.exchange(true)) {
    return;
  }
  atexit(OnExit);
  // A kLIBC thread, so snprintf() and friends work on it.
  _beginthread(WatcherThread, nullptr, 64 * 1024, nullptr);
  // Order 0x10: run before most other exit-list routines.
  DosExitList(EXLST_ADD | (0x10 << 8), OnExitList);
  WriteSignalDispositions("at start");
  for (int sig = 1; sig < NSIG; ++sig) {
    if (sig == SIGKILL || sig == SIGSTOP) {
      continue;
    }
    struct sigaction current;
    if (sigaction(sig, nullptr, &current) != 0 ||
        current.sa_handler == SIG_IGN) {
      continue;
    }
    const bool is_default = current.sa_handler == SIG_DFL;
    if (is_default && !IsTracedSignal(sig)) {
      continue;
    }
    if (!is_default) {
      g_previous[sig] = current;
    }
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = is_default ? OnSignal : OnForeignSignal;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    sigaction(sig, &action, nullptr);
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
