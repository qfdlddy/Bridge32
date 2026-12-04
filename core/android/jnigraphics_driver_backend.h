#pragma once

#include "zb/jnigraphics_backend.h"

namespace zb {

// Android implementation of JniGraphicsBackend forwarding to real libjnigraphics.so.
class AndroidJniGraphicsBackend final : public JniGraphicsBackend {
public:
    std::int32_t get_info(void* env, void* bitmap, AndroidBitmapInfoWire& out) override;
    std::int32_t lock_pixels(void* env, void* bitmap, void** pixels_out) override;
    std::int32_t unlock_pixels(void* env, void* bitmap) override;
};

}  // namespace zb
