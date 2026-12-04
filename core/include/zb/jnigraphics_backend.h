#pragma once

#include <cstdint>

namespace zb {

// Wire-compatible layout of NDK AndroidBitmapInfo (identical 20-byte layout on ARM32 and ARM64
// since Android API 8).
struct AndroidBitmapInfoWire {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t stride = 0;
    std::int32_t format = 0;
    std::uint32_t flags = 0;
};
static_assert(sizeof(AndroidBitmapInfoWire) == 20, "AndroidBitmapInfoWire must be 20 bytes");

inline constexpr std::int32_t kAndroidBitmapResultSuccess = 0;
inline constexpr std::int32_t kAndroidBitmapResultBadParameter = -1;
inline constexpr std::int32_t kAndroidBitmapResultJniException = -2;
inline constexpr std::int32_t kAndroidBitmapResultAllocationFailed = -3;

// Platform seam behind libjnigraphics.so (AndroidBitmap_getInfo / lockPixels / unlockPixels).
// Android supplies the real libjnigraphics.so driver; host tests supply a mock.
class JniGraphicsBackend {
public:
    virtual ~JniGraphicsBackend() = default;
    virtual std::int32_t get_info(void* env, void* bitmap, AndroidBitmapInfoWire& out) = 0;
    virtual std::int32_t lock_pixels(void* env, void* bitmap, void** pixels_out) = 0;
    virtual std::int32_t unlock_pixels(void* env, void* bitmap) = 0;
};

}  // namespace zb
