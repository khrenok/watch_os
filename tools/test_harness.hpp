// SPDX-License-Identifier: MIT
/*
 * tools/test_harness.hpp — shared assertion helpers for the per-module
 * host test binaries (OS, COM, MEM, IO, WDG).
 *
 * Mirrors the tiny framework inside components/swos_rtos/test: a CHECK
 * counter, an expect_panic() that records (and survives) a policy panic
 * via the host hook, and a summary helper. Compile with -DSWOS_HOST_TEST
 * and link the swos_rtos fake kernel + panic handler, see the per-module
 * test/Makefile.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <thread>

#include "swos/rtos/panic.hpp" // host hooks: fake::panic_hook, panic_count

namespace harness {

// Atomics: CHECK runs in spawned tasks too (stress suites), so the
// counters must tolerate concurrent increments under TSan.
inline std::atomic<int> g_failures{0};
inline std::atomic<int> g_checks{0};

// CHECK(cond): count the check, print failures with location.
#define CHECK(cond)                                                            \
    do {                                                                       \
        ::harness::g_checks.fetch_add(1, std::memory_order_relaxed);           \
        if (!(cond)) {                                                         \
            ::harness::g_failures.fetch_add(1, std::memory_order_relaxed);     \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);       \
        }                                                                      \
    } while (0)

// expect_panic(fn): run fn and require exactly one recorded panic.
// The hook swallows the panic so the process survives and the test can
// verify that misuse is actually caught (SWOS panic policy).
inline void expect_panic(const std::function<void()> &fn)
{
    const int before = ::swos::rtos::fake::panic_count.load();
    bool panicked = false;
    ::swos::rtos::fake::panic_hook =
        [&](const char *, const char *, int, const char *) { panicked = true; };
    fn();
    ::swos::rtos::fake::panic_hook = nullptr;
    ++g_checks;
    if (!panicked || ::swos::rtos::fake::panic_count.load() != before + 1) {
        ++g_failures;
        std::printf("  FAIL (expected a recorded panic)\n");
    }
}

// wait_until(pred): poll the predicate every millisecond, up to ~2 s.
// Returns the last predicate value. Host tests use it for cross-thread
// synchronization points without hard-coded sleeps.
template <typename Pred>
inline bool wait_until(Pred pred)
{
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!pred()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pred();
}

inline bool passed() { return g_failures.load() == 0; }

inline int summary(const char *suite)
{
    const int checks   = g_checks.load();
    const int failures = g_failures.load();
    std::printf("\n%s: %d checks, %d failures\n", suite, checks, failures);
    std::printf("%s\n", failures == 0 ? "ALL TESTS PASSED" : "TESTS FAILED");
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

} // namespace harness
