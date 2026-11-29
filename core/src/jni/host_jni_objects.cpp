// JNI host calls: classes, member ids, reflection, objects, references, monitors, exceptions.
#include "host_jni_internal.h"

#include <cstdlib>

#include "zb/jni_shorty.h"
#include "zb/log.h"
#include "zb/runtime_report.h"

namespace zb {

bool HostJni::Impl::serve_objects(JniCall& call) {
    JniThread& state = call.state();
    const char* name = jni_host_call_name(call.index());
    const auto ref = [&](unsigned position) { return resolve(state, call.arg(position), name); };
    switch (call.index()) {
    case ZB_JNI_HC_FindClass: {
        const JniBackend::Env env = call.env();
        const std::string class_name = read_string(env, call.arg(0), name);
        call.set(local(state, backend.find_class(env, class_name.c_str())));
        return true;
    }
    case ZB_JNI_HC_GetSuperclass:
        call.set(local(state, backend.get_superclass(call.env(), ref(0))));
        return true;
    case ZB_JNI_HC_IsAssignableFrom:
        call.set(backend.is_assignable_from(call.env(), ref(0), ref(1)) ? 1 : 0);
        return true;
    case ZB_JNI_HC_GetMethodID: {
        const JniBackend::Env env = call.env();
        const JniBackend::Ref cls = ref(0);
        const std::string method = read_string(env, call.arg(1), name);
        const std::string signature = read_string(env, call.arg(2), name);
        const bool is_static = call.arg(3) != 0;
        const JniBackend::Id id = backend.get_method_id(env, cls, method.c_str(), signature.c_str(), is_static);
        if (id == 0) {
            // ART left an exception pending and the guest gets a null jmethodID. Record which
            // method, because the guest's own failure will surface far away from here.
            note_null_result("GetMethodID " + method + signature);
            return true;
        }
        const std::optional<std::string> shorty = shorty_from_signature(signature);
        if (!shorty) fatal(env, "GetMethodID: the backend accepted a malformed signature %s", signature.c_str());
        write_shorty(env, call.arg(4), *shorty, name);
        MethodHook hook = MethodHook::None;
        if (!is_static) {
            if ((method == "isBluetoothA2dpOn" || method == "isBluetoothScoOn") && signature == "()Z") {
                if (backend.is_audio_manager_class(env, cls)) hook = MethodHook::IsBluetoothOn;
            } else if (method == "getDevices" && signature == "(I)[Landroid/media/AudioDeviceInfo;") {
                if (backend.is_audio_manager_class(env, cls)) hook = MethodHook::GetDevices;
            } else if ((method == "registerAudioDeviceCallback" &&
                        signature == "(Landroid/media/AudioDeviceCallback;Landroid/os/Handler;)V") ||
                       (method == "unregisterAudioDeviceCallback" &&
                        signature == "(Landroid/media/AudioDeviceCallback;)V")) {
                if (backend.is_audio_manager_class(env, cls)) hook = MethodHook::DeviceCallbackNoop;
            } else if (method == "getProperty" && signature == "(Ljava/lang/String;)Ljava/lang/String;") {
                if (backend.is_audio_manager_class(env, cls)) hook = MethodHook::GetProperty;
            } else if (method == "build" && signature == "()Landroid/app/Notification;") {
                // Verified against the receiver's class at call time: other builders have a
                // build() with this shape.
                hook = MethodHook::NotificationChannel;
            } else if (method == "notify" &&
                       (signature == "(ILandroid/app/Notification;)V" ||
                        signature == "(Ljava/lang/String;ILandroid/app/Notification;)V")) {
                hook = MethodHook::NotificationNotify;
            } else if (method == "setNotification" &&
                       signature == "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;I)V") {
                // Verified against the receiver at call time: it has to be an Activity. This one
                // shape is the whole signature Topsoil and its siblings use; anything else with a
                // setNotification keeps its own implementation.
                hook = MethodHook::LegacyNotification;
            }
        } else if (signature == "(Landroid/content/Context;ILandroid/content/Intent;I)Landroid/app/PendingIntent;" ||
                   signature == "(Landroid/content/Context;I[Landroid/content/Intent;I)Landroid/app/PendingIntent;") {
            // The five PendingIntent factories share these two descriptors. getBroadcast also
            // needs its intent routed to a receiver that exists in this package.
            if (method == "getActivity" || method == "getBroadcast" || method == "getService" ||
                method == "getForegroundService" || method == "getActivities") {
                hook = method == "getBroadcast" ? MethodHook::PendingIntentRelay
                                                : MethodHook::PendingIntentFlags;
            }
        }
        call.set(intern_method(id, *shorty, hook, method, signature));
        return true;
    }
    case ZB_JNI_HC_GetFieldID: {
        const JniBackend::Env env = call.env();
        const JniBackend::Ref cls = ref(0);
        const std::string field = read_string(env, call.arg(1), name);
        const std::string signature = read_string(env, call.arg(2), name);
        call.set(fields.intern(backend.get_field_id(env, cls, field.c_str(), signature.c_str(), call.arg(3) != 0)));
        return true;
    }
    case ZB_JNI_HC_GetMethodShorty: {
        const JniBackend::Env env = call.env();
        const std::optional<std::string> shorty = method_shorty(call.arg(0));
        if (!shorty) fatal(env, "invalid jmethodID 0x%08x", call.arg(0));
        write_shorty(env, call.arg(1), *shorty, name);
        call.set(1);
        return true;
    }
    case ZB_JNI_HC_FromReflectedMethod: {
        const JniBackend::Env env = call.env();
        std::string signature;
        const JniBackend::Id id = backend.from_reflected_method(env, ref(0), signature);
        if (id == 0) {
            note_null_result("FromReflectedMethod");
            return true;
        }
        const std::optional<std::string> shorty = shorty_from_signature(signature);
        if (!shorty) fatal(env, "FromReflectedMethod: malformed signature %s", signature.c_str());
        write_shorty(env, call.arg(1), *shorty, name);
        call.set(intern_method(id, *shorty));
        return true;
    }
    case ZB_JNI_HC_FromReflectedField:
        call.set(fields.intern(backend.from_reflected_field(call.env(), ref(0))));
        return true;
    case ZB_JNI_HC_ToReflectedMethod: {
        const JniBackend::Env env = call.env();
        const JniBackend::Id id = method_id(env, call.arg(1), name);
        call.set(local(state, backend.to_reflected_method(env, ref(0), id, call.arg(2) != 0)));
        return true;
    }
    case ZB_JNI_HC_ToReflectedField: {
        const JniBackend::Env env = call.env();
        const JniBackend::Id id = field_id(env, call.arg(1), name);
        call.set(local(state, backend.to_reflected_field(env, ref(0), id, call.arg(2) != 0)));
        return true;
    }
    case ZB_JNI_HC_AllocObject:
        call.set(local(state, backend.alloc_object(call.env(), ref(0))));
        return true;
    case ZB_JNI_HC_GetObjectClass:
        call.set(local(state, backend.get_object_class(call.env(), ref(0))));
        return true;
    case ZB_JNI_HC_IsInstanceOf:
        call.set(backend.is_instance_of(call.env(), ref(0), ref(1)) ? 1 : 0);
        return true;
    case ZB_JNI_HC_IsSameObject:
        call.set(backend.is_same_object(call.env(), ref(0), ref(1)) ? 1 : 0);
        return true;
    case ZB_JNI_HC_GetObjectRefType: {
        // JNIInvalidRefType 0, JNILocalRefType 1, JNIGlobalRefType 2, JNIWeakGlobalRefType 3.
        const std::uint32_t handle = call.arg(0);
        if (handle == 0) {
            call.set(0);
            return true;
        }
        std::uint32_t ref_type = 0;
        switch (handle & 3u) {
        case static_cast<std::uint32_t>(HandleKind::ArgLocal):
        case static_cast<std::uint32_t>(HandleKind::Local):
            if (state.locals.get(handle) || retired.get(handle)) ref_type = 1;
            break;
        case static_cast<std::uint32_t>(HandleKind::Global):
            if (globals.get(handle)) ref_type = 2;
            break;
        case static_cast<std::uint32_t>(HandleKind::WeakGlobal):
            if (weaks.get(handle)) ref_type = 3;
            break;
        default:
            break;
        }
        call.set(ref_type);
        return true;
    }
    case ZB_JNI_HC_NewGlobalRef: {
        const JniBackend::Env env = call.env();
        const JniBackend::Ref obj = ref(0);
        call.set(obj == 0 ? 0 : globals.add(backend.new_global_ref(env, obj)));
        return true;
    }
    case ZB_JNI_HC_DeleteGlobalRef: {
        const JniBackend::Env env = call.env();
        const std::uint32_t handle = call.arg(0);
        if (handle == 0) return true;
        const std::optional<std::uint64_t> removed = globals.remove(handle);
        if (!removed) fatal(env, "DeleteGlobalRef: invalid global reference 0x%08x", handle);
        backend.delete_global_ref(env, *removed);
        return true;
    }
    case ZB_JNI_HC_NewWeakGlobalRef: {
        const JniBackend::Env env = call.env();
        const JniBackend::Ref obj = ref(0);
        call.set(obj == 0 ? 0 : weaks.add(backend.new_weak_global_ref(env, obj)));
        return true;
    }
    case ZB_JNI_HC_DeleteWeakGlobalRef: {
        const JniBackend::Env env = call.env();
        const std::uint32_t handle = call.arg(0);
        if (handle == 0) return true;
        const std::optional<std::uint64_t> removed = weaks.remove(handle);
        if (!removed) fatal(env, "DeleteWeakGlobalRef: invalid weak global reference 0x%08x", handle);
        backend.delete_weak_global_ref(env, *removed);
        return true;
    }
    case ZB_JNI_HC_NewLocalRef: {
        const JniBackend::Env env = call.env();
        const JniBackend::Ref obj = ref(0);
        call.set(obj == 0 ? 0 : local(state, backend.new_local_ref(env, obj)));
        return true;
    }
    case ZB_JNI_HC_DeleteLocalRef: {
        const JniBackend::Env env = call.env();
        const std::uint32_t handle = call.arg(0);
        if (handle == 0) return true;
        bool in_top_frame = false;
        if (const std::optional<std::uint64_t> removed = state.locals.remove_with_scope(handle, in_top_frame)) {
            // Only delete host locals that belong to the current top JNI frame; outer-frame locals
            // are invalidated in our handle table now and released when their outer frame pops,
            // avoiding ART CheckJNI "DeleteLocalRef failed to find entry" warnings.
            if (in_top_frame) backend.delete_local_ref(env, *removed);
            return true;
        }
        // A reference the guest kept past its call lives in the retired table as a global one.
        std::optional<std::uint64_t> retired_to_delete;
        if (retired.remove(handle, retired_to_delete)) {
            if (retired_to_delete) backend.delete_global_ref(env, *retired_to_delete);
            return true;
        }
        fatal(env, "DeleteLocalRef: invalid local reference 0x%08x", handle);
    }
    case ZB_JNI_HC_EnsureLocalCapacity:
        call.set(static_cast<std::uint32_t>(backend.ensure_local_capacity(call.env(), static_cast<std::int32_t>(call.arg(0)))));
        return true;
    case ZB_JNI_HC_PushLocalFrame: {
        const JniBackend::Env env = call.env();
        const std::int32_t rc = backend.push_local_frame(env, static_cast<std::int32_t>(call.arg(0)));
        if (rc == 0) {
            state.locals.push_frame();
            ++state.user_frames;
        }
        call.set(static_cast<std::uint32_t>(rc));
        return true;
    }
    case ZB_JNI_HC_PopLocalFrame: {
        const JniBackend::Env env = call.env();
        if (state.user_frames == 0) fatal(env, "PopLocalFrame without a matching PushLocalFrame");
        const JniBackend::Ref result = ref(0);
        // The backend frees the frame's host references itself.
        state.locals.pop_frame();
        --state.user_frames;
        call.set(local(state, backend.pop_local_frame(env, result)));
        return true;
    }
    case ZB_JNI_HC_MonitorEnter:
        call.set(static_cast<std::uint32_t>(backend.monitor_enter(call.env(), ref(0))));
        return true;
    case ZB_JNI_HC_MonitorExit:
        call.set(static_cast<std::uint32_t>(backend.monitor_exit(call.env(), ref(0))));
        return true;
    case ZB_JNI_HC_Throw:
        call.set(static_cast<std::uint32_t>(backend.throw_exception(call.env(), ref(0))));
        return true;
    case ZB_JNI_HC_ThrowNew: {
        const JniBackend::Env env = call.env();
        const JniBackend::Ref cls = ref(0);
        const std::string message = call.arg(1) != 0 ? read_string(env, call.arg(1), name) : std::string();
        call.set(static_cast<std::uint32_t>(
            backend.throw_new(env, cls, call.arg(1) != 0 ? message.c_str() : nullptr)));
        return true;
    }
    case ZB_JNI_HC_ExceptionOccurred:
        call.set(local(state, backend.exception_occurred(call.env())));
        return true;
    case ZB_JNI_HC_ExceptionDescribe:
        backend.exception_describe(call.env());
        return true;
    case ZB_JNI_HC_ExceptionClear:
        backend.exception_clear(call.env());
        return true;
    case ZB_JNI_HC_ExceptionCheck:
        call.set(backend.exception_check(call.env()) ? 1 : 0);
        return true;
    case ZB_JNI_HC_FatalError: {
        const JniBackend::Env env = call.env();
        const std::string message = read_string(env, call.arg(0), name);
        log("guest FatalError: %s", message.c_str());
        runtime_report().note_jni_detail("guest-fatal-error", message, true);
        runtime_report().note_jni_detail("recent-calls", jni_recent_calls(), true);
        backend.fatal_error(env, message.c_str());
        std::abort();
    }
    default:
        return false;
    }
}

}  // namespace zb
