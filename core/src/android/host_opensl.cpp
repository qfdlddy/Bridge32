#include "zb/host_opensl.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <utility>

#ifdef __linux__
#include <linux/futex.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#endif

#include "cpu_tuning.h"
#include "zb/log.h"
#include "zb/opensl_hostcalls.h"
#include "zb/process.h"
#include "zb/runtime_report.h"

namespace zb {

namespace {

// OpenSL ES constants the guest sends. SL_IID_* are the literal values the guest stub exports
// (guest/stubs/libOpenSLES.S); FMOD dereferences dlsym's result, so it forwards these words.
constexpr std::uint32_t kSlIidObject = 0x7B010000u;
constexpr std::uint32_t kSlIidEngine = 0x7B010001u;
constexpr std::uint32_t kSlIidPlay = 0x7B010002u;
constexpr std::uint32_t kSlIidRecord = 0x7B010003u;
constexpr std::uint32_t kSlIidOutputMix = 0x7B010004u;
constexpr std::uint32_t kSlIidVolume = 0x7B010005u;
constexpr std::uint32_t kSlIidBufferQueue = 0x7B010006u;
constexpr std::uint32_t kSlIidAndroidSimpleBufferQueue = 0x7B010007u;
constexpr std::uint32_t kSlIidAndroidConfiguration = 0x7B010008u;
// The reserved space all guest SL_IID_* values live in (guest/stubs/libOpenSLES.S). Every id
// Android exports is there, including the ones this bridge does not serve, so GetInterface can
// tell "a real interface we do not implement" apart from "not an interface id at all".
constexpr std::uint32_t kSlIidSpaceBase = 0x7B010000u;
constexpr std::uint32_t kSlIidSpaceMask = 0xFFFF0000u;

constexpr std::uint32_t kSlDataLocatorBufferQueue = 2u;
constexpr std::uint32_t kSlDataLocatorAndroidSimpleBufferQueue = 0x800007BDu;
constexpr std::uint32_t kSlDataLocatorOutputMix = 4u;
constexpr std::uint32_t kSlDataFormatPcm = 2u;

constexpr std::uint32_t kSlResultPreconditionsViolated = 1u;
constexpr std::uint32_t kSlResultMemoryFailure = 3u;
constexpr std::uint32_t kSlResultContentUnsupported = 9u;

constexpr std::uint32_t kGuestStructWords = 3;  // { vtable, handle, kind }
constexpr std::uint32_t kGuestStructBytes = kGuestStructWords * 4;

constexpr std::uint32_t kSlObjectSlotRealize = 0;
constexpr std::uint32_t kSlObjectSlotResume = 1;
constexpr std::uint32_t kSlObjectSlotGetState = 2;
constexpr std::uint32_t kSlObjectSlotGetInterface = 3;
constexpr std::uint32_t kSlObjectSlotRegisterCallback = 4;
constexpr std::uint32_t kSlObjectSlotAbortAsyncOperation = 5;
constexpr std::uint32_t kSlObjectSlotDestroy = 6;
constexpr std::uint32_t kSlObjectSlotSetPriority = 7;
constexpr std::uint32_t kSlObjectSlotGetPriority = 8;
constexpr std::uint32_t kSlObjectSlotSetLossOfControlInterfaces = 9;

constexpr std::uint32_t kSlEngineSlotCreateAudioPlayer = 2;
constexpr std::uint32_t kSlEngineSlotCreateAudioRecorder = 3;
constexpr std::uint32_t kSlEngineSlotCreateOutputMix = 7;

constexpr std::uint32_t kSlPlaySlotSetPlayState = 0;
constexpr std::uint32_t kSlPlaySlotGetPlayState = 1;
constexpr std::uint32_t kSlPlaySlotRegisterCallback = 4;

constexpr std::uint32_t kSlPlayStateStopped = 1;
constexpr std::uint32_t kSlPlayStatePlaying = 3;

constexpr std::uint32_t kRingCapacityBytes = 131072u;  // 128 KiB (~682 ms @ 48 kHz stereo 16-bit)
constexpr std::uint32_t kRingCapacityMask = kRingCapacityBytes - 1u;
constexpr std::uint32_t kDefaultBaseCushionMs = 96u;
constexpr std::uint32_t kDefaultMaxCushionMs = 220u;
constexpr std::uint32_t kMinHostBuffers = 6u;
constexpr std::uint32_t kMaxHostBuffers = 16u;

bool direct_audio_env_enabled() {
    static const bool direct = [] {
        const char* val = std::getenv("ZB_AUDIO_DIRECT");
        return val != nullptr && val[0] != '\0' && std::strcmp(val, "0") != 0;
    }();
    return direct;
}

std::uint32_t configured_base_cushion_ms() {
    static const std::uint32_t ms = [] {
        const char* val = std::getenv("ZB_AUDIO_BUFFER_MS");
        if (val != nullptr && val[0] != '\0') {
            char* end = nullptr;
            const unsigned long parsed = std::strtoul(val, &end, 10);
            if (end != val && *end == '\0' && parsed >= 32 && parsed <= 240) {
                return static_cast<std::uint32_t>(parsed);
            }
        }
        return kDefaultBaseCushionMs;
    }();
    return ms;
}

void apply_fade_in_i16(std::uint8_t* data, std::uint32_t frames, std::uint32_t channels,
                       std::uint32_t fade_frames) {
    const std::uint32_t n = std::min(frames, fade_frames);
    if (n == 0) return;
    auto* samples = reinterpret_cast<std::int16_t*>(data);
    for (std::uint32_t f = 0; f < n; ++f) {
        const std::int32_t num = static_cast<std::int32_t>(f);
        const std::int32_t den = static_cast<std::int32_t>(n);
        for (std::uint32_t ch = 0; ch < channels; ++ch) {
            const std::size_t idx = static_cast<std::size_t>(f) * channels + ch;
            samples[idx] = static_cast<std::int16_t>((static_cast<std::int32_t>(samples[idx]) * num) / den);
        }
    }
}

void apply_fade_out_i16(std::uint8_t* data, std::uint32_t frames, std::uint32_t channels,
                        std::uint32_t fade_frames) {
    const std::uint32_t n = std::min(frames, fade_frames);
    if (n == 0) return;
    const std::uint32_t start = frames - n;
    auto* samples = reinterpret_cast<std::int16_t*>(data);
    for (std::uint32_t i = 0; i < n; ++i) {
        const std::int32_t rem = static_cast<std::int32_t>(n - 1 - i);
        const std::int32_t den = static_cast<std::int32_t>(n);
        for (std::uint32_t ch = 0; ch < channels; ++ch) {
            const std::size_t idx = static_cast<std::size_t>(start + i) * channels + ch;
            samples[idx] = static_cast<std::int16_t>((static_cast<std::int32_t>(samples[idx]) * rem) / den);
        }
    }
}

void write_decay_ramp_i16(std::uint8_t* data, std::uint32_t frames, std::uint32_t channels,
                          const std::int16_t last_sample[2], std::uint32_t fade_frames) {
    const std::uint32_t n = std::min(frames, fade_frames);
    if (n == 0) return;
    auto* samples = reinterpret_cast<std::int16_t*>(data);
    for (std::uint32_t f = 0; f < n; ++f) {
        const std::int32_t rem = static_cast<std::int32_t>(n - 1 - f);
        const std::int32_t den = static_cast<std::int32_t>(n);
        for (std::uint32_t ch = 0; ch < channels; ++ch) {
            const std::size_t idx = static_cast<std::size_t>(f) * channels + ch;
            samples[idx] =
                static_cast<std::int16_t>((static_cast<std::int32_t>(last_sample[ch]) * rem) / den);
        }
    }
}

constexpr std::uint32_t kSlQueueSlotEnqueue = 0;
constexpr std::uint32_t kSlQueueSlotClear = 1;
constexpr std::uint32_t kSlQueueSlotGetState = 2;
constexpr std::uint32_t kSlQueueSlotRegisterCallback = 3;

constexpr std::uint32_t kSlConfigSlotSetConfiguration = 0;

constexpr char kSlAndroidKeyStreamType[] = "androidPlaybackStreamType";

// Call census for the OpenSL path (HostOpenSl::note_call). The names are static literals, so the
// ring below can keep pointers to them.
constexpr unsigned kCensusNames = 24;   // distinct method names, bounded like the GLES census
constexpr unsigned kRecentCalls = 6;    // control calls kept, oldest first

constexpr unsigned kPublishedNames = 10;  // census entries kept in the report

struct CallCensus {
    std::mutex mutex;
    const char* names[kCensusNames] = {};
    std::uint64_t succeeded[kCensusNames] = {};
    std::uint64_t failed[kCensusNames] = {};
    unsigned used = 0;
    std::uint64_t calls = 0;      // every call, including the ones past kCensusNames
    std::uint64_t unlisted = 0;   // calls whose name had no census slot left
    struct Recent {
        const char* name = nullptr;
        std::uint32_t result = 0;
        // The one argument that distinguishes two otherwise identical control calls: for
        // SetPlayState that is the requested state, so a route change shows whether the guest
        // asked to play again or left the stream paused.
        std::uint32_t detail = 0;
    };
    Recent recent[kRecentCalls];
    unsigned next_recent = 0;
    // Lock-free fast counter for steady-state successful Enqueue calls on the RT audio thread.
    std::atomic<std::uint64_t> bulk_enqueue_ok{0};
};

CallCensus& call_census() {
    static CallCensus census;
    return census;
}

// Enqueue is the only method on the refill path (tens of calls a second while sound plays), so it
// is counted but kept out of the ring unless it fails: the ring has to describe the control
// sequence a route change produces, not the steady state.
bool is_bulk_call(const char* name) { return std::strcmp(name, "enqueue") == 0; }

const char* object_call_name(unsigned slot) {
    switch (slot) {
    case kSlObjectSlotRealize: return "realize";
    case kSlObjectSlotResume: return "resume";
    case kSlObjectSlotGetState: return "state";
    case kSlObjectSlotGetInterface: return "iface";
    case kSlObjectSlotRegisterCallback: return "registerCb";
    case kSlObjectSlotAbortAsyncOperation: return "abort";
    case kSlObjectSlotDestroy: return "destroy";
    case kSlObjectSlotSetPriority: return "setPrio";
    case kSlObjectSlotGetPriority: return "getPrio";
    case kSlObjectSlotSetLossOfControlInterfaces: return "setLoss";
    default: return "object?";
    }
}

const char* engine_call_name(unsigned slot) {
    switch (slot) {
    case kSlEngineSlotCreateAudioPlayer: return "createPlayer";
    case kSlEngineSlotCreateAudioRecorder: return "createRecorder";
    case kSlEngineSlotCreateOutputMix: return "createMix";
    default: return "engine?";
    }
}

const char* play_call_name(unsigned slot) {
    switch (slot) {
    case kSlPlaySlotSetPlayState: return "setPlay";
    case kSlPlaySlotGetPlayState: return "getPlay";
    case kSlPlaySlotRegisterCallback: return "playCb";
    default: return "play?";
    }
}

const char* queue_call_name(unsigned slot) {
    switch (slot) {
    case kSlQueueSlotEnqueue: return "enqueue";
    case kSlQueueSlotClear: return "clear";
    case kSlQueueSlotGetState: return "queueState";
    case kSlQueueSlotRegisterCallback: return "queueCb";
    default: return "queue?";
    }
}

const char* config_call_name(unsigned slot) {
    switch (slot) {
    case kSlConfigSlotSetConfiguration: return "config";
    default: return "config?";
    }
}

}  // namespace

HostOpenSl::Call::Call(HostOpenSl& host, GuestThread& thread, std::uint32_t index)
    : host_(host), thread_(thread), index_(index),
      regs_{thread.regs()[0], thread.regs()[1], thread.regs()[2], thread.regs()[3]},
      sp_(thread.regs()[13]) {
    // Capture arguments before installing the default result.
    thread_.regs()[0] = 0;
    thread_.regs()[1] = 0;
}

std::uint32_t HostOpenSl::Call::arg(unsigned position) {
    if (position < 4) return regs_[position];
    const std::uint64_t address = static_cast<std::uint64_t>(sp_) + 4u * (position - 4u);
    if (address + 4 > kGuestSpaceSize) {
        valid_ = false;
        return 0;
    }
    const std::uint8_t* source =
        host_.runtime_.memory().host_ptr(static_cast<std::uint32_t>(address), 4, kPageRead);
    if (source == nullptr) {
        valid_ = false;
        return 0;
    }
    std::uint32_t value = 0;
    std::memcpy(&value, source, 4);
    return value;
}

struct HostOpenSl::DecoupledStream {
    HostOpenSl* host = nullptr;
    std::uint32_t channels = 2;
    std::uint32_t sample_rate_hz = 48000;
    std::uint32_t bytes_per_frame = 4;
    std::uint32_t bytes_per_ms = 192;
    std::uint32_t fade_frames = 144;
    std::uint32_t guest_num_buffers = 4;
    std::uint32_t host_num_buffers = 6;
    std::uint32_t base_cushion_ms = kDefaultBaseCushionMs;
    std::uint32_t max_cushion_ms = kDefaultMaxCushionMs;

    std::atomic<bool> active{true};
    std::atomic<bool> stopping{false};
    std::atomic<bool> clearing{false};
    std::atomic<std::uint32_t> rt_in_callback{0};
    std::atomic<std::uint32_t> play_state{kSlPlayStateStopped};
    std::atomic<bool> hw_primed{false};

    // Protects guest-side Enqueue/Clear/SetPlayState/prime operations; NEVER taken on RT thread
    // and NEVER held across invoke_guest_with_carrier().
    std::mutex guest_mutex;
    // Protects callback metadata and pump_thread start; NEVER taken on RT thread.
    std::mutex control_mutex;

    std::atomic<void*> real_queue{nullptr};
    bool rt_callback_registered = false;
    std::uint32_t guest_queue_struct = 0;
    std::uint32_t guest_callback = 0;
    std::uint32_t guest_context = 0;

    // Lock-free SPSC byte ring buffer (guest Enqueue writes, Android OpenSL RT callback reads).
    std::vector<std::uint8_t> ring;
    std::atomic<std::uint64_t> write_pos{0};
    std::atomic<std::uint64_t> read_pos{0};

    // Host-owned FIFO slab pool fed to Android OpenSL.
    std::vector<std::vector<std::uint8_t>> slabs;
    std::atomic<std::uint32_t> hw_chunk_bytes{0};
    std::uint32_t next_slab = 0;

    // Virtual OpenSL queue state exposed to the guest.
    std::atomic<std::uint32_t> virtual_queued{0};
    std::atomic<std::uint32_t> max_virtual_queued{0};
    std::atomic<std::uint32_t> virtual_index{0};

    // Adaptive jitter cushion & RT anti-click state.
    std::atomic<std::uint32_t> target_cushion_ms{kDefaultBaseCushionMs};
    std::atomic<std::uint32_t> target_cushion_bytes{0};
    std::atomic<bool> underrun_bump_requested{false};
    std::atomic<bool> audible_seen{false};
    std::atomic<std::uint64_t> rt_underruns{0};
    std::atomic<std::uint64_t> rt_underruns_audible{0};
    std::atomic<std::uint64_t> guest_cb_max_us{0};
    std::atomic<std::uint64_t> guest_cb_audible_max_us{0};
    std::atomic<std::uint64_t> guest_cb_count{0};

    // Owned exclusively by RT callback (or by guest_mutex while hw_primed == false / cleared).
    bool was_underrun = true;
    std::int16_t last_sample[2] = {0, 0};

    // Lock-free futex wakeup for the async guest pump thread.
    std::atomic<std::uint32_t> pump_wake_seq{0};
    std::atomic<bool> pump_sleeping{false};
    std::thread pump_thread;
    bool pump_started = false;
#ifndef __linux__
    std::mutex wake_mutex;
    std::condition_variable wake_cv;
#endif

    DecoupledStream(HostOpenSl* owner, const OpenSlBackend::PcmFormat& pcm,
                    std::uint32_t guest_bufs, std::uint32_t host_bufs)
        : host(owner),
          channels(pcm.num_channels),
          sample_rate_hz(std::max<std::uint32_t>(pcm.samples_per_sec / 1000u, 8000u)),
          bytes_per_frame(pcm.num_channels * 2u),
          bytes_per_ms(std::max<std::uint32_t>((sample_rate_hz * bytes_per_frame) / 1000u,
                                               bytes_per_frame)),
          fade_frames(std::max<std::uint32_t>((sample_rate_hz * 3u) / 1000u, 16u)),
          guest_num_buffers(std::max<std::uint32_t>(guest_bufs, 1u)),
          host_num_buffers(host_bufs),
          base_cushion_ms(configured_base_cushion_ms()),
          max_cushion_ms(std::max(base_cushion_ms, kDefaultMaxCushionMs)),
          ring(kRingCapacityBytes, 0),
          slabs(host_bufs) {
        set_target_cushion_ms(base_cushion_ms);
    }

    std::uint32_t ms_to_bytes(std::uint32_t ms) const {
        const std::uint64_t raw = static_cast<std::uint64_t>(ms) * bytes_per_ms;
        const std::uint64_t cap = kRingCapacityBytes - 16384u;
        const std::uint64_t clamped = std::min(raw, cap);
        return static_cast<std::uint32_t>((clamped / bytes_per_frame) * bytes_per_frame);
    }

    void set_target_cushion_ms(std::uint32_t ms) {
        const std::uint32_t clamped = std::clamp(ms, base_cushion_ms, max_cushion_ms);
        target_cushion_ms.store(clamped, std::memory_order_relaxed);
        target_cushion_bytes.store(ms_to_bytes(clamped), std::memory_order_relaxed);
    }

    std::uint64_t ring_available() const {
        const std::uint64_t w = write_pos.load(std::memory_order_acquire);
        const std::uint64_t r = read_pos.load(std::memory_order_acquire);
        return w >= r ? (w - r) : 0;
    }

    void write_ring(const std::uint8_t* src, std::uint32_t len) {
        const std::uint64_t w = write_pos.load(std::memory_order_relaxed);
        const std::uint32_t off = static_cast<std::uint32_t>(w & kRingCapacityMask);
        const std::uint32_t first = std::min(len, kRingCapacityBytes - off);
        std::memcpy(ring.data() + off, src, first);
        if (first < len) {
            std::memcpy(ring.data(), src + first, len - first);
        }
        write_pos.store(w + len, std::memory_order_release);
    }

    void read_ring(std::uint8_t* dst, std::uint32_t len) {
        const std::uint64_t r = read_pos.load(std::memory_order_relaxed);
        const std::uint32_t off = static_cast<std::uint32_t>(r & kRingCapacityMask);
        const std::uint32_t first = std::min(len, kRingCapacityBytes - off);
        std::memcpy(dst, ring.data() + off, first);
        if (first < len) {
            std::memcpy(dst + first, ring.data(), len - first);
        }
        read_pos.store(r + len, std::memory_order_release);
    }

    void wake_pump() {
        pump_wake_seq.fetch_add(1, std::memory_order_release);
#ifdef __linux__
        (void)::syscall(SYS_futex, &pump_wake_seq, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
#else
        std::lock_guard<std::mutex> lock(wake_mutex);
        wake_cv.notify_one();
#endif
    }

    void wake_pump_from_rt() {
        pump_wake_seq.fetch_add(1, std::memory_order_release);
        if (pump_sleeping.load(std::memory_order_acquire)) {
#ifdef __linux__
            (void)::syscall(SYS_futex, &pump_wake_seq, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
#else
            wake_cv.notify_one();
#endif
        }
    }

    void request_stop() {
        stopping.store(true, std::memory_order_release);
        active.store(false, std::memory_order_release);
        wake_pump();
    }

    bool ensure_rt_callback_registered(void* queue) {
        void* target = nullptr;
        {
            std::lock_guard<std::mutex> lock(control_mutex);
            if (queue != nullptr) real_queue.store(queue, std::memory_order_release);
            if (rt_callback_registered) return true;
            target = real_queue.load(std::memory_order_acquire);
        }
        if (target == nullptr) return false;
        const std::uint32_t rc =
            host->backend_.set_buffer_callback(target, &HostOpenSl::decoupled_rt_callback, this);
        if (rc != OpenSlBackend::kSuccess) return false;
        std::lock_guard<std::mutex> lock(control_mutex);
        rt_callback_registered = true;
        return true;
    }

    bool prime_hardware_locked() {
        void* queue = real_queue.load(std::memory_order_acquire);
        const std::uint32_t chunk = hw_chunk_bytes.load(std::memory_order_acquire);
        if (queue == nullptr || chunk == 0) return false;
        if (!ensure_rt_callback_registered(queue)) return false;

        const std::uint64_t avail = ring_available();
        const std::uint32_t real_chunks =
            std::min<std::uint32_t>(static_cast<std::uint32_t>(avail / chunk), host_num_buffers);
        const std::uint32_t lead_silence = host_num_buffers - real_chunks;

        next_slab = 0;
        last_sample[0] = 0;
        last_sample[1] = 0;
        was_underrun = (real_chunks == 0);

        for (std::uint32_t i = 0; i < host_num_buffers; ++i) {
            if (slabs[i].size() < chunk) slabs[i].resize(chunk, 0);
            if (i < lead_silence) {
                std::memset(slabs[i].data(), 0, chunk);
            } else {
                read_ring(slabs[i].data(), chunk);
                const auto* s = reinterpret_cast<const std::int16_t*>(slabs[i].data());
                const std::uint32_t last_frame = (chunk / bytes_per_frame) - 1u;
                for (std::uint32_t ch = 0; ch < channels; ++ch) {
                    last_sample[ch] = s[static_cast<std::size_t>(last_frame) * channels + ch];
                }
            }
            const std::uint32_t rc = host->backend_.enqueue(queue, slabs[i].data(), chunk);
            if (rc != OpenSlBackend::kSuccess) {
                host->note_failure("DecoupledPrimeEnqueue", rc);
                return i > 0;
            }
        }
        hw_primed.store(true, std::memory_order_release);
        return true;
    }

    void start_pump_if_needed(const std::shared_ptr<DecoupledStream>& self) {
        std::lock_guard<std::mutex> lock(control_mutex);
        if (pump_started || stopping.load(std::memory_order_acquire)) return;
        pump_started = true;
        pump_thread = std::thread([self]() { self->pump_loop(); });
    }

    bool should_pump_now() const {
        if (stopping.load(std::memory_order_acquire) || clearing.load(std::memory_order_acquire)) {
            return false;
        }
        if (play_state.load(std::memory_order_acquire) != kSlPlayStatePlaying) return false;
        if (!hw_primed.load(std::memory_order_acquire)) return false;
        const std::uint32_t chunk = hw_chunk_bytes.load(std::memory_order_acquire);
        if (chunk == 0) return false;
        const std::uint32_t v_queued = virtual_queued.load(std::memory_order_acquire);
        if (v_queued == 0) return false;
        const std::uint32_t max_q = std::max(max_virtual_queued.load(std::memory_order_relaxed), v_queued);
        const std::uint32_t in_flight = max_q > v_queued ? (max_q - v_queued) : 0u;
        const std::uint64_t avail = ring_available();
        const std::uint64_t projected = avail + static_cast<std::uint64_t>(in_flight) * chunk;
        return projected < target_cushion_bytes.load(std::memory_order_relaxed);
    }

    void wait_for_pump_work(std::uint64_t max_wait_ns = 25000000ULL) {
        const std::uint32_t seq = pump_wake_seq.load(std::memory_order_acquire);
        pump_sleeping.store(true, std::memory_order_release);
        if (!stopping.load(std::memory_order_acquire) &&
            (max_wait_ns < 25000000ULL || !should_pump_now())) {
#ifdef __linux__
            struct timespec ts{};
            ts.tv_sec = static_cast<time_t>(max_wait_ns / 1000000000ULL);
            ts.tv_nsec = static_cast<long>(max_wait_ns % 1000000000ULL);
            (void)::syscall(SYS_futex, &pump_wake_seq, FUTEX_WAIT_PRIVATE, seq, &ts, nullptr, 0);
#else
            std::unique_lock<std::mutex> lock(wake_mutex);
            wake_cv.wait_for(lock, std::chrono::nanoseconds(max_wait_ns), [&] {
                return pump_wake_seq.load(std::memory_order_acquire) != seq ||
                       stopping.load(std::memory_order_acquire);
            });
#endif
        }
        pump_sleeping.store(false, std::memory_order_relaxed);
    }

    void pump_loop() {
#ifdef __linux__
        (void)::prctl(PR_SET_NAME, "zb-audio-pump", 0, 0, 0);
#endif
        boost_audio_thread_priority(0);
        std::unique_ptr<LibraryRuntime::Carrier> carrier;
        // Pre-borrow the guest carrier before playback pumping starts so callback #1 never pays
        // thread/carrier creation latency.
        if (!host->invoker_) {
            std::string borrow_err;
            carrier = host->runtime_.borrow(borrow_err);
        }
        auto smooth_since = std::chrono::steady_clock::now();
        std::chrono::steady_clock::time_point last_cb_start{};

        while (!stopping.load(std::memory_order_acquire)) {
            if (underrun_bump_requested.exchange(false, std::memory_order_acq_rel)) {
                const std::uint32_t cur = target_cushion_ms.load(std::memory_order_relaxed);
                set_target_cushion_ms(cur + 32u);
                smooth_since = std::chrono::steady_clock::now();
            }

            if (!should_pump_now()) {
                // Gently decay adaptive cushion back toward base_cushion_ms after 15s smooth play.
                const std::uint32_t cur = target_cushion_ms.load(std::memory_order_relaxed);
                if (cur > base_cushion_ms) {
                    const auto now = std::chrono::steady_clock::now();
                    if (now - smooth_since >= std::chrono::seconds(15)) {
                        set_target_cushion_ms(cur > base_cushion_ms + 8u ? (cur - 8u) : base_cushion_ms);
                        smooth_since = now;
                    }
                }
                wait_for_pump_work();
                continue;
            }

            // Pace guest callbacks smoothly so we NEVER burst 3-12 callbacks in <1ms and outrun
            // FMOD's nanosleep-driven mixer thread (which only keeps 4-8 internal buffer slots).
            const std::uint32_t chunk = hw_chunk_bytes.load(std::memory_order_acquire);
            if (last_cb_start.time_since_epoch().count() != 0 && chunk > 0) {
                const std::uint64_t chunk_ns =
                    (static_cast<std::uint64_t>(chunk) * 1000000000ULL) /
                    (static_cast<std::uint64_t>(sample_rate_hz) * bytes_per_frame);
                const std::uint64_t avail = ring_available();
                // Gentle 1.33x catchup when healthy (>= 2 chunks buffered), 2.0x when running low.
                const std::uint64_t min_spacing_ns =
                    avail >= static_cast<std::uint64_t>(chunk) * 2u ? (chunk_ns * 3ULL) / 4ULL
                                                                    : (chunk_ns / 2ULL);
                const auto next_due = last_cb_start + std::chrono::nanoseconds(min_spacing_ns);
                const auto now = std::chrono::steady_clock::now();
                if (now < next_due) {
                    const auto rem_ns = static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(next_due - now).count());
                    if (rem_ns > 200000ULL) {
                        std::this_thread::sleep_for(std::chrono::nanoseconds(rem_ns));
                        continue;
                    }
                }
            }

            // Atomically consume one virtual buffer slot (guards against concurrent Clear()).
            std::uint32_t cur_q = virtual_queued.load(std::memory_order_acquire);
            bool popped = false;
            while (cur_q > 0) {
                if (virtual_queued.compare_exchange_weak(cur_q, cur_q - 1u,
                                                         std::memory_order_acq_rel,
                                                         std::memory_order_acquire)) {
                    popped = true;
                    break;
                }
            }
            if (!popped) continue;
            virtual_index.fetch_add(1, std::memory_order_release);

            std::uint32_t cb_fn = 0;
            std::uint32_t cb_q = 0;
            std::uint32_t cb_ctx = 0;
            {
                std::lock_guard<std::mutex> lock(control_mutex);
                cb_fn = guest_callback;
                cb_q = guest_queue_struct;
                cb_ctx = guest_context;
            }
            if (cb_fn == 0 || stopping.load(std::memory_order_acquire)) continue;

            const auto t0 = std::chrono::steady_clock::now();
            last_cb_start = t0;
            (void)host->invoke_guest_with_carrier(carrier, cb_fn, cb_q, cb_ctx);
            const auto t1 = std::chrono::steady_clock::now();
            const std::uint64_t dur_ns = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
            const std::uint64_t dur_us = dur_ns / 1000ULL;
            guest_cb_count.fetch_add(1, std::memory_order_relaxed);

            std::uint64_t prev_max = guest_cb_max_us.load(std::memory_order_relaxed);
            while (dur_us > prev_max &&
                   !guest_cb_max_us.compare_exchange_weak(prev_max, dur_us,
                                                          std::memory_order_relaxed)) {}
            if (audible_seen.load(std::memory_order_relaxed)) {
                std::uint64_t prev_aud = guest_cb_audible_max_us.load(std::memory_order_relaxed);
                while (dur_us > prev_aud &&
                       !guest_cb_audible_max_us.compare_exchange_weak(prev_aud, dur_us,
                                                                      std::memory_order_relaxed)) {}
            }

            if (dur_ns >= 8000000ULL) {
                note_audio_work_for_tuning(dur_ns);
            }
            if (dur_us > 25000ULL) {
                const std::uint32_t cur = target_cushion_ms.load(std::memory_order_relaxed);
                const std::uint32_t needed =
                    static_cast<std::uint32_t>(std::min<std::uint64_t>(dur_us / 1000ULL + 48ULL,
                                                                       max_cushion_ms));
                set_target_cushion_ms(std::max(cur + 24u, needed));
                smooth_since = t1;
            }
        }

        // Release the borrowed carrier deterministically before thread exit so route changes
        // never leak carriers.
        if (carrier && (!host->alive_ || !host->alive_->load(std::memory_order_acquire))) {
            (void)carrier.release();
        } else {
            carrier.reset();
        }
        unregister_tuned_thread(0);
    }

    void release_buffers() {
        std::vector<std::uint8_t>().swap(ring);
        std::vector<std::vector<std::uint8_t>>().swap(slabs);
    }
};

HostOpenSl::HostOpenSl(LibraryRuntime& runtime, OpenSlBackend& backend, GuestAllocator allocator,
                       GuestInvoker invoker)
    : runtime_(runtime), backend_(backend), allocator_(std::move(allocator)),
      invoker_(std::move(invoker)) {}

bool HostOpenSl::ready() const {
    return vtable_count_.load(std::memory_order_acquire) != 0;
}

bool HostOpenSl::is_known_vtable(std::uint32_t vtable) const {
    const std::size_t count = vtable_count_.load(std::memory_order_acquire);
    for (std::size_t i = 0; i < count; ++i) {
        if (vtables_[i].load(std::memory_order_relaxed) == vtable) return true;
    }
    return false;
}

std::uint32_t HostOpenSl::read_word(std::uint32_t address, bool& ok) {
    std::uint32_t value = 0;
    ok = read_words(address, &value, 1);
    return value;
}

bool HostOpenSl::write_word(std::uint32_t address, std::uint32_t value) {
    const std::uint8_t* bytes = runtime_.memory().host_ptr(address, 4, kPageRead | kPageWrite);
    if (bytes == nullptr) return false;
    std::memcpy(const_cast<std::uint8_t*>(bytes), &value, 4);
    return true;
}

bool HostOpenSl::read_words(std::uint32_t address, std::uint32_t* out, std::size_t words) {
    if (words == 0) return true;
    const std::uint64_t length = static_cast<std::uint64_t>(words) * 4;
    if (static_cast<std::uint64_t>(address) + length > kGuestSpaceSize) return false;
    const std::uint8_t* source = runtime_.memory().host_ptr(address, length, kPageRead);
    if (source == nullptr) return false;
    std::memcpy(out, source, static_cast<std::size_t>(length));
    return true;
}

std::optional<std::uint32_t> HostOpenSl::allocate_guest(std::size_t size) {
    if (size == 0 || size > UINT32_MAX) return std::nullopt;
    if (allocator_) return allocator_(size);
    GuestCall args;
    args.regs = {static_cast<std::uint32_t>(size), 0, 0, 0};
    const auto result = runtime_.call_on_current(runtime_.service_api().malloc_fn, args);
    if (!result || result->r0 == 0) return std::nullopt;
    return result->r0;
}

void HostOpenSl::free_guest(std::uint32_t address) {
    if (address == 0 || allocator_) return;
    GuestCall args;
    args.regs = {address, 0, 0, 0};
    (void)runtime_.call_on_current(runtime_.service_api().free_fn, args);
}

bool HostOpenSl::read_guest_struct(std::uint32_t address, std::uint32_t& handle, Kind& kind) {
    std::uint32_t words[kGuestStructWords] = {};
    if (!read_words(address, words, kGuestStructWords)) return false;
    if (!is_known_vtable(words[0])) return false;
    if (words[2] < static_cast<std::uint32_t>(Kind::EngineObject) ||
        words[2] > static_cast<std::uint32_t>(Kind::ObjectInterface)) {
        return false;
    }
    handle = words[1];
    kind = static_cast<Kind>(words[2]);
    return true;
}

void HostOpenSl::InFlightGuard::reset() {
    if (host_ != nullptr && entry_) {
        bool notify = false;
        {
            std::lock_guard<std::mutex> lock(host_->mutex_);
            if (entry_->in_flight > 0) --entry_->in_flight;
            notify = entry_->destroying && entry_->in_flight == 0;
        }
        if (notify) host_->destroy_cv_.notify_all();
    }
    host_ = nullptr;
    entry_.reset();
}

HostOpenSl::InFlightGuard HostOpenSl::acquire_object(std::uint32_t handle, void*& object_out) {
    object_out = nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = objects_.find(handle);
    if (it == objects_.end() || !it->second || it->second->destroying) return {};
    ++it->second->in_flight;
    object_out = it->second->object;
    return InFlightGuard(this, it->second);
}

HostOpenSl::InFlightGuard HostOpenSl::acquire_interface(std::uint32_t handle, Kind interface_kind,
                                                        void*& interface_out) {
    interface_out = nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = objects_.find(handle);
    if (it == objects_.end() || !it->second || it->second->destroying) return {};
    const auto found = it->second->interfaces.find(static_cast<std::uint32_t>(interface_kind));
    if (found == it->second->interfaces.end() || found->second == nullptr) return {};
    ++it->second->in_flight;
    interface_out = found->second;
    return InFlightGuard(this, it->second);
}

std::optional<std::uint32_t> HostOpenSl::make_guest_struct(std::uint32_t handle, Kind kind) {
    const auto address = allocate_guest(kGuestStructBytes);
    if (!address) return std::nullopt;
    const std::uint8_t* bytes =
        runtime_.memory().host_ptr(*address, kGuestStructBytes, kPageRead | kPageWrite);
    if (bytes == nullptr) {
        free_guest(*address);
        return std::nullopt;
    }
    std::uint32_t words[kGuestStructWords] = {};
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = objects_.find(handle);
        if (it != objects_.end() && it->second && !it->second->destroying) {
            words[0] = vtable_;
            words[1] = handle;
            words[2] = static_cast<std::uint32_t>(kind);
            it->second->guest_structs.push_back(*address);
            found = true;
        }
    }
    if (!found) {
        free_guest(*address);
        return std::nullopt;
    }
    std::memcpy(const_cast<std::uint8_t*>(bytes), words, sizeof(words));
    return address;
}

bool HostOpenSl::handle_fast_host_call(std::uint32_t index, GuestThread& thread) {
    if (index != ZB_OPENSL_HC_slot_0 && index != ZB_OPENSL_HC_slot_2) return false;
    std::uint32_t handle = 0;
    Kind kind = Kind::EngineObject;
    if (!read_guest_struct(thread.regs()[0], handle, kind) || kind != Kind::QueueInterface) {
        return false;
    }
    const unsigned slot = static_cast<unsigned>(index - ZB_OPENSL_HC_first_slot);
    Call call(*this, thread, index);
    const bool handled = queue_slot(call, handle, slot);
    note_call(slot == kSlQueueSlotEnqueue ? "enqueue" : "queueState", thread.regs()[0], 0);
    return handled;
}

bool HostOpenSl::handle_host_call(std::uint32_t index, GuestThread& thread) {
    if (index == ZB_OPENSL_HC_slCreateEngine) {
        Call call(*this, thread, index);
        const bool handled = dispatch_engine_create(call);
        note_call("createEngine", thread.regs()[0]);
        return handled;
    }
    if (index < ZB_OPENSL_HC_first_slot || index > ZB_OPENSL_HC_last) return false;
    Call call(*this, thread, index);
    return dispatch_slot(call);
}

bool HostOpenSl::dispatch_engine_create(Call& call) {
    // The stub puts the vtable's guest address in r12 (see guest/stubs/libOpenSLES.S).
    const std::uint32_t vtable = call.thread().regs()[12];
    if (runtime_.memory().host_ptr(vtable, 15 * 4, kPageRead) == nullptr) {
        note_create_reject("unreadable-table", vtable);
        call.set_result(kSlResultPreconditionsViolated);
        return true;
    }
    {
        bool accepted = false;
        bool limited = false;
        std::size_t count = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const std::size_t cur_count = vtable_count_.load(std::memory_order_relaxed);
            bool known = false;
            for (std::size_t i = 0; i < cur_count; ++i) {
                if (vtables_[i].load(std::memory_order_relaxed) == vtable) {
                    known = true;
                    break;
                }
            }
            if (known) {
                accepted = true;
                count = cur_count;
            } else if (cur_count == kMaxVtables) {
                // More distinct tables than any real teardown/reload cycle produces. Refuse
                // instead of silently aliasing a table the guest may not be able to call.
                limited = true;
                count = cur_count;
            } else {
                vtables_[cur_count].store(vtable, std::memory_order_relaxed);
                vtable_count_.store(cur_count + 1, std::memory_order_release);
                accepted = true;
                count = cur_count + 1;
            }
            if (accepted) vtable_ = vtable;
        }
        if (limited) {
            note_create_reject("table-limit", vtable);
            call.set_result(kSlResultPreconditionsViolated);
            return true;
        }
        if (count > 1) {
            char text[64];
            std::snprintf(text, sizeof text, "count=%zu current=0x%x", count, vtable);
            runtime_report().note_audio_detail("vtables", text, true);
        }
    }

    // slCreateEngine(SLObjectItf *pEngine, numOptions, pOptions, numInterfaces, pIds, pRequired)
    // receives no options from FMOD, and every interface it can ask for here is implicit.
    const std::uint32_t p_engine = call.arg(0);
    void* engine = nullptr;
    std::uint32_t result = backend_.create_engine(&engine);
    if (result == OpenSlBackend::kSuccess && engine != nullptr) {
        std::uint32_t handle = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            handle = next_handle_++;
            auto created = std::make_shared<Entry>();
            created->kind = Kind::EngineObject;
            created->object = engine;
            objects_[handle] = std::move(created);
        }
        const auto address = make_guest_struct(handle, Kind::EngineObject);
        if (!address) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                objects_.erase(handle);
            }
            backend_.destroy(engine);
            result = kSlResultMemoryFailure;
        } else if (!write_word(p_engine, *address)) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                objects_.erase(handle);
            }
            backend_.destroy(engine);
            free_guest(*address);
            result = OpenSlBackend::kParameterInvalid;
        }
    } else if (result == OpenSlBackend::kSuccess) {
        result = kSlResultMemoryFailure;
    }
    if (result != OpenSlBackend::kSuccess || control_logs_.fetch_add(1) < kMaxControlLogs) {
        // Control calls are rare enough that a device log line each is affordable, and the log's
        // own timestamps are what place them against the platform's route-change lines.
        log("OpenSL: slCreateEngine result=0x%x engine=%p", result, engine);
    }
    {
        char text[64];
        std::snprintf(text, sizeof text, "result=0x%x", result);
        runtime_report().note_audio_detail("engine", text, true);
    }
    call.set_result(result);
    return true;
}

bool HostOpenSl::dispatch_slot(Call& call) {
    const std::uint32_t object_address = call.arg(0);
    std::uint32_t handle = 0;
    Kind kind = Kind::EngineObject;
    if (!read_guest_struct(object_address, handle, kind)) {
        call.set_result(OpenSlBackend::kParameterInvalid);
        note_call("badobject", OpenSlBackend::kParameterInvalid);
        return true;
    }
    const std::uint32_t index = call.index();
    const unsigned slot = static_cast<unsigned>(index - ZB_OPENSL_HC_first_slot);
    const char* name = "unsupported";
    bool handled = true;
    switch (kind) {
    case Kind::EngineObject:
    case Kind::MixObject:
    case Kind::PlayerObject:
    case Kind::ObjectInterface:
        name = object_call_name(slot);
        handled = object_slot(call, handle, slot);
        break;
    case Kind::EngineInterface:
        name = engine_call_name(slot);
        handled = engine_slot(call, handle, slot);
        break;
    case Kind::PlayInterface:
        name = play_call_name(slot);
        handled = play_slot(call, handle, slot);
        break;
    case Kind::QueueInterface:
        name = queue_call_name(slot);
        handled = queue_slot(call, handle, slot);
        break;
    case Kind::ConfigInterface:
        name = config_call_name(slot);
        handled = config_slot(call, handle, slot);
        break;
    case Kind::RecordInterface:
    case Kind::VolumeInterface:
    default:
        call.set_result(OpenSlBackend::kFeatureUnsupported);
        break;
    }
    // Every path above leaves the result in r0, so one place can record what the guest asked
    // for and what it got back. SetPlayState also records the requested state.
    const bool set_play = kind == Kind::PlayInterface && slot == kSlPlaySlotSetPlayState;
    note_call(name, call.thread().regs()[0], set_play ? call.arg(1) : 0);
    return handled;
}

bool HostOpenSl::object_slot(Call& call, std::uint32_t handle, unsigned slot) {
    if (slot == kSlObjectSlotDestroy) {
        std::shared_ptr<Entry> entry_ptr;
        std::shared_ptr<DecoupledStream> decoupled;
        void* obj = nullptr;
        std::vector<std::uint32_t> structures;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            const auto entry = objects_.find(handle);
            if (entry == objects_.end() || !entry->second || entry->second->destroying) {
                call.set_result(OpenSlBackend::kParameterInvalid);
                return true;
            }
            entry_ptr = entry->second;
            entry_ptr->destroying = true;
            decoupled = entry_ptr->decoupled;
            if (decoupled) decoupled->request_stop();
            // Wait until every concurrent interface call on this object finishes before
            // destroying the underlying host OpenSL object and freeing its guest structs.
            destroy_cv_.wait(lock, [&] { return entry_ptr->in_flight == 0; });
            obj = entry_ptr->object;
            structures = std::move(entry_ptr->guest_structs);
            objects_.erase(handle);
        }
        // Mark callbacks inactive and destroy the host OpenSL object FIRST so Android's audio
        // mixer thread drains any in-flight callbacks before stopping the pump and freeing guest
        // interface structs.
        for (const std::uint32_t address : structures) drop_queue_callback(address);
        backend_.destroy(obj);
        if (decoupled) stop_decoupled_stream(decoupled);
        for (const std::uint32_t address : structures) free_guest(address);
        if (control_logs_.fetch_add(1) < kMaxControlLogs) {
            log("OpenSL: Destroy object");
        }
        call.set_result(OpenSlBackend::kSuccess);
        return true;
    }

    void* object = nullptr;
    InFlightGuard guard = acquire_object(handle, object);
    if (!guard) {
        call.set_result(OpenSlBackend::kParameterInvalid);
        return true;
    }

    switch (slot) {
    case kSlObjectSlotRealize: {
        const std::uint32_t result = backend_.realize(object, call.arg(1) != 0);
        note_failure("Realize", result);
        call.set_result(result);
        return true;
    }
    case kSlObjectSlotResume:
        call.set_result(OpenSlBackend::kSuccess);
        return true;
    case kSlObjectSlotGetState: {
        std::uint32_t state = 0;
        const std::uint32_t result = backend_.get_state(object, state);
        if (result == OpenSlBackend::kSuccess && !write_word(call.arg(1), state)) {
            call.set_result(OpenSlBackend::kParameterInvalid);
            return true;
        }
        call.set_result(result);
        return true;
    }
    case kSlObjectSlotGetInterface: {
        const std::uint32_t iid = call.arg(1);
        const std::uint32_t output = call.arg(2);
        OpenSlBackend::Interface interface{};
        Kind interface_kind = Kind::ObjectInterface;
        switch (iid) {
        case kSlIidObject:
            interface = OpenSlBackend::Interface::Object;
            interface_kind = Kind::ObjectInterface;
            break;
        case kSlIidEngine:
            interface = OpenSlBackend::Interface::Engine;
            interface_kind = Kind::EngineInterface;
            break;
        case kSlIidPlay:
            interface = OpenSlBackend::Interface::Play;
            interface_kind = Kind::PlayInterface;
            break;
        case kSlIidRecord:
            interface = OpenSlBackend::Interface::Record;
            interface_kind = Kind::RecordInterface;
            break;
        case kSlIidOutputMix:
        case kSlIidVolume:
            // Legal interface ids, but neither is part of the playback path this bridge serves
            // (FMOD never asks for them). Their vtable layouts differ from the object layout, so
            // they must not be answered with an object struct.
            call.set_result(OpenSlBackend::kFeatureUnsupported);
            return true;
        case kSlIidBufferQueue:
        case kSlIidAndroidSimpleBufferQueue:
            // Map SL_IID_BUFFERQUEUE onto the player's Android simple buffer queue interface;
            // both expose the same 4-slot ABI (Enqueue, Clear, GetState, RegisterCallback).
            interface = OpenSlBackend::Interface::AndroidSimpleBufferQueue;
            interface_kind = Kind::QueueInterface;
            break;
        case kSlIidAndroidConfiguration:
            interface = OpenSlBackend::Interface::AndroidConfiguration;
            interface_kind = Kind::ConfigInterface;
            break;
        default:
            // A real SL_IID_* this bridge does not serve (an effect send, a 3D interface, ...)
            // must answer "unsupported" rather than "invalid parameter": callers such as Punch
            // Quest's libgame.so ask for SL_IID_EFFECTSEND and are expected to carry on without
            // it. Anything that is not one of our own ids is still a caller bug.
            if ((iid & kSlIidSpaceMask) == kSlIidSpaceBase) {
                call.set_result(OpenSlBackend::kFeatureUnsupported);
                return true;
            }
            call.set_result(OpenSlBackend::kParameterInvalid);
            return true;
        }
        void* real = nullptr;
        const std::uint32_t result = backend_.get_interface(object, interface, &real);
        note_failure("GetInterface", result);
        if (result != OpenSlBackend::kSuccess) {
            call.set_result(result);
            return true;
        }
        std::shared_ptr<DecoupledStream> decoupled;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto entry_it = objects_.find(handle);
            if (entry_it == objects_.end() || !entry_it->second || entry_it->second->destroying) {
                call.set_result(OpenSlBackend::kParameterInvalid);
                return true;
            }
            entry_it->second->interfaces[static_cast<std::uint32_t>(interface_kind)] = real;
            if (interface_kind == Kind::QueueInterface) decoupled = entry_it->second->decoupled;
        }
        if (decoupled) {
            decoupled->real_queue.store(real, std::memory_order_release);
        }
        const auto address = make_guest_struct(handle, interface_kind);
        if (!address) {
            call.set_result(kSlResultMemoryFailure);
            return true;
        }
        if (!write_word(output, *address)) {
            bool removed = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto entry_it = objects_.find(handle);
                if (entry_it != objects_.end() && entry_it->second) {
                    auto& structs = entry_it->second->guest_structs;
                    const auto pos = std::find(structs.begin(), structs.end(), *address);
                    if (pos != structs.end()) {
                        structs.erase(pos);
                        removed = true;
                    }
                }
            }
            if (removed) free_guest(*address);
            call.set_result(OpenSlBackend::kParameterInvalid);
            return true;
        }
        call.set_result(OpenSlBackend::kSuccess);
        return true;
    }
    case kSlObjectSlotRegisterCallback:
        // Object-level callbacks report realization state; FMOD does not install one.
        call.set_result(OpenSlBackend::kSuccess);
        return true;
    case kSlObjectSlotAbortAsyncOperation:
        call.set_result(OpenSlBackend::kSuccess);
        return true;
    case kSlObjectSlotSetPriority:
        call.set_result(OpenSlBackend::kSuccess);
        return true;
    case kSlObjectSlotGetPriority: {
        const std::uint32_t p_priority = call.arg(1);
        const std::uint32_t p_preemptable = call.arg(2);
        if (p_priority == 0 || p_preemptable == 0 ||
            runtime_.memory().host_ptr(p_priority, 4, kPageRead | kPageWrite) == nullptr ||
            runtime_.memory().host_ptr(p_preemptable, 4, kPageRead | kPageWrite) == nullptr) {
            call.set_result(OpenSlBackend::kParameterInvalid);
            return true;
        }
        (void)write_word(p_priority, 0);
        (void)write_word(p_preemptable, 0);
        call.set_result(OpenSlBackend::kSuccess);
        return true;
    }
    case kSlObjectSlotSetLossOfControlInterfaces:
        call.set_result(OpenSlBackend::kSuccess);
        return true;
    default:
        call.set_result(OpenSlBackend::kFeatureUnsupported);
        return true;
    }
}

bool HostOpenSl::engine_slot(Call& call, std::uint32_t handle, unsigned slot) {
    void* engine_interface = nullptr;
    InFlightGuard guard = acquire_interface(handle, Kind::EngineInterface, engine_interface);
    if (!guard) {
        call.set_result(OpenSlBackend::kParameterInvalid);
        return true;
    }

    switch (slot) {
    case kSlEngineSlotCreateOutputMix: {
        // CreateOutputMix(SLEngineItf self, SLObjectItf *pMix, numInterfaces, pIds, pRequired)
        const std::uint32_t p_mix = call.arg(1);
        void* mix = nullptr;
        std::uint32_t result = backend_.create_output_mix(engine_interface, &mix);
        if (result == OpenSlBackend::kSuccess && mix != nullptr) {
            std::uint32_t new_handle = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                new_handle = next_handle_++;
                auto created = std::make_shared<Entry>();
                created->kind = Kind::MixObject;
                created->object = mix;
                objects_[new_handle] = std::move(created);
            }
            const auto address = make_guest_struct(new_handle, Kind::MixObject);
            if (!address) {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    objects_.erase(new_handle);
                }
                backend_.destroy(mix);
                result = kSlResultMemoryFailure;
            } else if (!write_word(p_mix, *address)) {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    objects_.erase(new_handle);
                }
                backend_.destroy(mix);
                free_guest(*address);
                result = OpenSlBackend::kParameterInvalid;
            }
        } else if (result == OpenSlBackend::kSuccess) {
            result = kSlResultMemoryFailure;
        }
        note_failure("CreateOutputMix", result);
        {
            char text[64];
            std::snprintf(text, sizeof text, "result=0x%x", result);
            runtime_report().note_audio_detail("output-mix", text, true);
        }
        call.set_result(result);
        return true;
    }
    case kSlEngineSlotCreateAudioPlayer: {
        // CreateAudioPlayer(self, SLObjectItf *pPlayer, SLDataSource *pSrc, SLDataSink *pSink,
        //                    numInterfaces, pIds, pRequired)
        const std::uint32_t p_player = call.arg(1);
        std::uint32_t source[2] = {};
        std::uint32_t sink[2] = {};
        if (!read_words(call.arg(2), source, 2) || !read_words(call.arg(3), sink, 2)) {
            call.set_result(OpenSlBackend::kParameterInvalid);
            return true;
        }
        std::uint32_t locator[2] = {};
        if (!read_words(source[0], locator, 2)) {
            call.set_result(OpenSlBackend::kParameterInvalid);
            return true;
        }
        if ((locator[0] != kSlDataLocatorAndroidSimpleBufferQueue &&
             locator[0] != kSlDataLocatorBufferQueue) ||
            locator[1] == 0) {
            call.set_result(kSlResultContentUnsupported);
            return true;
        }
        std::uint32_t format[7] = {};
        if (!read_words(source[1], format, 7)) {
            call.set_result(OpenSlBackend::kParameterInvalid);
            return true;
        }
        if (format[0] != kSlDataFormatPcm) {
            call.set_result(kSlResultContentUnsupported);
            return true;
        }
        std::uint32_t sink_locator[2] = {};
        if (!read_words(sink[0], sink_locator, 2)) {
            call.set_result(OpenSlBackend::kParameterInvalid);
            return true;
        }
        if (sink_locator[0] != kSlDataLocatorOutputMix) {
            call.set_result(kSlResultContentUnsupported);
            return true;
        }
        OpenSlBackend::PcmFormat pcm;
        pcm.format_type = format[0];
        pcm.num_channels = format[1];
        pcm.samples_per_sec = format[2];
        pcm.bits_per_sample = format[3];
        pcm.container_size = format[4];
        pcm.channel_mask = format[5];
        pcm.endianness = format[6];

        // The sink names the output mix the guest already holds; resolve and pin it so a
        // concurrent Destroy on the mix waits until CreateAudioPlayer completes.
        std::uint32_t mix_handle = 0;
        Kind mix_kind = Kind::MixObject;
        void* mix = nullptr;
        InFlightGuard mix_guard;
        if (read_guest_struct(sink_locator[1], mix_handle, mix_kind) &&
            mix_kind == Kind::MixObject) {
            mix_guard = acquire_object(mix_handle, mix);
        }
        if (!mix_guard || mix == nullptr || mix_guard.get()->kind != Kind::MixObject) {
            call.set_result(OpenSlBackend::kParameterInvalid);
            return true;
        }

        const bool decouple = should_decouple_player(pcm);
        const std::uint32_t host_num_buffers =
            decouple ? std::clamp<std::uint32_t>(std::max(locator[1], kMinHostBuffers),
                                                 kMinHostBuffers, kMaxHostBuffers)
                     : locator[1];

        void* player = nullptr;
        std::uint32_t result =
            backend_.create_player(engine_interface, mix, pcm, host_num_buffers, &player);
        mix_guard.reset();
        std::shared_ptr<DecoupledStream> decoupled;
        if (result == OpenSlBackend::kSuccess && player != nullptr) {
            if (decouple) {
                decoupled = std::make_shared<DecoupledStream>(this, pcm, locator[1], host_num_buffers);
            }
            std::uint32_t new_handle = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                new_handle = next_handle_++;
                auto created = std::make_shared<Entry>();
                created->kind = Kind::PlayerObject;
                created->object = player;
                created->decoupled = decoupled;
                objects_[new_handle] = std::move(created);
            }
            const auto address = make_guest_struct(new_handle, Kind::PlayerObject);
            if (!address) {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    objects_.erase(new_handle);
                }
                backend_.destroy(player);
                decoupled.reset();
                result = kSlResultMemoryFailure;
            } else if (!write_word(p_player, *address)) {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    objects_.erase(new_handle);
                }
                backend_.destroy(player);
                decoupled.reset();
                free_guest(*address);
                result = OpenSlBackend::kParameterInvalid;
            }
        } else if (result == OpenSlBackend::kSuccess) {
            result = kSlResultMemoryFailure;
        }
        if (decoupled) note_decoupled_status(*decoupled);
        if (!logged_player_.exchange(true)) {
            log("OpenSL: CreateAudioPlayer result=0x%x channels=%u rate(mHz)=%u bits=%u container=%u "
                "mask=0x%x buffers=%u",
                result, pcm.num_channels, pcm.samples_per_sec, pcm.bits_per_sample,
                pcm.container_size, pcm.channel_mask, locator[1]);
        } else if (control_logs_.fetch_add(1) < kMaxControlLogs) {
            log("OpenSL: CreateAudioPlayer result=0x%x buffers=%u", result, locator[1]);
        }
        {
            char text[160];
            std::snprintf(text, sizeof text,
                          "result=0x%x channels=%u rate=%u bits=%u container=%u mask=0x%x "
                          "buffers=%u",
                          result, pcm.num_channels, pcm.samples_per_sec, pcm.bits_per_sample,
                          pcm.container_size, pcm.channel_mask, locator[1]);
            runtime_report().note_audio_detail("player", text, true);
        }
        call.set_result(result);
        return true;
    }
    case kSlEngineSlotCreateAudioRecorder:
        call.set_result(kSlResultContentUnsupported);
        return true;
    default:
        call.set_result(OpenSlBackend::kFeatureUnsupported);
        return true;
    }
}

bool HostOpenSl::play_slot(Call& call, std::uint32_t handle, unsigned slot) {
    void* play = nullptr;
    InFlightGuard guard = acquire_interface(handle, Kind::PlayInterface, play);
    if (!guard) {
        call.set_result(OpenSlBackend::kParameterInvalid);
        return true;
    }

    const std::shared_ptr<DecoupledStream> decoupled = guard.get()->decoupled;

    switch (slot) {
    case kSlPlaySlotSetPlayState: {
        const std::uint32_t state = call.arg(1);
        const std::uint32_t result = decoupled ? decoupled_set_play_state(decoupled, play, state)
                                               : backend_.set_play_state(play, state);
        note_failure("SetPlayState", result);
        if (control_logs_.fetch_add(1) < kMaxControlLogs) {
            log("OpenSL: SetPlayState state=%u result=0x%x", state, result);
        }
        {
            char text[48];
            std::snprintf(text, sizeof text, "state=%u result=0x%x", state, result);
            runtime_report().note_audio_detail("play-state", text, true);
        }
        call.set_result(result);
        return true;
    }
    case kSlPlaySlotGetPlayState: {
        std::uint32_t state = 0;
        const std::uint32_t result = backend_.get_play_state(play, state);
        if (result == OpenSlBackend::kSuccess && !write_word(call.arg(1), state)) {
            call.set_result(OpenSlBackend::kParameterInvalid);
            return true;
        }
        call.set_result(result);
        return true;
    }
    case kSlPlaySlotRegisterCallback:
        // Play-state callbacks are not needed by the FMOD backend; it polls GetPlayState.
        call.set_result(OpenSlBackend::kSuccess);
        return true;
    default:
        call.set_result(OpenSlBackend::kFeatureUnsupported);
        return true;
    }
}

bool HostOpenSl::queue_slot(Call& call, std::uint32_t handle, unsigned slot) {
    void* queue = nullptr;
    InFlightGuard guard = acquire_interface(handle, Kind::QueueInterface, queue);
    if (!guard) {
        call.set_result(OpenSlBackend::kParameterInvalid);
        return true;
    }

    const std::shared_ptr<DecoupledStream> decoupled = guard.get()->decoupled;

    switch (slot) {
    case kSlQueueSlotEnqueue: {
        const std::uint32_t buffer = call.arg(1);
        const std::uint32_t size = call.arg(2);
        if (buffer == 0 || size == 0) {
            call.set_result(OpenSlBackend::kParameterInvalid);
            return true;
        }
        // Guest memory is host memory at base() + address, so the backend reads the guest's
        // buffer directly. The guest keeps it alive until the callback returns it.
        const std::uint8_t* data = runtime_.memory().host_ptr(buffer, size, kPageRead);
        if (data == nullptr) {
            call.set_result(OpenSlBackend::kParameterInvalid);
            return true;
        }
        if (decoupled) {
            if (decoupled->real_queue.load(std::memory_order_acquire) == nullptr) {
                decoupled->real_queue.store(queue, std::memory_order_release);
            }
            const std::uint32_t result = decoupled_enqueue(decoupled, data, size);
            call.set_result(result);
            return true;
        }
        const std::uint64_t count = ++enqueue_count_;
        // Inspect samples BEFORE backend_.enqueue(): once enqueued, the OpenSL mixer thread can
        // immediately consume the buffer, fire the callback, and allow the guest to free/reuse it.
        note_samples(data, size, count);
        const std::uint32_t result = backend_.enqueue(queue, data, size);
        std::uint32_t cur_min = enqueue_min_bytes_.load(std::memory_order_relaxed);
        while ((cur_min == 0 || size < cur_min) &&
               !enqueue_min_bytes_.compare_exchange_weak(cur_min, size, std::memory_order_relaxed)) {}
        std::uint32_t cur_max = enqueue_max_bytes_.load(std::memory_order_relaxed);
        while (size > cur_max &&
               !enqueue_max_bytes_.compare_exchange_weak(cur_max, size, std::memory_order_relaxed)) {}
        if (!logged_enqueue_.exchange(true)) {
            log("OpenSL: first Enqueue size=%u result=0x%x", size, result);
        } else {
            note_failure("Enqueue", result);
        }
        // Coarse on purpose: publish startup immediately and steady-state periodically off the
        // hot refill path.
        if (count <= 4 || (count % 2048) == 0) note_stream();
        call.set_result(result);
        return true;
    }
    case kSlQueueSlotClear:
        call.set_result(decoupled ? decoupled_clear(decoupled, queue) : backend_.clear(queue));
        return true;
    case kSlQueueSlotGetState: {
        // SLAndroidSimpleBufferQueueState { SLuint32 count; SLuint32 index; }
        const std::uint32_t output = call.arg(1);
        std::uint8_t* bytes = runtime_.memory().host_ptr(output, 8, kPageRead | kPageWrite);
        if (bytes == nullptr) {
            call.set_result(OpenSlBackend::kParameterInvalid);
            return true;
        }
        std::uint32_t count = 0;
        std::uint32_t index = 0;
        std::uint32_t rc = OpenSlBackend::kSuccess;
        if (decoupled) {
            decoupled_get_state(decoupled, count, index);
        } else {
            rc = backend_.get_queue_state(queue, count, index);
        }
        if (rc == OpenSlBackend::kSuccess) {
            const std::uint32_t words[2] = {count, index};
            std::memcpy(bytes, words, sizeof(words));
        }
        call.set_result(rc);
        return true;
    }
    case kSlQueueSlotRegisterCallback:
        if (decoupled) {
            const std::uint32_t rc = decoupled_register_callback(decoupled, queue, call.arg(0),
                                                                 call.arg(1), call.arg(2));
            note_failure("RegisterCallback(buffer queue)", rc);
            call.set_result(rc);
            return true;
        }
        return register_queue_callback(call, queue, call.arg(0));
    default:
        call.set_result(OpenSlBackend::kFeatureUnsupported);
        return true;
    }
}

bool HostOpenSl::config_slot(Call& call, std::uint32_t handle, unsigned slot) {
    void* config = nullptr;
    InFlightGuard guard = acquire_interface(handle, Kind::ConfigInterface, config);
    if (!guard) {
        call.set_result(OpenSlBackend::kParameterInvalid);
        return true;
    }

    if (slot != kSlConfigSlotSetConfiguration) {
        call.set_result(OpenSlBackend::kFeatureUnsupported);
        return true;
    }

    // SetConfiguration(self, const SLchar *key, const void *value, SLuint32 valueSize). The only
    // key FMOD sends is SL_ANDROID_KEY_STREAM_TYPE, a NUL-terminated string. Read byte-by-byte up
    // to NUL so a shorter key near a page boundary does not spuriously fail validation.
    const std::uint32_t key = call.arg(1);
    const std::uint32_t value = call.arg(2);
    const std::uint32_t size = call.arg(3);
    if (key == 0) {
        call.set_result(OpenSlBackend::kParameterInvalid);
        return true;
    }
    constexpr std::size_t kMaxConfigKeyLen = 128;
    std::string key_str;
    key_str.reserve(sizeof(kSlAndroidKeyStreamType));
    bool terminated = false;
    for (std::size_t i = 0; i < kMaxConfigKeyLen; ++i) {
        const std::uint64_t addr = static_cast<std::uint64_t>(key) + i;
        if (addr >= kGuestSpaceSize) {
            call.set_result(OpenSlBackend::kParameterInvalid);
            return true;
        }
        const std::uint8_t* byte =
            runtime_.memory().host_ptr(static_cast<std::uint32_t>(addr), 1, kPageRead);
        if (byte == nullptr) {
            call.set_result(OpenSlBackend::kParameterInvalid);
            return true;
        }
        if (*byte == '\0') {
            terminated = true;
            break;
        }
        key_str.push_back(static_cast<char>(*byte));
    }
    if (!terminated || key_str != kSlAndroidKeyStreamType) {
        call.set_result(OpenSlBackend::kFeatureUnsupported);
        return true;
    }
    if (size != 4) {
        call.set_result(OpenSlBackend::kParameterInvalid);
        return true;
    }
    bool ok = false;
    const std::uint32_t stream_type = read_word(value, ok);
    if (!ok) {
        call.set_result(OpenSlBackend::kParameterInvalid);
        return true;
    }
    const std::uint32_t result = backend_.set_stream_type(config, static_cast<std::int32_t>(stream_type));
    note_failure("SetConfiguration(stream type)", result);
    call.set_result(result);
    return true;
}

bool HostOpenSl::register_queue_callback(Call& call, void* queue, std::uint32_t queue_struct) {
    const std::uint32_t guest_callback = call.arg(1);
    const std::uint32_t guest_context = call.arg(2);

    if (guest_callback == 0) {
        // Keep the previous callback active if unregistration fails.
        const std::uint32_t result = backend_.set_buffer_callback(queue, nullptr, nullptr);
        note_failure("RegisterCallback(buffer queue)", result);
        if (result == OpenSlBackend::kSuccess) {
            drop_queue_callback(queue_struct);
        }
        call.set_result(result);
        return true;
    }

    auto context = std::make_shared<CallbackContext>();
    context->host = this;
    context->queue_struct = queue_struct;
    context->guest_callback = guest_callback;
    context->guest_context = guest_context;

    // Register outside mutex_ so a callback that re-enters RegisterCallback cannot deadlock, and
    // only deactivate/retire the previous callback record after backend registration succeeds.
    const std::uint32_t result =
        backend_.set_buffer_callback(queue, &HostOpenSl::buffer_callback, context.get());
    note_failure("RegisterCallback(buffer queue)", result);
    if (result == OpenSlBackend::kSuccess) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto existing = callbacks_.find(queue_struct);
        if (existing != callbacks_.end()) {
            existing->second->active.store(false, std::memory_order_release);
            retired_callbacks_.push_back(std::move(existing->second));
        }
        callbacks_[queue_struct] = std::move(context);
    } else {
        context->active.store(false, std::memory_order_release);
    }
    call.set_result(result);
    return true;
}

void HostOpenSl::drop_queue_callback(std::uint32_t queue_struct) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = callbacks_.find(queue_struct);
    if (found == callbacks_.end()) return;
    found->second->active.store(false, std::memory_order_release);
    // Keep retired CallbackContext alive rather than dropping past a fixed cap while the RT audio
    // thread could still dereference its raw pointer.
    retired_callbacks_.push_back(std::move(found->second));
    callbacks_.erase(found);
}

void HostOpenSl::buffer_callback(void* context) {
    ensure_audio_thread_tuned();
    auto* raw = static_cast<CallbackContext*>(context);
    if (raw == nullptr || !raw->active.load(std::memory_order_acquire)) return;
    HostOpenSl* host = raw->host;
    if (host == nullptr) return;
    const auto now_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    const std::uint64_t prev_ns = host->last_callback_ns_.exchange(now_ns, std::memory_order_relaxed);
    // The counter is lock-free and the report is not written from here: this runs on the real
    // OpenSL mixer thread, where a filesystem write would be an audible glitch. The Enqueue path
    // publishes both counters instead.
    if (!host->logged_callback_.exchange(true, std::memory_order_relaxed)) {
        log("OpenSL: first buffer callback");
    }
    const std::uint64_t cb_index = host->callback_count_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (prev_ns != 0 && now_ns > prev_ns) {
        const std::uint64_t gap_us = (now_ns - prev_ns) / 1000ULL;
        // Ignore long pause/background gaps (> 1s) when tracking active playback jitter.
        if (gap_us < 1'000'000ULL) {
            std::uint64_t max_gap = host->callback_gap_max_us_.load(std::memory_order_relaxed);
            while (gap_us > max_gap &&
                   !host->callback_gap_max_us_.compare_exchange_weak(
                       max_gap, gap_us, std::memory_order_relaxed)) {}
            if (cb_index > 16 && gap_us > 25000ULL) {
                host->callback_gap_slow_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    (void)host->invoke_guest(raw->guest_callback, raw->queue_struct, raw->guest_context);
    const auto end_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    if (end_ns > now_ns) {
        const std::uint64_t dur_us = (end_ns - now_ns) / 1000ULL;
        std::uint64_t max_dur = host->callback_max_us_.load(std::memory_order_relaxed);
        while (dur_us > max_dur &&
               !host->callback_max_us_.compare_exchange_weak(
                   max_dur, dur_us, std::memory_order_relaxed)) {}
        if (dur_us > 2000ULL) host->callback_slow_.fetch_add(1, std::memory_order_relaxed);
    }
}

void HostOpenSl::note_stream() {
#if defined(ZB_NO_TELEMETRY)
    return;
#else
    char text[192];
    std::snprintf(text, sizeof text,
                  "enqueued=%llu returned=%llu bytes=%u..%u cb-max-us=%llu gap-max-us=%llu gap25=%llu slow=%llu",
                  static_cast<unsigned long long>(enqueue_count_.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(callback_count_.load(std::memory_order_relaxed)),
                  enqueue_min_bytes_.load(std::memory_order_relaxed),
                  enqueue_max_bytes_.load(std::memory_order_relaxed),
                  static_cast<unsigned long long>(callback_max_us_.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(callback_gap_max_us_.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(callback_gap_slow_.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(callback_slow_.load(std::memory_order_relaxed)));
    runtime_report().note_audio_detail("stream", text, true);
#endif
}

void HostOpenSl::note_samples(const std::uint8_t* data, std::uint32_t size, std::uint64_t count) {
#if defined(ZB_NO_TELEMETRY)
    (void)data;
    (void)size;
    (void)count;
    return;
#else
    if (data == nullptr || size == 0) return;
    // 16-bit PCM only: that is what the bridge accepts (see CreateAudioPlayer), so every sample
    // here is one signed 16-bit word. Scan fully during startup (first 8 buffers), then subsample
    // cleanly so the refill path never pays an 8192-iteration loop per buffer.
    const std::size_t samples = std::min<std::size_t>(size / 2, 8192);
    const std::size_t stride = count <= 8 ? 1 : 8;
    unsigned peak = 0;
    unsigned zero_streak = 0;
    unsigned max_zero_streak = 0;
    for (std::size_t i = 0; i < samples; i += stride) {
        std::int16_t value = 0;
        std::memcpy(&value, data + i * 2, sizeof value);
        if (value == 0) {
            if (++zero_streak > max_zero_streak) max_zero_streak = zero_streak;
        } else {
            zero_streak = 0;
        }
        const unsigned magnitude = value < 0 ? static_cast<unsigned>(-static_cast<int>(value))
                                             : static_cast<unsigned>(value);
        if (magnitude > peak) peak = magnitude;
    }

    const std::uint64_t buffers = ++sample_buffers_;
    if (peak != 0) {
        ++sample_nonzero_;
        silent_run_.store(0, std::memory_order_relaxed);
        if (max_zero_streak >= 16) {
            sample_dropouts_.fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        silent_run_.fetch_add(1, std::memory_order_relaxed);
    }
    sample_peak_.store(peak, std::memory_order_relaxed);
    unsigned previous_max = sample_max_peak_.load(std::memory_order_relaxed);
    while (peak > previous_max &&
           !sample_max_peak_.compare_exchange_weak(previous_max, peak, std::memory_order_relaxed)) {
    }

    // Only acquire sample_mutex_ on an actual loud/silent state edge.
    const bool loud = peak != 0;
    bool transition = false;
    bool became_loud = false;
    if (loud != sample_loud_.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> lock(sample_mutex_);
        const bool prev = sample_loud_.load(std::memory_order_relaxed);
        if (loud != prev) {
            sample_loud_.store(loud, std::memory_order_relaxed);
            became_loud = loud;
            transition = true;
        }
    }
    if (transition) {
        const unsigned slot = became_loud ? transitions_.fetch_add(1) : silent_transitions_.fetch_add(1);
        if (slot < kMaxTransitions) {
            char key[32];
            std::snprintf(key, sizeof key, became_loud ? "sound-%u" : "silence-%u", slot + 1);
            char text[96];
            std::snprintf(text, sizeof text, "at-enqueue=%llu silent-run=%llu peak=%u",
                          static_cast<unsigned long long>(count),
                          static_cast<unsigned long long>(silent_run_.load(std::memory_order_relaxed)),
                          peak);
            runtime_report().note_audio_detail(key, text, false);
            log("OpenSL: stream became %s at enqueue %llu",
                became_loud ? "audible" : "silent",
                static_cast<unsigned long long>(count));
        }
    }
    if (count <= 4 || (count % 2048) == 0) {
        char text[160];
        std::snprintf(text, sizeof text,
                      "buffers=%llu nonzero=%llu dropouts=%llu silent-run=%llu peak=%u max-peak=%u",
                      static_cast<unsigned long long>(buffers),
                      static_cast<unsigned long long>(sample_nonzero_.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(sample_dropouts_.load(std::memory_order_relaxed)),
                      static_cast<unsigned long long>(silent_run_.load(std::memory_order_relaxed)),
                      peak, sample_max_peak_.load(std::memory_order_relaxed));
        runtime_report().note_audio_detail("samples", text, true);
    }
#endif
}

void HostOpenSl::note_failure(const char* operation, std::uint32_t result) {
    if (result == OpenSlBackend::kSuccess) return;
    static std::atomic<unsigned> reported{0};
    if (reported.fetch_add(1) >= 8) return;
    log("OpenSL: %s failed with 0x%x", operation, result);
}

// A refused slCreateEngine is the difference between "the route change hiccuped" and "audio is
// gone until the process restarts", and both cases return the same SLresult, so the reason has to
// be recorded explicitly.
void HostOpenSl::note_create_reject(const char* reason, std::uint32_t vtable) {
    static std::atomic<unsigned> reported{0};
    const unsigned slot = reported.fetch_add(1);
    if (slot >= 4) return;
    char text[96];
    std::snprintf(text, sizeof text, "reason=%s vtable=0x%x", reason, vtable);
    char key[32];
    std::snprintf(key, sizeof key, "create-reject-%u", slot + 1);
    runtime_report().note_audio_detail(key, text, false);
    log("OpenSL: slCreateEngine refused: %s", text);
}

void HostOpenSl::note_call(const char* name, std::uint32_t result, std::uint32_t detail) {
#if defined(ZB_NO_TELEMETRY)
    (void)name;
    (void)result;
    (void)detail;
    return;
#else
    CallCensus& census = call_census();
    if (result == OpenSlBackend::kSuccess && detail == 0 && is_bulk_call(name)) {
        const std::uint64_t ok =
            census.bulk_enqueue_ok.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ok > 8 && (ok % 2048) != 0) return;
        publish_call_census();
        return;
    }
    bool publish = false;
    {
        std::lock_guard<std::mutex> lock(census.mutex);
        unsigned index = 0;
        while (index < census.used && std::strcmp(census.names[index], name) != 0) ++index;
        if (index == census.used) {
            if (census.used < kCensusNames) {
                census.names[census.used++] = name;
            } else {
                ++census.unlisted;
                index = kCensusNames;
            }
        }
        if (index < kCensusNames) {
            if (result == OpenSlBackend::kSuccess) {
                ++census.succeeded[index];
            } else {
                ++census.failed[index];
            }
        }
        // The ring describes the control sequence a route change produces. Enqueue runs on the
        // refill path, so it only enters the ring when it fails.
        if (!is_bulk_call(name) || result != OpenSlBackend::kSuccess) {
            census.recent[census.next_recent].name = name;
            census.recent[census.next_recent].result = result;
            census.recent[census.next_recent].detail = detail;
            census.next_recent = (census.next_recent + 1) % kRecentCalls;
        }
        ++census.calls;
        // A failure is published at once, and so is a control call that carries a detail: the play
        // state is the one fact that must already be on disk when the very next call kills the
        // process. The steady state is published on a coarse interval, because every publish can
        // rewrite the report file.
        publish = result != OpenSlBackend::kSuccess || detail != 0 || census.calls <= 8 ||
                  (census.calls % 2048) == 0;
    }
    if (publish) publish_call_census();
#endif
}

void HostOpenSl::publish_call_census() {
    CallCensus& census = call_census();
    struct Snapshot {
        const char* name;
        std::uint64_t succeeded;
        std::uint64_t failed;
    } entries[kPublishedNames];
    unsigned used = 0;
    std::uint64_t calls = 0;
    std::uint64_t unlisted = 0;
    const char* recent[kRecentCalls] = {};
    std::uint32_t recent_result[kRecentCalls] = {};
    std::uint32_t recent_detail[kRecentCalls] = {};
    unsigned recent_used = 0;
    unsigned next_recent = 0;
    {
        std::lock_guard<std::mutex> lock(census.mutex);
        const std::uint64_t bulk_ok = census.bulk_enqueue_ok.load(std::memory_order_relaxed);
        if (bulk_ok > 0) {
            unsigned enqueue_index = 0;
            while (enqueue_index < census.used &&
                   std::strcmp(census.names[enqueue_index], "enqueue") != 0) {
                ++enqueue_index;
            }
            if (enqueue_index == census.used && census.used < kCensusNames) {
                census.names[census.used++] = "enqueue";
            }
        }
        used = census.used < kPublishedNames ? census.used : kPublishedNames;
        calls = census.calls + bulk_ok;
        unlisted = census.unlisted;
        bool bulk_accounted = false;
        for (unsigned i = 0; i < used; ++i) {
            std::uint64_t ok_count = census.succeeded[i];
            if (!bulk_accounted && std::strcmp(census.names[i], "enqueue") == 0) {
                ok_count += bulk_ok;
                bulk_accounted = true;
            }
            entries[i] = {census.names[i], ok_count, census.failed[i]};
        }
        if (bulk_ok > 0 && !bulk_accounted) unlisted += bulk_ok;
        next_recent = census.next_recent;
        recent_used = 0;
        for (unsigned i = 0; i < kRecentCalls; ++i) {
            const unsigned at = (next_recent + i) % kRecentCalls;
            if (census.recent[at].name == nullptr) continue;
            recent[recent_used] = census.recent[at].name;
            recent_result[recent_used] = census.recent[at].result;
            recent_detail[recent_used] = census.recent[at].detail;
            ++recent_used;
        }
    }

    char text[160];
    std::snprintf(text, sizeof text, "total=%llu distinct=%u unlisted=%llu",
                  static_cast<unsigned long long>(calls), used,
                  static_cast<unsigned long long>(unlisted));
    runtime_report().note_audio_detail("calls", text, true);
    for (unsigned i = 0; i < used; ++i) {
        char key[32];
        std::snprintf(key, sizeof key, "call-%u", i + 1);
        std::snprintf(text, sizeof text, "%s ok=%llu fail=%llu", entries[i].name,
                      static_cast<unsigned long long>(entries[i].succeeded),
                      static_cast<unsigned long long>(entries[i].failed));
        runtime_report().note_audio_detail(key, text, true);
    }
    for (unsigned i = 0; i < recent_used; ++i) {
        char key[32];
        std::snprintf(key, sizeof key, "recent-%u", i + 1);
        if (recent_detail[i] != 0) {
            std::snprintf(text, sizeof text, "%s=0x%x arg=%u", recent[i], recent_result[i],
                          recent_detail[i]);
        } else {
            std::snprintf(text, sizeof text, "%s=0x%x", recent[i], recent_result[i]);
        }
        runtime_report().note_audio_detail(key, text, true);
    }
}

HostOpenSl::~HostOpenSl() {
    if (alive_) alive_->store(false, std::memory_order_release);
    std::vector<void*> players;
    std::vector<void*> mixes;
    std::vector<void*> engines;
    std::vector<void*> others;
    std::vector<std::shared_ptr<DecoupledStream>> decoupled_streams;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        for (auto& entry : callbacks_) {
            if (entry.second) entry.second->active.store(false, std::memory_order_release);
        }
        for (auto& cb : retired_callbacks_) {
            if (cb) cb->active.store(false, std::memory_order_release);
        }
        std::vector<std::shared_ptr<Entry>> pending;
        pending.reserve(objects_.size());
        for (auto& [handle, entry] : objects_) {
            (void)handle;
            if (!entry || entry->destroying) continue;
            entry->destroying = true;
            if (entry->decoupled) {
                entry->decoupled->request_stop();
                decoupled_streams.push_back(entry->decoupled);
            }
            pending.push_back(entry);
        }
        destroy_cv_.wait(lock, [&] {
            for (const auto& entry : pending) {
                if (entry->in_flight != 0) return false;
            }
            return true;
        });
        for (const auto& entry : pending) {
            if (entry->object == nullptr) continue;
            switch (entry->kind) {
            case Kind::PlayerObject:
                players.push_back(entry->object);
                break;
            case Kind::MixObject:
                mixes.push_back(entry->object);
                break;
            case Kind::EngineObject:
                engines.push_back(entry->object);
                break;
            default:
                others.push_back(entry->object);
                break;
            }
        }
        objects_.clear();
    }
    // Destroy remaining OpenSL objects outside mutex_ in dependency order (players -> mixes ->
    // engines) so Android's OpenSL mixer drains all active callbacks BEFORE stopping pump threads
    // and freeing callback contexts.
    for (void* obj : players) backend_.destroy(obj);
    for (const auto& stream : decoupled_streams) stop_decoupled_stream(stream);
    for (void* obj : mixes) backend_.destroy(obj);
    for (void* obj : engines) backend_.destroy(obj);
    for (void* obj : others) backend_.destroy(obj);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        callbacks_.clear();
        retired_callbacks_.clear();
        retired_decoupled_.clear();
    }
}

bool HostOpenSl::should_decouple_player(const OpenSlBackend::PcmFormat& pcm) const {
    if (!backend_.supports_async_decoupling() || invoker_ || direct_audio_env_enabled()) {
        return false;
    }
    if (pcm.format_type != kSlDataFormatPcm) return false;
    if (pcm.bits_per_sample != 16u || pcm.container_size != 16u) return false;
    if (pcm.num_channels < 1u || pcm.num_channels > 2u) return false;
    if (pcm.samples_per_sec < 8000000u || pcm.samples_per_sec > 192000000u) return false;
    return true;
}

void HostOpenSl::stop_decoupled_stream(const std::shared_ptr<DecoupledStream>& stream) {
    if (!stream) return;
    stream->request_stop();
    while (stream->rt_in_callback.load(std::memory_order_acquire) != 0) {
        std::this_thread::yield();
    }
    std::thread to_join;
    {
        std::lock_guard<std::mutex> lock(stream->control_mutex);
        to_join = std::move(stream->pump_thread);
    }
    if (to_join.joinable()) {
        if (to_join.get_id() == std::this_thread::get_id()) {
            to_join.detach();
        } else {
            to_join.join();
        }
    }
    {
        std::lock_guard<std::mutex> lock(stream->guest_mutex);
        stream->release_buffers();
    }
    if (alive_ && alive_->load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(mutex_);
        retired_decoupled_.push_back(stream);
    }
}

void HostOpenSl::note_decoupled_status(const DecoupledStream& stream) {
#if defined(ZB_NO_TELEMETRY)
    (void)stream;
    return;
#else
    char text[240];
    std::snprintf(
        text, sizeof text,
        "cushion-ms=%u->%u hw-bufs=%u guest-cb=%llu guest-cb-max-us=%llu aud-cb-max-us=%llu "
        "rt-underruns=%llu aud-underruns=%llu",
        stream.base_cushion_ms, stream.target_cushion_ms.load(std::memory_order_relaxed),
        stream.host_num_buffers,
        static_cast<unsigned long long>(stream.guest_cb_count.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stream.guest_cb_max_us.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            stream.guest_cb_audible_max_us.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(stream.rt_underruns.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(
            stream.rt_underruns_audible.load(std::memory_order_relaxed)));
    runtime_report().note_audio_detail("decoupled", text, true);
#endif
}

std::uint32_t HostOpenSl::decoupled_enqueue(const std::shared_ptr<DecoupledStream>& stream,
                                            const std::uint8_t* data, std::uint32_t size) {
    std::uint64_t count = 0;
    {
        std::lock_guard<std::mutex> lock(stream->guest_mutex);
        if (stream->stopping.load(std::memory_order_acquire)) {
            return OpenSlBackend::kParameterInvalid;
        }
        const std::uint32_t cur_q = stream->virtual_queued.load(std::memory_order_acquire);
        if (cur_q >= stream->guest_num_buffers) {
            return OpenSlBackend::kBufferInsufficient;
        }
        std::uint32_t chunk = stream->hw_chunk_bytes.load(std::memory_order_relaxed);
        if (chunk == 0) {
            const std::uint32_t bpf = stream->bytes_per_frame;
            const std::uint32_t min_chunk = bpf * 64u;
            const std::uint32_t max_chunk = (16384u / bpf) * bpf;
            const std::uint32_t aligned = std::max(min_chunk, std::min((size / bpf) * bpf, max_chunk));
            for (auto& slab : stream->slabs) slab.assign(aligned, 0);
            stream->hw_chunk_bytes.store(aligned, std::memory_order_release);
            chunk = aligned;
        }
        const std::uint64_t used = stream->ring_available();
        if (size > kRingCapacityBytes - used) {
            return OpenSlBackend::kBufferInsufficient;
        }
        count = ++enqueue_count_;
        note_samples(data, size, count);
        if (sample_nonzero_.load(std::memory_order_relaxed) > 0 &&
            !stream->audible_seen.load(std::memory_order_relaxed)) {
            stream->audible_seen.store(true, std::memory_order_release);
        }
        stream->write_ring(data, size);

        const std::uint32_t new_q = stream->virtual_queued.fetch_add(1, std::memory_order_acq_rel) + 1u;
        std::uint32_t max_q = stream->max_virtual_queued.load(std::memory_order_relaxed);
        const std::uint32_t capped = std::min(new_q, stream->guest_num_buffers);
        while (capped > max_q &&
               !stream->max_virtual_queued.compare_exchange_weak(max_q, capped,
                                                                 std::memory_order_relaxed)) {}

        if (stream->play_state.load(std::memory_order_acquire) == kSlPlayStatePlaying &&
            !stream->hw_primed.load(std::memory_order_acquire)) {
            (void)stream->prime_hardware_locked();
            stream->start_pump_if_needed(stream);
        }
    }

    std::uint32_t cur_min = enqueue_min_bytes_.load(std::memory_order_relaxed);
    while ((cur_min == 0 || size < cur_min) &&
           !enqueue_min_bytes_.compare_exchange_weak(cur_min, size, std::memory_order_relaxed)) {}
    std::uint32_t cur_max = enqueue_max_bytes_.load(std::memory_order_relaxed);
    while (size > cur_max &&
           !enqueue_max_bytes_.compare_exchange_weak(cur_max, size, std::memory_order_relaxed)) {}
    if (!logged_enqueue_.exchange(true)) {
        log("OpenSL: first Enqueue (decoupled) size=%u cushion=%ums hw_bufs=%u", size,
            stream->base_cushion_ms, stream->host_num_buffers);
    }
    if (count <= 4 || (count % 512) == 0) {
        note_stream();
        note_decoupled_status(*stream);
    }
    stream->wake_pump();
    return OpenSlBackend::kSuccess;
}

std::uint32_t HostOpenSl::decoupled_clear(const std::shared_ptr<DecoupledStream>& stream,
                                          void* real_queue) {
    stream->clearing.store(true, std::memory_order_release);
    const std::uint32_t rc = backend_.clear(real_queue);
    while (stream->rt_in_callback.load(std::memory_order_acquire) != 0) {
        std::this_thread::yield();
    }
    {
        std::lock_guard<std::mutex> lock(stream->guest_mutex);
        stream->read_pos.store(stream->write_pos.load(std::memory_order_relaxed),
                               std::memory_order_release);
        stream->virtual_queued.store(0, std::memory_order_release);
        stream->max_virtual_queued.store(0, std::memory_order_release);
        stream->hw_primed.store(false, std::memory_order_release);
        stream->next_slab = 0;
        stream->was_underrun = true;
        stream->last_sample[0] = 0;
        stream->last_sample[1] = 0;
    }
    stream->clearing.store(false, std::memory_order_release);
    stream->wake_pump();
    return rc;
}

void HostOpenSl::decoupled_get_state(const std::shared_ptr<DecoupledStream>& stream,
                                     std::uint32_t& count, std::uint32_t& index) {
    count = stream->virtual_queued.load(std::memory_order_acquire);
    index = stream->virtual_index.load(std::memory_order_acquire);
}

std::uint32_t HostOpenSl::decoupled_register_callback(
    const std::shared_ptr<DecoupledStream>& stream, void* real_queue, std::uint32_t queue_struct,
    std::uint32_t guest_callback, std::uint32_t guest_context) {
    {
        std::lock_guard<std::mutex> lock(stream->control_mutex);
        if (real_queue != nullptr) stream->real_queue.store(real_queue, std::memory_order_release);
        stream->guest_queue_struct = queue_struct;
        stream->guest_callback = guest_callback;
        stream->guest_context = guest_context;
    }
    if (guest_callback != 0) {
        if (!stream->ensure_rt_callback_registered(real_queue)) {
            return OpenSlBackend::kParameterInvalid;
        }
        // Start the pump thread early so it pre-borrows its guest Carrier before SetPlayState(PLAYING)
        // begins draining the hardware queue.
        stream->start_pump_if_needed(stream);
    }
    stream->wake_pump();
    return OpenSlBackend::kSuccess;
}

std::uint32_t HostOpenSl::decoupled_set_play_state(const std::shared_ptr<DecoupledStream>& stream,
                                                   void* real_play, std::uint32_t state) {
    const std::uint32_t prev = stream->play_state.load(std::memory_order_acquire);
    if (state == kSlPlayStatePlaying) {
        {
            std::lock_guard<std::mutex> lock(stream->guest_mutex);
            if (stream->hw_primed.load(std::memory_order_acquire)) {
                void* queue = stream->real_queue.load(std::memory_order_acquire);
                if (queue != nullptr) {
                    std::uint32_t hw_count = 0;
                    std::uint32_t hw_index = 0;
                    if (backend_.get_queue_state(queue, hw_count, hw_index) == OpenSlBackend::kSuccess &&
                        hw_count == 0) {
                        stream->hw_primed.store(false, std::memory_order_release);
                    }
                }
            }
            if (!stream->hw_primed.load(std::memory_order_acquire) &&
                stream->hw_chunk_bytes.load(std::memory_order_acquire) > 0 &&
                stream->ring_available() > 0) {
                (void)stream->prime_hardware_locked();
            }
            stream->start_pump_if_needed(stream);
        }
        stream->play_state.store(state, std::memory_order_release);
        const std::uint32_t rc = backend_.set_play_state(real_play, state);
        if (rc != OpenSlBackend::kSuccess) {
            stream->play_state.store(prev, std::memory_order_release);
            return rc;
        }
        stream->wake_pump();
        return rc;
    }
    stream->play_state.store(state, std::memory_order_release);
    const std::uint32_t rc = backend_.set_play_state(real_play, state);
    if (rc != OpenSlBackend::kSuccess) {
        stream->play_state.store(prev, std::memory_order_release);
    } else {
        // Reset callback gap baseline across pause/stop so resuming does not pollute gap-max-us,
        // and publish final stream/decoupled stats immediately.
        last_callback_ns_.store(0, std::memory_order_relaxed);
        note_stream();
        note_decoupled_status(*stream);
    }
    return rc;
}

void HostOpenSl::decoupled_rt_callback(void* context) {
    ensure_audio_thread_tuned();
    auto* stream = static_cast<DecoupledStream*>(context);
    if (stream == nullptr || !stream->active.load(std::memory_order_acquire) ||
        stream->stopping.load(std::memory_order_acquire) ||
        stream->clearing.load(std::memory_order_acquire)) {
        return;
    }

    struct RtGuard {
        std::atomic<std::uint32_t>& counter;
        explicit RtGuard(std::atomic<std::uint32_t>& c) : counter(c) {
            counter.fetch_add(1, std::memory_order_acq_rel);
        }
        ~RtGuard() { counter.fetch_sub(1, std::memory_order_release); }
    } rt_guard(stream->rt_in_callback);

    if (!stream->active.load(std::memory_order_acquire) ||
        stream->stopping.load(std::memory_order_acquire) ||
        stream->clearing.load(std::memory_order_acquire)) {
        return;
    }

    HostOpenSl* host = stream->host;
    if (host == nullptr) return;

    const auto now_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    const std::uint64_t prev_ns = host->last_callback_ns_.exchange(now_ns, std::memory_order_relaxed);
    if (!host->logged_callback_.exchange(true, std::memory_order_relaxed)) {
        log("OpenSL: first decoupled RT buffer callback");
    }
    const std::uint64_t cb_index = host->callback_count_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (cb_index > 16 && prev_ns != 0 && now_ns > prev_ns) {
        const std::uint64_t gap_us = (now_ns - prev_ns) / 1000ULL;
        if (gap_us < 1'000'000ULL) {
            std::uint64_t max_gap = host->callback_gap_max_us_.load(std::memory_order_relaxed);
            while (gap_us > max_gap &&
                   !host->callback_gap_max_us_.compare_exchange_weak(
                       max_gap, gap_us, std::memory_order_relaxed)) {}
            if (gap_us > 25000ULL) {
                host->callback_gap_slow_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    if (stream->play_state.load(std::memory_order_acquire) != kSlPlayStatePlaying ||
        !stream->hw_primed.load(std::memory_order_acquire)) {
        return;
    }

    const std::uint32_t chunk = stream->hw_chunk_bytes.load(std::memory_order_relaxed);
    void* queue = stream->real_queue.load(std::memory_order_acquire);
    if (chunk == 0 || queue == nullptr || stream->slabs.empty()) return;

    const std::uint32_t slot = stream->next_slab;
    std::uint8_t* dst = stream->slabs[slot].data();
    const std::uint32_t bpf = stream->bytes_per_frame;
    const std::uint32_t chunk_frames = chunk / bpf;

    const std::uint64_t w = stream->write_pos.load(std::memory_order_acquire);
    const std::uint64_t r = stream->read_pos.load(std::memory_order_relaxed);
    const std::uint64_t avail = w >= r ? (w - r) : 0;

    if (avail >= chunk) {
        stream->read_ring(dst, chunk);
        if (stream->was_underrun) {
            apply_fade_in_i16(dst, chunk_frames, stream->channels, stream->fade_frames);
            stream->was_underrun = false;
        }
        const auto* samples = reinterpret_cast<const std::int16_t*>(dst);
        const std::uint32_t last_frame = chunk_frames - 1u;
        for (std::uint32_t ch = 0; ch < stream->channels; ++ch) {
            stream->last_sample[ch] = samples[static_cast<std::size_t>(last_frame) * stream->channels + ch];
        }
    } else {
        stream->rt_underruns.fetch_add(1, std::memory_order_relaxed);
        if (stream->audible_seen.load(std::memory_order_relaxed)) {
            stream->rt_underruns_audible.fetch_add(1, std::memory_order_relaxed);
        }
        const std::uint32_t avail_bytes =
            static_cast<std::uint32_t>((avail / bpf) * bpf);
        if (avail_bytes > 0) {
            stream->read_ring(dst, avail_bytes);
            std::memset(dst + avail_bytes, 0, chunk - avail_bytes);
            apply_fade_out_i16(dst, avail_bytes / bpf, stream->channels, stream->fade_frames);
        } else {
            std::memset(dst, 0, chunk);
            if (!stream->was_underrun) {
                write_decay_ramp_i16(dst, chunk_frames, stream->channels, stream->last_sample,
                                     stream->fade_frames);
            }
        }
        stream->last_sample[0] = 0;
        stream->last_sample[1] = 0;
        stream->was_underrun = true;
        stream->underrun_bump_requested.store(true, std::memory_order_release);
    }

    const std::uint32_t rc = host->backend_.enqueue(queue, dst, chunk);
    if (rc == OpenSlBackend::kSuccess) {
        stream->next_slab = (slot + 1u) % stream->host_num_buffers;
    }

    const std::uint64_t r_after = stream->read_pos.load(std::memory_order_relaxed);
    const std::uint64_t avail_after = w >= r_after ? (w - r_after) : 0;
    if (avail_after < stream->target_cushion_bytes.load(std::memory_order_relaxed)) {
        stream->wake_pump_from_rt();
    }

    const auto end_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    if (end_ns > now_ns) {
        const std::uint64_t dur_us = (end_ns - now_ns) / 1000ULL;
        std::uint64_t max_dur = host->callback_max_us_.load(std::memory_order_relaxed);
        while (dur_us > max_dur &&
               !host->callback_max_us_.compare_exchange_weak(
                   max_dur, dur_us, std::memory_order_relaxed)) {}
        if (dur_us > 2000ULL) host->callback_slow_.fetch_add(1, std::memory_order_relaxed);
    }
}

GuestResult HostOpenSl::invoke_guest_with_carrier(
    std::unique_ptr<LibraryRuntime::Carrier>& carrier, std::uint32_t function, std::uint32_t a0,
    std::uint32_t a1) {
    GuestCall args;
    args.regs = {a0, a1, 0, 0};
    if (invoker_) {
        const auto result = invoker_(function, args);
        return result ? *result : GuestResult{};
    }
    if (!carrier) {
        std::string error;
        carrier = runtime_.borrow(error);
        if (!carrier) {
            static std::atomic<bool> logged_borrow_fail{false};
            if (!logged_borrow_fail.exchange(true, std::memory_order_relaxed)) {
                log("OpenSL: pump cannot borrow a guest carrier (%s); falling back to service thread",
                    error.c_str());
            }
            const auto result = runtime_.call_on_service(function, args);
            return result ? *result : GuestResult{};
        }
    }
    const auto result = carrier->call(function, args);
    return result ? *result : GuestResult{};
}

GuestResult HostOpenSl::invoke_guest(std::uint32_t function, std::uint32_t a0, std::uint32_t a1) {
    GuestCall args;
    args.regs = {a0, a1, 0, 0};
    if (invoker_) {
        const auto result = invoker_(function, args);
        return result ? *result : GuestResult{};
    }
    if (Process::current_thread() != nullptr) {
        const auto result = runtime_.call_on_current(function, args);
        return result ? *result : GuestResult{};
    }
    // Execute OpenSL buffer callbacks directly on Android's real-time audio mixer thread using a
    // lazily leased per-thread Carrier instead of hopping through the single normal-priority
    // service thread.
    struct ThreadCarrier {
        const HostOpenSl* owner = nullptr;
        std::shared_ptr<std::atomic<bool>> alive;
        std::unique_ptr<LibraryRuntime::Carrier> carrier;
        ~ThreadCarrier() {
            if (carrier && (!alive || !alive->load(std::memory_order_acquire))) {
                (void)carrier.release();
            }
        }
    };
    thread_local ThreadCarrier slot;
    if (slot.owner != this || !slot.alive || !slot.alive->load(std::memory_order_acquire)) {
        if (slot.carrier && (!slot.alive || !slot.alive->load(std::memory_order_acquire))) {
            (void)slot.carrier.release();
        } else {
            slot.carrier.reset();
        }
        slot.owner = this;
        slot.alive = alive_;
    }
    if (!slot.carrier) {
        std::string error;
        slot.carrier = runtime_.borrow(error);
        if (!slot.carrier) {
            static std::atomic<bool> logged_borrow_fail{false};
            if (!logged_borrow_fail.exchange(true, std::memory_order_relaxed)) {
                log("OpenSL: cannot borrow a guest carrier (%s); falling back to service thread",
                    error.c_str());
            }
            const auto result = runtime_.call_on_service(function, args);
            return result ? *result : GuestResult{};
        }
    }
    const auto result = slot.carrier->call(function, args);
    return result ? *result : GuestResult{};
}

}  // namespace zb
