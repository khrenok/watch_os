// SPDX-License-Identifier: MIT
/*
 * swos/rtos/critical.hpp
 *
 * Short critical sections and ISR exit helpers.
 *
 * ESP-IDF FreeRTOS provides taskENTER_CRITICAL()/taskEXIT_CRITICAL() as
 * macros tied to a portMUX (spinlock). On the single-core ESP32 used by
 * SWOS they disable the scheduler and interrupts up to configMAX_SYSCALL_INTERRUPT_PRIORITY.
 *
 * Keep critical sections SHORT: no logging, no allocation, no kernel
 * blocking calls. The RAII guard restores the previous level even on
 * early return paths.
 */

#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "swos/rtos/checks.hpp"

namespace swos::rtos {

// Global portMUX used by every SWOS critical section. One spinlock for
// the whole system is fine at this scale; per-module locks can come later.
inline portMUX_TYPE swos_critical_mux = portMUX_INITIALIZER_UNLOCKED;

// CriticalGuard: RAII taskENTER_CRITICAL/taskEXIT_CRITICAL.
class CriticalGuard final {
public:
    CriticalGuard() { taskENTER_CRITICAL(&swos_critical_mux); }
    ~CriticalGuard() { taskEXIT_CRITICAL(&swos_critical_mux); }

    CriticalGuard(const CriticalGuard &) = delete;
    CriticalGuard &operator=(const CriticalGuard &) = delete;
};

// IsrExit: accumulate the "higher priority task woken" flag across all
// FromISR calls in one interrupt, then yield once at handler exit.
//
//   extern "C" void gpio_isr(void *arg) {
//       BaseType_t woken = pdFALSE;
//       q.push_isr(evt, woken);
//       sem.give_from_isr(woken);
//       swos::rtos::IsrExit::yield(woken);
//   }
class IsrExit final {
public:
    IsrExit() = default;

    // yield(): call once, at the very end of the ISR body.
    static void yield(BaseType_t woken)
    {
        if (woken != pdFALSE) {
            portYIELD_FROM_ISR();
        }
    }
};

} // namespace swos::rtos
