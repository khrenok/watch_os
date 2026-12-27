// SPDX-License-Identifier: MIT
/*
 * swos/com/dispatcher.hpp
 *
 * Dispatcher: run callbacks posted from any context in ONE dedicated
 * task — the SWOS analog of AUTOSAR COM's "notification on reception"
 * and the glue that keeps ISRs and timer callbacks short.
 *
 * Two post flavors:
 *  - post(fn)           boxes `fn` on the heap and queues it. Task
 *                       context only (allocates).
 *  - post_static(fn,ctx) queues a trivially-copyable {fn, ctx} pair.
 *                       No allocation, ISR-safe: this is the path used
 * *                       by Signal and by drivers from ISRs.
 *
 * Lifecycle contract (matters!):
 *  - lifecycle calls (start/stop) come from one task only;
 *  - stop() joins the dispatch task and DRAINS the queue: owned boxes
 *    are disposed, late static events are dropped;
 *  - destroy the Dispatcher (or stop() it) BEFORE any object that posts
 *    static events to it goes away — the standard composition is an
 *    os::Module whose stop() calls dispatcher.stop() first (see the
 *    demo app): dependents stop before COM.
 *  - never call stop() from a posted callback (would join itself;
 *    guarded by an assert anyway).
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "swos/rtos/checks.hpp"
#include "swos/rtos/chrono.hpp"
#include "swos/rtos/queue.hpp"
#include "swos/rtos/task.hpp"

namespace swos::com {

class Dispatcher final {
public:
    static constexpr std::size_t kDefaultDepth = 16;
    // Poll period of the dispatch loop; also the worst-case stop latency.
    static constexpr rtos::Millis kStopPollMs = 100;

    // Trivially-copyable queue payload: what to run, how to dispose it.
    // dispose == nullptr marks a "static" event (caller-owned context).
    struct Event {
        void (*invoke)(void *);
        void (*dispose)(void *);
        void *ctx;
    };

    explicit Dispatcher(std::size_t depth = kDefaultDepth,
                        const char *task_name = "com_dispatch")
        : events_(depth), task_name_(task_name)
    {
    }

    ~Dispatcher()
    {
        stop();
        drain_(); // never-started dispatchers may still hold owned boxes
    }

    Dispatcher(const Dispatcher &) = delete;
    Dispatcher &operator=(const Dispatcher &) = delete;
    Dispatcher(Dispatcher &&) = delete; // Signals hold a reference
    Dispatcher &operator=(Dispatcher &&) = delete;

    // start(): spawn the dispatch task. Idempotent (false if already up).
    bool start()
    {
        bool expected = false;
        if (!running_.compare_exchange_strong(expected, true,
                                               std::memory_order_acq_rel)) {
            return false;
        }
        worker_ = std::make_unique<rtos::Task>(rtos::Task::spawn(
            task_name_, rtos::Task::kDefaultStack, rtos::Task::Prio::Normal,
            [this] { loop_(); }));
        return true;
    }

    // stop(): request exit and join. Events still queued are disposed
    // (owned) or dropped (static) — nothing runs after stop() returns.
    void stop()
    {
        if (!running_.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        // Guarded by the panic policy: stopping from inside a callback
        // would join the current task. On the host the panic is
        // recorded and we bail out instead of self-joining.
        if (worker_ != nullptr &&
            worker_->raw_handle() == xTaskGetCurrentTaskHandle()) {
            SWOS_CHECK_MSG(false, "dispatcher::stop() from its own dispatch context");
            return;
        }
        worker_.reset(); // joins; the loop drains as it exits
    }

    bool is_running() const
    {
        return running_.load(std::memory_order_acquire);
    }

    std::size_t pending() const { return events_.size(); }

    // ------------------------------------------------------------------
    // Posting (producer side)

    // post(): box and queue a callable. Task context only — this
    // allocates, so it must never run in an ISR. Returns false when the
    // dispatcher is not running or the queue is full (the callable is
    // then destroyed at the call site; nothing leaks).
    template <typename Fn>
    bool post(Fn &&fn)
    {
        using F = std::decay_t<Fn>;
        static_assert(std::is_invocable_v<F>, "post() takes a nullary callable");
        if (!is_running()) {
            return false;
        }
        auto *boxed = new (std::nothrow) F(std::forward<Fn>(fn));
        if (boxed == nullptr) {
            return false;
        }
        if (!events_.push(Event{invoke_boxed<F>, dispose_boxed<F>, boxed})) {
            delete boxed;
            return false;
        }
        return true;
    }

    // post_static(): queue a {fn, ctx} pair without allocating.
    bool post_static(void (*invoke)(void *), void *ctx)
    {
        if (!is_running()) {
            return false;
        }
        return events_.push(Event{invoke, nullptr, ctx});
    }

    // post_static_isr(): ISR-safe variant (queue FromISR path).
    bool post_static_isr(void (*invoke)(void *), void *ctx, BaseType_t &woken)
    {
        if (!is_running()) {
            return false;
        }
        return events_.push_isr(Event{invoke, nullptr, ctx}, woken);
    }

private:
    template <typename F>
    static void invoke_boxed(void *ctx)
    {
        (*static_cast<F *>(ctx))();
    }

    template <typename F>
    static void dispose_boxed(void *ctx)
    {
        delete static_cast<F *>(ctx);
    }

    void loop_()
    {
        while (running_.load(std::memory_order_acquire)) {
            if (auto ev = events_.pop(kStopPollMs)) {
                if (ev->invoke != nullptr) {
                    ev->invoke(ev->ctx);
                }
            }
        }
        drain_(); // owned boxes that arrived too late are disposed here
    }

    // drain_(): empty the queue without running anything: owned events
    // are disposed, static events dropped.
    void drain_()
    {
        while (auto ev = events_.pop(rtos::kNoTimeout)) {
            if (ev->dispose != nullptr) {
                ev->dispose(ev->ctx);
            }
        }
    }

    rtos::Queue<Event> events_;
    const char *task_name_ = "com_dispatch";
    std::unique_ptr<rtos::Task> worker_;
    std::atomic<bool> running_{false};
};

} // namespace swos::com
