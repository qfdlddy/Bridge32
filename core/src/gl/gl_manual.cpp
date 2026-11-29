#include "zb/host_gl.h"

#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "gl/frame_probe.h"
#include "gl/gl_diagnostics.h"
#include "gl/gl_manual.h"
#include "zb/gles1_hostcalls.h"
#include "zb/gl_hostcalls.h"
#include "zb/host_egl.h"
#include "zb/library_protocol.h"
#include "zb/log.h"
#include "zb/runtime_report.h"

namespace zb {

namespace {

constexpr GLenum kGlPackRowLength = 0x0D02;
constexpr GLenum kGlPackSkipRows = 0x0D03;
constexpr GLenum kGlPackSkipPixels = 0x0D04;
constexpr GLenum kGlPackAlignment = 0x0D05;
constexpr GLenum kGlUnpackRowLength = 0x0CF2;
constexpr GLenum kGlUnpackSkipRows = 0x0CF3;
constexpr GLenum kGlUnpackSkipPixels = 0x0CF4;
constexpr GLenum kGlUnpackAlignment = 0x0CF5;
constexpr GLenum kGlUnpackSkipImages = 0x806D;
constexpr GLenum kGlUnpackImageHeight = 0x806E;
constexpr GLenum kGlActiveUniforms = 0x8B86;
constexpr GLenum kGlActiveUniformMaxLength = 0x8B87;
constexpr GLenum kGlNumCompressedTextureFormats = 0x86A2;
constexpr GLenum kGlCompressedTextureFormats = 0x86A3;
constexpr GLenum kGlNumShaderBinaryFormats = 0x8DF9;
constexpr GLenum kGlShaderBinaryFormats = 0x8DF8;
constexpr GLenum kGlArrayBuffer = 0x8892;
constexpr GLenum kGlElementArrayBuffer = 0x8893;
constexpr GLenum kGlPixelPackBuffer = 0x88EB;
constexpr GLenum kGlPixelUnpackBuffer = 0x88EC;
constexpr GLenum kGlBufferMapPointer = 0x88BD;
constexpr GLenum kGlUniformBlockActiveUniforms = 0x8A42;
constexpr GLenum kGlUniformBlockActiveUniformIndices = 0x8A43;
// glMapBufferRange access bits.
constexpr GLbitfield kGlMapRead = 0x0001;
constexpr GLbitfield kGlMapWrite = 0x0002;
constexpr GLbitfield kGlMapInvalidateRange = 0x0004;
constexpr GLbitfield kGlMapInvalidateBuffer = 0x0008;
constexpr GLbitfield kGlMapFlushExplicit = 0x0010;

struct BufferMappingKey {
    std::uint64_t host_id = 0;
    std::uint64_t share_group = 0;  // EGL share group for bound buffers, or egl_ctx when bound == 0.
    std::uint32_t object = 0;       // GL buffer ID when is_buffer is true, else target enum.
    bool is_buffer = false;
    bool operator==(const BufferMappingKey&) const = default;
};

struct BufferMappingKeyHash {
    std::size_t operator()(const BufferMappingKey& k) const noexcept {
        std::uint64_t h = k.host_id * 11400714819323198485ULL;
        h ^= k.share_group + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= (static_cast<std::uint64_t>(k.object) << 1) | (k.is_buffer ? 1ULL : 0ULL);
        return static_cast<std::size_t>(h);
    }
};

struct SharedBufferKey {
    std::uint64_t share_group = 0;
    GLuint buffer_id = 0;
    bool operator==(const SharedBufferKey&) const = default;
};

struct SharedBufferKeyHash {
    std::size_t operator()(const SharedBufferKey& k) const noexcept {
        std::uint64_t h = k.share_group * 11400714819323198485ULL;
        h ^= static_cast<std::uint64_t>(k.buffer_id) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return static_cast<std::size_t>(h);
    }
};

struct BufferMapping {
    std::uint32_t guest = 0;
    std::uint8_t* data = nullptr;
    std::uint64_t length = 0;
    std::size_t capacity = 0;
    GLbitfield access = 0;
    GLintptr offset = 0;
    bool shadow_only = false;
    GlMapDiagnostic diagnostic;
    std::uint64_t host_id = 0;
    GLuint buffer_id = 0;
    std::uintptr_t egl_ctx = 0;
    std::uint64_t share_group = 0;
    std::weak_ptr<HostGl::MirrorPoolState> pool;
};

struct GlThreadState;
void migrate_local_mappings(GlThreadState& current);

struct GlThreadState {
    struct LocalMapping {
        BufferMappingKey key{};
        BufferMapping mapping;
    };

    struct ThreadMirrorBlock {
        std::uint32_t address = 0;
        std::size_t capacity = 0;
    };

    std::uint64_t owner_id = 0;
    std::weak_ptr<HostGl::MirrorPoolState> owner_pool;
    std::array<LocalMapping, 16> local_mappings{};
    std::size_t local_mapping_count = 0;
    std::vector<ThreadMirrorBlock> local_mirror_pool;
    std::size_t local_mirror_pool_bytes = 0;

    std::uint64_t ctx_egl_generation = UINT64_MAX;
    std::uint64_t ctx_evict_epoch = UINT64_MAX;
    std::uintptr_t cached_ctx_id = 0;
    bool observed_ctx_valid = false;
    std::uintptr_t observed_egl_ctx = 0;
    std::uint64_t observed_egl_gen = UINT64_MAX;
    std::uint64_t cached_share_group_epoch = 0;
    std::uintptr_t cached_share_group_ctx = 0;
    std::uint64_t cached_share_group = 0;
    bool share_group_valid = false;
    std::shared_ptr<GlContextState> active_ctx;

    struct BufferSizeCacheEntry {
        std::uint64_t epoch = 0;
        std::uint64_t share_group = 0;
        GLuint buffer_id = 0;
        bool has_size = false;
        std::uint64_t size = 0;
    };
    static constexpr std::size_t kBufferSizeCacheSlots = 16;
    std::array<BufferSizeCacheEntry, kBufferSizeCacheSlots> buffer_size_cache{};

    void recycle_to_pool() {
        if (local_mirror_pool.empty()) return;
        if (const auto pool = owner_pool.lock()) {
            if (pool->alive.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lock(pool->mutex);
                for (const auto& block : local_mirror_pool) {
                    if (pool->blocks.size() >= HostGl::kMaxMirrorPoolEntries ||
                        pool->bytes + block.capacity > HostGl::kMaxMirrorPoolBytes) {
                        break;
                    }
                    pool->blocks.push_back(HostGl::MirrorBlock{block.address, block.capacity});
                    pool->bytes += block.capacity;
                }
                pool->bytes_approx.store(pool->bytes, std::memory_order_relaxed);
            }
        }
        local_mirror_pool.clear();
        local_mirror_pool_bytes = 0;
    }

    ~GlThreadState() {
        migrate_local_mappings(*this);
        recycle_to_pool();
    }

    static constexpr std::size_t kCachedTextureUnits = 32;
    static constexpr std::size_t kCachedTextureTargets = 4;
    static constexpr std::size_t kCachedScalarStates = 11;

    struct ScalarStateEntry {
        std::array<std::uint32_t, 4> words{};
        bool known = false;
    };

    std::uint64_t filter_egl_generation = UINT64_MAX;
    std::uint64_t strings_egl_generation = UINT64_MAX;
    std::uint64_t sampled_egl_generation = UINT64_MAX;
    bool active_texture_known = false;
    GLenum active_texture = 0x84C0;
    bool current_program_known = false;
    GLuint current_program = 0;
    bool current_vao_known = false;
    std::uint32_t cap_known = 0;
    std::uint32_t cap_value = 0;
    std::array<ScalarStateEntry, kCachedScalarStates> scalar_states{};
    std::array<std::array<GLuint, kCachedTextureTargets>, kCachedTextureUnits> bound_textures{};
    std::array<std::uint8_t, kCachedTextureUnits> bound_texture_known{};

    void reset_dynamic_state_filter(std::uint64_t generation) {
        filter_egl_generation = generation;
        active_texture_known = false;
        current_program_known = false;
        current_vao_known = false;
        cap_known = 0;
        cap_value = 0;
        for (auto& entry : scalar_states) entry.known = false;
        bound_texture_known.fill(0);
    }

    void ensure_strings_epoch(std::uint64_t generation) {
        if (strings_egl_generation == generation) return;
        strings_egl_generation = generation;
        strings.clear();
        indexed_strings.clear();
        extensions.clear();
        extensions_known = false;
    }

    std::unordered_map<GLenum, std::uint32_t> strings;
    std::unordered_map<std::uint64_t, std::uint32_t> indexed_strings;
    // The driver's extensions minus the ones this bridge cannot serve, in driver order.
    std::vector<std::string> extensions;
    bool extensions_known = false;
};

constexpr GLenum kGlVersion = 0x1F02;
constexpr GLenum kGlExtensions = 0x1F03;
constexpr GLenum kGlMajorVersion = 0x821B;
constexpr GLenum kGlMinorVersion = 0x821C;
constexpr GLenum kGlNumExtensions = 0x821D;
constexpr GLenum kGlShadingLanguageVersion = 0x8B8C;

constexpr std::size_t kMaxTrackedContextsPerHost = 128;
constexpr std::size_t kMaxShadowedEboBytes = 4u << 20;
constexpr std::size_t kMaxTotalEboShadowBytes = 16u << 20;

struct HostGlStore {
    std::unordered_map<std::uintptr_t, std::shared_ptr<GlContextState>> contexts;
    std::unordered_map<SharedBufferKey, std::vector<std::uint8_t>, SharedBufferKeyHash> ebo_shadows;
    std::unordered_map<SharedBufferKey, std::uint64_t, SharedBufferKeyHash> buffer_sizes;
    std::size_t ebo_shadow_bytes = 0;
    std::atomic<std::uint32_t> ebo_shadow_count{0};
};

std::mutex g_context_store_mutex;
std::unordered_map<std::uint64_t, HostGlStore> g_host_stores;
std::atomic<std::uint64_t> g_context_evict_epoch{1};
constexpr std::size_t kEboShadowBitsetWords = 64;  // 4096 bits indexed by (buffer_id & 4095)
std::atomic<std::size_t> g_total_ebo_shadow_count{0};
std::atomic<bool> g_client_arrays_ever_seen{false};
std::array<std::atomic<std::uint64_t>, kEboShadowBitsetWords> g_ebo_shadow_bitset{};
std::atomic<std::size_t> g_total_buffer_size_count{0};
std::atomic<std::uint64_t> g_buffer_size_epoch{1};

// Extensions whose entry points this bridge does not serve. A driver advertises what the hardware
// can do, and an engine that reads an extension out of the string calls its functions without
// checking what eglGetProcAddress returned: Unity jumps straight into a null pointer that way.
// Dropping them from the string is what a driver without the extension already looks like.
constexpr std::string_view kUnsupportedExtensions[] = {
#define ZB_GL_UNSUPPORTED_EXTENSION(name) name,
#include "gen/gl_unsupported_extensions.inc"
#undef ZB_GL_UNSUPPORTED_EXTENSION
};

bool extension_served(std::string_view name) {
    // The generated list is sorted, so the lookup is a binary search.
    return !std::binary_search(std::begin(kUnsupportedExtensions), std::end(kUnsupportedExtensions), name);
}

// One bounded record of what the driver really advertises, written once per process the first time
// the extension list is read. An engine picks the GLES level it may use from these strings, and a
// name or a version this bridge does not serve sends it into entry points that have no guest
// symbol. Unity 5.x, for example, treats three desktop-ARB names as proof of compute support and
// then calls glGetProgramInterfaceiv. Recording the raw and the served form of each probe turns a
// "still crashes" run into an answer: the pair says whether the bridge's filter removed the name
// or whether the driver never had it and the guest decided something else.
void note_driver_probe(HostGl& host, const std::vector<std::string>& raw,
                       const std::vector<std::string>& served) {
    static std::atomic<bool> noted{false};
    bool expected = false;
    if (!noted.compare_exchange_strong(expected, true)) return;

    auto string = [&host](GLenum name) {
        const GLubyte* value = host.backend().glGetString(name);
        return value != nullptr ? std::string(reinterpret_cast<const char*>(value)) : std::string();
    };
    auto has = [](const std::vector<std::string>& list, const char* name) {
        return std::find(list.begin(), list.end(), name) != list.end() ? "yes" : "no";
    };

    runtime_report().note_gl_detail("driver-version", string(kGlVersion), false);
    runtime_report().note_gl_detail("driver-glsl", string(kGlShadingLanguageVersion), false);
    runtime_report().note_gl_detail(
        "driver-extensions",
        "raw=" + std::to_string(raw.size()) + " served=" + std::to_string(served.size()), false);
    static constexpr const char* kProbes[] = {
        "GL_ARB_compute_shader",
        "GL_ARB_shader_image_load_store",
        "GL_ARB_shader_storage_buffer_object",
        "GL_ANDROID_extension_pack_es31a",
    };
    for (const char* probe : kProbes) {
        runtime_report().note_gl_detail(std::string("probe-") + probe,
                                        std::string("raw=") + has(raw, probe) +
                                            " served=" + has(served, probe),
                                        false);
    }
}

thread_local GlThreadState t_state;

GlThreadState& state(const HostGl& host) {
    if (t_state.owner_id != host.id()) {
        migrate_local_mappings(t_state);
        t_state.recycle_to_pool();
        t_state = {};
        t_state.owner_id = host.id();
        t_state.owner_pool = host.mirror_pool_state();
    }
    return t_state;
}

std::shared_ptr<GlContextState> acquire_context_state(const HostGl& host, std::uintptr_t ctx_id) {
    if (ctx_id == 0 && host.has_egl_context_probe()) {
        return std::make_shared<GlContextState>();
    }
    std::lock_guard<std::mutex> lock(g_context_store_mutex);
    HostGlStore& store = g_host_stores[host.id()];
    const auto found = store.contexts.find(ctx_id);
    if (found != store.contexts.end()) return found->second;
    if (store.contexts.size() >= kMaxTrackedContextsPerHost) {
        auto victim = store.contexts.end();
        for (auto it = store.contexts.begin(); it != store.contexts.end(); ++it) {
            if (it->first != 0 && it->second.use_count() == 1) {
                victim = it;
                break;
            }
        }
        if (victim == store.contexts.end()) {
            for (auto it = store.contexts.begin(); it != store.contexts.end(); ++it) {
                if (it->first != 0) {
                    victim = it;
                    break;
                }
            }
        }
        if (victim != store.contexts.end()) store.contexts.erase(victim);
    }
    auto created = std::make_shared<GlContextState>();
    store.contexts.emplace(ctx_id, created);
    if (ctx_id != 0) host.note_context_seen();
    return created;
}

GlContextState& ctx_state(const HostGl& host) {
    GlThreadState& tls = state(host);
    const std::uint64_t gen = runtime_report().egl_current_generation();
    const std::uint64_t evict = g_context_evict_epoch.load(std::memory_order_acquire);
    if (__builtin_expect(tls.active_ctx != nullptr && tls.ctx_egl_generation == gen &&
                             tls.ctx_evict_epoch == evict &&
                             (!host.has_egl_context_probe() ||
                              (tls.observed_ctx_valid && tls.observed_egl_gen == gen &&
                               tls.cached_ctx_id == tls.observed_egl_ctx &&
                               tls.cached_ctx_id != 0)),
                         1)) {
        return *tls.active_ctx;
    }
    std::uintptr_t ctx_id = 0;
    if (host.has_egl_context_probe()) {
        if (tls.observed_ctx_valid && tls.observed_egl_gen == gen) {
            ctx_id = tls.observed_egl_ctx;
        } else {
            ctx_id = host.egl_context();
        }
    }
    if (tls.active_ctx != nullptr && tls.cached_ctx_id == ctx_id &&
        tls.ctx_evict_epoch == evict && !(ctx_id == 0 && host.has_egl_context_probe())) {
        tls.ctx_egl_generation = gen;
        return *tls.active_ctx;
    }
    tls.active_ctx = acquire_context_state(host, ctx_id);
    tls.cached_ctx_id = ctx_id;
    tls.ctx_egl_generation = gen;
    tls.ctx_evict_epoch = evict;
    if (host.multi_thread_gl_active() || host.multi_context_gl_active()) {
        migrate_local_mappings(tls);
    }
    return *tls.active_ctx;
}

// The driver's extensions this bridge can serve, in the order the driver lists them. GLES 3.0
// enumerates them one by one; a GLES 2.0 context has only the single space-separated string.
const std::vector<std::string>& served_extensions(HostGl& host) {
    GlThreadState& current = state(host);
    const std::uint64_t egl_gen = runtime_report().egl_current_generation();
    current.ensure_strings_epoch(egl_gen);
    if (current.extensions_known) return current.extensions;

    GLint count = 0;
    std::vector<std::string> raw;
    host.backend().glGetIntegerv(kGlNumExtensions, &count);
    if (count > 0) {
        current.extensions_known = true;
        for (GLint i = 0; i < count; ++i) {
            const GLubyte* entry = host.backend().glGetStringi(kGlExtensions, static_cast<GLuint>(i));
            if (entry == nullptr) continue;
            const std::string name(reinterpret_cast<const char*>(entry));
            raw.push_back(name);
            if (extension_served(name)) current.extensions.push_back(name);
        }
        note_driver_probe(host, raw, current.extensions);
        return current.extensions;
    }
    const GLubyte* all = host.backend().glGetString(kGlExtensions);
    if (all == nullptr) return current.extensions;
    current.extensions_known = true;
    std::string_view rest(reinterpret_cast<const char*>(all));
    while (!rest.empty()) {
        const std::size_t space = rest.find(' ');
        const std::string_view name = rest.substr(0, space);
        if (!name.empty()) {
            raw.emplace_back(name);
            if (extension_served(name)) current.extensions.emplace_back(name);
        }
        if (space == std::string_view::npos) break;
        rest.remove_prefix(space + 1);
    }
    note_driver_probe(host, raw, current.extensions);
    return current.extensions;
}

// Copies a host string into guest memory (reusing any prior guest allocation with identical
// content) and answers the call with its guest address.
std::uint32_t answer_with_string(HostGl& host, HostGl::Call& call, std::string_view text) {
    if (const auto existing = host.find_guest_string(text)) {
        call.set_result(*existing);
        return *existing;
    }
    const auto address = host.allocate_guest(text.size() + 1);
    std::uint8_t* destination =
        address ? host.runtime().memory().host_ptr(*address, text.size() + 1, kPageRead | kPageWrite) : nullptr;
    if (destination == nullptr) {
        host.reject(call, kGlOutOfMemory, "guest allocation for driver string failed");
        return 0;
    }
    std::memcpy(destination, text.data(), text.size());
    destination[text.size()] = 0;
    const std::uint32_t interned = host.intern_guest_string(text, *address);
    call.set_result(interned);
    return interned;
}


std::uint64_t uniform_components(GLenum type) {
    switch (type) {
    case 0x1404:  // GL_INT
    case 0x1405:  // GL_UNSIGNED_INT
    case 0x1406:  // GL_FLOAT
    case 0x8B56:  // GL_BOOL
    case 0x8B5E:  // GL_SAMPLER_2D
    case 0x8B5F:  // GL_SAMPLER_3D
    case 0x8B60:  // GL_SAMPLER_CUBE
    case 0x8B62:  // GL_SAMPLER_2D_SHADOW
    case 0x8DC1:  // GL_SAMPLER_2D_ARRAY
    case 0x8DC4:  // GL_SAMPLER_2D_ARRAY_SHADOW
    case 0x8DC5:  // GL_SAMPLER_CUBE_SHADOW
    case 0x8DCA:  // GL_INT_SAMPLER_2D
    case 0x8DCB:  // GL_INT_SAMPLER_3D
    case 0x8DCC:  // GL_INT_SAMPLER_CUBE
    case 0x8DCF:  // GL_INT_SAMPLER_2D_ARRAY
    case 0x8DD2:  // GL_UNSIGNED_INT_SAMPLER_2D
    case 0x8DD3:  // GL_UNSIGNED_INT_SAMPLER_3D
    case 0x8DD4:  // GL_UNSIGNED_INT_SAMPLER_CUBE
    case 0x8DD7:  // GL_UNSIGNED_INT_SAMPLER_2D_ARRAY
        return 1;
    case 0x8B50:  // GL_FLOAT_VEC2
    case 0x8B53:  // GL_INT_VEC2
    case 0x8B57:  // GL_BOOL_VEC2
    case 0x8DC6:  // GL_UNSIGNED_INT_VEC2
        return 2;
    case 0x8B51:  // GL_FLOAT_VEC3
    case 0x8B54:  // GL_INT_VEC3
    case 0x8B58:  // GL_BOOL_VEC3
    case 0x8DC7:  // GL_UNSIGNED_INT_VEC3
        return 3;
    case 0x8B52:  // GL_FLOAT_VEC4
    case 0x8B55:  // GL_INT_VEC4
    case 0x8B59:  // GL_BOOL_VEC4
    case 0x8DC8:  // GL_UNSIGNED_INT_VEC4
    case 0x8B5A:  // GL_FLOAT_MAT2
        return 4;
    case 0x8B65:  // GL_FLOAT_MAT2x3
    case 0x8B67:  // GL_FLOAT_MAT3x2
        return 6;
    case 0x8B66:  // GL_FLOAT_MAT2x4
    case 0x8B69:  // GL_FLOAT_MAT4x2
        return 8;
    case 0x8B5B:  // GL_FLOAT_MAT3
        return 9;
    case 0x8B68:  // GL_FLOAT_MAT3x4
    case 0x8B6A:  // GL_FLOAT_MAT4x3
        return 12;
    case 0x8B5C:  // GL_FLOAT_MAT4
        return 16;
    default:
        return 0;
    }
}

bool checked_multiply(std::uint64_t a, std::uint64_t b, std::uint64_t& result) {
    if (a != 0 && b > std::numeric_limits<std::uint64_t>::max() / a) return false;
    result = a * b;
    return true;
}

bool checked_add(std::uint64_t a, std::uint64_t b, std::uint64_t& result) {
    if (a > std::numeric_limits<std::uint64_t>::max() - b) return false;
    result = a + b;
    return true;
}

// Returns true for OpenGL ES 3.0+, false for ES 1.x/2.x, nullopt when GL_VERSION is unavailable.
std::optional<bool> is_gles3_or_higher(HostGl& host) {
    const GLubyte* raw = host.backend().glGetString(kGlVersion);
    if (raw == nullptr || raw[0] == '\0') return std::nullopt;
    std::string_view text(reinterpret_cast<const char*>(raw));
    constexpr std::string_view kPrefix = "OpenGL ES ";
    if (!text.starts_with(kPrefix)) return false;
    std::string_view rest = text.substr(kPrefix.size());
    std::size_t pos = 0;
    unsigned major = 0;
    while (pos < rest.size() && rest[pos] >= '0' && rest[pos] <= '9') {
        major = major * 10u + static_cast<unsigned>(rest[pos] - '0');
        ++pos;
    }
    if (pos == 0) return false;
    return major >= 3u;
}

// The OpenGL ES version this bridge may honestly report. The driver's own version is clamped down
// to it, because the bridge serves the GLES 2.0/3.0 entry points and advertising more makes
// engines call unbridged core functions. The floor is the version the guest itself asked for
// through eglCreateContext, so an engine that got an ES 3.1 context is not told 3.0: Unity 5.3
// compares 10 * major + minor against 30 (libunity.so+0x41c818) and exits with
// "PlayerInitEngineGraphics: GPU not supported" when a 3.1 build sees 3.0.
struct ReportedVersion {
    unsigned major = 3;
    unsigned minor = 0;
};

ReportedVersion reported_version_floor(HostGl& host) {
    ReportedVersion floor;
    const std::optional<std::pair<int, int>> requested = host.client_gles_version();
    if (!requested) return floor;
    const auto [major, minor] = *requested;
    if (major < 3 || minor < 0 || minor > 9) return floor;
    floor.major = static_cast<unsigned>(major);
    floor.minor = static_cast<unsigned>(minor);
    return floor;
}

std::string reported_version_text(const ReportedVersion& floor, bool glsl) {
    std::string text = std::to_string(floor.major);
    text.push_back('.');
    // GLSL ES writes its minor with two digits: 3.00, 3.10, 3.20.
    if (glsl && floor.minor < 10) text.push_back('0');
    text += std::to_string(floor.minor);
    return text;
}

// Clamps an "<prefix><major>.<minor>[...]" GL/GLSL version string down to the reported floor.
std::optional<std::string> clamp_version_prefix(std::string_view text, std::string_view prefix,
                                                const ReportedVersion& floor, bool glsl) {
    if (!text.starts_with(prefix)) return std::nullopt;
    std::string_view rest = text.substr(prefix.size());
    std::size_t pos = 0;
    unsigned major = 0;
    while (pos < rest.size() && rest[pos] >= '0' && rest[pos] <= '9') {
        major = major * 10u + static_cast<unsigned>(rest[pos] - '0');
        ++pos;
    }
    if (pos == 0 || pos >= rest.size() || rest[pos] != '.') return std::nullopt;
    ++pos;
    const std::size_t minor_start = pos;
    unsigned minor = 0;
    while (pos < rest.size() && rest[pos] >= '0' && rest[pos] <= '9') {
        minor = minor * 10u + static_cast<unsigned>(rest[pos] - '0');
        ++pos;
    }
    if (pos == minor_start) return std::nullopt;
    if (pos < rest.size() && rest[pos] != ' ' && rest[pos] != '\t') return std::nullopt;
    if (major < floor.major || (major == floor.major && minor <= floor.minor)) return std::nullopt;
    std::string out(prefix);
    out += reported_version_text(floor, glsl);
    out.append(rest.substr(pos));
    return out;
}

std::optional<std::string> clamp_gl_version_string(HostGl& host, GLenum name,
                                                   std::string_view text) {
    const ReportedVersion floor = reported_version_floor(host);
    if (name == kGlVersion) return clamp_version_prefix(text, "OpenGL ES ", floor, false);
    if (name == kGlShadingLanguageVersion) {
        return clamp_version_prefix(text, "OpenGL ES GLSL ES ", floor, true);
    }
    return std::nullopt;
}

// Bounded, once per process: what the driver said, the floor the bridge used and what the guest
// was told. A guest that still refuses its GPU can be read from this line alone.
void note_reported_version(HostGl& host, std::string_view reported) {
    static std::atomic<bool> noted{false};
    bool expected = false;
    if (!noted.compare_exchange_strong(expected, true)) return;
    const GLubyte* raw = host.backend().glGetString(kGlVersion);
    const std::string driver =
        raw != nullptr ? std::string(reinterpret_cast<const char*>(raw)) : std::string();
    const std::optional<std::pair<int, int>> probe = host.client_gles_version();
    std::string probe_text = "none";
    if (probe) {
        probe_text = std::to_string(probe->first) + "." + std::to_string(probe->second);
    }
    char context_text[32];
    std::snprintf(context_text, sizeof context_text, "0x%x",
                  static_cast<unsigned>(host.egl_context()));
    runtime_report().note_gl_detail(
        "version-floor",
        "driver=" + driver + " ctx=" + context_text + " probe=" + probe_text +
            " floor=" + reported_version_text(reported_version_floor(host), false) +
            " reported=" + std::string(reported),
        false);
}

template <typename T>
bool serve_pname(HostGl& host, HostGl::Call& call, void (GlBackend::*function)(GLenum, T*)) {
    const GLenum pname = call.scalar<GLenum>(0);
    if (pname == kGlNumExtensions) {
        // Must match what glGetStringi hands out, or the guest reads past the filtered list.
        T* data = call.pointer<T>(1, 1, kPageRead | kPageWrite);
        if (!call.valid()) return true;
        if (data == nullptr) {
            call.fail(kGlInvalidValue, "parameter output pointer is null");
            return true;
        }
        *data = static_cast<T>(served_extensions(host).size());
        return true;
    }
    const std::uint64_t count = gl_pname_count(host.backend(), pname);
    T* data = call.pointer<T>(1, count, kPageRead | kPageWrite);
    if (!call.valid()) return true;
    if (data == nullptr && count > 0) {
        call.fail(kGlInvalidValue, "parameter output pointer is null");
        return true;
    }
    (host.backend().*function)(pname, data);
    if (data != nullptr) {
        const ReportedVersion floor = reported_version_floor(host);
        if (pname == kGlMajorVersion && *data > static_cast<T>(floor.major)) {
            const auto es3 = is_gles3_or_higher(host);
            if (!es3 || *es3) *data = static_cast<T>(floor.major);
        } else if (pname == kGlMinorVersion && *data > static_cast<T>(floor.minor)) {
            const auto es3 = is_gles3_or_higher(host);
            if (es3.has_value()) {
                if (*es3) *data = static_cast<T>(floor.minor);
            } else {
                GLint major = 0;
                host.backend().glGetIntegerv(kGlMajorVersion, &major);
                if (major >= static_cast<GLint>(floor.major)) *data = static_cast<T>(floor.minor);
            }
        }
    }
    return true;
}

std::optional<std::uint64_t> gl_pixel_element_bytes(GLenum format, GLenum type) {
    std::uint64_t components = 0;
    switch (format) {
    case 0x1901:  // GL_STENCIL_INDEX
    case 0x1902:  // GL_DEPTH_COMPONENT
    case 0x1903:  // GL_RED
    case 0x1906:  // GL_ALPHA
    case 0x1909:  // GL_LUMINANCE
    case 0x84F9:  // GL_DEPTH_STENCIL
    case 0x8D94:  // GL_RED_INTEGER
        components = 1;
        break;
    case 0x190A:  // GL_LUMINANCE_ALPHA
    case 0x8227:  // GL_RG
    case 0x8228:  // GL_RG_INTEGER
        components = 2;
        break;
    case 0x1907:  // GL_RGB
    case 0x8D98:  // GL_RGB_INTEGER
        components = 3;
        break;
    case 0x1908:  // GL_RGBA
    case 0x80E1:  // GL_BGRA_EXT (EXT_texture_format_BGRA8888, used by old NME/lime builds)
    case 0x8D99:  // GL_RGBA_INTEGER
        components = 4;
        break;
    default:
        return std::nullopt;
    }

    // A packed type fixes the whole pixel size and pairs with one or two formats only.
    struct PackedType {
        GLenum type;
        std::uint64_t bytes;
        GLenum format;
        GLenum other_format;
    };
    static constexpr PackedType kPacked[] = {
        {0x8363, 2, 0x1907, 0},       // GL_UNSIGNED_SHORT_5_6_5 with GL_RGB
        {0x8033, 2, 0x1908, 0},       // GL_UNSIGNED_SHORT_4_4_4_4 with GL_RGBA
        {0x8034, 2, 0x1908, 0},       // GL_UNSIGNED_SHORT_5_5_5_1 with GL_RGBA
        {0x8368, 4, 0x1908, 0x8D99},  // GL_UNSIGNED_INT_2_10_10_10_REV, also RGBA_INTEGER
        {0x8C3B, 4, 0x1907, 0},       // GL_UNSIGNED_INT_10F_11F_11F_REV with GL_RGB
        {0x8C3E, 4, 0x1907, 0},       // GL_UNSIGNED_INT_5_9_9_9_REV with GL_RGB
        {0x84FA, 4, 0x84F9, 0},       // GL_UNSIGNED_INT_24_8 with GL_DEPTH_STENCIL
        {0x8DAD, 8, 0x84F9, 0},       // GL_FLOAT_32_UNSIGNED_INT_24_8_REV with GL_DEPTH_STENCIL
    };
    for (const PackedType& packed : kPacked) {
        if (packed.type != type) continue;
        if (packed.format != format && packed.other_format != format) return std::nullopt;
        return packed.bytes;
    }

    std::uint64_t component_bytes = 0;
    switch (type) {
    case 0x1400:  // GL_BYTE
    case 0x1401:  // GL_UNSIGNED_BYTE
        component_bytes = 1;
        break;
    case 0x1402:  // GL_SHORT
    case 0x1403:  // GL_UNSIGNED_SHORT
    case 0x140B:  // GL_HALF_FLOAT
    // OES_texture_half_float gave the same type a different number, and engines still use it:
    // Unity 4.5 probes for half-float support by uploading an 8x8 texture with it.
    case 0x8D61:  // GL_HALF_FLOAT_OES
        component_bytes = 2;
        break;
    case 0x1404:  // GL_INT
    case 0x1405:  // GL_UNSIGNED_INT
    case 0x1406:  // GL_FLOAT
        component_bytes = 4;
        break;
    default:
        return std::nullopt;
    }
    return components * component_bytes;
}

bool gl_pixel_byte_range(GLenum format, GLenum type, GLsizei width, GLsizei height, GLsizei depth,
                         bool is_3d, const GlPixelStore& store, std::uint64_t& start_offset,
                         std::uint64_t& end_offset) {
    if (width < 0 || height < 0 || depth < 0 ||
        (store.alignment != 1 && store.alignment != 2 && store.alignment != 4 &&
         store.alignment != 8) ||
        store.row_length < 0 || store.skip_rows < 0 || store.skip_pixels < 0 ||
        store.image_height < 0 || store.skip_images < 0) {
        return false;
    }
    const auto bpp_opt = gl_pixel_element_bytes(format, type);
    if (!bpp_opt) return false;
    const std::uint64_t bpp = *bpp_opt;

    if (width == 0 || height == 0 || depth == 0) {
        start_offset = 0;
        end_offset = 0;
        return true;
    }

    const std::uint64_t pixels_per_row =
        store.row_length > 0 ? static_cast<std::uint64_t>(store.row_length)
                             : static_cast<std::uint64_t>(width);
    std::uint64_t row_bytes = 0;
    std::uint64_t stride_unaligned = 0;
    if (!checked_multiply(static_cast<std::uint64_t>(width), bpp, row_bytes) ||
        !checked_multiply(pixels_per_row, bpp, stride_unaligned)) {
        return false;
    }
    const std::uint64_t align = static_cast<std::uint64_t>(store.alignment);
    if (stride_unaligned > std::numeric_limits<std::uint64_t>::max() - (align - 1)) return false;
    const std::uint64_t row_stride = (stride_unaligned + align - 1) & ~(align - 1);

    std::uint64_t skip_px_bytes = 0;
    std::uint64_t skip_row_bytes = 0;
    std::uint64_t base_offset = 0;
    if (!checked_multiply(static_cast<std::uint64_t>(store.skip_pixels), bpp, skip_px_bytes) ||
        !checked_multiply(static_cast<std::uint64_t>(store.skip_rows), row_stride, skip_row_bytes) ||
        !checked_add(skip_row_bytes, skip_px_bytes, base_offset)) {
        return false;
    }

    std::uint64_t last_row_offset = 0;
    if (!checked_multiply(static_cast<std::uint64_t>(height - 1), row_stride, last_row_offset)) {
        return false;
    }

    std::uint64_t span = 0;
    if (is_3d) {
        const std::uint64_t rows_per_image =
            store.image_height > 0 ? static_cast<std::uint64_t>(store.image_height)
                                   : static_cast<std::uint64_t>(height);
        std::uint64_t image_stride = 0;
        std::uint64_t skip_img_bytes = 0;
        std::uint64_t last_img_offset = 0;
        std::uint64_t img_and_row = 0;
        if (!checked_multiply(rows_per_image, row_stride, image_stride) ||
            !checked_multiply(static_cast<std::uint64_t>(store.skip_images), image_stride,
                              skip_img_bytes) ||
            !checked_add(base_offset, skip_img_bytes, base_offset) ||
            !checked_multiply(static_cast<std::uint64_t>(depth - 1), image_stride,
                              last_img_offset) ||
            !checked_add(last_img_offset, last_row_offset, img_and_row) ||
            !checked_add(img_and_row, row_bytes, span)) {
            return false;
        }
    } else {
        if (!checked_add(last_row_offset, row_bytes, span)) return false;
    }

    if (!checked_add(base_offset, span, end_offset)) return false;
    start_offset = base_offset;
    return true;
}

// The pixel argument of a texture or read-back call. With a GLES 3.0 pixel buffer object bound
// the argument is a byte offset into that buffer and is passed through untouched; otherwise it is
// a guest address whose whole image (accounting for GLES 3.0 pack/unpack row_length, skip_*,
// image_height, alignment) must be accessible.
bool pixel_pointer(HostGl& host, HostGl::Call& call, bool pack, GLenum format, GLenum type,
                   GLsizei width, GLsizei height, GLsizei depth, bool is_3d,
                   unsigned position, std::uint8_t permission, void*& out) {
    if (host.pixel_buffer(pack) != 0) {
        out = reinterpret_cast<void*>(static_cast<std::uintptr_t>(call.arg(position)));
        return call.valid();
    }
    const std::uint32_t address = call.arg(position);
    if (!call.valid()) return false;
    if (address == 0) {
        // Null pixels pointer (e.g. glTexImage2D allocating storage without initial upload)
        // never dereferences guest memory.
        out = nullptr;
        return true;
    }
    const GlContextState& ctx = ctx_state(host);
    const GlPixelStore& store = pack ? ctx.pack_store : ctx.unpack_store;
    std::uint64_t start_offset = 0;
    std::uint64_t end_offset = 0;
    if (!gl_pixel_byte_range(format, type, width, height, depth, is_3d, store, start_offset,
                             end_offset)) {
        // Naming the pair is the whole point: a rejected upload is a texture that stays black,
        // and which format and type were refused decides what to add. Orange Roulette's black
        // screen was one such pair (GL_BGRA_EXT), found the same way.
        char reason[160];
        std::snprintf(reason, sizeof reason,
                      "pixel format 0x%x type 0x%x %dx%dx%d alignment %d rowlen %d is not accepted",
                      static_cast<unsigned>(format), static_cast<unsigned>(type), width, height,
                      depth, static_cast<int>(store.alignment), static_cast<int>(store.row_length));
        call.fail(kGlInvalidValue, reason);
        return false;
    }
    if (end_offset > start_offset) {
        std::uint64_t range_start = 0;
        std::uint64_t range_end = 0;
        if (!checked_add(static_cast<std::uint64_t>(address), start_offset, range_start) ||
            !checked_add(static_cast<std::uint64_t>(address), end_offset, range_end) ||
            range_start >= kGuestSpaceSize || range_end > kGuestSpaceSize ||
            host.runtime().memory().host_ptr(static_cast<std::uint32_t>(range_start),
                                             range_end - range_start, permission) == nullptr) {
            call.fail(kGlInvalidValue, "pixel buffer range is outside accessible guest memory");
            return false;
        }
    }
    out = host.runtime().memory().base() + address;
    return true;
}

const GLchar* guest_string(HostGl& host, HostGl::Call& call, std::uint32_t address) {
    constexpr std::uint64_t kMaxGuestString = 64u << 20;
    if (address == 0) {
        call.fail(kGlInvalidValue, "string pointer is null");
        return nullptr;
    }
    std::uint64_t scanned = 0;
    while (scanned < kMaxGuestString) {
        const std::uint64_t current = static_cast<std::uint64_t>(address) + scanned;
        if (current >= kGuestSpaceSize) break;
        const std::uint64_t page_left = kPageSize - (current & kPageMask);
        const std::uint64_t chunk = std::min({page_left, kMaxGuestString - scanned,
                                              kGuestSpaceSize - current});
        const std::uint8_t* data = host.runtime().memory().host_ptr(
            static_cast<std::uint32_t>(current), chunk, kPageRead);
        if (data == nullptr) break;
        if (std::memchr(data, 0, static_cast<std::size_t>(chunk)) != nullptr) {
            return reinterpret_cast<const GLchar*>(host.runtime().memory().base() + address);
        }
        scanned += chunk;
    }
    call.fail(kGlInvalidValue, "string is unreadable or not terminated within 64 MiB");
    return nullptr;
}

std::uint64_t attribute_component_bytes(GLenum type) {
    switch (type) {
    case 0x1400:  // GL_BYTE
    case 0x1401:  // GL_UNSIGNED_BYTE
        return 1;
    case 0x1402:  // GL_SHORT
    case 0x1403:  // GL_UNSIGNED_SHORT
        return 2;
    case 0x140B:  // GL_HALF_FLOAT
        return 2;
    case 0x1404:  // GL_INT
    case 0x1405:  // GL_UNSIGNED_INT
    case 0x1406:  // GL_FLOAT
    case 0x140C:  // GL_FIXED
        return 4;
    default:
        return 0;
    }
}

// The byte width of one index of a glDrawElements-family type, or 0 when the type is invalid.
std::uint64_t element_index_bytes(GLenum type) {
    switch (type) {
    case 0x1401:  // GL_UNSIGNED_BYTE
        return 1;
    case 0x1403:  // GL_UNSIGNED_SHORT
        return 2;
    case 0x1405:  // GL_UNSIGNED_INT (GLES 3.0)
        return 4;
    default:
        return 0;
    }
}

bool validate_client_vertex_range(HostGl& host, HostGl::Call& call, GLint size, GLenum type,
                                  GLsizei stride_param, std::uint32_t guest_pointer,
                                  std::uint64_t first, std::uint64_t last) {
    const std::uint64_t component = attribute_component_bytes(type);
    if (size < 1 || size > 4 || component == 0 || stride_param < 0) {
        call.fail(kGlInvalidOperation, "client vertex attribute layout is invalid");
        return false;
    }
    const std::uint64_t element = static_cast<std::uint64_t>(size) * component;
    const std::uint64_t stride = stride_param == 0
                                     ? element
                                     : static_cast<std::uint64_t>(stride_param);
    std::uint64_t first_offset = 0;
    std::uint64_t last_offset = 0;
    if (!checked_multiply(first, stride, first_offset) ||
        !checked_multiply(last, stride, last_offset) ||
        last_offset > std::numeric_limits<std::uint64_t>::max() - element) {
        call.fail(kGlInvalidOperation, "client vertex attribute range overflowed");
        return false;
    }
    const std::uint64_t range_start = static_cast<std::uint64_t>(guest_pointer) + first_offset;
    const std::uint64_t range_end =
        static_cast<std::uint64_t>(guest_pointer) + last_offset + element;
    if (range_start >= kGuestSpaceSize || range_end > kGuestSpaceSize ||
        range_end < range_start ||
        host.runtime().memory().host_ptr(static_cast<std::uint32_t>(range_start),
                                         range_end - range_start, kPageRead) == nullptr) {
        call.fail(kGlInvalidOperation, "client vertex attribute range is unreadable");
        return false;
    }
    return true;
}

bool validate_gl1_client_arrays(HostGl& host, HostGl::Call& call, const GlContextState& current,
                                std::uint64_t first, std::uint64_t last) {
    if (current.gl1_client_mask == 0) return true;
    const auto check = [&](const GlContextState::Gl1ClientArray& arr) -> bool {
        if (!GlContextState::is_gl1_client_array(arr)) return true;
        if (!arr.defined || arr.guest_pointer == 0) {
            call.fail(kGlInvalidOperation, "enabled GLES 1.1 client array pointer is null");
            return false;
        }
        return validate_client_vertex_range(host, call, arr.size, arr.type, arr.stride,
                                            arr.guest_pointer, first, last);
    };
    if ((current.gl1_client_mask & (1u << 0)) != 0 && !check(current.gl1_vertex)) return false;
    if ((current.gl1_client_mask & (1u << 1)) != 0 && !check(current.gl1_normal)) return false;
    if ((current.gl1_client_mask & (1u << 2)) != 0 && !check(current.gl1_color)) return false;
    if ((current.gl1_client_mask & (1u << 3)) != 0 && !check(current.gl1_point_size)) return false;
    std::uint32_t tex_mask = current.gl1_client_mask >> 4;
    while (tex_mask != 0) {
        const auto unit = static_cast<std::size_t>(std::countr_zero(tex_mask));
        tex_mask &= (tex_mask - 1u);
        if (unit < GlContextState::kGl1TexCoordUnits && !check(current.gl1_texcoords[unit])) {
            return false;
        }
    }
    return true;
}

bool materialize_client_arrays(HostGl& host, HostGl::Call& call, std::uint64_t first,
                               std::uint64_t last, GLsizei instancecount = 1) {
    struct MaterializedAttribute {
        GLuint index;
        const GlContextState::Attribute* attribute;
        const void* pointer;
    };

    GlContextState& current = ctx_state(host);
    // Validate GLES 1.1 fixed-function client arrays if any are enabled.
    if (__builtin_expect(current.gl1_client_mask != 0, 0)) {
        if (!g_client_arrays_ever_seen.load(std::memory_order_relaxed)) {
            g_client_arrays_ever_seen.store(true, std::memory_order_release);
        }
        if (!validate_gl1_client_arrays(host, call, current, first, last)) return false;
    }
    // Common GLES3 VBO path: zero client arrays enabled, skip scanning attributes completely.
    if (current.fast_client_mask == 0 && current.overflow_client_count == 0) return true;
    if (!g_client_arrays_ever_seen.load(std::memory_order_relaxed)) {
        g_client_arrays_ever_seen.store(true, std::memory_order_release);
    }

    std::array<MaterializedAttribute, GlContextState::kFastAttributeCount> stack_items{};
    std::size_t stack_count = 0;
    std::vector<MaterializedAttribute> heap_items;
    const auto collect = [&](GLuint index, const GlContextState::Attribute& attribute) -> bool {
        std::uint64_t attr_first = first;
        std::uint64_t attr_last = last;
        if (attribute.divisor > 0) {
            attr_first = 0;
            attr_last = (static_cast<std::uint64_t>(instancecount) - 1u) /
                        static_cast<std::uint64_t>(attribute.divisor);
        }
        if (!validate_client_vertex_range(host, call, attribute.size, attribute.type,
                                          attribute.stride, attribute.guest_pointer, attr_first,
                                          attr_last)) {
            return false;
        }
        const void* pointer = host.runtime().memory().base() + attribute.guest_pointer;
        if (current.overflow_client_count == 0 && stack_count < stack_items.size()) {
            stack_items[stack_count++] = {index, &attribute, pointer};
        } else {
            if (heap_items.empty() && stack_count > 0) {
                heap_items.assign(stack_items.begin(), stack_items.begin() + stack_count);
                stack_count = 0;
            }
            heap_items.push_back({index, &attribute, pointer});
        }
        return true;
    };

    std::uint16_t mask = current.fast_client_mask;
    while (mask != 0) {
        const auto bit = static_cast<GLuint>(std::countr_zero(mask));
        mask &= static_cast<std::uint16_t>(mask - 1);
        if (!collect(bit, current.fast_attributes[bit])) return false;
    }
    if (current.overflow_client_count != 0) {
        for (const auto& [index, attribute] : current.overflow_attributes) {
            if (!GlContextState::is_client_array(attribute)) continue;
            if (!collect(index, attribute)) return false;
        }
    }

    const MaterializedAttribute* items = heap_items.empty() ? stack_items.data() : heap_items.data();
    const std::size_t item_count = heap_items.empty() ? stack_count : heap_items.size();
    const bool rebound = item_count != 0 && current.array_buffer != 0;
    if (rebound) host.backend().glBindBuffer(kGlArrayBuffer, 0);
    for (std::size_t i = 0; i < item_count; ++i) {
        const auto& item = items[i];
        if (item.attribute->integer) {
            host.backend().glVertexAttribIPointer(item.index, item.attribute->size,
                                                  item.attribute->type, item.attribute->stride,
                                                  item.pointer);
        } else {
            host.backend().glVertexAttribPointer(
                item.index, item.attribute->size, item.attribute->type,
                item.attribute->normalized, item.attribute->stride, item.pointer);
        }
    }
    if (rebound) host.backend().glBindBuffer(kGlArrayBuffer, current.array_buffer);
    return true;
}

}  // namespace

std::uint64_t gl_pname_count(GlBackend& backend, GLenum pname) {
    switch (pname) {
    case 0x846D:  // GL_ALIASED_POINT_SIZE_RANGE
    case 0x846E:  // GL_ALIASED_LINE_WIDTH_RANGE
    case 0x0B70:  // GL_DEPTH_RANGE
    case 0x0D3A:  // GL_MAX_VIEWPORT_DIMS
        return 2;
    case 0x8005:  // GL_BLEND_COLOR
    case 0x0C22:  // GL_COLOR_CLEAR_VALUE
    case 0x0C23:  // GL_COLOR_WRITEMASK
    case 0x0C10:  // GL_SCISSOR_BOX
    case 0x0BA2:  // GL_VIEWPORT
        return 4;
    case 0x821B:  // GL_MAJOR_VERSION
    case 0x821C:  // GL_MINOR_VERSION
    case 0x821D:  // GL_NUM_EXTENSIONS
        return 1;
    // GLES 1.1 sizes. These pnames do not exist in GLES 2.0, so adding them cannot change an
    // ES2 result; without them glGetFloatv(GL_MODELVIEW_MATRIX) would validate four bytes and
    // let the driver write 64 into guest memory.
    case 0x0BA6:  // GL_MODELVIEW_MATRIX
    case 0x0BA7:  // GL_PROJECTION_MATRIX
    case 0x0BA8:  // GL_TEXTURE_MATRIX
    case 0x898D:  // GL_MODELVIEW_MATRIX_FLOAT_AS_INT_BITS_OES
    case 0x898E:  // GL_PROJECTION_MATRIX_FLOAT_AS_INT_BITS_OES
    case 0x898F:  // GL_TEXTURE_MATRIX_FLOAT_AS_INT_BITS_OES
        return 16;
    case 0x0B02:  // GL_CURRENT_NORMAL
    case 0x8129:  // GL_POINT_DISTANCE_ATTENUATION
        return 3;
    case 0x0B00:  // GL_CURRENT_COLOR
    case 0x0B03:  // GL_CURRENT_TEXTURE_COORDS
    case 0x0B53:  // GL_LIGHT_MODEL_AMBIENT
    case 0x0B66:  // GL_FOG_COLOR
        return 4;
    case 0x0B12:  // GL_POINT_SIZE_RANGE
    case 0x0B22:  // GL_SMOOTH_LINE_WIDTH_RANGE
        return 2;
    case kGlCompressedTextureFormats:
    case kGlShaderBinaryFormats:
    case 0x87FF: {  // GL_PROGRAM_BINARY_FORMATS
        GLint count = 0;
        const GLenum num_pname = pname == kGlCompressedTextureFormats ? kGlNumCompressedTextureFormats
                                 : pname == kGlShaderBinaryFormats    ? kGlNumShaderBinaryFormats
                                                                      : static_cast<GLenum>(0x87FE);
        backend.glGetIntegerv(num_pname, &count);
        return count > 0 ? static_cast<std::uint64_t>(count) : 0;
    }
    default: {
        static std::mutex mutex;
        static std::unordered_set<GLenum> logged;
        std::lock_guard<std::mutex> lock(mutex);
        if (logged.insert(pname).second) {
            log("GLES pname 0x%x assumed to have one result element", pname);
        }
        return 1;
    }
    }
}

std::optional<std::uint64_t> gl_pixel_bytes(GLenum format, GLenum type, GLsizei width,
                                            GLsizei height, GLint alignment) {
    GlPixelStore store{};
    store.alignment = alignment;
    std::uint64_t start_offset = 0;
    std::uint64_t end_offset = 0;
    if (!gl_pixel_byte_range(format, type, width, height, 1, false, store, start_offset,
                             end_offset)) {
        return std::nullopt;
    }
    return end_offset;
}

void HostGl::sync_external_egl_context() {
    if (!egl_context_probe_) return;
    const std::uintptr_t cur = egl_context_probe_();
    GlThreadState& tls = state(*this);
    const std::uint64_t gen = runtime_report().egl_current_generation();
    if (!tls.observed_ctx_valid) {
        tls.observed_ctx_valid = true;
        tls.observed_egl_ctx = cur;
        tls.observed_egl_gen = gen;
        return;
    }
    if (__builtin_expect(tls.observed_egl_ctx == cur, 1)) {
        tls.observed_egl_gen = gen;
        return;
    }
    tls.observed_egl_ctx = cur;
    if (tls.ctx_egl_generation == gen || cur != egl_thread_bound_context()) {
        runtime_report().note_egl_current(static_cast<std::uint64_t>(::syscall(SYS_gettid)));
        runtime_.bump_gl_epoch();
    }
    tls.observed_egl_gen = runtime_report().egl_current_generation();
    tls.filter_egl_generation = UINT64_MAX;
    tls.ctx_egl_generation = UINT64_MAX;
    tls.strings_egl_generation = UINT64_MAX;
    tls.share_group_valid = false;
    migrate_local_mappings(tls);
}

void HostGl::sync_external_egl_context_fast(std::uint64_t& egl_generation) {
    if (!egl_context_probe_) return;
    GlThreadState& tls = state(*this);
    // When this thread's EGLContext was bound through HostEgl (not an external Java
    // GLSurfaceView) and matches our last observed context at the same egl_current_generation,
    // skip the per-call eglGetCurrentContext() probe on the fast path. Carrier::call entry
    // (via flush_batch) and handle_host_call still probe unconditionally.
    if (__builtin_expect(tls.observed_ctx_valid && tls.observed_egl_gen == egl_generation &&
                             tls.observed_egl_ctx != 0 &&
                             tls.observed_egl_ctx == egl_thread_bound_context(),
                         1)) {
        return;
    }
    sync_external_egl_context();
    egl_generation = runtime_report().egl_current_generation();
}

void HostGl::current_context_and_share_group(std::uintptr_t& out_ctx,
                                             std::uint64_t& out_group) const {
    if (!egl_context_probe_) {
        out_ctx = 0;
        out_group = 0;
        return;
    }
    GlThreadState& tls = state(*this);
    const std::uint64_t gen = runtime_report().egl_current_generation();
    std::uintptr_t ctx = 0;
    if (__builtin_expect(tls.observed_ctx_valid && tls.observed_egl_gen == gen, 1)) {
        ctx = tls.observed_egl_ctx;
    } else {
        ctx = egl_context_probe_();
        if (gen != 0) {
            tls.observed_ctx_valid = true;
            tls.observed_egl_ctx = ctx;
            tls.observed_egl_gen = gen;
        }
    }
    out_ctx = ctx;
    if (ctx == 0) {
        out_group = 0;
        return;
    }
    const std::uint64_t sg_epoch = egl_share_group_epoch();
    if (__builtin_expect(tls.share_group_valid && tls.cached_share_group_ctx == ctx &&
                             tls.cached_share_group_epoch == sg_epoch,
                         1)) {
        out_group = tls.cached_share_group;
        return;
    }
    const std::uint64_t group = egl_share_group_for(ctx);
    tls.cached_share_group_ctx = ctx;
    tls.cached_share_group = group;
    tls.cached_share_group_epoch = sg_epoch;
    tls.share_group_valid = true;
    out_group = group;
}

bool HostGl::thread_generation_matches(std::uint64_t egl_generation) const {
    return state(*this).sampled_egl_generation == egl_generation;
}

bool HostGl::check_and_update_thread_generation(std::uint64_t egl_generation) {
    GlThreadState& current = state(*this);
    if (current.sampled_egl_generation == egl_generation) return false;
    if (current.sampled_egl_generation == UINT64_MAX) {
        gl_threads_seen_.fetch_add(1, std::memory_order_relaxed);
    }
    current.sampled_egl_generation = egl_generation;
    if (multi_thread_gl_active() || multi_context_gl_active()) {
        migrate_local_mappings(current);
    }
    return true;
}

GlContextState& gl_current_context_state(const HostGl& host) {
    return ctx_state(host);
}

void gl_ctx_note_pixel_store(GlContextState& current, GLenum pname, GLint param) {
    switch (pname) {
    case kGlPackAlignment:
        if (param == 1 || param == 2 || param == 4 || param == 8) {
            current.pack_store.alignment = param;
        }
        break;
    case kGlPackRowLength:
        if (param >= 0) current.pack_store.row_length = param;
        break;
    case kGlPackSkipRows:
        if (param >= 0) current.pack_store.skip_rows = param;
        break;
    case kGlPackSkipPixels:
        if (param >= 0) current.pack_store.skip_pixels = param;
        break;
    case kGlUnpackAlignment:
        if (param == 1 || param == 2 || param == 4 || param == 8) {
            current.unpack_store.alignment = param;
        }
        break;
    case kGlUnpackRowLength:
        if (param >= 0) current.unpack_store.row_length = param;
        break;
    case kGlUnpackSkipRows:
        if (param >= 0) current.unpack_store.skip_rows = param;
        break;
    case kGlUnpackSkipPixels:
        if (param >= 0) current.unpack_store.skip_pixels = param;
        break;
    case kGlUnpackImageHeight:
        if (param >= 0) current.unpack_store.image_height = param;
        break;
    case kGlUnpackSkipImages:
        if (param >= 0) current.unpack_store.skip_images = param;
        break;
    default:
        break;
    }
}

void HostGl::note_pixel_store(GLenum pname, GLint param) {
    gl_ctx_note_pixel_store(ctx_state(*this), pname, param);
}

namespace {

void evict_buffer_mapping(HostGl& host, std::uintptr_t egl_ctx, std::uint64_t share_group, GLuint id);
void erase_host_mappings(std::uint64_t host_id);
void erase_context_mappings(std::uintptr_t egl_ctx, std::uint64_t share_group, bool group_empty);
BufferMappingKey make_buffer_mapping_key(std::uint64_t host_id, std::uintptr_t egl_ctx,
                                         std::uint64_t share_group, GLuint bound, GLenum target);
BufferMappingKey mapping_key_for_context(HostGl& host, std::uintptr_t ctx,
                                         std::uint64_t share_group, GLenum target,
                                         GLuint* bound_out = nullptr,
                                         bool* binding_known_out = nullptr);
bool take_mapping(HostGl& host, const BufferMappingKey& key, BufferMapping& mapping);

std::uint64_t current_share_group(const HostGl& host) {
    std::uintptr_t ctx = 0;
    std::uint64_t group = 0;
    host.current_context_and_share_group(ctx, group);
    return group;
}

constexpr std::size_t kArrayBufferIndex = 0;
constexpr std::size_t kElementArrayBufferIndex = 1;
constexpr std::size_t kPixelPackBufferIndex = 2;
constexpr std::size_t kPixelUnpackBufferIndex = 3;

int buffer_target_index(GLenum target) {
    switch (target) {
    case kGlArrayBuffer: return 0;
    case kGlElementArrayBuffer: return 1;
    case kGlPixelPackBuffer: return 2;
    case kGlPixelUnpackBuffer: return 3;
    case 0x8A11: return 4;  // GL_UNIFORM_BUFFER
    case 0x8C8E: return 5;  // GL_TRANSFORM_FEEDBACK_BUFFER
    case 0x8F36: return 6;  // GL_COPY_READ_BUFFER
    case 0x8F37: return 7;  // GL_COPY_WRITE_BUFFER
    default: return -1;
    }
}

void sync_legacy_binding_fields(GlContextState& current) {
    current.array_buffer = current.bound_buffers[kArrayBufferIndex];
    current.element_array_buffer = current.bound_buffers[kElementArrayBufferIndex];
    current.pixel_pack_buffer = current.bound_buffers[kPixelPackBufferIndex];
    current.pixel_unpack_buffer = current.bound_buffers[kPixelUnpackBufferIndex];
}

void set_buffer_size_locked(HostGlStore& store, const SharedBufferKey& key, GLsizeiptr size) {
    if (key.buffer_id == 0 || size < 0) return;
    const auto [it, inserted] =
        store.buffer_sizes.emplace(key, static_cast<std::uint64_t>(size));
    if (inserted) {
        g_total_buffer_size_count.fetch_add(1, std::memory_order_release);
        g_buffer_size_epoch.fetch_add(1, std::memory_order_release);
    } else if (it->second != static_cast<std::uint64_t>(size)) {
        it->second = static_cast<std::uint64_t>(size);
        g_buffer_size_epoch.fetch_add(1, std::memory_order_release);
    }
}

std::optional<std::uint64_t> lookup_buffer_size(const HostGl& host, std::uint64_t share_group,
                                                GLuint id) {
    if (id == 0) return std::nullopt;
    if (g_total_buffer_size_count.load(std::memory_order_acquire) == 0) return std::nullopt;
    const std::uint64_t epoch = g_buffer_size_epoch.load(std::memory_order_acquire);
    GlThreadState& tls = state(host);
    auto& slot = tls.buffer_size_cache[static_cast<std::size_t>(id) &
                                       (GlThreadState::kBufferSizeCacheSlots - 1u)];
    if (__builtin_expect(slot.epoch == epoch && slot.share_group == share_group &&
                             slot.buffer_id == id,
                         1)) {
        return slot.has_size ? std::optional<std::uint64_t>(slot.size) : std::nullopt;
    }
    std::optional<std::uint64_t> result;
    {
        std::lock_guard<std::mutex> lock(g_context_store_mutex);
        const auto store_it = g_host_stores.find(host.id());
        if (store_it != g_host_stores.end()) {
            const auto it = store_it->second.buffer_sizes.find(SharedBufferKey{share_group, id});
            if (it != store_it->second.buffer_sizes.end()) {
                result = it->second;
            }
        }
    }
    slot.epoch = epoch;
    slot.share_group = share_group;
    slot.buffer_id = id;
    slot.has_size = result.has_value();
    slot.size = result.value_or(0);
    return result;
}

bool maybe_has_ebo_shadow(GLuint id) {
    if (id == 0) return false;
    if (__builtin_expect(g_total_ebo_shadow_count.load(std::memory_order_acquire) == 0, 1)) {
        return false;
    }
    const std::size_t bit = static_cast<std::size_t>(id) & (kEboShadowBitsetWords * 64u - 1u);
    const std::uint64_t word = g_ebo_shadow_bitset[bit >> 6].load(std::memory_order_acquire);
    return (word & (1ULL << (bit & 63u))) != 0;
}

void note_ebo_shadow_inserted_locked(HostGlStore& store, GLuint id) {
    const std::size_t bit = static_cast<std::size_t>(id) & (kEboShadowBitsetWords * 64u - 1u);
    g_ebo_shadow_bitset[bit >> 6].fetch_or(1ULL << (bit & 63u), std::memory_order_release);
    store.ebo_shadow_count.fetch_add(1, std::memory_order_release);
    g_total_ebo_shadow_count.fetch_add(1, std::memory_order_release);
}

void clear_ebo_shadow_bitset_all_locked() {
    for (auto& word : g_ebo_shadow_bitset) {
        word.store(0, std::memory_order_release);
    }
}

void rebuild_ebo_shadow_bitset_locked() {
    if (g_total_ebo_shadow_count.load(std::memory_order_relaxed) == 0) {
        clear_ebo_shadow_bitset_all_locked();
        return;
    }
    std::array<std::uint64_t, kEboShadowBitsetWords> bits{};
    for (const auto& [_, s] : g_host_stores) {
        for (const auto& [key, _bytes] : s.ebo_shadows) {
            const std::size_t bit =
                static_cast<std::size_t>(key.buffer_id) & (kEboShadowBitsetWords * 64u - 1u);
            bits[bit >> 6] |= (1ULL << (bit & 63u));
        }
    }
    for (std::size_t i = 0; i < kEboShadowBitsetWords; ++i) {
        g_ebo_shadow_bitset[i].store(bits[i], std::memory_order_release);
    }
}

void maybe_clear_ebo_shadow_bit_locked(GLuint id) {
    const std::size_t total = g_total_ebo_shadow_count.load(std::memory_order_relaxed);
    if (total == 0) {
        clear_ebo_shadow_bitset_all_locked();
        return;
    }
    if (total > 512) return;
    const std::size_t target_bit =
        static_cast<std::size_t>(id) & (kEboShadowBitsetWords * 64u - 1u);
    for (const auto& [_, s] : g_host_stores) {
        for (const auto& [key, _bytes] : s.ebo_shadows) {
            const std::size_t bit =
                static_cast<std::size_t>(key.buffer_id) & (kEboShadowBitsetWords * 64u - 1u);
            if (bit == target_bit) return;
        }
    }
    g_ebo_shadow_bitset[target_bit >> 6].fetch_and(~(1ULL << (target_bit & 63u)),
                                                   std::memory_order_release);
}

void erase_ebo_shadow_locked(HostGlStore& store, const SharedBufferKey& key) {
    const auto it = store.ebo_shadows.find(key);
    if (it != store.ebo_shadows.end()) {
        store.ebo_shadow_bytes -= it->second.size();
        store.ebo_shadows.erase(it);
        store.ebo_shadow_count.fetch_sub(1, std::memory_order_release);
        g_total_ebo_shadow_count.fetch_sub(1, std::memory_order_release);
        maybe_clear_ebo_shadow_bit_locked(key.buffer_id);
    }
}

void set_ebo_shadow_locked(HostGlStore& store, const SharedBufferKey& key, GLsizeiptr size,
                           const void* data, bool create_if_missing) {
    const auto existing = store.ebo_shadows.find(key);
    if (!create_if_missing && existing == store.ebo_shadows.end()) return;
    if (size < 0 || static_cast<std::size_t>(size) > kMaxShadowedEboBytes) {
        if (existing != store.ebo_shadows.end()) {
            store.ebo_shadow_bytes -= existing->second.size();
            store.ebo_shadows.erase(existing);
            store.ebo_shadow_count.fetch_sub(1, std::memory_order_release);
            g_total_ebo_shadow_count.fetch_sub(1, std::memory_order_release);
            maybe_clear_ebo_shadow_bit_locked(key.buffer_id);
        }
        return;
    }
    const std::size_t new_size = static_cast<std::size_t>(size);
    const bool already_present = (existing != store.ebo_shadows.end());
    if (already_present) {
        store.ebo_shadow_bytes -= existing->second.size();
    }
    bool evicted_any = false;
    while (store.ebo_shadow_bytes + new_size > kMaxTotalEboShadowBytes &&
           !store.ebo_shadows.empty()) {
        auto victim = store.ebo_shadows.begin();
        if (victim->first == key) {
            ++victim;
            if (victim == store.ebo_shadows.end()) break;
        }
        store.ebo_shadow_bytes -= victim->second.size();
        store.ebo_shadows.erase(victim);
        store.ebo_shadow_count.fetch_sub(1, std::memory_order_release);
        g_total_ebo_shadow_count.fetch_sub(1, std::memory_order_release);
        evicted_any = true;
    }
    if (store.ebo_shadow_bytes + new_size > kMaxTotalEboShadowBytes) {
        if (already_present) {
            store.ebo_shadows.erase(key);
            store.ebo_shadow_count.fetch_sub(1, std::memory_order_release);
            g_total_ebo_shadow_count.fetch_sub(1, std::memory_order_release);
            evicted_any = true;
        }
        if (evicted_any) rebuild_ebo_shadow_bitset_locked();
        return;
    }
    std::vector<std::uint8_t>& buf = store.ebo_shadows[key];
    buf.assign(new_size, 0);
    if (data != nullptr && new_size > 0) {
        std::memcpy(buf.data(), data, new_size);
    }
    store.ebo_shadow_bytes += new_size;
    if (!already_present) {
        note_ebo_shadow_inserted_locked(store, key.buffer_id);
    }
    if (evicted_any) {
        rebuild_ebo_shadow_bitset_locked();
    }
}

void set_ebo_shadow(std::uint64_t host_id, std::uint64_t share_group, GLuint id, GLsizeiptr size,
                    const void* data, bool create_if_missing) {
    if (id == 0) return;
    if (!create_if_missing && !maybe_has_ebo_shadow(id)) return;
    std::lock_guard<std::mutex> lock(g_context_store_mutex);
    set_ebo_shadow_locked(g_host_stores[host_id], SharedBufferKey{share_group, id}, size, data,
                          create_if_missing);
}

void update_ebo_shadow(std::uint64_t host_id, std::uint64_t share_group, GLuint id, GLintptr offset,
                       GLsizeiptr size, const void* data) {
    if (__builtin_expect(!g_client_arrays_ever_seen.load(std::memory_order_acquire), 1)) return;
    if (id == 0 || offset < 0 || size <= 0 || data == nullptr) return;
    if (!maybe_has_ebo_shadow(id)) return;
    const SharedBufferKey key{share_group, id};
    std::lock_guard<std::mutex> lock(g_context_store_mutex);
    const auto store_it = g_host_stores.find(host_id);
    if (store_it == g_host_stores.end()) return;
    if (store_it->second.ebo_shadow_count.load(std::memory_order_relaxed) == 0) return;
    const auto it = store_it->second.ebo_shadows.find(key);
    if (it == store_it->second.ebo_shadows.end()) return;
    const auto off = static_cast<std::size_t>(offset);
    const auto len = static_cast<std::size_t>(size);
    if (off <= it->second.size() && len <= it->second.size() - off) {
        std::memcpy(it->second.data() + off, data, len);
    } else {
        erase_ebo_shadow_locked(store_it->second, key);
    }
}

void erase_ebo_shadow(std::uint64_t host_id, std::uint64_t share_group, GLuint id) {
    if (!maybe_has_ebo_shadow(id)) return;
    std::lock_guard<std::mutex> lock(g_context_store_mutex);
    const auto store_it = g_host_stores.find(host_id);
    if (store_it == g_host_stores.end()) return;
    if (store_it->second.ebo_shadow_count.load(std::memory_order_relaxed) == 0) return;
    erase_ebo_shadow_locked(store_it->second, SharedBufferKey{share_group, id});
}

}  // namespace

void gl_migrate_current_thread_mappings() {
    migrate_local_mappings(t_state);
}

void gl_forget_egl_context(std::uintptr_t context) {
    if (context == 0) return;
    std::uint64_t share_group = 0;
    bool group_empty = false;
    egl_forget_context_share_group(context, share_group, group_empty);
    {
        std::lock_guard<std::mutex> lock(g_context_store_mutex);
        std::size_t erased_shadows = 0;
        std::size_t erased_sizes = 0;
        for (auto& [_, store] : g_host_stores) {
            store.contexts.erase(context);
            if (group_empty) {
                std::uint32_t store_erased = 0;
                for (auto it = store.ebo_shadows.begin(); it != store.ebo_shadows.end();) {
                    if (it->first.share_group == share_group) {
                        store.ebo_shadow_bytes -= it->second.size();
                        it = store.ebo_shadows.erase(it);
                        ++store_erased;
                    } else {
                        ++it;
                    }
                }
                if (store_erased > 0) {
                    store.ebo_shadow_count.fetch_sub(store_erased, std::memory_order_release);
                    erased_shadows += store_erased;
                }
                for (auto it = store.buffer_sizes.begin(); it != store.buffer_sizes.end();) {
                    if (it->first.share_group == share_group) {
                        it = store.buffer_sizes.erase(it);
                        ++erased_sizes;
                    } else {
                        ++it;
                    }
                }
            }
        }
        if (erased_shadows > 0) {
            g_total_ebo_shadow_count.fetch_sub(erased_shadows, std::memory_order_release);
            rebuild_ebo_shadow_bitset_locked();
        }
        if (erased_sizes > 0) {
            g_total_buffer_size_count.fetch_sub(erased_sizes, std::memory_order_release);
            g_buffer_size_epoch.fetch_add(1, std::memory_order_release);
        }
    }
    erase_context_mappings(context, share_group, group_empty);
    g_context_evict_epoch.fetch_add(1, std::memory_order_release);
}

void gl_forget_host_contexts(std::uint64_t host_id) {
    {
        std::lock_guard<std::mutex> lock(g_context_store_mutex);
        const auto it = g_host_stores.find(host_id);
        if (it != g_host_stores.end()) {
            const std::size_t erased_shadows = it->second.ebo_shadows.size();
            const std::size_t erased_sizes = it->second.buffer_sizes.size();
            g_host_stores.erase(it);
            if (erased_shadows > 0) {
                g_total_ebo_shadow_count.fetch_sub(erased_shadows, std::memory_order_release);
                rebuild_ebo_shadow_bitset_locked();
            }
            if (erased_sizes > 0) {
                g_total_buffer_size_count.fetch_sub(erased_sizes, std::memory_order_release);
                g_buffer_size_epoch.fetch_add(1, std::memory_order_release);
            }
        }
    }
    erase_host_mappings(host_id);
    g_context_evict_epoch.fetch_add(1, std::memory_order_release);
}

void HostGl::note_bind_buffer(GLenum target, GLuint buffer) {
    gl_ctx_note_bind_buffer(ctx_state(*this), target, buffer);
}

void HostGl::note_delete_buffers(GLsizei n, const GLuint* buffers) {
    if (n <= 0 || buffers == nullptr) return;
    GlContextState& current = ctx_state(*this);
    std::uintptr_t egl_ctx = 0;
    std::uint64_t share_group = 0;
    current_context_and_share_group(egl_ctx, share_group);
    bool any_ebo_candidate = false;
    for (GLsizei i = 0; i < n; ++i) {
        const GLuint id = buffers[i];
        if (id == 0) continue;
        for (std::size_t slot = 0; slot < current.bound_buffers.size(); ++slot) {
            if (current.bound_buffers[slot] == id) {
                current.bound_buffers[slot] = 0;
                current.known_bindings &= static_cast<std::uint8_t>(~(1u << slot));
            }
        }
        if (current.vao0_ebo == id) current.vao0_ebo = 0;
        for (auto& [vao, ebo] : current.vao_element_buffers) {
            if (ebo == id) ebo = 0;
        }
        evict_buffer_mapping(*this, egl_ctx, share_group, id);
        if (!any_ebo_candidate && maybe_has_ebo_shadow(id)) {
            any_ebo_candidate = true;
        }
    }
    const bool need_sizes = g_total_buffer_size_count.load(std::memory_order_acquire) > 0;
    if (any_ebo_candidate || need_sizes) {
        std::lock_guard<std::mutex> lock(g_context_store_mutex);
        const auto store_it = g_host_stores.find(id_);
        if (store_it != g_host_stores.end()) {
            HostGlStore& store = store_it->second;
            const bool store_has_ebos =
                any_ebo_candidate && store.ebo_shadow_count.load(std::memory_order_relaxed) > 0;
            std::size_t erased_sizes = 0;
            for (GLsizei i = 0; i < n; ++i) {
                const GLuint id = buffers[i];
                if (id == 0) continue;
                const SharedBufferKey key{share_group, id};
                if (store_has_ebos) {
                    erase_ebo_shadow_locked(store, key);
                }
                if (need_sizes && store.buffer_sizes.erase(key) > 0) {
                    ++erased_sizes;
                }
            }
            if (erased_sizes > 0) {
                g_total_buffer_size_count.fetch_sub(erased_sizes, std::memory_order_release);
                g_buffer_size_epoch.fetch_add(1, std::memory_order_release);
            }
        }
    }
    sync_legacy_binding_fields(current);
}

void HostGl::note_buffer_data(GLenum target, GLsizeiptr size, const void* data) {
    // Re-allocating a buffer's data store unmaps it per GLES 3.0 spec: evict any active
    // bridge-side guest mirror before forwarding to the driver.
    std::uintptr_t egl_ctx = 0;
    std::uint64_t share_group = 0;
    current_context_and_share_group(egl_ctx, share_group);
    GLuint bound = 0;
    bool binding_known = false;
    const BufferMappingKey key =
        mapping_key_for_context(*this, egl_ctx, share_group, target, &bound, &binding_known);
    BufferMapping orphaned;
    if (take_mapping(*this, key, orphaned)) {
        release_mirror(orphaned.guest, orphaned.capacity);
    }
    if (binding_known && bound != 0) {
        const SharedBufferKey buf_key{share_group, bound};
        const bool is_ebo = (target == kGlElementArrayBuffer);
        const bool shadow_enabled = g_client_arrays_ever_seen.load(std::memory_order_acquire);
        const bool touch_ebo = shadow_enabled && (is_ebo || maybe_has_ebo_shadow(bound));
        if (size >= 0 || touch_ebo) {
            std::lock_guard<std::mutex> lock(g_context_store_mutex);
            HostGlStore& store = g_host_stores[id_];
            if (size >= 0) {
                set_buffer_size_locked(store, buf_key, size);
            }
            if (touch_ebo) {
                set_ebo_shadow_locked(store, buf_key, size, data, is_ebo);
            }
        }
    }
}

void gl_ctx_note_buffer_sub_data(HostGl& host, const GlContextState& current, GLenum target,
                                 GLintptr offset, GLsizeiptr size, const void* data) {
    if (__builtin_expect(!g_client_arrays_ever_seen.load(std::memory_order_acquire) ||
                             g_total_ebo_shadow_count.load(std::memory_order_acquire) == 0,
                         1)) {
        return;
    }
    if (offset < 0 || size <= 0 || data == nullptr) return;
    const int idx = gl_buffer_target_index(target);
    if (idx < 0 || (current.known_bindings & (1u << idx)) == 0) return;
    const GLuint bound = current.bound_buffers[static_cast<std::size_t>(idx)];
    if (maybe_has_ebo_shadow(bound)) {
        update_ebo_shadow(host.id(), current_share_group(host), bound, offset, size, data);
    }
}

void HostGl::note_buffer_sub_data(GLenum target, GLintptr offset, GLsizeiptr size,
                                  const void* data) {
    if (__builtin_expect(!g_client_arrays_ever_seen.load(std::memory_order_acquire) ||
                             g_total_ebo_shadow_count.load(std::memory_order_acquire) == 0,
                         1)) {
        return;
    }
    gl_ctx_note_buffer_sub_data(*this, ctx_state(*this), target, offset, size, data);
}

void HostGl::note_copy_buffer_sub_data(GLenum read_target, GLenum write_target,
                                       GLintptr read_offset, GLintptr write_offset,
                                       GLsizeiptr size) {
    if (__builtin_expect(!g_client_arrays_ever_seen.load(std::memory_order_acquire) ||
                             g_total_ebo_shadow_count.load(std::memory_order_acquire) == 0,
                         1)) {
        return;
    }
    GLuint write_buf = 0;
    if (!buffer_binding(write_target, write_buf) || !maybe_has_ebo_shadow(write_buf)) return;
    GLuint read_buf = 0;
    const bool have_read = buffer_binding(read_target, read_buf) && read_buf != 0;
    const std::uint64_t share_group = current_share_group(*this);
    const SharedBufferKey write_key{share_group, write_buf};
    std::lock_guard<std::mutex> lock(g_context_store_mutex);
    const auto store_it = g_host_stores.find(id_);
    if (store_it == g_host_stores.end()) return;
    if (store_it->second.ebo_shadow_count.load(std::memory_order_relaxed) == 0) return;
    auto write_it = store_it->second.ebo_shadows.find(write_key);
    if (write_it == store_it->second.ebo_shadows.end()) return;
    if (!have_read || read_offset < 0 || write_offset < 0 || size < 0) {
        erase_ebo_shadow_locked(store_it->second, write_key);
        return;
    }
    const auto read_it = store_it->second.ebo_shadows.find(SharedBufferKey{share_group, read_buf});
    if (read_it == store_it->second.ebo_shadows.end()) {
        erase_ebo_shadow_locked(store_it->second, write_key);
        return;
    }
    const auto roff = static_cast<std::size_t>(read_offset);
    const auto woff = static_cast<std::size_t>(write_offset);
    const auto len = static_cast<std::size_t>(size);
    if (roff <= read_it->second.size() && len <= read_it->second.size() - roff &&
        woff <= write_it->second.size() && len <= write_it->second.size() - woff) {
        if (len > 0) {
            std::memmove(write_it->second.data() + woff, read_it->second.data() + roff, len);
        }
    } else {
        erase_ebo_shadow_locked(store_it->second, write_key);
    }
}

void HostGl::invalidate_state_filter() {
    GlThreadState& current = state(*this);
    current.filter_egl_generation = UINT64_MAX;
}

void HostGl::note_bind_vertex_array(GLuint array) {
    gl_ctx_note_bind_vertex_array(ctx_state(*this), array);
}

void HostGl::note_delete_vertex_arrays(GLsizei n, const GLuint* arrays) {
    if (n <= 0 || arrays == nullptr) return;
    GlThreadState& tls = state(*this);
    GlContextState& current = ctx_state(*this);
    for (GLsizei i = 0; i < n; ++i) {
        const GLuint id = arrays[i];
        if (id == 0) continue;
        if (current.current_vao == id) {
            // Switch back to VAO 0 without saving the deleted VAO back into vao_attributes.
            current.switch_vao_attributes(0, false);
            current.bound_buffers[kElementArrayBufferIndex] = current.vao0_ebo;
            current.known_bindings |= static_cast<std::uint8_t>(1u << kElementArrayBufferIndex);
            sync_legacy_binding_fields(current);
            tls.current_vao_known = true;
        }
        current.vao_element_buffers.erase(id);
        current.vao_attributes.erase(id);
    }
}

bool HostGl::buffer_binding(GLenum target, GLuint& buffer) const {
    const GlContextState& current = ctx_state(*this);
    const int idx = buffer_target_index(target);
    if (idx < 0) return false;
    if ((current.known_bindings & (1u << idx)) == 0) return false;
    buffer = current.bound_buffers[static_cast<std::size_t>(idx)];
    return true;
}

GLuint HostGl::bound_array_buffer() const {
    return ctx_state(*this).array_buffer;
}

GLuint HostGl::pixel_buffer(bool pack) const {
    const GlContextState& current = ctx_state(*this);
    return pack ? current.pixel_pack_buffer : current.pixel_unpack_buffer;
}

void HostGl::note_vertex_attrib_enabled(GLuint index, bool enabled) {
    gl_ctx_note_vertex_attrib_enabled(ctx_state(*this), index, enabled);
}

void HostGl::note_vertex_attrib_divisor(GLuint index, GLuint divisor) {
    gl_ctx_note_vertex_attrib_divisor(ctx_state(*this), index, divisor);
}

void gl_ctx_note_gl1_client_active_texture(GlContextState& current, GLenum texture) {
    if (texture < 0x84C0u || texture >= 0x84C0u + GlContextState::kGl1TexCoordUnits) return;
    current.gl1_client_active_tex = texture - 0x84C0u;
}

void HostGl::note_gl1_client_active_texture(GLenum texture) {
    gl_ctx_note_gl1_client_active_texture(ctx_state(*this), texture);
}

void gl_ctx_note_gl1_client_state(GlContextState& current, GLenum array, bool enabled) {
    switch (array) {
    case 0x8074:  // GL_VERTEX_ARRAY
        current.gl1_vertex.enabled = enabled;
        break;
    case 0x8075:  // GL_NORMAL_ARRAY
        current.gl1_normal.enabled = enabled;
        break;
    case 0x8076:  // GL_COLOR_ARRAY
        current.gl1_color.enabled = enabled;
        break;
    case 0x8078:  // GL_TEXTURE_COORD_ARRAY
        current.gl1_texcoords[current.gl1_client_active_tex].enabled = enabled;
        break;
    case 0x8B9C:  // GL_POINT_SIZE_ARRAY_OES
        current.gl1_point_size.enabled = enabled;
        break;
    default:
        return;
    }
    current.refresh_gl1_client_mask();
}

void HostGl::note_gl1_client_state(GLenum array, bool enabled) {
    gl_ctx_note_gl1_client_state(ctx_state(*this), array, enabled);
}

void gl_ctx_note_gl1_array_pointer(GlContextState& current, Gl1ClientArrayKind kind, GLint size,
                                   GLenum type, GLsizei stride, std::uint32_t guest_pointer,
                                   GLuint buffer) {
    GlContextState::Gl1ClientArray* target = nullptr;
    switch (kind) {
    case Gl1ClientArrayKind::Vertex: target = &current.gl1_vertex; break;
    case Gl1ClientArrayKind::Normal: target = &current.gl1_normal; break;
    case Gl1ClientArrayKind::Color: target = &current.gl1_color; break;
    case Gl1ClientArrayKind::TexCoord:
        target = &current.gl1_texcoords[current.gl1_client_active_tex];
        break;
    case Gl1ClientArrayKind::PointSize: target = &current.gl1_point_size; break;
    }
    if (target == nullptr) return;
    target->defined = true;
    target->size = size;
    target->type = type;
    target->stride = stride;
    target->guest_pointer = guest_pointer;
    target->buffer = buffer;
    current.refresh_gl1_client_mask();
}

void HostGl::note_gl1_array_pointer(Gl1ClientArrayKind kind, GLint size, GLenum type,
                                    GLsizei stride, std::uint32_t guest_pointer, GLuint buffer) {
    gl_ctx_note_gl1_array_pointer(ctx_state(*this), kind, size, type, stride, guest_pointer,
                                  buffer);
}

std::uint32_t HostGl::gl1_array_pointer(Gl1ClientArrayKind kind) const {
    const GlContextState& current = ctx_state(*this);
    switch (kind) {
    case Gl1ClientArrayKind::Vertex: return current.gl1_vertex.guest_pointer;
    case Gl1ClientArrayKind::Normal: return current.gl1_normal.guest_pointer;
    case Gl1ClientArrayKind::Color: return current.gl1_color.guest_pointer;
    case Gl1ClientArrayKind::TexCoord:
        return current.gl1_texcoords[current.gl1_client_active_tex].guest_pointer;
    case Gl1ClientArrayKind::PointSize: return current.gl1_point_size.guest_pointer;
    }
    return 0;
}

GLint HostGl::pixel_alignment(bool pack) const {
    const GlContextState& current = ctx_state(*this);
    return pack ? current.pack_store.alignment : current.unpack_store.alignment;
}

void HostGl::invalidate_uniforms(GLuint program) {
    ctx_state(*this).uniforms.erase(program);
    // Notify guest libGLESv2_cache.c (prog_delete_epoch) so glLinkProgram / glProgramBinary /
    // glDeleteProgram invalidate per-program vec4 uniform caches across all threads.
    runtime_.bump_gl_delete_epoch();
}

std::optional<std::uint32_t> HostGl::find_guest_string(std::string_view text) const {
    std::lock_guard<std::mutex> lock(string_pool_mutex_);
    const auto found = guest_string_pool_.find(std::string(text));
    if (found == guest_string_pool_.end()) return std::nullopt;
    return found->second;
}

std::uint32_t HostGl::intern_guest_string(std::string_view text, std::uint32_t address) {
    std::lock_guard<std::mutex> lock(string_pool_mutex_);
    const auto [it, _] = guest_string_pool_.emplace(std::string(text), address);
    return it->second;
}

namespace {

int texture_target_slot(GLenum target) {
    switch (target) {
    case 0x0DE1: return 0;  // GL_TEXTURE_2D
    case 0x8513: return 1;  // GL_TEXTURE_CUBE_MAP
    case 0x8C1A: return 2;  // GL_TEXTURE_2D_ARRAY
    case 0x806F: return 3;  // GL_TEXTURE_3D
    default: return -1;
    }
}

int gl_cap_bit(GLenum cap) {
    switch (cap) {
    case 0x0BE2: return 0;  // GL_BLEND
    case 0x0B44: return 1;  // GL_CULL_FACE
    case 0x0B71: return 2;  // GL_DEPTH_TEST
    case 0x0C11: return 3;  // GL_SCISSOR_TEST
    case 0x0B90: return 4;  // GL_STENCIL_TEST
    case 0x0BD0: return 5;  // GL_DITHER
    case 0x8037: return 6;  // GL_POLYGON_OFFSET_FILL
    case 0x809E: return 7;  // GL_SAMPLE_ALPHA_TO_COVERAGE
    case 0x80A0: return 8;  // GL_SAMPLE_COVERAGE
    default: return -1;
    }
}

bool normalize_scalar_state(std::uint32_t index, const std::uint32_t (&in)[4], int& slot,
                            std::array<std::uint32_t, 4>& out) {
    out = {};
    switch (index) {
    case ZB_GL_HC_glDepthMask: slot = 0; out[0] = (in[0] != 0) ? 1u : 0u; return true;
    case ZB_GL_HC_glDepthFunc: slot = 1; out[0] = in[0]; return true;
    case ZB_GL_HC_glCullFace: slot = 2; out[0] = in[0]; return true;
    case ZB_GL_HC_glFrontFace: slot = 3; out[0] = in[0]; return true;
    case ZB_GL_HC_glBlendEquation:
        slot = 4;
        out[0] = in[0];
        out[1] = in[0];
        return true;
    case ZB_GL_HC_glBlendEquationSeparate:
        slot = 4;
        out[0] = in[0];
        out[1] = in[1];
        return true;
    case ZB_GL_HC_glBlendFunc:
        slot = 5;
        out[0] = in[0];
        out[1] = in[1];
        out[2] = in[0];
        out[3] = in[1];
        return true;
    case ZB_GL_HC_glBlendFuncSeparate:
        slot = 5;
        out[0] = in[0];
        out[1] = in[1];
        out[2] = in[2];
        out[3] = in[3];
        return true;
    case ZB_GL_HC_glColorMask:
        slot = 6;
        for (int i = 0; i < 4; ++i) out[i] = (in[i] != 0) ? 1u : 0u;
        return true;
    case ZB_GL_HC_glViewport:
        slot = 7;
        for (int i = 0; i < 4; ++i) out[i] = in[i];
        return true;
    case ZB_GL_HC_glScissor:
        slot = 8;
        for (int i = 0; i < 4; ++i) out[i] = in[i];
        return true;
    case ZB_GL_HC_glDepthRangef:
        slot = 9;
        out[0] = in[0];
        out[1] = in[1];
        return true;
    case ZB_GL_HC_glClearColor:
        slot = 10;
        for (int i = 0; i < 4; ++i) out[i] = in[i];
        return true;
    default:
        return false;
    }
}

void ensure_filter_epoch(GlThreadState& current, std::uint64_t egl_generation) {
    if (current.filter_egl_generation != egl_generation) {
        current.reset_dynamic_state_filter(egl_generation);
    }
}

}  // namespace

bool HostGl::try_skip_redundant_call(std::uint32_t index, GuestThread& thread, std::uint64_t egl_generation) {
    switch (index) {
    case ZB_GL_HC_glActiveTexture: {
        GlThreadState& current = state(*this);
        ensure_filter_epoch(current, egl_generation);
        const GLenum tex = thread.regs()[0];
        if (current.active_texture_known && current.active_texture == tex) return true;
        break;
    }
    case ZB_GL_HC_glUseProgram: {
        GlThreadState& current = state(*this);
        ensure_filter_epoch(current, egl_generation);
        const GLuint program = thread.regs()[0];
        if (current.current_program_known && current.current_program == program) return true;
        break;
    }
    case ZB_GL_HC_glBindVertexArray:
    case ZB_GL_HC_glBindVertexArrayOES: {
        GlThreadState& current = state(*this);
        ensure_filter_epoch(current, egl_generation);
        const GlContextState& ctx = ctx_state(*this);
        if (current.current_vao_known && ctx.current_vao == thread.regs()[0]) return true;
        break;
    }
    case ZB_GL_HC_glBindBuffer: {
        GlThreadState& current = state(*this);
        ensure_filter_epoch(current, egl_generation);
        const GlContextState& ctx = ctx_state(*this);
        const int idx = buffer_target_index(thread.regs()[0]);
        if (idx >= 0 && (ctx.known_bindings & (1u << idx)) != 0 &&
            ctx.bound_buffers[static_cast<std::size_t>(idx)] == thread.regs()[1]) {
            return true;
        }
        break;
    }
    case ZB_GL_HC_glBindTexture: {
        GlThreadState& current = state(*this);
        ensure_filter_epoch(current, egl_generation);
        if (!current.active_texture_known) break;
        const std::uint32_t unit = current.active_texture - 0x84C0u;
        const int slot = texture_target_slot(thread.regs()[0]);
        if (unit < GlThreadState::kCachedTextureUnits && slot >= 0 &&
            (current.bound_texture_known[unit] & (1u << slot)) != 0 &&
            current.bound_textures[unit][static_cast<std::size_t>(slot)] == thread.regs()[1]) {
            return true;
        }
        break;
    }
    case ZB_GL_HC_glEnable:
    case ZB_GL_HC_glDisable: {
        const int bit = gl_cap_bit(thread.regs()[0]);
        if (bit < 0) break;
        GlThreadState& current = state(*this);
        ensure_filter_epoch(current, egl_generation);
        const std::uint32_t mask = 1u << static_cast<unsigned>(bit);
        const bool want = (index == ZB_GL_HC_glEnable);
        if ((current.cap_known & mask) != 0 && ((current.cap_value & mask) != 0) == want) {
            return true;
        }
        break;
    }
    default: {
        int slot = -1;
        std::array<std::uint32_t, 4> norm{};
        const std::uint32_t args[4] = {thread.regs()[0], thread.regs()[1], thread.regs()[2],
                                       thread.regs()[3]};
        if (normalize_scalar_state(index, args, slot, norm)) {
            GlThreadState& current = state(*this);
            ensure_filter_epoch(current, egl_generation);
            const auto& entry = current.scalar_states[static_cast<std::size_t>(slot)];
            if (entry.known && entry.words == norm) return true;
        }
        break;
    }
    }
    return false;
}

void HostGl::note_after_gl1_dispatch(std::uint32_t index) {
    GlThreadState& current = state(*this);
    if (index == ZB_GL1_HC_glDepthRangex) {
        current.scalar_states[9].known = false;
    } else if (index == ZB_GL1_HC_glClearColorx) {
        current.scalar_states[10].known = false;
    }
}

void HostGl::note_after_dispatch(std::uint32_t index, Call& call, std::uint64_t egl_generation) {
    if (!call.valid()) return;
    switch (index) {
    case ZB_GL_HC_glActiveTexture: {
        GlThreadState& current = state(*this);
        ensure_filter_epoch(current, egl_generation);
        const GLenum tex = call.scalar<GLenum>(0);
        if (tex >= 0x84C0u && tex < 0x84C0u + GlThreadState::kCachedTextureUnits) {
            current.active_texture = tex;
            current.active_texture_known = true;
        } else {
            current.active_texture_known = false;
        }
        break;
    }
    case ZB_GL_HC_glUseProgram: {
        GlThreadState& current = state(*this);
        ensure_filter_epoch(current, egl_generation);
        current.current_program = call.scalar<GLuint>(0);
        current.current_program_known = true;
        break;
    }
    case ZB_GL_HC_glDeleteProgram: {
        GlThreadState& current = state(*this);
        if (current.current_program_known && current.current_program == call.scalar<GLuint>(0)) {
            current.current_program_known = false;
        }
        break;
    }
    case ZB_GL_HC_glBindVertexArray:
    case ZB_GL_HC_glBindVertexArrayOES: {
        GlThreadState& current = state(*this);
        ensure_filter_epoch(current, egl_generation);
        current.current_vao_known = true;
        break;
    }
    case ZB_GL_HC_glBindTexture: {
        GlThreadState& current = state(*this);
        ensure_filter_epoch(current, egl_generation);
        if (!current.active_texture_known) break;
        const std::uint32_t unit = current.active_texture - 0x84C0u;
        const int slot = texture_target_slot(call.scalar<GLenum>(0));
        if (unit < GlThreadState::kCachedTextureUnits && slot >= 0) {
            current.bound_textures[unit][static_cast<std::size_t>(slot)] = call.scalar<GLuint>(1);
            current.bound_texture_known[unit] |= static_cast<std::uint8_t>(1u << slot);
        }
        break;
    }
    case ZB_GL_HC_glDeleteTextures: {
        const GLsizei n = call.scalar<GLsizei>(0);
        if (n <= 0) break;
        const GLuint* textures = call.pointer<const GLuint>(1, call.length(n, 1u), kPageRead);
        if (textures == nullptr) break;
        GlThreadState& current = state(*this);
        for (GLsizei i = 0; i < n; ++i) {
            const GLuint id = textures[i];
            if (id == 0) continue;
            for (std::size_t unit = 0; unit < GlThreadState::kCachedTextureUnits; ++unit) {
                std::uint8_t mask = current.bound_texture_known[unit];
                if (mask == 0) continue;
                for (std::size_t slot = 0; slot < GlThreadState::kCachedTextureTargets; ++slot) {
                    if ((mask & (1u << slot)) != 0 && current.bound_textures[unit][slot] == id) {
                        mask &= static_cast<std::uint8_t>(~(1u << slot));
                    }
                }
                current.bound_texture_known[unit] = mask;
            }
        }
        break;
    }
    case ZB_GL_HC_glEnable:
    case ZB_GL_HC_glDisable: {
        const int bit = gl_cap_bit(call.arg(0));
        if (bit < 0) break;
        GlThreadState& current = state(*this);
        ensure_filter_epoch(current, egl_generation);
        const std::uint32_t mask = 1u << static_cast<unsigned>(bit);
        current.cap_known |= mask;
        if (index == ZB_GL_HC_glEnable) {
            current.cap_value |= mask;
        } else {
            current.cap_value &= ~mask;
        }
        break;
    }
    default: {
        int slot = -1;
        std::array<std::uint32_t, 4> norm{};
        const std::uint32_t args[4] = {call.arg(0), call.arg(1), call.arg(2), call.arg(3)};
        if (normalize_scalar_state(index, args, slot, norm)) {
            GlThreadState& current = state(*this);
            ensure_filter_epoch(current, egl_generation);
            auto& entry = current.scalar_states[static_cast<std::size_t>(slot)];
            entry.words = norm;
            entry.known = true;
        }
        break;
    }
    }
}

std::optional<std::uint32_t> HostGl::allocate_guest(std::size_t size) {
    if (size == 0 || size > UINT32_MAX) return std::nullopt;
    if (allocator_) return allocator_(size);
    GuestCall args;
    args.regs = {static_cast<std::uint32_t>(size), 0, 0, 0};
    const auto result = runtime_.call_on_current(runtime_.service_api().malloc_fn, args);
    if (!result || result->r0 == 0) return std::nullopt;
    return result->r0;
}

namespace {

constexpr std::size_t kMaxPooledMirrorBlock = 4u << 20;

void compute_mirror_window(std::size_t size, std::size_t& request_size, std::size_t& max_acceptable) {
    request_size = size;
    if (size <= kMaxPooledMirrorBlock) {
        request_size = std::bit_ceil(std::max<std::size_t>(size, 256));
    }
    max_acceptable = std::max<std::size_t>(request_size * 2, 4096);
}

std::size_t find_local_mirror_index(const GlThreadState& current, std::size_t size,
                                    std::size_t max_acceptable) {
    std::size_t best_idx = current.local_mirror_pool.size();
    for (std::size_t i = 0; i < current.local_mirror_pool.size(); ++i) {
        const auto& b = current.local_mirror_pool[i];
        if (b.capacity >= size && b.capacity <= max_acceptable) {
            if (best_idx == current.local_mirror_pool.size() ||
                b.capacity < current.local_mirror_pool[best_idx].capacity) {
                best_idx = i;
            }
        }
    }
    return best_idx;
}

bool can_push_local_mirror(const GlThreadState& current, std::size_t capacity) {
    return capacity > 0 && capacity <= kMaxPooledMirrorBlock &&
           current.local_mirror_pool.size() < HostGl::kMaxMirrorPoolEntries &&
           current.local_mirror_pool_bytes + capacity <= HostGl::kMaxMirrorPoolBytes;
}

}  // namespace

std::optional<std::uint32_t> HostGl::acquire_mirror(std::size_t size, std::size_t& capacity_out) {
    capacity_out = size;
    if (size == 0 || size > UINT32_MAX) return std::nullopt;
    if (allocator_) return allocator_(size);

    // Bucket allocations <= 4 MiB to power-of-two sizes so repeated map/unmap cycles
    // reuse pooled guest allocations without re-entering guest malloc/free.
    std::size_t request_size = 0;
    std::size_t max_acceptable = 0;
    compute_mirror_window(size, request_size, max_acceptable);
    {
        GlThreadState& current = state(*this);
        const std::size_t best_idx = find_local_mirror_index(current, size, max_acceptable);
        if (best_idx < current.local_mirror_pool.size()) {
            const auto chosen = current.local_mirror_pool[best_idx];
            current.local_mirror_pool[best_idx] = current.local_mirror_pool.back();
            current.local_mirror_pool.pop_back();
            current.local_mirror_pool_bytes -= chosen.capacity;
            capacity_out = chosen.capacity;
            return chosen.address;
        }
    }
    const auto& pool = mirror_pool_state_;
    if (pool->bytes_approx.load(std::memory_order_relaxed) > 0) {
        std::lock_guard<std::mutex> lock(pool->mutex);
        std::size_t best_idx = pool->blocks.size();
        for (std::size_t i = 0; i < pool->blocks.size(); ++i) {
            const MirrorBlock& b = pool->blocks[i];
            if (b.capacity >= size && b.capacity <= max_acceptable) {
                if (best_idx == pool->blocks.size() || b.capacity < pool->blocks[best_idx].capacity) {
                    best_idx = i;
                }
            }
        }
        if (best_idx < pool->blocks.size()) {
            const MirrorBlock chosen = pool->blocks[best_idx];
            pool->blocks[best_idx] = pool->blocks.back();
            pool->blocks.pop_back();
            pool->bytes -= chosen.capacity;
            pool->bytes_approx.store(pool->bytes, std::memory_order_relaxed);
            capacity_out = chosen.capacity;
            return chosen.address;
        }
    }
    capacity_out = request_size;
    return allocate_guest(request_size);
}

void HostGl::release_mirror(std::uint32_t address, std::size_t capacity) {
    if (address == 0 || allocator_) return;
    if (capacity > 0 && capacity <= kMaxPooledMirrorBlock) {
        GlThreadState& current = state(*this);
        if (can_push_local_mirror(current, capacity)) {
            current.local_mirror_pool.push_back(GlThreadState::ThreadMirrorBlock{address, capacity});
            current.local_mirror_pool_bytes += capacity;
            return;
        }
        const auto& pool = mirror_pool_state_;
        std::lock_guard<std::mutex> lock(pool->mutex);
        if (pool->blocks.size() < kMaxMirrorPoolEntries && pool->bytes + capacity <= kMaxMirrorPoolBytes) {
            pool->blocks.push_back(MirrorBlock{address, capacity});
            pool->bytes += capacity;
            pool->bytes_approx.store(pool->bytes, std::memory_order_relaxed);
            return;
        }
    }
    free_guest(address);
}

bool HostGl::can_fast_map_buffer_range(GuestThread& thread) const {
    if (allocator_) return false;
    const auto offset = static_cast<GLintptr>(static_cast<std::int32_t>(thread.regs()[1]));
    const auto length = static_cast<GLsizeiptr>(static_cast<std::int32_t>(thread.regs()[2]));
    if (offset < 0 || length <= 0) return false;
    const auto size = static_cast<std::size_t>(length);
    std::size_t request_size = 0;
    std::size_t max_acceptable = 0;
    compute_mirror_window(size, request_size, max_acceptable);
    GlThreadState& current = state(*this);
    if (find_local_mirror_index(current, size, max_acceptable) < current.local_mirror_pool.size()) {
        return true;
    }
    // Check the shared mirror pool (used across threads/contexts) and stage one matching block
    // into the thread-local pool so acquire_mirror() is guaranteed to hit without guest malloc
    // re-entry or TOCTOU races.
    const auto& pool = mirror_pool_state_;
    if (pool && pool->bytes_approx.load(std::memory_order_relaxed) >= size) {
        std::lock_guard<std::mutex> lock(pool->mutex);
        std::size_t best_idx = pool->blocks.size();
        for (std::size_t i = 0; i < pool->blocks.size(); ++i) {
            const MirrorBlock& b = pool->blocks[i];
            if (b.capacity >= size && b.capacity <= max_acceptable &&
                can_push_local_mirror(current, b.capacity)) {
                if (best_idx == pool->blocks.size() || b.capacity < pool->blocks[best_idx].capacity) {
                    best_idx = i;
                }
            }
        }
        if (best_idx < pool->blocks.size()) {
            const MirrorBlock chosen = pool->blocks[best_idx];
            pool->blocks[best_idx] = pool->blocks.back();
            pool->blocks.pop_back();
            pool->bytes -= chosen.capacity;
            pool->bytes_approx.store(pool->bytes, std::memory_order_relaxed);
            current.local_mirror_pool.push_back(
                GlThreadState::ThreadMirrorBlock{chosen.address, chosen.capacity});
            current.local_mirror_pool_bytes += chosen.capacity;
            return true;
        }
    }
    return false;
}

void HostGl::free_guest(std::uint32_t address) {
    if (address == 0 || allocator_) return;
    GuestCall args;
    args.regs = {address, 0, 0, 0};
    (void)runtime_.call_on_current(runtime_.service_api().free_fn, args);
}

std::optional<std::uint64_t> HostGl::uniform_elements(GLuint program, GLint location) {
    GlContextState& current = ctx_state(*this);
    auto cached = current.uniforms.find(program);
    if (cached == current.uniforms.end()) {
        std::unordered_map<GLint, std::uint64_t> locations;
        GLint count = 0;
        GLint max_length = 0;
        backend_.glGetProgramiv(program, kGlActiveUniforms, &count);
        backend_.glGetProgramiv(program, kGlActiveUniformMaxLength, &max_length);
        if (count < 0) count = 0;
        max_length = std::clamp(max_length, 1, 1 << 20);
        std::vector<GLchar> name(static_cast<std::size_t>(max_length));
        for (GLint index = 0; index < count; ++index) {
            GLsizei written = 0;
            GLint size = 0;
            GLenum type = 0;
            backend_.glGetActiveUniform(program, static_cast<GLuint>(index), max_length,
                                        &written, &size, &type, name.data());
            if (written < 0 || written >= max_length) continue;
            name[static_cast<std::size_t>(written)] = '\0';
            std::string uniform(name.data(), static_cast<std::size_t>(written));
            if (uniform.ends_with("[0]")) uniform.resize(uniform.size() - 3);
            const GLint uniform_location = backend_.glGetUniformLocation(program, uniform.c_str());
            const std::uint64_t elements = uniform_components(type);
            if (uniform_location >= 0 && elements != 0) {
                locations[uniform_location] = elements;
                if (size > 1 && size <= 256) {
                    for (GLint elem = 1; elem < size; ++elem) {
                        const std::string indexed = uniform + "[" + std::to_string(elem) + "]";
                        const GLint elem_loc = backend_.glGetUniformLocation(program, indexed.c_str());
                        if (elem_loc >= 0) locations[elem_loc] = elements;
                    }
                }
            }
        }
        cached = current.uniforms.emplace(program, std::move(locations)).first;
    }
    const auto found = cached->second.find(location);
    if (found == cached->second.end()) return std::nullopt;
    return found->second;
}

bool zbgl_manual_glGetBooleanv(HostGl& host, HostGl::Call& call) {
    return serve_pname(host, call, &GlBackend::glGetBooleanv);
}

bool zbgl_manual_glGetFloatv(HostGl& host, HostGl::Call& call) {
    return serve_pname(host, call, &GlBackend::glGetFloatv);
}

bool zbgl_manual_glGetIntegerv(HostGl& host, HostGl::Call& call) {
    return serve_pname(host, call, &GlBackend::glGetIntegerv);
}

bool zbgl_manual_glTexImage2D(HostGl& host, HostGl::Call& call) {
    const GLenum target = call.scalar<GLenum>(0);
    const GLint level = call.scalar<GLint>(1);
    const GLint internalformat = call.scalar<GLint>(2);
    const GLsizei width = call.scalar<GLsizei>(3);
    const GLsizei height = call.scalar<GLsizei>(4);
    const GLint border = call.scalar<GLint>(5);
    const GLenum format = call.scalar<GLenum>(6);
    const GLenum type = call.scalar<GLenum>(7);
    void* pixels = nullptr;
    if (!pixel_pointer(host, call, false, format, type, width, height, 1,
                       false, 8, kPageRead, pixels)) return true;
    host.backend().glTexImage2D(target, level, internalformat, width, height, border,
                                format, type, pixels);
    return true;
}

bool zbgl_manual_glTexSubImage2D(HostGl& host, HostGl::Call& call) {
    const GLenum target = call.scalar<GLenum>(0);
    const GLint level = call.scalar<GLint>(1);
    const GLint xoffset = call.scalar<GLint>(2);
    const GLint yoffset = call.scalar<GLint>(3);
    const GLsizei width = call.scalar<GLsizei>(4);
    const GLsizei height = call.scalar<GLsizei>(5);
    const GLenum format = call.scalar<GLenum>(6);
    const GLenum type = call.scalar<GLenum>(7);
    void* pixels = nullptr;
    if (!pixel_pointer(host, call, false, format, type, width, height, 1,
                       false, 8, kPageRead, pixels)) return true;
    host.backend().glTexSubImage2D(target, level, xoffset, yoffset, width, height,
                                   format, type, pixels);
    return true;
}

bool zbgl_manual_glReadPixels(HostGl& host, HostGl::Call& call) {
    const GLint x = call.scalar<GLint>(0);
    const GLint y = call.scalar<GLint>(1);
    const GLsizei width = call.scalar<GLsizei>(2);
    const GLsizei height = call.scalar<GLsizei>(3);
    const GLenum format = call.scalar<GLenum>(4);
    const GLenum type = call.scalar<GLenum>(5);
    void* pixels = nullptr;
    if (!pixel_pointer(host, call, true, format, type, width, height, 1,
                       false, 6, kPageRead | kPageWrite, pixels)) return true;
    host.backend().glReadPixels(x, y, width, height, format, type, pixels);
    return true;
}

bool zbgl_manual_glGetUniformfv(HostGl& host, HostGl::Call& call) {
    const GLuint program = call.scalar<GLuint>(0);
    const GLint location = call.scalar<GLint>(1);
    const auto elements = host.uniform_elements(program, location);
    if (!elements) {
        host.reject(call, kGlInvalidOperation, "uniform location is not active in the program");
        return true;
    }
    GLfloat* params = call.pointer<GLfloat>(2, *elements, kPageRead | kPageWrite);
    if (call.valid()) host.backend().glGetUniformfv(program, location, params);
    return true;
}

bool zbgl_manual_glGetUniformiv(HostGl& host, HostGl::Call& call) {
    const GLuint program = call.scalar<GLuint>(0);
    const GLint location = call.scalar<GLint>(1);
    const auto elements = host.uniform_elements(program, location);
    if (!elements) {
        host.reject(call, kGlInvalidOperation, "uniform location is not active in the program");
        return true;
    }
    GLint* params = call.pointer<GLint>(2, *elements, kPageRead | kPageWrite);
    if (call.valid()) host.backend().glGetUniformiv(program, location, params);
    return true;
}

bool zbgl_manual_glBindAttribLocation(HostGl& host, HostGl::Call& call) {
    const GLuint program = call.scalar<GLuint>(0);
    const GLuint index = call.scalar<GLuint>(1);
    const GLchar* name = guest_string(host, call, call.arg(2));
    if (call.valid()) host.backend().glBindAttribLocation(program, index, name);
    return true;
}

bool zbgl_manual_glGetAttribLocation(HostGl& host, HostGl::Call& call) {
    const GLuint program = call.scalar<GLuint>(0);
    const GLchar* name = guest_string(host, call, call.arg(1));
    if (call.valid()) call.set_result(host.backend().glGetAttribLocation(program, name));
    return true;
}

bool zbgl_manual_glGetUniformLocation(HostGl& host, HostGl::Call& call) {
    const GLuint program = call.scalar<GLuint>(0);
    const GLchar* name = guest_string(host, call, call.arg(1));
    if (call.valid()) call.set_result(host.backend().glGetUniformLocation(program, name));
    return true;
}

bool zbgl_manual_glGetString(HostGl& host, HostGl::Call& call) {
    const GLenum name = call.scalar<GLenum>(0);
    GlThreadState& current = state(host);
    const std::uint64_t egl_gen = runtime_report().egl_current_generation();
    current.ensure_strings_epoch(egl_gen);
    const auto cached = current.strings.find(name);
    if (cached != current.strings.end()) {
        call.set_result(cached->second);
        return true;
    }
    if (name == kGlExtensions) {
        std::string served;
        for (const std::string& extension : served_extensions(host)) {
            if (!served.empty()) served.push_back(' ');
            served += extension;
        }
        if (const std::uint32_t address = answer_with_string(host, call, served)) current.strings[name] = address;
        return true;
    }
    const GLubyte* source = host.backend().glGetString(name);
    if (source == nullptr) return true;
    constexpr std::size_t kMaxDriverString = 64u << 20;
    const std::size_t length = strnlen(reinterpret_cast<const char*>(source), kMaxDriverString);
    if (length == kMaxDriverString) {
        host.reject(call, kGlInvalidOperation, "driver string exceeds 64 MiB");
        return true;
    }
    const std::string_view raw(reinterpret_cast<const char*>(source), length);
    const std::optional<std::string> clamped = clamp_gl_version_string(host, name, raw);
    const std::string_view reported = clamped ? std::string_view(*clamped) : raw;
    if (name == kGlVersion) note_reported_version(host, reported);
    if (const std::uint32_t address = answer_with_string(host, call, reported)) {
        current.strings[name] = address;
    }
    return true;
}

bool zbgl_manual_glShaderSource(HostGl& host, HostGl::Call& call) {
    const GLuint shader = call.scalar<GLuint>(0);
    const GLsizei count = call.scalar<GLsizei>(1);
    if (count < 0) {
        call.fail(kGlInvalidValue, "shader source count is negative");
        return true;
    }
    const std::uint64_t items = call.length(count);
    const std::uint32_t* guest_sources =
        call.pointer<const std::uint32_t>(2, items, kPageRead);
    const GLint* lengths = call.pointer<const GLint>(3, items, kPageRead);
    if (!call.valid()) return true;
    if (items != 0 && guest_sources == nullptr) {
        call.fail(kGlInvalidValue, "shader source array pointer is null");
        return true;
    }

    std::vector<const GLchar*> sources(static_cast<std::size_t>(items));
    for (std::size_t i = 0; i < sources.size(); ++i) {
        const std::uint32_t address = guest_sources[i];
        if (lengths == nullptr || lengths[i] < 0) {
            sources[i] = guest_string(host, call, address);
        } else if (address == 0) {
            call.fail(kGlInvalidValue, "shader source pointer is null");
        } else {
            const std::uint8_t* source = host.runtime().memory().host_ptr(
                address, static_cast<std::uint64_t>(lengths[i]), kPageRead);
            if (source == nullptr) {
                call.fail(kGlInvalidValue, "shader source range is unreadable");
            } else {
                sources[i] = reinterpret_cast<const GLchar*>(source);
            }
        }
        if (!call.valid()) return true;
    }
    host.backend().glShaderSource(shader, count,
                                  sources.empty() ? nullptr : sources.data(), lengths);
    return true;
}

bool zbgl_manual_glVertexAttribPointer(HostGl& host, HostGl::Call& call) {
    const GLuint index = call.scalar<GLuint>(0);
    GlContextState& current = ctx_state(host);
    GlContextState::Attribute& attribute = current.attribute_mut(index);
    attribute.defined = true;
    attribute.size = call.scalar<GLint>(1);
    attribute.type = call.scalar<GLenum>(2);
    attribute.normalized = call.scalar<GLboolean>(3);
    attribute.stride = call.scalar<GLsizei>(4);
    attribute.guest_pointer = call.arg(5);
    attribute.integer = false;
    attribute.buffer = current.array_buffer;
    current.refresh_client_flag(index, attribute);
    if (!call.valid()) return true;
    if (attribute.buffer != 0) {
        host.backend().glVertexAttribPointer(
            index, attribute.size, attribute.type, attribute.normalized, attribute.stride,
            reinterpret_cast<const void*>(static_cast<std::uintptr_t>(attribute.guest_pointer)));
    }
    return true;
}

void HostGl::apply_batched_vertex_attrib_pointer(GLuint index, GLint size, GLenum type,
                                                 GLboolean normalized, GLsizei stride,
                                                 std::uint32_t pointer) {
    gl_ctx_apply_batched_vertex_attrib_pointer(backend_, ctx_state(*this), index, size, type,
                                               normalized, stride, pointer);
}

bool zbgl_manual_glDrawArrays(HostGl& host, HostGl::Call& call) {
    const GLenum mode = call.scalar<GLenum>(0);
    const GLint first = call.scalar<GLint>(1);
    const GLsizei count = call.scalar<GLsizei>(2);
    if (!call.valid()) return true;
    if (count > 0) {
        if (first < 0 || !materialize_client_arrays(
                             host, call, static_cast<std::uint64_t>(first),
                             static_cast<std::uint64_t>(first) + static_cast<std::uint64_t>(count) - 1)) {
            return true;
        }
    }
    host.backend().glDrawArrays(mode, first, count);
    return true;
}

namespace {

std::uint64_t scan_max_element_index(const std::uint8_t* indices, GLsizei count,
                                     std::uint64_t index_size) {
    if (index_size == 1) {
        std::uint8_t max8 = 0;
        for (GLsizei i = 0; i < count; ++i) max8 = std::max(max8, indices[i]);
        return max8;
    }
    if (index_size == 2) {
        std::uint16_t max16 = 0;
        for (GLsizei i = 0; i < count; ++i) {
            std::uint16_t value16;
            std::memcpy(&value16, indices + static_cast<std::size_t>(i) * 2, sizeof(value16));
            max16 = std::max(max16, value16);
        }
        return max16;
    }
    std::uint32_t max32 = 0;
    for (GLsizei i = 0; i < count; ++i) {
        std::uint32_t value32;
        std::memcpy(&value32, indices + static_cast<std::size_t>(i) * 4, sizeof(value32));
        max32 = std::max(max32, value32);
    }
    return max32;
}

bool find_mapping(HostGl& host, const BufferMappingKey& key, BufferMapping& mapping);

bool lookup_shadowed_ebo_max_index(std::uint64_t host_id, std::uint64_t share_group, GLuint ebo,
                                   std::uint32_t byte_offset, GLsizei count,
                                   std::uint64_t index_size, std::uint64_t& max_index_out) {
    if (!maybe_has_ebo_shadow(ebo)) return false;
    std::lock_guard<std::mutex> lock(g_context_store_mutex);
    const auto store_it = g_host_stores.find(host_id);
    if (store_it == g_host_stores.end()) return false;
    if (store_it->second.ebo_shadow_count.load(std::memory_order_relaxed) == 0) return false;
    const auto shadow_it = store_it->second.ebo_shadows.find(SharedBufferKey{share_group, ebo});
    if (shadow_it == store_it->second.ebo_shadows.end()) return false;
    std::uint64_t bytes = 0;
    if (!checked_multiply(static_cast<std::uint64_t>(count), index_size, bytes)) return false;
    if (static_cast<std::uint64_t>(byte_offset) > shadow_it->second.size() ||
        bytes > shadow_it->second.size() - static_cast<std::uint64_t>(byte_offset)) {
        return false;
    }
    max_index_out = scan_max_element_index(shadow_it->second.data() + byte_offset, count, index_size);
    return true;
}

}  // namespace

// Shared by glDrawElements, glDrawElementsInstanced and glDrawRangeElements: the indices
// argument is a guest pointer when no element array buffer is bound and a buffer offset when one
// is, and any enabled client array is materialized for the index range that will be read.
// Returns false when the call was rejected.
bool prepare_elements(HostGl& host, HostGl::Call& call, GLsizei count, GLenum type,
                      std::uint32_t guest_indices, const void*& driver_indices,
                      GLsizei instancecount = 1) {
    if (count < 0) {
        call.fail(kGlInvalidOperation, "element count is negative");
        return false;
    }
    GlContextState& current = ctx_state(host);
    const bool has_client_arrays =
        current.fast_client_mask != 0 || current.overflow_client_count != 0 ||
        current.gl1_client_mask != 0;
    if (__builtin_expect(has_client_arrays, 0) &&
        !g_client_arrays_ever_seen.load(std::memory_order_relaxed)) {
        g_client_arrays_ever_seen.store(true, std::memory_order_release);
    }
    driver_indices = nullptr;
    std::uint64_t max_index = 0;
    if (current.element_array_buffer == 0) {
        const std::uint64_t index_size = element_index_bytes(type);
        if (index_size == 0) {
            call.fail(kGlInvalidOperation, "element index type is invalid");
            return false;
        }
        const std::uint64_t bytes = static_cast<std::uint64_t>(count) * index_size;
        const std::uint8_t* indices = count == 0 && guest_indices == 0
                                          ? nullptr
                                          : host.runtime().memory().host_ptr(guest_indices, bytes, kPageRead);
        if (count != 0 && indices == nullptr) {
            call.fail(kGlInvalidOperation, "client element indices are unreadable");
            return false;
        }
        driver_indices = indices;
        if (!has_client_arrays || instancecount <= 0) return true;
        if (count > 0) max_index = scan_max_element_index(indices, count, index_size);
    } else {
        driver_indices = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(guest_indices));
        if (!has_client_arrays || instancecount <= 0) return true;
        if (count > 0) {
            const std::uint64_t index_size = element_index_bytes(type);
            if (index_size == 0) {
                call.fail(kGlInvalidOperation, "element index type is invalid");
                return false;
            }
            std::uintptr_t egl_ctx = 0;
            std::uint64_t share_group = 0;
            host.current_context_and_share_group(egl_ctx, share_group);
            if (!lookup_shadowed_ebo_max_index(host.id(), share_group, current.element_array_buffer,
                                               guest_indices, count, index_size, max_index)) {
                std::uint64_t bytes = 0;
                std::uint64_t range_end = 0;
                if (!checked_multiply(static_cast<std::uint64_t>(count), index_size, bytes) ||
                    !checked_add(static_cast<std::uint64_t>(guest_indices), bytes, range_end)) {
                    call.fail(kGlInvalidValue, "element index range overflowed");
                    return false;
                }
                const std::optional<std::uint64_t> tracked_size =
                    lookup_buffer_size(host, share_group, current.element_array_buffer);
                if (tracked_size && range_end > *tracked_size) {
                    call.fail(kGlInvalidOperation, "element buffer range exceeds buffer size");
                    return false;
                }
                // For an unshadowed EBO (e.g. uploaded on GL_ARRAY_BUFFER / GL_COPY_WRITE_BUFFER
                // and later bound to GL_ELEMENT_ARRAY_BUFFER), read back the index range via
                // glMapBufferRange(GL_MAP_READ_BIT) so client-side vertex arrays are validated
                // against the true maximum index instead of risking an OOB read into PROT_NONE.
                bool resolved_from_host = false;
                BufferMapping active_map;
                const BufferMappingKey ebo_key = make_buffer_mapping_key(
                    host.id(), egl_ctx, share_group, current.element_array_buffer,
                    kGlElementArrayBuffer);
                if (!find_mapping(host, ebo_key, active_map) && bytes > 0 &&
                    bytes <= kMaxShadowedEboBytes && is_gles3_or_higher(host).value_or(true)) {
                    if (tracked_size && *tracked_size > 0 &&
                        *tracked_size <= kMaxShadowedEboBytes) {
                        if (const void* full = host.backend().glMapBufferRange(
                                kGlElementArrayBuffer, 0, static_cast<GLsizeiptr>(*tracked_size),
                                kGlMapRead)) {
                            const auto* full_bytes = static_cast<const std::uint8_t*>(full);
                            set_ebo_shadow(host.id(), share_group, current.element_array_buffer,
                                           static_cast<GLsizeiptr>(*tracked_size), full_bytes,
                                           true);
                            max_index = scan_max_element_index(full_bytes + guest_indices, count,
                                                               index_size);
                            host.backend().glUnmapBuffer(kGlElementArrayBuffer);
                            resolved_from_host = true;
                        }
                    } else if (const void* mapped = host.backend().glMapBufferRange(
                                   kGlElementArrayBuffer, static_cast<GLintptr>(guest_indices),
                                   static_cast<GLsizeiptr>(bytes), kGlMapRead)) {
                        max_index = scan_max_element_index(static_cast<const std::uint8_t*>(mapped),
                                                           count, index_size);
                        host.backend().glUnmapBuffer(kGlElementArrayBuffer);
                        resolved_from_host = true;
                    }
                }
                if (!resolved_from_host) {
                    max_index = static_cast<std::uint64_t>(count - 1);
                }
            }
        }
    }
    if (count > 0 && instancecount > 0 &&
        !materialize_client_arrays(host, call, 0, max_index, instancecount)) {
        return false;
    }
    return true;
}

bool zbgl_manual_glDrawElements(HostGl& host, HostGl::Call& call) {
    const GLenum mode = call.scalar<GLenum>(0);
    const GLsizei count = call.scalar<GLsizei>(1);
    const GLenum type = call.scalar<GLenum>(2);
    const std::uint32_t guest_indices = call.arg(3);
    if (!call.valid()) return true;
    const void* driver_indices = nullptr;
    if (!prepare_elements(host, call, count, type, guest_indices, driver_indices)) return true;
    host.backend().glDrawElements(mode, count, type, driver_indices);
    return true;
}

void gl_ctx_apply_batched_draw_arrays(HostGl& host, const GlContextState& current,
                                      GuestThread& thread, GLenum mode, GLint first,
                                      GLsizei count) {
    if (__builtin_expect(first >= 0 && count >= 0 && current.fast_client_mask == 0 &&
                             current.overflow_client_count == 0 && current.gl1_client_mask == 0,
                         1)) {
        host.backend().glDrawArrays(mode, first, count);
        return;
    }
    auto& regs = thread.regs();
    const std::uint32_t saved[4] = {regs[0], regs[1], regs[2], regs[3]};
    regs[0] = static_cast<std::uint32_t>(mode);
    regs[1] = static_cast<std::uint32_t>(first);
    regs[2] = static_cast<std::uint32_t>(count);
    regs[3] = 0;
    HostGl::Call call(host, thread, ZB_GL_HC_glDrawArrays);
    zbgl_manual_glDrawArrays(host, call);
    regs[0] = saved[0];
    regs[1] = saved[1];
    regs[2] = saved[2];
    regs[3] = saved[3];
}

void HostGl::apply_batched_draw_arrays(GuestThread& thread, GLenum mode, GLint first,
                                       GLsizei count) {
    gl_ctx_apply_batched_draw_arrays(*this, ctx_state(*this), thread, mode, first, count);
}

void gl_ctx_apply_batched_draw_elements(HostGl& host, const GlContextState& current,
                                        GuestThread& thread, GLenum mode, GLsizei count,
                                        GLenum type, std::uint32_t guest_indices) {
    if (__builtin_expect(count >= 0 && current.element_array_buffer != 0 &&
                             current.fast_client_mask == 0 &&
                             current.overflow_client_count == 0 && current.gl1_client_mask == 0,
                         1)) {
        host.backend().glDrawElements(
            mode, count, type,
            reinterpret_cast<const void*>(static_cast<std::uintptr_t>(guest_indices)));
        return;
    }
    auto& regs = thread.regs();
    const std::uint32_t saved[4] = {regs[0], regs[1], regs[2], regs[3]};
    regs[0] = static_cast<std::uint32_t>(mode);
    regs[1] = static_cast<std::uint32_t>(count);
    regs[2] = static_cast<std::uint32_t>(type);
    regs[3] = guest_indices;
    HostGl::Call call(host, thread, ZB_GL_HC_glDrawElements);
    zbgl_manual_glDrawElements(host, call);
    regs[0] = saved[0];
    regs[1] = saved[1];
    regs[2] = saved[2];
    regs[3] = saved[3];
}

void HostGl::apply_batched_draw_elements(GuestThread& thread, GLenum mode, GLsizei count,
                                         GLenum type, std::uint32_t guest_indices) {
    gl_ctx_apply_batched_draw_elements(*this, ctx_state(*this), thread, mode, count, type,
                                       guest_indices);
}

bool zbgl_manual_glGetVertexAttribPointerv(HostGl& host, HostGl::Call& call) {
    const GLuint index = call.scalar<GLuint>(0);
    (void)call.scalar<GLenum>(1);
    std::uint32_t* pointer = call.pointer<std::uint32_t>(2, 1, kPageRead | kPageWrite);
    if (!call.valid()) return true;
    if (pointer == nullptr) {
        call.fail(kGlInvalidValue, "vertex attribute pointer output is null");
        return true;
    }
    const GlContextState::Attribute* found = ctx_state(host).find_attribute(index);
    *pointer = found == nullptr ? 0 : found->guest_pointer;
    return true;
}

namespace {

constexpr GLenum kGlInvalidEnum = 0x0500;
constexpr GLenum kGlColorBuffer = 0x1800;

// GLES 3.0 sync objects. A GLsync is a driver pointer, so the guest only ever sees a 32-bit
// handle; the table is process-wide because sync objects are shared between contexts.
std::mutex sync_mutex;
std::vector<GLsync> sync_objects;  // handle - 1 indexes this; a null slot is a deleted object

std::uint32_t register_sync(GLsync sync) {
    if (sync == nullptr) return 0;
    std::lock_guard<std::mutex> lock(sync_mutex);
    for (std::size_t i = 0; i < sync_objects.size(); ++i) {
        if (sync_objects[i] == nullptr) {
            sync_objects[i] = sync;
            return static_cast<std::uint32_t>(i + 1);
        }
    }
    sync_objects.push_back(sync);
    return static_cast<std::uint32_t>(sync_objects.size());
}

GLsync lookup_sync(std::uint32_t handle) {
    std::lock_guard<std::mutex> lock(sync_mutex);
    if (handle == 0 || handle > sync_objects.size()) return nullptr;
    return sync_objects[handle - 1];
}

GLsync release_sync(std::uint32_t handle) {
    std::lock_guard<std::mutex> lock(sync_mutex);
    if (handle == 0 || handle > sync_objects.size()) return nullptr;
    const GLsync sync = sync_objects[handle - 1];
    sync_objects[handle - 1] = nullptr;
    return sync;
}

bool resolve_sync(HostGl& host, HostGl::Call& call, unsigned position, GLsync& sync) {
    const std::uint32_t handle = call.arg(position);
    if (!call.valid()) return false;
    sync = lookup_sync(handle);
    if (sync == nullptr) {
        host.reject(call, kGlInvalidValue, "sync handle is not a live sync object");
        return false;
    }
    return true;
}

// AAPCS32 puts a 64-bit argument in an even register pair (or an 8-byte aligned stack slot),
// low word first.
std::uint64_t argument64(HostGl::Call& call, unsigned low) {
    return static_cast<std::uint64_t>(call.arg(low)) |
           (static_cast<std::uint64_t>(call.arg(low + 1)) << 32);
}

// A guest mirror of a host-mapped buffer range: the driver's mapped memory lives outside the
// guest address space, so glMapBufferRange hands the guest a copy of the range and
// glUnmapBuffer writes it back. Keyed by (host_id, share_group, buffer_id) when non-zero so
// shared EGL contexts share buffer mappings while unshared contexts never collide, falling back
// to (host_id, egl_ctx, target) only when no binding ID is reported.
struct MappingTable {
    std::mutex mutex;
    std::unordered_map<BufferMappingKey, BufferMapping, BufferMappingKeyHash> entries;
};

MappingTable& mapping_table() {
    // Intentionally leaked process-lifetime singleton so GlThreadState::~GlThreadState() can
    // safely migrate local_mappings during thread/process teardown.
    static auto* table = new MappingTable();
    return *table;
}

std::atomic<std::size_t> global_mapping_count{0};

void recycle_evicted_mirrors(const std::vector<BufferMapping>& evicted) {
    for (const auto& m : evicted) {
        if (m.guest == 0 || m.capacity == 0 || m.capacity > kMaxPooledMirrorBlock) continue;
        if (const auto pool = m.pool.lock()) {
            if (!pool->alive.load(std::memory_order_acquire)) continue;
            std::lock_guard<std::mutex> lock(pool->mutex);
            if (pool->blocks.size() < HostGl::kMaxMirrorPoolEntries &&
                pool->bytes + m.capacity <= HostGl::kMaxMirrorPoolBytes) {
                pool->blocks.push_back(HostGl::MirrorBlock{m.guest, m.capacity});
                pool->bytes += m.capacity;
                pool->bytes_approx.store(pool->bytes, std::memory_order_relaxed);
            }
        }
    }
}

GLenum buffer_binding_enum(GLenum target) {
    switch (target) {
    case kGlArrayBuffer: return 0x8894;         // GL_ARRAY_BUFFER_BINDING
    case kGlElementArrayBuffer: return 0x8895;  // GL_ELEMENT_ARRAY_BUFFER_BINDING
    case kGlPixelPackBuffer: return 0x88ED;     // GL_PIXEL_PACK_BUFFER_BINDING
    case kGlPixelUnpackBuffer: return 0x88EF;   // GL_PIXEL_UNPACK_BUFFER_BINDING
    case 0x8A11: return 0x8A28;                 // GL_UNIFORM_BUFFER -> BINDING
    case 0x8C8E: return 0x8C8F;                 // GL_TRANSFORM_FEEDBACK_BUFFER -> BINDING
    case 0x8F36: return 0x8F36;                 // GL_COPY_READ_BUFFER (_BINDING)
    case 0x8F37: return 0x8F37;                 // GL_COPY_WRITE_BUFFER (_BINDING)
    default: return 0;
    }
}

BufferMappingKey make_buffer_mapping_key(std::uint64_t host_id, std::uintptr_t egl_ctx,
                                         std::uint64_t share_group, GLuint bound, GLenum target) {
    if (bound > 0) return BufferMappingKey{host_id, share_group, bound, true};
    return BufferMappingKey{host_id, static_cast<std::uint64_t>(egl_ctx), target, false};
}

BufferMappingKey mapping_key_for_context(HostGl& host, std::uintptr_t ctx,
                                         std::uint64_t share_group, GLenum target,
                                         GLuint* bound_out, bool* binding_known_out) {
    GLuint bound = 0;
    if (host.buffer_binding(target, bound)) {
        if (bound_out != nullptr) *bound_out = bound;
        if (binding_known_out != nullptr) *binding_known_out = true;
        return make_buffer_mapping_key(host.id(), ctx, share_group, bound, target);
    }
    if (binding_known_out != nullptr) *binding_known_out = false;
    const GLenum binding = buffer_binding_enum(target);
    if (binding != 0) {
        GLint buffer = 0;
        frame_probe_add_driver_query();
        host.backend().glGetIntegerv(binding, &buffer);
        if (buffer > 0) {
            bound = static_cast<GLuint>(buffer);
            if (bound_out != nullptr) *bound_out = bound;
            return make_buffer_mapping_key(host.id(), ctx, share_group, bound, target);
        }
    }
    if (bound_out != nullptr) *bound_out = 0;
    return make_buffer_mapping_key(host.id(), ctx, share_group, 0, target);
}

BufferMappingKey mapping_key(HostGl& host, GLenum target, GLuint* bound_out = nullptr,
                             std::uint64_t* share_group_out = nullptr,
                             std::uintptr_t* egl_ctx_out = nullptr,
                             bool* binding_known_out = nullptr) {
    std::uintptr_t ctx = 0;
    std::uint64_t share_group = 0;
    host.current_context_and_share_group(ctx, share_group);
    if (egl_ctx_out != nullptr) *egl_ctx_out = ctx;
    if (share_group_out != nullptr) *share_group_out = share_group;
    return mapping_key_for_context(host, ctx, share_group, target, bound_out, binding_known_out);
}

void migrate_local_mappings(GlThreadState& current) {
    if (current.local_mapping_count == 0) return;
    MappingTable& table = mapping_table();
    std::lock_guard<std::mutex> lock(table.mutex);
    for (std::size_t i = 0; i < current.local_mapping_count; ++i) {
        table.entries[current.local_mappings[i].key] = current.local_mappings[i].mapping;
    }
    current.local_mapping_count = 0;
    global_mapping_count.store(table.entries.size(), std::memory_order_relaxed);
}

void erase_host_mappings(std::uint64_t host_id) {
    MappingTable& table = mapping_table();
    std::lock_guard<std::mutex> lock(table.mutex);
    for (auto it = table.entries.begin(); it != table.entries.end();) {
        if (it->second.host_id == host_id) {
            it = table.entries.erase(it);
        } else {
            ++it;
        }
    }
    global_mapping_count.store(table.entries.size(), std::memory_order_relaxed);
}

void erase_context_mappings(std::uintptr_t egl_ctx, std::uint64_t share_group, bool group_empty) {
    std::vector<BufferMapping> evicted;
    // Evict matching mappings from this thread's local table first.
    for (std::size_t i = 0; i < t_state.local_mapping_count;) {
        const BufferMapping& m = t_state.local_mappings[i].mapping;
        if (m.egl_ctx == egl_ctx || (group_empty && m.share_group == share_group)) {
            evicted.push_back(m);
            t_state.local_mappings[i] = t_state.local_mappings[--t_state.local_mapping_count];
        } else {
            ++i;
        }
    }
    if (global_mapping_count.load(std::memory_order_relaxed) != 0) {
        MappingTable& table = mapping_table();
        std::lock_guard<std::mutex> lock(table.mutex);
        for (auto it = table.entries.begin(); it != table.entries.end();) {
            const BufferMapping& m = it->second;
            if (m.egl_ctx == egl_ctx || (group_empty && m.share_group == share_group)) {
                evicted.push_back(m);
                it = table.entries.erase(it);
            } else {
                ++it;
            }
        }
        global_mapping_count.store(table.entries.size(), std::memory_order_relaxed);
    }
    recycle_evicted_mirrors(evicted);
}

bool find_mapping(HostGl& host, const BufferMappingKey& key, BufferMapping& mapping) {
    GlThreadState& current = state(host);
    for (std::size_t i = 0; i < current.local_mapping_count; ++i) {
        if (current.local_mappings[i].key == key) {
            mapping = current.local_mappings[i].mapping;
            return true;
        }
    }
    if (host.multi_thread_gl_active() || host.multi_context_gl_active()) {
        migrate_local_mappings(current);
    }
    if (global_mapping_count.load(std::memory_order_relaxed) == 0) return false;
    MappingTable& table = mapping_table();
    std::lock_guard<std::mutex> lock(table.mutex);
    const auto found = table.entries.find(key);
    if (found != table.entries.end()) {
        mapping = found->second;
        return true;
    }
    return false;
}

void insert_mapping(HostGl& host, const BufferMappingKey& key, BufferMapping mapping,
                    std::uintptr_t egl_ctx, std::uint64_t share_group) {
    mapping.host_id = host.id();
    mapping.egl_ctx = egl_ctx;
    mapping.share_group = share_group;
    mapping.pool = host.mirror_pool_state();
    if (mapping.buffer_id == 0 && key.is_buffer) {
        mapping.buffer_id = key.object;
    }
    GlThreadState& current = state(host);
    if (!host.multi_thread_gl_active() && !host.multi_context_gl_active()) {
        for (std::size_t i = 0; i < current.local_mapping_count; ++i) {
            if (current.local_mappings[i].key == key) {
                current.local_mappings[i].mapping = std::move(mapping);
                return;
            }
        }
        if (current.local_mapping_count < current.local_mappings.size()) {
            current.local_mappings[current.local_mapping_count++] =
                GlThreadState::LocalMapping{key, std::move(mapping)};
            return;
        }
    } else {
        migrate_local_mappings(current);
    }
    MappingTable& table = mapping_table();
    std::lock_guard<std::mutex> lock(table.mutex);
    table.entries[key] = std::move(mapping);
    global_mapping_count.store(table.entries.size(), std::memory_order_relaxed);
}

bool take_mapping(HostGl& host, const BufferMappingKey& key, BufferMapping& mapping) {
    GlThreadState& current = state(host);
    for (std::size_t i = 0; i < current.local_mapping_count; ++i) {
        if (current.local_mappings[i].key == key) {
            mapping = current.local_mappings[i].mapping;
            current.local_mappings[i] = current.local_mappings[--current.local_mapping_count];
            return true;
        }
    }
    if (host.multi_thread_gl_active() || host.multi_context_gl_active()) {
        migrate_local_mappings(current);
    }
    if (global_mapping_count.load(std::memory_order_relaxed) == 0) return false;
    MappingTable& table = mapping_table();
    std::lock_guard<std::mutex> lock(table.mutex);
    const auto found = table.entries.find(key);
    if (found != table.entries.end()) {
        mapping = found->second;
        table.entries.erase(found);
        global_mapping_count.store(table.entries.size(), std::memory_order_relaxed);
        return true;
    }
    return false;
}

void evict_buffer_mapping(HostGl& host, std::uintptr_t egl_ctx, std::uint64_t share_group,
                          GLuint id) {
    if (id == 0) return;
    const BufferMappingKey key =
        make_buffer_mapping_key(host.id(), egl_ctx, share_group, id, 0);
    BufferMapping orphaned;
    if (take_mapping(host, key, orphaned)) {
        host.release_mirror(orphaned.guest, orphaned.capacity);
    }
}

template <typename T>
bool serve_uniform(HostGl& host, HostGl::Call& call,
                   void (GlBackend::*function)(GLuint, GLint, T*)) {
    const GLuint program = call.scalar<GLuint>(0);
    const GLint location = call.scalar<GLint>(1);
    const auto elements = host.uniform_elements(program, location);
    if (!elements) {
        host.reject(call, kGlInvalidOperation, "uniform location is not active in the program");
        return true;
    }
    T* params = call.pointer<T>(2, *elements, kPageRead | kPageWrite);
    if (call.valid()) (host.backend().*function)(program, location, params);
    return true;
}

// GL_OES_mapbuffer maps a whole data store rather than a range, so it needs the buffer's size
// and translates its access enum to the glMapBufferRange bits the mirror logic is written in.
constexpr GLenum kGlBufferSize = 0x8764;
constexpr GLenum kGlReadOnlyOes = 0x88B8;
constexpr GLenum kGlWriteOnlyOes = 0x88B9;
constexpr GLenum kGlReadWriteOes = 0x88BA;
constexpr GLenum kGlBufferAccessOes = 0x88BB;
constexpr GLenum kGlBufferMapped = 0x88BC;
constexpr GLenum kGlBufferAccessFlags = 0x911F;
constexpr GLenum kGlBufferMapLength = 0x9120;
constexpr GLenum kGlBufferMapOffset = 0x9121;

// glUnmapBuffer (GLES 3.0) and glUnmapBufferOES (GL_OES_mapbuffer) differ only in which driver
// entry point ends the mapping: both write the guest mirror back first.
bool finish_unmap_mirrored(HostGl& host, HostGl::Call& call, GLenum target, GLuint bound_id,
                           std::uint64_t share_group, bool mirrored, const BufferMapping& mapping,
                           bool oes) {
    if (mirrored && mapping.shadow_only) {
        const bool flush_explicit = (mapping.access & kGlMapFlushExplicit) != 0;
        GLboolean result = 1;
        if ((mapping.access & kGlMapWrite) != 0 && !flush_explicit && mapping.length > 0) {
            const std::uint8_t* mirror =
                host.runtime().memory().host_ptr(mapping.guest, mapping.length, kPageRead);
            if (mirror == nullptr) {
                erase_ebo_shadow(host.id(), share_group, bound_id);
                host.reject(call, kGlInvalidOperation, "mapped buffer mirror is unreadable");
                result = 0;
            } else {
                frame_probe_add_map_copy(mapping.length);
                host.backend().glBufferSubData(
                    target, mapping.offset, static_cast<GLsizeiptr>(mapping.length), mirror);
                if (__builtin_expect(g_client_arrays_ever_seen.load(std::memory_order_acquire), 0)) {
                    update_ebo_shadow(host.id(), share_group, bound_id, mapping.offset,
                                      static_cast<GLsizeiptr>(mapping.length), mirror);
                }
            }
        }
        host.release_mirror(mapping.guest, mapping.capacity);
        call.set_result(result);
        return true;
    }
    if (mirrored && (mapping.access & kGlMapWrite) != 0) {
        const bool flush_explicit = (mapping.access & kGlMapFlushExplicit) != 0;
        const std::uint8_t* mirror =
            host.runtime().memory().host_ptr(mapping.guest, mapping.length, kPageRead);
        if (mirror == nullptr) {
            erase_ebo_shadow(host.id(), share_group, bound_id);
            host.reject(call, kGlInvalidOperation, "mapped buffer mirror is unreadable");
        } else {
            // With GL_MAP_FLUSH_EXPLICIT_BIT, glFlushMappedBufferRange already copied every
            // written subrange to the driver pointer; avoid copying the entire range again on unmap.
            if (!flush_explicit) {
                std::memcpy(mapping.data, mirror, static_cast<std::size_t>(mapping.length));
                frame_probe_add_map_copy(mapping.length);
                if (__builtin_expect(g_client_arrays_ever_seen.load(std::memory_order_acquire), 0)) {
                    update_ebo_shadow(host.id(), share_group, bound_id, mapping.offset,
                                      static_cast<GLsizeiptr>(mapping.length), mirror);
                }
            }
            gl_diagnose_map_unmap(mapping.diagnostic, mapping.length, mirror, mapping.data);
        }
    }
    const GLboolean result =
        oes ? host.backend().glUnmapBufferOES(target) : host.backend().glUnmapBuffer(target);
    if (result == 0 && mirrored && (mapping.access & kGlMapWrite) != 0) {
        erase_ebo_shadow(host.id(), share_group, bound_id);
    }
    if (mirrored) host.release_mirror(mapping.guest, mapping.capacity);
    call.set_result(result);
    return true;
}

bool unmap_mirrored(HostGl& host, HostGl::Call& call, bool oes) {
    const GLenum target = call.scalar<GLenum>(0);
    if (!call.valid()) return true;
    GLuint bound_id = 0;
    std::uint64_t share_group = 0;
    const BufferMappingKey key = mapping_key(host, target, &bound_id, &share_group);
    BufferMapping mapping;
    const bool mirrored = take_mapping(host, key, mapping);
    return finish_unmap_mirrored(host, call, target, bound_id, share_group, mirrored, mapping, oes);
}

// glGetBufferPointerv / glGetBufferPointervOES. void** in the guest is one 32-bit slot, and what
// belongs in it is the mirror's guest address, never the driver's mapped pointer.
bool report_buffer_pointer(HostGl& host, HostGl::Call& call) {
    const GLenum target = call.scalar<GLenum>(0);
    const GLenum pname = call.scalar<GLenum>(1);
    std::uint32_t* params = call.pointer<std::uint32_t>(2, 1, kPageRead | kPageWrite);
    if (!call.valid()) return true;
    if (params == nullptr) {
        host.reject(call, kGlInvalidValue, "buffer pointer output is null");
        return true;
    }
    if (pname != kGlBufferMapPointer) {
        host.reject(call, kGlInvalidEnum, "buffer pointer pname is not GL_BUFFER_MAP_POINTER");
        return true;
    }
    const BufferMappingKey key = mapping_key(host, target);
    BufferMapping mapping;
    *params = find_mapping(host, key, mapping) ? mapping.guest : 0;
    return true;
}

// The guest passes an array of 32-bit pointers to strings; the driver needs host-width pointers.
bool guest_string_array(HostGl& host, HostGl::Call& call, unsigned position, std::uint64_t items,
                        std::vector<const GLchar*>& strings) {
    const std::uint32_t* guest_strings =
        call.pointer<const std::uint32_t>(position, items, kPageRead);
    if (!call.valid()) return false;
    if (items != 0 && guest_strings == nullptr) {
        call.fail(kGlInvalidValue, "string array pointer is null");
        return false;
    }
    strings.resize(static_cast<std::size_t>(items));
    for (std::size_t i = 0; i < strings.size(); ++i) {
        strings[i] = guest_string(host, call, guest_strings[i]);
        if (!call.valid()) return false;
    }
    return true;
}

}  // namespace

bool HostGl::can_fast_unmap_buffer(GuestThread& thread) const {
    if (allocator_) return false;
    const GLenum target = static_cast<GLenum>(thread.regs()[0]);
    GLuint bound = 0;
    if (!buffer_binding(target, bound)) return false;
    std::uintptr_t ctx = 0;
    std::uint64_t share_group = 0;
    current_context_and_share_group(ctx, share_group);
    const BufferMappingKey key =
        make_buffer_mapping_key(id_, ctx, share_group, bound, target);
    const GlThreadState& current = state(*this);
    for (std::size_t i = 0; i < current.local_mapping_count; ++i) {
        if (current.local_mappings[i].key == key) {
            return can_push_local_mirror(current, current.local_mappings[i].mapping.capacity);
        }
    }
    if (global_mapping_count.load(std::memory_order_relaxed) == 0) return false;
    MappingTable& table = mapping_table();
    std::lock_guard<std::mutex> lock(table.mutex);
    const auto found = table.entries.find(key);
    if (found == table.entries.end()) return false;
    return can_push_local_mirror(current, found->second.capacity);
}

bool HostGl::try_fast_unmap_buffer(GuestThread& thread, std::uint32_t index, bool oes) {
    if (allocator_) return false;
    const GLenum target = static_cast<GLenum>(thread.regs()[0]);
    GLuint bound = 0;
    if (!buffer_binding(target, bound)) return false;
    std::uintptr_t ctx = 0;
    std::uint64_t share_group = 0;
    current_context_and_share_group(ctx, share_group);
    const BufferMappingKey key =
        make_buffer_mapping_key(id_, ctx, share_group, bound, target);
    GlThreadState& current = state(*this);
    BufferMapping mapping;
    bool taken = false;
    for (std::size_t i = 0; i < current.local_mapping_count; ++i) {
        if (current.local_mappings[i].key == key) {
            if (!can_push_local_mirror(current, current.local_mappings[i].mapping.capacity)) {
                return false;
            }
            mapping = current.local_mappings[i].mapping;
            current.local_mappings[i] = current.local_mappings[--current.local_mapping_count];
            taken = true;
            break;
        }
    }
    if (!taken) {
        if (multi_thread_gl_active() || multi_context_gl_active()) {
            migrate_local_mappings(current);
        }
        if (global_mapping_count.load(std::memory_order_relaxed) == 0) return false;
        MappingTable& table = mapping_table();
        std::lock_guard<std::mutex> lock(table.mutex);
        const auto found = table.entries.find(key);
        if (found == table.entries.end()) return false;
        if (!can_push_local_mirror(current, found->second.capacity)) return false;
        mapping = found->second;
        table.entries.erase(found);
        global_mapping_count.store(table.entries.size(), std::memory_order_relaxed);
    }
    if (mapping.shadow_only && (mapping.access & kGlMapFlushExplicit) != 0) {
        // Ultra-lightweight release: glFlushMappedBufferRange already uploaded written subranges
        // and we already verified can_push_local_mirror above, so skip Call setup and driver I/O.
        current.local_mirror_pool.push_back(
            GlThreadState::ThreadMirrorBlock{mapping.guest, mapping.capacity});
        current.local_mirror_pool_bytes += mapping.capacity;
        thread.regs()[0] = 1;
        thread.regs()[1] = 0;
        return true;
    }
    Call call(*this, thread, index);
    return finish_unmap_mirrored(*this, call, target, bound, share_group, /*mirrored=*/true,
                                 mapping, oes);
}

bool zbgl_manual_glGetStringi(HostGl& host, HostGl::Call& call) {
    const GLenum name = call.scalar<GLenum>(0);
    const GLuint index = call.scalar<GLuint>(1);
    if (!call.valid()) return true;
    GlThreadState& current = state(host);
    const std::uint64_t egl_gen = runtime_report().egl_current_generation();
    current.ensure_strings_epoch(egl_gen);
    const std::uint64_t key = (static_cast<std::uint64_t>(name) << 32) | index;
    const auto cached = current.indexed_strings.find(key);
    if (cached != current.indexed_strings.end()) {
        call.set_result(cached->second);
        return true;
    }
    if (name == kGlExtensions) {
        const std::vector<std::string>& served = served_extensions(host);
        if (index >= served.size()) {
            host.reject(call, kGlInvalidValue, "extension index is out of range");
            return true;
        }
        if (const std::uint32_t address = answer_with_string(host, call, served[index])) {
            current.indexed_strings[key] = address;
        }
        return true;
    }
    const GLubyte* source = host.backend().glGetStringi(name, index);
    if (source == nullptr) return true;
    constexpr std::size_t kMaxDriverString = 64u << 20;
    const std::size_t length = strnlen(reinterpret_cast<const char*>(source), kMaxDriverString);
    if (length == kMaxDriverString) {
        host.reject(call, kGlInvalidOperation, "driver string exceeds 64 MiB");
        return true;
    }
    if (const std::uint32_t address = answer_with_string(
            host, call, std::string_view(reinterpret_cast<const char*>(source), length))) {
        current.indexed_strings[key] = address;
    }
    return true;
}

bool HostGl::try_intercept_buffer_parameter(Call& call) {
    const std::uint32_t idx = call.index();
    if (idx != ZB_GL_HC_glGetBufferParameteriv && idx != ZB_GL_HC_glGetBufferParameteri64v) {
        return false;
    }
    const GLenum target = call.scalar<GLenum>(0);
    const GLenum pname = call.scalar<GLenum>(1);
    if (!call.valid()) return true;
    if (pname != kGlBufferMapped && pname != kGlBufferMapOffset && pname != kGlBufferMapLength &&
        pname != kGlBufferAccessFlags && pname != kGlBufferAccessOes) {
        return false;
    }
    const BufferMappingKey key = mapping_key(*this, target);
    BufferMapping mapping;
    if (!find_mapping(*this, key, mapping) || !mapping.shadow_only) {
        return false;
    }
    std::int64_t value = 0;
    switch (pname) {
    case kGlBufferMapped: value = 1; break;
    case kGlBufferMapOffset: value = static_cast<std::int64_t>(mapping.offset); break;
    case kGlBufferMapLength: value = static_cast<std::int64_t>(mapping.length); break;
    case kGlBufferAccessFlags: value = static_cast<std::int64_t>(mapping.access); break;
    case kGlBufferAccessOes: value = static_cast<std::int64_t>(kGlWriteOnlyOes); break;
    default: return false;
    }
    if (idx == ZB_GL_HC_glGetBufferParameteriv) {
        GLint* params = call.pointer<GLint>(2, 1u, kPageRead | kPageWrite);
        if (!call.valid()) return true;
        if (params == nullptr) {
            call.fail(kGlInvalidValue, "buffer parameter output is null");
            return true;
        }
        *params = static_cast<GLint>(value);
    } else {
        GLint64* params = call.pointer<GLint64>(2, 1u, kPageRead | kPageWrite);
        if (!call.valid()) return true;
        if (params == nullptr) {
            call.fail(kGlInvalidValue, "buffer parameter output is null");
            return true;
        }
        *params = static_cast<GLint64>(value);
    }
    return true;
}

bool zbgl_manual_glMapBufferRange(HostGl& host, HostGl::Call& call) {
    const GLenum target = call.scalar<GLenum>(0);
    const GLintptr offset = call.scalar<GLintptr>(1);
    const GLsizeiptr length = call.scalar<GLsizeiptr>(2);
    const GLbitfield access = call.scalar<GLbitfield>(3);
    if (!call.valid()) return true;
    std::uint64_t range_end = 0;
    if (offset < 0 || length <= 0 ||
        !checked_add(static_cast<std::uint64_t>(offset), static_cast<std::uint64_t>(length),
                     range_end)) {
        host.reject(call, kGlInvalidValue, "mapped range offset or length is invalid");
        return true;
    }
    GLuint bound_id = 0;
    std::uint64_t share_group = 0;
    std::uintptr_t egl_ctx = 0;
    bool binding_known = false;
    const BufferMappingKey key =
        mapping_key(host, target, &bound_id, &share_group, &egl_ctx, &binding_known);
    if (bound_id != 0) {
        if (const auto tracked_size = lookup_buffer_size(host, share_group, bound_id);
            tracked_size && range_end > *tracked_size) {
            host.reject(call, kGlInvalidValue, "mapped range exceeds buffer size");
            return true;
        }
    }
    BufferMapping existing;
    if (find_mapping(host, key, existing)) {
        gl_diagnose_map_collision(host, target, existing.diagnostic);
        host.reject(call, kGlInvalidOperation, "buffer target is already mapped");
        return true;
    }
    constexpr GLbitfield kGlMapUnsynchronized = 0x0020;
    const GLbitfield kFastShadowAllowedBits = kGlMapWrite | kGlMapInvalidateRange |
                                              kGlMapInvalidateBuffer | kGlMapFlushExplicit |
                                              kGlMapUnsynchronized;
    const bool can_shadow =
        !gl_diagnostics_enabled() &&
        binding_known && bound_id != 0 &&
        (access & kGlMapRead) == 0 && (access & kGlMapWrite) != 0 &&
        (access & (kGlMapInvalidateRange | kGlMapInvalidateBuffer)) != 0 &&
        (access & ~kFastShadowAllowedBits) == 0;
    if (can_shadow) {
        std::size_t mirror_capacity = 0;
        const auto address = host.acquire_mirror(static_cast<std::size_t>(length), mirror_capacity);
        std::uint8_t* mirror =
            address ? host.runtime().memory().host_ptr(*address, static_cast<std::uint64_t>(length),
                                                       kPageRead | kPageWrite)
                    : nullptr;
        if (mirror == nullptr) {
            if (address) host.release_mirror(*address, mirror_capacity);
            host.reject(call, kGlOutOfMemory, "guest mirror for the mapped buffer range failed");
            return true;
        }
        insert_mapping(host, key,
                       BufferMapping{*address, nullptr, static_cast<std::uint64_t>(length),
                                     mirror_capacity, access, offset, true, {}},
                       egl_ctx, share_group);
        call.set_result(*address);
        return true;
    }
    void* mapped = host.backend().glMapBufferRange(target, offset, length, access);
    if (mapped == nullptr) return true;  // The driver queued its own error; the guest gets NULL.
    std::size_t mirror_capacity = 0;
    const auto address = host.acquire_mirror(static_cast<std::size_t>(length), mirror_capacity);
    std::uint8_t* mirror =
        address ? host.runtime().memory().host_ptr(*address, static_cast<std::uint64_t>(length),
                                                   kPageRead | kPageWrite)
                : nullptr;
    if (mirror == nullptr) {
        if (address) host.release_mirror(*address, mirror_capacity);
        host.backend().glUnmapBuffer(target);
        host.reject(call, kGlOutOfMemory, "guest mirror for the mapped buffer range failed");
        return true;
    }
    // GL_MAP_INVALIDATE_RANGE_BIT / GL_MAP_INVALIDATE_BUFFER_BIT say the previous contents are
    // undefined, so they are never copied in; otherwise a reader and a partial writer both need
    // to see what the buffer holds now.
    const bool invalidated = (access & (kGlMapInvalidateRange | kGlMapInvalidateBuffer)) != 0;
    if (!invalidated && (access & (kGlMapRead | kGlMapWrite)) != 0) {
        std::memcpy(mirror, mapped, static_cast<std::size_t>(length));
    }
    const GlMapDiagnostic diagnostic =
        gl_diagnose_map(host, target, offset, length, access, *address, mirror,
                        static_cast<const std::uint8_t*>(mapped));
    insert_mapping(host, key,
                   BufferMapping{*address, static_cast<std::uint8_t*>(mapped),
                                 static_cast<std::uint64_t>(length), mirror_capacity, access,
                                 offset, false, diagnostic},
                   egl_ctx, share_group);
    call.set_result(*address);
    return true;
}

bool zbgl_manual_glUnmapBuffer(HostGl& host, HostGl::Call& call) {
    return unmap_mirrored(host, call, false);
}

bool zbgl_manual_glFlushMappedBufferRange(HostGl& host, HostGl::Call& call) {
    const GLenum target = call.scalar<GLenum>(0);
    const GLintptr offset = call.scalar<GLintptr>(1);
    const GLsizeiptr length = call.scalar<GLsizeiptr>(2);
    if (!call.valid()) return true;
    GLuint bound_id = 0;
    std::uint64_t share_group = 0;
    const BufferMappingKey key = mapping_key(host, target, &bound_id, &share_group);
    BufferMapping mapping;
    if (find_mapping(host, key, mapping)) {
        if ((mapping.access & kGlMapFlushExplicit) == 0) {
            host.reject(call, kGlInvalidOperation,
                        "glFlushMappedBufferRange requires GL_MAP_FLUSH_EXPLICIT_BIT");
            return true;
        }
        // The flushed range is relative to the start of the mapped range.
        std::uint64_t flush_end = 0;
        if (offset < 0 || length < 0 ||
            !checked_add(static_cast<std::uint64_t>(offset), static_cast<std::uint64_t>(length),
                         flush_end) ||
            flush_end > mapping.length) {
            host.reject(call, kGlInvalidValue, "flushed range is outside the mapped range");
            return true;
        }
        if ((mapping.access & kGlMapWrite) != 0) {
            const std::uint8_t* mirror =
                length == 0
                    ? nullptr
                    : host.runtime().memory().host_ptr(
                          mapping.guest + static_cast<std::uint32_t>(offset),
                          static_cast<std::uint64_t>(length), kPageRead);
            if (length > 0 && mirror == nullptr) {
                erase_ebo_shadow(host.id(), share_group, bound_id);
                host.reject(call, kGlInvalidOperation, "mapped buffer mirror is unreadable");
                return true;
            }
            if (mapping.shadow_only) {
                if (length > 0) {
                    frame_probe_add_map_copy(static_cast<std::uint64_t>(length));
                    host.backend().glBufferSubData(target, mapping.offset + offset, length, mirror);
                    if (__builtin_expect(g_client_arrays_ever_seen.load(std::memory_order_acquire),
                                         0)) {
                        update_ebo_shadow(host.id(), share_group, bound_id, mapping.offset + offset,
                                          length, mirror);
                    }
                }
                return true;
            }
            if (length > 0) {
                std::memcpy(mapping.data + offset, mirror, static_cast<std::size_t>(length));
                frame_probe_add_map_copy(static_cast<std::uint64_t>(length));
                if (__builtin_expect(g_client_arrays_ever_seen.load(std::memory_order_acquire),
                                     0)) {
                    update_ebo_shadow(host.id(), share_group, bound_id, mapping.offset + offset,
                                      length, mirror);
                }
                gl_diagnose_map_flush(mapping.diagnostic, offset, length, mirror,
                                      mapping.data + offset);
            }
        } else if (mapping.shadow_only) {
            return true;
        }
    }
    host.backend().glFlushMappedBufferRange(target, offset, length);
    return true;
}

bool zbgl_manual_glGetBufferPointerv(HostGl& host, HostGl::Call& call) {
    return report_buffer_pointer(host, call);
}

// GL_OES_mapbuffer: the GLES 2.0 spelling of the same three entry points. glMapBufferOES maps
// the whole data store, so the mirror is the buffer's GL_BUFFER_SIZE bytes.
bool zbgl_manual_glMapBufferOES(HostGl& host, HostGl::Call& call) {
    const GLenum target = call.scalar<GLenum>(0);
    const GLenum access = call.scalar<GLenum>(1);
    if (!call.valid()) return true;
    GLbitfield bits = 0;
    switch (access) {
    case kGlReadOnlyOes: bits = kGlMapRead; break;
    case kGlWriteOnlyOes: bits = kGlMapWrite; break;
    case kGlReadWriteOes: bits = kGlMapRead | kGlMapWrite; break;
    default:
        host.reject(call, kGlInvalidEnum, "glMapBufferOES access is not a GL_*_ONLY enum");
        return true;
    }
    std::uint64_t share_group = 0;
    std::uintptr_t egl_ctx = 0;
    const BufferMappingKey key = mapping_key(host, target, nullptr, &share_group, &egl_ctx);
    BufferMapping existing;
    if (find_mapping(host, key, existing)) {
        host.reject(call, kGlInvalidOperation, "buffer target is already mapped");
        return true;
    }
    GLint size = 0;
    host.backend().glGetBufferParameteriv(target, kGlBufferSize, &size);
    if (size <= 0) {
        host.reject(call, kGlInvalidOperation, "no buffer with a data store is bound to the target");
        return true;
    }
    void* mapped = host.backend().glMapBufferOES(target, access);
    if (mapped == nullptr) return true;  // The driver queued its own error; the guest gets NULL.
    std::size_t mirror_capacity = 0;
    const auto address = host.acquire_mirror(static_cast<std::size_t>(size), mirror_capacity);
    std::uint8_t* mirror =
        address ? host.runtime().memory().host_ptr(*address, static_cast<std::uint64_t>(size),
                                                   kPageRead | kPageWrite)
                : nullptr;
    if (mirror == nullptr) {
        if (address) host.release_mirror(*address, mirror_capacity);
        host.backend().glUnmapBufferOES(target);
        host.reject(call, kGlOutOfMemory, "guest mirror for the mapped buffer failed");
        return true;
    }
    // Unlike glMapBufferRange there is no invalidate bit: the data store keeps its contents, so
    // a partial writer must see them.
    std::memcpy(mirror, mapped, static_cast<std::size_t>(size));
    const GlMapDiagnostic diagnostic =
        gl_diagnose_map(host, target, 0, size, bits, *address, mirror,
                        static_cast<const std::uint8_t*>(mapped));
    insert_mapping(host, key,
                   BufferMapping{*address, static_cast<std::uint8_t*>(mapped),
                                 static_cast<std::uint64_t>(size), mirror_capacity, bits, 0,
                                 false, diagnostic},
                   egl_ctx, share_group);
    call.set_result(*address);
    return true;
}

bool zbgl_manual_glUnmapBufferOES(HostGl& host, HostGl::Call& call) {
    return unmap_mirrored(host, call, true);
}

bool zbgl_manual_glGetBufferPointervOES(HostGl& host, HostGl::Call& call) {
    return report_buffer_pointer(host, call);
}

bool zbgl_manual_glTexImage3D(HostGl& host, HostGl::Call& call) {
    const GLenum target = call.scalar<GLenum>(0);
    const GLint level = call.scalar<GLint>(1);
    const GLint internalformat = call.scalar<GLint>(2);
    const GLsizei width = call.scalar<GLsizei>(3);
    const GLsizei height = call.scalar<GLsizei>(4);
    const GLsizei depth = call.scalar<GLsizei>(5);
    const GLint border = call.scalar<GLint>(6);
    const GLenum format = call.scalar<GLenum>(7);
    const GLenum type = call.scalar<GLenum>(8);
    void* pixels = nullptr;
    if (!pixel_pointer(host, call, false, format, type, width, height, depth,
                       true, 9, kPageRead, pixels)) return true;
    host.backend().glTexImage3D(target, level, internalformat, width, height, depth, border,
                                format, type, pixels);
    return true;
}

bool zbgl_manual_glTexSubImage3D(HostGl& host, HostGl::Call& call) {
    const GLenum target = call.scalar<GLenum>(0);
    const GLint level = call.scalar<GLint>(1);
    const GLint xoffset = call.scalar<GLint>(2);
    const GLint yoffset = call.scalar<GLint>(3);
    const GLint zoffset = call.scalar<GLint>(4);
    const GLsizei width = call.scalar<GLsizei>(5);
    const GLsizei height = call.scalar<GLsizei>(6);
    const GLsizei depth = call.scalar<GLsizei>(7);
    const GLenum format = call.scalar<GLenum>(8);
    const GLenum type = call.scalar<GLenum>(9);
    void* pixels = nullptr;
    if (!pixel_pointer(host, call, false, format, type, width, height, depth,
                       true, 10, kPageRead, pixels)) return true;
    host.backend().glTexSubImage3D(target, level, xoffset, yoffset, zoffset, width, height, depth,
                                   format, type, pixels);
    return true;
}

namespace {

bool compressed_pixel_pointer(HostGl& host, HostGl::Call& call, GLsizei imageSize,
                              unsigned position, const void*& out) {
    if (!call.valid()) return false;
    if (imageSize < 0) {
        host.reject(call, kGlInvalidValue, "compressed image size is negative");
        return false;
    }
    const std::uint32_t guest_address = call.arg(position);
    if (host.pixel_buffer(false) != 0) {
        out = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(guest_address));
        return true;
    }
    if (guest_address == 0) {
        out = nullptr;
        return true;
    }
    const std::uint8_t* ptr = host.runtime().memory().host_ptr(
        guest_address, static_cast<std::uint64_t>(imageSize), kPageRead);
    if (imageSize != 0 && ptr == nullptr) {
        call.fail(kGlInvalidValue, "compressed texture data is unreadable");
        return false;
    }
    out = ptr;
    return true;
}

}  // namespace

bool zbgl_manual_glCompressedTexImage2D(HostGl& host, HostGl::Call& call) {
    const GLenum target = call.scalar<GLenum>(0);
    const GLint level = call.scalar<GLint>(1);
    const GLenum internalformat = call.scalar<GLenum>(2);
    const GLsizei width = call.scalar<GLsizei>(3);
    const GLsizei height = call.scalar<GLsizei>(4);
    const GLint border = call.scalar<GLint>(5);
    const GLsizei imageSize = call.scalar<GLsizei>(6);
    const void* data = nullptr;
    if (!compressed_pixel_pointer(host, call, imageSize, 7, data)) return true;
    host.backend().glCompressedTexImage2D(target, level, internalformat, width, height, border,
                                          imageSize, data);
    return true;
}

bool zbgl_manual_glCompressedTexSubImage2D(HostGl& host, HostGl::Call& call) {
    const GLenum target = call.scalar<GLenum>(0);
    const GLint level = call.scalar<GLint>(1);
    const GLint xoffset = call.scalar<GLint>(2);
    const GLint yoffset = call.scalar<GLint>(3);
    const GLsizei width = call.scalar<GLsizei>(4);
    const GLsizei height = call.scalar<GLsizei>(5);
    const GLenum format = call.scalar<GLenum>(6);
    const GLsizei imageSize = call.scalar<GLsizei>(7);
    const void* data = nullptr;
    if (!compressed_pixel_pointer(host, call, imageSize, 8, data)) return true;
    host.backend().glCompressedTexSubImage2D(target, level, xoffset, yoffset, width, height, format,
                                             imageSize, data);
    return true;
}

bool zbgl_manual_glCompressedTexImage3D(HostGl& host, HostGl::Call& call) {
    const GLenum target = call.scalar<GLenum>(0);
    const GLint level = call.scalar<GLint>(1);
    const GLenum internalformat = call.scalar<GLenum>(2);
    const GLsizei width = call.scalar<GLsizei>(3);
    const GLsizei height = call.scalar<GLsizei>(4);
    const GLsizei depth = call.scalar<GLsizei>(5);
    const GLint border = call.scalar<GLint>(6);
    const GLsizei imageSize = call.scalar<GLsizei>(7);
    const void* data = nullptr;
    if (!compressed_pixel_pointer(host, call, imageSize, 8, data)) return true;
    host.backend().glCompressedTexImage3D(target, level, internalformat, width, height, depth,
                                          border, imageSize, data);
    return true;
}

bool zbgl_manual_glCompressedTexSubImage3D(HostGl& host, HostGl::Call& call) {
    const GLenum target = call.scalar<GLenum>(0);
    const GLint level = call.scalar<GLint>(1);
    const GLint xoffset = call.scalar<GLint>(2);
    const GLint yoffset = call.scalar<GLint>(3);
    const GLint zoffset = call.scalar<GLint>(4);
    const GLsizei width = call.scalar<GLsizei>(5);
    const GLsizei height = call.scalar<GLsizei>(6);
    const GLsizei depth = call.scalar<GLsizei>(7);
    const GLenum format = call.scalar<GLenum>(8);
    const GLsizei imageSize = call.scalar<GLsizei>(9);
    const void* data = nullptr;
    if (!compressed_pixel_pointer(host, call, imageSize, 10, data)) return true;
    host.backend().glCompressedTexSubImage3D(target, level, xoffset, yoffset, zoffset, width,
                                             height, depth, format, imageSize, data);
    return true;
}

bool zbgl_manual_glDrawArraysInstanced(HostGl& host, HostGl::Call& call) {
    const GLenum mode = call.scalar<GLenum>(0);
    const GLint first = call.scalar<GLint>(1);
    const GLsizei count = call.scalar<GLsizei>(2);
    const GLsizei instancecount = call.scalar<GLsizei>(3);
    if (!call.valid()) return true;
    if (instancecount < 0) {
        call.fail(kGlInvalidValue, "instance count is negative");
        return true;
    }
    if (count > 0 && instancecount > 0) {
        if (first < 0 || !materialize_client_arrays(
                             host, call, static_cast<std::uint64_t>(first),
                             static_cast<std::uint64_t>(first) + static_cast<std::uint64_t>(count) - 1,
                             instancecount)) {
            return true;
        }
    }
    host.backend().glDrawArraysInstanced(mode, first, count, instancecount);
    return true;
}

bool zbgl_manual_glDrawElementsInstanced(HostGl& host, HostGl::Call& call) {
    const GLenum mode = call.scalar<GLenum>(0);
    const GLsizei count = call.scalar<GLsizei>(1);
    const GLenum type = call.scalar<GLenum>(2);
    const std::uint32_t guest_indices = call.arg(3);
    const GLsizei instancecount = call.scalar<GLsizei>(4);
    if (!call.valid()) return true;
    if (instancecount < 0) {
        call.fail(kGlInvalidValue, "instance count is negative");
        return true;
    }
    const void* driver_indices = nullptr;
    if (!prepare_elements(host, call, count, type, guest_indices, driver_indices, instancecount)) {
        return true;
    }
    host.backend().glDrawElementsInstanced(mode, count, type, driver_indices, instancecount);
    return true;
}

void gl_ctx_apply_batched_draw_arrays_instanced(HostGl& host, const GlContextState& current,
                                                GuestThread& thread, GLenum mode, GLint first,
                                                GLsizei count, GLsizei instancecount) {
    if (__builtin_expect(first >= 0 && count >= 0 && instancecount >= 0 &&
                             current.fast_client_mask == 0 &&
                             current.overflow_client_count == 0 && current.gl1_client_mask == 0,
                         1)) {
        host.backend().glDrawArraysInstanced(mode, first, count, instancecount);
        return;
    }
    auto& regs = thread.regs();
    const std::uint32_t saved[4] = {regs[0], regs[1], regs[2], regs[3]};
    struct RegsGuard {
        std::array<std::uint32_t, 16>& r;
        const std::uint32_t (&s)[4];
        ~RegsGuard() {
            r[0] = s[0];
            r[1] = s[1];
            r[2] = s[2];
            r[3] = s[3];
        }
    } guard{regs, saved};
    regs[0] = static_cast<std::uint32_t>(mode);
    regs[1] = static_cast<std::uint32_t>(first);
    regs[2] = static_cast<std::uint32_t>(count);
    regs[3] = static_cast<std::uint32_t>(instancecount);
    HostGl::Call call(host, thread, ZB_GL_HC_glDrawArraysInstanced);
    if (instancecount < 0) {
        call.fail(kGlInvalidValue, "instance count is negative");
        return;
    }
    if (count > 0 && instancecount > 0) {
        if (first < 0 || !materialize_client_arrays(
                             host, call, static_cast<std::uint64_t>(first),
                             static_cast<std::uint64_t>(first) + static_cast<std::uint64_t>(count) - 1,
                             instancecount)) {
            return;
        }
    }
    host.backend().glDrawArraysInstanced(mode, first, count, instancecount);
}

void HostGl::apply_batched_draw_arrays_instanced(GuestThread& thread, GLenum mode, GLint first,
                                                 GLsizei count, GLsizei instancecount) {
    gl_ctx_apply_batched_draw_arrays_instanced(*this, ctx_state(*this), thread, mode, first, count,
                                               instancecount);
}

void gl_ctx_apply_batched_draw_elements_instanced(HostGl& host, const GlContextState& current,
                                                  GuestThread& thread, GLenum mode, GLsizei count,
                                                  GLenum type, std::uint32_t guest_indices,
                                                  GLsizei instancecount) {
    if (__builtin_expect(count >= 0 && instancecount >= 0 && current.element_array_buffer != 0 &&
                             current.fast_client_mask == 0 &&
                             current.overflow_client_count == 0 && current.gl1_client_mask == 0,
                         1)) {
        host.backend().glDrawElementsInstanced(
            mode, count, type,
            reinterpret_cast<const void*>(static_cast<std::uintptr_t>(guest_indices)),
            instancecount);
        return;
    }
    auto& regs = thread.regs();
    const std::uint32_t saved[4] = {regs[0], regs[1], regs[2], regs[3]};
    struct RegsGuard {
        std::array<std::uint32_t, 16>& r;
        const std::uint32_t (&s)[4];
        ~RegsGuard() {
            r[0] = s[0];
            r[1] = s[1];
            r[2] = s[2];
            r[3] = s[3];
        }
    } guard{regs, saved};
    regs[0] = static_cast<std::uint32_t>(mode);
    regs[1] = static_cast<std::uint32_t>(count);
    regs[2] = static_cast<std::uint32_t>(type);
    regs[3] = guest_indices;
    HostGl::Call call(host, thread, ZB_GL_HC_glDrawElementsInstanced);
    if (instancecount < 0) {
        call.fail(kGlInvalidValue, "instance count is negative");
        return;
    }
    const void* driver_indices = nullptr;
    if (!prepare_elements(host, call, count, type, guest_indices, driver_indices, instancecount)) {
        return;
    }
    host.backend().glDrawElementsInstanced(mode, count, type, driver_indices, instancecount);
}

void HostGl::apply_batched_draw_elements_instanced(GuestThread& thread, GLenum mode, GLsizei count,
                                                   GLenum type, std::uint32_t guest_indices,
                                                   GLsizei instancecount) {
    gl_ctx_apply_batched_draw_elements_instanced(*this, ctx_state(*this), thread, mode, count, type,
                                                 guest_indices, instancecount);
}

bool zbgl_manual_glDrawRangeElements(HostGl& host, HostGl::Call& call) {
    const GLenum mode = call.scalar<GLenum>(0);
    const GLuint start = call.scalar<GLuint>(1);
    const GLuint end = call.scalar<GLuint>(2);
    const GLsizei count = call.scalar<GLsizei>(3);
    const GLenum type = call.scalar<GLenum>(4);
    const std::uint32_t guest_indices = call.arg(5);
    if (!call.valid()) return true;
    const void* driver_indices = nullptr;
    if (!prepare_elements(host, call, count, type, guest_indices, driver_indices)) return true;
    host.backend().glDrawRangeElements(mode, start, end, count, type, driver_indices);
    return true;
}

bool zbgl_manual_glVertexAttribIPointer(HostGl& host, HostGl::Call& call) {
    const GLuint index = call.scalar<GLuint>(0);
    GlContextState& current = ctx_state(host);
    GlContextState::Attribute& attribute = current.attribute_mut(index);
    attribute.defined = true;
    attribute.size = call.scalar<GLint>(1);
    attribute.type = call.scalar<GLenum>(2);
    attribute.normalized = 0;
    attribute.stride = call.scalar<GLsizei>(3);
    attribute.guest_pointer = call.arg(4);
    attribute.integer = true;
    attribute.buffer = current.array_buffer;
    current.refresh_client_flag(index, attribute);
    if (!call.valid()) return true;
    if (attribute.buffer != 0) {
        host.backend().glVertexAttribIPointer(
            index, attribute.size, attribute.type, attribute.stride,
            reinterpret_cast<const void*>(static_cast<std::uintptr_t>(attribute.guest_pointer)));
    }
    return true;
}

bool zbgl_manual_glGetUniformuiv(HostGl& host, HostGl::Call& call) {
    return serve_uniform(host, call, &GlBackend::glGetUniformuiv);
}

bool zbgl_manual_glGetInteger64v(HostGl& host, HostGl::Call& call) {
    return serve_pname(host, call, &GlBackend::glGetInteger64v);
}

bool zbgl_manual_glGetFragDataLocation(HostGl& host, HostGl::Call& call) {
    const GLuint program = call.scalar<GLuint>(0);
    const GLchar* name = guest_string(host, call, call.arg(1));
    if (call.valid()) call.set_result(host.backend().glGetFragDataLocation(program, name));
    return true;
}

bool zbgl_manual_glGetUniformBlockIndex(HostGl& host, HostGl::Call& call) {
    const GLuint program = call.scalar<GLuint>(0);
    const GLchar* name = guest_string(host, call, call.arg(1));
    if (call.valid()) call.set_result(host.backend().glGetUniformBlockIndex(program, name));
    return true;
}

namespace {

// GL_COLOR takes four components; GL_DEPTH and GL_STENCIL take one.
std::uint64_t clear_buffer_elements(GLenum buffer) { return buffer == kGlColorBuffer ? 4 : 1; }

}  // namespace

bool zbgl_manual_glClearBufferiv(HostGl& host, HostGl::Call& call) {
    const GLenum buffer = call.scalar<GLenum>(0);
    const GLint drawbuffer = call.scalar<GLint>(1);
    const GLint* value = call.pointer<const GLint>(2, clear_buffer_elements(buffer), kPageRead);
    if (call.valid()) host.backend().glClearBufferiv(buffer, drawbuffer, value);
    return true;
}

bool zbgl_manual_glClearBufferuiv(HostGl& host, HostGl::Call& call) {
    const GLenum buffer = call.scalar<GLenum>(0);
    const GLint drawbuffer = call.scalar<GLint>(1);
    const GLuint* value = call.pointer<const GLuint>(2, clear_buffer_elements(buffer), kPageRead);
    if (call.valid()) host.backend().glClearBufferuiv(buffer, drawbuffer, value);
    return true;
}

bool zbgl_manual_glClearBufferfv(HostGl& host, HostGl::Call& call) {
    const GLenum buffer = call.scalar<GLenum>(0);
    const GLint drawbuffer = call.scalar<GLint>(1);
    const GLfloat* value = call.pointer<const GLfloat>(2, clear_buffer_elements(buffer), kPageRead);
    if (call.valid()) host.backend().glClearBufferfv(buffer, drawbuffer, value);
    return true;
}

bool zbgl_manual_glGetUniformIndices(HostGl& host, HostGl::Call& call) {
    const GLuint program = call.scalar<GLuint>(0);
    const GLsizei count = call.scalar<GLsizei>(1);
    if (!call.valid()) return true;
    if (count < 0) {
        call.fail(kGlInvalidValue, "uniform name count is negative");
        return true;
    }
    const std::uint64_t items = call.length(count);
    std::vector<const GLchar*> names;
    if (!guest_string_array(host, call, 2, items, names)) return true;
    GLuint* indices = call.pointer<GLuint>(3, items, kPageRead | kPageWrite);
    if (!call.valid()) return true;
    if (items != 0 && indices == nullptr) {
        host.reject(call, kGlInvalidValue, "uniform index output is null");
        return true;
    }
    host.backend().glGetUniformIndices(program, count, names.empty() ? nullptr : names.data(),
                                       indices);
    return true;
}

bool zbgl_manual_glTransformFeedbackVaryings(HostGl& host, HostGl::Call& call) {
    const GLuint program = call.scalar<GLuint>(0);
    const GLsizei count = call.scalar<GLsizei>(1);
    const GLenum bufferMode = call.scalar<GLenum>(3);
    if (!call.valid()) return true;
    if (count < 0) {
        call.fail(kGlInvalidValue, "varying count is negative");
        return true;
    }
    const std::uint64_t items = call.length(count);
    std::vector<const GLchar*> varyings;
    if (!guest_string_array(host, call, 2, items, varyings)) return true;
    host.backend().glTransformFeedbackVaryings(
        program, count, varyings.empty() ? nullptr : varyings.data(), bufferMode);
    return true;
}

bool zbgl_manual_glGetActiveUniformsiv(HostGl& host, HostGl::Call& call) {
    const GLuint program = call.scalar<GLuint>(0);
    const GLsizei uniformCount = call.scalar<GLsizei>(1);
    if (!call.valid()) return true;
    if (uniformCount < 0) {
        call.fail(kGlInvalidValue, "uniform count is negative");
        return true;
    }
    const std::uint64_t items = call.length(uniformCount);
    const GLuint* indices = call.pointer<const GLuint>(2, items, kPageRead);
    const GLenum pname = call.scalar<GLenum>(3);
    // Every GLES 3.0 pname of this query returns one value per named uniform.
    GLint* params = call.pointer<GLint>(4, items, kPageRead | kPageWrite);
    if (!call.valid()) return true;
    host.backend().glGetActiveUniformsiv(program, uniformCount, indices, pname, params);
    return true;
}

bool zbgl_manual_glGetActiveUniformBlockiv(HostGl& host, HostGl::Call& call) {
    const GLuint program = call.scalar<GLuint>(0);
    const GLuint uniformBlockIndex = call.scalar<GLuint>(1);
    const GLenum pname = call.scalar<GLenum>(2);
    if (!call.valid()) return true;
    std::uint64_t elements = 1;
    if (pname == kGlUniformBlockActiveUniformIndices) {
        GLint active = 0;
        host.backend().glGetActiveUniformBlockiv(program, uniformBlockIndex,
                                                 kGlUniformBlockActiveUniforms, &active);
        elements = active > 0 ? static_cast<std::uint64_t>(active) : 0;
    }
    GLint* params = call.pointer<GLint>(3, elements, kPageRead | kPageWrite);
    if (call.valid()) {
        host.backend().glGetActiveUniformBlockiv(program, uniformBlockIndex, pname, params);
    }
    return true;
}

bool zbgl_manual_glFenceSync(HostGl& host, HostGl::Call& call) {
    const GLenum condition = call.scalar<GLenum>(0);
    const GLbitfield flags = call.scalar<GLbitfield>(1);
    if (!call.valid()) return true;
    call.set_result(register_sync(host.backend().glFenceSync(condition, flags)));
    return true;
}

bool zbgl_manual_glIsSync(HostGl& host, HostGl::Call& call) {
    const std::uint32_t handle = call.arg(0);
    if (!call.valid()) return true;
    const GLsync sync = lookup_sync(handle);
    // An unknown handle is GL_FALSE, not an error.
    call.set_result(sync == nullptr ? GLboolean{0} : host.backend().glIsSync(sync));
    return true;
}

bool zbgl_manual_glDeleteSync(HostGl& host, HostGl::Call& call) {
    const std::uint32_t handle = call.arg(0);
    if (!call.valid()) return true;
    if (handle == 0) return true;  // Deleting the zero sync is a no-op, like the real entry point.
    const GLsync sync = release_sync(handle);
    if (sync == nullptr) {
        host.reject(call, kGlInvalidValue, "sync handle is not a live sync object");
        return true;
    }
    host.backend().glDeleteSync(sync);
    return true;
}

bool zbgl_manual_glClientWaitSync(HostGl& host, HostGl::Call& call) {
    GLsync sync = nullptr;
    if (!resolve_sync(host, call, 0, sync)) return true;
    const GLbitfield flags = call.scalar<GLbitfield>(1);
    const GLuint64 timeout = argument64(call, 2);
    if (!call.valid()) return true;
    call.set_result(host.backend().glClientWaitSync(sync, flags, timeout));
    return true;
}

bool zbgl_manual_glWaitSync(HostGl& host, HostGl::Call& call) {
    GLsync sync = nullptr;
    if (!resolve_sync(host, call, 0, sync)) return true;
    const GLbitfield flags = call.scalar<GLbitfield>(1);
    const GLuint64 timeout = argument64(call, 2);
    if (!call.valid()) return true;
    host.backend().glWaitSync(sync, flags, timeout);
    return true;
}

bool zbgl_manual_glGetSynciv(HostGl& host, HostGl::Call& call) {
    GLsync sync = nullptr;
    if (!resolve_sync(host, call, 0, sync)) return true;
    const GLenum pname = call.scalar<GLenum>(1);
    const GLsizei count = call.scalar<GLsizei>(2);
    GLsizei* length = call.pointer<GLsizei>(3, 1, kPageRead | kPageWrite);
    GLint* values = call.pointer<GLint>(4, call.length(count), kPageRead | kPageWrite);
    if (!call.valid()) return true;
    host.backend().glGetSynciv(sync, pname, count, length, values);
    return true;
}

#define ZB_GL_STUB(name)                                                            \
    bool zbgl_manual_##name(HostGl& host, HostGl::Call& call) {                     \
        host.reject(call, kGlInvalidOperation, #name " is not implemented yet");   \
        return true;                                                                \
    }

#undef ZB_GL_STUB

}  // namespace zb
