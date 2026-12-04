#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

#include "zb/guest_thread.h"
#include "zb/jni_backend.h"
#include "zb/jnigraphics_backend.h"

namespace zb {

class HostJni;
class LibraryRuntime;

// Bridges guest libjnigraphics.so (AndroidBitmap_getInfo, AndroidBitmap_lockPixels,
// AndroidBitmap_unlockPixels) to the host AndroidBitmap API. Because host pixel pointers live
// in the 64-bit host address space outside the 32-bit guest sandbox, lockPixels stages pixels
// into a page-aligned guest anonymous mapping and unlockPixels writes modified pixels back.
class HostJniGraphics {
public:
    HostJniGraphics(LibraryRuntime& runtime, HostJni& host_jni, JniGraphicsBackend& backend)
        : runtime_(runtime), host_jni_(host_jni), backend_(backend) {}

    bool handle_host_call(std::uint32_t index, GuestThread& thread);

private:
    struct LockedBitmap {
        JniBackend::Ref global_ref = 0;
        void* host_pixels = nullptr;
        std::uint32_t guest_addr = 0;
        std::uint64_t mapped_len = 0;
        std::size_t byte_size = 0;
        std::uint32_t lock_count = 1;
    };

    LibraryRuntime& runtime_;
    HostJni& host_jni_;
    JniGraphicsBackend& backend_;
    std::mutex locks_mutex_;
    std::vector<LockedBitmap> locks_;
};

}  // namespace zb
