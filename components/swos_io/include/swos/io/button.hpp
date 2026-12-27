// SPDX-License-Identifier: MIT
/*
 * swos/io/button.hpp
 *
 * Button: debounced button with click / long-press events, polled by a
 * software timer (no ISR dependency — quiet, deterministic, testable).
 *
 *   Gpio btn_pin{0, Dir::Input, Pull::Up};
 *   Button boot{"btn_boot", btn_pin, active_low=true, long_press_ms=800,
 *              [] { ui_click(); },      // short release
 *              [] { ui_long();  }};    // held >= 800 ms
 *   boot.start();   // 10 ms poll timer
 *
 * Debounce model (kPollPeriodMs=10, kDebounceTicks=2):
 * a new level must hold for two consecutive samples (~20 ms) before the
 * stable state flips; bounces inside that window are rejected. The long
 * press fires once per press after the threshold; a click fires on
 * release ONLY when no long press was reported.
 *
 * Callbacks run in the timer-service context (short + non-blocking).
 * Buttons are stationary (non-movable): the poll timer boxes a `this`
 * pointer. Construct them as members or in place.
 */

#pragma once

#include <cstdint>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

#include "swos/rtos/checks.hpp"
#include "swos/rtos/chrono.hpp"
#include "swos/rtos/timer.hpp"
#include "swos/io/gpio.hpp"

namespace swos::io {

class Button final {
public:
    static constexpr rtos::Millis kPollPeriodMs      = 10;
    static constexpr std::uint8_t kDebounceTicks     = 2;
    static constexpr rtos::Millis kDefaultLongPressMs = 800;

    // Note the argument order: the two callbacks come last so the
    // two-arg construction below (defaults) reads naturally.
    template <typename OnClick, typename OnLongPress>
    Button(const char *name, Gpio &gpio, bool active_low,
           rtos::Millis long_press_ms,
           OnClick &&on_click, OnLongPress &&on_long_press)
        : click_(box_<OnClick>(std::forward<OnClick>(on_click))),
          long_(box_<OnLongPress>(std::forward<OnLongPress>(on_long_press))),
          poll_timer_(rtos::Timer::create(
              name, kPollPeriodMs, rtos::Timer::Mode::Periodic,
              [this] { poll(); })),
          gpio_(gpio),
          active_low_(active_low),
          long_press_ms_(long_press_ms == 0 ? kDefaultLongPressMs : long_press_ms)
    {
        static_assert(std::is_invocable_v<OnClick>,
                      "button click callback must be void()");
        static_assert(std::is_invocable_v<OnLongPress>,
                      "button long-press callback must be void()");
    }

    ~Button()
    {
        // poll_timer_ stops and deletes itself (member dtor).
        if (click_.storage != nullptr) {
            click_.destroy(click_.storage);
        }
        if (long_.storage != nullptr) {
            long_.destroy(long_.storage);
        }
    }

    Button(const Button &) = delete;
    Button &operator=(const Button &) = delete;
    Button(Button &&) = delete; // timer boxes `this`
    Button &operator=(Button &&) = delete;

    void start() { SWOS_CHECK(poll_timer_.start()); }
    void stop() { SWOS_CHECK(poll_timer_.stop()); }

    // Written by the poll timer, read by anyone: atomic (relaxed — a
    // debounced state flag, no ordering side effects needed).
    bool is_pressed() const
    {
        return stable_pressed_.load(std::memory_order_relaxed);
    }

    // poll(): one debounce step. Public so tests can drive the state
    // machine deterministically instead of sleeping against the timer.
    void poll()
    {
        const bool raw = active_low_ ? !gpio_.read() : gpio_.read();

        if (raw == candidate_) {
            if (debounce_ < kDebounceTicks) {
                ++debounce_;
            }
        } else {
            candidate_ = raw;
            debounce_ = 1; // count THIS first sample toward the new level
        }

        if (debounce_ == kDebounceTicks && raw != stable_pressed_.load(std::memory_order_relaxed)) {
            stable_pressed_.store(raw, std::memory_order_relaxed);
            if (raw) {
                press_started_ms_ = rtos::now_ms();
                long_fired_ = false;
            } else {
                // Released: a short press reports a click; a press that
                // already reported long stays silent.
                if (!long_fired_ && click_.storage != nullptr) {
                    click_.invoke(click_.storage);
                }
            }
        }

        if (stable_pressed_ && !long_fired_ &&
            rtos::now_ms() - press_started_ms_ >= long_press_ms_) {
            long_fired_ = true;
            if (long_.storage != nullptr) {
                long_.invoke(long_.storage);
            }
        }
    }

private:
    // Small type-erased callable (same pattern as Timer::create).
    struct Boxed {
        void *storage;
        void (*invoke)(void *);
        void (*destroy)(void *);
    };

    template <typename Fn>
    static Boxed box_(Fn &&fn)
    {
        using F = std::decay_t<Fn>;
        auto *p = new (std::nothrow) F(std::forward<Fn>(fn));
        SWOS_CHECK(p != nullptr);
        return Boxed{p,
                     +[](void *q) { (*static_cast<F *>(q))(); },
                     +[](void *q) { delete static_cast<F *>(q); }};
    }

    Boxed          click_;
    Boxed          long_;
    rtos::Timer    poll_timer_;
    Gpio          &gpio_;
    bool           active_low_;
    rtos::Millis   long_press_ms_;
    bool           candidate_ = false;
    std::uint8_t   debounce_ = 0;
    std::atomic<bool> stable_pressed_{false}; // cross-thread: poll->readers
    bool           long_fired_ = false;
    rtos::Millis   press_started_ms_ = 0;
};

} // namespace swos::io
