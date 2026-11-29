#include "zb/host_assets.h"

#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <string>

#include "zb/asset_hostcalls.h"
#include "zb/guest_memory.h"
#include "zb/host_jni.h"
#include "zb/log.h"
#include "zb/runtime_report.h"

namespace zb {

namespace {

constexpr std::uint64_t kMaxFilenameLength = 4096;

// Remaining AAsset* host-call indices in the 142-159 range (from core/src/gen/hostcalls.inc)
// that are not implemented by AssetBackend and must return ABI-correct failure values rather than
// falling through to the default unhandled r0 = 0 path.
constexpr std::uint32_t kAssetHcAAssetDirClose = 142u;
constexpr std::uint32_t kAssetHcAAssetDirGetNextFileName = 143u;
constexpr std::uint32_t kAssetHcAAssetDirRewind = 144u;
constexpr std::uint32_t kAssetHcAAssetManagerOpenDir = 147u;
constexpr std::uint32_t kAssetHcAAssetGetRemainingLength = 152u;
constexpr std::uint32_t kAssetHcAAssetGetRemainingLength64 = 153u;
constexpr std::uint32_t kAssetHcAAssetIsAllocated = 154u;
constexpr std::uint32_t kAssetHcAAssetOpenFileDescriptor64 = 156u;
constexpr std::uint32_t kAssetHcAAssetSeek = 158u;
constexpr std::uint32_t kAssetHcAAssetSeek64 = 159u;

// Reads a NUL-terminated guest string, page by page like HostJni::Impl::read_string. ok is false
// for an unreadable address or a string longer than kMaxFilenameLength.
std::string read_guest_string(GuestMemory& memory, std::uint32_t address, bool& ok) {
    ok = false;
    if (address == 0) return {};
    std::string text;
    std::uint64_t cursor = address;
    while (cursor < kGuestSpaceSize && text.size() <= kMaxFilenameLength) {
        const std::uint64_t chunk = kPageSize - (cursor & kPageMask);
        const std::uint8_t* bytes = memory.host_ptr(static_cast<std::uint32_t>(cursor), chunk, kPageRead);
        if (bytes == nullptr) return {};
        const auto* end = static_cast<const std::uint8_t*>(std::memchr(bytes, 0, chunk));
        if (end != nullptr) {
            text.append(reinterpret_cast<const char*>(bytes), static_cast<std::size_t>(end - bytes));
            ok = true;
            return text;
        }
        text.append(reinterpret_cast<const char*>(bytes), static_cast<std::size_t>(chunk));
        cursor += chunk;
    }
    return {};
}

}  // namespace

std::uint64_t HostAssets::require_manager(std::uint32_t handle) const {
    return managers_.get(handle).value_or(0);
}

std::uint64_t HostAssets::require_asset(std::uint32_t handle) const {
    return assets_.get(handle).value_or(0);
}

std::uint32_t HostAssets::asset_buffer(std::uint32_t asset_handle) {
    std::uint64_t asset = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closing_assets_.count(asset_handle) != 0) return 0;
        const std::optional<std::uint64_t> live = assets_.get(asset_handle);
        if (!live || *live == 0) return 0;
        const auto cached = asset_buffers_.find(asset_handle);
        if (cached != asset_buffers_.end()) return cached->second.guest_addr;
        asset = *live;
        ++in_flight_buffers_[asset_handle];
    }

    auto unpin_locked = [&]() {
        const auto it = in_flight_buffers_.find(asset_handle);
        if (it != in_flight_buffers_.end()) {
            if (--it->second == 0) {
                in_flight_buffers_.erase(it);
                buffer_cv_.notify_all();
            }
        }
    };
    struct PinGuard {
        HostAssets* self;
        std::uint32_t handle;
        bool active = true;
        ~PinGuard() {
            if (!active) return;
            std::lock_guard<std::mutex> lock(self->mutex_);
            const auto it = self->in_flight_buffers_.find(handle);
            if (it != self->in_flight_buffers_.end()) {
                if (--it->second == 0) {
                    self->in_flight_buffers_.erase(it);
                    self->buffer_cv_.notify_all();
                }
            }
        }
    } pin_guard{this, asset_handle, true};

    const std::int64_t length = backend_.length(asset);
    const void* host = backend_.buffer(asset);
    if (host == nullptr || length <= 0) {
        log("AAsset_getBuffer: the asset has no buffer (length %lld)", static_cast<long long>(length));
        return 0;
    }
    const auto size = static_cast<std::uint64_t>(length);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (size > kMaxBufferedBytes || buffered_bytes_ + size > kMaxBufferedBytes) {
            log("AAsset_getBuffer: %llu bytes exceed the buffer budget", static_cast<unsigned long long>(size));
            return 0;
        }
    }
    // Guest malloc runs guest code on this thread; HostAssets holds no lock here.
    GuestCall args;
    args.regs = {static_cast<std::uint32_t>(size), 0, 0, 0};
    const auto allocated = runtime_.call_on_current(runtime_.service_api().malloc_fn, args);
    if (!allocated || allocated->r0 == 0) {
        log("AAsset_getBuffer: the guest allocator refused %llu bytes",
            static_cast<unsigned long long>(size));
        return 0;
    }
    const std::uint32_t guest_addr = allocated->r0;
    std::uint8_t* destination = runtime_.memory().host_ptr(guest_addr, size, kPageRead | kPageWrite);
    if (destination == nullptr) {
        log("AAsset_getBuffer: the guest allocator returned an unusable buffer");
        GuestCall free_args;
        free_args.regs = {guest_addr, 0, 0, 0};
        (void)runtime_.call_on_current(runtime_.service_api().free_fn, free_args);
        return 0;
    }
    std::memcpy(destination, host, size);

    std::uint32_t result_addr = 0;
    bool discard = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool still_live =
            closing_assets_.count(asset_handle) == 0 && assets_.get(asset_handle).value_or(0) != 0;
        if (!still_live) {
            discard = true;
            result_addr = 0;
        } else {
            const auto existing = asset_buffers_.find(asset_handle);
            if (existing != asset_buffers_.end()) {
                result_addr = existing->second.guest_addr;
                discard = true;
            } else if (size > kMaxBufferedBytes || buffered_bytes_ + size > kMaxBufferedBytes) {
                discard = true;
            } else {
                asset_buffers_.emplace(asset_handle, BufferedAsset{guest_addr, size});
                buffered_bytes_ += size;
                result_addr = guest_addr;
            }
        }
        unpin_locked();
        pin_guard.active = false;
    }
    if (discard) {
        GuestCall free_args;
        free_args.regs = {guest_addr, 0, 0, 0};
        (void)runtime_.call_on_current(runtime_.service_api().free_fn, free_args);
    }
    return result_addr;
}

void HostAssets::note_open(const std::string& name, std::int32_t mode, std::uint64_t asset,
                           std::int64_t length) {
    std::uint64_t index = 0;
    std::uint64_t opens = 0, open_failures = 0, reads = 0, read_bytes = 0, read_errors = 0, short_reads = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        index = ++opens_;
        if (asset == 0) ++open_failures_;
        opens = opens_;
        open_failures = open_failures_;
        reads = reads_;
        read_bytes = read_bytes_;
        read_errors = read_errors_;
        short_reads = short_reads_;
    }
#if !defined(ZB_NO_TELEMETRY)
    if (index <= kMaxLoggedOpens) {
        char text[RuntimeReport::kMaxDetail];
        std::snprintf(text, sizeof text, "%s mode=%d %s len=%lld", name.c_str(),
                      static_cast<int>(mode), asset == 0 ? "FAILED" : "ok",
                      static_cast<long long>(length));
        runtime_report().note_io_detail("asset-open-" + std::to_string(index), text);
    }
    if (index <= kMaxLoggedOpens || (index & (index - 1)) == 0 || asset == 0) {
        char counts[RuntimeReport::kMaxDetail];
        std::snprintf(counts, sizeof counts,
                      "opens=%llu failed=%llu reads=%llu bytes=%llu errors=%llu short=%llu",
                      static_cast<unsigned long long>(opens),
                      static_cast<unsigned long long>(open_failures),
                      static_cast<unsigned long long>(reads),
                      static_cast<unsigned long long>(read_bytes),
                      static_cast<unsigned long long>(read_errors),
                      static_cast<unsigned long long>(short_reads));
        runtime_report().note_io_detail("asset-counts", counts);
    }
#else
    (void)name; (void)mode; (void)length; (void)index;
    (void)opens; (void)open_failures; (void)reads; (void)read_bytes; (void)read_errors; (void)short_reads;
#endif
}

void HostAssets::note_read(std::int64_t result, std::uint32_t requested) {
    std::uint64_t opens = 0, open_failures = 0, reads = 0, read_bytes = 0, read_errors = 0, short_reads = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        reads = ++reads_;
        if (result < 0) {
            ++read_errors_;
        } else {
            read_bytes_ += static_cast<std::uint64_t>(result);
            if (static_cast<std::uint64_t>(result) < requested) ++short_reads_;
        }
        opens = opens_;
        open_failures = open_failures_;
        read_bytes = read_bytes_;
        read_errors = read_errors_;
        short_reads = short_reads_;
    }
#if !defined(ZB_NO_TELEMETRY)
    if (reads <= 8 || (reads & (reads - 1)) == 0 || (reads % 1024) == 0 || result < 0) {
        char counts[RuntimeReport::kMaxDetail];
        std::snprintf(counts, sizeof counts,
                      "opens=%llu failed=%llu reads=%llu bytes=%llu errors=%llu short=%llu",
                      static_cast<unsigned long long>(opens),
                      static_cast<unsigned long long>(open_failures),
                      static_cast<unsigned long long>(reads),
                      static_cast<unsigned long long>(read_bytes),
                      static_cast<unsigned long long>(read_errors),
                      static_cast<unsigned long long>(short_reads));
        runtime_report().note_io_detail("asset-counts", counts);
    }
#else
    (void)opens; (void)open_failures; (void)reads; (void)read_bytes; (void)read_errors; (void)short_reads;
#endif
}

bool HostAssets::handle_host_call(std::uint32_t index, GuestThread& thread) {
    auto& regs = thread.regs();
    switch (index) {
    case ZB_ASSET_HC_AAssetManager_fromJava: {
        // regs[0] is the guest JNIEnv*: ignored, we use the real host JNIEnv of this thread
        // (0 outside an active JNI transition; the backend decides what to do with that).
        const JniBackend::Env env = host_jni_.current_env();
        const JniBackend::Ref java_manager = host_jni_.resolve_ref(regs[1], "AAssetManager_fromJava");
        const std::uint64_t manager = backend_.manager_from_java(env, java_manager);
        regs[0] = manager == 0 ? 0 : managers_.add(manager);
        return true;
    }
    case ZB_ASSET_HC_AAssetManager_open: {
        const std::uint64_t manager = require_manager(regs[0]);
        const std::int32_t mode = static_cast<std::int32_t>(regs[2]);
        bool ok = false;
        std::string filename;
        if (manager != 0) filename = read_guest_string(runtime_.memory(), regs[1], ok);
        std::uint64_t asset = 0;
        if (manager != 0 && ok) asset = backend_.open(manager, filename, mode);
        note_open(filename, mode, asset, asset == 0 ? -1 : backend_.length(asset));
        regs[0] = asset == 0 ? 0 : assets_.add(asset);
        return true;
    }
    case ZB_ASSET_HC_AAsset_close: {
        const std::uint32_t handle = regs[0];
        std::optional<std::uint64_t> asset;
        std::uint32_t guest_buf = 0;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            asset = assets_.remove(handle);
            if (asset) {
                closing_assets_.insert(handle);
                buffer_cv_.wait(lock, [&] {
                    return in_flight_buffers_.find(handle) == in_flight_buffers_.end();
                });
                const auto buf_it = asset_buffers_.find(handle);
                if (buf_it != asset_buffers_.end()) {
                    guest_buf = buf_it->second.guest_addr;
                    if (buffered_bytes_ >= buf_it->second.size) buffered_bytes_ -= buf_it->second.size;
                    asset_buffers_.erase(buf_it);
                }
                closing_assets_.erase(handle);
            }
        }
        if (guest_buf != 0) {
            GuestCall free_args;
            free_args.regs = {guest_buf, 0, 0, 0};
            (void)runtime_.call_on_current(runtime_.service_api().free_fn, free_args);
        }
        if (asset && *asset != 0) backend_.close(*asset);
        regs[0] = 0;
        return true;
    }
    case ZB_ASSET_HC_AAsset_getLength: {
        const std::uint64_t asset = require_asset(regs[0]);
        std::int64_t length = asset != 0 ? backend_.length(asset) : -1;
        if (length > std::numeric_limits<std::int32_t>::max()) {
            if (!logged_overflow_.exchange(true, std::memory_order_relaxed)) {
                log("AAsset_getLength: asset length %lld exceeds INT32_MAX; returning -1",
                    static_cast<long long>(length));
            }
            length = -1;
        }
        regs[0] = static_cast<std::uint32_t>(static_cast<std::int32_t>(length));
        return true;
    }
    case ZB_ASSET_HC_AAsset_getLength64: {
        // int64_t return in r0:r1. A handle the bridge no longer knows answers -1, as the NDK
        // does for a null asset; no 32-bit clamp applies here.
        const std::uint64_t asset = require_asset(regs[0]);
        const std::uint64_t length = static_cast<std::uint64_t>(asset != 0 ? backend_.length(asset) : -1);
        regs[0] = static_cast<std::uint32_t>(length);
        regs[1] = static_cast<std::uint32_t>(length >> 32);
        return true;
    }
    case ZB_ASSET_HC_AAsset_read: {
        const std::uint64_t asset = require_asset(regs[0]);
        const std::uint32_t buf_addr = regs[1];
        const std::uint32_t count = regs[2];
        std::int64_t result = -1;
        if (asset != 0) {
            if (count == 0) {
                result = 0;
            } else {
                std::uint8_t* host_buf = runtime_.memory().host_ptr(buf_addr, count, kPageWrite);
                if (host_buf != nullptr) result = backend_.read(asset, host_buf, count);
            }
        }
        regs[0] = static_cast<std::uint32_t>(static_cast<std::int32_t>(result));
        note_read(result, count);
        return true;
    }
    case ZB_ASSET_HC_AAsset_getBuffer: {
        regs[0] = asset_buffer(regs[0]);
        return true;
    }
    case ZB_ASSET_HC_AAsset_openFileDescriptor: {
        const std::uint64_t asset = require_asset(regs[0]);
        std::int32_t fd = -1;
        if (asset != 0) {
            AssetBackend::FileDescriptor descriptor = backend_.open_file_descriptor(asset);
            const bool fits = descriptor.fd >= 0 && descriptor.start >= 0 &&
                              descriptor.start <= std::numeric_limits<std::int32_t>::max() &&
                              descriptor.length >= 0 &&
                              descriptor.length <= std::numeric_limits<std::int32_t>::max();
            if (fits) {
                std::uint8_t* out_start = runtime_.memory().host_ptr(regs[1], 4, kPageWrite);
                std::uint8_t* out_length = runtime_.memory().host_ptr(regs[2], 4, kPageWrite);
                if (out_start != nullptr && out_length != nullptr) {
                    const std::uint32_t start32 = static_cast<std::uint32_t>(descriptor.start);
                    const std::uint32_t length32 = static_cast<std::uint32_t>(descriptor.length);
                    std::memcpy(out_start, &start32, 4);
                    std::memcpy(out_length, &length32, 4);
                    fd = descriptor.fd;
                } else {
                    ::close(descriptor.fd);
                }
            } else if (descriptor.fd >= 0) {
                ::close(descriptor.fd);
            }
        }
        regs[0] = static_cast<std::uint32_t>(fd);
        return true;
    }
    case kAssetHcAAssetOpenFileDescriptor64:
    case kAssetHcAAssetSeek:
    case kAssetHcAAssetGetRemainingLength:
        regs[0] = 0xFFFFFFFFu;
        regs[1] = 0;
        return true;
    case kAssetHcAAssetSeek64:
    case kAssetHcAAssetGetRemainingLength64:
        regs[0] = 0xFFFFFFFFu;
        regs[1] = 0xFFFFFFFFu;
        return true;
    case kAssetHcAAssetManagerOpenDir:
    case kAssetHcAAssetDirGetNextFileName:
    case kAssetHcAAssetIsAllocated:
    case kAssetHcAAssetDirRewind:
    case kAssetHcAAssetDirClose:
        regs[0] = 0;
        regs[1] = 0;
        return true;
    default:
        return false;
    }
}

}  // namespace zb
