// SPDX-License-Identifier: MIT
/*
 * swos/rtos/event_group.hpp
 *
 * RAII event group (xEventGroupCreate): up to 24 independent flag bits
 * that tasks can set, clear and wait for — the AUTOSAR-like "event"
 * primitive for one-to-many signalling (e.g. "all drivers ready").
 *
 * Bits are raw EventBits_t masks; define named masks per module:
 *   constexpr EventBits_t kBitBleReady = 1u << 0;
 *   constexpr EventBits_t kBitDisplayOn = 1u << 1;
 */

#pragma once

#include <utility>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#include "swos/rtos/checks.hpp"
#include "swos/rtos/chrono.hpp"

namespace swos::rtos {

class EventGroup final {
public:
    EventGroup()
    {
        handle_ = xEventGroupCreate();
        SWOS_CHECK(handle_);
    }

    ~EventGroup() { vEventGroupDelete(handle_); }

    EventGroup(EventGroup &&o) noexcept
        : handle_(std::exchange(o.handle_, nullptr)) {}

    EventGroup &operator=(EventGroup &&o) noexcept
    {
        if (this != &o) {
            reset();
            handle_ = std::exchange(o.handle_, nullptr);
        }
        return *this;
    }

    EventGroup(const EventGroup &) = delete;
    EventGroup &operator=(const EventGroup &) = delete;

    // set(): raise bits (OR them into the group); wakes all waiters whose
    // conditions now hold. `set_on_exit_bits` (x-clears) is not wrapped:
    // condition-variable emulation is better done with queues in SWOS.
    EventBits_t set(EventBits_t bits)
    {
        return xEventGroupSetBits(handle_, bits);
    }

    // set_isr(): ISR variant, see Semaphore::give_from_isr for the woken protocol.
    // Returns pdPASS/pdFAIL (the real API queues a command to the timer task,
    // it does not return the previous bits).
    BaseType_t set_isr(EventBits_t bits, BaseType_t &woken)
    {
        return xEventGroupSetBitsFromISR(handle_, bits, &woken);
    }

    // clear(): drop bits; returns the previous value.
    EventBits_t clear(EventBits_t bits)
    {
        return xEventGroupClearBits(handle_, bits);
    }

    // clear_isr(): ISR-safe clear (returns previous value, false on failure).
    bool clear_isr(EventBits_t bits, BaseType_t &woken)
    {
        return xEventGroupClearBitsFromISR(handle_, bits, &woken) == pdTRUE;
    }

    // wait(): block until `bits_to_wait` satisfy `mode`:
    //   Wait::All  — every bit in the mask is set (xEventGroupWaitBits xWaitForAllBits)
    //   Wait::Any  — any one bit in the mask is set
    // `clear_on_exit` un-sets the satisfied bits atomically (recommended:
    // avoids lost-wakeup races when several tasks wait on the same bits).
    enum class Wait { All, Any };

    EventBits_t wait(EventBits_t bits_to_wait, Wait mode,
                     bool clear_on_exit, Millis timeout = kForever)
    {
        const auto ticks = to_ticks(timeout);
        return xEventGroupWaitBits(
            handle_, bits_to_wait,
            clear_on_exit ? pdTRUE : pdFALSE,
            mode == Wait::All ? pdTRUE : pdFALSE,
            ticks);
    }

    // Snapshot of the current bits.
    EventBits_t bits() const { return xEventGroupGetBits(handle_); }

    EventGroupHandle_t raw_handle() const { return handle_; }

private:
    void reset()
    {
        if (handle_) {
            vEventGroupDelete(handle_);
            handle_ = nullptr;
        }
    }

    EventGroupHandle_t handle_ = nullptr;
};

} // namespace swos::rtos
