// SPDX-License-Identifier: MIT
/*
 * swos/rtos/chrono.hpp
 *
 * Duration/time types for the RAII layer.
 *
 * FreeRTOS ticks are the only time source the kernel understands. SWOS
 * standardizes on CONFIG_FREERTOS_HZ=1000 (1 tick = 1 ms) and exposes
 * user-facing timeouts as plain integer milliseconds converted to ticks at
 * the call site. A std::chrono façade is provided for convenience, but the
 * wrapper never converts below tick resolution.
 */

#pragma once

#include <chrono>
#include <cstdint>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace swos::rtos {

// Milliseconds — the canonical timeout unit in SWOS public APIs.
using Millis = std::uint32_t;

// Special timeout values accepted by the kernel.
inline constexpr Millis kNoTimeout  = 0;                 // pdMS_TO_TICKS(0): return immediately
inline constexpr Millis kForever    = 0xFFFFFFFFU;       // portMAX_DELAY: block forever
// (portMAX_DELAY == UINT32_MAX on ESP32, but spell it out anyway.)

// Convert milliseconds to FreeRTOS ticks. Relies on 1 kHz tick.
// - kNoTimeout maps to 0 (non-blocking attempt);
// - kForever maps to portMAX_DELAY;
// - everything else goes through pdMS_TO_TICKS.
inline TickType_t to_ticks(Millis ms)
{
    if (ms == kForever) {
        return portMAX_DELAY;
    }
    return pdMS_TO_TICKS(ms);
}

// std::chrono façade: any duration rounds up to whole milliseconds.
template <typename Rep, typename Period>
inline TickType_t to_ticks(std::chrono::duration<Rep, Period> d)
{
    using namespace std::chrono;
    // Round up so a "50 microsecond" wait still blocks at least one tick.
    const auto ms_up = duration_cast<milliseconds>(d + microseconds(999)).count();
    return to_ticks(static_cast<Millis>(ms_up < 0 ? 0 : ms_up));
}

// Current tick counter (wraps at portTICK_PERIOD_MS boundaries; on 1 kHz tick,
// a Millis read is good for ~49.7 days before wrapping).
inline Millis now_ms()
{
    return static_cast<Millis>(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

// Kernel delay; the main building block of polling loops.
inline void sleep_ms(Millis ms)
{
    vTaskDelay(to_ticks(ms));
}

} // namespace swos::rtos
