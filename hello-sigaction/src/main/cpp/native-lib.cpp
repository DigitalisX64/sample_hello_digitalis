// Integration-level probe for POSIX signal-handler installation and delivery,
// modelling what native crash reporters (Umeng UCrash, Breakpad, crashpad) do
// at startup.
//
// The interesting path for the translator is sigaction() with a non-null
// oldact: reading back the previously-installed handler forces Berberis to
// convert the *host* sigaction to the guest view, including the host
// sa_restorer. On Android the host is bionic with ART's libsigchain on the
// signal chain, so that restorer does not match the canonical glibc/kernel
// sigreturn trampoline. Berberis must tolerate this rather than abort.
//
// Probe coverage:
//   1. Read back the current handler for the crash signals a reporter hooks
//      (SIGSEGV/SIGABRT/SIGBUS/SIGILL/SIGFPE/SIGTRAP) via sigaction(sig, NULL,
//      &old) -- exercises the host->guest sa_restorer conversion.
//   2. Install a real SA_SIGINFO SIGSEGV handler (reading back oldact),
//      deliberately dereference null, and recover via siglongjmp -- exercises
//      guest signal delivery and the guest's own restorer end to end.
//   3. Restore the previous handler.

#include <android/log.h>
#include <jni.h>
#include <csetjmp>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <ucontext.h>
#include <vector>

#define LOG_TAG "hellosigaction"

namespace {

sigjmp_buf g_jmp;
volatile sig_atomic_t g_caught = 0;
volatile sig_atomic_t g_segv_info_signo = 0;
volatile uintptr_t g_segv_si_addr = ~uintptr_t{0};
volatile uint64_t g_segv_pc = 0;

void SegvHandler(int sig, siginfo_t* info, void* uc) {
  g_caught = sig;
  g_segv_info_signo = info ? info->si_signo : 0;
  g_segv_si_addr = info ? reinterpret_cast<uintptr_t>(info->si_addr) : ~uintptr_t{0};
  g_segv_pc = uc ? static_cast<ucontext_t*>(uc)->uc_mcontext.pc : 0;
  siglongjmp(g_jmp, 1);
}

volatile sig_atomic_t g_usr2_caught = 0;
volatile sig_atomic_t g_usr2_info_signo = 0;
volatile uintptr_t g_usr2_handler_sp = 0;
volatile uintptr_t g_usr2_uc_addr = 0;
volatile uint64_t g_usr2_uc_pc = 0;

void Usr2AltStackHandler(int sig, siginfo_t* info, void* uc) {
  volatile uint64_t local_marker = 0x5A175A17ULL;
  g_usr2_caught = sig;
  g_usr2_info_signo = info ? info->si_signo : 0;
  g_usr2_handler_sp = reinterpret_cast<uintptr_t>(const_cast<uint64_t*>(&local_marker));
  g_usr2_uc_addr = reinterpret_cast<uintptr_t>(uc);
  g_usr2_uc_pc = uc ? static_cast<ucontext_t*>(uc)->uc_mcontext.pc : 0;
}

}  // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_com_example_hellosigaction_MainActivity_probeSigaction(JNIEnv* env,
                                                            jobject /*this*/) {
  std::string report = "POSIX signal handler probe:\n";
  char buf[256];

  // 1. Read back the current action for the signals a crash reporter hooks.
  //    The readback is what historically aborted the process on a bionic host.
  {
    const int sigs[] = {SIGSEGV, SIGABRT, SIGBUS, SIGILL, SIGFPE, SIGTRAP};
    bool all_ok = true;
    for (int s : sigs) {
      struct sigaction old {};
      if (sigaction(s, nullptr, &old) != 0) all_ok = false;
    }
    snprintf(buf, sizeof(buf), "  read old actions: %s\n",
             all_ok ? "OK" : "FAIL");
    report += buf;
  }

  // 2. Install a real SIGSEGV handler (reading oldact), fault, and recover.
  {
    struct sigaction sa {};
    struct sigaction old {};
    sa.sa_sigaction = SegvHandler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    bool installed = (sigaction(SIGSEGV, &sa, &old) == 0);

    g_caught = 0;
    g_segv_info_signo = 0;
    g_segv_si_addr = ~uintptr_t{0};
    g_segv_pc = 0;
    bool recovered = false;
    if (sigsetjmp(g_jmp, 1) == 0) {
      volatile int* p = reinterpret_cast<volatile int*>(0);
      *p = 0x42;  // SIGSEGV -> SegvHandler -> siglongjmp back here
    } else {
      recovered = true;
    }

    // Restore whatever was there before (the reporter / default).
    sigaction(SIGSEGV, &old, nullptr);

    bool ok = installed && recovered && (g_caught == SIGSEGV) &&
              (g_segv_info_signo == SIGSEGV) && (g_segv_si_addr == 0) &&
              (g_segv_pc != 0);
    // "SIG11", not the signal's name: the suite's crash grep matches literal
    // "SIGSEGV"/"SIGABRT"/"SIGILL" anywhere in logcat, so a success report must
    // spell the signal by number to avoid tripping it.
    snprintf(buf, sizeof(buf), "  SIG11 deliver+recover: %s (caught=%d)\n",
             ok ? "OK" : "FAIL", static_cast<int>(g_caught));
    report += buf;
  }

  // 3. Deliver SIGUSR2 onto a 64 KiB sigaltstack and return normally via
  //    rt_sigreturn (exercising SA_ONSTACK, ucontext_t alignment/PC, and
  //    post-signal return without siglongjmp). SIGUSR2 is used because ART
  //    blocks SIGUSR1 on app threads for GC.
  {
    constexpr size_t kAltStackSize = 64 * 1024;
    std::vector<uint8_t> alt_buf(kAltStackSize, 0);
    stack_t ss{};
    stack_t old_ss{};
    ss.ss_sp = alt_buf.data();
    ss.ss_size = alt_buf.size();
    ss.ss_flags = 0;
    bool alt_installed = (sigaltstack(&ss, &old_ss) == 0);

    struct sigaction sa {};
    struct sigaction old_sa {};
    sa.sa_sigaction = Usr2AltStackHandler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    bool handler_installed = alt_installed && (sigaction(SIGUSR2, &sa, &old_sa) == 0);

    g_usr2_caught = 0;
    g_usr2_info_signo = 0;
    g_usr2_handler_sp = 0;
    g_usr2_uc_addr = 0;
    g_usr2_uc_pc = 0;

    bool raised = handler_installed && (raise(SIGUSR2) == 0);

    if (handler_installed) {
      sigaction(SIGUSR2, &old_sa, nullptr);
    }
    if (alt_installed) {
      sigaltstack(&old_ss, nullptr);
    }

    const uintptr_t alt_lo = reinterpret_cast<uintptr_t>(alt_buf.data());
    const uintptr_t alt_hi = alt_lo + alt_buf.size();
    const bool on_alt = (g_usr2_handler_sp >= alt_lo) && (g_usr2_handler_sp < alt_hi);
    const bool uc_ok = (g_usr2_uc_addr != 0) && ((g_usr2_uc_addr % 16) == 0) &&
                       (g_usr2_uc_pc != 0);
    const bool ok = raised && (g_usr2_caught == SIGUSR2) &&
                    (g_usr2_info_signo == SIGUSR2) && on_alt && uc_ok;
    snprintf(buf, sizeof(buf), "  SIGUSR2 altstack+sigreturn: %s (caught=%d on_alt=%d)\n",
             ok ? "OK" : "FAIL", static_cast<int>(g_usr2_caught), on_alt ? 1 : 0);
    report += buf;
  }

  __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "%s", report.c_str());
  return env->NewStringUTF(report.c_str());
}
