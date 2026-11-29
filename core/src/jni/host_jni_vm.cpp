// JavaVM host calls: GetEnv, AttachCurrentThread(AsDaemon), DetachCurrentThread.
#include "host_jni_internal.h"

#include <cstring>

#include "zb/log.h"

namespace zb {

namespace {

constexpr std::uint32_t kJniOk = 0;
constexpr std::uint32_t kJniErr = static_cast<std::uint32_t>(-1);
constexpr std::uint32_t kJniEversion = static_cast<std::uint32_t>(-3);

bool supported_attach_version(std::int32_t version) {
    return version == 0x00010001 || version == 0x00010002 || version == 0x00010004 || version == 0x00010006;
}

}  // namespace

bool HostJni::Impl::serve_vm(JniCall& call) {
    JniThread& state = call.state();
    const char* name = jni_host_call_name(call.index());
    switch (call.index()) {
    case ZB_JNI_HC_GetEnv:
        call.set(state.env != 0 ? state.guest_env : 0);
        return true;
    case ZB_JNI_HC_AttachCurrentThread: {
        bool freshly_attached = false;
        if (state.env == 0) {
            std::string thread_name;
            bool has_name = false;
            JniBackend::Ref group = 0;
            if (call.arg(1) != 0) {
                zb_jni_attach_args args;
                std::memcpy(&args, readable(0, call.arg(1), sizeof args, name), sizeof args);
                if (!supported_attach_version(args.version)) {
                    call.set(kJniEversion);
                    return true;
                }
                if (args.name != 0) {
                    thread_name = read_string(0, args.name, name);
                    has_name = true;
                }
                group = resolve(state, args.group, name);
            }
            const JniBackend::Env env =
                backend.attach_current_thread(call.arg(2) != 0, has_name ? thread_name.c_str() : nullptr, group);
            if (env == 0) {
                call.set(kJniErr);
                return true;
            }
            state.env = env;
            state.attached = true;
            state.attached_to_jvm = true;
            freshly_attached = true;
        }
        if (!ensure_guest_env(state)) {
            if (freshly_attached) {
                if (state.attached_to_jvm) (void)backend.detach_current_thread();
                state.env = 0;
                state.attached = false;
                state.attached_to_jvm = false;
            }
            call.set(kJniErr);
            return true;
        }
        const std::uint32_t guest_env = state.guest_env;
        std::memcpy(writable(state.env, call.arg(0), sizeof guest_env, name), &guest_env, sizeof guest_env);
        call.set(kJniOk);
        return true;
    }
    case ZB_JNI_HC_DetachCurrentThread: {
        if (!state.attached || state.native_depth != 0) {
            // Not attached through the guest, or detaching while Java code is on the stack.
            call.set(kJniErr);
            return true;
        }
        const JniBackend::Env old_env = state.env;
        if (old_env != 0) {
            // Release guest-created local references before detaching so a host thread that was
            // already attached to Android's JVM (and is therefore not JVM-detached below) does
            // not leak ART local references across guest attach/detach cycles.
            while (state.user_frames > 0) {
                state.locals.pop_frame();
                (void)backend.pop_local_frame(old_env, 0);
                --state.user_frames;
            }
            while (state.locals.frame_count() > 0) {
                for (const JniBackend::Ref ref : state.locals.pop_frame()) {
                    if (ref != 0) backend.delete_local_ref(old_env, ref);
                }
            }
        }
        const std::int32_t rc = state.attached_to_jvm ? backend.detach_current_thread() : 0;
        if (rc == 0) {
            const std::uint32_t old_guest_env = state.guest_env;
            state.locals = LocalHandles();
            state.user_frames = 0;
            state.guest_env = 0;
            state.env = 0;
            state.attached = false;
            state.attached_to_jvm = false;
            if (old_guest_env != 0) {
                GuestCall args;
                args.regs = {old_guest_env, 0, 0, 0};
                (void)invoke(state, api.free_env_fn, args);
            }
        }
        call.set(static_cast<std::uint32_t>(rc));
        return true;
    }
    default:
        return false;
    }
}

}  // namespace zb
