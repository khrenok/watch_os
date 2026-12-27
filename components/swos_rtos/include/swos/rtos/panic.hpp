// SPDX-License-Identifier: MIT
/*
 * swos/rtos/panic.hpp
 *
 * Declares the panic entry point shared by checks.hpp and the host test fake.
 */

#pragma once

// Two build worlds:
//  - ESP-IDF target build (default): SWOS_ON_IDF = 1, aborts via esp_system_abort.
//  - Host unit tests (-DSWOS_HOST_TEST): SWOS_ON_IDF = 0, panics are recorded.
#if defined(SWOS_HOST_TEST)
#define SWOS_ON_IDF 0
#include <atomic>
#include <cstdio>
#include <functional>
#else
#define SWOS_ON_IDF 1
#include "esp_system.h"
#endif

namespace swos::rtos {

// See checks.hpp for the rationale. Implemented in src/panic.cpp.
//
// On the target this is [[noreturn]] (esp_system_abort). On the host
// build WITH a hook installed it RETURNS after recording, so unit tests
// can continue after an expected panic; without a hook it aborts.
#if SWOS_ON_IDF
[[noreturn]]
#endif
void panic(const char *what, const char *file, int line, const char *expr);

#if SWOS_ON_IDF == 0
// --- host test hooks -------------------------------------------------
namespace fake {
// Optional test hook; when unset, panic() prints and aborts.
extern std::function<void(const char *, const char *, int, const char *)> panic_hook;
// Number of panics since process start (tests usually expect 0).
extern std::atomic<int> panic_count;
} // namespace fake
#endif

} // namespace swos::rtos
