// SPDX-License-Identifier: MIT
/*
 * swos/lua/heap.hpp
 *
 * SandboxHeap: a bounded first-fit arena allocator with coalescing and
 * full telemetry — the only memory a LuaApp VM may ever touch.
 *
 * Why a private arena instead of the system heap:
 *  - a cap the guest cannot argue with: when the arena is exhausted,
 *    allocations return NULL and Lua raises a recoverable
 *    "not enough memory" error; the kernel keeps its own heap;
 *  - byte-exact accounting: used/peak/allocs/frees plus a leak check
 *    at VM teardown (every block must have come home);
 *  - no cross-contamination: guest memory is one contiguous block a
 *    future hard boundary (MPU region / separate arena) can wrap.
 *
 * Layout (boundary tags, 16-byte alignment everywhere):
 *
 *   [ Header 16 B ][ payload ... ][ Footer 8 B ]
 *     .size = whole block size (multiple of 16), low bit = FREE flag
 *     The footer mirrors .size so free() can find the PREVIOUS block
 *     and coalesce backwards.
 *
 *   min payload = 16 B, so the minimum block is 48 B (a split never
 *   leaves a fragment too small to hold anything).
 *
 * Threading: NOT thread-safe by design. One SandboxHeap belongs to one
 * LuaApp which belongs to one guest task (the single-VM-per-task
 * rule); the VM's GC runs inside that same task.
 *
 * Complexity: alloc() is first-fit from the arena start, O(live
 * blocks) — hundreds on a watch, thousands in the host stress suite.
 * Deterministic and fragmentation-bounded; a free-list index can be
 * added later if profiling ever demands it.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "swos/rtos/checks.hpp"
#include "swos/rtos/panic.hpp"

namespace swos::lua {

class SandboxHeap final {
public:
    static constexpr std::size_t kAlign    = 16; // Lua userdata alignment
    static constexpr std::size_t kHeader   = 16;
    static constexpr std::size_t kFooter   = 8;
    static constexpr std::size_t kMinBlock = kAlign * 2 + kHeader; // 48 B
    // Smallest arena that can hold two minimal blocks.
    static constexpr std::size_t kMinArena = kMinBlock * 2;

    SandboxHeap() = default;
    SandboxHeap(const SandboxHeap &) = delete;
    SandboxHeap &operator=(const SandboxHeap &) = delete;
    SandboxHeap(SandboxHeap &&) = delete; // walking state must stay put
    SandboxHeap &operator=(SandboxHeap &&) = delete;

    // reset(): bind an arena. The caller owns the storage (a static
    // buffer or one system-heap block — never freed here). Fails on a
    // misaligned/too-small arena without touching it.
    bool reset(void *arena, std::size_t bytes)
    {
        if (arena == nullptr || bytes < kMinArena ||
            (bytes % kAlign) != 0 ||
            (reinterpret_cast<std::uintptr_t>(arena) % kAlign) != 0) {
            return false;
        }
        arena_ = static_cast<std::uint8_t *>(arena);
        end_  = arena_ + bytes;
        auto *h = header_at_(arena_);
        h->size = bytes; // one free block, flag bit clear... set below
        h->size |= kFree;
        write_footer_(h);
        used_ = peak_ = 0;
        allocs_ = frees_ = oom_ = 0;
        return true;
    }

    bool bound() const { return arena_ != nullptr; }

    // alloc(): a block with at least `n` usable bytes, 16-aligned, or
    // NULL when the arena cannot satisfy it (Lua turns that into a
    // recoverable memory error — the VM survives, the kernel never
    // hears about it).
    void *alloc(std::size_t n)
    {
        SWOS_ASSERT(bound());
        const std::size_t want = block_size_(n);
        for (Header *h = header_at_(arena_); h != nullptr; h = next_(h)) {
            if (is_free_(h) && blk_size_(h) >= want) {
                split_(h, want);
                mark_used_(h);
                used_ += blk_size_(h);
                if (used_ > peak_) {
                    peak_ = used_;
                }
                ++allocs_;
                return payload_(h);
            }
        }
        ++oom_;
        return nullptr;
    }

    // free(): return a block, coalescing with both neighbors. A null
    // pointer is a no-op (the lua_Alloc contract calls that path too).
    void free(void *p)
    {
        if (p == nullptr) {
            return;
        }
        SWOS_ASSERT(bound());
        Header *h = header_of_(p);
        SWOS_ASSERT(owns_(h)); // only our own VM reaches this — bug net
        used_ -= blk_size_(h);
        ++frees_;
        h->size |= kFree;

        // coalesce forward: absorb a free successor in one step
        Header *nx = next_(h);
        if (nx != nullptr && is_free_(nx)) {
            h->size += blk_size_(nx);
            nx->size = 0;
        }
        // coalesce backward: the footer of the previous block carries
        // its size + FREE flag. Sizes always add as MASKED values: the
        // FREE bit must never propagate into a size sum.
        Header *pv = prev_(h);
        if (pv != nullptr && is_free_(pv)) {
            pv->size = (blk_size_(pv) + blk_size_(h)) | kFree;
            h->size = 0;
            write_footer_(pv);
            return;
        }
        write_footer_(h);
    }

    // realloc(): grow/shrink like C realloc, arena-bounded, never
    // leaving a hole: shrinking splits the tail back out, growing
    // absorbs a free successor when possible before copying.
    void *realloc(void *p, std::size_t n)
    {
        if (p == nullptr) {
            return alloc(n);
        }
        if (n == 0) {
            free(p);
            return nullptr;
        }
        Header *h = header_of_(p);
        SWOS_ASSERT(owns_(h));

        // absorb a free successor first. The absorbed span becomes part
        // of THIS (used) block, so it must join the used balance —
        // otherwise the split below would subtract bytes that were
        // never counted and underflow the accounting.
        Header *nx = next_(h);
        if (nx != nullptr && is_free_(nx)) {
            used_ += blk_size_(nx);
            if (used_ > peak_) {
                peak_ = used_;
            }
            h->size += blk_size_(nx);
            nx->size = 0;
            write_footer_(h);
        }

        const std::size_t want = block_size_(n);
        if (blk_size_(h) >= want) {
            split_(h, want); // gives the tail back when it is big enough
            return p;
        }

        // genuinely grow: fresh block + copy + free the old one
        void *fresh = alloc(n);
        if (fresh == nullptr) {
            return nullptr;
        }
        const std::size_t old_payload = blk_size_(h) - kHeader - kFooter;
        const std::size_t copy = old_payload < n ? old_payload : n;
        std::memcpy(fresh, p, copy);
        free(p);
        return fresh;
    }

    // --- telemetry -------------------------------------------------------
    struct Stats {
        std::size_t capacity;   // arena bytes
        std::size_t used;       // bytes inside live blocks (incl. tags)
        std::size_t peak;       // high-water mark of `used`
        std::size_t free_bytes; // capacity - used
        std::uint32_t allocs;   // successful allocations
        std::uint32_t frees;    // frees
        std::uint32_t oom;      // refusals (arena exhausted)
    };

    Stats stats() const
    {
        return Stats{capacity(), used_, peak_, capacity() - used_, allocs_,
                     frees_, oom_};
    }

    std::size_t used() const { return used_; }
    std::size_t capacity() const
    {
        return arena_ == nullptr ? 0
                                 : static_cast<std::size_t>(end_ - arena_);
    }

private:
    struct alignas(kAlign) Header {
        std::size_t size; // whole block, low bit = FREE flag
    };

    static constexpr std::size_t kFree = 1;

    // Whole-block size for a payload of n bytes (16-aligned, tags
    // included, block size always a multiple of kAlign).
    static std::size_t block_size_(std::size_t payload)
    {
        const std::size_t p = (payload + kAlign - 1) / kAlign * kAlign;
        std::size_t total = p + kHeader + kFooter;
        if (total < kMinBlock) {
            total = kMinBlock; // never mint a block the tags cannot carry
        }
        return (total + kAlign - 1) / kAlign * kAlign;
    }

    static bool is_free_(const Header *h) { return (h->size & kFree) != 0; }
    static void mark_used_(Header *h) { h->size &= ~kFree; }
    static std::size_t blk_size_(const Header *h) { return h->size & ~kFree; }

    static Header *header_at_(std::uint8_t *p)
    {
        return reinterpret_cast<Header *>(p);
    }
    static Header *header_of_(void *payload)
    {
        return header_at_(static_cast<std::uint8_t *>(payload) - kHeader);
    }
    static void *payload_(Header *h)
    {
        return static_cast<std::uint8_t *>(static_cast<void *>(h)) + kHeader;
    }

    // next_(): successor block, or nullptr at the arena tail. Walking
    // relies on `size` — a zeroed (absorbed) block is never visited
    // because its predecessor swallowed it before any walk resumed.
    Header *next_(Header *h) const
    {
        std::uint8_t *n = reinterpret_cast<std::uint8_t *>(h) +
                          blk_size_(h);
        if (n >= end_) {
            return nullptr;
        }
        return header_at_(n);
    }

    // prev_(): predecessor block via its footer, or nullptr for the
    // first block in the arena.
    Header *prev_(Header *h) const
    {
        if (reinterpret_cast<std::uint8_t *>(h) == arena_) {
            return nullptr;
        }
        const std::size_t prev_size =
            *reinterpret_cast<const std::size_t *>(
                reinterpret_cast<const std::uint8_t *>(h) - kFooter);
        return header_at_(reinterpret_cast<std::uint8_t *>(h) -
                          (prev_size & ~kFree));
    }

    void write_footer_(Header *h) const
    {
        *reinterpret_cast<std::size_t *>(
            reinterpret_cast<std::uint8_t *>(h) + blk_size_(h) - kFooter) =
            h->size;
    }

    // split_(): carve a `want`-sized block off the front of h when the
    // remainder can hold a minimal block; the tail keeps the FREE flag,
    // h keeps its own flag. Used-block accounting is adjusted so the
    // freed tail immediately leaves the `used` balance.
    void split_(Header *h, std::size_t want)
    {
        const std::size_t have = blk_size_(h);
        if (have - want < kMinBlock) {
            return; // not worth splitting: internal fragmentation only
        }
        auto *tail = header_at_(reinterpret_cast<std::uint8_t *>(h) + want);
        tail->size = (have - want) | kFree;
        h->size = want | (h->size & kFree); // preserve h's own flag
        write_footer_(tail);
        write_footer_(h);
        if (!is_free_(h)) {
            used_ -= have - want; // a used block just shrank
        }
    }

    bool owns_(const Header *h) const
    {
        return reinterpret_cast<const std::uint8_t *>(h) >= arena_ &&
               reinterpret_cast<const std::uint8_t *>(h) < end_ &&
               blk_size_(h) >= kMinBlock;
    }

    std::uint8_t *arena_ = nullptr;
    std::uint8_t *end_   = nullptr;

    std::size_t   used_  = 0;
    std::size_t   peak_  = 0;
    std::uint32_t allocs_ = 0;
    std::uint32_t frees_  = 0;
    std::uint32_t oom_    = 0;
};

} // namespace swos::lua
