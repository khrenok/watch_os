// SPDX-License-Identifier: MIT
/*
 * swos/mem/pool.hpp
 *
 * Pool<T, N>: fixed-capacity object pool — the deterministic memory of
 * SWOS. No heap, no fragmentation, O(1) allocate/free, bounded by
 * construction. This is where future Lua-runtime objects, COM scratch
 * buffers and UI widgets will live.
 *
 * API surface:
 *   Pool<Msg, 8> pool;
 *   Msg *raw = pool.try_create(1, 2.0f);   // placement-new, or nullptr
 *   pool.destroy(raw);                     // dtor + slot back
 *   auto p = pool.make(1, 2.0f);           // RAII: unique_ptr-with-deleter
 *
 * Thread/ISR safety: the freelist is guarded by a short critical
 * section (spinlock on target, recursive mutex on the host fake).
 * allocate/deallocate are ISR-usable on the target; try_create/destroy
 * obviously only from task context (they run constructors/destructors).
 *
 * Policy: exhaustion returns nullptr — a full pool is a normal,
 * load-shaped condition the CALLER decides about (drop, back-pressure,
 * panic). Foreign pointers in deallocate() are a programming error and
 * panic by SWOS_CHECK.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>
#include <utility>

#include "swos/rtos/checks.hpp"
#include "swos/rtos/critical.hpp"

namespace swos::mem {

template <typename T, std::size_t N>
class Pool final {
    static_assert(N >= 1, "an empty pool is not a pool");
    static_assert(N <= 0xFFFE, "slot index width (uint16_t)");

public:
    static constexpr std::size_t kSlotCount = N;

    Pool()
    {
        for (std::size_t i = 0; i + 1 < N; ++i) {
            next_[i] = static_cast<std::uint16_t>(i + 1);
        }
        next_[N - 1] = kEol;
    }

    ~Pool() = default;
    Pool(const Pool &) = delete;
    Pool &operator=(const Pool &) = delete;
    // Slots are handed out as pointers into this object; moving it
    // would invalidate them.
    Pool(Pool &&) = delete;
    Pool &operator=(Pool &&) = delete;

    // ------------------------------------------------------------------
    // Raw slots

    // try_allocate(): take a slot as raw storage. No constructor runs;
    // for non-trivial T prefer try_create()/make().
    T *try_allocate()
    {
        rtos::CriticalGuard g;
        if (free_head_ == kEol) {
            return nullptr;
        }
        const std::uint16_t idx = free_head_;
        free_head_ = next_[idx];
        ++used_;
        if (used_ > peak_) {
            peak_ = used_;
        }
        return slot_(idx);
    }

    // deallocate(): return a slot (no destructor runs).
    void deallocate(T *p)
    {
        const std::size_t idx = index_of_(p);
        if (idx == kNoSlot) {
            // Programming error: panic (target: abort; host: recorded,
            // then bail out WITHOUT touching the freelist).
            SWOS_CHECK_MSG(false, "deallocate() of a pointer not from this pool");
            return;
        }
        rtos::CriticalGuard g;
        next_[idx] = free_head_;
        free_head_ = static_cast<std::uint16_t>(idx);
        --used_;
    }

    // ------------------------------------------------------------------
    // Objects

    // try_create(): take a slot and construct a T in it.
    template <typename... Args>
    T *try_create(Args &&...args)
    {
        T *p = try_allocate();
        if (p != nullptr) {
            new (p) T(std::forward<Args>(args)...);
        }
        return p;
    }

    // destroy(): destructor + slot back. nullptr is a no-op.
    void destroy(T *p)
    {
        if (p == nullptr) {
            return;
        }
        p->~T();
        deallocate(p);
    }

    // RAII handle: unique_ptr with a pool-aware deleter. make() returns
    // an empty handle on exhaustion.
    struct Deleter {
        Pool *pool;
        void operator()(T *p) const { pool->destroy(p); }
    };
    using Ptr = std::unique_ptr<T, Deleter>;

    template <typename... Args>
    Ptr make(Args &&...args)
    {
        T *p = try_create(std::forward<Args>(args)...);
        return p != nullptr ? Ptr{p, Deleter{this}} : Ptr{};
    }

    // ------------------------------------------------------------------
    // Introspection

    bool is_from(const T *p) const { return index_of_(p) != kNoSlot; }

    std::size_t capacity() const { return N; }

    std::size_t free_count() const
    {
        rtos::CriticalGuard g;
        return N - used_;
    }

    std::size_t used_count() const
    {
        rtos::CriticalGuard g;
        return used_;
    }

    // peak_used(): high-water mark of concurrent slots; a leak meter for
    // long-lived pools.
    std::size_t peak_used() const
    {
        rtos::CriticalGuard g;
        return peak_;
    }

private:
    static constexpr std::uint16_t kEol = 0xFFFF; // end-of-freelist marker
    static constexpr std::size_t kNoSlot = static_cast<std::size_t>(-1);

    // index_of_(): slot index of p, or kNoSlot. SWOS_CHECK by callers.
    std::size_t index_of_(const T *p) const
    {
        const auto *base = reinterpret_cast<const unsigned char *>(&storage_);
        const auto *q = reinterpret_cast<const unsigned char *>(p);
        if (p == nullptr || q < base || q >= base + sizeof(T) * N) {
            return kNoSlot;
        }
        const std::size_t off = static_cast<std::size_t>(q - base);
        if (off % sizeof(T) != 0) {
            return kNoSlot; // misaligned: not a slot start
        }
        return off / sizeof(T);
    }

    T *slot_(std::uint16_t idx)
    {
        return reinterpret_cast<T *>(&storage_[static_cast<std::size_t>(idx) * sizeof(T)]);
    }

    // Slot storage: one flat aligned buffer; constructors run on top of
    // it via placement-new (see try_create).
    alignas(T) unsigned char storage_[sizeof(T) * N]{};
    std::uint16_t next_[N];
    std::uint16_t free_head_ = 0;
    std::uint16_t used_ = 0;
    std::uint16_t peak_ = 0;
};

} // namespace swos::mem
