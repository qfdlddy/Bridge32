/* Compatibility & fast-path runtime library for arm32 guests:
 * 1. Symbols that old NDK-era guest libraries import from libc.so but modern bionic no longer
 *    exports (e.g. __aeabi_d2lz).
 * 2. Fast-SVC host-accelerated memcpy/memmove/memset/memcmp (+ ARM EABI aliases) preloaded via
 *    LD_PRELOAD ahead of libc.so so bulk transfers (>= 256 bytes) execute at native AArch64 NEON
 *    bandwidth directly on the host memory arena instead of translated arm32 loops.
 *
 * Built with -fno-builtin so fallback loops never recurse back into memcpy/memset/memmove. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>

#include "zb/library_protocol.h"

#define ZB_FAST_MEM_THRESHOLD 128u
#define ZB_FAST_STR_THRESHOLD 64u
#define ZB_FAST_STR2_THRESHOLD 32u
#define ZB_FAST_ZLIB_HASH_THRESHOLD 64u
#define ZB_ZLIB_SLOTS 512u

_Static_assert(ZB_FAST_MEMCPY_INDEX == 0xFE10u, "ZB_FAST_MEMCPY_INDEX mismatch");
_Static_assert(ZB_FAST_MEMMOVE_INDEX == 0xFE11u, "ZB_FAST_MEMMOVE_INDEX mismatch");
_Static_assert(ZB_FAST_MEMSET_INDEX == 0xFE12u, "ZB_FAST_MEMSET_INDEX mismatch");
_Static_assert(ZB_FAST_MEMCMP_INDEX == 0xFE13u, "ZB_FAST_MEMCMP_INDEX mismatch");
_Static_assert(ZB_FAST_ZLIB_CRC32_INDEX == 0xFE14u, "ZB_FAST_ZLIB_CRC32_INDEX mismatch");
_Static_assert(ZB_FAST_ZLIB_ADLER32_INDEX == 0xFE15u, "ZB_FAST_ZLIB_ADLER32_INDEX mismatch");
_Static_assert(ZB_FAST_ZLIB_OP_INDEX == 0xFE16u, "ZB_FAST_ZLIB_OP_INDEX mismatch");
_Static_assert(ZB_FAST_MATH_F32_INDEX == 0xFE17u, "ZB_FAST_MATH_F32_INDEX mismatch");
_Static_assert(ZB_FAST_MATH_F64_INDEX == 0xFE18u, "ZB_FAST_MATH_F64_INDEX mismatch");
_Static_assert(ZB_FAST_STR_OP_INDEX == 0xFE19u, "ZB_FAST_STR_OP_INDEX mismatch");
_Static_assert(sizeof(struct zb_zlib_stream32) == 56u, "zb_zlib_stream32 size mismatch");
_Static_assert(sizeof(struct zb_zlib_gz_header32) == 52u, "zb_zlib_gz_header32 size mismatch");

/* double -> int64, truncating (ARM EABI run-time helper). Written with 32-bit conversions
 * only: a plain (long long) cast would itself compile to a call to __aeabi_d2lz. */
long long __aeabi_d2lz(double value) {
    if (value != value) return 0;
    if (value >= 9223372036854775807.0) return LLONG_MAX;
    if (value <= -9223372036854775808.0) return LLONG_MIN;
    int negative = value < 0.0;
    double magnitude = negative ? -value : value;
    unsigned int high = (unsigned int)(magnitude / 4294967296.0);
    unsigned int low = (unsigned int)(magnitude - (double)high * 4294967296.0);
    unsigned long long result = ((unsigned long long)high << 32) | low;
    return negative ? -(long long)result : (long long)result;
}

typedef uint32_t zb_u32_u __attribute__((aligned(1)));

static inline void zb_copy_forward(uint8_t* dst, const uint8_t* src, size_t n) {
    while (n >= 16u) {
        zb_u32_u a = ((const zb_u32_u*)src)[0];
        zb_u32_u b = ((const zb_u32_u*)src)[1];
        zb_u32_u c = ((const zb_u32_u*)src)[2];
        zb_u32_u d = ((const zb_u32_u*)src)[3];
        ((zb_u32_u*)dst)[0] = a;
        ((zb_u32_u*)dst)[1] = b;
        ((zb_u32_u*)dst)[2] = c;
        ((zb_u32_u*)dst)[3] = d;
        dst += 16u;
        src += 16u;
        n -= 16u;
    }
    while (n >= 4u) {
        *(zb_u32_u*)dst = *(const zb_u32_u*)src;
        dst += 4u;
        src += 4u;
        n -= 4u;
    }
    while (n--) *dst++ = *src++;
}

static inline void zb_copy_backward(uint8_t* dst, const uint8_t* src, size_t n) {
    dst += n;
    src += n;
    while (n >= 16u) {
        dst -= 16u;
        src -= 16u;
        zb_u32_u d = ((const zb_u32_u*)src)[3];
        zb_u32_u c = ((const zb_u32_u*)src)[2];
        zb_u32_u b = ((const zb_u32_u*)src)[1];
        zb_u32_u a = ((const zb_u32_u*)src)[0];
        ((zb_u32_u*)dst)[3] = d;
        ((zb_u32_u*)dst)[2] = c;
        ((zb_u32_u*)dst)[1] = b;
        ((zb_u32_u*)dst)[0] = a;
        n -= 16u;
    }
    while (n >= 4u) {
        dst -= 4u;
        src -= 4u;
        *(zb_u32_u*)dst = *(const zb_u32_u*)src;
        n -= 4u;
    }
    while (n--) *--dst = *--src;
}

static inline __attribute__((always_inline)) void* zb_memcpy_small(void* dst, const void* src,
                                                                   size_t n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    if (d > s && (size_t)(d - s) < n) {
        zb_copy_backward(d, s, n);
    } else {
        zb_copy_forward(d, s, n);
    }
    return dst;
}

static inline __attribute__((always_inline)) void* zb_memset_small(void* dst, int c, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t b = (uint8_t)c;
    if (n >= 4u) {
        uint32_t w = (uint32_t)b;
        w |= w << 8;
        w |= w << 16;
        while (n >= 16u) {
            ((zb_u32_u*)d)[0] = w;
            ((zb_u32_u*)d)[1] = w;
            ((zb_u32_u*)d)[2] = w;
            ((zb_u32_u*)d)[3] = w;
            d += 16u;
            n -= 16u;
        }
        while (n >= 4u) {
            *(zb_u32_u*)d = w;
            d += 4u;
            n -= 4u;
        }
    }
    while (n--) *d++ = b;
    return dst;
}

static __attribute__((noinline, target("arm"))) int zb_memcmp_small(const void* s1, const void* s2,
                                                                    size_t n) {
    const uint8_t* a = (const uint8_t*)s1;
    const uint8_t* b = (const uint8_t*)s2;
    while (n >= 4u && *(const zb_u32_u*)a == *(const zb_u32_u*)b) {
        a += 4u;
        b += 4u;
        n -= 4u;
    }
    while (n--) {
        if (*a != *b) return (int)*a - (int)*b;
        ++a;
        ++b;
    }
    return 0;
}

__attribute__((target("arm")))
void* memcpy(void* dst, const void* src, size_t n) {
    if (n == 0u || dst == src) return dst;
    if (n >= ZB_FAST_MEM_THRESHOLD) {
        register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)dst;
        register uint32_t r1 __asm__("r1") = (uint32_t)(uintptr_t)src;
        register uint32_t r2 __asm__("r2") = (uint32_t)n;
        register uint32_t r3 __asm__("r3") = 0u;
        __asm__ volatile("svc #0x5afe10" : "+r"(r3) : "r"(r0), "r"(r1), "r"(r2) : "memory");
        if (r3 != 0u) return dst;
    }
    return zb_memcpy_small(dst, src, n);
}

__attribute__((target("arm")))
void* memmove(void* dst, const void* src, size_t n) {
    if (n == 0u || dst == src) return dst;
    if (n >= ZB_FAST_MEM_THRESHOLD) {
        register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)dst;
        register uint32_t r1 __asm__("r1") = (uint32_t)(uintptr_t)src;
        register uint32_t r2 __asm__("r2") = (uint32_t)n;
        register uint32_t r3 __asm__("r3") = 0u;
        __asm__ volatile("svc #0x5afe11" : "+r"(r3) : "r"(r0), "r"(r1), "r"(r2) : "memory");
        if (r3 != 0u) return dst;
    }
    return zb_memcpy_small(dst, src, n);
}

__attribute__((target("arm")))
void* memset(void* dst, int c, size_t n) {
    if (n == 0u) return dst;
    if (n >= ZB_FAST_MEM_THRESHOLD) {
        register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)dst;
        register uint32_t r1 __asm__("r1") = (uint32_t)(uint8_t)c;
        register uint32_t r2 __asm__("r2") = (uint32_t)n;
        register uint32_t r3 __asm__("r3") = 0u;
        __asm__ volatile("svc #0x5afe12" : "+r"(r3) : "r"(r0), "r"(r1), "r"(r2) : "memory");
        if (r3 != 0u) return dst;
    }
    return zb_memset_small(dst, c, n);
}

__attribute__((target("arm")))
int memcmp(const void* s1, const void* s2, size_t n) {
    if (n == 0u || s1 == s2) return 0;
    if (n >= ZB_FAST_MEM_THRESHOLD) {
        register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)s1;
        register uint32_t r1 __asm__("r1") = (uint32_t)(uintptr_t)s2;
        register uint32_t r2 __asm__("r2") = (uint32_t)n;
        register uint32_t r3 __asm__("r3") = 0u;
        __asm__ volatile("svc #0x5afe13" : "+r"(r0), "+r"(r3) : "r"(r1), "r"(r2) : "memory");
        if (r3 != 0u) return (int)r0;
        return zb_memcmp_small((const void*)(uintptr_t)r0, (const void*)(uintptr_t)r1, (size_t)r2);
    }
    return zb_memcmp_small(s1, s2, n);
}

/* ARM EABI memory helpers: note that __aeabi_memset swaps (n, c) relative to ISO C memset. */
void __aeabi_memcpy(void* dst, const void* src, size_t n) { (void)memcpy(dst, src, n); }
void __aeabi_memcpy4(void* dst, const void* src, size_t n) { (void)memcpy(dst, src, n); }
void __aeabi_memcpy8(void* dst, const void* src, size_t n) { (void)memcpy(dst, src, n); }

void __aeabi_memmove(void* dst, const void* src, size_t n) { (void)memmove(dst, src, n); }
void __aeabi_memmove4(void* dst, const void* src, size_t n) { (void)memmove(dst, src, n); }
void __aeabi_memmove8(void* dst, const void* src, size_t n) { (void)memmove(dst, src, n); }

void __aeabi_memset(void* dst, size_t n, int c) { (void)memset(dst, c, n); }
void __aeabi_memset4(void* dst, size_t n, int c) { (void)memset(dst, c, n); }
void __aeabi_memset8(void* dst, size_t n, int c) { (void)memset(dst, c, n); }

void __aeabi_memclr(void* dst, size_t n) { (void)memset(dst, 0, n); }
void __aeabi_memclr4(void* dst, size_t n) { (void)memset(dst, 0, n); }
void __aeabi_memclr8(void* dst, size_t n) { (void)memset(dst, 0, n); }

/* ------------------------------------------------------------------------------------------
 * 3. Fast-SVC native host zlib acceleration (host ARM64 libz.so with hardware CRC32/NEON).
 *    Stream handles live in a static BSS sentinel array so any z_stream initialized here is
 *    recognized in O(1); non-host streams and host-declined calls forward cleanly via RTLD_NEXT
 *    to sysroot/system/lib/libz.so.
 * ------------------------------------------------------------------------------------------ */

static uint32_t g_zb_inflate_slots[ZB_ZLIB_SLOTS];
static uint32_t g_zb_inflate_hint = 0u;
static void* g_zb_libz_handle = NULL;
static void* g_zb_libm_handle = NULL;

static void* zb_dlopen_cached(void** handle_cache, const char* soname) {
    void* h = __atomic_load_n(handle_cache, __ATOMIC_ACQUIRE);
    if (h != NULL) return h;
    h = dlopen(soname, RTLD_LAZY | RTLD_LOCAL);
    if (h != NULL) __atomic_store_n(handle_cache, h, __ATOMIC_RELEASE);
    return h;
}

/* Resolve the underlying symbol from guest libz.so / libm.so.
 * libzbcompat.so is LD_PRELOADed ahead of guest libraries, while guest plugins typically load
 * libz.so / libm.so as RTLD_LOCAL dependencies. In Bionic's linker, dlsym(RTLD_NEXT, ...) does
 * not see RTLD_LOCAL libraries and returns NULL, so fall back to dlopen(soname, RTLD_LOCAL)
 * which searches that library directly and bypasses LD_PRELOAD. */
static void* zb_next_sym_lib(void** cache, void** lib_handle, const char* soname,
                             const char* name) {
    void* fn = __atomic_load_n(cache, __ATOMIC_ACQUIRE);
    if (fn != NULL) return fn;
    fn = dlsym(RTLD_NEXT, name);
    if (fn == NULL && soname != NULL) {
        void* h = zb_dlopen_cached(lib_handle, soname);
        if (h != NULL) fn = dlsym(h, name);
    }
    if (fn != NULL) __atomic_store_n(cache, fn, __ATOMIC_RELEASE);
    return fn;
}

static void* zb_next_sym(void** cache, const char* name) {
    return zb_next_sym_lib(cache, &g_zb_libz_handle, "libz.so", name);
}

static void* zb_next_math_sym(void** cache, const char* name) {
    return zb_next_sym_lib(cache, &g_zb_libm_handle, "libm.so", name);
}

static inline uint32_t* zb_inflate_slot_of(const struct zb_zlib_stream32* strm) {
    if (strm == NULL) return NULL;
    uintptr_t p = (uintptr_t)strm->state;
    uintptr_t base = (uintptr_t)&g_zb_inflate_slots[0];
    if (p < base || p >= base + sizeof(g_zb_inflate_slots)) return NULL;
    if (((p - base) & 3u) != 0u) return NULL;
    return (uint32_t*)p;
}

static uint32_t* zb_alloc_inflate_slot(void) {
    uint32_t start = __atomic_fetch_add(&g_zb_inflate_hint, 1u, __ATOMIC_RELAXED) % ZB_ZLIB_SLOTS;
    for (uint32_t i = 0u; i < ZB_ZLIB_SLOTS; ++i) {
        uint32_t idx = (start + i) % ZB_ZLIB_SLOTS;
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&g_zb_inflate_slots[idx], &expected, 1u, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            return &g_zb_inflate_slots[idx];
        }
    }
    return NULL;
}

__attribute__((target("arm")))
static uint32_t zb_zlib_svc(uint32_t op, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t* handled) {
    register uint32_t r0 __asm__("r0") = op;
    register uint32_t r1 __asm__("r1") = a0;
    register uint32_t r2 __asm__("r2") = a1;
    register uint32_t r3 __asm__("r3") = a2;
    __asm__ volatile("svc #0x5afe16" : "+r"(r0), "+r"(r3) : "r"(r1), "r"(r2) : "memory");
    *handled = r3;
    return r0;
}

__attribute__((target("arm")))
unsigned long crc32(unsigned long crc, const unsigned char* buf, unsigned int len) {
    if (buf == NULL) return 0ul;
    if (len == 0u) return crc;
    {
        register uint32_t r0 __asm__("r0") = (uint32_t)crc;
        register uint32_t r1 __asm__("r1") = (uint32_t)(uintptr_t)buf;
        register uint32_t r2 __asm__("r2") = (uint32_t)len;
        register uint32_t r3 __asm__("r3");
        __asm__ volatile("svc #0x5afe14" : "+r"(r0), "=r"(r3) : "r"(r1), "r"(r2) : "memory");
        if (r3 != 0u) return (unsigned long)r0;
    }
    static void* next = NULL;
    typedef unsigned long (*Fn)(unsigned long, const unsigned char*, unsigned int);
    Fn fn = (Fn)zb_next_sym(&next, "crc32");
    return fn ? fn(crc, buf, len) : crc;
}

unsigned long crc32_z(unsigned long crc, const unsigned char* buf, size_t len) {
    return crc32(crc, buf, (unsigned int)len);
}

__attribute__((target("arm")))
unsigned long adler32(unsigned long adler, const unsigned char* buf, unsigned int len) {
    if (buf == NULL) return 1ul;
    if (len == 0u) return adler;
    {
        register uint32_t r0 __asm__("r0") = (uint32_t)adler;
        register uint32_t r1 __asm__("r1") = (uint32_t)(uintptr_t)buf;
        register uint32_t r2 __asm__("r2") = (uint32_t)len;
        register uint32_t r3 __asm__("r3");
        __asm__ volatile("svc #0x5afe15" : "+r"(r0), "=r"(r3) : "r"(r1), "r"(r2) : "memory");
        if (r3 != 0u) return (unsigned long)r0;
    }
    static void* next = NULL;
    typedef unsigned long (*Fn)(unsigned long, const unsigned char*, unsigned int);
    Fn fn = (Fn)zb_next_sym(&next, "adler32");
    return fn ? fn(adler, buf, len) : adler;
}

unsigned long adler32_z(unsigned long adler, const unsigned char* buf, size_t len) {
    return adler32(adler, buf, (unsigned int)len);
}

int uncompress2(unsigned char* dest, unsigned long* destLen,
                const unsigned char* source, unsigned long* sourceLen) {
    if (destLen != NULL && sourceLen != NULL) {
        uint32_t dl = (uint32_t)(*destLen);
        uint32_t sl = (uint32_t)(*sourceLen);
        uint32_t args[4] = {
            (uint32_t)(uintptr_t)dest,
            (uint32_t)(uintptr_t)&dl,
            (uint32_t)(uintptr_t)source,
            (uint32_t)(uintptr_t)&sl,
        };
        uint32_t handled = 0u;
        uint32_t rc = zb_zlib_svc(ZB_ZLIB_OP_UNCOMPRESS2, (uint32_t)(uintptr_t)args, 0u, 0u, &handled);
        if (handled != 0u) {
            *destLen = (unsigned long)dl;
            *sourceLen = (unsigned long)sl;
            return (int)rc;
        }
    }
    static void* next = NULL;
    typedef int (*Fn)(unsigned char*, unsigned long*, const unsigned char*, unsigned long*);
    Fn fn = (Fn)zb_next_sym(&next, "uncompress2");
    return fn ? fn(dest, destLen, source, sourceLen) : -2;
}

int uncompress(unsigned char* dest, unsigned long* destLen,
               const unsigned char* source, unsigned long sourceLen) {
    unsigned long sl = sourceLen;
    if (destLen != NULL) {
        uint32_t dl = (uint32_t)(*destLen);
        uint32_t sl32 = (uint32_t)sl;
        uint32_t args[4] = {
            (uint32_t)(uintptr_t)dest,
            (uint32_t)(uintptr_t)&dl,
            (uint32_t)(uintptr_t)source,
            (uint32_t)(uintptr_t)&sl32,
        };
        uint32_t handled = 0u;
        uint32_t rc = zb_zlib_svc(ZB_ZLIB_OP_UNCOMPRESS2, (uint32_t)(uintptr_t)args, 0u, 0u, &handled);
        if (handled != 0u) {
            *destLen = (unsigned long)dl;
            return (int)rc;
        }
    }
    static void* next = NULL;
    typedef int (*Fn)(unsigned char*, unsigned long*, const unsigned char*, unsigned long);
    Fn fn = (Fn)zb_next_sym(&next, "uncompress");
    return fn ? fn(dest, destLen, source, sourceLen) : -2;
}

int compress2(unsigned char* dest, unsigned long* destLen,
              const unsigned char* source, unsigned long sourceLen, int level) {
    if (destLen != NULL) {
        uint32_t dl = (uint32_t)(*destLen);
        uint32_t args[5] = {
            (uint32_t)(uintptr_t)dest,
            (uint32_t)(uintptr_t)&dl,
            (uint32_t)(uintptr_t)source,
            (uint32_t)sourceLen,
            (uint32_t)level,
        };
        uint32_t handled = 0u;
        uint32_t rc = zb_zlib_svc(ZB_ZLIB_OP_COMPRESS2, (uint32_t)(uintptr_t)args, 0u, 0u, &handled);
        if (handled != 0u) {
            *destLen = (unsigned long)dl;
            return (int)rc;
        }
    }
    static void* next = NULL;
    typedef int (*Fn)(unsigned char*, unsigned long*, const unsigned char*, unsigned long, int);
    Fn fn = (Fn)zb_next_sym(&next, "compress2");
    return fn ? fn(dest, destLen, source, sourceLen, level) : -2;
}

int compress(unsigned char* dest, unsigned long* destLen,
             const unsigned char* source, unsigned long sourceLen) {
    return compress2(dest, destLen, source, sourceLen, -1 /* Z_DEFAULT_COMPRESSION */);
}

int inflateInit2_(struct zb_zlib_stream32* strm, int windowBits,
                  const char* version, int stream_size) {
    if (strm != NULL && version != NULL && version[0] == '1' &&
        stream_size == (int)sizeof(struct zb_zlib_stream32)) {
        uint32_t* slot = zb_alloc_inflate_slot();
        if (slot != NULL) {
            uint32_t host_handle = 0u;
            uint32_t handled = 0u;
            uint32_t rc = zb_zlib_svc(ZB_ZLIB_OP_INFLATE_INIT2, (uint32_t)(uintptr_t)strm,
                                      (uint32_t)windowBits, (uint32_t)(uintptr_t)&host_handle,
                                      &handled);
            if (handled != 0u) {
                if ((int)rc == 0 && host_handle != 0u) {
                    __atomic_store_n(slot, host_handle, __ATOMIC_RELEASE);
                    strm->state = (uint32_t)(uintptr_t)slot;
                    return 0;
                }
                __atomic_store_n(slot, 0u, __ATOMIC_RELEASE);
                strm->state = 0u;
                return (int)rc;
            }
            __atomic_store_n(slot, 0u, __ATOMIC_RELEASE);
        }
    }
    static void* next = NULL;
    typedef int (*Fn)(struct zb_zlib_stream32*, int, const char*, int);
    Fn fn = (Fn)zb_next_sym(&next, "inflateInit2_");
    return fn ? fn(strm, windowBits, version, stream_size) : -6;
}

int inflateInit_(struct zb_zlib_stream32* strm, const char* version, int stream_size) {
    return inflateInit2_(strm, 15 /* MAX_WBITS */, version, stream_size);
}

int inflate(struct zb_zlib_stream32* strm, int flush) {
    uint32_t* slot = zb_inflate_slot_of(strm);
    if (slot != NULL) {
        uint32_t handle = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        if (handle > 1u) {
            uint32_t handled = 0u;
            uint32_t rc = zb_zlib_svc(ZB_ZLIB_OP_INFLATE, (uint32_t)(uintptr_t)strm, handle,
                                      (uint32_t)flush, &handled);
            if (handled != 0u) return (int)rc;
        }
        return -2;
    }
    static void* next = NULL;
    typedef int (*Fn)(struct zb_zlib_stream32*, int);
    Fn fn = (Fn)zb_next_sym(&next, "inflate");
    return fn ? fn(strm, flush) : -2;
}

int inflateReset(struct zb_zlib_stream32* strm) {
    uint32_t* slot = zb_inflate_slot_of(strm);
    if (slot != NULL) {
        uint32_t handle = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        if (handle > 1u) {
            uint32_t handled = 0u;
            uint32_t rc = zb_zlib_svc(ZB_ZLIB_OP_INFLATE_RESET, (uint32_t)(uintptr_t)strm,
                                      handle, 0u, &handled);
            if (handled != 0u) return (int)rc;
        }
        return -2;
    }
    static void* next = NULL;
    typedef int (*Fn)(struct zb_zlib_stream32*);
    Fn fn = (Fn)zb_next_sym(&next, "inflateReset");
    return fn ? fn(strm) : -2;
}

int inflateReset2(struct zb_zlib_stream32* strm, int windowBits) {
    uint32_t* slot = zb_inflate_slot_of(strm);
    if (slot != NULL) {
        uint32_t handle = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        if (handle > 1u) {
            uint32_t handled = 0u;
            uint32_t rc = zb_zlib_svc(ZB_ZLIB_OP_INFLATE_RESET2, (uint32_t)(uintptr_t)strm,
                                      handle, (uint32_t)windowBits, &handled);
            if (handled != 0u) return (int)rc;
        }
        return -2;
    }
    static void* next = NULL;
    typedef int (*Fn)(struct zb_zlib_stream32*, int);
    Fn fn = (Fn)zb_next_sym(&next, "inflateReset2");
    return fn ? fn(strm, windowBits) : -2;
}

int inflateEnd(struct zb_zlib_stream32* strm) {
    uint32_t* slot = zb_inflate_slot_of(strm);
    if (slot != NULL) {
        uint32_t handle = __atomic_exchange_n(slot, 0u, __ATOMIC_ACQ_REL);
        strm->state = 0u;
        if (handle > 1u) {
            uint32_t handled = 0u;
            uint32_t rc = zb_zlib_svc(ZB_ZLIB_OP_INFLATE_END, (uint32_t)(uintptr_t)strm,
                                      handle, 0u, &handled);
            if (handled != 0u) return (int)rc;
        }
        return -2;
    }
    static void* next = NULL;
    typedef int (*Fn)(struct zb_zlib_stream32*);
    Fn fn = (Fn)zb_next_sym(&next, "inflateEnd");
    return fn ? fn(strm) : -2;
}

int inflateSetDictionary(struct zb_zlib_stream32* strm, const unsigned char* dict,
                         unsigned int dictLength) {
    uint32_t* slot = zb_inflate_slot_of(strm);
    if (slot != NULL) {
        uint32_t handle = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        if (handle > 1u) {
            uint32_t args[4] = {
                (uint32_t)(uintptr_t)strm,
                handle,
                (uint32_t)(uintptr_t)dict,
                dictLength,
            };
            uint32_t handled = 0u;
            uint32_t rc = zb_zlib_svc(ZB_ZLIB_OP_INFLATE_SET_DICT, (uint32_t)(uintptr_t)args,
                                      0u, 0u, &handled);
            if (handled != 0u) return (int)rc;
        }
        return -2;
    }
    static void* next = NULL;
    typedef int (*Fn)(struct zb_zlib_stream32*, const unsigned char*, unsigned int);
    Fn fn = (Fn)zb_next_sym(&next, "inflateSetDictionary");
    return fn ? fn(strm, dict, dictLength) : -2;
}

int inflateGetDictionary(struct zb_zlib_stream32* strm, unsigned char* dict,
                         unsigned int* dictLength) {
    uint32_t* slot = zb_inflate_slot_of(strm);
    if (slot != NULL) {
        uint32_t handle = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        if (handle > 1u) {
            uint32_t args[4] = {
                (uint32_t)(uintptr_t)strm,
                handle,
                (uint32_t)(uintptr_t)dict,
                (uint32_t)(uintptr_t)dictLength,
            };
            uint32_t handled = 0u;
            uint32_t rc = zb_zlib_svc(ZB_ZLIB_OP_INFLATE_GET_DICT, (uint32_t)(uintptr_t)args,
                                      0u, 0u, &handled);
            if (handled != 0u) return (int)rc;
        }
        return -2;
    }
    static void* next = NULL;
    typedef int (*Fn)(struct zb_zlib_stream32*, unsigned char*, unsigned int*);
    Fn fn = (Fn)zb_next_sym(&next, "inflateGetDictionary");
    return fn ? fn(strm, dict, dictLength) : -2;
}

int inflateSync(struct zb_zlib_stream32* strm) {
    uint32_t* slot = zb_inflate_slot_of(strm);
    if (slot != NULL) {
        uint32_t handle = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        if (handle > 1u) {
            uint32_t handled = 0u;
            uint32_t rc = zb_zlib_svc(ZB_ZLIB_OP_INFLATE_SYNC, (uint32_t)(uintptr_t)strm,
                                      handle, 0u, &handled);
            if (handled != 0u) return (int)rc;
        }
        return -2;
    }
    static void* next = NULL;
    typedef int (*Fn)(struct zb_zlib_stream32*);
    Fn fn = (Fn)zb_next_sym(&next, "inflateSync");
    return fn ? fn(strm) : -2;
}

int inflateCopy(struct zb_zlib_stream32* dest, struct zb_zlib_stream32* source) {
    uint32_t* src_slot = zb_inflate_slot_of(source);
    if (src_slot != NULL) {
        if (dest == NULL) return -2;
        uint32_t src_handle = __atomic_load_n(src_slot, __ATOMIC_ACQUIRE);
        if (src_handle <= 1u) return -2;
        uint32_t* dst_slot = zb_alloc_inflate_slot();
        if (dst_slot == NULL) return -4; /* Z_MEM_ERROR */
        uint32_t dst_handle = 0u;
        uint32_t args[4] = {
            (uint32_t)(uintptr_t)dest,
            (uint32_t)(uintptr_t)source,
            src_handle,
            (uint32_t)(uintptr_t)&dst_handle,
        };
        uint32_t handled = 0u;
        uint32_t rc = zb_zlib_svc(ZB_ZLIB_OP_INFLATE_COPY, (uint32_t)(uintptr_t)args,
                                  0u, 0u, &handled);
        if (handled != 0u && (int)rc == 0 && dst_handle != 0u) {
            __atomic_store_n(dst_slot, dst_handle, __ATOMIC_RELEASE);
            dest->state = (uint32_t)(uintptr_t)dst_slot;
            return 0;
        }
        __atomic_store_n(dst_slot, 0u, __ATOMIC_RELEASE);
        return handled != 0u ? (int)rc : -2;
    }
    static void* next = NULL;
    typedef int (*Fn)(struct zb_zlib_stream32*, struct zb_zlib_stream32*);
    Fn fn = (Fn)zb_next_sym(&next, "inflateCopy");
    return fn ? fn(dest, source) : -2;
}

int inflatePrime(struct zb_zlib_stream32* strm, int bits, int value) {
    uint32_t* slot = zb_inflate_slot_of(strm);
    if (slot != NULL) {
        uint32_t handle = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        if (handle > 1u) {
            uint32_t args[3] = {handle, (uint32_t)bits, (uint32_t)value};
            uint32_t handled = 0u;
            uint32_t rc = zb_zlib_svc(ZB_ZLIB_OP_INFLATE_PRIME, (uint32_t)(uintptr_t)args,
                                      0u, 0u, &handled);
            if (handled != 0u) return (int)rc;
        }
        return -2;
    }
    static void* next = NULL;
    typedef int (*Fn)(struct zb_zlib_stream32*, int, int);
    Fn fn = (Fn)zb_next_sym(&next, "inflatePrime");
    return fn ? fn(strm, bits, value) : -2;
}

int inflatePending(struct zb_zlib_stream32* strm, unsigned int* pending, int* bits) {
    uint32_t* slot = zb_inflate_slot_of(strm);
    if (slot != NULL) {
        uint32_t handle = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        if (handle > 1u) {
            uint32_t handled = 0u;
            uint32_t rc = zb_zlib_svc(ZB_ZLIB_OP_INFLATE_PENDING, handle,
                                      (uint32_t)(uintptr_t)pending, (uint32_t)(uintptr_t)bits,
                                      &handled);
            if (handled != 0u) return (int)rc;
        }
        return -2;
    }
    static void* next = NULL;
    typedef int (*Fn)(struct zb_zlib_stream32*, unsigned int*, int*);
    Fn fn = (Fn)zb_next_sym(&next, "inflatePending");
    return fn ? fn(strm, pending, bits) : -2;
}

int inflateSyncPoint(struct zb_zlib_stream32* strm) {
    uint32_t* slot = zb_inflate_slot_of(strm);
    if (slot != NULL) {
        uint32_t handle = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        if (handle > 1u) {
            uint32_t handled = 0u;
            uint32_t rc = zb_zlib_svc(ZB_ZLIB_OP_INFLATE_SYNC_POINT, handle, 0u, 0u, &handled);
            if (handled != 0u) return (int)rc;
        }
        return -2;
    }
    static void* next = NULL;
    typedef int (*Fn)(struct zb_zlib_stream32*);
    Fn fn = (Fn)zb_next_sym(&next, "inflateSyncPoint");
    return fn ? fn(strm) : -2;
}

long inflateMark(struct zb_zlib_stream32* strm) {
    uint32_t* slot = zb_inflate_slot_of(strm);
    if (slot != NULL) {
        uint32_t handle = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        if (handle > 1u) {
            uint32_t handled = 0u;
            uint32_t rc = zb_zlib_svc(ZB_ZLIB_OP_INFLATE_MARK, handle, 0u, 0u, &handled);
            if (handled != 0u) return (long)(int32_t)rc;
        }
        return -65536L;
    }
    static void* next = NULL;
    typedef long (*Fn)(struct zb_zlib_stream32*);
    Fn fn = (Fn)zb_next_sym(&next, "inflateMark");
    return fn ? fn(strm) : -65536L;
}

unsigned long inflateCodesUsed(struct zb_zlib_stream32* strm) {
    uint32_t* slot = zb_inflate_slot_of(strm);
    if (slot != NULL) {
        uint32_t handle = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        if (handle > 1u) {
            uint32_t handled = 0u;
            uint32_t rc = zb_zlib_svc(ZB_ZLIB_OP_INFLATE_CODES_USED, handle, 0u, 0u, &handled);
            if (handled != 0u) return (unsigned long)rc;
        }
        return (unsigned long)-1;
    }
    static void* next = NULL;
    typedef unsigned long (*Fn)(struct zb_zlib_stream32*);
    Fn fn = (Fn)zb_next_sym(&next, "inflateCodesUsed");
    return fn ? fn(strm) : (unsigned long)-1;
}

int inflateGetHeader(struct zb_zlib_stream32* strm, struct zb_zlib_gz_header32* head) {
    uint32_t* slot = zb_inflate_slot_of(strm);
    if (slot != NULL) {
        uint32_t handle = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        if (handle > 1u) {
            uint32_t handled = 0u;
            uint32_t rc = zb_zlib_svc(ZB_ZLIB_OP_INFLATE_GET_HEADER, handle,
                                      (uint32_t)(uintptr_t)head, 0u, &handled);
            if (handled != 0u) return (int)rc;
        }
        return -2;
    }
    static void* next = NULL;
    typedef int (*Fn)(struct zb_zlib_stream32*, struct zb_zlib_gz_header32*);
    Fn fn = (Fn)zb_next_sym(&next, "inflateGetHeader");
    return fn ? fn(strm, head) : -2;
}

/* ------------------------------------------------------------------------------------------
 * 4. Fast-SVC native host bulk string operations (strlen, strnlen, memchr, strchr).
 *    Short inputs (<= 64 bytes) finish inline in ARM32 without trapping; longer tails drop
 *    into native AArch64 memchr via svc #0x5afe19 with page-safe boundary checks.
 * ------------------------------------------------------------------------------------------ */

__attribute__((target("arm")))
size_t strlen(const char* s) {
    for (size_t i = 0u; i < ZB_FAST_STR_THRESHOLD; ++i) {
        if (s[i] == '\0') return i;
    }
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)(s + ZB_FAST_STR_THRESHOLD);
    register uint32_t r3 __asm__("r3") = 0u;
    register uint32_t r12 __asm__("r12") = ZB_STR_OP_STRLEN;
    __asm__ volatile("svc #0x5afe19" : "+r"(r0), "+r"(r3) : "r"(r12) : "memory");
    if (r3 != 0u) return ZB_FAST_STR_THRESHOLD + (size_t)r0;
    const char* p = s + ZB_FAST_STR_THRESHOLD;
    while (*p != '\0') ++p;
    return (size_t)(p - s);
}

__attribute__((target("arm")))
size_t strnlen(const char* s, size_t maxlen) {
    const size_t prefix = maxlen < ZB_FAST_STR_THRESHOLD ? maxlen : ZB_FAST_STR_THRESHOLD;
    for (size_t i = 0u; i < prefix; ++i) {
        if (s[i] == '\0') return i;
    }
    if (maxlen <= ZB_FAST_STR_THRESHOLD) return maxlen;
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)(s + ZB_FAST_STR_THRESHOLD);
    register uint32_t r1 __asm__("r1") = (uint32_t)(maxlen - ZB_FAST_STR_THRESHOLD);
    register uint32_t r3 __asm__("r3") = 0u;
    register uint32_t r12 __asm__("r12") = ZB_STR_OP_STRNLEN;
    __asm__ volatile("svc #0x5afe19" : "+r"(r0), "+r"(r3) : "r"(r1), "r"(r12) : "memory");
    if (r3 != 0u) return ZB_FAST_STR_THRESHOLD + (size_t)r0;
    for (size_t i = ZB_FAST_STR_THRESHOLD; i < maxlen; ++i) {
        if (s[i] == '\0') return i;
    }
    return maxlen;
}

__attribute__((target("arm")))
void* memchr(const void* s, int c, size_t n) {
    const uint8_t* p = (const uint8_t*)s;
    const uint8_t ch = (uint8_t)c;
    const size_t prefix = n < ZB_FAST_STR_THRESHOLD ? n : ZB_FAST_STR_THRESHOLD;
    for (size_t i = 0u; i < prefix; ++i) {
        if (p[i] == ch) return (void*)(p + i);
    }
    if (n <= ZB_FAST_STR_THRESHOLD) return NULL;
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)(p + ZB_FAST_STR_THRESHOLD);
    register uint32_t r1 __asm__("r1") = (uint32_t)ch;
    register uint32_t r2 __asm__("r2") = (uint32_t)(n - ZB_FAST_STR_THRESHOLD);
    register uint32_t r3 __asm__("r3") = 0u;
    register uint32_t r12 __asm__("r12") = ZB_STR_OP_MEMCHR;
    __asm__ volatile("svc #0x5afe19" : "+r"(r0), "+r"(r3) : "r"(r1), "r"(r2), "r"(r12) : "memory");
    if (r3 != 0u) return (void*)(uintptr_t)r0;
    for (size_t i = ZB_FAST_STR_THRESHOLD; i < n; ++i) {
        if (p[i] == ch) return (void*)(p + i);
    }
    return NULL;
}

__attribute__((target("arm")))
char* strchr(const char* s, int c) {
    const uint8_t ch = (uint8_t)c;
    for (size_t i = 0u; i < ZB_FAST_STR_THRESHOLD; ++i) {
        const uint8_t b = (uint8_t)s[i];
        if (b == ch) return (char*)(s + i);
        if (b == 0u) return NULL;
    }
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)(s + ZB_FAST_STR_THRESHOLD);
    register uint32_t r1 __asm__("r1") = (uint32_t)ch;
    register uint32_t r3 __asm__("r3") = 0u;
    register uint32_t r12 __asm__("r12") = ZB_STR_OP_STRCHR;
    __asm__ volatile("svc #0x5afe19" : "+r"(r0), "+r"(r3) : "r"(r1), "r"(r12) : "memory");
    if (r3 != 0u) return (char*)(uintptr_t)r0;
    const char* p = s + ZB_FAST_STR_THRESHOLD;
    for (;;) {
        const uint8_t b = (uint8_t)*p;
        if (b == ch) return (char*)p;
        if (b == 0u) return NULL;
        ++p;
    }
}

__attribute__((target("arm")))
int strcmp(const char* s1, const char* s2) {
    if (s1 == s2) return 0;
    const uint8_t* a = (const uint8_t*)s1;
    const uint8_t* b = (const uint8_t*)s2;
    for (size_t i = 0u; i < ZB_FAST_STR2_THRESHOLD; ++i) {
        const uint8_t ca = a[i];
        const uint8_t cb = b[i];
        if (ca != cb || ca == 0u) return (int)ca - (int)cb;
    }
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)(a + ZB_FAST_STR2_THRESHOLD);
    register uint32_t r1 __asm__("r1") = (uint32_t)(uintptr_t)(b + ZB_FAST_STR2_THRESHOLD);
    register uint32_t r3 __asm__("r3") = 0u;
    register uint32_t r12 __asm__("r12") = ZB_STR_OP_STRCMP;
    __asm__ volatile("svc #0x5afe19" : "+r"(r0), "+r"(r3) : "r"(r1), "r"(r12) : "memory");
    if (r3 != 0u) return (int)r0;
    a += ZB_FAST_STR2_THRESHOLD;
    b += ZB_FAST_STR2_THRESHOLD;
    for (;;) {
        const uint8_t ca = *a++;
        const uint8_t cb = *b++;
        if (ca != cb || ca == 0u) return (int)ca - (int)cb;
    }
}

__attribute__((target("arm")))
int strncmp(const char* s1, const char* s2, size_t n) {
    if (n == 0u || s1 == s2) return 0;
    const uint8_t* a = (const uint8_t*)s1;
    const uint8_t* b = (const uint8_t*)s2;
    const size_t prefix = n < ZB_FAST_STR2_THRESHOLD ? n : ZB_FAST_STR2_THRESHOLD;
    for (size_t i = 0u; i < prefix; ++i) {
        const uint8_t ca = a[i];
        const uint8_t cb = b[i];
        if (ca != cb || ca == 0u) return (int)ca - (int)cb;
    }
    if (n <= ZB_FAST_STR2_THRESHOLD) return 0;
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)(a + ZB_FAST_STR2_THRESHOLD);
    register uint32_t r1 __asm__("r1") = (uint32_t)(uintptr_t)(b + ZB_FAST_STR2_THRESHOLD);
    register uint32_t r2 __asm__("r2") = (uint32_t)(n - ZB_FAST_STR2_THRESHOLD);
    register uint32_t r3 __asm__("r3") = 0u;
    register uint32_t r12 __asm__("r12") = ZB_STR_OP_STRNCMP;
    __asm__ volatile("svc #0x5afe19" : "+r"(r0), "+r"(r3) : "r"(r1), "r"(r2), "r"(r12) : "memory");
    if (r3 != 0u) return (int)r0;
    for (size_t i = ZB_FAST_STR2_THRESHOLD; i < n; ++i) {
        const uint8_t ca = a[i];
        const uint8_t cb = b[i];
        if (ca != cb || ca == 0u) return (int)ca - (int)cb;
    }
    return 0;
}

__attribute__((target("arm")))
char* strcpy(char* dst, const char* src) {
    if (dst == src) return dst;
    for (size_t i = 0u; i < ZB_FAST_STR2_THRESHOLD; ++i) {
        const char c = src[i];
        dst[i] = c;
        if (c == '\0') return dst;
    }
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)(dst + ZB_FAST_STR2_THRESHOLD);
    register uint32_t r1 __asm__("r1") = (uint32_t)(uintptr_t)(src + ZB_FAST_STR2_THRESHOLD);
    register uint32_t r3 __asm__("r3") = 0u;
    register uint32_t r12 __asm__("r12") = ZB_STR_OP_STRCPY;
    __asm__ volatile("svc #0x5afe19" : "+r"(r3) : "r"(r0), "r"(r1), "r"(r12) : "memory");
    if (r3 != 0u) return dst;
    char* d = dst + ZB_FAST_STR2_THRESHOLD;
    const char* s = src + ZB_FAST_STR2_THRESHOLD;
    for (;;) {
        const char c = *s++;
        *d++ = c;
        if (c == '\0') return dst;
    }
}

__attribute__((target("arm")))
void* memrchr(const void* s, int c, size_t n) {
    const uint8_t* const base = (const uint8_t*)s;
    const uint8_t* p = base + n;
    const uint8_t ch = (uint8_t)c;
    while (p > base && (((uintptr_t)p & 3u) != 0u)) {
        --p;
        if (*p == ch) return (void*)p;
    }
    if ((size_t)(p - base) >= 4u) {
        const uint32_t mask = (uint32_t)ch * 0x01010101u;
        while ((size_t)(p - base) >= 4u) {
            p -= 4u;
            const uint32_t w = *(const uint32_t*)p;
            const uint32_t x = w ^ mask;
            if (((x - 0x01010101u) & ~x & 0x80808080u) != 0u) {
                if (p[3] == ch) return (void*)(p + 3);
                if (p[2] == ch) return (void*)(p + 2);
                if (p[1] == ch) return (void*)(p + 1);
                if (p[0] == ch) return (void*)(p + 0);
            }
        }
    }
    while (p > base) {
        --p;
        if (*p == ch) return (void*)p;
    }
    return NULL;
}

__attribute__((target("arm")))
char* strrchr(const char* s, int c) {
    const uint8_t ch = (uint8_t)c;
    if (ch == 0u) return (char*)(s + strlen(s));
    const char* last = NULL;
    for (size_t i = 0u; i < ZB_FAST_STR_THRESHOLD; ++i) {
        const uint8_t b = (uint8_t)s[i];
        if (b == ch) last = s + i;
        if (b == 0u) return (char*)last;
    }
    const char* const tail = s + ZB_FAST_STR_THRESHOLD;
    const size_t tail_len = strlen(tail);
    if (tail_len != 0u) {
        void* hit = memrchr(tail, (int)ch, tail_len);
        if (hit != NULL) return (char*)hit;
    }
    return (char*)last;
}

__attribute__((target("arm")))
char* strncpy(char* dst, const char* src, size_t n) {
    if (n == 0u) return dst;
    if (n <= ZB_FAST_STR2_THRESHOLD) {
        size_t i = 0u;
        for (; i < n; ++i) {
            const char c = src[i];
            dst[i] = c;
            if (c == '\0') {
                ++i;
                break;
            }
        }
        for (; i < n; ++i) dst[i] = '\0';
        return dst;
    }
    const size_t len = strnlen(src, n);
    if (len != 0u) (void)memcpy(dst, src, len);
    if (len < n) (void)memset(dst + len, 0, n - len);
    return dst;
}

/* ------------------------------------------------------------------------------------------
 * 5. Fast-SVC native host transcendental math (host ARM64 libm).
 *    Android armeabi-v7a uses the softfp ABI (float in r0/r1, double in r0:r1/r2:r3). Each
 *    entry is a 5-instruction naked ARM thunk (zero stack frame, zero register saves, zero
 *    VFP shuffles): when the host handles the op it sets r12 = 1 and returns the result in
 *    r0 / r0:r1; when declined (e.g. ZB_DISABLE_FAST_MATH=1 or invalid sincos pointer) the
 *    host leaves r0-r3 intact and sets r12 = 0 so the thunk tail-branches to RTLD_NEXT.
 * ------------------------------------------------------------------------------------------ */

#define ZB_DEFINE_MATH_F32_1(name, op_code)                                      \
    static __attribute__((noinline, cold, used)) float zb_fb_##name(float x) {   \
        static void* next = NULL;                                                \
        typedef float (*Fn)(float);                                              \
        Fn fn = (Fn)zb_next_math_sym(&next, #name);                              \
        return fn ? fn(x) : 0.0f;                                                \
    }                                                                            \
    __attribute__((naked, target("arm"))) float name(                            \
        float x __attribute__((unused))) {                                       \
        __asm__ volatile(                                                        \
            "mov r12, %0\n\t"                                                    \
            "svc #0x5afe17\n\t"                                                  \
            "cmp r12, #0\n\t"                                                    \
            "bxne lr\n\t"                                                        \
            "b zb_fb_" #name "\n\t"                                              \
            :                                                                    \
            : "I"(op_code));                                                     \
    }

#define ZB_DEFINE_MATH_F32_2(name, op_code)                                      \
    static __attribute__((noinline, cold, used)) float zb_fb_##name(float a,     \
                                                                    float b) {   \
        static void* next = NULL;                                                \
        typedef float (*Fn)(float, float);                                       \
        Fn fn = (Fn)zb_next_math_sym(&next, #name);                              \
        return fn ? fn(a, b) : 0.0f;                                             \
    }                                                                            \
    __attribute__((naked, target("arm"))) float name(                            \
        float a __attribute__((unused)), float b __attribute__((unused))) {      \
        __asm__ volatile(                                                        \
            "mov r12, %0\n\t"                                                    \
            "svc #0x5afe17\n\t"                                                  \
            "cmp r12, #0\n\t"                                                    \
            "bxne lr\n\t"                                                        \
            "b zb_fb_" #name "\n\t"                                              \
            :                                                                    \
            : "I"(op_code));                                                     \
    }

#define ZB_DEFINE_MATH_F64_1(name, op_code)                                      \
    static __attribute__((noinline, cold, used)) double zb_fb_##name(double x) { \
        static void* next = NULL;                                                \
        typedef double (*Fn)(double);                                            \
        Fn fn = (Fn)zb_next_math_sym(&next, #name);                              \
        return fn ? fn(x) : 0.0;                                                 \
    }                                                                            \
    __attribute__((naked, target("arm"))) double name(                           \
        double x __attribute__((unused))) {                                      \
        __asm__ volatile(                                                        \
            "mov r12, %0\n\t"                                                    \
            "svc #0x5afe18\n\t"                                                  \
            "cmp r12, #0\n\t"                                                    \
            "bxne lr\n\t"                                                        \
            "b zb_fb_" #name "\n\t"                                              \
            :                                                                    \
            : "I"(op_code));                                                     \
    }

#define ZB_DEFINE_MATH_F64_2(name, op_code)                                      \
    static __attribute__((noinline, cold, used)) double zb_fb_##name(double a,   \
                                                                     double b) { \
        static void* next = NULL;                                                \
        typedef double (*Fn)(double, double);                                    \
        Fn fn = (Fn)zb_next_math_sym(&next, #name);                              \
        return fn ? fn(a, b) : 0.0;                                              \
    }                                                                            \
    __attribute__((naked, target("arm"))) double name(                           \
        double a __attribute__((unused)), double b __attribute__((unused))) {    \
        __asm__ volatile(                                                        \
            "mov r12, %0\n\t"                                                    \
            "svc #0x5afe18\n\t"                                                  \
            "cmp r12, #0\n\t"                                                    \
            "bxne lr\n\t"                                                        \
            "b zb_fb_" #name "\n\t"                                              \
            :                                                                    \
            : "I"(op_code));                                                     \
    }

ZB_DEFINE_MATH_F32_1(sinf, ZB_MATH_F32_SINF)
ZB_DEFINE_MATH_F32_1(cosf, ZB_MATH_F32_COSF)
ZB_DEFINE_MATH_F32_1(tanf, ZB_MATH_F32_TANF)
ZB_DEFINE_MATH_F32_1(asinf, ZB_MATH_F32_ASINF)
ZB_DEFINE_MATH_F32_1(acosf, ZB_MATH_F32_ACOSF)
ZB_DEFINE_MATH_F32_1(atanf, ZB_MATH_F32_ATANF)
ZB_DEFINE_MATH_F32_1(expf, ZB_MATH_F32_EXPF)
ZB_DEFINE_MATH_F32_1(exp2f, ZB_MATH_F32_EXP2F)
ZB_DEFINE_MATH_F32_1(expm1f, ZB_MATH_F32_EXPM1F)
ZB_DEFINE_MATH_F32_1(logf, ZB_MATH_F32_LOGF)
ZB_DEFINE_MATH_F32_1(log2f, ZB_MATH_F32_LOG2F)
ZB_DEFINE_MATH_F32_1(log10f, ZB_MATH_F32_LOG10F)
ZB_DEFINE_MATH_F32_1(log1pf, ZB_MATH_F32_LOG1PF)
ZB_DEFINE_MATH_F32_1(sinhf, ZB_MATH_F32_SINHF)
ZB_DEFINE_MATH_F32_1(coshf, ZB_MATH_F32_COSHF)
ZB_DEFINE_MATH_F32_1(tanhf, ZB_MATH_F32_TANHF)
ZB_DEFINE_MATH_F32_1(cbrtf, ZB_MATH_F32_CBRTF)
ZB_DEFINE_MATH_F32_2(atan2f, ZB_MATH_F32_ATAN2F)
ZB_DEFINE_MATH_F32_2(powf, ZB_MATH_F32_POWF)
ZB_DEFINE_MATH_F32_2(fmodf, ZB_MATH_F32_FMODF)
ZB_DEFINE_MATH_F32_2(hypotf, ZB_MATH_F32_HYPOTF)

static __attribute__((noinline, cold, used)) void zb_fb_sincosf(float x, float* sinp, float* cosp) {
    static void* next = NULL;
    typedef void (*Fn)(float, float*, float*);
    Fn fn = (Fn)zb_next_math_sym(&next, "sincosf");
    if (fn) fn(x, sinp, cosp);
}

__attribute__((naked, target("arm"))) void sincosf(float x __attribute__((unused)),
                                                   float* sinp __attribute__((unused)),
                                                   float* cosp __attribute__((unused))) {
    __asm__ volatile(
        "mov r12, %0\n\t"
        "svc #0x5afe17\n\t"
        "cmp r12, #0\n\t"
        "bxne lr\n\t"
        "b zb_fb_sincosf\n\t"
        :
        : "I"(ZB_MATH_F32_SINCOSF));
}

ZB_DEFINE_MATH_F64_1(sin, ZB_MATH_F64_SIN)
ZB_DEFINE_MATH_F64_1(cos, ZB_MATH_F64_COS)
ZB_DEFINE_MATH_F64_1(tan, ZB_MATH_F64_TAN)
ZB_DEFINE_MATH_F64_1(asin, ZB_MATH_F64_ASIN)
ZB_DEFINE_MATH_F64_1(acos, ZB_MATH_F64_ACOS)
ZB_DEFINE_MATH_F64_1(atan, ZB_MATH_F64_ATAN)
ZB_DEFINE_MATH_F64_1(exp, ZB_MATH_F64_EXP)
ZB_DEFINE_MATH_F64_1(exp2, ZB_MATH_F64_EXP2)
ZB_DEFINE_MATH_F64_1(expm1, ZB_MATH_F64_EXPM1)
ZB_DEFINE_MATH_F64_1(log, ZB_MATH_F64_LOG)
ZB_DEFINE_MATH_F64_1(log2, ZB_MATH_F64_LOG2)
ZB_DEFINE_MATH_F64_1(log10, ZB_MATH_F64_LOG10)
ZB_DEFINE_MATH_F64_1(log1p, ZB_MATH_F64_LOG1P)
ZB_DEFINE_MATH_F64_1(sinh, ZB_MATH_F64_SINH)
ZB_DEFINE_MATH_F64_1(cosh, ZB_MATH_F64_COSH)
ZB_DEFINE_MATH_F64_1(tanh, ZB_MATH_F64_TANH)
ZB_DEFINE_MATH_F64_1(cbrt, ZB_MATH_F64_CBRT)
ZB_DEFINE_MATH_F64_2(atan2, ZB_MATH_F64_ATAN2)
ZB_DEFINE_MATH_F64_2(pow, ZB_MATH_F64_POW)
ZB_DEFINE_MATH_F64_2(fmod, ZB_MATH_F64_FMOD)
ZB_DEFINE_MATH_F64_2(hypot, ZB_MATH_F64_HYPOT)

static __attribute__((noinline, cold, used)) void zb_fb_sincos(double x, double* sinp,
                                                               double* cosp) {
    static void* next = NULL;
    typedef void (*Fn)(double, double*, double*);
    Fn fn = (Fn)zb_next_math_sym(&next, "sincos");
    if (fn) fn(x, sinp, cosp);
}

__attribute__((naked, target("arm"))) void sincos(double x __attribute__((unused)),
                                                  double* sinp __attribute__((unused)),
                                                  double* cosp __attribute__((unused))) {
    __asm__ volatile(
        "mov r12, %0\n\t"
        "svc #0x5afe18\n\t"
        "cmp r12, #0\n\t"
        "bxne lr\n\t"
        "b zb_fb_sincos\n\t"
        :
        : "I"(ZB_MATH_F64_SINCOS));
}

/* ------------------------------------------------------------------------------------------
 * 6. Zero-SVC ARMv8-A32 single-instruction math wrappers.
 *    Dynarmic runs guests with ArchVersion::v8 and lowers ARMv8-A32 VRINT* / VSQRT directly
 *    to single native AArch64 instructions (frint* / fsqrt) with zero SVC/JIT-exit overhead.
 *    fabsf / fabs clear the IEEE-754 sign bit directly in GPRs (zero VFP transfer).
 *    Android armeabi-v7a uses softfp AAPCS32: float in r0 -> r0, double in r0:r1 -> r0:r1
 *    (little-endian: r0 = low 32 bits, r1 = high 32 bits).
 * ------------------------------------------------------------------------------------------ */

#define ZB_DEFINE_ARMV8_MATH_F32(name, insn)                                      \
    __attribute__((naked, target("arm"))) float name(                             \
        float x __attribute__((unused))) {                                        \
        __asm__ volatile(                                                         \
            ".arch armv8-a\n\t"                                                   \
            ".fpu fp-armv8\n\t"                                                   \
            "vmov s0, r0\n\t"                                                     \
            insn " s0, s0\n\t"                                                    \
            "vmov r0, s0\n\t"                                                     \
            "bx lr\n\t");                                                         \
    }

#define ZB_DEFINE_ARMV8_MATH_F64(name, insn)                                      \
    __attribute__((naked, target("arm"))) double name(                            \
        double x __attribute__((unused))) {                                       \
        __asm__ volatile(                                                         \
            ".arch armv8-a\n\t"                                                   \
            ".fpu fp-armv8\n\t"                                                   \
            "vmov d0, r0, r1\n\t"                                                 \
            insn " d0, d0\n\t"                                                    \
            "vmov r0, r1, d0\n\t"                                                 \
            "bx lr\n\t");                                                         \
    }

__attribute__((naked, target("arm"))) float fabsf(float x __attribute__((unused))) {
    __asm__ volatile(
        "bic r0, r0, #0x80000000\n\t"
        "bx lr\n\t");
}

__attribute__((naked, target("arm"))) double fabs(double x __attribute__((unused))) {
    __asm__ volatile(
        "bic r1, r1, #0x80000000\n\t"
        "bx lr\n\t");
}

ZB_DEFINE_ARMV8_MATH_F32(floorf, "vrintm.f32")
ZB_DEFINE_ARMV8_MATH_F32(ceilf, "vrintp.f32")
ZB_DEFINE_ARMV8_MATH_F32(truncf, "vrintz.f32")
ZB_DEFINE_ARMV8_MATH_F32(roundf, "vrinta.f32")
ZB_DEFINE_ARMV8_MATH_F32(rintf, "vrintx.f32")
ZB_DEFINE_ARMV8_MATH_F32(nearbyintf, "vrintr.f32")
ZB_DEFINE_ARMV8_MATH_F32(sqrtf, "vsqrt.f32")

ZB_DEFINE_ARMV8_MATH_F64(floor, "vrintm.f64")
ZB_DEFINE_ARMV8_MATH_F64(ceil, "vrintp.f64")
ZB_DEFINE_ARMV8_MATH_F64(trunc, "vrintz.f64")
ZB_DEFINE_ARMV8_MATH_F64(round, "vrinta.f64")
ZB_DEFINE_ARMV8_MATH_F64(rint, "vrintx.f64")
ZB_DEFINE_ARMV8_MATH_F64(nearbyint, "vrintr.f64")
ZB_DEFINE_ARMV8_MATH_F64(sqrt, "vsqrt.f64")
