#include "jnigraphics_driver_backend.h"

#include <jni.h>
#include <android/bitmap.h>

namespace zb {

std::int32_t AndroidJniGraphicsBackend::get_info(void* env, void* bitmap, AndroidBitmapInfoWire& out) {
    if (env == nullptr || bitmap == nullptr) return kAndroidBitmapResultBadParameter;
    AndroidBitmapInfo info{};
    const int rc = AndroidBitmap_getInfo(static_cast<JNIEnv*>(env), static_cast<jobject>(bitmap), &info);
    if (rc == ANDROID_BITMAP_RESULT_SUCCESS) {
        out.width = info.width;
        out.height = info.height;
        out.stride = info.stride;
        out.format = info.format;
        out.flags = info.flags;
    }
    return rc;
}

std::int32_t AndroidJniGraphicsBackend::lock_pixels(void* env, void* bitmap, void** pixels_out) {
    if (env == nullptr || bitmap == nullptr) return kAndroidBitmapResultBadParameter;
    return AndroidBitmap_lockPixels(static_cast<JNIEnv*>(env), static_cast<jobject>(bitmap), pixels_out);
}

std::int32_t AndroidJniGraphicsBackend::unlock_pixels(void* env, void* bitmap) {
    if (env == nullptr || bitmap == nullptr) return kAndroidBitmapResultBadParameter;
    return AndroidBitmap_unlockPixels(static_cast<JNIEnv*>(env), static_cast<jobject>(bitmap));
}

}  // namespace zb
