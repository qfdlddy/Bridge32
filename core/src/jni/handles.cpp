#include "zb/jni_handles.h"

#include <atomic>
#include <cstdlib>

#include "zb/log.h"

namespace zb {

namespace {

constexpr std::uint32_t kMaxSlots = 1u << 24;

std::uint32_t next_arg_local_handle() {
    static std::atomic<std::uint32_t> counter{0};
    for (;;) {
        const std::uint32_t id = (counter.fetch_add(1, std::memory_order_relaxed) + 1u) & 0x3fffffffu;
        if (id != 0) return id << 2;
    }
}

}  // namespace

std::optional<HandleKind> handle_kind(std::uint32_t handle) {
    if (handle == 0) return std::nullopt;
    return static_cast<HandleKind>(handle & 3u);
}

void LocalHandles::push_frame() {
    frames_.push_back(Frame{refs_.size(), {}, args_.size()});
}

std::vector<LocalRelease> LocalHandles::pop_frame_with_handles() {
    std::vector<LocalRelease> released;
    if (frames_.empty()) return released;
    const Frame popped = std::move(frames_.back());
    frames_.pop_back();
    for (std::size_t i = popped.start; i < refs_.size(); ++i) {
        if (refs_[i] != 0) {
            released.push_back(LocalRelease{
                make_handle(HandleKind::Local, static_cast<std::uint32_t>(i), serials_[i]), refs_[i]});
        }
        serials_[i] = static_cast<std::uint8_t>((serials_[i] + 1) & 63u);
    }
    refs_.resize(popped.start);
    const std::size_t new_floor = frames_.empty() ? 0 : frames_.back().start;
    while (refs_.size() > new_floor && refs_.back() == 0) refs_.pop_back();
    if (!frames_.empty()) {
        std::erase_if(frames_.back().free_slots, [&](std::uint32_t idx) { return idx >= refs_.size(); });
    }
    for (std::size_t i = popped.arg_start; i < args_.size(); ++i) {
        if (args_[i].ref != 0) {
            released.push_back(LocalRelease{args_[i].handle, args_[i].ref});
        }
    }
    args_.resize(popped.arg_start);
    const std::size_t new_arg_floor = frames_.empty() ? 0 : frames_.back().arg_start;
    while (args_.size() > new_arg_floor && args_.back().ref == 0) args_.pop_back();
    return released;
}

std::vector<std::uint64_t> LocalHandles::pop_frame() {
    const std::vector<LocalRelease> released = pop_frame_with_handles();
    std::vector<std::uint64_t> refs;
    refs.reserve(released.size());
    for (const LocalRelease& entry : released) refs.push_back(entry.ref);
    return refs;
}

std::uint32_t LocalHandles::add(std::uint64_t host_ref) {
    if (host_ref == 0) return 0;
    if (frames_.empty()) push_frame();
    Frame& top = frames_.back();
    while (!top.free_slots.empty()) {
        const std::uint32_t idx = top.free_slots.back();
        top.free_slots.pop_back();
        if (idx >= top.start && idx < refs_.size() && refs_[idx] == 0) {
            refs_[idx] = host_ref;
            return make_handle(HandleKind::Local, idx, serials_[idx]);
        }
    }
    const std::size_t index = refs_.size();
    if (index >= kMaxSlots) {
        log("too many JNI local references");
        std::abort();
    }
    std::uint32_t serial;
    if (index < serials_.size()) {
        serial = serials_[index];
    } else {
        serials_.push_back(0);
        serial = 0;
    }
    refs_.push_back(host_ref);
    return make_handle(HandleKind::Local, static_cast<std::uint32_t>(index), serial);
}

std::uint32_t LocalHandles::add_arg(std::uint64_t host_ref) {
    if (host_ref == 0) return 0;
    if (frames_.empty()) push_frame();
    const std::uint32_t handle = next_arg_local_handle();
    args_.push_back(ArgEntry{handle, host_ref});
    return handle;
}

std::optional<std::uint64_t> LocalHandles::get(std::uint32_t handle) const {
    if (handle == 0) return 0;
    const std::optional<HandleKind> kind = handle_kind(handle);
    if (kind == HandleKind::Local) {
        const std::uint32_t index = handle_index(handle);
        if (index >= refs_.size() || refs_[index] == 0) return std::nullopt;
        if (handle_serial(handle) != serials_[index]) return std::nullopt;
        return refs_[index];
    }
    if (kind == HandleKind::ArgLocal) {
        for (auto it = args_.rbegin(); it != args_.rend(); ++it) {
            if (it->handle == handle) {
                return it->ref != 0 ? std::optional<std::uint64_t>(it->ref) : std::nullopt;
            }
        }
        return std::nullopt;
    }
    return std::nullopt;
}

std::optional<std::uint64_t> LocalHandles::remove_with_scope(std::uint32_t handle, bool& in_top_frame_out) {
    in_top_frame_out = false;
    if (handle == 0) {
        in_top_frame_out = true;
        return 0;
    }
    if (frames_.empty()) return std::nullopt;
    const std::optional<HandleKind> kind = handle_kind(handle);
    if (kind == HandleKind::Local) {
        const std::uint32_t index = handle_index(handle);
        if (index >= refs_.size() || refs_[index] == 0) return std::nullopt;
        if (handle_serial(handle) != serials_[index]) return std::nullopt;
        const std::uint64_t ref = refs_[index];
        refs_[index] = 0;
        serials_[index] = static_cast<std::uint8_t>((serials_[index] + 1) & 63u);

        std::size_t owner = frames_.size() - 1;
        while (owner > 0 && frames_[owner].start > index) --owner;
        in_top_frame_out = (owner == frames_.size() - 1);

        const std::size_t top_floor = frames_.back().start;
        while (refs_.size() > top_floor && refs_.back() == 0) refs_.pop_back();
        if (index < refs_.size()) {
            frames_[owner].free_slots.push_back(index);
        }
        return ref;
    }
    if (kind == HandleKind::ArgLocal) {
        for (std::size_t i = args_.size(); i > 0; --i) {
            if (args_[i - 1].handle != handle) continue;
            if (args_[i - 1].ref == 0) return std::nullopt;
            const std::uint64_t ref = args_[i - 1].ref;
            args_[i - 1].ref = 0;
            const std::size_t top_arg_floor = frames_.back().arg_start;
            in_top_frame_out = ((i - 1) >= top_arg_floor);
            while (args_.size() > top_arg_floor && args_.back().ref == 0) args_.pop_back();
            return ref;
        }
        return std::nullopt;
    }
    return std::nullopt;
}

std::optional<std::uint64_t> LocalHandles::remove(std::uint32_t handle) {
    bool in_top_frame = false;
    return remove_with_scope(handle, in_top_frame);
}

RetiredLocals::RetiredLocals() {
    index_.reserve(kMaxEntries * 2);
}

void RetiredLocals::promote_recent_locked(const std::shared_ptr<SharedRef>& sr) {
    if (!sr || sr->ref == 0 || sr->refcount == 0) return;
    std::size_t pos = kRecentRefs - 1;
    for (std::size_t i = 0; i < kRecentRefs; ++i) {
        if (recent_refs_[i].get() == sr.get()) {
            pos = i;
            break;
        }
    }
    for (std::size_t i = pos; i > 0; --i) {
        recent_refs_[i] = std::move(recent_refs_[i - 1]);
    }
    recent_refs_[0] = sr;
}

std::optional<std::uint64_t> RetiredLocals::release_shared_locked(
    const std::shared_ptr<SharedRef>& sr) {
    if (!sr || sr->refcount == 0) return std::nullopt;
    --sr->refcount;
    if (sr->refcount != 0) return std::nullopt;
    for (auto& slot : recent_refs_) {
        if (slot.get() == sr.get()) slot.reset();
    }
    const std::uint64_t r = sr->ref;
    sr->ref = 0;
    return r != 0 ? std::optional<std::uint64_t>(r) : std::nullopt;
}

std::optional<std::uint64_t> RetiredLocals::insert_entry_locked(
    std::uint32_t handle, const std::shared_ptr<SharedRef>& sr) {
    std::optional<std::uint64_t> to_delete;
    const auto existing = index_.find(handle);
    if (existing != index_.end()) {
        std::shared_ptr<Entry> old = std::move(*existing->second);
        lru_.erase(existing->second);
        index_.erase(existing);
        old->evicted = true;
        if (old->in_use == 0 && !old->released) {
            old->released = true;
            old->ref = 0;
            to_delete = release_shared_locked(old->shared);
        }
    } else if (lru_.size() >= kMaxEntries) {
        std::shared_ptr<Entry> oldest = std::move(lru_.front());
        lru_.pop_front();
        index_.erase(oldest->handle);
        oldest->evicted = true;
        if (oldest->in_use == 0 && !oldest->released) {
            oldest->released = true;
            oldest->ref = 0;
            to_delete = release_shared_locked(oldest->shared);
        }
    }
    lru_.push_back(std::make_shared<Entry>(Entry{handle, sr->ref, sr, 0, false, false}));
    index_.emplace(handle, std::prev(lru_.end()));
    promote_recent_locked(sr);
    return to_delete;
}

std::optional<std::uint64_t> RetiredLocals::add(std::uint32_t handle, std::uint64_t host_ref) {
    if (handle == 0 || host_ref == 0) return std::nullopt;
    auto sr = std::make_shared<SharedRef>(SharedRef{host_ref, 1});
    std::lock_guard<std::mutex> lock(mutex_);
    return insert_entry_locked(handle, sr);
}

std::size_t RetiredLocals::snapshot_recent_refs(
    std::array<std::shared_ptr<SharedRef>, kRecentRefs>& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t count = 0;
    for (const auto& sr : recent_refs_) {
        if (sr && sr->ref != 0 && sr->refcount > 0) {
            ++sr->refcount;
            out[count++] = sr;
        }
    }
    return count;
}

std::optional<std::uint64_t> RetiredLocals::add_shared(std::uint32_t handle,
                                                       const std::shared_ptr<SharedRef>& shared) {
    if (handle == 0 || !shared) return std::nullopt;
    std::lock_guard<std::mutex> lock(mutex_);
    if (shared->ref == 0 || shared->refcount == 0) return std::nullopt;
    ++shared->refcount;
    return insert_entry_locked(handle, shared);
}

std::size_t RetiredLocals::add_shared_and_release(
    std::uint32_t handle, const std::shared_ptr<SharedRef>& matched,
    std::array<std::shared_ptr<SharedRef>, kRecentRefs>& pinned, std::size_t pinned_count,
    std::array<std::uint64_t, kRecentRefs + 1>& to_delete_out) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t del_count = 0;
    if (handle != 0 && matched && matched->ref != 0 && matched->refcount > 0) {
        ++matched->refcount;
        if (const auto r = insert_entry_locked(handle, matched)) {
            to_delete_out[del_count++] = *r;
        }
    }
    for (std::size_t i = 0; i < pinned_count; ++i) {
        if (const auto r = release_shared_locked(pinned[i])) {
            to_delete_out[del_count++] = *r;
        }
        pinned[i].reset();
    }
    return del_count;
}

std::size_t RetiredLocals::release_recent_refs(
    std::array<std::shared_ptr<SharedRef>, kRecentRefs>& pinned, std::size_t pinned_count,
    std::array<std::uint64_t, kRecentRefs>& to_delete_out) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t del_count = 0;
    for (std::size_t i = 0; i < pinned_count; ++i) {
        if (const auto r = release_shared_locked(pinned[i])) {
            to_delete_out[del_count++] = *r;
        }
        pinned[i].reset();
    }
    return del_count;
}

std::optional<std::uint64_t> RetiredLocals::get(std::uint32_t handle) {
    if (handle == 0) return std::nullopt;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = index_.find(handle);
    if (it == index_.end()) return std::nullopt;
    lru_.splice(lru_.end(), lru_, it->second);
    return (*it->second)->ref;
}

std::optional<std::uint64_t> RetiredLocals::pin(std::uint32_t handle,
                                                std::vector<std::shared_ptr<Entry>>& pinned_out) {
    if (handle == 0) return std::nullopt;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = index_.find(handle);
    if (it == index_.end()) return std::nullopt;
    lru_.splice(lru_.end(), lru_, it->second);
    const std::shared_ptr<Entry>& entry = *it->second;
    ++entry->in_use;
    pinned_out.push_back(entry);
    return entry->ref;
}

std::optional<std::uint64_t> RetiredLocals::unpin(const std::shared_ptr<Entry>& entry) {
    if (!entry) return std::nullopt;
    std::lock_guard<std::mutex> lock(mutex_);
    if (entry->in_use > 0) --entry->in_use;
    if (entry->evicted && entry->in_use == 0 && !entry->released) {
        entry->released = true;
        entry->ref = 0;
        return release_shared_locked(entry->shared);
    }
    return std::nullopt;
}

bool RetiredLocals::remove(std::uint32_t handle, std::optional<std::uint64_t>& ref_to_delete_out) {
    ref_to_delete_out = std::nullopt;
    if (handle == 0) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = index_.find(handle);
    if (it == index_.end()) return false;
    std::shared_ptr<Entry> entry = std::move(*it->second);
    lru_.erase(it->second);
    index_.erase(it);
    entry->evicted = true;
    if (entry->in_use == 0 && !entry->released) {
        entry->released = true;
        entry->ref = 0;
        ref_to_delete_out = release_shared_locked(entry->shared);
    }
    return true;
}

std::optional<std::uint64_t> RetiredLocals::remove(std::uint32_t handle) {
    std::optional<std::uint64_t> to_delete;
    (void)remove(handle, to_delete);
    return to_delete;
}

std::size_t RetiredLocals::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return lru_.size();
}

std::uint32_t GlobalHandles::add(std::uint64_t host_ref) {
    if (host_ref == 0) return 0;
    std::lock_guard<std::mutex> lock(mutex_);
    std::uint32_t index;
    std::uint32_t serial;
    if (!free_.empty()) {
        index = free_.front();
        free_.pop_front();
        refs_[index] = host_ref;
        serial = serials_[index];
    } else {
        if (refs_.size() >= kMaxSlots) {
            log("too many JNI global references");
            std::abort();
        }
        refs_.push_back(host_ref);
        serials_.push_back(0);
        index = static_cast<std::uint32_t>(refs_.size() - 1);
        serial = 0;
    }
    return make_handle(kind_, index, serial);
}

std::optional<std::uint64_t> GlobalHandles::get(std::uint32_t handle) const {
    if (handle == 0) return 0;
    if (handle_kind(handle) != kind_) return std::nullopt;
    std::lock_guard<std::mutex> lock(mutex_);
    const std::uint32_t index = handle_index(handle);
    if (index >= refs_.size() || refs_[index] == 0) return std::nullopt;
    if (handle_serial(handle) != serials_[index]) return std::nullopt;
    return refs_[index];
}

std::optional<std::uint64_t> GlobalHandles::remove(std::uint32_t handle) {
    if (handle == 0) return 0;
    if (handle_kind(handle) != kind_) return std::nullopt;
    std::lock_guard<std::mutex> lock(mutex_);
    const std::uint32_t index = handle_index(handle);
    if (index >= refs_.size() || refs_[index] == 0) return std::nullopt;
    if (handle_serial(handle) != serials_[index]) return std::nullopt;
    const std::uint64_t ref = refs_[index];
    refs_[index] = 0;
    serials_[index] = static_cast<std::uint8_t>((serials_[index] + 1) & 63u);
    free_.push_back(index);
    return ref;
}

std::uint32_t IdTable::intern(std::uint64_t host_id) {
    if (host_id == 0) return 0;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = index_.find(host_id);
    if (it != index_.end()) return it->second;
    ids_.push_back(host_id);
    const auto id = static_cast<std::uint32_t>(ids_.size());
    index_.emplace(host_id, id);
    return id;
}

std::optional<std::uint64_t> IdTable::get(std::uint32_t id) const {
    if (id == 0) return 0;
    std::lock_guard<std::mutex> lock(mutex_);
    if (id > ids_.size()) return std::nullopt;
    return ids_[id - 1];
}

}  // namespace zb
