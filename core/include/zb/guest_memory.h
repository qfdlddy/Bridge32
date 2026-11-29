#pragma once

#include <atomic>
#include <cstdint>
#include <memory>

namespace zb {

inline constexpr std::uint64_t kGuestSpaceSize = 1ULL << 32;
inline constexpr std::uint32_t kPageSize = 4096;
inline constexpr std::uint32_t kPageMask = kPageSize - 1;

enum PageFlags : std::uint8_t {
    kPageRead = 1,
    kPageWrite = 2,
    kPageExec = 4,
    kPageMapped = 8,
    kPageShared = 16,
    kPageFileBacked = 32,
};

inline std::uint64_t page_round_up(std::uint64_t v) {
    if (v > ~static_cast<std::uint64_t>(kPageMask)) return ~static_cast<std::uint64_t>(0);
    return (v + kPageMask) & ~static_cast<std::uint64_t>(kPageMask);
}

inline std::uint32_t page_round_down(std::uint32_t v) {
    return v & ~kPageMask;
}

// Host protection for a guest protection: the JIT reads guest code through host memory,
// so guest EXEC implies host READ; host memory is never executable.
int host_prot(int guest_prot);

// Owns the 4 GiB guest address space. A guest address g lives at host address base() + g.
// Every page has a flag byte; unmapped pages stay PROT_NONE inside the reservation.
class GuestMemory {
public:
    GuestMemory();
    ~GuestMemory();
    GuestMemory(const GuestMemory&) = delete;
    GuestMemory& operator=(const GuestMemory&) = delete;

    bool ok() const { return base_ != nullptr; }
    std::uint8_t* base() const { return base_; }

    // addr must be page-aligned; len is rounded up to pages; prot uses PROT_* values.
    bool map_anon(std::uint32_t addr, std::uint64_t len, int prot);
    bool map_file(std::uint32_t addr, std::uint64_t len, int prot, int share_flags, int fd, std::uint64_t offset);
    // Fails without changes if any page in the range is unmapped.
    bool protect(std::uint32_t addr, std::uint64_t len, int prot);
    bool unmap(std::uint32_t addr, std::uint64_t len);

    // Highest free range of len bytes ending at or below limit, never below 0x10000. 0 if none.
    std::uint32_t find_free(std::uint64_t len, std::uint32_t limit) const;
    bool range_free(std::uint32_t addr, std::uint64_t len) const;

    // True if every page touched by [addr, addr + len) is mapped with all `need` flags.
    inline bool accessible(std::uint32_t addr, std::uint64_t len, std::uint8_t need) const {
        if (__builtin_expect(len == 0, 0)) return true;
        if (__builtin_expect(len > kGuestSpaceSize - static_cast<std::uint64_t>(addr), 0)) return false;
        const std::uint64_t end = static_cast<std::uint64_t>(addr) + len;
        const std::uint8_t mask = need | kPageMapped;
        const std::uint64_t first = addr >> 12;
        const std::uint64_t last = (end - 1) >> 12;
        if (__builtin_expect(first == last, 1)) {
            return (pages_[first].load(std::memory_order_acquire) & mask) == mask;
        }
        return accessible_span(first, last, mask);
    }
    // True if any page touched by [addr, addr + len) has all bits in `flags`.
    bool any_flag(std::uint32_t addr, std::uint64_t len, std::uint8_t flags) const;
    // Host pointer to [addr, addr + len) if accessible, else nullptr.
    inline std::uint8_t* host_ptr(std::uint32_t addr, std::uint64_t len, std::uint8_t need) const {
        return accessible(addr, len, need) ? base_ + addr : nullptr;
    }
    std::uint8_t page_flags(std::uint32_t addr) const {
        return pages_[addr >> 12].load(std::memory_order_acquire);
    }
    std::uint64_t protection_epoch() const {
        return protection_epoch_.load(std::memory_order_acquire);
    }

    // 64-byte granularity monotonic bitmap of guest code lines ever read by the translator.
    // Lets NR_ARM_cacheflush / Process::invalidate skip global multi-thread JIT halts when a
    // guest JIT (e.g. Mono) writes brand-new methods into never-translated memory.
    inline void mark_translated(std::uint32_t addr, std::uint32_t len = 4) const {
        if (__builtin_expect(translated_lines_ == nullptr || len == 0, 0)) return;
        const std::uint64_t end =
            static_cast<std::uint64_t>(addr) + static_cast<std::uint64_t>(len);
        const std::uint64_t clamped_end = end > kGuestSpaceSize ? kGuestSpaceSize : end;
        const std::uint64_t first_line = static_cast<std::uint64_t>(addr) >> 6;
        const std::uint64_t last_line = (clamped_end - 1) >> 6;
        if (__builtin_expect(first_line == last_line, 1)) {
            const std::size_t word = static_cast<std::size_t>(first_line >> 6);
            const std::uint64_t bit = std::uint64_t{1} << (first_line & 63u);
            if (__builtin_expect(
                    (translated_lines_[word].load(std::memory_order_relaxed) & bit) == 0, 0)) {
                translated_lines_[word].fetch_or(bit, std::memory_order_seq_cst);
            }
            return;
        }
        for (std::uint64_t line = first_line; line <= last_line; ++line) {
            const std::size_t word = static_cast<std::size_t>(line >> 6);
            const std::uint64_t bit = std::uint64_t{1} << (line & 63u);
            if ((translated_lines_[word].load(std::memory_order_relaxed) & bit) == 0) {
                translated_lines_[word].fetch_or(bit, std::memory_order_seq_cst);
            }
        }
    }

    inline bool has_translated(std::uint32_t addr, std::uint64_t len) const {
        if (__builtin_expect(len == 0, 0)) return false;
        if (__builtin_expect(translated_lines_ == nullptr, 0)) return true;
        const std::uint64_t start = static_cast<std::uint64_t>(addr);
        const std::uint64_t end =
            len >= kGuestSpaceSize - start ? kGuestSpaceSize : start + len;
        if (end <= start) return false;
        // Pairs with fetch_or(seq_cst) before the translator reads code bytes in MemoryReadCode.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const std::uint64_t first_line = start >> 6;
        const std::uint64_t last_line = (end - 1) >> 6;
        const std::size_t first_word = static_cast<std::size_t>(first_line >> 6);
        const std::size_t last_word = static_cast<std::size_t>(last_line >> 6);
        const unsigned lo = static_cast<unsigned>(first_line & 63u);
        const unsigned hi = static_cast<unsigned>(last_line & 63u);
        if (__builtin_expect(first_word == last_word, 1)) {
            const std::uint64_t mask =
                (~std::uint64_t{0} << lo) & (~std::uint64_t{0} >> (63u - hi));
            return (translated_lines_[first_word].load(std::memory_order_relaxed) & mask) != 0;
        }
        const std::uint64_t first_mask = ~std::uint64_t{0} << lo;
        if ((translated_lines_[first_word].load(std::memory_order_relaxed) & first_mask) != 0) {
            return true;
        }
        for (std::size_t w = first_word + 1; w < last_word; ++w) {
            if (translated_lines_[w].load(std::memory_order_relaxed) != 0) return true;
        }
        const std::uint64_t last_mask = ~std::uint64_t{0} >> (63u - hi);
        return (translated_lines_[last_word].load(std::memory_order_relaxed) & last_mask) != 0;
    }

    // 4 KiB page-granularity bitmap of non-exec read-only pages (.rodata / RELRO) whose bytes
    // were folded as compile-time constants by Dynarmic's A32ConstantMemoryReads pass.
    // Because Dynarmic's InvalidateCacheRange only tracks code PC ranges (not data ranges),
    // any syscall that unmaps, overwrites, or makes writable a page with its bit set triggers a
    // full cache clear across guest threads.
    inline void mark_rodata_folded(std::uint32_t addr, std::uint32_t len = 8) const {
        if (__builtin_expect(rodata_folded_ == nullptr || len == 0, 0)) return;
        const std::uint64_t end =
            static_cast<std::uint64_t>(addr) + static_cast<std::uint64_t>(len);
        const std::uint64_t clamped_end = end > kGuestSpaceSize ? kGuestSpaceSize : end;
        const std::uint64_t first_page = static_cast<std::uint64_t>(addr) >> 12;
        const std::uint64_t last_page = (clamped_end - 1) >> 12;
        for (std::uint64_t page = first_page; page <= last_page; ++page) {
            const std::size_t word = static_cast<std::size_t>(page >> 6);
            const std::uint64_t bit = std::uint64_t{1} << (page & 63u);
            if (__builtin_expect((rodata_folded_[word].load(std::memory_order_relaxed) & bit) == 0, 0)) {
                rodata_folded_[word].fetch_or(bit, std::memory_order_seq_cst);
            }
        }
    }

    inline bool take_rodata_folded(std::uint32_t addr, std::uint64_t len) const {
        if (__builtin_expect(len == 0, 0)) return false;
        if (__builtin_expect(rodata_folded_ == nullptr, 0)) return true;
        const std::uint64_t start = static_cast<std::uint64_t>(addr);
        const std::uint64_t end =
            len >= kGuestSpaceSize - start ? kGuestSpaceSize : start + len;
        if (end <= start) return false;
        // Pairs with fetch_or(seq_cst) before the translator reads rodata in IsReadOnlyMemory.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const std::uint64_t first_page = start >> 12;
        const std::uint64_t last_page = (end - 1) >> 12;
        const std::size_t first_word = static_cast<std::size_t>(first_page >> 6);
        const std::size_t last_word = static_cast<std::size_t>(last_page >> 6);
        const unsigned lo = static_cast<unsigned>(first_page & 63u);
        const unsigned hi = static_cast<unsigned>(last_page & 63u);
        bool any = false;
        if (__builtin_expect(first_word == last_word, 1)) {
            const std::uint64_t mask =
                (~std::uint64_t{0} << lo) & (~std::uint64_t{0} >> (63u - hi));
            if ((rodata_folded_[first_word].load(std::memory_order_relaxed) & mask) != 0) {
                any = (rodata_folded_[first_word].fetch_and(~mask, std::memory_order_seq_cst) & mask) != 0;
            }
            return any;
        }
        const std::uint64_t first_mask = ~std::uint64_t{0} << lo;
        if ((rodata_folded_[first_word].load(std::memory_order_relaxed) & first_mask) != 0) {
            if ((rodata_folded_[first_word].fetch_and(~first_mask, std::memory_order_seq_cst) & first_mask) != 0) {
                any = true;
            }
        }
        for (std::size_t w = first_word + 1; w < last_word; ++w) {
            if (rodata_folded_[w].load(std::memory_order_relaxed) != 0) {
                if (rodata_folded_[w].exchange(0, std::memory_order_seq_cst) != 0) {
                    any = true;
                }
            }
        }
        const std::uint64_t last_mask = ~std::uint64_t{0} >> (63u - hi);
        if ((rodata_folded_[last_word].load(std::memory_order_relaxed) & last_mask) != 0) {
            if ((rodata_folded_[last_word].fetch_and(~last_mask, std::memory_order_seq_cst) & last_mask) != 0) {
                any = true;
            }
        }
        return any;
    }

    inline bool has_rodata_folded(std::uint32_t addr, std::uint64_t len) const {
        if (__builtin_expect(len == 0, 0)) return false;
        if (__builtin_expect(rodata_folded_ == nullptr, 0)) return true;
        const std::uint64_t start = static_cast<std::uint64_t>(addr);
        const std::uint64_t end =
            len >= kGuestSpaceSize - start ? kGuestSpaceSize : start + len;
        if (end <= start) return false;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const std::uint64_t first_page = start >> 12;
        const std::uint64_t last_page = (end - 1) >> 12;
        const std::size_t first_word = static_cast<std::size_t>(first_page >> 6);
        const std::size_t last_word = static_cast<std::size_t>(last_page >> 6);
        const unsigned lo = static_cast<unsigned>(first_page & 63u);
        const unsigned hi = static_cast<unsigned>(last_page & 63u);
        if (__builtin_expect(first_word == last_word, 1)) {
            const std::uint64_t mask =
                (~std::uint64_t{0} << lo) & (~std::uint64_t{0} >> (63u - hi));
            return (rodata_folded_[first_word].load(std::memory_order_relaxed) & mask) != 0;
        }
        const std::uint64_t first_mask = ~std::uint64_t{0} << lo;
        if ((rodata_folded_[first_word].load(std::memory_order_relaxed) & first_mask) != 0) {
            return true;
        }
        for (std::size_t w = first_word + 1; w < last_word; ++w) {
            if (rodata_folded_[w].load(std::memory_order_relaxed) != 0) return true;
        }
        const std::uint64_t last_mask = ~std::uint64_t{0} >> (63u - hi);
        return (rodata_folded_[last_word].load(std::memory_order_relaxed) & last_mask) != 0;
    }

private:
    bool accessible_span(std::uint64_t first, std::uint64_t last, std::uint8_t mask) const;
    void set_flags(std::uint32_t addr, std::uint64_t len, std::uint8_t flags, bool bump_epoch = true);

    std::uint8_t* base_ = nullptr;
    std::unique_ptr<std::atomic<std::uint8_t>[]> pages_;
    std::atomic<std::uint64_t>* translated_lines_ = nullptr;
    std::unique_ptr<std::atomic<std::uint64_t>[]> rodata_folded_;
    std::atomic<std::uint64_t> protection_epoch_{1};
    mutable std::atomic<std::size_t> free_hint_page_{static_cast<std::size_t>(kGuestSpaceSize >> 12)};
    mutable std::atomic<std::size_t> free_hint_top_{0};
};

}  // namespace zb
