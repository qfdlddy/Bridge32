#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace zb {

// Guest-visible JNI references are 32-bit handles: 0 is null. Bits 0-1 give the kind:
//   00 (non-zero): ArgLocal — process-global monotonic 30-bit id in bits 2-31 for native-call
//                  argument locals, avoiding cross-thread collisions and wraparound in
//                  RetiredLocals.
//   01: Local, 10: Global, 11: WeakGlobal — bits 2-7 are a serial that increments (mod 64) every
//       time the slot is reused, and bits 8-31 index a table of host references (up to 16,777,215
//       slots), stored as opaque 64-bit values. The serial lets get()/remove() detect a handle
//       from a slot that has since been freed and reused: a stale handle carries the old serial
//       and no longer matches the slot's current one.
enum class HandleKind : std::uint32_t { ArgLocal = 0, Local = 1, Global = 2, WeakGlobal = 3 };

constexpr std::uint32_t make_handle(HandleKind kind, std::uint32_t slot, std::uint32_t serial = 0) {
    return (slot << 8) | ((serial & 63u) << 2) | static_cast<std::uint32_t>(kind);
}

constexpr std::uint32_t handle_index(std::uint32_t handle) {
    return handle >> 8;
}

constexpr std::uint32_t handle_serial(std::uint32_t handle) {
    return (handle >> 2) & 63u;
}

// nullopt only for the null handle (0). Non-zero handles with kind bits 00 are ArgLocal.
std::optional<HandleKind> handle_kind(std::uint32_t handle);

// One reference a popping frame released, with the handle the guest was given for it.
struct LocalRelease {
    std::uint32_t handle;
    std::uint64_t ref;
};

// Local references of one host thread: a stack of frames (the native call frame plus
// PushLocalFrame frames). Popping a frame invalidates its handles. Not thread-safe: one
// instance per host thread.
class LocalHandles {
public:
    void push_frame();
    // Pops the top frame and returns the host references it still held, so the caller can
    // release them on the host. Returns an empty list when there is no frame.
    std::vector<std::uint64_t> pop_frame();
    // The same pop, also giving back the handle value each reference was exposed to the guest
    // under, so a caller can keep that guest-visible value answerable (see RetiredLocals).
    std::vector<LocalRelease> pop_frame_with_handles();
    // Adds a host reference to the top frame, creating a base frame if needed. 0 for null.
    std::uint32_t add(std::uint64_t host_ref);
    // Adds a native-call argument reference to the top frame under a process-global monotonic
    // 30-bit ArgLocal handle (bits 0-1 == 00, non-zero). 0 for null.
    std::uint32_t add_arg(std::uint64_t host_ref);
    // The host reference; 0 for the null handle; nullopt for an invalid or deleted handle.
    std::optional<std::uint64_t> get(std::uint32_t handle) const;
    // DeleteLocalRef: frees the slot and returns the host reference; 0 for the null handle;
    // nullopt for an invalid handle.
    std::optional<std::uint64_t> remove(std::uint32_t handle);
    // Like remove(), also reporting whether the removed handle belonged to the current top frame
    // (false when deleting a handle owned by an outer frame).
    std::optional<std::uint64_t> remove_with_scope(std::uint32_t handle, bool& in_top_frame_out);
    std::size_t frame_count() const { return frames_.size(); }

private:
    struct Frame {
        std::size_t start = 0;
        std::vector<std::uint32_t> free_slots;  // freed slots owned by this frame
        std::size_t arg_start = 0;
    };
    struct ArgEntry {
        std::uint32_t handle = 0;
        std::uint64_t ref = 0;  // 0 marks a deleted argument handle
    };
    std::vector<std::uint64_t> refs_;      // 0 marks a deleted slot
    std::vector<std::uint8_t> serials_;    // never shrinks; keeps every slot's current serial
    std::vector<Frame> frames_;
    std::vector<ArgEntry> args_;
};

// Local references the guest kept past the native call that received them. Release ART allows
// this because a local reference there is a raw object pointer: a native method may store its
// `jobject` argument in a global and use it later from another thread (cyberon's TTS engine does
// exactly that). A checked handle table cannot allow it, and the honest alternative to aborting
// the guest is to keep the handle answerable. The table holds a strong reference per entry, so a
// stashed object cannot be collected; it is bounded, with the least recently used entry released.
// Entries may be pinned across a host JNI call so a concurrent eviction or DeleteLocalRef defers
// deleting the underlying global reference until the last pin is released. Thread-safe.
class RetiredLocals {
public:
    // Ref-counted host global ref shared across multiple retired handles pointing to the same
    // Java object (e.g. `thiz` on repeated nativeRender / nativeAddVSyncTime calls). Protected by
    // RetiredLocals::mutex_; deleted only when refcount reaches 0.
    struct SharedRef {
        std::uint64_t ref = 0;
        std::uint32_t refcount = 0;
    };

    struct Entry {
        std::uint32_t handle = 0;
        std::uint64_t ref = 0;
        std::shared_ptr<SharedRef> shared;
        std::uint32_t in_use = 0;
        bool evicted = false;
        bool released = false;
    };

    static constexpr std::size_t kMaxEntries = 1024;
    static constexpr std::size_t kRecentRefs = 4;

    RetiredLocals();

    // Takes ownership of `host_ref` (a global reference) and answers an older reference the
    // caller must delete immediately, if this insertion evicted or replaced an unpinned entry
    // whose shared global reference reached refcount 0.
    std::optional<std::uint64_t> add(std::uint32_t handle, std::uint64_t host_ref);
    // Pins up to `kRecentRefs` most-recently-used distinct active SharedRefs (incrementing their
    // refcounts so they cannot be deleted while the caller compares them with IsSameObject).
    std::size_t snapshot_recent_refs(std::array<std::shared_ptr<SharedRef>, kRecentRefs>& out);
    // Associates `handle` with an already-pinned SharedRef without creating a new host global ref.
    std::optional<std::uint64_t> add_shared(std::uint32_t handle,
                                            const std::shared_ptr<SharedRef>& shared);
    // Associates `handle` with `matched` (if non-null) and releases the temporary pins acquired by
    // snapshot_recent_refs() in a single lock acquisition. Returns the number of host global refs
    // written to `to_delete_out` that the caller must delete.
    std::size_t add_shared_and_release(std::uint32_t handle,
                                       const std::shared_ptr<SharedRef>& matched,
                                       std::array<std::shared_ptr<SharedRef>, kRecentRefs>& pinned,
                                       std::size_t pinned_count,
                                       std::array<std::uint64_t, kRecentRefs + 1>& to_delete_out);
    // Releases temporary pins acquired by snapshot_recent_refs(). Returns the number of host
    // global refs written to `to_delete_out` that the caller must delete.
    std::size_t release_recent_refs(std::array<std::shared_ptr<SharedRef>, kRecentRefs>& pinned,
                                    std::size_t pinned_count,
                                    std::array<std::uint64_t, kRecentRefs>& to_delete_out);
    // The host reference of a retired handle; nullopt when it is unknown (including handle 0).
    // Also marks the entry most recently used.
    std::optional<std::uint64_t> get(std::uint32_t handle);
    // Looks up a retired handle, marks it most recently used, and pins it so its host reference
    // stays alive until unpin() is called. Appends the entry to `pinned_out` and returns the
    // host reference, or nullopt if unknown (including handle 0).
    std::optional<std::uint64_t> pin(std::uint32_t handle,
                                     std::vector<std::shared_ptr<Entry>>& pinned_out);
    // Releases one pin previously acquired by pin(). Returns the host reference for the caller
    // to delete if the entry was evicted or removed while pinned and this was the last pin.
    std::optional<std::uint64_t> unpin(const std::shared_ptr<Entry>& entry);
    // DeleteLocalRef of a retired handle: forgets the entry and returns its host reference if
    // unpinned (otherwise deletion is deferred until the last unpin()).
    std::optional<std::uint64_t> remove(std::uint32_t handle);
    // Like remove(), also reporting whether the handle existed in the table (true even when
    // deletion of the underlying host reference was deferred because another thread pinned it).
    bool remove(std::uint32_t handle, std::optional<std::uint64_t>& ref_to_delete_out);
    std::size_t size() const;

private:
    void promote_recent_locked(const std::shared_ptr<SharedRef>& sr);
    std::optional<std::uint64_t> release_shared_locked(const std::shared_ptr<SharedRef>& sr);
    std::optional<std::uint64_t> insert_entry_locked(std::uint32_t handle,
                                                     const std::shared_ptr<SharedRef>& sr);

    mutable std::mutex mutex_;
    std::list<std::shared_ptr<Entry>> lru_;  // least recently used first
    std::unordered_map<std::uint32_t, std::list<std::shared_ptr<Entry>>::iterator> index_;
    std::array<std::shared_ptr<SharedRef>, kRecentRefs> recent_refs_{};
};

// Global or weak global references of the process. Thread-safe; freed slots are reused FIFO.
class GlobalHandles {
public:
    explicit GlobalHandles(HandleKind kind) : kind_(kind) {}
    std::uint32_t add(std::uint64_t host_ref);
    std::optional<std::uint64_t> get(std::uint32_t handle) const;
    std::optional<std::uint64_t> remove(std::uint32_t handle);

private:
    HandleKind kind_;
    mutable std::mutex mutex_;
    std::vector<std::uint64_t> refs_;
    std::vector<std::uint8_t> serials_;
    std::deque<std::uint32_t> free_;
};

// jmethodID / jfieldID values: append-only and deduplicated, since host ids stay valid for the
// process lifetime. Guest ids start at 1; 0 is null. Thread-safe.
class IdTable {
public:
    std::uint32_t intern(std::uint64_t host_id);
    std::optional<std::uint64_t> get(std::uint32_t id) const;

private:
    mutable std::mutex mutex_;
    std::vector<std::uint64_t> ids_;
    std::unordered_map<std::uint64_t, std::uint32_t> index_;
};

}  // namespace zb
