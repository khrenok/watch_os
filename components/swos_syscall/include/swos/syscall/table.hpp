// SPDX-License-Identifier: MIT
/*
 * swos/syscall/table.hpp
 *
 * ObjectTable: capability-style handles for kernel objects published to
 * untrusted code. The guest never sees a pointer — only
 * (index, generation) pairs packed into one Word:
 *
 *   bits 31..24: generation (object incarnation, 1..15)
 *   bits 23..0 : slot index
 *
 * Generation is the use-after-free defense: a freed slot's generation
 * increments, so a stale handle from a previous incarnation (a closed
 * subscription, an unwrapped message) resolves to Invalid instead of
 * hitting whatever now occupies the slot. This is the same trick as
 * file descriptors reused after close — impossible to hit with raw
 * pointers handed to hostile code.
 *
 * The table is fixed-size, no allocation at runtime, and guarded by a
 * short critical section: handle resolution is ISR-safe on target.
 */

#pragma once

#include <cstddef>
#include <cstdint>

#include "swos/rtos/checks.hpp"
#include "swos/rtos/critical.hpp"
#include "swos/syscall/abi.hpp"

namespace swos::syscall {

// Handle layout constants (32-bit Word):
// generation is deliberately small (4 bits): it wraps after 15 re-uses
// of a slot, which is acceptable — the attack needs a handle that sat
// unused across 15 full lifetimes of the same slot.
inline constexpr unsigned kGenShift = 24;
inline constexpr Word     kGenMask  = 0x0FU << kGenShift; // 4 bits
inline constexpr Word     kIdxMask  = 0x00FFFFFFU;         // 24 bits

inline constexpr Word make_handle(Word generation, Word index)
{
    return (generation << kGenShift) | (index & kIdxMask);
}

inline constexpr Word handle_generation(Word h)
{
    return (h & kGenMask) >> kGenShift;
}

inline constexpr Word handle_index(Word h) { return h & kIdxMask; }

// ObjectTable<T, N>: N slots of T*, plus a generation per slot.
//
//   ObjectTable<com::Signal<int>, 4> signals;
//   Word h = signals.put(&sig);   // nullptr -> kNilHandle (full table)
//   T *p  = signals.get(h);       // nullptr on stale/foreign handle
//   signals.remove(h);            // generation++ -> old handles die
//
// Owners put objects at init time (task context); get() may be called
// from anywhere the syscall server runs, including ISRs on the target.
template <typename T, std::size_t N>
class ObjectTable final {
    static_assert(N >= 1, "an empty table is not a table");
    static_assert(N <= kIdxMask, "index must fit 24 bits");

public:
    static constexpr std::size_t kSlots = N;

    ObjectTable() = default;
    ~ObjectTable() = default;
    ObjectTable(const ObjectTable &) = delete;
    ObjectTable &operator=(const ObjectTable &) = delete;
    // Slots are borrowed pointers; a moved table would misdirect them.
    ObjectTable(ObjectTable &&) = delete;
    ObjectTable &operator=(ObjectTable &&) = delete;

    // put(): publish an object. Returns its handle, or kNilHandle when
    // the table is full (init-time wiring: the owner panics or drops
    // the service by policy).
    Word put(T *obj)
    {
        if (obj == nullptr) {
            return kNilHandle;
        }
        rtos::CriticalGuard g;
        for (std::size_t i = 0; i < N; ++i) {
            if (ptrs_[i] == nullptr) {
                const Word gen = next_gen_(i);
                ptrs_[i] = obj;
                return make_handle(gen, static_cast<Word>(i));
            }
        }
        return kNilHandle;
    }

    // get(): resolve a handle to the live object, or nullptr. Stale
    // (generation mismatch), foreign and nil handles all read as
    // nullptr — callers translate that into Status::Invalid.
    T *get(Word h) const
    {
        const std::size_t idx = handle_index(h);
        if (idx >= N || handle_generation(h) == 0) {
            return nullptr;
        }
        rtos::CriticalGuard g;
        if (gen_[idx] != handle_generation(h) || ptrs_[idx] == nullptr) {
            return nullptr; // incarnation mismatch: stale handle
        }
        return ptrs_[idx];
    }

    // remove(): drop the mapping and burn the generation. Old handles
    // stop resolving immediately: the slot keeps its generation and
    // only the NEXT put() bumps it, so a stale handle can never match a
    // future incarnation by accident. Removing a nil/foreign handle is
    // a no-op (the table state is the authority, not the guest's word).
    void remove(Word h)
    {
        const std::size_t idx = handle_index(h);
        if (idx >= N) {
            return;
        }
        rtos::CriticalGuard g;
        if (ptrs_[idx] != nullptr && handle_generation(h) == gen_[idx]) {
            ptrs_[idx] = nullptr;
            // gen_ stays: stale handles keep failing until the next
            // put() allocates this slot with a fresh generation.
        }
    }

    std::size_t used() const
    {
        rtos::CriticalGuard g;
        std::size_t n = 0;
        for (std::size_t i = 0; i < N; ++i) {
            if (ptrs_[i] != nullptr) {
                ++n;
            }
        }
        return n;
    }

    std::size_t capacity() const { return N; }

private:
    // Generation bookkeeping for slot i, called with the guard held.
    // put() always advances the generation, so a handle minted before
    // an object was removed never matches the next incarnation. Slots
    // cycle 1..15 (0 is reserved: no handle ever carries generation 0,
    // which is how kNilHandle stays distinguishable from live ones).
    Word next_gen_(std::size_t i)
    {
        gen_[i] = (gen_[i] + 1) & (kGenMask >> kGenShift);
        if (gen_[i] == 0) {
            gen_[i] = 1; // 0 is reserved for "no incarnation"
        }
        return gen_[i];
    }

    T    *ptrs_[N] = {};
    Word  gen_[N]  = {};
};

// ---------------------------------------------------------------------------
// The process-wide trampoline table: guest callbacks published by the
// runtime, addressed by 32-bit capability index. Lives here (not in
// client.hpp) so kernel-side handlers and guest-side stubs share ONE
// table without a header cycle. The future Lua/WASM runtime fills it at
// init; tests use it directly.
using TrampolineFn = void (*)(Word value, void *ctx);

namespace sys {
// Capacity 8: a watch runtime publishes a handful of callbacks
// (on_signal, on_button, on_tick...). Overflow -> put() returns
// kNilHandle -> the guest sees NoMemory.
inline ObjectTable<TrampolineFn, 8> trampolines;
} // namespace sys

} // namespace swos::syscall
