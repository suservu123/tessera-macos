#include "compiler_guard.hpp"

#include <csetjmp>
#include <csignal>
#include <cstdio>
#include <mutex>

namespace d3d12mtl::backend {

namespace {

struct GuardFrame {
  sigjmp_buf env;
  GuardFrame *prev = nullptr;
  volatile sig_atomic_t caught_sig = 0;
};

thread_local GuardFrame *tl_guard_top = nullptr;
struct sigaction g_prev_sig[32] = {};
std::once_flag g_guard_once;

void compiler_signal_handler(int sig, siginfo_t *si, void *uc) {
  if (GuardFrame *top = tl_guard_top) {
    top->caught_sig = sig;
    siglongjmp(top->env, 1);
  }
  struct sigaction &prev = g_prev_sig[sig & 31];
  if (prev.sa_flags & SA_SIGINFO) {
    if (prev.sa_sigaction) {
      prev.sa_sigaction(sig, si, uc);
      return;
    }
  } else if (prev.sa_handler != SIG_DFL && prev.sa_handler != SIG_IGN && prev.sa_handler != nullptr) {
    prev.sa_handler(sig);
    return;
  }
  signal(sig, SIG_DFL);
  raise(sig);
}

}

void install_compiler_guard() {
  std::call_once(g_guard_once, [] {
    struct sigaction sa = {};
    sa.sa_sigaction = compiler_signal_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    for (int s : {SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGTRAP}) {
      sigaction(s, &sa, &g_prev_sig[s & 31]);
    }
  });
}

bool run_compiler_guarded(const std::function<bool()> &fn, std::string &error_out, const char *what,
                          bool *out_faulted) {
  if (out_faulted) *out_faulted = false;
  install_compiler_guard();
  GuardFrame frame;
  frame.prev = tl_guard_top;
  tl_guard_top = &frame;
  bool ok = false;
  if (sigsetjmp(frame.env, 1) == 0) {
    ok = fn();
  } else {
    if (out_faulted) *out_faulted = true;
    char buf[160];
    snprintf(buf, sizeof(buf), "%s faulted with signal %d", what ? what : "shader compiler", (int)frame.caught_sig);
    error_out = buf;
    ok = false;
  }
  tl_guard_top = frame.prev;
  return ok;
}

}
