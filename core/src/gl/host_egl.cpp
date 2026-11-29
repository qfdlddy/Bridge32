#include "zb/host_egl.h"

#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "zb/egl_hostcalls.h"
#include "zb/guest_memory.h"
#include "zb/host_gl.h"
#include "zb/library_protocol.h"
#include "zb/log.h"
#include "zb/runtime_report.h"

namespace zb {

namespace {

// EGL errors are per-thread and sticky until eglGetError reads them. A call rejected here never
// reaches the driver, so its error is recorded on this side and shadows the driver's.
thread_local EGLint t_pending_error = kEglSuccess;

// The object class of handle argument `position` of `index`. Every EGL function that takes a
// display takes it first; the rest are listed by name. Manual cases pass their class explicitly
// through Call::handle_of, so only the generated cases need to be covered here.
EglObject argument_kind(std::uint32_t index, unsigned position) {
    if (position == 0) return EglObject::Display;
    if (index == ZB_EGL_HC_eglDestroyContext) return EglObject::Context;
    if (index == ZB_EGL_HC_eglMakeCurrent && position == 3) return EglObject::Context;
    return EglObject::Surface;
}

EglObject result_kind(std::uint32_t index) {
    if (index == ZB_EGL_HC_eglGetDisplay || index == ZB_EGL_HC_eglGetPlatformDisplay) {
        return EglObject::Display;
    }
    return EglObject::Surface;
}

const char* kind_name(EglObject kind) {
    switch (kind) {
    case EglObject::Display: return "display";
    case EglObject::Config: return "config";
    case EglObject::Context: return "context";
    case EglObject::Surface: return "surface";
    }
    return "object";
}

}  // namespace

EGLint egl_object_error(EglObject kind) {
    switch (kind) {
    case EglObject::Display: return kEglBadDisplay;
    case EglObject::Config: return kEglBadConfig;
    case EglObject::Context: return kEglBadContext;
    case EglObject::Surface: return kEglBadSurface;
    }
    return kEglBadParameter;
}

namespace {

struct EglShareRegistry {
    std::mutex mutex;
    std::unordered_map<std::uintptr_t, std::uint64_t> share_groups;
    std::unordered_map<std::uintptr_t, std::size_t> bound_refs;
    std::unordered_set<std::uintptr_t> pending_destroy;
    // Bit 63 marks allocated share-group IDs so they never collide with raw unregistered context pointers.
    std::uint64_t next_group_id = (1ULL << 63) | 1ULL;
};

EglShareRegistry& share_registry() {
    // Intentionally leaked process-lifetime singleton so thread_local destructors can safely
    // release bound contexts during process teardown without static destruction order issues.
    static auto* registry = new EglShareRegistry();
    return *registry;
}

struct ThreadBoundEglContext {
    std::uintptr_t current = 0;

    ~ThreadBoundEglContext() {
        const std::uintptr_t old_ctx = current;
        current = 0;
        if (old_ctx == 0) return;
        bool should_forget = false;
        {
            EglShareRegistry& reg = share_registry();
            std::lock_guard<std::mutex> lock(reg.mutex);
            const auto it = reg.bound_refs.find(old_ctx);
            if (it != reg.bound_refs.end()) {
                if (--it->second == 0) {
                    reg.bound_refs.erase(it);
                    if (reg.pending_destroy.erase(old_ctx) > 0) {
                        should_forget = true;
                    }
                }
            }
        }
        if (should_forget) {
            gl_forget_egl_context(old_ctx);
        }
    }
};

thread_local ThreadBoundEglContext t_bound_egl_ctx;

std::atomic<std::uint64_t> g_share_group_epoch{1};

}  // namespace

std::uint64_t egl_share_group_epoch() {
    return g_share_group_epoch.load(std::memory_order_acquire);
}

std::uint64_t egl_share_group_for(std::uintptr_t egl_ctx) {
    if (egl_ctx == 0) return 0;
    EglShareRegistry& reg = share_registry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    const auto found = reg.share_groups.find(egl_ctx);
    if (found != reg.share_groups.end()) return found->second;
    return static_cast<std::uint64_t>(egl_ctx);
}

bool egl_forget_context_share_group(std::uintptr_t egl_ctx, std::uint64_t& share_group_out,
                                    bool& group_empty_out) {
    if (egl_ctx == 0) {
        share_group_out = 0;
        group_empty_out = false;
        return false;
    }
    EglShareRegistry& reg = share_registry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    reg.pending_destroy.erase(egl_ctx);
    const auto found = reg.share_groups.find(egl_ctx);
    if (found == reg.share_groups.end()) {
        share_group_out = static_cast<std::uint64_t>(egl_ctx);
        group_empty_out = true;
        return false;
    }
    share_group_out = found->second;
    reg.share_groups.erase(found);
    g_share_group_epoch.fetch_add(1, std::memory_order_release);
    group_empty_out = true;
    for (const auto& [ctx, group] : reg.share_groups) {
        (void)ctx;
        if (group == share_group_out) {
            group_empty_out = false;
            break;
        }
    }
    return true;
}

std::uintptr_t egl_thread_bound_context() {
    return t_bound_egl_ctx.current;
}

HostEgl::Call::Call(HostEgl& host, GuestThread& thread, std::uint32_t index)
    : host_(host), thread_(thread), index_(index),
      regs_{thread.regs()[0], thread.regs()[1], thread.regs()[2], thread.regs()[3]} {
    // Capture arguments before installing the default zero result.
    thread_.regs()[0] = 0;
    thread_.regs()[1] = 0;
}

std::uint32_t HostEgl::Call::arg(unsigned position) {
    if (position < 4) return regs_[position];
    const std::uint64_t address =
        static_cast<std::uint64_t>(thread_.regs()[13]) + 4u * (position - 4u);
    if (address > UINT32_MAX) {
        fail(kEglBadParameter, "argument address overflowed the guest stack");
        return 0;
    }
    const std::uint8_t* source =
        host_.runtime().memory().host_ptr(static_cast<std::uint32_t>(address), 4, kPageRead);
    if (source == nullptr) {
        fail(kEglBadParameter, "argument is not on a readable guest stack");
        return 0;
    }
    std::uint32_t value;
    std::memcpy(&value, source, sizeof value);
    return value;
}

const void* HostEgl::Call::handle_of(unsigned position, EglObject kind) {
    const std::uint32_t handle = arg(position);
    if (!valid_) return nullptr;
    if (handle == 0) return nullptr;  // EGL_NO_DISPLAY / EGL_NO_CONTEXT / EGL_NO_SURFACE
    const std::optional<const void*> value = host_.lookup(handle, kind);
    if (!value) {
        char reason[64];
        std::snprintf(reason, sizeof reason, "unknown %s handle", kind_name(kind));
        fail(egl_object_error(kind), reason);
        return nullptr;
    }
    return *value;
}

const void* HostEgl::Call::resolve_handle(unsigned position) {
    return handle_of(position, argument_kind(index_, position));
}

void HostEgl::Call::set_handle(const void* value) { set_handle(value, result_kind(index_)); }

void HostEgl::Call::set_handle(const void* value, EglObject kind) {
    thread_.regs()[0] = host_.handle_for(value, kind);
}

void HostEgl::Call::fail(EGLint error, const char* reason) {
    if (!valid_) return;
    valid_ = false;
    host_.reject(*this, error, reason);
}

void HostEgl::reject(Call& call, EGLint error, const char* reason) {
    const char* name = "?";
    if (call.index() >= kEglHostCallFirst && call.index() <= kEglHostCallLast) {
        name = kEglHostCalls[call.index() - kEglHostCallFirst].name;
    }
    log("EGL %s rejected: %s", name, reason);
    t_pending_error = error;
    runtime_report().note_egl_error(name, static_cast<std::uint32_t>(error));
}

void HostEgl::note_client_version(const void* context, int major, int minor) {
    if (context == nullptr) return;
    if (major < 1 || major > 9 || minor < 0 || minor > 9) return;
    {
        std::lock_guard<std::mutex> lock(version_mutex_);
        client_versions_[context] = std::make_pair(major, minor);
        if (!max_client_version_ || major > max_client_version_->first ||
            (major == max_client_version_->first && minor > max_client_version_->second)) {
            max_client_version_ = std::make_pair(major, minor);
        }
    }
    // Bounded: the first eight contexts, so a device report can pair the pointer the guest's
    // version query saw with the request that created it.
    static std::atomic<unsigned> noted{0};
    const unsigned number = ++noted;
    if (number > 8) return;
    char detail[48];
    std::snprintf(detail, sizeof detail, "ctx=0x%x v=%d.%d", static_cast<unsigned>(
                      reinterpret_cast<std::uintptr_t>(context)),
                  major, minor);
    runtime_report().note_egl_object("context-version-" + std::to_string(number), detail);
}

void HostEgl::forget_client_version(const void* context) {
    if (context == nullptr) return;
    std::lock_guard<std::mutex> lock(version_mutex_);
    client_versions_.erase(context);
}

std::optional<std::pair<int, int>> HostEgl::client_version_of(const void* context) const {
    if (context == nullptr) return std::nullopt;
    std::lock_guard<std::mutex> lock(version_mutex_);
    const auto found = client_versions_.find(context);
    if (found == client_versions_.end()) return std::nullopt;
    return found->second;
}

std::optional<std::pair<int, int>> HostEgl::max_client_version() const {
    std::lock_guard<std::mutex> lock(version_mutex_);
    return max_client_version_;
}

void HostEgl::note_context_created(const void* display, const void* context, std::uint32_t handle,
                                   const void* share_context) {
    if (context == nullptr) return;
    const std::uintptr_t ctx_id = reinterpret_cast<std::uintptr_t>(context);
    const std::uintptr_t share_id = reinterpret_cast<std::uintptr_t>(share_context);
    {
        EglShareRegistry& reg = share_registry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        std::uint64_t group = 0;
        if (share_id != 0) {
            const auto found = reg.share_groups.find(share_id);
            if (found != reg.share_groups.end()) {
                group = found->second;
            } else {
                group = reg.next_group_id++;
                reg.share_groups[share_id] = group;
            }
        } else {
            group = reg.next_group_id++;
        }
        reg.share_groups[ctx_id] = group;
        reg.pending_destroy.erase(ctx_id);
        g_share_group_epoch.fetch_add(1, std::memory_order_release);
    }
    if (display != nullptr) {
        std::lock_guard<std::mutex> lock(mutex_);
        display_contexts_[display][context] = handle;
    }
}

void HostEgl::note_surface_created(const void* display, const void* surface, std::uint32_t handle) {
    if (display == nullptr || surface == nullptr) return;
    std::lock_guard<std::mutex> lock(mutex_);
    display_surfaces_[display][surface] = handle;
}

void HostEgl::note_surface_destroyed(const void* display, const void* surface) {
    if (display == nullptr || surface == nullptr) return;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto dpy_it = display_surfaces_.find(display);
    if (dpy_it != display_surfaces_.end()) {
        dpy_it->second.erase(surface);
    }
}

void HostEgl::note_context_destroyed(const void* display, const void* context) {
    if (context == nullptr) return;
    if (display != nullptr) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto dpy_it = display_contexts_.find(display);
        if (dpy_it != display_contexts_.end()) {
            dpy_it->second.erase(context);
        }
    }
    const std::uintptr_t ctx_id = reinterpret_cast<std::uintptr_t>(context);
    bool bound_somewhere = false;
    {
        EglShareRegistry& reg = share_registry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        const auto ref_it = reg.bound_refs.find(ctx_id);
        if (ref_it != reg.bound_refs.end() && ref_it->second > 0) {
            reg.pending_destroy.insert(ctx_id);
            bound_somewhere = true;
        }
    }
    if (bound_somewhere) return;
    // Also check driver-reported current context on this thread in case it was bound externally
    // (e.g. by Java GLSurfaceView or before HostEgl tracked eglMakeCurrent).
    if (backend_.eglGetCurrentContext() == context) {
        EglShareRegistry& reg = share_registry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        reg.pending_destroy.insert(ctx_id);
        if (t_bound_egl_ctx.current != ctx_id) {
            if (t_bound_egl_ctx.current != 0) {
                const auto old_it = reg.bound_refs.find(t_bound_egl_ctx.current);
                if (old_it != reg.bound_refs.end() && --old_it->second == 0) {
                    reg.bound_refs.erase(old_it);
                }
            }
            t_bound_egl_ctx.current = ctx_id;
            ++reg.bound_refs[ctx_id];
        }
        return;
    }
    gl_forget_egl_context(ctx_id);
}

void HostEgl::note_context_made_current(const void* context) {
    const std::uintptr_t new_ctx = reinterpret_cast<std::uintptr_t>(context);
    const std::uintptr_t old_ctx = t_bound_egl_ctx.current;
    if (old_ctx == new_ctx) return;
    t_bound_egl_ctx.current = new_ctx;
    bool should_forget_old = false;
    {
        EglShareRegistry& reg = share_registry();
        std::lock_guard<std::mutex> lock(reg.mutex);
        if (new_ctx != 0) {
            ++reg.bound_refs[new_ctx];
        }
        if (old_ctx != 0) {
            const auto it = reg.bound_refs.find(old_ctx);
            if (it != reg.bound_refs.end()) {
                if (--it->second == 0) {
                    reg.bound_refs.erase(it);
                    if (reg.pending_destroy.erase(old_ctx) > 0) {
                        should_forget_old = true;
                    }
                }
            }
        }
    }
    if (should_forget_old) {
        gl_forget_egl_context(old_ctx);
    }
}

void HostEgl::forget_display_objects(const void* display) {
    if (display == nullptr) return;
    std::vector<std::pair<const void*, std::uint32_t>> contexts;
    std::vector<std::uint32_t> surface_handles;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto ctx_it = display_contexts_.find(display);
        if (ctx_it != display_contexts_.end()) {
            contexts.reserve(ctx_it->second.size());
            for (const auto& entry : ctx_it->second) contexts.push_back(entry);
            display_contexts_.erase(ctx_it);
        }
        const auto surf_it = display_surfaces_.find(display);
        if (surf_it != display_surfaces_.end()) {
            surface_handles.reserve(surf_it->second.size());
            for (const auto& [_, handle] : surf_it->second) surface_handles.push_back(handle);
            display_surfaces_.erase(surf_it);
        }
    }
    for (const std::uint32_t handle : surface_handles) {
        forget_handle(handle);
    }
    for (const auto& [ctx, handle] : contexts) {
        forget_handle(handle);
        forget_client_version(ctx);
        note_context_destroyed(nullptr, ctx);
    }
}

std::uint32_t HostEgl::handle_for(const void* value, EglObject kind) {
    if (value == nullptr) return 0;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = by_value_.find(value);
    if (found != by_value_.end()) {
        const auto kind_it = kinds_.find(found->second);
        if (kind_it != kinds_.end() && kind_it->second == kind) {
            return found->second;
        }
        // Host address was recycled for a different EGL object kind; retire the stale mapping.
        objects_.remove(found->second);
        kinds_.erase(found->second);
        by_value_.erase(found);
    }
    const std::uint32_t handle = objects_.add(reinterpret_cast<std::uint64_t>(value));
    if (handle == 0) return 0;
    by_value_.emplace(value, handle);
    kinds_.emplace(handle, kind);
    return handle;
}

void HostEgl::forget_handle(std::uint32_t handle) {
    if (handle == 0) return;
    std::lock_guard<std::mutex> lock(mutex_);
    const std::optional<std::uint64_t> value = objects_.remove(handle);
    kinds_.erase(handle);
    if (value && *value != 0) {
        const void* ptr = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(*value));
        const auto it = by_value_.find(ptr);
        if (it != by_value_.end() && it->second == handle) by_value_.erase(it);
    }
}

const void* HostEgl::value_for(std::uint32_t handle) const {
    if (handle == 0) return nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    const std::optional<std::uint64_t> value = objects_.get(handle);
    if (!value) return nullptr;
    return reinterpret_cast<const void*>(static_cast<std::uintptr_t>(*value));
}

std::optional<const void*> HostEgl::lookup(std::uint32_t handle, EglObject kind) const {
    if (handle == 0) return static_cast<const void*>(nullptr);
    std::lock_guard<std::mutex> lock(mutex_);
    const std::optional<std::uint64_t> value = objects_.get(handle);
    if (!value || *value == 0) return std::nullopt;
    const auto known = kinds_.find(handle);
    if (known == kinds_.end() || known->second != kind) return std::nullopt;
    return reinterpret_cast<const void*>(static_cast<std::uintptr_t>(*value));
}

std::uint32_t HostEgl::stub_address(const std::string& name) {
    if (stubs_) return stubs_(name);
    // Search our own stub libraries FIRST so a guest library exporting a gl* variable/helper
    // (common in GLAD/GLEW loaders) cannot shadow the real stub in libGLESv2.so/libEGL.so.
    std::string error;
    for (const char* library : {"libEGL.so", "libGLESv2.so", "libGLESv1_CM.so"}) {
        std::uint32_t* slot = nullptr;
        if (std::strcmp(library, "libEGL.so") == 0) slot = &libegl_;
        else if (std::strcmp(library, "libGLESv2.so") == 0) slot = &libgles_;
        else slot = &libgles1_;
        std::uint32_t handle = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            handle = *slot;
        }
        if (handle == 0) {
            std::string load_error;
            handle = runtime_.load_library(library, ZB_GUEST_RTLD_NOW, load_error);
            if (handle == 0) {
                log("eglGetProcAddress: guest %s is not loadable: %s", library, load_error.c_str());
                continue;
            }
            std::lock_guard<std::mutex> lock(mutex_);
            *slot = handle;
        }
        const std::uint32_t address = runtime_.find_symbol(handle, name, error);
        if (address != 0) return address;
    }
    return 0;
}

std::optional<std::uint32_t> HostEgl::allocate_guest(std::size_t size) {
    if (size == 0 || size > UINT32_MAX) return std::nullopt;
    if (allocator_) return allocator_(size);
    GuestCall args;
    args.regs = {static_cast<std::uint32_t>(size), 0, 0, 0};
    const auto result = runtime_.call_on_current(runtime_.service_api().malloc_fn, args);
    if (!result || result->r0 == 0) return std::nullopt;
    return result->r0;
}

std::optional<std::uint32_t> HostEgl::cached_query_string(std::uint32_t display_handle,
                                                          EGLint name) const {
    const std::uint64_t key =
        (static_cast<std::uint64_t>(display_handle) << 32) | static_cast<std::uint32_t>(name);
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = query_string_cache_.find(key);
    if (found == query_string_cache_.end()) return std::nullopt;
    return found->second;
}

void HostEgl::cache_query_string(std::uint32_t display_handle, EGLint name, std::uint32_t address) {
    const std::uint64_t key =
        (static_cast<std::uint64_t>(display_handle) << 32) | static_cast<std::uint32_t>(name);
    std::lock_guard<std::mutex> lock(mutex_);
    query_string_cache_[key] = address;
}

std::optional<std::uint32_t> HostEgl::interned_query_string(const std::string& text) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = query_string_pool_.find(text);
    if (found == query_string_pool_.end()) return std::nullopt;
    return found->second;
}

void HostEgl::remember_query_string(const std::string& text, std::uint32_t address) {
    std::lock_guard<std::mutex> lock(mutex_);
    query_string_pool_.emplace(text, address);
}

void HostEgl::clear_query_strings(std::uint32_t display_handle) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = query_string_cache_.begin(); it != query_string_cache_.end();) {
        if ((it->first >> 32) == display_handle) {
            it = query_string_cache_.erase(it);
        } else {
            ++it;
        }
    }
}

#include "gen/egl_dispatch.inc"

namespace {

// The last EGL calls with their results. A guest that dies inside its own code usually died
// because an EGL call answered zero, and there is no logcat on the device.
constexpr std::size_t kRecentEglCalls = 24;
struct RecentEgl {
    std::atomic<std::uint32_t> index{0};
    std::atomic<std::uint32_t> result{0};
};
RecentEgl g_recent_egl[kRecentEglCalls];
std::atomic<std::uint64_t> g_recent_egl_next{0};

}  // namespace

std::string egl_recent_calls() {
    const std::uint64_t next = g_recent_egl_next.load(std::memory_order_relaxed);
    if (next == 0) return "(none)";
    const std::uint64_t first = next > kRecentEglCalls ? next - kRecentEglCalls : 0;
    std::string out;
    for (std::uint64_t i = first; i < next; ++i) {
        const std::uint32_t index = g_recent_egl[i % kRecentEglCalls].index.load(std::memory_order_relaxed);
        const std::uint32_t result = g_recent_egl[i % kRecentEglCalls].result.load(std::memory_order_relaxed);
        const std::uint32_t row = index - kEglHostCallFirst;
        const char* name = row < kEglHostCalls.size() ? kEglHostCalls[row].name : "?";
        char text[96];
        std::snprintf(text, sizeof text, "%s%s=0x%x", out.empty() ? "" : " ", name, result);
        out += text;
    }
    return out;
}

bool HostEgl::handle_host_call(std::uint32_t index, GuestThread& thread) {
    if (index < kEglHostCallFirst || index > kEglHostCallLast) return false;
    // A rejection never reaches the driver, so its error is served from here and takes
    // precedence over the driver's own sticky error.
    if (index == ZB_EGL_HC_eglGetError) {
        if (t_pending_error != kEglSuccess) {
            thread.regs()[0] = static_cast<std::uint32_t>(t_pending_error);
            thread.regs()[1] = 0;
            t_pending_error = kEglSuccess;
            return true;
        }
    } else {
        // Every non-eglGetError call clears any prior bridge-side rejection error so a
        // subsequent successful call is not shadowed by an earlier failure.
        t_pending_error = kEglSuccess;
    }
    const bool is_make_current = (index == ZB_EGL_HC_eglMakeCurrent);
    const bool is_release_thread = (index == ZB_EGL_HC_eglReleaseThread);
    const void* make_current_ctx = nullptr;
    bool make_current_ctx_valid = false;
    if (is_make_current) {
        gl_migrate_current_thread_mappings();
        const std::uint32_t ctx_handle = thread.regs()[3];
        if (ctx_handle == 0) {
            make_current_ctx = nullptr;
            make_current_ctx_valid = true;
        } else if (const auto resolved = lookup(ctx_handle, EglObject::Context)) {
            make_current_ctx = *resolved;
            make_current_ctx_valid = true;
        }
        runtime_report().note_egl_current(static_cast<std::uint64_t>(::syscall(SYS_gettid)));
        runtime_.bump_gl_epoch();
    } else if (is_release_thread) {
        gl_migrate_current_thread_mappings();
        runtime_report().note_egl_current(static_cast<std::uint64_t>(::syscall(SYS_gettid)));
        runtime_.bump_gl_epoch();
    }
    Call call(*this, thread, index);
    if (dispatch(call)) {
        if (is_make_current && make_current_ctx_valid && thread.regs()[0] != 0) {
            note_context_made_current(make_current_ctx);
        } else if (is_release_thread && thread.regs()[0] != 0) {
            note_context_made_current(nullptr);
        }
        const std::uint64_t slot = g_recent_egl_next.fetch_add(1, std::memory_order_relaxed) % kRecentEglCalls;
        g_recent_egl[slot].index.store(index, std::memory_order_relaxed);
        g_recent_egl[slot].result.store(thread.regs()[0], std::memory_order_relaxed);
        return true;
    }
    log("EGL host call index %u has no generated handler", index);
    return true;
}

}  // namespace zb
