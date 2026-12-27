// SPDX-License-Identifier: MIT
/*
 * swos/rtos/semaphore.hpp
 *
 * RAII counting and binary semaphores, including ISR-safe variants.
 *
 * Unlike mutexes, semaphores have no ownership concept: any task (and,
 * crucially, ISRs) can give them. In SWOS they are the signalling primitive
 * between interrupt handlers and the AUTOSAR-like IO layer:
 *   ISR  -> xSemaphoreGiveFromISR()  wakes the worker task
 *   task -> take() in the worker loop drains the event.
 *
 * The counting semaphore doubles as a resource pool (N permits).
 */

#pragma once

#include <utility>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "swos/rtos/checks.hpp"
#include "swos/rtos/chrono.hpp"

namespace swos::rtos {

class Semaphore final {
public:
    // Counting semaphore with `max` permits and `initial` available.
    static Semaphore counting(UBaseType_t max, UBaseType_t initial = 0)
    {
        return Semaphore(xSemaphoreCreateCounting(max, initial));
    }

    // Binary semaphore (max = 1), starts empty (not given).
    static Semaphore binary()
    {
        return Semaphore(xSemaphoreCreateBinary());
    }

    ~Semaphore() { vSemaphoreDelete(handle_); }

    Semaphore(Semaphore &&o) noexcept
        : handle_(std::exchange(o.handle_, nullptr)) {}

    Semaphore &operator=(Semaphore &&o) noexcept
    {
        if (this != &o) {
            reset();
            handle_ = std::exchange(o.handle_, nullptr);
        }
        return *this;
    }

    Semaphore(const Semaphore &) = delete;
    Semaphore &operator=(const Semaphore &) = delete;

    // take(): wait up to `timeout_ms` for a permit. false on timeout.
    bool take(Millis timeout = kForever)
    {
        return xSemaphoreTake(handle_, to_ticks(timeout)) == pdTRUE;
    }

    // give(): release a permit.
    void give() { SWOS_CHECK(xSemaphoreGive(handle_)); }

    // give_from_isr(): ISR-safe give; wakes-but-does-not-switch context
    // unless the woken task should preempt the interrupted one.
    // `woken` accumulates across several gives in one ISR; the ISR calls
    // portYIELD_FROM_ISR(woken) once at the end (see critical.hpp).
    void give_from_isr(BaseType_t &woken)
    {
        SWOS_CHECK(xSemaphoreGiveFromISR(handle_, &woken));
    }

    // Current permit count (debug/statistics only; racing readers get
    // approximate values).
    UBaseType_t count() const { return uxSemaphoreGetCount(handle_); }

    SemaphoreHandle_t raw_handle() const { return handle_; }

private:
    // Factories call this private constructor with a bare kernel handle.
    Semaphore(SemaphoreHandle_t h) : handle_(h) { SWOS_CHECK(handle_); }

    void reset()
    {
        if (handle_) {
            vSemaphoreDelete(handle_);
            handle_ = nullptr;
        }
    }

    SemaphoreHandle_t handle_;
};

} // namespace swos::rtos
