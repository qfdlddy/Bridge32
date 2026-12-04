// JNI host calls: strings, arrays, direct buffers.
#include "host_jni_internal.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>

#include "zb/log.h"
#include "zb/runtime_report.h"

namespace zb {

namespace {

// Bytes of one element of a primitive type letter; 0 for anything else.
std::size_t element_size(char type) {
    switch (type) {
    case 'Z':
    case 'B':
        return 1;
    case 'C':
    case 'S':
        return 2;
    case 'I':
    case 'F':
        return 4;
    case 'J':
    case 'D':
        return 8;
    default:
        return 0;
    }
}

std::uint64_t fnv1a64(const std::uint8_t* data, std::size_t size) {
    std::uint64_t hash = 1469598103934665603ULL;
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

std::string hex_head(const std::uint8_t* data, std::size_t size) {
    static const char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(size * 2);
    for (std::size_t i = 0; i < size; ++i) {
        out.push_back(kDigits[data[i] >> 4]);
        out.push_back(kDigits[data[i] & 0x0f]);
    }
    return out;
}

// Whether every byte of [host, host + size) can be written, taken from the process's own mapping
// list. A direct buffer does not have to be writable memory: a READ_ONLY MappedByteBuffer over
// the plugin's APK is passed to the guest so it can read the archive, and the copy-back at the end
// of the native call must leave that file mapping alone. Touching the memory to find out is not an
// option - a store to a read-only mapping faults, and under a translated runtime that fault is
// retried at the same instruction instead of surfacing as an error. A range we cannot resolve is
// reported as writable: that is the old behaviour, and the only answer that keeps a guest -> Java
// write working on a platform whose /proc we cannot read.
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
        if (cursor < static_cast<std::uint64_t>(start)) break;  // gap before cursor
        if (cursor >= static_cast<std::uint64_t>(end)) continue;
        // /proc/self/maps permissions are "rwxp": the write permission bit is perms[1].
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

}  // namespace

std::uint32_t HostJni::Impl::mirror_direct_buffer(JniBackend::Env env, JniBackend::Ref buffer,
                                                  const void* host, std::int64_t capacity,
                                                  const char*& failure) {
    if (host == nullptr || capacity <= 0) {
        failure = "empty";
        return 0;
    }
    if (static_cast<std::uint64_t>(capacity) > kMirrorCapBytes) {
        failure = "over-cap";
        return 0;
    }
    const auto size = static_cast<std::uint64_t>(capacity);
    auto free_guest = [&](std::uint32_t addr) {
        if (addr == 0) return;
        GuestCall free_args;
        free_args.regs = {addr, 0, 0, 0};
        (void)invoke(thread(), runtime.service_api().free_fn, free_args);
    };
    auto quarantine_guest_locked = [&](std::uint32_t addr, std::uint64_t bytes,
                                       std::vector<std::uint32_t>& to_free) {
        if (addr == 0) return;
        mirror_quarantine.push_back(QuarantinedGuest{addr, bytes});
        mirror_quarantine_bytes += bytes;
        while (mirror_quarantine.size() > kMirrorQuarantineMax ||
               (mirror_quarantine.size() > 1 && mirror_quarantine_bytes > kMirrorQuarantineCapBytes)) {
            to_free.push_back(mirror_quarantine.front().guest);
            mirror_quarantine_bytes -= mirror_quarantine.front().size;
            mirror_quarantine.pop_front();
        }
    };
    auto release_use = [&](const std::shared_ptr<BufferMirror>& m, bool& was_retired) {
        std::vector<std::uint32_t> retired_guests;
        JniBackend::Ref retired_global = 0;
        {
            std::lock_guard<std::mutex> lock(mirror_mutex);
            --m->in_use;
            was_retired = m->retired.load(std::memory_order_acquire);
            if (m->in_use == 0 && was_retired) {
                if (m->guest != 0) {
                    quarantine_guest_locked(m->guest, m->size, retired_guests);
                    m->guest = 0;
                }
                retired_global = m->global;
                m->global = 0;
            }
        }
        if (retired_global != 0) backend.delete_global_ref(env, retired_global);
        for (const std::uint32_t g : retired_guests) free_guest(g);
    };

    for (int attempt = 0; attempt < 2; ++attempt) {
        std::shared_ptr<BufferMirror> existing;
        {
            std::lock_guard<std::mutex> lock(mirror_mutex);
            auto found = mirrors.find(host);
            if (found != mirrors.end() && found->second->size >= size) {
                existing = found->second;
                ++existing->in_use;
            } else {
                const std::uint64_t existing_bytes = found != mirrors.end() ? found->second->size : 0;
                if (mirrored_bytes - existing_bytes + size > kMirrorCapBytes) {
                    ++mirror_failures;
                    failure = "over-cap";
                    return 0;
                }
            }
        }
        if (existing) {
            const std::uint32_t existing_guest = existing->guest;
            bool ok = false;
            {
                std::lock_guard<std::mutex> io_lock(existing->io_mutex);
                if (!existing->retired.load(std::memory_order_acquire)) {
                    std::uint8_t* dst = runtime.memory().host_ptr(existing_guest, size, kPageWrite);
                    ok = dst != nullptr;
                    if (ok) std::memcpy(dst, host, size);
                }
            }
            bool was_retired = false;
            release_use(existing, was_retired);
            if (!was_retired) {
                if (!ok) {
                    std::lock_guard<std::mutex> lock(mirror_mutex);
                    ++mirror_failures;
                    failure = "unwritable-mirror";
                    return 0;
                }
                return existing_guest;
            }
            // Another thread retired `existing` while we refreshed it; fall through to allocate or
            // pick up the replacement.
        }

        // Guest malloc runs guest code on this thread, so it must never run under mirror_mutex:
        // another thread holding the guest allocator's own lock and waiting here would deadlock.
        runtime_report().note_jni_detail("direct-buffer-allocating", "size=" + std::to_string(size), true);
        GuestCall args;
        args.regs = {static_cast<std::uint32_t>(size), 0, 0, 0};
        const auto allocated = invoke(thread(), runtime.service_api().malloc_fn, args);
        if (!allocated || allocated->r0 == 0) {
            std::lock_guard<std::mutex> lock(mirror_mutex);
            ++mirror_failures;
            failure = "no-guest-memory";
            return 0;
        }
        const std::uint32_t guest = allocated->r0;

        // Validate writability and copy the initial contents before taking a global ref or publishing
        // into `mirrors`, so failed lookups never leak a map entry or mirrored_bytes.
        std::uint8_t* new_dst = runtime.memory().host_ptr(guest, size, kPageWrite);
        if (new_dst == nullptr) {
            free_guest(guest);
            std::lock_guard<std::mutex> lock(mirror_mutex);
            ++mirror_failures;
            failure = "unwritable-mirror";
            return 0;
        }
        std::memcpy(new_dst, host, size);

        const JniBackend::Ref new_global = backend.new_global_ref(env, buffer);
        if (new_global == 0 || backend.exception_check(env)) {
            if (backend.exception_check(env)) backend.exception_clear(env);
            if (new_global != 0) backend.delete_global_ref(env, new_global);
            free_guest(guest);
            std::lock_guard<std::mutex> lock(mirror_mutex);
            ++mirror_failures;
            failure = "no-global-ref";
            return 0;
        }

        auto created = std::make_shared<BufferMirror>();
        created->guest = guest;
        created->size = size;
        created->global = new_global;
        // Decide once whether the guest's bytes may be copied back. A direct buffer over a read-only
        // mapping (the plugin's own APK handed down as a READ_ONLY MappedByteBuffer) is readable and
        // must still be mirrored, but the write-back has to be skipped: the store faults, and under
        // the translator that fault is retried at the same instruction instead of returning an error.
        created->writable = host_range_writable(host, static_cast<std::size_t>(size));
        if (!created->writable) {
            char text[160];
            std::snprintf(text, sizeof text, "host=%p size=%llu guest=0x%08x",
                          static_cast<const void*>(host), static_cast<unsigned long long>(size), guest);
            runtime_report().note_jni_detail("direct-buffer-readonly", text, false);
        }

        std::vector<std::uint32_t> guests_to_free;
        JniBackend::Ref unused_global = 0;
        std::uint32_t result_guest = 0;
        std::shared_ptr<BufferMirror> winner;
        {
            std::lock_guard<std::mutex> lock(mirror_mutex);
            auto found = mirrors.find(host);
            if (found != mirrors.end() && found->second->size >= size) {
                // A concurrent call already installed a big-enough mirror; our unpublished
                // allocation was never exposed to guest code and can be freed outside the lock.
                guests_to_free.push_back(guest);
                unused_global = new_global;
                winner = found->second;
                ++winner->in_use;
            } else {
                const std::uint64_t old_size = found != mirrors.end() ? found->second->size : 0;
                if (mirrored_bytes - old_size + size > kMirrorCapBytes) {
                    ++mirror_failures;
                    failure = "over-cap";
                    guests_to_free.push_back(guest);
                    unused_global = new_global;
                } else {
                    if (found != mirrors.end()) {
                        std::shared_ptr<BufferMirror> old = found->second;
                        mirrored_bytes -= old->size;
                        old->retired.store(true, std::memory_order_release);
                        if (old->in_use == 0) {
                            if (old->guest != 0) {
                                quarantine_guest_locked(old->guest, old->size, guests_to_free);
                                old->guest = 0;
                            }
                            unused_global = old->global;
                            old->global = 0;
                        }
                        found->second = created;
                    } else {
                        mirrors.emplace(host, created);
                    }
                    mirrored_bytes += size;
                    has_mirrors.store(true, std::memory_order_release);
                    result_guest = guest;
                }
            }
        }
        if (unused_global != 0) backend.delete_global_ref(env, unused_global);
        for (const std::uint32_t g : guests_to_free) free_guest(g);

        if (winner) {
            const std::uint32_t winner_guest = winner->guest;
            bool ok = false;
            {
                std::lock_guard<std::mutex> io_lock(winner->io_mutex);
                if (!winner->retired.load(std::memory_order_acquire)) {
                    std::uint8_t* dst = runtime.memory().host_ptr(winner_guest, size, kPageWrite);
                    ok = dst != nullptr;
                    if (ok) std::memcpy(dst, host, size);
                }
            }
            bool was_retired = false;
            release_use(winner, was_retired);
            if (!was_retired) {
                if (!ok) {
                    std::lock_guard<std::mutex> lock(mirror_mutex);
                    ++mirror_failures;
                    failure = "unwritable-mirror";
                    return 0;
                }
                return winner_guest;
            }
            if (attempt == 0) continue;  // retry once if `winner` was concurrently retired
            std::lock_guard<std::mutex> lock(mirror_mutex);
            ++mirror_failures;
            failure = "mirror-retired";
            return 0;
        }
        return result_guest;
    }
    return 0;
}

void HostJni::Impl::flush_buffer_mirrors(JniBackend::Env env) {
    if (!has_mirrors.load(std::memory_order_acquire)) return;
    if (backend.exception_check(env)) return;
    struct Snapshot {
        const void* host = nullptr;
        std::shared_ptr<BufferMirror> mirror;
    };
    std::vector<Snapshot> snapshot;
    {
        std::lock_guard<std::mutex> lock(mirror_mutex);
        if (mirrors.empty()) {
            has_mirrors.store(false, std::memory_order_release);
            return;
        }
        snapshot.reserve(mirrors.size());
        for (const auto& [h, m] : mirrors) {
            ++m->in_use;
            snapshot.push_back({h, m});
        }
    }
    std::vector<std::uint32_t> stale_guests;
    std::vector<JniBackend::Ref> stale_globals;
    auto release_use = [&](const std::shared_ptr<BufferMirror>& m, const void* retire_host) {
        std::lock_guard<std::mutex> lock(mirror_mutex);
        if (retire_host != nullptr) {
            auto it = mirrors.find(retire_host);
            if (it != mirrors.end() && it->second == m) {
                mirrored_bytes -= m->size;
                m->retired.store(true, std::memory_order_release);
                mirrors.erase(it);
                if (mirrors.empty()) has_mirrors.store(false, std::memory_order_release);
            }
        }
        --m->in_use;
        if (m->in_use == 0 && m->retired.load(std::memory_order_acquire)) {
            if (m->guest != 0) {
                mirror_quarantine.push_back(QuarantinedGuest{m->guest, m->size});
                mirror_quarantine_bytes += m->size;
                m->guest = 0;
                while (mirror_quarantine.size() > kMirrorQuarantineMax ||
                       (mirror_quarantine.size() > 1 &&
                        mirror_quarantine_bytes > kMirrorQuarantineCapBytes)) {
                    stale_guests.push_back(mirror_quarantine.front().guest);
                    mirror_quarantine_bytes -= mirror_quarantine.front().size;
                    mirror_quarantine.pop_front();
                }
            }
            if (m->global != 0) {
                stale_globals.push_back(m->global);
                m->global = 0;
            }
        }
    };
    for (const Snapshot& s : snapshot) {
        const std::shared_ptr<BufferMirror>& m = s.mirror;
        if (m->retired.load(std::memory_order_acquire)) {
            release_use(m, nullptr);
            continue;
        }
        // Ask Java outside mirror_mutex so JNI calls never nest inside mirror_mutex.
        // Because m->in_use > 0, neither m->global nor m->guest can be freed while we use them.
        const void* host = m->global != 0 ? backend.get_direct_buffer_address(env, m->global) : nullptr;
        const std::int64_t capacity =
            host != nullptr ? backend.get_direct_buffer_capacity(env, m->global) : 0;
        if (backend.exception_check(env)) {
            backend.exception_clear(env);
            release_use(m, nullptr);
            continue;
        }
        if (host != s.host || capacity < 0 || static_cast<std::uint64_t>(capacity) < m->size) {
            log("direct buffer mirror dropped: the Java buffer changed or went away");
            release_use(m, s.host);
            continue;
        }
        if (!m->writable) {
            // The Java buffer is backed by memory the guest may read but not write. Copying the
            // guest copy back would fault inside the read-only mapping, and the translated store
            // is retried forever instead of surfacing an error, so the thread simply never
            // returns. There is nothing to publish; drop the mirror from the flush set.
            if (!readonly_buffer_noted.exchange(true)) {
                log("direct buffer mirror is read-only (host=%p, %llu bytes); not copying back "
                    "(logged once)", host, static_cast<unsigned long long>(m->size));
            }
            release_use(m, nullptr);
            continue;
        }
        {
            std::lock_guard<std::mutex> io_lock(m->io_mutex);
            if (!m->retired.load(std::memory_order_acquire)) {
                const std::uint8_t* src = runtime.memory().host_ptr(m->guest, m->size, kPageRead);
                if (src != nullptr) std::memcpy(const_cast<void*>(host), src, m->size);
            }
        }
        release_use(m, nullptr);
    }
    for (JniBackend::Ref g : stale_globals) backend.delete_global_ref(env, g);
    if (!stale_guests.empty()) {
        JniThread& state = thread();
        for (std::uint32_t g : stale_guests) {
            GuestCall free_args;
            free_args.regs = {g, 0, 0, 0};
            (void)invoke(state, runtime.service_api().free_fn, free_args);
        }
    }
}

bool HostJni::Impl::serve_data(JniCall& call) {
    JniThread& state = call.state();
    const char* name = jni_host_call_name(call.index());
    const auto ref = [&](unsigned position) { return resolve(state, call.arg(position), name); };
    const auto sint = [&](unsigned position) { return static_cast<std::int32_t>(call.arg(position)); };
    switch (call.index()) {
    case ZB_JNI_HC_NewString: {
        const JniBackend::Env env = call.env();
        const std::int32_t length = sint(1);
        const void* chars = length > 0 ? readable(env, call.arg(0), 2 * static_cast<std::uint64_t>(length), name) : nullptr;
        call.set(local(state, backend.new_string(env, static_cast<const std::uint16_t*>(chars), length)));
        return true;
    }
    case ZB_JNI_HC_NewStringUTF: {
        const JniBackend::Env env = call.env();
        if (call.arg(0) == 0) return true;  // ART returns null for a null string
        const std::string utf = read_string(env, call.arg(0), name);
        call.set(local(state, backend.new_string_utf(env, utf.c_str())));
        return true;
    }
    case ZB_JNI_HC_GetStringLength:
        call.set(static_cast<std::uint32_t>(backend.get_string_length(call.env(), ref(0))));
        return true;
    case ZB_JNI_HC_GetStringUTFLength:
        call.set(static_cast<std::uint32_t>(backend.get_string_utf_length(call.env(), ref(0))));
        return true;
    case ZB_JNI_HC_GetStringRegion: {
        const JniBackend::Env env = call.env();
        const JniBackend::Ref str = ref(0);
        const std::int32_t length = sint(2);
        void* out = length > 0 ? writable(env, call.arg(3), 2 * static_cast<std::uint64_t>(length), name) : nullptr;
        backend.get_string_region(env, str, sint(1), length, out);
        return true;
    }
    case ZB_JNI_HC_GetStringUTFRegion: {
        const JniBackend::Env env = call.env();
        const JniBackend::Ref str = ref(0);
        std::string utf;
        if (!backend.get_string_utf_region(env, str, sint(1), sint(2), utf)) return true;
        if (call.arg(3) == 0 && utf.empty()) return true;
        // ART writes the modified UTF-8 bytes and a NUL.
        std::memcpy(writable(env, call.arg(3), utf.size() + 1, name), utf.c_str(), utf.size() + 1);
        return true;
    }
    case ZB_JNI_HC_GetArrayLength:
        call.set(static_cast<std::uint32_t>(backend.get_array_length(call.env(), ref(0))));
        return true;
    case ZB_JNI_HC_GetArrayElementType:
        call.set(static_cast<std::uint8_t>(backend.get_array_element_type(call.env(), ref(0))));
        return true;
    case ZB_JNI_HC_NewObjectArray:
        call.set(local(state, backend.new_object_array(call.env(), sint(0), ref(1), ref(2))));
        return true;
    case ZB_JNI_HC_GetObjectArrayElement:
        call.set(local(state, backend.get_object_array_element(call.env(), ref(0), sint(1))));
        return true;
    case ZB_JNI_HC_SetObjectArrayElement:
        backend.set_object_array_element(call.env(), ref(0), sint(1), ref(2));
        return true;
    case ZB_JNI_HC_NewPrimitiveArray: {
        const JniBackend::Env env = call.env();
        const char type = static_cast<char>(call.arg(0));
        if (element_size(type) == 0) fatal(env, "NewPrimitiveArray: bad type 0x%x", call.arg(0));
        call.set(local(state, backend.new_primitive_array(env, type, sint(1))));
        return true;
    }
    case ZB_JNI_HC_GetPrimitiveArrayRegion:
    case ZB_JNI_HC_SetPrimitiveArrayRegion: {
        const JniBackend::Env env = call.env();
        const char type = static_cast<char>(call.arg(0));
        const std::size_t size = element_size(type);
        if (size == 0) fatal(env, "%s: bad type 0x%x", name, call.arg(0));
        const JniBackend::Ref array = ref(1);
        const std::int32_t length = sint(3);
        const std::uint64_t bytes = length > 0 ? static_cast<std::uint64_t>(length) * size : 0;
        if (call.index() == ZB_JNI_HC_GetPrimitiveArrayRegion) {
            void* out = bytes != 0 ? writable(env, call.arg(4), bytes, name) : nullptr;
            backend.get_primitive_array_region(env, type, array, sint(2), length, out);
        } else {
            const void* in = bytes != 0 ? readable(env, call.arg(4), bytes, name) : nullptr;
            backend.set_primitive_array_region(env, type, array, sint(2), length, in);
        }
        return true;
    }
    case ZB_JNI_HC_NewDirectByteBuffer: {
        const JniBackend::Env env = call.env();
        const std::uint32_t address = call.arg(0);
        const auto capacity = static_cast<std::int64_t>(call.arg(1) | (static_cast<std::uint64_t>(call.arg(2)) << 32));
        if (capacity < 0) {
            // Delegate negative capacity to ART so it throws IllegalArgumentException cleanly.
            call.set(local(state, backend.new_direct_byte_buffer(env, nullptr, capacity)));
            return true;
        }
        if (capacity > std::numeric_limits<std::int32_t>::max()) {
            fatal(env, "NewDirectByteBuffer: capacity %lld is outside the 32-bit guest range",
                  static_cast<long long>(capacity));
        }
        if (capacity > 0 && static_cast<std::uint64_t>(address) + static_cast<std::uint64_t>(capacity) > kGuestSpaceSize) {
            fatal(env, "NewDirectByteBuffer: 0x%08x + %lld leaves the guest address space", address,
                  static_cast<long long>(capacity));
        }
        void* host = address != 0 ? runtime.memory().base() + address : nullptr;
        call.set(local(state, backend.new_direct_byte_buffer(env, host, capacity)));
        return true;
    }
    case ZB_JNI_HC_GetDirectBufferAddress: {
        const JniBackend::Env env = call.env();
        const JniBackend::Ref buffer = ref(0);
        const auto* host = static_cast<const std::uint8_t*>(backend.get_direct_buffer_address(env, buffer));
        const std::uint8_t* base = runtime.memory().base();
        const auto host_addr = reinterpret_cast<std::uintptr_t>(host);
        const auto base_addr = reinterpret_cast<std::uintptr_t>(base);
        const bool inside = host != nullptr && host_addr >= base_addr &&
                            static_cast<std::uint64_t>(host_addr - base_addr) < kGuestSpaceSize;
        std::uint32_t answer = 0;
        const char* failure = "";
        bool mirrored = false;
        std::int64_t capacity = 0;
        if (inside) {
            // A buffer the guest itself made with NewDirectByteBuffer: hand over its own address.
            answer = static_cast<std::uint32_t>(host_addr - base_addr);
        } else if (host != nullptr) {
            // A direct buffer Java allocated lives outside the guest's 4 GiB space, so its host
            // address cannot be handed over. Mirror it into guest memory instead; the guest reads
            // a real copy rather than NULL (Flutter copies from this pointer at once).
            // Recorded before mirroring: if the guest allocation below never returns, the report
            // still shows how far this call got.
            runtime_report().note_jni_detail("direct-buffer-last-request",
                                             "host=" + std::to_string(reinterpret_cast<std::uintptr_t>(host)), true);
            capacity = backend.get_direct_buffer_capacity(env, buffer);
            answer = mirror_direct_buffer(env, buffer, host, capacity, failure);
            mirrored = answer != 0;
        }
        call.set(answer);
        // Record every answer: a guest that trusts this pointer crashes far away from here.
        static std::atomic<unsigned> answered{0};
        const unsigned seen = answered.fetch_add(1) + 1;
        if (seen <= 4) {
            char text[200];
            std::snprintf(text, sizeof text, "buffer=0x%08x host=%p %s guest=0x%08x mirrored=%s%s",
                          call.arg(0), static_cast<const void*>(host), inside ? "inside" : "outside",
                          answer, mirrored ? "yes" : "no", mirrored || inside ? "" : failure);
            runtime_report().note_jni_detail("direct-buffer-" + std::to_string(seen), text, false);
        }
        // The mirror is a copy, so "the guest parsed garbage" and "the copy never matched the
        // Java bytes" look identical from the guest side. Record the first few byte-for-byte.
        if (seen <= 4 && mirrored) {
            const std::size_t probe =
                static_cast<std::size_t>(std::min<std::int64_t>(capacity, 64));
            const std::uint8_t* mirror = runtime.memory().host_ptr(answer, probe, kPageRead);
            const auto* java = static_cast<const std::uint8_t*>(host);
            if (mirror != nullptr && java != nullptr && probe != 0) {
                const std::size_t head = std::min<std::size_t>(probe, 32);
                char content[320];
                std::snprintf(content, sizeof content,
                              "size=%lld host-fnv=%016llx guest-fnv=%016llx match=%s "
                              "host-head=%s guest-head=%s",
                              static_cast<long long>(capacity),
                              static_cast<unsigned long long>(fnv1a64(java, probe)),
                              static_cast<unsigned long long>(fnv1a64(mirror, probe)),
                              fnv1a64(java, probe) == fnv1a64(mirror, probe) ? "yes" : "no",
                              hex_head(java, head).c_str(), hex_head(mirror, head).c_str());
                runtime_report().note_jni_detail("direct-buffer-content-" + std::to_string(seen),
                                                 content, false);
            }
        }
        if (seen <= 4 || (seen % 128) == 0 || (!inside && host != nullptr && !mirrored)) {
            runtime_report().note_jni_detail("direct-buffer-calls", std::to_string(seen), true);
            std::lock_guard<std::mutex> lock(mirror_mutex);
            runtime_report().note_jni_detail("direct-buffer-mirrored-bytes", std::to_string(mirrored_bytes), true);
            if (mirror_failures != 0) {
                runtime_report().note_jni_detail("direct-buffer-mirror-failures",
                                                 std::to_string(mirror_failures), true);
            }
        }
        if (!inside && host != nullptr && !mirrored && !logged_foreign_buffer.exchange(true)) {
            log("GetDirectBufferAddress: the buffer lies outside guest memory and could not be "
                "mirrored (%s); returning NULL (logged once)", failure);
        }
        return true;
    }
    case ZB_JNI_HC_GetDirectBufferCapacity:
        call.set64(static_cast<std::uint64_t>(backend.get_direct_buffer_capacity(call.env(), ref(0))));
        return true;
    default:
        return false;
    }
}

}  // namespace zb
