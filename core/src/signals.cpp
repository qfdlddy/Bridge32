// Guest signal delivery: frames, sigreturn, faults turned into signals, and forwarding of
// asynchronous host signals to the guest thread they arrive on.
#include <sched.h>
#include <signal.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "zb/log.h"
#include "zb/process.h"
#include "zb/runtime_report.h"
#include "zb/syscalls.h"

#if defined(__aarch64__)
extern "C" {
__attribute__((visibility("hidden"))) extern const char zb_irq_syscall_start[];
__attribute__((visibility("hidden"))) extern const char zb_irq_syscall_end[];
__attribute__((visibility("hidden"))) extern const char zb_irq_syscall_eintr[];
}
#endif

namespace zb {

namespace {

#if defined(__aarch64__)
// If a signal arrives inside zb_interruptible_syscall6's pre-svc window [start, end), redirect
// the saved PC to zb_irq_syscall_eintr so the thread returns -EINTR instead of sleeping in svc #0
// with a missed wakeup.
void maybe_redirect_interruptible_syscall(void* uctx) {
    if (uctx == nullptr) return;
    auto* uc = static_cast<ucontext_t*>(uctx);
    const auto pc = static_cast<std::uintptr_t>(uc->uc_mcontext.pc);
    const auto start = reinterpret_cast<std::uintptr_t>(&zb_irq_syscall_start[0]);
    const auto end = reinterpret_cast<std::uintptr_t>(&zb_irq_syscall_end[0]);
    if (pc >= start && pc < end) {
        uc->uc_mcontext.pc = reinterpret_cast<std::uintptr_t>(&zb_irq_syscall_eintr[0]);
    }
}
#else
void maybe_redirect_interruptible_syscall(void*) {}
#endif

// Kernel sigaction flags (identical on arm and arm64).
constexpr std::uint32_t kSaSiginfo = 0x00000004;
constexpr std::uint32_t kSaRestorer = 0x04000000;
constexpr std::uint32_t kSaOnstack = 0x08000000;
constexpr std::uint32_t kSaRestart = 0x10000000;
constexpr std::uint32_t kSaNodefer = 0x40000000;
constexpr std::uint32_t kSaResethand = 0x80000000;
constexpr std::uint32_t kSigDfl = 0;
constexpr std::uint32_t kSigIgn = 1;
constexpr std::int32_t kSsOnstack = 1;
constexpr std::int32_t kSsDisable = 2;
constexpr std::uint32_t kSsAutodisarm = 0x80000000u;

constexpr std::uint32_t kCpsrUserMode = 0x10;
constexpr std::uint32_t kCpsrThumb = 0x20;
constexpr std::uint32_t kCpsrEndian = 0x200;
constexpr std::uint32_t kCpsrItMask = 0x0600FC00;
// Bits user code may restore through sigreturn: NZCVQ, GE, IT, T.
constexpr std::uint32_t kCpsrUserRestorable = 0xF80F0000 | kCpsrItMask | kCpsrThumb;

// zbrun's own layout inside uc_regspace: magic, 64 extension-register words, fpscr.
constexpr std::uint32_t kVfpFrameMagic = 0x5A425646;
constexpr std::size_t kVfpWords = 64;

constexpr std::uint64_t kUnblockable = (1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1));

constexpr int kForwardedHostSignals[] = {SIGALRM, SIGPIPE, SIGUSR1, SIGUSR2, SIGCHLD,
                                         SIGWINCH, SIGURG, SIGVTALRM, SIGPROF, SIGIO};

thread_local GuestThread* t_current_thread = nullptr;
// Receives process-directed host signals that land on a thread running no guest code. Inside an
// app process the kernel may pick any ART thread for them (a guest thread may have the signal
// blocked on the host), so dropping them there loses SIGALRM from setitimer and the like.
std::atomic<GuestThread*> g_process_signal_target{nullptr};
// Forwarding handlers currently between acquiring g_process_signal_target and finishing their use
// of it. clear_process_signal_target() waits for this to reach zero before returning, so the
// caller may free the retired thread. Handlers use it, so it must never take a lock.
std::atomic<std::uint32_t> g_target_readers{0};
static_assert(std::atomic<GuestThread*>::is_always_lock_free);
static_assert(std::atomic<std::uint32_t>::is_always_lock_free);

std::uint64_t sig_bit(int sig) {
    return 1ULL << (sig - 1);
}

bool default_ignored(int sig) {
    return sig == SIGCHLD || sig == SIGCONT || sig == SIGURG || sig == SIGWINCH;
}

void forward_host_signal(int sig, siginfo_t* info, void* uctx) {
    const int saved_errno = errno;
    g::siginfo32 guest{};
    guest.si_signo = sig;
    if (info != nullptr) {
        guest.si_code = info->si_code;
        guest.fields[0] = static_cast<std::uint32_t>(info->si_pid);
        guest.fields[1] = static_cast<std::uint32_t>(info->si_uid);
    }
    // This thread's own guest thread cannot be freed while a handler on this thread runs: its owner
    // clears t_current_thread in normal context on this same thread, after every handler returns.
    if (GuestThread* thread = t_current_thread) {
        thread->post_signal(guest);
        maybe_redirect_interruptible_syscall(uctx);
        errno = saved_errno;
        return;
    }
    // Register as a reader BEFORE loading the target. clear_process_signal_target() unpublishes the
    // pointer first and then waits for readers, so any handler that could have seen the old value
    // is already counted when it looks at the counter.
    g_target_readers.fetch_add(1, std::memory_order_seq_cst);
    if (GuestThread* thread = g_process_signal_target.load(std::memory_order_seq_cst)) thread->post_signal(guest);
    g_target_readers.fetch_sub(1, std::memory_order_seq_cst);
    errno = saved_errno;
}

}  // namespace

void Process::set_current_thread(GuestThread* thread) {
    t_current_thread = thread;
}

GuestThread* Process::current_thread() {
    return t_current_thread;
}

void Process::set_process_signal_target(GuestThread* thread) {
    // A published target must be retired through clear_process_signal_target() before another one
    // replaces it; overwriting it here would skip the reader wait for the old thread.
    g_process_signal_target.store(thread, std::memory_order_seq_cst);
}

// Invariant: when this returns, no forwarding handler holds `thread` or can still acquire it, so
// the caller may destroy it. Handlers increment g_target_readers before loading the target; after
// the compare-exchange, every handler that loaded `thread` is counted until it has finished
// post_signal(), and later handlers load nullptr.
//
// The wait runs in normal context and never inside forward_host_signal. A forwarding handler that
// interrupts the waiting thread runs to completion (including its decrement) before the wait
// resumes, so the waiter never waits for itself and the forwarded signals need not be blocked. On
// the Process runner thread t_current_thread is still set here, so its own handlers do not even
// touch the counter.
void Process::clear_process_signal_target(GuestThread* thread) {
    GuestThread* expected = thread;
    if (!g_process_signal_target.compare_exchange_strong(expected, nullptr, std::memory_order_seq_cst)) return;
    // Readers only span one post_signal() call (a few atomic ops and a futex wake): spin briefly,
    // then yield, then sleep with a capped backoff so a descheduled reader does not burn a core.
    for (unsigned attempt = 0; g_target_readers.load(std::memory_order_seq_cst) != 0; ++attempt) {
        if (attempt < 64) continue;
        if (attempt < 1024) {
            sched_yield();
            continue;
        }
        const unsigned shift = attempt - 1024 < 10 ? attempt - 1024 : 10;
        const timespec pause{0, static_cast<long>(1000u << shift)};  // 1 us .. ~1 ms
        nanosleep(&pause, nullptr);
    }
}

int host_interrupt_signal() {
    static const int sig = [] {
        if (const char* name = std::getenv("ZB_INTERRUPT_SIGNAL")) {
            const int chosen = std::atoi(name);
            if (chosen >= SIGRTMIN && chosen <= SIGRTMAX) return chosen;
        }
        // The highest real-time signal: bionic and the ART runtime take theirs from the bottom of
        // the range (POSIX timers, debuggerd, the profiler).
        return SIGRTMAX;
    }();
    return sig;
}

void interrupt_handler(int, siginfo_t*, void* uctx) {
    maybe_redirect_interruptible_syscall(uctx);
}

void Process::install_host_signal_forwarding() {
    // Install the interrupt handler BEFORE forwarding host signals so a forwarded signal that
    // triggers post_signal() -> interrupt() never delivers host_interrupt_signal() with SIG_DFL.
    struct sigaction interrupt;
    std::memset(&interrupt, 0, sizeof interrupt);
    interrupt.sa_sigaction = interrupt_handler;
    interrupt.sa_flags = SA_SIGINFO;  // no SA_RESTART: the point is to end the syscall with EINTR
    sigemptyset(&interrupt.sa_mask);
    sigaction(host_interrupt_signal(), &interrupt, nullptr);

    struct sigaction sa;
    std::memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = forward_host_signal;
    sa.sa_flags = SA_SIGINFO;  // no SA_RESTART: blocked host syscalls return EINTR to the guest
    sigemptyset(&sa.sa_mask);
    for (int sig : kForwardedHostSignals) sigaction(sig, &sa, nullptr);
}

bool Process::dispatch_pending_signals(GuestThread& thread) {
    g::siginfo32 info;
    while (thread.take_signal(thread.sigmask.load(std::memory_order_acquire), info)) {
        if (!deliver_signal(thread, info, false)) {
            log("guest terminated by signal %d", info.si_signo);
            request_exit(128 + info.si_signo);
            return false;
        }
    }
    if (thread.syscall_restartable) {
        // Only ignored signals were drained (no handler ran and cleared syscall_restartable):
        // restart the interrupted syscall transparently so ignored signals never surface EINTR.
        if (!exiting_.load(std::memory_order_acquire)) {
            auto& regs = thread.regs();
            for (unsigned i = 0; i < 8; ++i) regs[i] = thread.restart_regs[i];
            regs[15] = thread.restart_pc;
        }
        thread.syscall_restartable = false;
    }
    if (thread.saved_sigmask.has_value()) {
        thread.sigmask.store(*thread.saved_sigmask, std::memory_order_release);
        thread.saved_sigmask.reset();
    }
    return true;
}

bool Process::deliver_fault(GuestThread& thread, const Stop& stop) {
    g::siginfo32 info{};
    if (stop.kind == StopKind::MemoryFault) {
        info.si_signo = SIGSEGV;
        info.si_code = mem_.accessible(stop.fault_addr, 1, 0) ? SEGV_ACCERR : SEGV_MAPERR;
        info.fields[0] = stop.fault_addr;
    } else if (stop.exception == Dynarmic::A32::Exception::NoExecuteFault) {
        info.si_signo = SIGSEGV;
        info.si_code = mem_.accessible(stop.pc, 1, 0) ? SEGV_ACCERR : SEGV_MAPERR;
        info.fields[0] = stop.pc;
        thread.regs()[15] = stop.pc;
    } else {
        const bool breakpoint = stop.exception == Dynarmic::A32::Exception::Breakpoint;
        if (!breakpoint) {
            // An instruction the translator does not know. The guest often has a handler for it -
            // Mono turns it into an ExecutionEngineException and aborts much later, far from the
            // cause - so without this the report says nothing about where it happened. The
            // instruction word and the caller are what a new decoder entry is written from.
            static std::atomic<std::uint32_t> undefined_seen{0};
            const std::uint32_t number = undefined_seen.fetch_add(1) + 1;
            if (number <= 4) {
                std::uint32_t word = 0;
                if (const std::uint8_t* code = mem_.host_ptr(stop.pc, 4, kPageRead)) {
                    std::memcpy(&word, code, sizeof word);
                }
                const std::uint32_t lr = thread.regs()[14];
                char detail[320];
                std::snprintf(detail, sizeof detail,
                              "pc 0x%08x %s bytes %08x%s called from 0x%08x %s", stop.pc,
                              describe_address(stop.pc).c_str(), word,
                              (thread.cpsr() & kCpsrThumb) != 0 ? " thumb" : " arm", lr,
                              describe_address(lr & ~1u).c_str());
                log("undefined instruction: %s", detail);
                runtime_report().note_crash_detail("undefined-instruction-" + std::to_string(number),
                                                   detail);
            }
            runtime_report().note_crash_detail("undefined-instructions", std::to_string(number));
        }
        info.si_signo = breakpoint ? SIGTRAP : SIGILL;
        info.si_code = breakpoint ? static_cast<std::int32_t>(TRAP_BRKPT) : static_cast<std::int32_t>(ILL_ILLOPC);
        info.fields[0] = stop.pc;
        thread.regs()[15] = stop.pc;
    }
    note_fault_details(thread, info, stop);
    return deliver_signal(thread, info, true);
}

// A guest fault that reaches its own handler is invisible in the report, and the engine's own
// dump text is usually unreachable without root. Recording the signal, the faulting address and
// the symbolized call site (pc and lr) is what turns "black screen" into a named library offset.
// Only the first fault is recorded: a guest that faults repeatedly in a handler loop must not
// push the real first cause out of the report.
void Process::note_fault_details(GuestThread& thread, const g::siginfo32& info, const Stop& stop) {
    // One fault per signal number: a guest that faults repeatedly in its own handler must not push
    // the first cause out, while SIGILL and SIGSEGV stay separately visible.
    static std::atomic<bool> noted[65];
    if (info.si_signo < 1 || info.si_signo > 64) return;
    if (noted[info.si_signo].exchange(true)) return;
    const std::string suffix = std::to_string(info.si_signo);
    const auto addr_of = [this](std::uint32_t addr) { return describe_address(addr); };
    const auto& regs = thread.regs();
    char line[600];
    std::snprintf(line, sizeof line, "code=%d fault=0x%08x pc=%s", info.si_code, stop.fault_addr,
                  addr_of(regs[15]).c_str());
    runtime_report().note_crash_detail("fault-" + suffix, line);
    std::snprintf(line, sizeof line, "r14(lr)=%s", addr_of(regs[14]).c_str());
    runtime_report().note_crash_detail("fault-lr-" + suffix, line);
    std::snprintf(line, sizeof line, "r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x r4=0x%08x r5=0x%08x "
                                     "r6=0x%08x r7=0x%08x r8=0x%08x r9=0x%08x r10=0x%08x "
                                     "r11=0x%08x r12=0x%08x sp=0x%08x",
                  regs[0], regs[1], regs[2], regs[3], regs[4], regs[5], regs[6], regs[7], regs[8],
                  regs[9], regs[10], regs[11], regs[12], regs[13]);
    runtime_report().note_crash_detail("fault-regs-" + suffix, line);
    std::snprintf(line, sizeof line, "tid=%d thumb=%d", thread.tid, (thread.cpsr() & kCpsrThumb) != 0);
    runtime_report().note_crash_detail("fault-thread-" + suffix, line);

    // The bytes the faulting instruction read from (the signature of a guest that dereferences a
    // string as a pointer: WS3 reads the package-name characters as if they were the first field of
    // an object). Only the first fault is worth this detail, and only for pointers still mapped.
    for (int index = 0; index < 8; ++index) {
        const std::uint32_t value = regs[index];
        const std::uint8_t* bytes = mem_.host_ptr(value, 32, kPageRead);
        if (bytes == nullptr) continue;
        std::uint32_t words[8];
        std::memcpy(words, bytes, sizeof words);
        std::snprintf(line, sizeof line, "r%d[%08x]=%08x %08x %08x %08x %08x %08x %08x %08x", index,
                      value, words[0], words[1], words[2], words[3], words[4], words[5], words[6],
                      words[7]);
        runtime_report().note_crash_detail("fault-memory-" + std::to_string(index), line);
    }

    // A call through a null function pointer leaves no caller in r14 (it holds the instruction after
    // the call) and no module in pc, so the only remaining description of who asked for it is the
    // guest's own stack. Scan one engine frame's worth of it and keep only the words that resolve
    // to a mapped file: a return address, not a scalar that happens to look like one.
    constexpr std::uint32_t kStackWindow = 0x600;
    constexpr int kMaxStackFrames = 12;
    std::string chain;
    int frames = 0;
    for (std::uint32_t offset = 0; offset < kStackWindow && frames < kMaxStackFrames; offset += 4) {
        const std::uint8_t* bytes = mem_.host_ptr(regs[13] + offset, 4, kPageRead);
        if (bytes == nullptr) {
            if (offset == 0) break;
            continue;
        }
        std::uint32_t word = 0;
        std::memcpy(&word, bytes, sizeof word);
        const std::string where = describe_code_address(word & ~1u);
        if (where.empty()) continue;
        if (!chain.empty()) chain += " <- ";
        chain += where;
        ++frames;
    }
    if (!chain.empty()) runtime_report().note_crash_detail("fault-stack-" + suffix, chain);

    // A call through a null member also loses the object that held it: the register is reused for
    // the arguments of the call it was about to make. Two independent views are recorded, both
    // read-only and bounded.
    const auto read_word = [this](std::uint32_t where, std::uint32_t* value) {
        const std::uint8_t* bytes = mem_.host_ptr(where, 4, kPageRead);
        if (bytes == nullptr) return false;
        std::memcpy(value, bytes, sizeof *value);
        return true;
    };
    // Itanium ABI: for an object whose first word points at the first function slot, the word
    // before that slot is the type_info and the word at type_info+4 is the name pointer.
    const auto read_rtti_name = [this](std::uint32_t type_info, std::string* name) {
        if (type_info < 0x1000) return false;
        std::uint32_t text = 0;
        if (const std::uint8_t* field = mem_.host_ptr(type_info + 4, 4, kPageRead)) {
            std::memcpy(&text, field, sizeof text);
        }
        if (text < 0x1000) return false;
        for (std::uint32_t index = 0; index < 96; ++index) {
            const std::uint8_t* ch = mem_.host_ptr(text + index, 1, kPageRead);
            if (ch == nullptr || *ch == 0) break;
            *name += static_cast<char>(*ch);
        }
        // A real RTTI name is mangled: it starts with N, S, a digit or a type code letter.
        return !name->empty() && std::strchr("NST0123456789", (*name)[0]) != nullptr;
    };

    // 1. The accessor reached its singleton through the module's own GOT. The failing call site -
    //    `ldr r0,[r6,r0]` for the GOT slot, then a load, then `ldr r7,[r0,#0x100]` - leaves the
    //    pointer nowhere by the time it calls, so read the slot directly instead and name every
    //    step: which module each word points into decides whether the null slot is a dispatch
    //    table entry (a virtual call on the wrong class) or a member field (a callback that was
    //    never installed). The vaddr is the slot the failing call site loads, proven from its
    //    disassembly.
    struct StaticProbe {
        const char* module;
        std::uint32_t got;
    };
    static constexpr StaticProbe kProbes[] = {{"libunity.so", 0xecd298}};
    const auto where = [this](std::uint32_t addr) {
        const std::string text = describe_code_address(addr);
        return text.empty() ? std::string("?") : text;
    };
    // Which mapped file holds an address, and its load bias. A borrow of the registry rather than a
    // copy keeps both readers below honest while a plugin is still loading.
    const auto module_at = [this](std::uint32_t addr, std::uint32_t* base) {
        std::lock_guard<std::mutex> lock(mm_mutex_);
        for (const auto& mapped : file_mappings_) {
            if (addr < mapped.start || addr - mapped.start >= mapped.length) continue;
            if (mapped.offset > mapped.start) break;
            *base = static_cast<std::uint32_t>(mapped.start - mapped.offset);
            const char* slash = std::strrchr(mapped.path.c_str(), '/');
            return std::string(slash != nullptr ? slash + 1 : mapped.path.c_str());
        }
        return std::string();
    };
    const auto module_base = [this](const char* suffix) {
        const std::size_t length = std::strlen(suffix);
        std::lock_guard<std::mutex> lock(mm_mutex_);
        for (const auto& mapped : file_mappings_) {
            if (mapped.path.size() < length) continue;
            if (mapped.path.compare(mapped.path.size() - length, length, suffix) != 0) continue;
            if (mapped.offset > mapped.start) continue;
            return static_cast<std::uint32_t>(mapped.start - mapped.offset);
        }
        return 0u;
    };
    std::uint32_t caller_base = 0;
    const std::string caller_module = module_at(regs[14] & ~1u, &caller_base);
    if (!caller_module.empty()) {
        std::snprintf(line, sizeof line, "module=%s base=%08x lr=%08x", caller_module.c_str(),
                      caller_base, regs[14] & ~1u);
        runtime_report().note_crash_detail("fault-module-" + suffix, line);
    }

    // A get-or-create helper that caches its object in a bionic thread-specific value dies when the
    // second lookup returns null and it stores through that null. The register dump cannot tell the
    // two possible reasons apart: a key that pthread_key_create never published (both calls reject
    // it, consistently) or a thread whose own copy of a valid key was lost (the second call reads a
    // different TLS block). Both answers are one bounded read away - the key slot the helper loads,
    // the process-wide g_keys entry for its index, and this thread's copy through the thread
    // pointer - so they are recorded instead of guessed. Only a faulting pc whose module and offset
    // this bridge knows takes the extra reads.
    struct TlsKeySite {
        const char* module;
        std::uint32_t pc;
        std::uint32_t key;
    };
    // libunity.so 5.3.6f1 (`WitchSpring 2 Lite`): `strb r1,[r6]` at +0x4e045c, reached when the
    // second `pthread_getspecific` of the helper at +0x4e03ec answers null. Every load in that
    // helper resolves its key as (pc + 0x9edc54) + 0x1735f8 = module + 0x1041650.
    static constexpr TlsKeySite kTlsKeySites[] = {{"libunity.so", 0x4e045c, 0x1041650}};
    // bionic's process-wide key table in the guest libc, `g_keys`, is 8 bytes per key: the
    // publication sequence word (bit 0 set once pthread_key_create ran) and the data word.
    // `pthread_getspecific` @0x5892c computes it as pc(0x58942) + 0x6e74a; the same sum is what
    // `pthread_setspecific` @0x58968 uses, so the value is shared, not a guess.
    static constexpr std::uint32_t kLibcKeys = 0xc708c;
    static constexpr std::uint32_t kLibcGetspecific = 0x5892c;
    {
        std::uint32_t fault_base = 0;
        const std::string fault_module = module_at(regs[15], &fault_base);
        for (const TlsKeySite& site : kTlsKeySites) {
            const std::size_t length = std::strlen(site.module);
            if (fault_module.size() < length) continue;
            if (fault_module.compare(fault_module.size() - length, length, site.module) != 0) continue;
            if (regs[15] - fault_base != site.pc) continue;
            std::uint32_t before = 0;
            std::uint32_t key = 0;
            std::uint32_t after = 0;
            read_word(fault_base + site.key - 8, &before);
            read_word(fault_base + site.key, &key);
            read_word(fault_base + site.key + 4, &after);
            std::snprintf(line, sizeof line, "slot=%08x-8=%08x value=%08x +4=%08x",
                          fault_base + site.key, before, key, after);
            runtime_report().note_crash_detail("fault-tlskey-" + suffix, line);

            const std::uint32_t index = key & 0xFFu;
            const std::uint32_t tp = thread.tls();
            std::uint32_t tp_keys = 0;
            std::uint32_t thread_seq = 0;
            std::uint32_t thread_data = 0;
            if (tp > 4 && read_word(tp - 4, &tp_keys) && tp_keys != 0) {
                read_word(tp_keys + index * 8, &thread_seq);
                read_word(tp_keys + index * 8 + 4, &thread_data);
            }
            const std::uint32_t libc_base = module_base("libc.so");
            std::uint32_t libc_code = 0;
            std::uint32_t global_seq = 0;
            std::uint32_t global_data = 0;
            if (libc_base != 0) {
                read_word(libc_base + kLibcGetspecific, &libc_code);
                read_word(libc_base + kLibcKeys + index * 8, &global_seq);
                read_word(libc_base + kLibcKeys + index * 8 + 4, &global_data);
            }
            // The guest rejects a key above 0x80000081 in a signed comparison, so 0 and every
            // small value fail; only a created key (bit 31 set, index in the low byte) passes.
            const bool key_valid =
                static_cast<std::int32_t>(key) <= static_cast<std::int32_t>(0x80000081);
            std::snprintf(line, sizeof line,
                          "key=%08x valid=%s index=%u tp=%08x tp[-4]=%08x tls=%08x/%08x "
                          "global=%08x/%08x libc=%08x code=%08x",
                          key, key_valid ? "yes" : "no", index, tp, tp_keys, thread_seq, thread_data,
                          global_seq, global_data, libc_base, libc_code);
            runtime_report().note_crash_detail("fault-tlsthread-" + suffix, line);
            break;
        }
    }
    for (const StaticProbe& probe : kProbes) {
        const std::size_t length = std::strlen(probe.module);
        if (caller_module.size() < length) continue;
        if (caller_module.compare(caller_module.size() - length, length, probe.module) != 0) continue;
        std::uint32_t statics = 0;
        if (!read_word(caller_base + probe.got, &statics) || statics < 0x1000) continue;
        std::uint32_t words[4] = {0, 0, 0, 0};
        for (std::size_t index = 0; index < 4; ++index) read_word(statics + 4 * index, &words[index]);
        std::uint32_t object = words[0];
        std::uint32_t kind = 0;
        std::uint32_t field100 = 0;
        std::uint32_t field108 = 0;
        read_word(object, &kind);
        read_word(object + 0x100, &field100);
        read_word(object + 0x108, &field108);
        std::snprintf(line, sizeof line,
                      "got=%08x static=%08x[%s] w0=%08x w1=%08x w2=%08x w3=%08x "
                      "object=%08x[%s] kind=%08x[%s] +100=%08x +108=%08x",
                      caller_base + probe.got, statics, where(statics).c_str(), words[0], words[1],
                      words[2], words[3], object, where(object).c_str(), kind,
                      where(kind).c_str(), field100, field108);
        runtime_report().note_crash_detail("fault-static-" + suffix, line);

        // The first word of that heap record is code in the guest GLES library, so the record looks
        // like a table of entry points, not an object with a vtable: 62 slots resolve into that
        // library and the 19 after them are null. Dump the whole span so the slot set can be named
        // against the library's own symbols, and name the library base so the offsets are absolute.
        std::snprintf(line, sizeof line, "gles=%08x unity=%08x", module_base("libGLESv2.so"),
                      module_base("libunity.so"));
        runtime_report().note_crash_detail("fault-table-base-" + suffix, line);
        for (std::uint32_t chunk = 0; chunk < 4; ++chunk) {
            char words_text[256];
            int used = std::snprintf(words_text, sizeof words_text, "%03x:",
                                     static_cast<unsigned>(chunk * 0x50));
            for (std::uint32_t index = 0; index < 20 && used > 0 &&
                                          static_cast<std::size_t>(used) < sizeof words_text;
                 ++index) {
                const std::uint32_t offset = chunk * 0x50 + index * 4;
                std::uint32_t value = 0;
                read_word(object + offset, &value);
                used += std::snprintf(words_text + used, sizeof words_text - used, " %08x", value);
            }
            runtime_report().note_crash_detail(
                "fault-table-words-" + suffix + "-" + std::to_string(chunk + 1), words_text);
        }
        break;
    }

    // 2. The frame can still name an object: keep only words whose first word is a dispatch table
    //    with a readable RTTI name and whose slot at +0x100 is null. The name is the whole point;
    //    a word that merely looks object-shaped is noise.
    static constexpr std::uint32_t kSlotOffsets[5] = {0x1c, 0x44, 0xd8, 0xdc, 0x108};
    int objects = 0;
    // Deepest first: a function pushes its callee-saved registers and its caller's locals sit
    // above them, so the highest offsets are the most likely home of the saved object.
    for (int offset = static_cast<int>(kStackWindow) - 4; offset >= 0 && objects < 3; offset -= 4) {
        const std::uint8_t* bytes =
            mem_.host_ptr(regs[13] + static_cast<std::uint32_t>(offset), 4, kPageRead);
        if (bytes == nullptr) continue;
        std::uint32_t candidate = 0;
        std::memcpy(&candidate, bytes, sizeof candidate);
        if (candidate < 0x1000 || (candidate & 3) != 0) continue;
        std::uint32_t table = 0;
        std::uint32_t branch = 1;
        if (!read_word(candidate, &table) || table < 8) continue;
        if (!read_word(candidate + 0x100, &branch) || branch != 0) continue;
        std::uint32_t type_info = 0;
        std::string type_name;
        if (!read_word(table - 4, &type_info) || !read_rtti_name(type_info, &type_name)) continue;
        std::uint32_t slots[5] = {0, 0, 0, 0, 0};
        for (std::size_t index = 0; index < 5; ++index) {
            read_word(candidate + kSlotOffsets[index], &slots[index]);
        }
        std::snprintf(line, sizeof line,
                      "at=%08x table=%08x %s +1c=%08x +44=%08x +d8=%08x +dc=%08x +108=%08x",
                      candidate, table, type_name.c_str(), slots[0], slots[1], slots[2], slots[3],
                      slots[4]);
        runtime_report().note_crash_detail(
            "fault-object-" + std::to_string(++objects) + "-" + suffix, line);
    }
}

bool Process::deliver_signal(GuestThread& thread, const g::siginfo32& info, bool forced) {
    const int sig = info.si_signo;
    if (sig < 1 || sig > 64) return true;

    g::ksigaction32 act;
    const std::uint64_t current_mask = thread.sigmask.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lock(signal_mutex_);
        act = sigactions[sig];
        const bool has_handler = act.handler > kSigIgn;
        // A fault the guest cannot handle (default, ignored or blocked) kills the process.
        if (forced && (!has_handler || (current_mask & sig_bit(sig)) != 0)) return false;
        if (sig == SIGKILL || sig == SIGSTOP) return false;
        if (act.handler == kSigIgn) return true;
        if (act.handler == kSigDfl) return default_ignored(sig);
        if (act.flags & kSaResethand) {
            sigactions[sig].handler = kSigDfl;
            sigactions[sig].flags &= ~kSaSiginfo;
        }
    }

    auto& regs = thread.regs();
    // A syscall the guest was inside when this signal arrived. The kernel restarts it after the
    // handler when the handler asked for that, and a guest that trusts it does not retry: Unity
    // fails an interrupted semaphore wait outright. The restart is arranged before the frame is
    // built, so sigreturn resumes at the svc itself.
    if (thread.syscall_restartable) {
        const bool sa_restart = (act.flags & kSaRestart) != 0;
        if (sa_restart) {
            for (unsigned i = 0; i < 8; ++i) regs[i] = thread.restart_regs[i];
            regs[15] = thread.restart_pc;
        }
        const std::uint64_t guest_tid =
            thread.tid != 0 ? static_cast<std::uint64_t>(thread.tid)
                            : static_cast<std::uint64_t>(::syscall(SYS_gettid));
        runtime_report().note_signal_restart(thread.restart_syscall,
                                             syscall_name(thread.restart_syscall), guest_tid,
                                             sa_restart, sa_restart);
        thread.syscall_restartable = false;
    }
    const g::stack32 alt = thread.altstack;
    const std::uint32_t alt_flags = static_cast<std::uint32_t>(alt.ss_flags);
    const bool alt_enabled = (alt_flags & static_cast<std::uint32_t>(kSsDisable)) == 0 && alt.ss_size != 0 &&
                             static_cast<std::uint64_t>(alt.ss_sp) + alt.ss_size <= kGuestSpaceSize;
    const bool on_altstack = alt_enabled && regs[13] >= alt.ss_sp && regs[13] - alt.ss_sp < alt.ss_size;
    std::uint64_t frame_top = regs[13];
    bool switched_to_altstack = false;
    if ((act.flags & kSaOnstack) && alt_enabled && !on_altstack) {
        frame_top = static_cast<std::uint64_t>(alt.ss_sp) + alt.ss_size;
        switched_to_altstack = true;
    }

    const bool rt = (act.flags & kSaSiginfo) != 0;
    const std::uint32_t frame_size = rt ? sizeof(g::rt_sigframe32) : sizeof(g::sigframe32);
    if (frame_top < frame_size) {
        log("cannot write the signal %d frame: stack pointer 0x%llx underflows", sig,
            static_cast<unsigned long long>(frame_top));
        return false;
    }
    const std::uint64_t frame64 = (frame_top - frame_size) & ~7ULL;
    if (switched_to_altstack && frame64 < alt.ss_sp) {
        log("cannot write the signal %d frame: altstack too small (sp=0x%08x size=0x%x)", sig, alt.ss_sp,
            alt.ss_size);
        return false;
    }
    const std::uint32_t frame = static_cast<std::uint32_t>(frame64);

    g::ucontext32 uc{};
    uc.uc_stack = alt;
    if (!alt_enabled) {
        uc.uc_stack.ss_flags = kSsDisable;
    } else {
        const std::uint32_t autodisarm = alt_flags & kSsAutodisarm;
        uc.uc_stack.ss_flags = static_cast<std::int32_t>(
            (on_altstack ? static_cast<std::uint32_t>(kSsOnstack) : 0u) | autodisarm);
    }
    const std::uint64_t frame_mask = thread.saved_sigmask.value_or(current_mask);
    thread.saved_sigmask.reset();
    uc.uc_mcontext.oldmask = static_cast<std::uint32_t>(frame_mask);
    for (int i = 0; i < 16; ++i) uc.uc_mcontext.regs[i] = regs[i];
    uc.uc_mcontext.cpsr = thread.cpsr();
    if (sig == SIGSEGV || sig == SIGBUS) uc.uc_mcontext.fault_address = info.fields[0];
    uc.uc_sigmask = frame_mask;
    uc.uc_regspace[0] = kVfpFrameMagic;
    std::memcpy(&uc.uc_regspace[1], thread.ext_regs().data(), kVfpWords * sizeof(std::uint32_t));
    uc.uc_regspace[1 + kVfpWords] = thread.fpscr();

    std::uint8_t* dst = mem_.host_ptr(frame, frame_size, kPageWrite);
    if (dst == nullptr) {
        log("cannot write the signal %d frame at 0x%08x", sig, frame);
        return false;
    }
    if (rt) {
        g::rt_sigframe32 f{};
        f.info = info;
        f.uc = uc;
        std::memcpy(dst, &f, sizeof f);
    } else {
        g::sigframe32 f{};
        f.uc = uc;
        std::memcpy(dst, &f, sizeof f);
    }

    if (switched_to_altstack && (alt_flags & kSsAutodisarm) != 0) {
        thread.altstack = g::stack32{0, kSsDisable, 0};
    }

    std::uint64_t mask = current_mask | (static_cast<std::uint64_t>(act.mask[1]) << 32) | act.mask[0];
    if (!(act.flags & kSaNodefer)) mask |= sig_bit(sig);
    thread.sigmask.store(mask & ~kUnblockable, std::memory_order_release);

    regs[0] = static_cast<std::uint32_t>(sig);
    if (rt) {
        regs[1] = frame;
        regs[2] = frame + sizeof(g::siginfo32);
    }
    constexpr std::uint32_t kKuserSigreturn = 0xFFFF0F20u;
    constexpr std::uint32_t kKuserRtSigreturn = 0xFFFF0F30u;
    regs[13] = frame;
    regs[14] = (act.flags & kSaRestorer) ? act.restorer : (rt ? kKuserRtSigreturn : kKuserSigreturn);
    regs[15] = act.handler & ~1u;
    thread.set_cpsr((thread.cpsr() & ~(kCpsrThumb | kCpsrItMask | kCpsrEndian)) | ((act.handler & 1) ? kCpsrThumb : 0));
    return true;
}

bool Process::sigreturn(GuestThread& thread, bool rt) {
    auto& regs = thread.regs();
    const std::uint64_t offset = rt ? sizeof(g::siginfo32) : 0;
    const std::uint64_t uc_addr64 = static_cast<std::uint64_t>(regs[13]) + offset;
    if (uc_addr64 + sizeof(g::ucontext32) > kGuestSpaceSize) return false;
    const std::uint32_t uc_addr = static_cast<std::uint32_t>(uc_addr64);
    const std::uint8_t* src = mem_.host_ptr(uc_addr, sizeof(g::ucontext32), kPageRead);
    if (src == nullptr) return false;
    g::ucontext32 uc;
    std::memcpy(&uc, src, sizeof uc);

    for (int i = 0; i < 16; ++i) regs[i] = uc.uc_mcontext.regs[i];
    thread.set_cpsr((uc.uc_mcontext.cpsr & kCpsrUserRestorable) | kCpsrUserMode);
    thread.sigmask.store(uc.uc_sigmask & ~kUnblockable, std::memory_order_release);
    if (uc.uc_regspace[0] == kVfpFrameMagic) {
        std::memcpy(thread.ext_regs().data(), &uc.uc_regspace[1], kVfpWords * sizeof(std::uint32_t));
        thread.set_fpscr(uc.uc_regspace[1 + kVfpWords]);
    }
    const std::uint32_t uc_ss_flags = static_cast<std::uint32_t>(uc.uc_stack.ss_flags);
    const std::uint32_t uc_ss_mode = uc_ss_flags & ~kSsAutodisarm;
    if (uc_ss_mode == 0 || uc_ss_mode == static_cast<std::uint32_t>(kSsOnstack)) {
        if (uc.uc_stack.ss_size != 0 &&
            static_cast<std::uint64_t>(uc.uc_stack.ss_sp) + uc.uc_stack.ss_size <= kGuestSpaceSize) {
            thread.altstack = uc.uc_stack;
            thread.altstack.ss_flags = static_cast<std::int32_t>(uc_ss_flags & kSsAutodisarm);
        }
    } else if (uc_ss_mode == static_cast<std::uint32_t>(kSsDisable)) {
        thread.altstack = g::stack32{0, kSsDisable, 0};
    }
    return true;
}

}  // namespace zb
