#pragma once

// Shared state of HostJni. host_jni.cpp holds registration, per-thread state, handle and id
// resolution and native calls; the flat host calls are served in groups, one source file per group
// (core/src/jni/host_jni_<group>.cpp).

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "zb/host_jni.h"
#include "zb/jni_handles.h"
#include "zb/jni_hostcalls.h"
#include "zb/jni_protocol.h"

namespace zb {

// JNI state of one host thread.
struct JniThread {
    HostJni::Impl* owner = nullptr;
    JniBackend::Env env = 0;      // host JNIEnv of this thread while it has one
    std::uint32_t guest_env = 0;  // guest JNIEnv*, allocated on first use
    bool attached = false;        // attached through the guest AttachCurrentThread
    bool attached_to_jvm = false; // true when AttachCurrentThread acquired the backend attachment
    int native_depth = 0;         // open call_native frames
    int user_frames = 0;          // guest PushLocalFrame frames of the innermost native call
    LocalHandles locals;
    std::vector<std::shared_ptr<RetiredLocals::Entry>> pinned_retired;
    std::unique_ptr<LibraryRuntime::Carrier> carrier;

    ~JniThread();
};

// One flat JNI host call: arguments per AAPCS32 (r0-r3, then the stack), result in r0/r1.
class JniCall {
public:
    // Captures r0-r3 and clears r0/r1, the result of a call that sets nothing.
    JniCall(HostJni::Impl& jni, GuestThread& thread, JniThread& state, std::uint32_t index)
        : jni_(jni), thread_(thread), state_(state), index_(index),
          pinned_mark_(state.pinned_retired.size()),
          regs_{thread.regs()[0], thread.regs()[1], thread.regs()[2], thread.regs()[3]} {
        thread.regs()[0] = 0;
        thread.regs()[1] = 0;
    }

    ~JniCall();

    std::uint32_t index() const { return index_; }
    std::uint32_t arg(unsigned position) const;
    void set(std::uint32_t value) { thread_.regs()[0] = value; }
    void set64(std::uint64_t value) {
        thread_.regs()[0] = static_cast<std::uint32_t>(value);
        thread_.regs()[1] = static_cast<std::uint32_t>(value >> 32);
    }
    JniThread& state() { return state_; }
    // The host JNIEnv of the calling thread; a thread without one is a fatal error.
    JniBackend::Env env();

private:
    HostJni::Impl& jni_;
    GuestThread& thread_;
    JniThread& state_;
    std::uint32_t index_;
    std::size_t pinned_mark_;
    std::uint32_t regs_[4];
};

struct HostJni::Impl {
    Impl(LibraryRuntime& runtime, JniBackend& backend, std::size_t slot_capacity)
        : runtime(runtime), backend(backend), slots(slot_capacity) {}

    HostJni* owner = nullptr;
    LibraryRuntime& runtime;
    JniBackend& backend;
    std::atomic<bool> ready{false};
    zb_jni_guest_api api{};

    // Per-method compatibility hooks, decided once when the guest looks the method up. Each one
    // maps a Java API that changed after the guest was built onto the platform it runs on now.
    enum class MethodHook : std::uint8_t {
        None = 0,
        // AudioManager: hide Bluetooth audio devices, which a guest that predates
        // AudioDeviceInfo cannot use.
        IsBluetoothOn,
        GetDevices,
        DeviceCallbackNoop,
        GetProperty,
        // PendingIntent.getActivity/getBroadcast/getService/getForegroundService/getActivities:
        // API 31 rejects a PendingIntent with no mutability flag. Old guests never set one.
        PendingIntentFlags,
        // PendingIntent.getBroadcast: the broadcast targets a plugin receiver class in a package
        // that is not installed, so it is routed through the launcher's relay receiver.
        PendingIntentRelay,
        // Notification.Builder.build(): API 26+ drops a notification with no channel. Old guests
        // never set one.
        NotificationChannel,
        // NotificationManager.notify(): creates the channel NotificationChannel names.
        NotificationNotify,
        // A guest's own notification helper - setNotification(String, String, String, int) - which
        // runs as plugin Java code on ART and cannot work there any more: it builds a PendingIntent
        // with no mutability flag (rejected by API 31+), posts with no channel (dropped by API 26+)
        // and names a plugin drawable for its icon. Nothing in C++ can reach the Java -> Java calls
        // inside it, so the whole method is answered by the launcher instead.
        LegacyNotification,
    };
    struct MethodRecord {
        JniBackend::Id id = 0;
        std::string shorty;
        // The Java method name and its full descriptor as the guest looked them up, for diagnostics
        // only. Empty for a method id that came from reflection, where neither is ever sent to us.
        std::string name;
        std::string signature;
        MethodHook hook = MethodHook::None;
    };
    static constexpr std::size_t kMethodPageBits = 10;
    static constexpr std::size_t kMethodPageSize = 1u << kMethodPageBits;
    static constexpr std::size_t kMethodPages = 256;
    struct MethodPage {
        std::array<std::atomic<const MethodRecord*>, kMethodPageSize> entries{};
    };

    GlobalHandles globals{HandleKind::Global};
    GlobalHandles weaks{HandleKind::WeakGlobal};
    // Argument references of a finished native call, kept answerable for a guest that stored one
    // and uses it later (release ART tolerates that; a checked table otherwise has to abort).
    RetiredLocals retired;
    std::mutex pending_retired_deletes_mutex_;
    std::vector<JniBackend::Ref> pending_retired_deletes_;
    IdTable methods;
    IdTable fields;
    std::mutex shorty_mutex;
    std::array<std::atomic<MethodPage*>, kMethodPages> method_pages_{};
    std::vector<std::unique_ptr<MethodPage>> owned_method_pages_;
    std::vector<std::unique_ptr<MethodRecord>> owned_methods_;
    std::vector<MethodRecord> method_overflow_;  // index >= kMethodPages * kMethodPageSize
    NativeSlots slots;
    std::atomic<bool> logged_foreign_buffer{false};
    std::atomic<bool> readonly_buffer_noted{false};
    std::atomic<bool> retired_local_noted{false};
    std::atomic<bool> audio_bt_shield_noted{false};

    // Mirrors of direct buffers whose memory Java owns, which lies outside the guest's 4 GiB
    // space and so has no guest address of its own (host_jni_data.cpp). One mirror per host
    // address, allocated in guest memory and refreshed from Java on every
    // GetDirectBufferAddress; flushed back guest -> host at the end of every Java -> guest
    // native call, unless the host memory cannot be written.
    struct BufferMirror {
        std::uint32_t guest = 0;   // guest address of the copy
        std::uint64_t size = 0;    // bytes of the copy
        // Java can hand the guest a direct buffer over memory it may not write: a READ_ONLY
        // MappedByteBuffer over the plugin's own APK is the common shape (Cyberon's dictionary
        // maps its APK and passes it down for the guest to read ZIP entries from). Writing that
        // back faults, and the fault arrives inside translated code, where the translator retries
        // the same store forever instead of reporting a JNI error: the guest then looks hung with
        // no syscalls. The decision is therefore made once, from the host mapping's own
        // permissions, when the mirror is created.
        bool writable = true;
        // A global reference keeps the Java buffer, and with it the host memory we write back
        // into, alive. Without it the collector frees that memory and the write-back lands in
        // whatever ART put there next (a crash inside the collector's own root scan).
        JniBackend::Ref global = 0;
        // Serializes host <-> guest memcpy operations for this mirror without holding mirror_mutex
        // (and never held across guest malloc/free or JNI calls).
        std::mutex io_mutex;
        // Protected by mirror_mutex (retired is also read atomically under io_mutex): prevents
        // deleting `global` or quarantining `guest` while another thread is using this mirror
        // outside mirror_mutex, and prevents a retired mirror from flushing stale guest bytes.
        std::size_t in_use = 0;
        std::atomic<bool> retired{false};
    };
    struct QuarantinedGuest {
        std::uint32_t guest = 0;
        std::uint64_t size = 0;
    };
    // Total mirrored bytes are capped so a runaway guest cannot exhaust guest memory.
    static constexpr std::uint64_t kMirrorCapBytes = 64u * 1024u * 1024u;
    // Retired published mirrors keep their guest addresses in a bounded quarantine so another
    // guest thread still holding the pointer does not immediately hit a freed allocation.
    static constexpr std::size_t kMirrorQuarantineMax = 32;
    static constexpr std::uint64_t kMirrorQuarantineCapBytes = 8u * 1024u * 1024u;
    std::atomic<bool> has_mirrors{false};
    std::mutex mirror_mutex;
    std::unordered_map<const void*, std::shared_ptr<BufferMirror>> mirrors;
    std::uint64_t mirrored_bytes = 0;
    std::deque<QuarantinedGuest> mirror_quarantine;
    std::uint64_t mirror_quarantine_bytes = 0;
    unsigned mirror_failures = 0;

    // The JniThread of the calling host thread.
    JniThread& thread();
    // Logs, reports through the backend's FatalError (when the thread has a JNIEnv) and aborts.
    [[noreturn]] void fatal(JniBackend::Env env, const char* fmt, ...) __attribute__((format(printf, 3, 4)));

    // Host reference of a handle of any kind (0 for null); an invalid handle is fatal.
    // When pin_retired is true, retired-local hits are pinned in state.pinned_retired and the
    // caller must call unpin_retired(); pass false for standalone callers without an unpin scope.
    JniBackend::Ref resolve(JniThread& state, std::uint32_t handle, const char* function,
                            bool pin_retired = true);
    // Releases retired-local pins acquired since `mark` and deletes any deferred global refs.
    void unpin_retired(JniThread& state, std::size_t mark);
    // A host local reference as a handle of the calling thread's top frame.
    std::uint32_t local(JniThread& state, JniBackend::Ref ref) { return state.locals.add(ref); }

    // Guest method ids and their metadata/shorties. `java_name`/`java_signature` are recorded for
    // diagnostics only (see MethodRecord) and may be empty.
    std::uint32_t intern_method(JniBackend::Id id, const std::string& shorty,
                                MethodHook hook = MethodHook::None,
                                const std::string& java_name = std::string(),
                                const std::string& java_signature = std::string());
    // Fast lock-free lookup for the common dense method id range; nullptr triggers fallback/fatal.
    const MethodRecord* method_record_fast(std::uint32_t id) const;
    // The shorty of a guest method id; nullopt for an unknown id.
    std::optional<std::string> method_shorty(std::uint32_t id);
    std::optional<MethodRecord> method_record(std::uint32_t id);
    JniBackend::Id method_id(JniBackend::Env env, std::uint32_t id, const char* function);
    JniBackend::Id field_id(JniBackend::Env env, std::uint32_t id, const char* function);

    // Guest memory. Unreadable or unwritable ranges are fatal.
    std::string read_string(JniBackend::Env env, std::uint32_t address, const char* function);
    const std::uint8_t* readable(JniBackend::Env env, std::uint32_t address, std::uint64_t size, const char* function);
    std::uint8_t* writable(JniBackend::Env env, std::uint32_t address, std::uint64_t size, const char* function);
    // Writes a shorty into a guest ZB_JNI_SHORTY_SIZE buffer.
    void write_shorty(JniBackend::Env env, std::uint32_t address, const std::string& shorty, const char* function);

    // Runs a guest function on the guest thread this host thread runs, or on its carrier.
    std::optional<GuestResult> invoke(JniThread& state, std::uint32_t function, const GuestCall& args);
    // Allocates the guest JNIEnv of this thread if needed; false if the guest allocation failed.
    bool ensure_guest_env(JniThread& state);

    // Guest address of the mirror of a Java-owned direct buffer, refreshed from host memory
    // first; 0 when it cannot be mirrored, with failure set to the reason.
    std::uint32_t mirror_direct_buffer(JniBackend::Env env, JniBackend::Ref buffer, const void* host,
                                       std::int64_t capacity, const char*& failure);
    // Copies every mirror back into its Java buffer. The one guest -> host sync point.
    void flush_buffer_mirrors(JniBackend::Env env);

    // JNI results that were null/0 where the guest expected an object. A guest that then
    // dereferences the missing value crashes far away from the call that produced it, so the
    // name of the Java method has to be recorded where it is still known.
    std::atomic<std::uint64_t> null_result_total_{0};
    std::mutex null_result_mutex_;
    // Distinct null-producing methods already written to the report, bounded by kMaxNullResults
    // so a guest that calls a broken getter in a loop cannot grow the report.
    static constexpr std::size_t kMaxNullResults = 24;
    std::vector<std::string> null_results_;
    void note_null_result(const std::string& what);

    // Host-call groups; each returns false for indices it does not serve.
    bool serve_objects(JniCall& call);
    bool serve_values(JniCall& call);
    bool serve_data(JniCall& call);
    bool serve_natives(JniCall& call);
    bool serve_vm(JniCall& call);

    // Compatibility hooks of host_jni_compat.cpp. All of them only ever make an old guest work on
    // a current platform; every failure leaves a pending exception cleared and the original call
    // unchanged, so a missing platform API can never break a call the guest could make before.
    //
    // API 31+: a PendingIntent without FLAG_IMMUTABLE or FLAG_MUTABLE is rejected. Adds
    // FLAG_IMMUTABLE to values[3] and notes the rewrite in the runtime report.
    void fix_pending_intent_flags(JniBackend::Env env, const MethodRecord& record, JValue* values);
    // Points a PendingIntent.getBroadcast intent at the launcher's relay receiver, which runs the
    // plugin receiver the guest named. Returns `intent` itself when the rewrite does not apply.
    JniBackend::Ref relay_broadcast_intent(JniBackend::Env env, JniBackend::Ref intent);
    // API 26+: a notification with no channel is dropped. Gives the builder our channel.
    void prepare_notification(JniBackend::Env env, JniBackend::Ref builder);
    // API 26+: creates the channel prepare_notification names, on the manager that will post.
    void ensure_notification_channel(JniBackend::Env env, JniBackend::Ref manager);
    // Builds and posts a guest's legacy notification from the launcher itself, through
    // com.zettabridge.core.ZBridge.notifyGuest (see MethodHook::LegacyNotification). `values` holds
    // the four setNotification arguments: id, title, text, seconds. False leaves the call to ART.
    bool post_legacy_notification(JniBackend::Env env, JniBackend::Ref activity, const JValue* values);
};

std::string jni_recent_calls();
// Makes jni the target of the process-wide native thunk dispatcher (host_jni_natives.cpp).
void install_native_dispatcher(HostJni::Impl* jni);

inline JniCall::~JniCall() {
    if (__builtin_expect(state_.pinned_retired.size() > pinned_mark_, 0)) {
        jni_.unpin_retired(state_, pinned_mark_);
    }
}

}  // namespace zb
