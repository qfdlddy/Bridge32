#include "zb/host_jnigraphics.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>

#include "zb/guest_memory.h"
#include "zb/host_jni.h"
#include "zb/library_runtime.h"
#include "zb/platform_compat_hostcalls.h"
#include "zb/process.h"

namespace zb {

namespace {

constexpr std::uint64_t kMaxBitmapBytes = 512ULL << 20;  // 512 MiB safety cap

inline void* as_pointer(std::uint64_t value) {
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(value));
}

// Same read-only host mapping guard used by HostJni direct-buffer mirroring: immutable Android
// Bitmaps backed by read-only ashmem must never be written back with memcpy.
bool host_range_writable(const void* host, std::size_t size) {
    if (host == nullptr || size == 0) return true;
    // Strip ARM64 TBI / Scudo pointer tag byte (bits 56..63, e.g. 0xb4...) so the address
    // matches the untagged VMAs reported in /proc/self/maps.
    constexpr std::uint64_t kUntagMask = (std::uint64_t{1} << 56) - 1;
    std::uint64_t cursor =
        static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(host)) & kUntagMask;
    std::uint64_t remaining = static_cast<std::uint64_t>(size);
    std::FILE* file = std::fopen("/proc/self/maps", "r");
    if (file == nullptr) return true;
    bool writable = false;
    char line[512];
    while (std::fgets(line, sizeof line, file) != nullptr) {
        unsigned long long start = 0;
        unsigned long long end = 0;
        char perms[8] = {};
        if (std::sscanf(line, "%llx-%llx %7s", &start, &end, perms) != 3) continue;
        if (end <= start) continue;
        if (cursor < static_cast<std::uint64_t>(start)) break;
        if (cursor >= static_cast<std::uint64_t>(end)) continue;
        if (perms[1] != 'w') break;
        const std::uint64_t avail = static_cast<std::uint64_t>(end) - cursor;
        if (remaining <= avail) {
            writable = true;
            break;
        }
        cursor = static_cast<std::uint64_t>(end);
        remaining -= avail;
    }
    std::fclose(file);
    return writable;
}

std::uint32_t alloc_guest_shadow(Process& proc, std::uint64_t mapped_len) {
    std::lock_guard<std::mutex> lock(proc.mm_mutex());
    const std::uint32_t addr = proc.memory().find_free(mapped_len, proc.mmap_limit);
    if (addr == 0) return 0;
    if (!proc.memory().map_anon(addr, mapped_len, PROT_READ | PROT_WRITE)) return 0;
    return addr;
}

void free_guest_shadow(Process& proc, std::uint32_t addr, std::uint64_t mapped_len) {
    if (addr == 0 || mapped_len == 0) return;
    std::lock_guard<std::mutex> lock(proc.mm_mutex());
    proc.memory().unmap(addr, mapped_len);
}

}  // namespace

bool HostJniGraphics::handle_host_call(std::uint32_t index, GuestThread& thread) {
    auto& regs = thread.regs();
    Process& proc = runtime_.process();

    switch (index) {
    case ZB_COMPAT_HC_AndroidBitmap_getInfo: {
        // regs[0] = guest JNIEnv* (ignored), regs[1] = jobject jbitmap, regs[2] = AndroidBitmapInfo*
        const JniBackend::Env jni_env = host_jni_.current_env();
        const std::uint32_t bitmap_handle = regs[1];
        const std::uint32_t info_guest = regs[2];
        if (jni_env == 0 || bitmap_handle == 0 || info_guest == 0) {
            regs[0] = static_cast<std::uint32_t>(kAndroidBitmapResultBadParameter);
            return true;
        }
        std::uint8_t* guest_info =
            proc.memory().host_ptr(info_guest, sizeof(AndroidBitmapInfoWire), kPageWrite);
        if (guest_info == nullptr) {
            regs[0] = static_cast<std::uint32_t>(kAndroidBitmapResultBadParameter);
            return true;
        }
        HostJni::ScopedRef bitmap_scope(host_jni_, bitmap_handle, "AndroidBitmap_getInfo");
        const JniBackend::Ref host_bitmap = bitmap_scope.get();
        if (host_bitmap == 0) {
            regs[0] = static_cast<std::uint32_t>(kAndroidBitmapResultBadParameter);
            return true;
        }
        AndroidBitmapInfoWire info{};
        const std::int32_t rc = backend_.get_info(as_pointer(jni_env), as_pointer(host_bitmap), info);
        if (rc == kAndroidBitmapResultSuccess) {
            std::memcpy(guest_info, &info, sizeof(info));
        }
        regs[0] = static_cast<std::uint32_t>(rc);
        return true;
    }

    case ZB_COMPAT_HC_AndroidBitmap_lockPixels: {
        // regs[0] = guest JNIEnv* (ignored), regs[1] = jobject jbitmap, regs[2] = void** addrPtr
        const JniBackend::Env jni_env = host_jni_.current_env();
        const std::uint32_t bitmap_handle = regs[1];
        const std::uint32_t addr_ptr_guest = regs[2];
        if (jni_env == 0 || bitmap_handle == 0) {
            regs[0] = static_cast<std::uint32_t>(kAndroidBitmapResultBadParameter);
            return true;
        }
        if (addr_ptr_guest != 0 &&
            proc.memory().host_ptr(addr_ptr_guest, sizeof(std::uint32_t), kPageWrite) == nullptr) {
            regs[0] = static_cast<std::uint32_t>(kAndroidBitmapResultBadParameter);
            return true;
        }
        HostJni::ScopedRef bitmap_scope(host_jni_, bitmap_handle, "AndroidBitmap_lockPixels");
        const JniBackend::Ref host_bitmap = bitmap_scope.get();
        if (host_bitmap == 0) {
            regs[0] = static_cast<std::uint32_t>(kAndroidBitmapResultBadParameter);
            return true;
        }

        // Check for nested lock on the same Bitmap (e.g. in-place conversion where src == dst).
        {
            std::lock_guard<std::mutex> lock(locks_mutex_);
            for (LockedBitmap& entry : locks_) {
                if (!host_jni_.is_same_object(jni_env, entry.global_ref, host_bitmap)) continue;
                if (addr_ptr_guest == 0 || entry.guest_addr != 0) {
                    void* nested_pixels = nullptr;
                    const std::int32_t rc = backend_.lock_pixels(
                        as_pointer(jni_env), as_pointer(host_bitmap),
                        addr_ptr_guest != 0 ? &nested_pixels : nullptr);
                    if (rc != kAndroidBitmapResultSuccess) {
                        regs[0] = static_cast<std::uint32_t>(rc);
                        return true;
                    }
                    ++entry.lock_count;
                    if (addr_ptr_guest != 0) {
                        std::uint8_t* out_slot = proc.memory().host_ptr(
                            addr_ptr_guest, sizeof(std::uint32_t), kPageWrite);
                        if (out_slot != nullptr) {
                            std::memcpy(out_slot, &entry.guest_addr, sizeof(entry.guest_addr));
                        }
                    }
                    regs[0] = static_cast<std::uint32_t>(kAndroidBitmapResultSuccess);
                    return true;
                }
            }
        }

        // addrPtr == NULL: lock on host without allocating a guest pixel shadow.
        if (addr_ptr_guest == 0) {
            const std::int32_t rc =
                backend_.lock_pixels(as_pointer(jni_env), as_pointer(host_bitmap), nullptr);
            if (rc != kAndroidBitmapResultSuccess) {
                regs[0] = static_cast<std::uint32_t>(rc);
                return true;
            }
            const JniBackend::Ref global_ref = host_jni_.retain_global_ref(jni_env, host_bitmap);
            if (global_ref == 0) {
                (void)backend_.unlock_pixels(as_pointer(jni_env), as_pointer(host_bitmap));
                regs[0] = static_cast<std::uint32_t>(kAndroidBitmapResultAllocationFailed);
                return true;
            }
            {
                std::lock_guard<std::mutex> lock(locks_mutex_);
                locks_.push_back(LockedBitmap{global_ref, nullptr, 0, 0, 0, 1});
            }
            regs[0] = static_cast<std::uint32_t>(kAndroidBitmapResultSuccess);
            return true;
        }

        AndroidBitmapInfoWire info{};
        const std::int32_t info_rc =
            backend_.get_info(as_pointer(jni_env), as_pointer(host_bitmap), info);
        if (info_rc != kAndroidBitmapResultSuccess) {
            regs[0] = static_cast<std::uint32_t>(info_rc);
            return true;
        }
        if (info.stride > 0 && static_cast<std::uint64_t>(info.height) > kMaxBitmapBytes / info.stride) {
            regs[0] = static_cast<std::uint32_t>(kAndroidBitmapResultAllocationFailed);
            return true;
        }
        const std::size_t byte_size =
            static_cast<std::size_t>(info.stride) * static_cast<std::size_t>(info.height);

        void* host_pixels = nullptr;
        const std::int32_t lock_rc =
            backend_.lock_pixels(as_pointer(jni_env), as_pointer(host_bitmap), &host_pixels);
        if (lock_rc != kAndroidBitmapResultSuccess) {
            regs[0] = static_cast<std::uint32_t>(lock_rc);
            return true;
        }
        if (byte_size > 0 && host_pixels == nullptr) {
            (void)backend_.unlock_pixels(as_pointer(jni_env), as_pointer(host_bitmap));
            regs[0] = static_cast<std::uint32_t>(kAndroidBitmapResultBadParameter);
            return true;
        }

        const std::uint64_t mapped_len =
            page_round_up(std::max<std::uint64_t>(byte_size, kPageSize));
        const std::uint32_t guest_addr = alloc_guest_shadow(proc, mapped_len);
        if (guest_addr == 0) {
            (void)backend_.unlock_pixels(as_pointer(jni_env), as_pointer(host_bitmap));
            regs[0] = static_cast<std::uint32_t>(kAndroidBitmapResultAllocationFailed);
            return true;
        }

        if (byte_size > 0) {
            std::memcpy(proc.memory().base() + guest_addr, host_pixels, byte_size);
        }

        const JniBackend::Ref global_ref = host_jni_.retain_global_ref(jni_env, host_bitmap);
        if (global_ref == 0) {
            free_guest_shadow(proc, guest_addr, mapped_len);
            (void)backend_.unlock_pixels(as_pointer(jni_env), as_pointer(host_bitmap));
            regs[0] = static_cast<std::uint32_t>(kAndroidBitmapResultAllocationFailed);
            return true;
        }

        {
            std::lock_guard<std::mutex> lock(locks_mutex_);
            locks_.push_back(LockedBitmap{
                global_ref, host_pixels, guest_addr, mapped_len, byte_size, 1});
        }
        std::uint8_t* out_slot =
            proc.memory().host_ptr(addr_ptr_guest, sizeof(std::uint32_t), kPageWrite);
        if (out_slot != nullptr) {
            std::memcpy(out_slot, &guest_addr, sizeof(guest_addr));
        }
        regs[0] = static_cast<std::uint32_t>(kAndroidBitmapResultSuccess);
        return true;
    }

    case ZB_COMPAT_HC_AndroidBitmap_unlockPixels: {
        // regs[0] = guest JNIEnv* (ignored), regs[1] = jobject jbitmap
        const JniBackend::Env jni_env = host_jni_.current_env();
        const std::uint32_t bitmap_handle = regs[1];
        if (jni_env == 0 || bitmap_handle == 0) {
            regs[0] = static_cast<std::uint32_t>(kAndroidBitmapResultBadParameter);
            return true;
        }
        HostJni::ScopedRef bitmap_scope(host_jni_, bitmap_handle, "AndroidBitmap_unlockPixels");
        const JniBackend::Ref host_bitmap = bitmap_scope.get();
        if (host_bitmap == 0) {
            regs[0] = static_cast<std::uint32_t>(kAndroidBitmapResultBadParameter);
            return true;
        }

        bool found = false;
        bool nested = false;
        LockedBitmap entry{};
        {
            std::lock_guard<std::mutex> lock(locks_mutex_);
            for (auto it = locks_.begin(); it != locks_.end(); ++it) {
                if (!host_jni_.is_same_object(jni_env, it->global_ref, host_bitmap)) continue;
                found = true;
                if (it->lock_count > 1) {
                    --it->lock_count;
                    nested = true;
                } else {
                    entry = *it;
                    locks_.erase(it);
                }
                break;
            }
        }

        if (!found || nested) {
            const std::int32_t rc =
                backend_.unlock_pixels(as_pointer(jni_env), as_pointer(host_bitmap));
            regs[0] = static_cast<std::uint32_t>(rc);
            return true;
        }

        if (entry.guest_addr != 0 && entry.byte_size > 0 && entry.host_pixels != nullptr) {
            const std::uint8_t* guest_ptr =
                proc.memory().host_ptr(entry.guest_addr, entry.byte_size, kPageRead);
            if (guest_ptr != nullptr &&
                std::memcmp(entry.host_pixels, guest_ptr, entry.byte_size) != 0 &&
                host_range_writable(entry.host_pixels, entry.byte_size)) {
                std::memcpy(entry.host_pixels, guest_ptr, entry.byte_size);
            }
        }
        const std::int32_t rc =
            backend_.unlock_pixels(as_pointer(jni_env), as_pointer(host_bitmap));
        free_guest_shadow(proc, entry.guest_addr, entry.mapped_len);
        if (entry.global_ref != 0) {
            host_jni_.release_global_ref(jni_env, entry.global_ref);
        }
        regs[0] = static_cast<std::uint32_t>(rc);
        return true;
    }

    default:
        return false;
    }
}

}  // namespace zb
