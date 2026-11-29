#include "host_math.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "zb/guest_memory.h"
#include "zb/guest_thread.h"
#include "zb/library_protocol.h"

namespace zb {

namespace {

bool fast_math_disabled() {
    static const bool disabled = [] {
        const char* v = std::getenv("ZB_DISABLE_FAST_MATH");
        return v != nullptr && v[0] != '\0' && std::strcmp(v, "0") != 0;
    }();
    return disabled;
}

struct MathFpcrGuard {
#if defined(__aarch64__)
    // Dynarmic loads (upper_location_descriptor & 0xFFFF0000) == (guest_fpscr & 0x07F70000)
    // into host FPCR on JIT entry (AHP, DN, FZ, RMode, Stride, Len). When those mode bits are
    // zero inside an in-JIT fast SVC, host FPCR is already standard IEEE round-to-nearest (0),
    // so skip serializing `mrs`/`msr fpcr` completely.
    static constexpr std::uint32_t kGuestFpcrModeMask = 0x07F70000u;
    std::uint64_t saved = 0;
    bool changed = false;
    explicit MathFpcrGuard(const GuestThread& thread) {
        if (__builtin_expect((thread.fpscr() & kGuestFpcrModeMask) != 0u || !thread.in_fast_svc(), 0)) {
            asm volatile("mrs %0, fpcr" : "=r"(saved));
            if (__builtin_expect(saved != 0, 0)) {
                asm volatile("msr fpcr, xzr" ::: "memory");
                changed = true;
            }
        }
    }
    ~MathFpcrGuard() {
        if (__builtin_expect(changed, 0)) {
            asm volatile("msr fpcr, %0" :: "r"(saved) : "memory");
        }
    }
#else
    explicit MathFpcrGuard(const GuestThread&) {}
#endif
};

inline float u32_to_f32(std::uint32_t u) {
    float f = 0.0f;
    std::memcpy(&f, &u, sizeof f);
    return f;
}

inline std::uint32_t f32_to_u32(float f) {
    std::uint32_t u = 0;
    std::memcpy(&u, &f, sizeof u);
    return u;
}

inline double u32_pair_to_f64(std::uint32_t lo, std::uint32_t hi) {
    const std::uint64_t bits = static_cast<std::uint64_t>(lo) | (static_cast<std::uint64_t>(hi) << 32);
    double d = 0.0;
    std::memcpy(&d, &bits, sizeof d);
    return d;
}

inline void f64_to_u32_pair(double d, std::uint32_t& lo, std::uint32_t& hi) {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &d, sizeof bits);
    lo = static_cast<std::uint32_t>(bits);
    hi = static_cast<std::uint32_t>(bits >> 32);
}

}  // namespace

bool handle_fast_math_op(GuestMemory& mem, std::uint32_t index, GuestThread& thread) {
    auto& regs = thread.regs();
    if (__builtin_expect(fast_math_disabled(), 0)) {
        regs[12] = 0u;
        return true;
    }

    const std::uint32_t op = regs[12];
    MathFpcrGuard fpcr_guard(thread);

    if (index == ZB_FAST_MATH_F32_INDEX) {
        const float x = u32_to_f32(regs[0]);
        float r = 0.0f;
        switch (op) {
        case ZB_MATH_F32_SINF:   r = std::sinf(x); break;
        case ZB_MATH_F32_COSF:   r = std::cosf(x); break;
        case ZB_MATH_F32_TANF:   r = std::tanf(x); break;
        case ZB_MATH_F32_ASINF:  r = std::asinf(x); break;
        case ZB_MATH_F32_ACOSF:  r = std::acosf(x); break;
        case ZB_MATH_F32_ATANF:  r = std::atanf(x); break;
        case ZB_MATH_F32_EXPF:   r = std::expf(x); break;
        case ZB_MATH_F32_EXP2F:  r = std::exp2f(x); break;
        case ZB_MATH_F32_EXPM1F: r = std::expm1f(x); break;
        case ZB_MATH_F32_LOGF:   r = std::logf(x); break;
        case ZB_MATH_F32_LOG2F:  r = std::log2f(x); break;
        case ZB_MATH_F32_LOG10F: r = std::log10f(x); break;
        case ZB_MATH_F32_LOG1PF: r = std::log1pf(x); break;
        case ZB_MATH_F32_SINHF:  r = std::sinhf(x); break;
        case ZB_MATH_F32_COSHF:  r = std::coshf(x); break;
        case ZB_MATH_F32_TANHF:  r = std::tanhf(x); break;
        case ZB_MATH_F32_CBRTF:  r = std::cbrtf(x); break;
        case ZB_MATH_F32_ATAN2F: r = std::atan2f(x, u32_to_f32(regs[1])); break;
        case ZB_MATH_F32_POWF:   r = std::powf(x, u32_to_f32(regs[1])); break;
        case ZB_MATH_F32_FMODF:  r = std::fmodf(x, u32_to_f32(regs[1])); break;
        case ZB_MATH_F32_HYPOTF: r = std::hypotf(x, u32_to_f32(regs[1])); break;
        case ZB_MATH_F32_SINCOSF: {
            std::uint8_t* const sinp = mem.host_ptr(regs[1], sizeof(float), kPageWrite);
            std::uint8_t* const cosp = mem.host_ptr(regs[2], sizeof(float), kPageWrite);
            if (__builtin_expect(sinp == nullptr || cosp == nullptr, 0)) {
                regs[12] = 0u;
                return true;
            }
            const float sv = std::sinf(x);
            const float cv = std::cosf(x);
            std::memcpy(sinp, &sv, sizeof sv);
            std::memcpy(cosp, &cv, sizeof cv);
            regs[12] = 1u;
            return true;
        }
        default:
            regs[12] = 0u;
            return true;
        }
        regs[0] = f32_to_u32(r);
        regs[12] = 1u;
        return true;
    }

    if (index == ZB_FAST_MATH_F64_INDEX) {
        const double x = u32_pair_to_f64(regs[0], regs[1]);
        double r = 0.0;
        switch (op) {
        case ZB_MATH_F64_SIN:   r = std::sin(x); break;
        case ZB_MATH_F64_COS:   r = std::cos(x); break;
        case ZB_MATH_F64_TAN:   r = std::tan(x); break;
        case ZB_MATH_F64_ASIN:  r = std::asin(x); break;
        case ZB_MATH_F64_ACOS:  r = std::acos(x); break;
        case ZB_MATH_F64_ATAN:  r = std::atan(x); break;
        case ZB_MATH_F64_EXP:   r = std::exp(x); break;
        case ZB_MATH_F64_EXP2:  r = std::exp2(x); break;
        case ZB_MATH_F64_EXPM1: r = std::expm1(x); break;
        case ZB_MATH_F64_LOG:   r = std::log(x); break;
        case ZB_MATH_F64_LOG2:  r = std::log2(x); break;
        case ZB_MATH_F64_LOG10: r = std::log10(x); break;
        case ZB_MATH_F64_LOG1P: r = std::log1p(x); break;
        case ZB_MATH_F64_SINH:  r = std::sinh(x); break;
        case ZB_MATH_F64_COSH:  r = std::cosh(x); break;
        case ZB_MATH_F64_TANH:  r = std::tanh(x); break;
        case ZB_MATH_F64_CBRT:  r = std::cbrt(x); break;
        case ZB_MATH_F64_ATAN2: r = std::atan2(x, u32_pair_to_f64(regs[2], regs[3])); break;
        case ZB_MATH_F64_POW:   r = std::pow(x, u32_pair_to_f64(regs[2], regs[3])); break;
        case ZB_MATH_F64_FMOD:  r = std::fmod(x, u32_pair_to_f64(regs[2], regs[3])); break;
        case ZB_MATH_F64_HYPOT: r = std::hypot(x, u32_pair_to_f64(regs[2], regs[3])); break;
        case ZB_MATH_F64_SINCOS: {
            std::uint8_t* const sinp = mem.host_ptr(regs[2], sizeof(double), kPageWrite);
            std::uint8_t* const cosp = mem.host_ptr(regs[3], sizeof(double), kPageWrite);
            if (__builtin_expect(sinp == nullptr || cosp == nullptr, 0)) {
                regs[12] = 0u;
                return true;
            }
            const double sv = std::sin(x);
            const double cv = std::cos(x);
            std::memcpy(sinp, &sv, sizeof sv);
            std::memcpy(cosp, &cv, sizeof cv);
            regs[12] = 1u;
            return true;
        }
        default:
            regs[12] = 0u;
            return true;
        }
        f64_to_u32_pair(r, regs[0], regs[1]);
        regs[12] = 1u;
        return true;
    }

    return false;
}

bool handle_fast_str_op(GuestMemory& mem, GuestThread& thread) {
    auto& regs = thread.regs();
    const std::uint32_t op = regs[12];
    const std::uint8_t* const base = mem.base();

    switch (op) {
    case ZB_STR_OP_STRLEN: {
        const std::uint32_t start = regs[0];
        if (__builtin_expect(start == 0, 0)) {
            regs[3] = 0u;
            return true;
        }
        std::uint64_t cur = start;
        while (cur < kGuestSpaceSize) {
            if (!mem.accessible(static_cast<std::uint32_t>(cur), 1, kPageRead)) {
                regs[3] = 0u;
                return true;
            }
            const std::uint64_t page_end = (cur & ~static_cast<std::uint64_t>(kPageMask)) + kPageSize;
            const std::size_t chunk = static_cast<std::size_t>(page_end - cur);
            const void* found = std::memchr(base + cur, 0, chunk);
            if (found != nullptr) {
                const std::uint64_t off = static_cast<const std::uint8_t*>(found) - (base + start);
                regs[0] = static_cast<std::uint32_t>(off);
                regs[3] = 1u;
                return true;
            }
            cur = page_end;
        }
        regs[3] = 0u;
        return true;
    }

    case ZB_STR_OP_STRNLEN: {
        const std::uint32_t start = regs[0];
        const std::uint32_t maxlen = regs[1];
        if (maxlen == 0) {
            regs[0] = 0u;
            regs[3] = 1u;
            return true;
        }
        if (__builtin_expect(start == 0, 0)) {
            regs[3] = 0u;
            return true;
        }
        std::uint64_t cur = start;
        std::uint64_t rem = maxlen;
        while (rem > 0 && cur < kGuestSpaceSize) {
            if (!mem.accessible(static_cast<std::uint32_t>(cur), 1, kPageRead)) {
                regs[3] = 0u;
                return true;
            }
            const std::uint64_t page_end = (cur & ~static_cast<std::uint64_t>(kPageMask)) + kPageSize;
            const std::size_t chunk = static_cast<std::size_t>(std::min<std::uint64_t>(rem, page_end - cur));
            const void* found = std::memchr(base + cur, 0, chunk);
            if (found != nullptr) {
                const std::uint64_t off = static_cast<const std::uint8_t*>(found) - (base + start);
                regs[0] = static_cast<std::uint32_t>(off);
                regs[3] = 1u;
                return true;
            }
            cur += chunk;
            rem -= chunk;
        }
        if (rem == 0) {
            regs[0] = maxlen;
            regs[3] = 1u;
            return true;
        }
        regs[3] = 0u;
        return true;
    }

    case ZB_STR_OP_MEMCHR: {
        const std::uint32_t start = regs[0];
        const int target = static_cast<int>(regs[1] & 0xFFu);
        const std::uint32_t len = regs[2];
        if (len == 0) {
            regs[0] = 0u;
            regs[3] = 1u;
            return true;
        }
        if (__builtin_expect(start == 0, 0)) {
            regs[3] = 0u;
            return true;
        }
        std::uint64_t cur = start;
        std::uint64_t rem = len;
        while (rem > 0 && cur < kGuestSpaceSize) {
            if (!mem.accessible(static_cast<std::uint32_t>(cur), 1, kPageRead)) {
                regs[3] = 0u;
                return true;
            }
            const std::uint64_t page_end = (cur & ~static_cast<std::uint64_t>(kPageMask)) + kPageSize;
            const std::size_t chunk = static_cast<std::size_t>(std::min<std::uint64_t>(rem, page_end - cur));
            const void* found = std::memchr(base + cur, target, chunk);
            if (found != nullptr) {
                regs[0] = static_cast<std::uint32_t>(static_cast<const std::uint8_t*>(found) - base);
                regs[3] = 1u;
                return true;
            }
            cur += chunk;
            rem -= chunk;
        }
        if (rem == 0) {
            regs[0] = 0u;
            regs[3] = 1u;
            return true;
        }
        regs[3] = 0u;
        return true;
    }

    case ZB_STR_OP_STRCHR: {
        const std::uint32_t start = regs[0];
        const int target = static_cast<int>(regs[1] & 0xFFu);
        if (__builtin_expect(start == 0, 0)) {
            regs[3] = 0u;
            return true;
        }
        std::uint64_t cur = start;
        while (cur < kGuestSpaceSize) {
            if (!mem.accessible(static_cast<std::uint32_t>(cur), 1, kPageRead)) {
                regs[3] = 0u;
                return true;
            }
            const std::uint64_t page_end = (cur & ~static_cast<std::uint64_t>(kPageMask)) + kPageSize;
            const std::size_t chunk = static_cast<std::size_t>(page_end - cur);
            const std::uint8_t* const p = base + cur;
            const void* nul = std::memchr(p, 0, chunk);
            if (target == 0) {
                if (nul != nullptr) {
                    regs[0] = static_cast<std::uint32_t>(static_cast<const std::uint8_t*>(nul) - base);
                    regs[3] = 1u;
                    return true;
                }
            } else {
                const std::size_t scan_len =
                    nul != nullptr ? static_cast<std::size_t>(static_cast<const std::uint8_t*>(nul) - p) : chunk;
                const void* hit = scan_len != 0 ? std::memchr(p, target, scan_len) : nullptr;
                if (hit != nullptr) {
                    regs[0] = static_cast<std::uint32_t>(static_cast<const std::uint8_t*>(hit) - base);
                    regs[3] = 1u;
                    return true;
                }
                if (nul != nullptr) {
                    regs[0] = 0u;
                    regs[3] = 1u;
                    return true;
                }
            }
            cur = page_end;
        }
        regs[3] = 0u;
        return true;
    }

    case ZB_STR_OP_STRCMP: {
        const std::uint32_t s1 = regs[0];
        const std::uint32_t s2 = regs[1];
        if (s1 == s2) {
            regs[0] = 0u;
            regs[3] = 1u;
            return true;
        }
        if (__builtin_expect(s1 == 0 || s2 == 0, 0)) {
            regs[3] = 0u;
            return true;
        }
        std::uint64_t cur1 = s1;
        std::uint64_t cur2 = s2;
        while (cur1 < kGuestSpaceSize && cur2 < kGuestSpaceSize) {
            if (!mem.accessible(static_cast<std::uint32_t>(cur1), 1, kPageRead) ||
                !mem.accessible(static_cast<std::uint32_t>(cur2), 1, kPageRead)) {
                regs[3] = 0u;
                return true;
            }
            const std::uint64_t end1 = (cur1 & ~static_cast<std::uint64_t>(kPageMask)) + kPageSize;
            const std::uint64_t end2 = (cur2 & ~static_cast<std::uint64_t>(kPageMask)) + kPageSize;
            const std::size_t chunk = static_cast<std::size_t>(std::min(end1 - cur1, end2 - cur2));
            const std::uint8_t* const p1 = base + cur1;
            const std::uint8_t* const p2 = base + cur2;
            const void* const nul1 = std::memchr(p1, 0, chunk);
            const std::size_t cmp_len =
                nul1 != nullptr ? static_cast<std::size_t>(static_cast<const std::uint8_t*>(nul1) - p1) + 1u
                                : chunk;
            const int cmp = std::memcmp(p1, p2, cmp_len);
            if (cmp != 0 || nul1 != nullptr) {
                regs[0] = static_cast<std::uint32_t>(cmp);
                regs[3] = 1u;
                return true;
            }
            cur1 += chunk;
            cur2 += chunk;
        }
        regs[3] = 0u;
        return true;
    }

    case ZB_STR_OP_STRNCMP: {
        const std::uint32_t s1 = regs[0];
        const std::uint32_t s2 = regs[1];
        const std::uint32_t maxlen = regs[2];
        if (maxlen == 0 || s1 == s2) {
            regs[0] = 0u;
            regs[3] = 1u;
            return true;
        }
        if (__builtin_expect(s1 == 0 || s2 == 0, 0)) {
            regs[3] = 0u;
            return true;
        }
        std::uint64_t cur1 = s1;
        std::uint64_t cur2 = s2;
        std::uint64_t rem = maxlen;
        while (rem > 0 && cur1 < kGuestSpaceSize && cur2 < kGuestSpaceSize) {
            if (!mem.accessible(static_cast<std::uint32_t>(cur1), 1, kPageRead) ||
                !mem.accessible(static_cast<std::uint32_t>(cur2), 1, kPageRead)) {
                regs[3] = 0u;
                return true;
            }
            const std::uint64_t end1 = (cur1 & ~static_cast<std::uint64_t>(kPageMask)) + kPageSize;
            const std::uint64_t end2 = (cur2 & ~static_cast<std::uint64_t>(kPageMask)) + kPageSize;
            const std::size_t chunk =
                static_cast<std::size_t>(std::min<std::uint64_t>(rem, std::min(end1 - cur1, end2 - cur2)));
            const std::uint8_t* const p1 = base + cur1;
            const std::uint8_t* const p2 = base + cur2;
            const void* const nul1 = std::memchr(p1, 0, chunk);
            const std::size_t cmp_len =
                nul1 != nullptr ? static_cast<std::size_t>(static_cast<const std::uint8_t*>(nul1) - p1) + 1u
                                : chunk;
            const int cmp = std::memcmp(p1, p2, cmp_len);
            if (cmp != 0 || nul1 != nullptr) {
                regs[0] = static_cast<std::uint32_t>(cmp);
                regs[3] = 1u;
                return true;
            }
            cur1 += chunk;
            cur2 += chunk;
            rem -= chunk;
        }
        if (rem == 0) {
            regs[0] = 0u;
            regs[3] = 1u;
            return true;
        }
        regs[3] = 0u;
        return true;
    }

    case ZB_STR_OP_STRCPY: {
        const std::uint32_t dst = regs[0];
        const std::uint32_t src = regs[1];
        if (dst == src) {
            regs[3] = 1u;
            return true;
        }
        if (__builtin_expect(dst == 0 || src == 0, 0)) {
            regs[3] = 0u;
            return true;
        }
        std::uint64_t cur = src;
        while (cur < kGuestSpaceSize) {
            if (!mem.accessible(static_cast<std::uint32_t>(cur), 1, kPageRead)) {
                regs[3] = 0u;
                return true;
            }
            const std::uint64_t page_end = (cur & ~static_cast<std::uint64_t>(kPageMask)) + kPageSize;
            const std::size_t chunk = static_cast<std::size_t>(page_end - cur);
            const void* found = std::memchr(base + cur, 0, chunk);
            if (found != nullptr) {
                const std::uint64_t copy_len =
                    static_cast<std::uint64_t>(static_cast<const std::uint8_t*>(found) - (base + src)) + 1u;
                std::uint8_t* const d = mem.host_ptr(dst, copy_len, kPageWrite);
                if (__builtin_expect(d == nullptr, 0)) {
                    regs[3] = 0u;
                    return true;
                }
                std::memmove(d, base + src, static_cast<std::size_t>(copy_len));
                regs[3] = 1u;
                return true;
            }
            cur = page_end;
        }
        regs[3] = 0u;
        return true;
    }

    default:
        regs[3] = 0u;
        return true;
    }
}

}  // namespace zb
