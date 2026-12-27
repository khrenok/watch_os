// SPDX-License-Identifier: MIT
/*
 * swos/rtos/checks.hpp
 *
 * Kernel-call result checking with a panic policy.
 *
 * SWOS is built without C++ exceptions (CONFIG_COMPILER_CXX_EXCEPTIONS=n).
 * A failed kernel call is always a programming error or exhausted resources,
 * neither of which a watch firmware can meaningfully recover from at runtime.
 * Policy: check every FreeRTOS return code, panic loudly on failure.
 */

#pragma once

#include <cstddef> // std::nullptr_t

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "swos/rtos/panic.hpp" // panic(): [[noreturn]] on IDF, recording on host

namespace swos::rtos {

namespace detail {

// BaseStatus: maps a kernel status to bool "is ok".
inline bool is_ok(BaseType_t v) { return v != pdFAIL; }
inline bool is_ok(bool v) { return v; }              // raw bool results
inline bool is_ok(std::nullptr_t) { return false; } // bare nullptr checks
inline bool is_ok(TaskHandle_t h) { return h != nullptr; }
inline bool is_ok(const void *p) { return p != nullptr; }

// Convert various kernel statuses into a printable token for the panic message.
inline const char *status_name(BaseType_t v) { return v == pdPASS ? "pdPASS" : "pdFAIL"; }
inline const char *status_name(bool) { return "false"; }
inline const char *status_name(TaskHandle_t) { return "nullptr handle"; }
inline const char *status_name(const void *) { return "nullptr pointer"; }

} // namespace detail

// SWOS_CHECK(expr): evaluate a kernel call, panic if the result means failure.
// Handles three shapes of FreeRTOS results:
//   BaseType_t   -> must be pdPASS / pdTRUE
//   handles      -> must not be nullptr
//   pointers      -> must not be nullptr
#define SWOS_CHECK(expr)                                                        \
    do {                                                                       \
        auto _swos_v = (expr);                                                  \
        if (!::swos::rtos::detail::is_ok(_swos_v)) {                            \
            ::swos::rtos::panic("kernel call failed", __FILE__, __LINE__, #expr); \\
        }                                                                      \
    } while (0)

// SWOS_CHECK_MSG(expr, msg): same as SWOS_CHECK with a human-readable tag.
#define SWOS_CHECK_MSG(expr, msg)                                               \
    do {                                                                       \
        auto _swos_v = (expr);                                                  \
        if (!::swos::rtos::detail::is_ok(_swos_v)) {                            \
            ::swos::rtos::panic(msg, __FILE__, __LINE__, #expr);                \
        }                                                                      \
    } while (0)

// SWOS_ASSERT(cond): plain invariant check, no kernel call involved.
#define SWOS_ASSERT(cond)                                                      \
    do {                                                                       \
        if (!(cond)) {                                                         \
            ::swos::rtos::panic("assertion failed", __FILE__, __LINE__, #cond); \\
        }                                                                      \
    } while (0)

} // namespace swos::rtos
