// SPDX-License-Identifier: MIT
/*
 * swos/com/signal.hpp
 *
 * Signal<T>: AUTOSAR-COM-flavored typed variable with change
 * notification — "last is best" semantics.
 *
 *   Signal<int> temp{dispatcher};
 *   int slot = temp.subscribe([&](int v) { render(v); });  // dispatcher ctx
 *   temp.publish(42);           // task or ISR; coalesced, allocation-free
 *   temp.unsubscribe(slot);
 *
 * Design rules:
 *  - T is trivially copyable (the same flat-message rule as Queue<T>):
 *    publish() must be callable from an ISR, where nothing can be
 *    constructed, boxed or locked-with-a-mutex.
 *  - publish() is allocation-free: the value is stored under a short
 *    critical section and a pre-bound static event is posted to the
 *    Dispatcher. Rapid publishes coalesce: `queued_` arms one event;
 *    the dispatch pass reads the LATEST value. Subscribers see each
 *    pass's newest value (at-least-once, latest-wins, never older).
 *  - subscribers run in the dispatcher task, under the signal's slot
 *    mutex; unsubscribe() blocks until the pass finishes. Consequence:
 *    never subscribe/unsubscribe to the SAME signal from its own
 *    subscriber callback (deadlock); publishing from a callback is fine.
 *
 * Lifetime contract: a Signal must not be destroyed while the
 * Dispatcher may still invoke it — stop() the dispatcher before the
 * signals die (the demo app arranges exactly this via os::Module
 * ordering: dependents stop before COM).
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>

#include "freertos/FreeRTOS.h"

#include "swos/rtos/critical.hpp"
#include "swos/rtos/mutex.hpp"
#include "swos/com/dispatcher.hpp"

namespace swos::com {

template <typename T, std::size_t kMaxSlots = 4>
class Signal final {
    static_assert(std::is_trivially_copyable_v<T>,
                  "Signal<T> requires trivially copyable T: COM messages "
                  "are flat, and publish() must be ISR-safe");

public:
    explicit Signal(Dispatcher &d, T initial = T{})
        : dispatcher_(d), value_(initial)
    {
        for (auto &s : slots_) {
            s.active = false;
        }
    }

    ~Signal()
    {
        // Contract: the dispatcher must be stopped by now; the slot
        // teardown only protects against the plain "forgot to
        // unsubscribe" case.
        auto guard = slots_mutex_.lock_guard();
        for (auto &s : slots_) {
            if (s.active) {
                s.destroy(s.storage);
                s.active = false;
            }
        }
    }

    Signal(const Signal &) = delete;
    Signal &operator=(const Signal &) = delete;
    Signal(Signal &&) = delete; // holds dispatcher_ + posted static events
    Signal &operator=(Signal &&) = delete;

    // get(): latest value (critical-section copy; ISR-safe to call).
    T get() const
    {
        rtos::CriticalGuard g;
        return value_;
    }

    // publish(): store the value and notify the dispatcher (task ctx).
    // Returns false when the dispatcher is stopped or its queue is full.
    // Coalescing note: `true` means "a dispatch pass is armed or
    // queued and will observe this value".
    bool publish(T v)
    {
        if (!dispatcher_.is_running()) {
            return false;
        }
        {
            rtos::CriticalGuard g;
            value_ = v;
        }
        if (queued_.exchange(true, std::memory_order_acq_rel)) {
            return true; // an event is already armed; it reads this value
        }
        if (dispatcher_.post_static(&trampoline_, this)) {
            return true;
        }
        // Could not arm an event: undo so the next publish retries.
        queued_.store(false, std::memory_order_release);
        return false;
    }

    // publish_isr(): same, from an interrupt handler.
    bool publish_isr(T v, BaseType_t &woken)
    {
        if (!dispatcher_.is_running()) {
            return false;
        }
        {
            rtos::CriticalGuard g; // IDF critical sections are ISR-usable
            value_ = v;
        }
        if (queued_.exchange(true, std::memory_order_acq_rel)) {
            return true;
        }
        if (dispatcher_.post_static_isr(&trampoline_, this, woken)) {
            return true;
        }
        queued_.store(false, std::memory_order_release);
        return false;
    }

    // subscribe(): attach void(T)-callable; invoked in the dispatcher
    // context. Returns the slot id (keep it to unsubscribe), or -1 when
    // the table is full. Small callables only: they are stored in
    // place (capture by pointer, not by data).
    template <typename Fn>
    int subscribe(Fn &&fn)
    {
        using F = std::decay_t<Fn>;
        static_assert(std::is_invocable_v<F, T>,
                      "subscriber must accept the signal value: void(T)");
        static_assert(sizeof(F) <= Slot::kStorage && alignof(F) <= alignof(Slot),
                      "subscriber too large: capture less (use a context pointer)");
        auto guard = slots_mutex_.lock_guard();
        for (std::size_t i = 0; i < kMaxSlots; ++i) {
            if (!slots_[i].active) {
                new (slots_[i].storage) F(std::forward<Fn>(fn));
                slots_[i].call =
                    [](void *p, T v) { (*static_cast<F *>(p))(v); };
                slots_[i].destroy = [](void *p) { static_cast<F *>(p)->~F(); };
                slots_[i].active = true;
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    // unsubscribe(): detach a slot; blocks until a dispatch pass that
    // might be invoking it has finished.
    void unsubscribe(int slot)
    {
        if (slot < 0 || slot >= static_cast<int>(kMaxSlots)) {
            return;
        }
        auto guard = slots_mutex_.lock_guard();
        if (slots_[slot].active) {
            slots_[slot].destroy(slots_[slot].storage);
            slots_[slot].active = false;
        }
    }

    int subscriber_count() const
    {
        auto guard = slots_mutex_.lock_guard();
        int n = 0;
        for (auto &s : slots_) {
            if (s.active) {
                ++n;
            }
        }
        return n;
    }

private:
    // Slot: in-place storage for the boxed callable (no heap churn on
    // subscribe/unsubscribe, stable addresses for the dispatch pass).
    struct Slot {
        static constexpr std::size_t kStorage = 64;
        alignas(void *) unsigned char storage[kStorage];
        bool active;
        void (*call)(void *storage, T value);
        void (*destroy)(void *storage);
    };

    static_assert(std::is_trivially_copyable_v<Slot>,
                  "slots travel nowhere, but keep the kernel rule visible");

    // One dispatch pass: runs in the dispatcher task.
    void dispatch_()
    {
        queued_.store(false, std::memory_order_release); // re-arm coalescing
        const T v = get();                              // latest value wins
        auto guard = slots_mutex_.lock_guard();
        for (auto &s : slots_) {
            if (s.active) {
                s.call(s.storage, v);
            }
        }
    }

    static void trampoline_(void *ctx)
    {
        static_cast<Signal *>(ctx)->dispatch_();
    }

    Dispatcher &dispatcher_;
    mutable rtos::Mutex slots_mutex_;
    T value_ = T{}; // guarded by a short critical section
    std::atomic<bool> queued_{false};
    Slot slots_[kMaxSlots];
};

} // namespace swos::com
