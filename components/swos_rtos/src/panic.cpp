// SPDX-License-Identifier: MIT
/*
 * swos/rtos/src/panic.cpp
 *
 * Panic handler for the no-exceptions policy.
 *
 * On ESP-IDF this calls esp_system_abort() so the console shows a full
 * backtrace before the chip resets. On the host test build the fake kernel
 * records the panic so unit tests can assert that misuse is detected.
 */

#include "swos/rtos/panic.hpp"

#include <cstdio>

#if SWOS_ON_IDF
// esp_system.h is already included by panic.hpp on the IDF path.
#else
#include <cstdlib> // std::abort (host fallback when no hook is set)
#endif

namespace swos::rtos {

#if SWOS_ON_IDF

void panic(const char *what, const char *file, int line, const char *expr)
{
    // esp_system_abort() prints the message and aborts with a backtrace.
    // The printf-style format is kept simple; we cannot allocate here.
    printf("\n\n*** SWOS PANIC: %s\n***  at %s:%d\n***  expr: %s\n\n",
           what, file, line, expr);
    fflush(stdout);
    esp_system_abort("SWOS kernel check failed");
}

#else // host test build

namespace fake {
std::function<void(const char *, const char *, int, const char *)> panic_hook;
std::atomic<int> panic_count{0};
}

void panic(const char *what, const char *file, int line, const char *expr)
{
    fake::panic_count.fetch_add(1, std::memory_order_relaxed);
    if (fake::panic_hook) {
        // Test mode: record and return so the test can continue.
        fake::panic_hook(what, file, line, expr);
        return;
    }
    std::fprintf(stderr, "\n*** SWOS PANIC (host): %s at %s:%d (%s)\n",
                 what, file, line, expr);
    std::abort();
}

#endif

} // namespace swos::rtos
