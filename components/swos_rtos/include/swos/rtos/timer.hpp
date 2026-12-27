// SPDX-License-Identifier: MIT
/*
 * swos/rtos/timer.hpp
 *
 * RAII software timer (xTimerCreate).
 *
 * ESP-IDF software timers run in the timer service task context; the
 * callback must never block. The wrapper is intentionally thin: create,
 * start/stop with period changes, and a destructor that stops and
 * deletes the timer. One-shot and auto-reload are compile-time choices.
 *
 * Callback type: void(TimerHandle_t) — wrap lambdas via Timer::create
 * with a static trampoline per closure type.
 */

#pragma once

#include <type_traits>
#include <utility>

#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"

#include "swos/rtos/checks.hpp"
#include "swos/rtos/chrono.hpp"

namespace swos::rtos {

class Timer final {
public:
    // Mode: fire once, or reload automatically until stopped.
    enum class Mode : UBaseType_t { Once = pdFALSE, Periodic = pdTRUE };

    // create(): make a timer that calls `fn`.
    // `fn` runs in the timer service task; keep it short, non-blocking.
    // The callable is boxed on the heap and freed when the timer is
    // deleted (see reset()). The trampoline is a plain function pointer,
    // matching the C API of xTimerCreate.
    template <typename Fn>
    static Timer create(const char *name, Millis period, Mode mode, Fn &&fn)
    {
        auto *boxed = new Fn(std::forward<Fn>(fn));
        TimerHandle_t h = xTimerCreate(
            name, to_ticks(period), static_cast<UBaseType_t>(mode), boxed,
            [](TimerHandle_t t) { // static trampoline per Fn type
                auto *f = static_cast<Fn *>(pvTimerGetTimerID(t));
                invoke<Fn>(*f, t);
            });
        if (h == nullptr) {
            delete boxed;
            SWOS_CHECK(h);
        }
        Timer out;
        out.handle_ = h;
        out.box_ = {boxed, [](void *p) { delete static_cast<Fn *>(p); }};
        return out;
    }

private:
    // invoke(): call the callable with its natural arity. Most SWOS
    // callbacks take no arguments (the raw handle is useless in C++);
    // interop code may still request the TimerHandle_t.
    template <typename Fn>
    static void invoke(Fn &f, TimerHandle_t t)
    {
        if constexpr (std::is_invocable_v<Fn, TimerHandle_t>) {
            f(t);
        } else {
            static_assert(std::is_invocable_v<Fn>,
                          "timer callback must be ()(void) or ()(TimerHandle_t)");
            f();
        }
    }

public:
    // Timer objects are move-only; the box travels with the handle.
    Timer(Timer &&o) noexcept
        : handle_(std::exchange(o.handle_, nullptr)),
          box_(std::exchange(o.box_, BoxedFn{nullptr, nullptr})) {}

    Timer &operator=(Timer &&o) noexcept
    {
        if (this != &o) {
            reset();
            handle_ = std::exchange(o.handle_, nullptr);
            box_    = std::exchange(o.box_, BoxedFn{nullptr, nullptr});
        }
        return *this;
    }

    Timer(const Timer &) = delete;
    Timer &operator=(const Timer &) = delete;

    // Destructor: stop and delete the timer, free the boxed callable.
    // Waits up to portMAX_DELAY for the timer command queue; in practice
    // this is instant because the timer task processes stop/delete quickly.
    ~Timer() { reset(); }

    // start(): begin (or resume) the countdown.
    bool start(Millis wait = kForever)
    {
        return xTimerStart(handle_, to_ticks(wait)) == pdPASS;
    }

    // stop(): halt the timer (keeps the object usable for a later start).
    bool stop(Millis wait = kForever)
    {
        return xTimerStop(handle_, to_ticks(wait)) == pdPASS;
    }

    // change_period(): reconfigure the period; also (re)starts the timer.
    bool change_period(Millis period, Millis wait = kForever)
    {
        return xTimerChangePeriod(handle_, to_ticks(period), to_ticks(wait)) == pdPASS;
    }

    // is_active(): true while the timer is running (approximate; the state
    // lives in the timer service task).
    bool is_active() const { return xTimerIsTimerActive(handle_) != pdFALSE; }

    TimerHandle_t raw_handle() const { return handle_; }

private:
    Timer() = default;

    void reset()
    {
        if (handle_ != nullptr) {
            xTimerStop(handle_, 0);
            xTimerDelete(handle_, portMAX_DELAY);
            handle_ = nullptr;
        }
        if (box_.storage != nullptr) {
            // xTimerDelete above guarantees the callback has drained
            // before we free the boxed callable.
            box_.deleter(box_.storage);
            box_ = {nullptr, nullptr};
        }
    }

    // Declaration order matters: the move constructor initializes
    // handle_ first, then the boxed callable.
    TimerHandle_t handle_ = nullptr;

    // Type-erased box: heap storage + a typed deleter, so reset() can
    // destroy the callable correctly without knowing its type at the
    // class level (avoids "delete void*" UB).
    struct BoxedFn {
        void *storage;
        void (*deleter)(void *);
    } box_ = {nullptr, nullptr};
};

} // namespace swos::rtos
