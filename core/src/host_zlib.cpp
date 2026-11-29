#include "host_zlib.h"

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#include "zb/guest_memory.h"
#include "zb/guest_thread.h"
#include "zb/library_protocol.h"

namespace zb {

namespace {

// Standard LP64/system ABI layout of zlib's z_stream and gz_header. Passing sizeof(HostZStream)
// and host zlibVersion() into host inflateInit2_ lets host libz.so verify layout compatibility.
struct HostZStream {
    const std::uint8_t* next_in;
    unsigned int avail_in;
    unsigned long total_in;
    std::uint8_t* next_out;
    unsigned int avail_out;
    unsigned long total_out;
    const char* msg;
    void* state;
    void* zalloc;
    void* zfree;
    void* opaque;
    int data_type;
    unsigned long adler;
    unsigned long reserved;
};

struct HostGzHeader {
    int text;
    unsigned long time;
    int xflags;
    int os;
    std::uint8_t* extra;
    unsigned int extra_len;
    unsigned int extra_max;
    std::uint8_t* name;
    unsigned int name_max;
    std::uint8_t* comment;
    unsigned int comm_max;
    int hcrc;
    int done;
};

constexpr int kZOk = 0;
constexpr int kZStreamError = -2;
constexpr int kZMemError = -4;

struct HostZlibApi {
    using FnVersion = const char* (*)();
    using FnCrc32 = unsigned long (*)(unsigned long, const std::uint8_t*, unsigned int);
    using FnAdler32 = unsigned long (*)(unsigned long, const std::uint8_t*, unsigned int);
    using FnUncompress = int (*)(std::uint8_t*, unsigned long*, const std::uint8_t*, unsigned long);
    using FnUncompress2 = int (*)(std::uint8_t*, unsigned long*, const std::uint8_t*, unsigned long*);
    using FnCompress2 = int (*)(std::uint8_t*, unsigned long*, const std::uint8_t*, unsigned long, int);
    using FnInflateInit2 = int (*)(HostZStream*, int, const char*, int);
    using FnInflate = int (*)(HostZStream*, int);
    using FnInflateReset = int (*)(HostZStream*);
    using FnInflateReset2 = int (*)(HostZStream*, int);
    using FnInflateEnd = int (*)(HostZStream*);
    using FnInflateSetDict = int (*)(HostZStream*, const std::uint8_t*, unsigned int);
    using FnInflateGetDict = int (*)(HostZStream*, std::uint8_t*, unsigned int*);
    using FnInflateSync = int (*)(HostZStream*);
    using FnInflateCopy = int (*)(HostZStream*, HostZStream*);
    using FnInflatePrime = int (*)(HostZStream*, int, int);
    using FnInflatePending = int (*)(HostZStream*, unsigned int*, int*);
    using FnInflateSyncPoint = int (*)(HostZStream*);
    using FnInflateMark = long (*)(HostZStream*);
    using FnInflateCodesUsed = unsigned long (*)(HostZStream*);
    using FnInflateGetHeader = int (*)(HostZStream*, HostGzHeader*);

    bool available = false;
    const char* version = nullptr;
    FnVersion zlibVersion = nullptr;
    FnCrc32 crc32 = nullptr;
    FnAdler32 adler32 = nullptr;
    FnUncompress uncompress = nullptr;
    FnUncompress2 uncompress2 = nullptr;
    FnCompress2 compress2 = nullptr;
    FnInflateInit2 inflateInit2_ = nullptr;
    FnInflate inflate = nullptr;
    FnInflateReset inflateReset = nullptr;
    FnInflateReset2 inflateReset2 = nullptr;
    FnInflateEnd inflateEnd = nullptr;
    FnInflateSetDict inflateSetDictionary = nullptr;
    FnInflateGetDict inflateGetDictionary = nullptr;
    FnInflateSync inflateSync = nullptr;
    FnInflateCopy inflateCopy = nullptr;
    FnInflatePrime inflatePrime = nullptr;
    FnInflatePending inflatePending = nullptr;
    FnInflateSyncPoint inflateSyncPoint = nullptr;
    FnInflateMark inflateMark = nullptr;
    FnInflateCodesUsed inflateCodesUsed = nullptr;
    FnInflateGetHeader inflateGetHeader = nullptr;
};

template <typename Fn>
void load_sym(void* lib, const char* name, Fn& out) {
    out = reinterpret_cast<Fn>(::dlsym(lib, name));
}

const HostZlibApi& host_zlib_api() {
    static const HostZlibApi api = [] {
        HostZlibApi a;
        const char* disabled = std::getenv("ZB_DISABLE_FAST_ZLIB");
        if (disabled != nullptr && disabled[0] == '1') return a;
        void* lib = ::dlopen("libz.so", RTLD_LAZY);
        if (lib == nullptr) lib = ::dlopen("libz.so.1", RTLD_LAZY);
        if (lib == nullptr) return a;
        load_sym(lib, "zlibVersion", a.zlibVersion);
        load_sym(lib, "crc32", a.crc32);
        load_sym(lib, "adler32", a.adler32);
        load_sym(lib, "uncompress", a.uncompress);
        load_sym(lib, "uncompress2", a.uncompress2);
        load_sym(lib, "compress2", a.compress2);
        load_sym(lib, "inflateInit2_", a.inflateInit2_);
        load_sym(lib, "inflate", a.inflate);
        load_sym(lib, "inflateReset", a.inflateReset);
        load_sym(lib, "inflateReset2", a.inflateReset2);
        load_sym(lib, "inflateEnd", a.inflateEnd);
        load_sym(lib, "inflateSetDictionary", a.inflateSetDictionary);
        load_sym(lib, "inflateGetDictionary", a.inflateGetDictionary);
        load_sym(lib, "inflateSync", a.inflateSync);
        load_sym(lib, "inflateCopy", a.inflateCopy);
        load_sym(lib, "inflatePrime", a.inflatePrime);
        load_sym(lib, "inflatePending", a.inflatePending);
        load_sym(lib, "inflateSyncPoint", a.inflateSyncPoint);
        load_sym(lib, "inflateMark", a.inflateMark);
        load_sym(lib, "inflateCodesUsed", a.inflateCodesUsed);
        load_sym(lib, "inflateGetHeader", a.inflateGetHeader);
        if (a.zlibVersion != nullptr && a.crc32 != nullptr && a.adler32 != nullptr &&
            a.uncompress != nullptr && a.compress2 != nullptr && a.inflateInit2_ != nullptr &&
            a.inflate != nullptr && a.inflateReset != nullptr && a.inflateEnd != nullptr) {
            a.version = a.zlibVersion();
            a.available = a.version != nullptr;
        }
        return a;
    }();
    return api;
}

constexpr std::size_t kMaxHostStreams = 512;
constexpr std::uint32_t kSlotIndexMask = 0x3FFu;  // up to 1024 slots
constexpr std::uint32_t kSlotGenShift = 10u;
constexpr std::uint32_t kMaxGzHeaderFieldBytes = 65536u;  // 64 KiB cap per gzip header field
constexpr std::uint8_t kZlibDummyInByte = 0;

struct HostInflateSlot {
    std::mutex mutex;
    bool active = false;
    std::uint32_t gen = 1;
    HostZStream strm{};
    bool has_gz_header = false;
    bool gz_header_synced = false;
    std::uint32_t guest_gz_header = 0;
    std::uint32_t guest_extra_addr = 0;
    std::uint32_t guest_extra_max = 0;
    std::uint32_t guest_name_addr = 0;
    std::uint32_t guest_name_max = 0;
    std::uint32_t guest_comment_addr = 0;
    std::uint32_t guest_comm_max = 0;
    std::vector<std::uint8_t> gz_extra_buf;
    std::vector<std::uint8_t> gz_name_buf;
    std::vector<std::uint8_t> gz_comment_buf;
    HostGzHeader gz_header{};

    void clear_gz_header() {
        has_gz_header = false;
        gz_header_synced = false;
        guest_gz_header = 0;
        guest_extra_addr = 0;
        guest_extra_max = 0;
        guest_name_addr = 0;
        guest_name_max = 0;
        guest_comment_addr = 0;
        guest_comm_max = 0;
        gz_extra_buf.clear();
        gz_name_buf.clear();
        gz_comment_buf.clear();
        gz_header = HostGzHeader{};
    }

    void bind_gz_header_buffers() {
        gz_header.extra = gz_extra_buf.empty() ? nullptr : gz_extra_buf.data();
        gz_header.extra_max = static_cast<unsigned int>(gz_extra_buf.size());
        gz_header.name = gz_name_buf.empty() ? nullptr : gz_name_buf.data();
        gz_header.name_max = static_cast<unsigned int>(gz_name_buf.size());
        gz_header.comment = gz_comment_buf.empty() ? nullptr : gz_comment_buf.data();
        gz_header.comm_max = static_cast<unsigned int>(gz_comment_buf.size());
    }
};

class HostInflateTable {
public:
    ~HostInflateTable() {
        const HostZlibApi& api = host_zlib_api();
        if (!api.available || api.inflateEnd == nullptr) return;
        for (HostInflateSlot& slot : slots_) {
            std::lock_guard<std::mutex> lock(slot.mutex);
            if (slot.active) {
                api.inflateEnd(&slot.strm);
                slot.active = false;
                slot.clear_gz_header();
            }
        }
    }

    std::uint32_t allocate(HostInflateSlot*& out_slot) {
        std::lock_guard<std::mutex> lock(alloc_mutex_);
        for (std::size_t i = 0; i < kMaxHostStreams; ++i) {
            const std::size_t idx = (next_hint_ + i) % kMaxHostStreams;
            HostInflateSlot& slot = slots_[idx];
            std::lock_guard<std::mutex> slock(slot.mutex);
            if (!slot.active) {
                slot.active = true;
                slot.strm = HostZStream{};
                slot.clear_gz_header();
                next_hint_ = (idx + 1u) % kMaxHostStreams;
                out_slot = &slot;
                return (slot.gen << kSlotGenShift) | static_cast<std::uint32_t>(idx + 1u);
            }
        }
        out_slot = nullptr;
        return 0;
    }

    HostInflateSlot* find(std::uint32_t handle, std::unique_lock<std::mutex>& lock_out) {
        const std::uint32_t raw_idx = handle & kSlotIndexMask;
        const std::uint32_t gen = handle >> kSlotGenShift;
        if (raw_idx == 0 || raw_idx > kMaxHostStreams || gen == 0) return nullptr;
        HostInflateSlot& slot = slots_[raw_idx - 1u];
        std::unique_lock<std::mutex> lock(slot.mutex);
        if (!slot.active || slot.gen != gen) return nullptr;
        lock_out = std::move(lock);
        return &slot;
    }

    void release_locked(HostInflateSlot& slot) {
        slot.active = false;
        slot.clear_gz_header();
        slot.strm = HostZStream{};
        slot.gen = (slot.gen + 1u) & 0x3FFFFFu;
        if (slot.gen == 0) slot.gen = 1u;
    }

private:
    std::mutex alloc_mutex_;
    std::size_t next_hint_ = 0;
    std::array<HostInflateSlot, kMaxHostStreams> slots_{};
};

HostInflateTable& inflate_table() {
    static HostInflateTable table;
    return table;
}

void copy_gz_cstr_to_guest(GuestMemory& mem, std::uint32_t guest_addr,
                           const std::vector<std::uint8_t>& staging) {
    if (guest_addr == 0 || staging.empty()) return;
    const void* nul = std::memchr(staging.data(), 0, staging.size());
    const std::uint32_t copy_len =
        nul != nullptr
            ? static_cast<std::uint32_t>(static_cast<const std::uint8_t*>(nul) - staging.data() + 1)
            : static_cast<std::uint32_t>(staging.size());
    if (copy_len == 0) return;
    std::uint8_t* dst = mem.host_ptr(guest_addr, copy_len, kPageWrite);
    if (dst != nullptr) std::memcpy(dst, staging.data(), copy_len);
}

void sync_gz_header_to_guest(GuestMemory& mem, HostInflateSlot& slot) {
    if (!slot.has_gz_header || slot.guest_gz_header == 0) return;
    auto* gh = reinterpret_cast<zb_zlib_gz_header32*>(
        mem.host_ptr(slot.guest_gz_header, sizeof(zb_zlib_gz_header32), kPageWrite));
    if (gh == nullptr) return;
    gh->text = slot.gz_header.text;
    gh->time = static_cast<std::uint32_t>(slot.gz_header.time);
    gh->xflags = slot.gz_header.xflags;
    gh->os = slot.gz_header.os;
    gh->extra_len = slot.gz_header.extra_len;
    gh->hcrc = slot.gz_header.hcrc;
    gh->done = slot.gz_header.done;
    if (slot.gz_header.done != 0 && !slot.gz_header_synced) {
        if (slot.gz_header.done > 0) {
            if (slot.gz_header.extra == nullptr) {
                gh->extra = 0;
            } else if (slot.guest_extra_addr != 0 && !slot.gz_extra_buf.empty()) {
                const std::uint32_t copy_len = std::min<std::uint32_t>(
                    slot.gz_header.extra_len,
                    static_cast<std::uint32_t>(slot.gz_extra_buf.size()));
                if (copy_len > 0) {
                    std::uint8_t* dst = mem.host_ptr(slot.guest_extra_addr, copy_len, kPageWrite);
                    if (dst != nullptr) std::memcpy(dst, slot.gz_extra_buf.data(), copy_len);
                }
            }
            if (slot.gz_header.name == nullptr) {
                gh->name = 0;
            } else {
                copy_gz_cstr_to_guest(mem, slot.guest_name_addr, slot.gz_name_buf);
            }
            if (slot.gz_header.comment == nullptr) {
                gh->comment = 0;
            } else {
                copy_gz_cstr_to_guest(mem, slot.guest_comment_addr, slot.gz_comment_buf);
            }
        }
        slot.gz_header_synced = true;
    }
}

void copy_stream_results_to_guest(zb_zlib_stream32& gs, const HostZStream& hs,
                                  std::uint32_t avail_in_before, std::uint32_t avail_out_before) {
    const std::uint32_t consumed =
        avail_in_before >= hs.avail_in ? (avail_in_before - hs.avail_in) : 0u;
    const std::uint32_t produced =
        avail_out_before >= hs.avail_out ? (avail_out_before - hs.avail_out) : 0u;
    if (gs.next_in != 0) gs.next_in += consumed;
    gs.avail_in = hs.avail_in;
    gs.total_in = static_cast<std::uint32_t>(hs.total_in);
    if (gs.next_out != 0) gs.next_out += produced;
    gs.avail_out = hs.avail_out;
    gs.total_out = static_cast<std::uint32_t>(hs.total_out);
    gs.data_type = hs.data_type;
    gs.adler = static_cast<std::uint32_t>(hs.adler);
    // Never write a 64-bit host pointer into 32-bit guest z_stream::msg.
    gs.msg = 0;
}

bool prepare_stream_buffers(GuestMemory& mem, const zb_zlib_stream32& gs, HostZStream& hs,
                            std::uint8_t& dummy_out) {
    if (gs.avail_in > 0) {
        const std::uint8_t* in = mem.host_ptr(gs.next_in, gs.avail_in, kPageRead);
        if (in == nullptr) return false;
        hs.next_in = in;
        hs.avail_in = gs.avail_in;
    } else {
        hs.next_in = gs.next_in != 0 ? &kZlibDummyInByte : nullptr;
        hs.avail_in = 0;
    }
    if (gs.avail_out > 0) {
        std::uint8_t* out = mem.host_ptr(gs.next_out, gs.avail_out, kPageWrite);
        if (out == nullptr) return false;
        hs.next_out = out;
        hs.avail_out = gs.avail_out;
    } else {
        hs.next_out = gs.next_out != 0 ? &dummy_out : nullptr;
        hs.avail_out = 0;
    }
    hs.total_in = gs.total_in;
    hs.total_out = gs.total_out;
    return true;
}

}  // namespace

bool handle_fast_zlib_op(GuestMemory& mem, std::uint32_t index, GuestThread& thread) {
    auto& regs = thread.regs();
    const HostZlibApi& api = host_zlib_api();
    if (__builtin_expect(!api.available, 0)) {
        regs[3] = 0u;
        return true;
    }

    if (index == ZB_FAST_ZLIB_CRC32_INDEX) {
        const unsigned long crc = regs[0];
        const std::uint32_t buf_addr = regs[1];
        const std::uint32_t len = regs[2];
        if (buf_addr == 0) {
            regs[0] = static_cast<std::uint32_t>(api.crc32(crc, nullptr, 0));
            regs[3] = 1u;
            return true;
        }
        if (len == 0) {
            regs[0] = static_cast<std::uint32_t>(crc);
            regs[3] = 1u;
            return true;
        }
        const std::uint8_t* p = mem.host_ptr(buf_addr, len, kPageRead);
        if (p == nullptr) {
            regs[3] = 0u;
            return true;
        }
        regs[0] = static_cast<std::uint32_t>(api.crc32(crc, p, len));
        regs[3] = 1u;
        return true;
    }

    if (index == ZB_FAST_ZLIB_ADLER32_INDEX) {
        const unsigned long adler = regs[0];
        const std::uint32_t buf_addr = regs[1];
        const std::uint32_t len = regs[2];
        if (buf_addr == 0) {
            regs[0] = static_cast<std::uint32_t>(api.adler32(adler, nullptr, 0));
            regs[3] = 1u;
            return true;
        }
        if (len == 0) {
            regs[0] = static_cast<std::uint32_t>(adler);
            regs[3] = 1u;
            return true;
        }
        const std::uint8_t* p = mem.host_ptr(buf_addr, len, kPageRead);
        if (p == nullptr) {
            regs[3] = 0u;
            return true;
        }
        regs[0] = static_cast<std::uint32_t>(api.adler32(adler, p, len));
        regs[3] = 1u;
        return true;
    }

    if (index != ZB_FAST_ZLIB_OP_INDEX) return false;

    const std::uint32_t op = regs[0];
    const std::uint32_t a0 = regs[1];
    const std::uint32_t a1 = regs[2];
    const std::uint32_t a2 = regs[3];

    switch (op) {
    case ZB_ZLIB_OP_UNCOMPRESS2: {
        // a0 points to uint32_t args[4] = {dest, destLen_ptr, source, sourceLen_ptr}.
        const auto* args = reinterpret_cast<const std::uint32_t*>(
            mem.host_ptr(a0, 4u * sizeof(std::uint32_t), kPageRead));
        if (args == nullptr) {
            regs[3] = 0u;
            return true;
        }
        auto* dest_len_p =
            reinterpret_cast<std::uint32_t*>(mem.host_ptr(args[1], 4u, kPageRead | kPageWrite));
        auto* src_len_p =
            reinterpret_cast<std::uint32_t*>(mem.host_ptr(args[3], 4u, kPageRead | kPageWrite));
        if (dest_len_p == nullptr || src_len_p == nullptr) {
            regs[3] = 0u;
            return true;
        }
        unsigned long dest_len = *dest_len_p;
        unsigned long src_len = *src_len_p;
        std::uint8_t dummy_out = 0;
        std::uint8_t* dst = nullptr;
        if (dest_len > 0) {
            dst = mem.host_ptr(args[0], dest_len, kPageWrite);
        } else if (args[0] != 0) {
            dst = &dummy_out;
        }
        const std::uint8_t* src = nullptr;
        if (src_len > 0) {
            src = mem.host_ptr(args[2], src_len, kPageRead);
        } else if (args[2] != 0) {
            src = &kZlibDummyInByte;
        }
        if ((dest_len > 0 && dst == nullptr) || (src_len > 0 && src == nullptr)) {
            regs[3] = 0u;
            return true;
        }
        int rc;
        if (api.uncompress2 != nullptr) {
            rc = api.uncompress2(dst, &dest_len, src, &src_len);
            *src_len_p = static_cast<std::uint32_t>(src_len);
        } else {
            rc = api.uncompress(dst, &dest_len, src, src_len);
        }
        *dest_len_p = static_cast<std::uint32_t>(dest_len);
        regs[0] = static_cast<std::uint32_t>(rc);
        regs[3] = 1u;
        return true;
    }

    case ZB_ZLIB_OP_COMPRESS2: {
        // a0 points to uint32_t args[5] = {dest, destLen_ptr, source, sourceLen, level}.
        const auto* args = reinterpret_cast<const std::uint32_t*>(
            mem.host_ptr(a0, 5u * sizeof(std::uint32_t), kPageRead));
        if (args == nullptr) {
            regs[3] = 0u;
            return true;
        }
        auto* dest_len_p =
            reinterpret_cast<std::uint32_t*>(mem.host_ptr(args[1], 4u, kPageRead | kPageWrite));
        if (dest_len_p == nullptr) {
            regs[3] = 0u;
            return true;
        }
        unsigned long dest_len = *dest_len_p;
        const unsigned long src_len = args[3];
        std::uint8_t dummy_out = 0;
        std::uint8_t* dst = nullptr;
        if (dest_len > 0) {
            dst = mem.host_ptr(args[0], dest_len, kPageWrite);
        } else if (args[0] != 0) {
            dst = &dummy_out;
        }
        const std::uint8_t* src = nullptr;
        if (src_len > 0) {
            src = mem.host_ptr(args[2], src_len, kPageRead);
        } else if (args[2] != 0) {
            src = &kZlibDummyInByte;
        }
        if ((dest_len > 0 && dst == nullptr) || (src_len > 0 && src == nullptr)) {
            regs[3] = 0u;
            return true;
        }
        const int rc = api.compress2(dst, &dest_len, src, src_len, static_cast<int>(args[4]));
        *dest_len_p = static_cast<std::uint32_t>(dest_len);
        regs[0] = static_cast<std::uint32_t>(rc);
        regs[3] = 1u;
        return true;
    }

    case ZB_ZLIB_OP_INFLATE_INIT2: {
        // a0 = guest z_stream*, a1 = windowBits, a2 = guest handle_out* (uint32_t*).
        auto* gs = reinterpret_cast<zb_zlib_stream32*>(
            mem.host_ptr(a0, sizeof(zb_zlib_stream32), kPageRead | kPageWrite));
        auto* handle_out =
            reinterpret_cast<std::uint32_t*>(mem.host_ptr(a2, sizeof(std::uint32_t), kPageWrite));
        if (gs == nullptr || handle_out == nullptr) {
            regs[3] = 0u;
            return true;
        }
        HostInflateSlot* slot = nullptr;
        const std::uint32_t handle = inflate_table().allocate(slot);
        if (handle == 0 || slot == nullptr) {
            // Pool full: ask guest to fall back to sysroot/system/lib/libz.so.
            regs[3] = 0u;
            return true;
        }
        std::lock_guard<std::mutex> lock(slot->mutex);
        const int window_bits = static_cast<int>(static_cast<std::int32_t>(a1));
        const int rc = api.inflateInit2_(&slot->strm, window_bits, api.version,
                                         static_cast<int>(sizeof(HostZStream)));
        if (rc != kZOk) {
            inflate_table().release_locked(*slot);
            *handle_out = 0u;
            regs[0] = static_cast<std::uint32_t>(rc);
            regs[3] = 1u;
            return true;
        }
        gs->total_in = static_cast<std::uint32_t>(slot->strm.total_in);
        gs->total_out = static_cast<std::uint32_t>(slot->strm.total_out);
        gs->msg = 0u;
        gs->data_type = slot->strm.data_type;
        gs->adler = static_cast<std::uint32_t>(slot->strm.adler);
        *handle_out = handle;
        regs[0] = static_cast<std::uint32_t>(kZOk);
        regs[3] = 1u;
        return true;
    }

    case ZB_ZLIB_OP_INFLATE: {
        // a0 = guest z_stream*, a1 = host handle, a2 = flush.
        auto* gs = reinterpret_cast<zb_zlib_stream32*>(
            mem.host_ptr(a0, sizeof(zb_zlib_stream32), kPageRead | kPageWrite));
        std::unique_lock<std::mutex> lock;
        HostInflateSlot* slot = inflate_table().find(a1, lock);
        if (gs == nullptr || slot == nullptr) {
            regs[0] = static_cast<std::uint32_t>(kZStreamError);
            regs[3] = 1u;
            return true;
        }
        const std::uint32_t avail_in_before = gs->avail_in;
        const std::uint32_t avail_out_before = gs->avail_out;
        std::uint8_t dummy_out = 0;
        if (!prepare_stream_buffers(mem, *gs, slot->strm, dummy_out)) {
            regs[0] = static_cast<std::uint32_t>(kZStreamError);
            regs[3] = 1u;
            return true;
        }
        const int rc = api.inflate(&slot->strm, static_cast<int>(static_cast<std::int32_t>(a2)));
        slot->strm.next_in = nullptr;
        slot->strm.next_out = nullptr;
        copy_stream_results_to_guest(*gs, slot->strm, avail_in_before, avail_out_before);
        sync_gz_header_to_guest(mem, *slot);
        regs[0] = static_cast<std::uint32_t>(rc);
        regs[3] = 1u;
        return true;
    }

    case ZB_ZLIB_OP_INFLATE_RESET:
    case ZB_ZLIB_OP_INFLATE_RESET2: {
        // a0 = guest z_stream*, a1 = host handle, a2 = windowBits (for RESET2).
        auto* gs = reinterpret_cast<zb_zlib_stream32*>(
            mem.host_ptr(a0, sizeof(zb_zlib_stream32), kPageRead | kPageWrite));
        std::unique_lock<std::mutex> lock;
        HostInflateSlot* slot = inflate_table().find(a1, lock);
        if (gs == nullptr || slot == nullptr) {
            regs[0] = static_cast<std::uint32_t>(kZStreamError);
            regs[3] = 1u;
            return true;
        }
        int rc = kZStreamError;
        if (op == ZB_ZLIB_OP_INFLATE_RESET) {
            rc = api.inflateReset(&slot->strm);
        } else if (api.inflateReset2 != nullptr) {
            rc = api.inflateReset2(&slot->strm, static_cast<int>(static_cast<std::int32_t>(a2)));
        }
        slot->clear_gz_header();
        gs->total_in = static_cast<std::uint32_t>(slot->strm.total_in);
        gs->total_out = static_cast<std::uint32_t>(slot->strm.total_out);
        gs->msg = 0u;
        gs->data_type = slot->strm.data_type;
        gs->adler = static_cast<std::uint32_t>(slot->strm.adler);
        regs[0] = static_cast<std::uint32_t>(rc);
        regs[3] = 1u;
        return true;
    }

    case ZB_ZLIB_OP_INFLATE_END: {
        // a0 = guest z_stream*, a1 = host handle.
        auto* gs = reinterpret_cast<zb_zlib_stream32*>(
            mem.host_ptr(a0, sizeof(zb_zlib_stream32), kPageRead | kPageWrite));
        std::unique_lock<std::mutex> lock;
        HostInflateSlot* slot = inflate_table().find(a1, lock);
        if (slot == nullptr) {
            regs[0] = static_cast<std::uint32_t>(kZStreamError);
            regs[3] = 1u;
            return true;
        }
        const int rc = api.inflateEnd(&slot->strm);
        inflate_table().release_locked(*slot);
        if (gs != nullptr) {
            gs->state = 0u;
            gs->msg = 0u;
        }
        regs[0] = static_cast<std::uint32_t>(rc);
        regs[3] = 1u;
        return true;
    }

    case ZB_ZLIB_OP_INFLATE_SET_DICT: {
        // a0 points to uint32_t args[4] = {strm, handle, dict, dictLength}.
        const auto* args = reinterpret_cast<const std::uint32_t*>(
            mem.host_ptr(a0, 4u * sizeof(std::uint32_t), kPageRead));
        if (args == nullptr || api.inflateSetDictionary == nullptr) {
            regs[0] = static_cast<std::uint32_t>(kZStreamError);
            regs[3] = 1u;
            return true;
        }
        auto* gs = reinterpret_cast<zb_zlib_stream32*>(
            mem.host_ptr(args[0], sizeof(zb_zlib_stream32), kPageRead | kPageWrite));
        std::unique_lock<std::mutex> lock;
        HostInflateSlot* slot = inflate_table().find(args[1], lock);
        const std::uint8_t* dict = nullptr;
        if (args[3] > 0) {
            dict = mem.host_ptr(args[2], args[3], kPageRead);
        } else if (args[2] != 0) {
            dict = &kZlibDummyInByte;
        }
        if (gs == nullptr || slot == nullptr || (args[3] > 0 && dict == nullptr)) {
            regs[0] = static_cast<std::uint32_t>(kZStreamError);
            regs[3] = 1u;
            return true;
        }
        const int rc = api.inflateSetDictionary(&slot->strm, dict, args[3]);
        gs->adler = static_cast<std::uint32_t>(slot->strm.adler);
        gs->msg = 0u;
        regs[0] = static_cast<std::uint32_t>(rc);
        regs[3] = 1u;
        return true;
    }

    case ZB_ZLIB_OP_INFLATE_GET_DICT: {
        // a0 points to uint32_t args[4] = {strm, handle, dict, dictLength_ptr}.
        const auto* args = reinterpret_cast<const std::uint32_t*>(
            mem.host_ptr(a0, 4u * sizeof(std::uint32_t), kPageRead));
        if (args == nullptr || api.inflateGetDictionary == nullptr) {
            regs[0] = static_cast<std::uint32_t>(kZStreamError);
            regs[3] = 1u;
            return true;
        }
        std::unique_lock<std::mutex> lock;
        HostInflateSlot* slot = inflate_table().find(args[1], lock);
        if (slot == nullptr) {
            regs[0] = static_cast<std::uint32_t>(kZStreamError);
            regs[3] = 1u;
            return true;
        }
        unsigned int dict_len = 0;
        int rc = api.inflateGetDictionary(&slot->strm, nullptr, &dict_len);
        if (rc == kZOk && args[2] != 0 && dict_len > 0) {
            std::uint8_t* dict = mem.host_ptr(args[2], dict_len, kPageWrite);
            if (dict == nullptr) {
                regs[0] = static_cast<std::uint32_t>(kZStreamError);
                regs[3] = 1u;
                return true;
            }
            rc = api.inflateGetDictionary(&slot->strm, dict, &dict_len);
        }
        if (rc == kZOk && args[3] != 0) {
            auto* len_p =
                reinterpret_cast<std::uint32_t*>(mem.host_ptr(args[3], 4u, kPageWrite));
            if (len_p == nullptr) {
                regs[0] = static_cast<std::uint32_t>(kZStreamError);
                regs[3] = 1u;
                return true;
            }
            *len_p = dict_len;
        }
        regs[0] = static_cast<std::uint32_t>(rc);
        regs[3] = 1u;
        return true;
    }

    case ZB_ZLIB_OP_INFLATE_SYNC: {
        auto* gs = reinterpret_cast<zb_zlib_stream32*>(
            mem.host_ptr(a0, sizeof(zb_zlib_stream32), kPageRead | kPageWrite));
        std::unique_lock<std::mutex> lock;
        HostInflateSlot* slot = inflate_table().find(a1, lock);
        if (gs == nullptr || slot == nullptr || api.inflateSync == nullptr) {
            regs[0] = static_cast<std::uint32_t>(kZStreamError);
            regs[3] = 1u;
            return true;
        }
        const std::uint32_t avail_in_before = gs->avail_in;
        const std::uint32_t avail_out_before = gs->avail_out;
        std::uint8_t dummy_out = 0;
        if (!prepare_stream_buffers(mem, *gs, slot->strm, dummy_out)) {
            regs[0] = static_cast<std::uint32_t>(kZStreamError);
            regs[3] = 1u;
            return true;
        }
        const int rc = api.inflateSync(&slot->strm);
        slot->strm.next_in = nullptr;
        slot->strm.next_out = nullptr;
        copy_stream_results_to_guest(*gs, slot->strm, avail_in_before, avail_out_before);
        regs[0] = static_cast<std::uint32_t>(rc);
        regs[3] = 1u;
        return true;
    }

    case ZB_ZLIB_OP_INFLATE_COPY: {
        // a0 points to uint32_t args[4] = {dest_strm, source_strm, src_handle, dst_handle_out_ptr}.
        const auto* args = reinterpret_cast<const std::uint32_t*>(
            mem.host_ptr(a0, 4u * sizeof(std::uint32_t), kPageRead));
        if (args == nullptr || api.inflateCopy == nullptr) {
            regs[0] = static_cast<std::uint32_t>(kZStreamError);
            regs[3] = 1u;
            return true;
        }
        auto* gdst = reinterpret_cast<zb_zlib_stream32*>(
            mem.host_ptr(args[0], sizeof(zb_zlib_stream32), kPageWrite));
        const auto* gsrc = reinterpret_cast<const zb_zlib_stream32*>(
            mem.host_ptr(args[1], sizeof(zb_zlib_stream32), kPageRead));
        auto* handle_out =
            reinterpret_cast<std::uint32_t*>(mem.host_ptr(args[3], 4u, kPageWrite));
        if (gdst == nullptr || gsrc == nullptr || handle_out == nullptr) {
            regs[0] = static_cast<std::uint32_t>(kZStreamError);
            regs[3] = 1u;
            return true;
        }
        HostInflateSlot* dst_slot = nullptr;
        const std::uint32_t dst_handle = inflate_table().allocate(dst_slot);
        if (dst_handle == 0 || dst_slot == nullptr) {
            regs[0] = static_cast<std::uint32_t>(kZMemError);
            regs[3] = 1u;
            return true;
        }
        std::unique_lock<std::mutex> src_lock;
        HostInflateSlot* src_slot = inflate_table().find(args[2], src_lock);
        if (src_slot == nullptr) {
            std::lock_guard<std::mutex> dlock(dst_slot->mutex);
            inflate_table().release_locked(*dst_slot);
            regs[0] = static_cast<std::uint32_t>(kZStreamError);
            regs[3] = 1u;
            return true;
        }
        std::lock_guard<std::mutex> dlock(dst_slot->mutex);
        const int rc = api.inflateCopy(&dst_slot->strm, &src_slot->strm);
        if (rc != kZOk) {
            inflate_table().release_locked(*dst_slot);
            *handle_out = 0u;
            regs[0] = static_cast<std::uint32_t>(rc);
            regs[3] = 1u;
            return true;
        }
        // Never leave dst_slot->strm's internal state->head pointing at src_slot->gz_header.
        if (src_slot->has_gz_header) {
            dst_slot->has_gz_header = true;
            dst_slot->gz_header_synced = src_slot->gz_header_synced;
            dst_slot->guest_gz_header = src_slot->guest_gz_header;
            dst_slot->guest_extra_addr = src_slot->guest_extra_addr;
            dst_slot->guest_extra_max = src_slot->guest_extra_max;
            dst_slot->guest_name_addr = src_slot->guest_name_addr;
            dst_slot->guest_name_max = src_slot->guest_name_max;
            dst_slot->guest_comment_addr = src_slot->guest_comment_addr;
            dst_slot->guest_comm_max = src_slot->guest_comm_max;
            dst_slot->gz_extra_buf = src_slot->gz_extra_buf;
            dst_slot->gz_name_buf = src_slot->gz_name_buf;
            dst_slot->gz_comment_buf = src_slot->gz_comment_buf;
            dst_slot->gz_header = src_slot->gz_header;
            dst_slot->gz_header.extra =
                (src_slot->gz_header.extra != nullptr && !dst_slot->gz_extra_buf.empty())
                    ? dst_slot->gz_extra_buf.data()
                    : nullptr;
            dst_slot->gz_header.extra_max =
                static_cast<unsigned int>(dst_slot->gz_extra_buf.size());
            dst_slot->gz_header.name =
                (src_slot->gz_header.name != nullptr && !dst_slot->gz_name_buf.empty())
                    ? dst_slot->gz_name_buf.data()
                    : nullptr;
            dst_slot->gz_header.name_max =
                static_cast<unsigned int>(dst_slot->gz_name_buf.size());
            dst_slot->gz_header.comment =
                (src_slot->gz_header.comment != nullptr && !dst_slot->gz_comment_buf.empty())
                    ? dst_slot->gz_comment_buf.data()
                    : nullptr;
            dst_slot->gz_header.comm_max =
                static_cast<unsigned int>(dst_slot->gz_comment_buf.size());
            if (api.inflateGetHeader != nullptr) {
                const int saved_done = dst_slot->gz_header.done;
                if (api.inflateGetHeader(&dst_slot->strm, &dst_slot->gz_header) == kZOk) {
                    dst_slot->gz_header.done = saved_done;
                } else {
                    dst_slot->clear_gz_header();
                }
            } else {
                dst_slot->clear_gz_header();
            }
        } else if (api.inflateGetHeader != nullptr) {
            (void)api.inflateGetHeader(&dst_slot->strm, nullptr);
        }
        *gdst = *gsrc;
        gdst->msg = 0u;
        *handle_out = dst_handle;
        regs[0] = static_cast<std::uint32_t>(kZOk);
        regs[3] = 1u;
        return true;
    }

    case ZB_ZLIB_OP_INFLATE_PRIME: {
        // a0 points to uint32_t args[3] = {handle, bits, value}.
        const auto* args = reinterpret_cast<const std::uint32_t*>(
            mem.host_ptr(a0, 3u * sizeof(std::uint32_t), kPageRead));
        if (args == nullptr || api.inflatePrime == nullptr) {
            regs[0] = static_cast<std::uint32_t>(kZStreamError);
            regs[3] = 1u;
            return true;
        }
        std::unique_lock<std::mutex> lock;
        HostInflateSlot* slot = inflate_table().find(args[0], lock);
        if (slot == nullptr) {
            regs[0] = static_cast<std::uint32_t>(kZStreamError);
            regs[3] = 1u;
            return true;
        }
        const int rc = api.inflatePrime(&slot->strm, static_cast<int>(static_cast<std::int32_t>(args[1])),
                                        static_cast<int>(static_cast<std::int32_t>(args[2])));
        regs[0] = static_cast<std::uint32_t>(rc);
        regs[3] = 1u;
        return true;
    }

    case ZB_ZLIB_OP_INFLATE_PENDING: {
        // a0 = handle, a1 = pending_ptr, a2 = bits_ptr.
        std::unique_lock<std::mutex> lock;
        HostInflateSlot* slot = inflate_table().find(a0, lock);
        if (slot == nullptr || api.inflatePending == nullptr) {
            regs[0] = static_cast<std::uint32_t>(kZStreamError);
            regs[3] = 1u;
            return true;
        }
        unsigned int pending = 0;
        int bits = 0;
        const int rc = api.inflatePending(&slot->strm, &pending, &bits);
        if (a1 != 0) {
            auto* p = reinterpret_cast<std::uint32_t*>(mem.host_ptr(a1, 4u, kPageWrite));
            if (p != nullptr) *p = pending;
        }
        if (a2 != 0) {
            auto* b = reinterpret_cast<std::int32_t*>(mem.host_ptr(a2, 4u, kPageWrite));
            if (b != nullptr) *b = bits;
        }
        regs[0] = static_cast<std::uint32_t>(rc);
        regs[3] = 1u;
        return true;
    }

    case ZB_ZLIB_OP_INFLATE_SYNC_POINT: {
        std::unique_lock<std::mutex> lock;
        HostInflateSlot* slot = inflate_table().find(a0, lock);
        if (slot == nullptr || api.inflateSyncPoint == nullptr) {
            regs[0] = static_cast<std::uint32_t>(kZStreamError);
            regs[3] = 1u;
            return true;
        }
        regs[0] = static_cast<std::uint32_t>(api.inflateSyncPoint(&slot->strm));
        regs[3] = 1u;
        return true;
    }

    case ZB_ZLIB_OP_INFLATE_MARK: {
        std::unique_lock<std::mutex> lock;
        HostInflateSlot* slot = inflate_table().find(a0, lock);
        if (slot == nullptr || api.inflateMark == nullptr) {
            regs[0] = static_cast<std::uint32_t>(-65536);
            regs[3] = 1u;
            return true;
        }
        regs[0] = static_cast<std::uint32_t>(static_cast<std::int32_t>(api.inflateMark(&slot->strm)));
        regs[3] = 1u;
        return true;
    }

    case ZB_ZLIB_OP_INFLATE_CODES_USED: {
        std::unique_lock<std::mutex> lock;
        HostInflateSlot* slot = inflate_table().find(a0, lock);
        if (slot == nullptr || api.inflateCodesUsed == nullptr) {
            regs[0] = ~0u;
            regs[3] = 1u;
            return true;
        }
        regs[0] = static_cast<std::uint32_t>(api.inflateCodesUsed(&slot->strm));
        regs[3] = 1u;
        return true;
    }

    case ZB_ZLIB_OP_INFLATE_GET_HEADER: {
        // a0 = handle, a1 = guest gz_header*.
        std::unique_lock<std::mutex> lock;
        HostInflateSlot* slot = inflate_table().find(a0, lock);
        if (slot == nullptr || api.inflateGetHeader == nullptr) {
            regs[0] = static_cast<std::uint32_t>(kZStreamError);
            regs[3] = 1u;
            return true;
        }
        if (a1 == 0) {
            const int rc = api.inflateGetHeader(&slot->strm, nullptr);
            if (rc == kZOk) slot->clear_gz_header();
            regs[0] = static_cast<std::uint32_t>(rc);
            regs[3] = 1u;
            return true;
        }
        auto* gh = reinterpret_cast<zb_zlib_gz_header32*>(
            mem.host_ptr(a1, sizeof(zb_zlib_gz_header32), kPageRead | kPageWrite));
        if (gh == nullptr) {
            regs[0] = static_cast<std::uint32_t>(kZStreamError);
            regs[3] = 1u;
            return true;
        }
        // Keep only host-owned staging buffers in slot->gz_header; never retain raw guest memory
        // pointers across calls. Staging buffers are copied back to validated guest pointers on
        // inflate() completion when gz_header.done != 0.
        std::vector<std::uint8_t> extra_buf;
        std::vector<std::uint8_t> name_buf;
        std::vector<std::uint8_t> comment_buf;
        std::uint32_t extra_addr = 0;
        std::uint32_t extra_cap = 0;
        std::uint32_t name_addr = 0;
        std::uint32_t name_cap = 0;
        std::uint32_t comment_addr = 0;
        std::uint32_t comment_cap = 0;
        if (gh->extra != 0 && gh->extra_max > 0) {
            extra_addr = gh->extra;
            extra_cap = std::min(gh->extra_max, kMaxGzHeaderFieldBytes);
            extra_buf.assign(extra_cap, 0u);
        }
        if (gh->name != 0 && gh->name_max > 0) {
            name_addr = gh->name;
            name_cap = std::min(gh->name_max, kMaxGzHeaderFieldBytes);
            name_buf.assign(name_cap, 0u);
        }
        if (gh->comment != 0 && gh->comm_max > 0) {
            comment_addr = gh->comment;
            comment_cap = std::min(gh->comm_max, kMaxGzHeaderFieldBytes);
            comment_buf.assign(comment_cap, 0u);
        }
        slot->clear_gz_header();
        slot->guest_gz_header = a1;
        slot->guest_extra_addr = extra_addr;
        slot->guest_extra_max = extra_cap;
        slot->guest_name_addr = name_addr;
        slot->guest_name_max = name_cap;
        slot->guest_comment_addr = comment_addr;
        slot->guest_comm_max = comment_cap;
        slot->gz_extra_buf = std::move(extra_buf);
        slot->gz_name_buf = std::move(name_buf);
        slot->gz_comment_buf = std::move(comment_buf);
        slot->bind_gz_header_buffers();
        const int rc = api.inflateGetHeader(&slot->strm, &slot->gz_header);
        if (rc == kZOk) {
            slot->has_gz_header = true;
            sync_gz_header_to_guest(mem, *slot);
        } else {
            slot->clear_gz_header();
        }
        regs[0] = static_cast<std::uint32_t>(rc);
        regs[3] = 1u;
        return true;
    }

    default:
        regs[3] = 0u;
        return true;
    }
}

}  // namespace zb
