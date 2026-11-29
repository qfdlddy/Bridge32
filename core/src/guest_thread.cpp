#include "zb/guest_thread.h"

#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <bit>
#include <climits>
#include <cstdlib>
#include <cstring>

#include <dynarmic/interface/exclusive_monitor.h>
#include <dynarmic/interface/halt_reason.h>

#include "zb/cp15.h"
#include <cstdio>

#include "zb/log.h"
#include "zb/runtime_report.h"

namespace zb {

namespace {

constexpr Dynarmic::HaltReason kStopHalt = Dynarmic::HaltReason::UserDefined1;
constexpr Dynarmic::HaltReason kInterruptHalt = Dynarmic::HaltReason::UserDefined2;
// Diagnostics only: another host thread asks the JIT to come back to C++ so the guest pc of a
// thread that spins inside translated code can be published. The JIT never sets this itself.
constexpr Dynarmic::HaltReason kSampleHalt = Dynarmic::HaltReason::UserDefined3;
// With check_halt_on_memory_access, code emitted after each memory access tests this bit and
// returns with PC set to the accessing instruction, so faults are precise.
constexpr Dynarmic::HaltReason kMemoryAbortHalt = Dynarmic::HaltReason::MemoryAbort;

constexpr std::uint32_t kCpsrThumb = 0x20;
constexpr std::uint32_t kCpsrEndian = 0x200;
constexpr std::uint32_t kCpsrItMask = 0x0600FC00;

template <typename T>
T load(const std::uint8_t* p) {
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

template <typename T>
void store(std::uint8_t* p, T v) {
    std::memcpy(p, &v, sizeof v);
}

std::atomic<int> g_unsafe_fp_override{-1};

bool unsafe_fp_enabled() {
    const int override_val = g_unsafe_fp_override.load(std::memory_order_acquire);
    if (override_val >= 0) return override_val != 0;
    static const bool env_enabled = [] {
        const char* v = std::getenv("ZB_UNSAFE_FP");
        return v != nullptr && v[0] != '\0' && std::strcmp(v, "0") != 0;
    }();
    return env_enabled;
}

bool strict_neon_fpcr_enabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("ZB_STRICT_NEON_FPCR");
        return v != nullptr && v[0] != '\0' && std::strcmp(v, "0") != 0;
    }();
    return enabled;
}

bool pinned_regs_disabled() {
    static const bool disabled = [] {
        const char* v = std::getenv("ZB_NO_PINNED_REGS");
        return v != nullptr && v[0] != '\0' && std::strcmp(v, "0") != 0;
    }();
    return disabled;
}

bool fastmem_coalesce_disabled() {
    static const bool disabled = [] {
        const char* v = std::getenv("ZB_NO_FASTMEM_COALESCE");
        return v != nullptr && v[0] != '\0' && std::strcmp(v, "0") != 0;
    }();
    return disabled;
}

bool lockfree_exclusive_enabled() {
    static const bool enabled = [] {
        const char* v = std::getenv("ZB_LOCKFREE_EXCLUSIVE");
        return v != nullptr && v[0] != '\0' && std::strcmp(v, "0") != 0;
    }();
    return enabled;
}

Dynarmic::A32::UserConfig make_a32_user_config(
    GuestMemory& mem, Dynarmic::ExclusiveMonitor* monitor, Dynarmic::A32::UserCallbacks* callbacks,
    std::size_t processor_id, bool precise_faults, std::size_t code_cache_size,
    std::shared_ptr<Dynarmic::A32::SharedCodeCache> shared_code_cache) {
    static const std::shared_ptr<Cp15> shared_cp15 = std::make_shared<Cp15>();

    Dynarmic::A32::UserConfig cfg;
    cfg.callbacks = callbacks;
    cfg.global_monitor = monitor;
    cfg.processor_id = processor_id;
    cfg.arch_version = Dynarmic::A32::ArchVersion::v8;
    cfg.fastmem_pointer = static_cast<std::uintptr_t>(reinterpret_cast<std::uintptr_t>(mem.base()));
    cfg.fastmem_exclusive_access = true;
    cfg.coprocessors[15] = shared_cp15;
    cfg.define_unpredictable_behaviour = true;
    cfg.enable_cycle_counting = false;
    cfg.always_little_endian = true;
    cfg.wall_clock_cntpct = true;
    cfg.check_halt_on_memory_access = precise_faults;
    cfg.code_cache_size = code_cache_size;
    cfg.shared_code_cache = std::move(shared_code_cache);
    cfg.pin_hot_guest_regs = !pinned_regs_disabled();
    cfg.fastmem_guard_size = fastmem_coalesce_disabled() ? 0 : (64 * 1024);
    if (!strict_neon_fpcr_enabled()) {
        // Avoid two serializing MSR FPCR writes around every ARM32 NEON vector float instruction
        // when guest rounding mode is the standard ToNearest_TieEven (opt-out: ZB_STRICT_NEON_FPCR=1).
        cfg.unsafe_optimizations = true;
        cfg.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreStandardFPCRValue;
    }
    if (lockfree_exclusive_enabled()) {
        // Opt-in only: bypassing the global exclusive monitor can cause ABA deadlocks in
        // lock-free multithreaded queues/semaphores (e.g. Unity JobQueue / GfxDeviceWorker).
        cfg.unsafe_optimizations = true;
        cfg.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
    }
    if (unsafe_fp_enabled()) {
        cfg.unsafe_optimizations = true;
        cfg.optimizations |= Dynarmic::OptimizationFlag::Unsafe_UnfuseFMA |
                             Dynarmic::OptimizationFlag::Unsafe_IgnoreStandardFPCRValue |
                             Dynarmic::OptimizationFlag::Unsafe_ReducedErrorFP |
                             Dynarmic::OptimizationFlag::Unsafe_InaccurateNaN;
    }
    return cfg;
}

}  // namespace

void set_unsafe_fp_override(bool enabled) {
    g_unsafe_fp_override.store(enabled ? 1 : 0, std::memory_order_release);
}

std::shared_ptr<Dynarmic::A32::SharedCodeCache> create_shared_code_cache(
    GuestMemory& mem, Dynarmic::ExclusiveMonitor* monitor, Dynarmic::A32::UserCallbacks* code_callbacks,
    bool precise_faults, std::size_t code_cache_size) {
    auto cfg = make_a32_user_config(mem, monitor, code_callbacks, 0, precise_faults, code_cache_size, nullptr);
    return std::make_shared<Dynarmic::A32::SharedCodeCache>(std::move(cfg));
}

GuestThread::GuestThread(GuestMemory& mem, Dynarmic::ExclusiveMonitor* monitor, std::size_t processor_id,
                         bool precise_faults, std::size_t code_cache_size,
                         std::shared_ptr<Dynarmic::A32::SharedCodeCache> shared_code_cache)
    : mem_(mem), processor_id_(processor_id), halts_on_memory_access_(precise_faults) {
    auto cfg = make_a32_user_config(mem, monitor, this, processor_id, precise_faults, code_cache_size,
                                    std::move(shared_code_cache));
    jit_ = std::make_unique<Dynarmic::A32::Jit>(cfg);
}

GuestThread::~GuestThread() = default;

void GuestThread::reset_for_reuse() {
    jit_->ClearHalt(kStopHalt | kInterruptHalt | kSampleHalt | kMemoryAbortHalt |
                    Dynarmic::HaltReason::CacheInvalidation);
    jit_->Regs().fill(0);
    jit_->ExtRegs().fill(0);
    jit_->SetCpsr(0x10u);
    jit_->SetFpscr(0u);
    jit_->CoprocState(Cp15::kTpIdrUroSlot) = 0;
    jit_->CoprocState(Cp15::kTpIdrUrwSlot) = 0;
    pending_ = Stop{};
    pending_signals_.store(0, std::memory_order_release);
    for (auto& pair : pending_state_) {
        pair[0].store(0, std::memory_order_relaxed);
        pair[1].store(0, std::memory_order_relaxed);
    }
    for (auto& next : pending_next_read_) {
        next.store(0, std::memory_order_relaxed);
    }
    blocking_.store(0, std::memory_order_relaxed);
    clear_child_tid = 0;
    exit_status = 0;
    sigmask.store(0, std::memory_order_release);
    saved_sigmask.reset();
    syscall_restartable = false;
    altstack = g::stack32{0, 2 /* SS_DISABLE */, 0};
    call_depth = 0;
    child_code_cache_size = 0;
    tid = 0;
    host_tid.store(0, std::memory_order_release);
    leased_carrier.store(false, std::memory_order_release);
    set_gl_batch_addr(0);
    clear_gl_slot_addrs();
    unique_id_ = next_unique_id();
    set_host_phase(HostPhase::kNone, 0);
}

void GuestThread::add_gl_slot_addr(std::uint32_t addr) {
    if (addr == 0) return;
    for (const std::uint32_t existing : gl_slot_addrs_) {
        if (existing == addr) return;
    }
    for (std::uint32_t& slot : gl_slot_addrs_) {
        if (slot == 0) {
            slot = addr;
            return;
        }
    }
    gl_slot_addrs_.back() = addr;
}

std::array<std::uint32_t, 16>& GuestThread::regs() {
    return jit_->Regs();
}

std::array<std::uint32_t, 64>& GuestThread::ext_regs() {
    return jit_->ExtRegs();
}

std::uint32_t GuestThread::cpsr() const {
    return jit_->Cpsr();
}

std::uint32_t GuestThread::fpscr() const {
    return jit_->Fpscr();
}

void GuestThread::set_fpscr(std::uint32_t value) {
    jit_->SetFpscr(value);
}

void GuestThread::set_cpsr(std::uint32_t value) {
    jit_->SetCpsr(value);
}

std::uint32_t GuestThread::tls() const {
    return jit_->CoprocState(Cp15::kTpIdrUroSlot);
}

void GuestThread::set_tls(std::uint32_t value) {
    jit_->CoprocState(Cp15::kTpIdrUroSlot) = value;
}

// The translator throws for an instruction its backend cannot emit, and that throw crosses every
// entry into translated code: the run loop, a Java-to-guest native call, a nested guest call. It
// is caught here, at the one place they all share, and turned into the same stop a guest fault
// produces, so the caller unwinds normally and the report names the program counter instead of
// the process dying with "terminating".
Stop GuestThread::translator_gave_up(const char* reason) {
    const std::uint32_t pc = regs()[15];
    char detail[128];
    std::snprintf(detail, sizeof detail, "pc 0x%08x: %s", pc, reason != nullptr ? reason : "unknown");
    log("the translator gave up at %s", detail);
    runtime_report().note_jni_detail("translator-gave-up", detail, true);
    Stop stop;
    stop.kind = StopKind::Exception;
    stop.exception = Dynarmic::A32::Exception::UndefinedInstruction;
    stop.pc = pc;
    return stop;
}

Stop GuestThread::run() {
    pending_ = Stop{};
#if !defined(ZB_NO_TELEMETRY)
    // Single-producer counter: plain load+store avoids an atomic RMW on every JIT entry.
    run_entries_.store(run_entries_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    set_host_phase(HostPhase::kRun);
#endif
    for (;;) {
        Dynarmic::HaltReason reason{};
        try {
#if !defined(ZB_NO_TELEMETRY)
            in_run_.store(true, std::memory_order_release);
#endif
            reason = jit_->Run();
#if !defined(ZB_NO_TELEMETRY)
            in_run_.store(false, std::memory_order_release);
#endif
        } catch (const std::exception& failure) {
#if !defined(ZB_NO_TELEMETRY)
            in_run_.store(false, std::memory_order_release);
#endif
            return translator_gave_up(failure.what());
        } catch (...) {
#if !defined(ZB_NO_TELEMETRY)
            in_run_.store(false, std::memory_order_release);
#endif
            return translator_gave_up(nullptr);
        }
        const bool memory_abort = Dynarmic::Has(reason, kMemoryAbortHalt);
        jit_->ClearHalt(kStopHalt | kMemoryAbortHalt);
        // A MemoryAbort with no pending stop is a sample request: check_access sets a pending
        // memory fault before it ever halts, so a genuine fault is not mistaken for one.
        const bool sampling = Dynarmic::Has(reason, kSampleHalt) ||
                              (memory_abort && pending_.kind == StopKind::None);
        if (sampling) {
            jit_->ClearHalt(kSampleHalt);
            publish_pc_sample();
        }
        if (pending_.kind == StopKind::None && Dynarmic::Has(reason, kInterruptHalt)) {
            jit_->ClearHalt(kInterruptHalt);
            pending_.kind = StopKind::Interrupted;
            break;
        }
        // Another thread invalidated translated code while we were running; the JIT applies
        // the invalidation at the start of the next Run().
        if (pending_.kind == StopKind::None && Dynarmic::Has(reason, Dynarmic::HaltReason::CacheInvalidation)) continue;
        // A sample request is not a stop: publish and keep running.
        if (sampling && pending_.kind == StopKind::None) continue;
        break;
    }
    Stop s = pending_;
    if (s.kind != StopKind::Exception) s.pc = jit_->Regs()[15];
#if !defined(ZB_NO_TELEMETRY)
    publish_diagnostic_regs();
    set_host_phase(HostPhase::kNone);
#endif
    return s;
}

std::optional<GuestResult> GuestThread::call(std::uint32_t target, const GuestCall& args,
                                             const GuestStopHandler& handle_stop) {
    if (in_fast_svc_) {
        log("internal error: nested guest call attempted inside in-JIT fast svc");
        std::abort();
    }
    const auto saved_regs = regs();
    const auto saved_ext = ext_regs();
    const std::uint32_t saved_cpsr = cpsr();
    const std::uint32_t saved_fpscr = fpscr();

    const auto restore = [&] {
        regs() = saved_regs;
        ext_regs() = saved_ext;
        set_cpsr(saved_cpsr);
        set_fpscr(saved_fpscr);
    };

    const std::uint64_t bytes = static_cast<std::uint64_t>(args.stack.size()) * 4;
    if (bytes > saved_regs[13]) return std::nullopt;
    const std::uint32_t call_sp = static_cast<std::uint32_t>((saved_regs[13] - bytes) & ~7u);
    std::uint8_t* stack = mem_.host_ptr(call_sp, bytes, kPageWrite);
    if (bytes != 0 && stack == nullptr) return std::nullopt;
    if (bytes != 0) std::memcpy(stack, args.stack.data(), static_cast<std::size_t>(bytes));

    regs()[0] = args.regs[0];
    regs()[1] = args.regs[1];
    regs()[2] = args.regs[2];
    regs()[3] = args.regs[3];
    regs()[13] = call_sp;
    regs()[14] = kHostReturnAddress;
    regs()[15] = target & ~1u;
    // A fresh call starts outside any IT block with little-endian data; only T follows the target.
    set_cpsr((saved_cpsr & ~(kCpsrThumb | kCpsrItMask | kCpsrEndian)) | ((target & 1u) ? kCpsrThumb : 0));

    ++call_depth;
    struct CallScope {
        int& depth;
        const decltype(restore)& fn;
        ~CallScope() {
            --depth;
            fn();
        }
    } scope{call_depth, restore};

    std::optional<GuestResult> result;
    for (;;) {
        const Stop stop = run();
        if (stop.kind == StopKind::Svc && stop.swi == kHostReturnSwi) {
            if (regs()[13] == call_sp) {
                result = GuestResult{regs()[0], regs()[1]};
                break;
            }
            // Not this frame's return: the handler treats the svc as an illegal instruction.
            log("host-to-guest return with sp 0x%08x, frame sp 0x%08x: a longjmp or unwind crossed the "
                "host-to-guest call frame",
                regs()[13], call_sp);
        }
        if (!handle_stop(stop)) break;
    }
    return result;
}

void GuestThread::invalidate(std::uint32_t addr, std::uint64_t len) {
    if (len == 0) return;
    if (len >= kGuestSpaceSize || static_cast<std::uint64_t>(addr) + len > kGuestSpaceSize) {
        jit_->ClearCache();
        return;
    }
    jit_->InvalidateCacheRange(addr, static_cast<std::size_t>(len));
}

void GuestThread::begin_blocking() {
    blocking_.store(1, std::memory_order_seq_cst);
}

void GuestThread::end_blocking() {
    blocking_.store(0, std::memory_order_seq_cst);
}

void GuestThread::interrupt() {
    // seq_cst: the poster sets the pending bit before reading this flag, and the waiter sets the
    // flag before it checks for pending signals, so at least one of the two sees the other.
    const std::int32_t active = host_tid.load(std::memory_order_seq_cst);
    const std::int32_t target = active != 0 ? active : tid;
    if (blocking_.load(std::memory_order_seq_cst) == 0 || target == 0) return;
    ::syscall(SYS_tgkill, ::getpid(), target, host_interrupt_signal());
}

void GuestThread::request_stop() {
    jit_->HaltExecution(kInterruptHalt);
    wake();
    interrupt();
}

void GuestThread::post_signal(const g::siginfo32& info) {
    const int sig = info.si_signo;
    if (sig < 1 || sig > 64) return;
    const std::size_t sig_idx = static_cast<std::size_t>(sig);
    const std::uint64_t bit = 1ULL << (sig - 1);
    const std::uint8_t first = pending_next_read_[sig_idx].load(std::memory_order_relaxed) & 1u;
    for (std::uint8_t attempt = 0; attempt < 2; ++attempt) {
        const std::size_t buf = static_cast<std::size_t>((first + attempt) & 1u);
        std::uint8_t expected = 0;
        if (pending_state_[sig_idx][buf].compare_exchange_strong(
                expected, 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
            pending_info_[sig_idx][buf] = info;
            pending_state_[sig_idx][buf].store(2, std::memory_order_release);
            break;
        }
    }
    pending_signals_.fetch_or(bit, std::memory_order_seq_cst);
    jit_->HaltExecution(kInterruptHalt);
    wake();
    interrupt();
}

void GuestThread::park(std::uint32_t token) {
    ::syscall(SYS_futex, &park_word_, FUTEX_WAIT_PRIVATE, token, nullptr, nullptr, 0);
}

void GuestThread::wake() {
    park_word_.fetch_add(1);
    ::syscall(SYS_futex, &park_word_, FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
}

bool GuestThread::take_signal(std::uint64_t blocked, g::siginfo32& out) {
    for (;;) {
        const std::uint64_t pending = pending_signals_.load(std::memory_order_acquire);
        const std::uint64_t deliverable = pending & ~blocked;
        if (deliverable == 0) return false;
        const int bit = std::countr_zero(deliverable);
        const std::uint64_t mask = 1ULL << bit;
        const std::size_t sig_idx = static_cast<std::size_t>(bit + 1);
        const std::uint8_t first = pending_next_read_[sig_idx].load(std::memory_order_relaxed) & 1u;
        for (std::uint8_t attempt = 0; attempt < 2; ++attempt) {
            const std::size_t buf = static_cast<std::size_t>((first + attempt) & 1u);
            std::uint8_t expected = 2;
            if (pending_state_[sig_idx][buf].compare_exchange_strong(
                    expected, 3, std::memory_order_acq_rel, std::memory_order_acquire)) {
                out = pending_info_[sig_idx][buf];
                pending_state_[sig_idx][buf].store(0, std::memory_order_release);
                pending_next_read_[sig_idx].store(static_cast<std::uint8_t>(buf ^ 1u),
                                                  std::memory_order_relaxed);
                const std::size_t other = buf ^ 1u;
                if (pending_state_[sig_idx][other].load(std::memory_order_acquire) != 2) {
                    pending_signals_.fetch_and(~mask, std::memory_order_seq_cst);
                    if (pending_state_[sig_idx][0].load(std::memory_order_seq_cst) == 2 ||
                        pending_state_[sig_idx][1].load(std::memory_order_seq_cst) == 2) {
                        pending_signals_.fetch_or(mask, std::memory_order_seq_cst);
                    }
                }
                return true;
            }
        }
        // No slot is currently ready (2): either a delayed fetch_or from an already-consumed
        // slot arrived, or a producer is mid-write (1) and will call fetch_or after setting 2.
        pending_signals_.fetch_and(~mask, std::memory_order_seq_cst);
        if (pending_state_[sig_idx][0].load(std::memory_order_seq_cst) == 2 ||
            pending_state_[sig_idx][1].load(std::memory_order_seq_cst) == 2) {
            pending_signals_.fetch_or(mask, std::memory_order_seq_cst);
        }
    }
}

void GuestThread::halt() {
    jit_->HaltExecution(kStopHalt);
}

void GuestThread::request_pc_sample() {
    sample_requested_.store(true, std::memory_order_release);
    // Safe from any host thread: Dynarmic ORs the bit into its halt word atomically, and the next
    // halt check the JIT performs returns to run(). A request that arrives while this thread is
    // not in translated code stays pending until it is; the JIT then returns at once.
    //
    // With check_halt_on_memory_access the JIT emits a halt test after every memory access, so
    // MemoryAbort is the only bit that can break a loop which never returns to the dispatcher;
    // that path also stores the accessing instruction into regs[15] before returning.
    jit_->HaltExecution(halts_on_memory_access_ ? kMemoryAbortHalt : kSampleHalt);
}

void GuestThread::publish_diagnostic_regs() {
    const auto& registers = jit_->Regs();
    const std::uint32_t cpsr_val = jit_->Cpsr();
    const std::uint32_t seq = diag_seq_.load(std::memory_order_relaxed);
    // The release fence orders the odd sequence increment before the payload stores without
    // emitting a redundant stlr on diag_seq_ before dmb ish.
    diag_seq_.store(seq + 1u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    diag_pc_.store(registers[15], std::memory_order_relaxed);
    diag_lr_.store(registers[14], std::memory_order_relaxed);
    diag_sp_.store(registers[13], std::memory_order_relaxed);
    diag_fp_.store(registers[11], std::memory_order_relaxed);
    diag_cpsr_.store(cpsr_val, std::memory_order_relaxed);
    for (std::size_t i = 0; i < 4; ++i) {
        diag_arg_[i].store(registers[i], std::memory_order_relaxed);
    }
    diag_seq_.store(seq + 2u, std::memory_order_release);
}

bool GuestThread::read_diagnostic_regs(DiagnosticRegs& out) const {
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        const std::uint32_t s1 = diag_seq_.load(std::memory_order_acquire);
        if (s1 == 0) return false;
        if ((s1 & 1u) != 0) continue;
        DiagnosticRegs snap;
        snap.pc = diag_pc_.load(std::memory_order_relaxed);
        snap.lr = diag_lr_.load(std::memory_order_relaxed);
        snap.sp = diag_sp_.load(std::memory_order_relaxed);
        snap.fp = diag_fp_.load(std::memory_order_relaxed);
        snap.cpsr = diag_cpsr_.load(std::memory_order_relaxed);
        for (std::size_t i = 0; i < 4; ++i) {
            snap.arg[i] = diag_arg_[i].load(std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        if (diag_seq_.load(std::memory_order_relaxed) == s1) {
            out = snap;
            return true;
        }
    }
    return false;
}

// Runs on the thread that owns the JIT, with its registers committed, so `regs()` is the live
// guest state rather than the stale snapshot left by the last syscall or host call.
void GuestThread::publish_pc_sample() {
    if (!sample_requested_.exchange(false, std::memory_order_acq_rel)) return;
    publish_diagnostic_regs();
    const auto& registers = jit_->Regs();
    sample_pc_.store(registers[15], std::memory_order_relaxed);
    sample_lr_.store(registers[14], std::memory_order_relaxed);
    sample_sp_.store(registers[13], std::memory_order_relaxed);
    sample_fp_.store(registers[11], std::memory_order_relaxed);
    sample_cpsr_.store(jit_->Cpsr(), std::memory_order_relaxed);
    sample_sequence_.fetch_add(1, std::memory_order_release);
}

bool GuestThread::read_pc_sample(std::uint32_t& pc, std::uint32_t& lr, std::uint32_t& sp,
                                 std::uint32_t& fp, std::uint32_t& cpsr,
                                 std::uint32_t& sequence) const {
    sequence = sample_sequence_.load(std::memory_order_acquire);
    if (sequence == 0) return false;
    pc = sample_pc_.load(std::memory_order_relaxed);
    lr = sample_lr_.load(std::memory_order_relaxed);
    sp = sample_sp_.load(std::memory_order_relaxed);
    fp = sample_fp_.load(std::memory_order_relaxed);
    cpsr = sample_cpsr_.load(std::memory_order_relaxed);
    return true;
}

bool GuestThread::check_access(std::uint32_t vaddr, std::uint32_t len, std::uint8_t need, bool write) {
    if (mem_.accessible(vaddr, len, need)) return true;
    if (pending_.kind == StopKind::None) {
        pending_.kind = StopKind::MemoryFault;
        pending_.fault_addr = vaddr;
        pending_.fault_write = write;
    }
    jit_->HaltExecution(kMemoryAbortHalt);
    return false;
}

std::uint8_t GuestThread::MemoryRead8(std::uint32_t vaddr) {
    return check_access(vaddr, 1, kPageRead, false) ? mem_.base()[vaddr] : 0;
}

std::uint16_t GuestThread::MemoryRead16(std::uint32_t vaddr) {
    return check_access(vaddr, 2, kPageRead, false) ? load<std::uint16_t>(mem_.base() + vaddr) : 0;
}

std::uint32_t GuestThread::MemoryRead32(std::uint32_t vaddr) {
    return check_access(vaddr, 4, kPageRead, false) ? load<std::uint32_t>(mem_.base() + vaddr) : 0;
}

std::uint64_t GuestThread::MemoryRead64(std::uint32_t vaddr) {
    return check_access(vaddr, 8, kPageRead, false) ? load<std::uint64_t>(mem_.base() + vaddr) : 0;
}

void GuestThread::MemoryWrite8(std::uint32_t vaddr, std::uint8_t value) {
    if (check_access(vaddr, 1, kPageWrite, true)) mem_.base()[vaddr] = value;
}

void GuestThread::MemoryWrite16(std::uint32_t vaddr, std::uint16_t value) {
    if (check_access(vaddr, 2, kPageWrite, true)) store(mem_.base() + vaddr, value);
}

void GuestThread::MemoryWrite32(std::uint32_t vaddr, std::uint32_t value) {
    if (check_access(vaddr, 4, kPageWrite, true)) store(mem_.base() + vaddr, value);
}

void GuestThread::MemoryWrite64(std::uint32_t vaddr, std::uint64_t value) {
    if (check_access(vaddr, 8, kPageWrite, true)) store(mem_.base() + vaddr, value);
}

namespace {

std::mutex& unaligned_exclusive_mutex() {
    static std::mutex mu;
    return mu;
}

template <typename T>
bool atomic_write_exclusive(std::uint8_t* base, std::uint32_t vaddr, T value, T expected) {
    if constexpr (sizeof(T) == 1) {
        return __atomic_compare_exchange_n(base + vaddr, &expected, value, false, __ATOMIC_SEQ_CST,
                                           __ATOMIC_SEQ_CST);
    } else {
        if ((vaddr & (sizeof(T) - 1)) == 0) {
            return __atomic_compare_exchange_n(reinterpret_cast<T*>(base + vaddr), &expected, value,
                                               false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        }
        std::lock_guard<std::mutex> lock(unaligned_exclusive_mutex());
        T current{};
        std::memcpy(&current, base + vaddr, sizeof(T));
        if (current != expected) return false;
        std::memcpy(base + vaddr, &value, sizeof(T));
        return true;
    }
}

}  // namespace

// Hardware CAS when naturally aligned (matching JIT fastmem LDAXR/STLXR), with mutex fallback
// only for rare unaligned exclusive accesses.
bool GuestThread::MemoryWriteExclusive8(std::uint32_t vaddr, std::uint8_t value, std::uint8_t expected) {
    if (!check_access(vaddr, 1, kPageRead | kPageWrite, true)) return false;
    return atomic_write_exclusive<std::uint8_t>(mem_.base(), vaddr, value, expected);
}

bool GuestThread::MemoryWriteExclusive16(std::uint32_t vaddr, std::uint16_t value, std::uint16_t expected) {
    if (!check_access(vaddr, 2, kPageRead | kPageWrite, true)) return false;
    return atomic_write_exclusive<std::uint16_t>(mem_.base(), vaddr, value, expected);
}

bool GuestThread::MemoryWriteExclusive32(std::uint32_t vaddr, std::uint32_t value, std::uint32_t expected) {
    if (!check_access(vaddr, 4, kPageRead | kPageWrite, true)) return false;
    return atomic_write_exclusive<std::uint32_t>(mem_.base(), vaddr, value, expected);
}

bool GuestThread::MemoryWriteExclusive64(std::uint32_t vaddr, std::uint64_t value, std::uint64_t expected) {
    if (!check_access(vaddr, 8, kPageRead | kPageWrite, true)) return false;
    return atomic_write_exclusive<std::uint64_t>(mem_.base(), vaddr, value, expected);
}

std::optional<std::uint32_t> GuestThread::MemoryReadCode(std::uint32_t vaddr) {
    if (!mem_.accessible(vaddr, 4, kPageExec)) return std::nullopt;
    // Mark translated BEFORE reading code bytes (seq_cst pairs with has_translated in cacheflush).
    mem_.mark_translated(vaddr, 4);
    return load<std::uint32_t>(mem_.base() + vaddr);
}

bool GuestThread::IsReadOnlyMemory(std::uint32_t vaddr) {
    if (!mem_.accessible(vaddr, 8, kPageRead) || mem_.any_flag(vaddr, 8, kPageWrite) ||
        mem_.any_flag(vaddr, 8, kPageShared)) {
        return false;
    }
    if (mem_.accessible(vaddr, 8, kPageExec)) {
        mem_.mark_translated(vaddr, 8);
        mem_.mark_rodata_folded(vaddr, 8);
        if (!mem_.accessible(vaddr, 8, kPageRead | kPageExec) ||
            mem_.any_flag(vaddr, 8, kPageWrite) || mem_.any_flag(vaddr, 8, kPageShared)) {
            return false;
        }
        return true;
    }
    // Only fold private file-backed read-only pages (ELF .rodata / RELRO), never anonymous
    // PROT_READ mappings (e.g. allocator/GC pages whose unmap/mprotect would trigger ClearCache).
    if (!mem_.accessible(vaddr, 8, kPageFileBacked)) {
        return false;
    }
    mem_.mark_rodata_folded(vaddr, 8);
    if (!mem_.accessible(vaddr, 8, kPageRead | kPageFileBacked) ||
        mem_.any_flag(vaddr, 8, kPageWrite) || mem_.any_flag(vaddr, 8, kPageShared)) {
        return false;
    }
    return true;
}

void GuestThread::InterpreterFallback(std::uint32_t pc, std::size_t num_instructions) {
    log("interpreter fallback requested at pc 0x%08x (%zu instructions)", pc, num_instructions);
    if (pending_.kind == StopKind::None) {
        pending_.kind = StopKind::Exception;
        pending_.exception = Dynarmic::A32::Exception::UndefinedInstruction;
        pending_.pc = pc;
    }
    halt();
}

void GuestThread::CallSVC(std::uint32_t swi) {
    if (pending_.kind == StopKind::None && fast_svc_handler_ != nullptr &&
        !has_pending_signals(sigmask.load(std::memory_order_acquire))) {
        in_fast_svc_ = true;
        const bool handled = fast_svc_handler_(fast_svc_ctx_, *this, swi);
        in_fast_svc_ = false;
        if (handled) return;
    }
    if (pending_.kind == StopKind::None) {
        pending_.kind = StopKind::Svc;
        pending_.swi = swi;
    }
    halt();
}

void GuestThread::ExceptionRaised(std::uint32_t pc, Dynarmic::A32::Exception exception) {
    if (pending_.kind == StopKind::None) {
        pending_.kind = StopKind::Exception;
        pending_.exception = exception;
        pending_.pc = pc;
    }
    halt();
}

}  // namespace zb
