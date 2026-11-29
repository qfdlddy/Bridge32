#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/config.h>

#include "zb/guest_abi.h"
#include "zb/guest_memory.h"
#include "zb/native_call.h"

namespace Dynarmic {
class ExclusiveMonitor;
}

namespace zb {

class Cp15;

// svc immediate used to return from a host->guest call.
inline constexpr std::uint32_t kHostReturnSwi = 0x5AFFFF;
inline constexpr std::uint32_t kHostReturnAddress = 0xFFFF0F00;
// The host signal that breaks a blocking host syscall so a guest signal can be delivered. It is
// never shown to the guest and never forwarded: its handler does nothing, and returning from it
// leaves the interrupted syscall with EINTR. ZB_INTERRUPT_SIGNAL overrides the default.
int host_interrupt_signal();

// Per-thread translated-code cache sizes used when ZB_SHARED_CODE_CACHE=0 (private mode).
// Under the default shared code cache, all threads share a single process-wide 128 MiB cache.
inline constexpr std::size_t kDefaultCodeCacheSize = 128 * 1024 * 1024;
inline constexpr std::size_t kWorkerCodeCacheSize = 64 * 1024 * 1024;
inline constexpr std::size_t kCarrierCodeCacheSize = 2 * 1024 * 1024;

struct GuestResult {
    std::uint32_t r0 = 0;
    std::uint32_t r1 = 0;
};

enum class StopKind { None, Svc, MemoryFault, Exception, Interrupted };

struct Stop {
    StopKind kind = StopKind::None;
    std::uint32_t swi = 0;
    std::uint32_t fault_addr = 0;
    bool fault_write = false;
    Dynarmic::A32::Exception exception{};
    // PC after the stop. For Svc it is the instruction after the svc.
    std::uint32_t pc = 0;
};

using GuestStopHandler = std::function<bool(const Stop&)>;

// One guest CPU context on one host thread. Dynarmic callbacks never do host work: they
// record a Stop and halt the JIT; the caller of run() handles it and calls run() again.
class GuestThread final : public Dynarmic::A32::UserCallbacks {
public:
    // precise_faults: a memory fault stops at the faulting instruction with all guest registers
    // committed (needed by guests whose SIGSEGV handlers resume, e.g. Mono). It disables
    // Dynarmic's GetSetElimination, which costs roughly 2x on integer-heavy code.
    GuestThread(GuestMemory& mem, Dynarmic::ExclusiveMonitor* monitor, std::size_t processor_id,
                bool precise_faults = false, std::size_t code_cache_size = kDefaultCodeCacheSize,
                std::shared_ptr<Dynarmic::A32::SharedCodeCache> shared_code_cache = nullptr);
    ~GuestThread() override;

    std::array<std::uint32_t, 16>& regs();
    std::array<std::uint32_t, 64>& ext_regs();
    std::uint32_t cpsr() const;
    void set_cpsr(std::uint32_t value);
    std::uint32_t fpscr() const;
    void set_fpscr(std::uint32_t value);
    std::uint32_t tls() const;
    void set_tls(std::uint32_t value);
    std::size_t processor_id() const { return processor_id_; }

    // Runs until a callback stops the JIT, or until post_signal() interrupts it (Interrupted).
    Stop run();
    // Turns a translator failure into a stop the callers already handle; see the definition.
    Stop translator_gave_up(const char* reason);
    // Runs one nested guest function. The stopped CPU state is restored on every return path.
    // The handler runs outside Dynarmic and returns true to resume or false to fail the call.
    std::optional<GuestResult> call(std::uint32_t target, const GuestCall& args,
                                    const GuestStopHandler& handle_stop);
    // Drop translated code for [addr, addr + len). Safe to call from other host threads.
    void invalidate(std::uint32_t addr, std::uint64_t len);

    // Live PC sampling for hang diagnostics. `request_pc_sample` is safe from any host thread: it
    // asks the JIT to return from translated code at its next halt check, which is the only way to
    // locate a thread that spins without ever reaching another syscall or host call (its cached
    // registers then still describe the last call it made). The owning thread publishes the
    // registers from run(); `read_pc_sample` reports the sample sequence number so a reader can
    // tell a fresh sample from an older one.
    void request_pc_sample();
    bool read_pc_sample(std::uint32_t& pc, std::uint32_t& lr, std::uint32_t& sp,
                        std::uint32_t& fp, std::uint32_t& cpsr, std::uint32_t& sequence) const;
    // Lock-free diagnostic register snapshot published by the owning thread on every stop and
    // live PC sample, allowing cross-thread samplers to read registers without racing with JIT.
    struct DiagnosticRegs {
        std::uint32_t pc = 0;
        std::uint32_t lr = 0;
        std::uint32_t sp = 0;
        std::uint32_t fp = 0;
        std::uint32_t cpsr = 0;
        std::uint32_t arg[4] = {};
    };
    void publish_diagnostic_regs();
    bool read_diagnostic_regs(DiagnosticRegs& out) const;
    // True while this thread is inside Dynarmic's run loop, i.e. executing guest code rather than
    // servicing a syscall/host call in C++. Diagnostics only.
    bool is_executing_guest() const { return in_run_.load(std::memory_order_acquire); }

    // Diagnostics only: which host-side phase this thread is in. A thread that stops making
    // progress is either running translated code (kRun), sitting between stops in the dispatcher
    // (kDispatch), or inside a host call (kHostCall). Nothing can read another thread's stack, so
    // this is the only way the report can tell those apart; a thread that never re-enters kRun is
    // stuck in our own C++ rather than in the guest program. `tag` carries the phase's subject
    // (the stop kind and svc for kDispatch, the host-call index for kHostCall).
    enum class HostPhase : int {
        kNone = 0,
        kRun = 1,
        kDispatch = 2,
        kHostCall = 3,
        kCallGuest = 4,
        kSyscall = 5,
        kFault = 6,
    };
    void set_host_phase(HostPhase phase, std::uint32_t tag = 0) {
        host_phase_tag_.store(tag, std::memory_order_relaxed);
        host_phase_.store(static_cast<int>(phase), std::memory_order_release);
    }
    int host_phase() const { return host_phase_.load(std::memory_order_acquire); }
    std::uint32_t host_phase_tag() const { return host_phase_tag_.load(std::memory_order_relaxed); }
    // How many times this thread has entered translated code. Sampled twice, the difference says
    // whether a stuck thread is cycling through the dispatcher (a fault or stop loop) or sitting
    // inside one host call.
    std::uint64_t run_entries() const { return run_entries_.load(std::memory_order_relaxed); }

    using FastSvcHandler = bool (*)(void* ctx, GuestThread& thread, std::uint32_t swi);
    void set_fast_svc_handler(FastSvcHandler handler, void* ctx) {
        fast_svc_handler_ = handler;
        fast_svc_ctx_ = ctx;
    }
    bool in_fast_svc() const { return in_fast_svc_; }

    // Queues a signal for this thread, interrupts its JIT, wakes park() and interrupts a host
    // syscall this thread blocks in. Async-signal-safe.
    void post_signal(const g::siginfo32& info);
    // Takes the lowest-numbered pending signal not in `blocked`; false if there is none.
    bool take_signal(std::uint64_t blocked, g::siginfo32& out);
    bool has_pending_signals(std::uint64_t blocked) const { return (pending_signals_.load() & ~blocked) != 0; }
    std::uint64_t pending_signals() const { return pending_signals_.load(); }
    const std::atomic<std::uint64_t>* pending_signals_atomic() const { return &pending_signals_; }

    // Marks the thread as blocked in a host syscall made on the guest's behalf. post_signal()
    // then breaks that syscall with the reserved host signal, so a guest signal reaches a thread
    // asleep in a futex. Without it the thread sleeps until the futex is woken, and a guest that
    // stops its threads with a signal (the Boehm collector of IL2CPP does) never proceeds.
    void begin_blocking();
    void end_blocking();
    bool blocking() const { return blocking_.load() != 0; }
    // Breaks this thread's blocking host syscall, if it is in one. Async-signal-safe.
    void interrupt();
    // Halts JIT execution, wakes park(), and interrupts any blocking host syscall.
    void request_stop();

    // Parking for a thread that waits inside a host call (library runtime service and carriers).
    // wake() and post_signal() change the token; park(token) sleeps only while the token is
    // unchanged, so a waiter that reads the token before checking its condition loses no wakeup.
    // park() may return spuriously (host signal, EINTR).
    std::uint32_t park_token() const { return park_word_.load(); }
    void park(std::uint32_t token);
    // Async-signal-safe.
    void wake();

    // Emulated per-thread kernel state.
    std::atomic<std::uint64_t> sigmask{0};
    // A syscall that ended in EINTR and can be restarted. The kernel restarts such a call by
    // itself when the handler that interrupted it was installed with SA_RESTART, and a guest that
    // trusts that does not retry: Unity treats an interrupted semaphore wait as a failure, and
    // mono and FMOD signal often enough that it happens within seconds.
    bool syscall_restartable = false;
    std::uint32_t restart_syscall = 0;
    std::uint32_t restart_pc = 0;                 // the svc instruction itself
    std::array<std::uint32_t, 8> restart_regs{};  // r0-r7 as the call was made
    // The mask a signal frame must record instead of `sigmask`, set while sigsuspend runs with a
    // temporary mask: the handler runs under the temporary mask and sigreturn restores this one.
    std::optional<std::uint64_t> saved_sigmask;
    g::stack32 altstack{0, 2 /* SS_DISABLE */, 0};
    std::uint32_t clear_child_tid = 0;
    int exit_status = 0;
    // Number of host-to-guest calls active on this thread (call() frames).
    int call_depth = 0;
    // Private-mode (ZB_SHARED_CODE_CACHE=0) code cache size for cloned children; 0 selects default.
    std::size_t child_code_cache_size = 0;
    // Host tid of the host thread running this guest thread.
    std::int32_t tid = 0;
    // Kernel tid of the host thread currently executing guest code on this GuestThread. Matches
    // `tid` for regular guest pthreads, and temporarily holds the borrowing Java thread's tid
    // (such as UnityMain) inside Carrier::call(). Diagnostics only; signals still route by `tid`.
    std::atomic<std::int32_t> host_tid{0};
    // True while this GuestThread is a parked carrier leased to a borrower, so process-directed
    // signals skip it instead of stalling on a parked thread.
    std::atomic<bool> leased_carrier{false};

    std::int32_t diagnostic_tid() const {
        const std::int32_t active = host_tid.load(std::memory_order_relaxed);
        return active != 0 ? active : tid;
    }

    std::uint64_t unique_id() const { return unique_id_; }
    // Resets per-thread state (registers, signals, halt flags, unique_id, GL slot pointers) while
    // keeping the compiled Dynarmic code cache warm so a pooled borrower can serve a new carrier.
    void reset_for_reuse();

    std::uint32_t gl_batch_addr() const { return gl_batch_addr_; }
    void set_gl_batch_addr(std::uint32_t addr) {
        gl_batch_addr_ = addr;
        if (addr == 0) {
            gl_batch_host_ptr_ = nullptr;
            gl_batch_epoch_ = 0;
        }
    }
    void* gl_batch_host_ptr() const { return gl_batch_host_ptr_; }
    std::uint64_t gl_batch_epoch() const { return gl_batch_epoch_; }
    void set_gl_batch_host_ptr(void* ptr, std::uint64_t epoch = 0) {
        gl_batch_host_ptr_ = ptr;
        gl_batch_epoch_ = epoch;
    }
    static constexpr std::size_t kMaxGlSlots = 2;
    std::uint32_t gl_slot_addr() const { return gl_slot_addrs_[0]; }
    const std::array<std::uint32_t, kMaxGlSlots>& gl_slot_addrs() const { return gl_slot_addrs_; }
    void set_gl_slot_addr(std::uint32_t addr) {
        if (addr == 0) {
            gl_slot_addrs_.fill(0);
        } else {
            add_gl_slot_addr(addr);
        }
    }
    void add_gl_slot_addr(std::uint32_t addr);
    void clear_gl_slot_addrs() { gl_slot_addrs_.fill(0); }

    std::uint8_t MemoryRead8(std::uint32_t vaddr) override;
    std::uint16_t MemoryRead16(std::uint32_t vaddr) override;
    std::uint32_t MemoryRead32(std::uint32_t vaddr) override;
    std::uint64_t MemoryRead64(std::uint32_t vaddr) override;
    void MemoryWrite8(std::uint32_t vaddr, std::uint8_t value) override;
    void MemoryWrite16(std::uint32_t vaddr, std::uint16_t value) override;
    void MemoryWrite32(std::uint32_t vaddr, std::uint32_t value) override;
    void MemoryWrite64(std::uint32_t vaddr, std::uint64_t value) override;
    bool MemoryWriteExclusive8(std::uint32_t vaddr, std::uint8_t value, std::uint8_t expected) override;
    bool MemoryWriteExclusive16(std::uint32_t vaddr, std::uint16_t value, std::uint16_t expected) override;
    bool MemoryWriteExclusive32(std::uint32_t vaddr, std::uint32_t value, std::uint32_t expected) override;
    bool MemoryWriteExclusive64(std::uint32_t vaddr, std::uint64_t value, std::uint64_t expected) override;
    std::optional<std::uint32_t> MemoryReadCode(std::uint32_t vaddr) override;
    bool IsReadOnlyMemory(std::uint32_t vaddr) override;
    void InterpreterFallback(std::uint32_t pc, std::size_t num_instructions) override;
    void CallSVC(std::uint32_t swi) override;
    void ExceptionRaised(std::uint32_t pc, Dynarmic::A32::Exception exception) override;
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 0; }

private:
    bool check_access(std::uint32_t vaddr, std::uint32_t len, std::uint8_t need, bool write);
    void halt();

    GuestMemory& mem_;
    std::size_t processor_id_;
    std::unique_ptr<Dynarmic::A32::Jit> jit_;
    FastSvcHandler fast_svc_handler_ = nullptr;
    void* fast_svc_ctx_ = nullptr;
    bool in_fast_svc_ = false;
    bool halts_on_memory_access_ = false;
    Stop pending_;
    std::atomic<std::uint64_t> pending_signals_{0};
    // Per-signal lock-free 2-slot ping-pong buffer (async-signal-safe).
    // Each slot state: 0 = free, 1 = writing, 2 = ready, 3 = reading.
    std::array<std::array<std::atomic<std::uint8_t>, 2>, 65> pending_state_{};
    std::array<std::array<g::siginfo32, 2>, 65> pending_info_{};
    std::array<std::atomic<std::uint8_t>, 65> pending_next_read_{};
    // futex word; std::atomic<std::uint32_t> has the layout of std::uint32_t.
    std::atomic<std::uint32_t> park_word_{0};
    std::atomic<std::uint32_t> blocking_{0};
    static std::uint64_t next_unique_id() {
        static std::atomic<std::uint64_t> counter{1};
        return counter.fetch_add(1, std::memory_order_relaxed);
    }

    std::uint64_t unique_id_ = next_unique_id();
    std::uint32_t gl_batch_addr_ = 0;
    void* gl_batch_host_ptr_ = nullptr;
    std::uint64_t gl_batch_epoch_ = 0;
    std::array<std::uint32_t, kMaxGlSlots> gl_slot_addrs_{};

    void publish_pc_sample();
    std::atomic<int> host_phase_{0};
    std::atomic<std::uint32_t> host_phase_tag_{0};
    std::atomic<std::uint64_t> run_entries_{0};
    std::atomic<bool> in_run_{false};
    std::atomic<bool> sample_requested_{false};
    std::atomic<std::uint32_t> sample_sequence_{0};
    std::atomic<std::uint32_t> sample_pc_{0};
    std::atomic<std::uint32_t> sample_lr_{0};
    std::atomic<std::uint32_t> sample_sp_{0};
    std::atomic<std::uint32_t> sample_fp_{0};
    std::atomic<std::uint32_t> sample_cpsr_{0};
    std::atomic<std::uint32_t> diag_seq_{0};
    std::atomic<std::uint32_t> diag_pc_{0};
    std::atomic<std::uint32_t> diag_lr_{0};
    std::atomic<std::uint32_t> diag_sp_{0};
    std::atomic<std::uint32_t> diag_fp_{0};
    std::atomic<std::uint32_t> diag_cpsr_{0};
    std::array<std::atomic<std::uint32_t>, 4> diag_arg_{};
};

// Thread-safe runtime override for ZB_UNSAFE_FP (avoids ::setenv in multi-threaded processes).
void set_unsafe_fp_override(bool enabled);

// Creates a process-wide Dynarmic::A32::SharedCodeCache configured identically to GuestThread.
// `code_callbacks` must outlive the returned cache and is used only for compile-time reads.
std::shared_ptr<Dynarmic::A32::SharedCodeCache> create_shared_code_cache(
    GuestMemory& mem, Dynarmic::ExclusiveMonitor* monitor, Dynarmic::A32::UserCallbacks* code_callbacks,
    bool precise_faults, std::size_t code_cache_size);

}  // namespace zb
