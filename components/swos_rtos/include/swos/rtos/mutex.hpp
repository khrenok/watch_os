// SPDX-License-Identifier: MIT
/*
 * swos/rtos/mutex.hpp
 *
 * RAII mutex (FreeRTOS xSemaphoreCreateMutex) with std::lock_guard-style
 * locking and timeouts.
 *
 * FreeRTOS mutexes are recursive-capable only if created via the special
 * recursive constructor; the default here is a NON-recursive mutex, which
 * is what 99% of SWOS code wants (accidental recursion should panic, not
 * silently deadlock). For genuinely recursive sections use RecursiveMutex.
 *
 * ISRs must not touch mutexes at all (kernel rule); the ISR-safe primitive
 * is the semaphore or the queue, see semaphore.hpp.
 */

#pragma once

#include <utility>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "swos/rtos/checks.hpp"
#include "swos/rtos/chrono.hpp"

namespace swos::rtos {

// ScopedLock: RAII unlock-on-scope-exit for any mutex-like handle.
// Movable (factories return it), never copyable. An engaged guard owns
// the mutex; a disengaged one (from a timed attempt) owns nothing.
class ScopedLock final {
public:
    ScopedLock() = default;
    explicit ScopedLock(SemaphoreHandle_t h) : h_(h) {}

    ScopedLock(ScopedLock &&o) noexcept : h_(std::exchange(o.h_, nullptr)) {}

    ScopedLock &operator=(ScopedLock &&o) noexcept
    {
        if (this != &o) {
            release();
            h_ = std::exchange(o.h_, nullptr);
        }
        return *this;
    }

    ScopedLock(const ScopedLock &) = delete;
    ScopedLock &operator=(const ScopedLock &) = delete;

    ~ScopedLock() { release(); }

    explicit operator bool() const { return h_ != nullptr; }

private:
    void release()
    {
        if (h_ != nullptr) {
            xSemaphoreGive(h_);
            h_ = nullptr;
        }
    }

    SemaphoreHandle_t h_ = nullptr;
};

class Mutex final {
public:
    Mutex()
    {
        handle_ = xSemaphoreCreateMutex();
        SWOS_CHECK(handle_);
    }

    ~Mutex() { vSemaphoreDelete(handle_); }

    Mutex(const Mutex &) = delete;
    Mutex &operator=(const Mutex &) = delete;

    // lock(): block up to `timeout_ms`. Returns false on timeout WITHOUT
    // panicking: contention with a timeout is a normal, recoverable
    // situation, unlike a failed constructor.
    bool lock(Millis timeout = kForever)
    {
        return xSemaphoreTake(handle_, to_ticks(timeout)) == pdTRUE;
    }

    void unlock() { SWOS_CHECK(xSemaphoreGive(handle_)); }

    // lock_guard(): RAII scope lock with blocking take.
    [[nodiscard]] ScopedLock lock_guard()
    {
        SWOS_CHECK_MSG(lock(kForever), "mutex lock_guard deadlocked");
        return ScopedLock{handle_};
    }

    // Timed RAII lock: disengaged guard on timeout.
    [[nodiscard]] ScopedLock try_lock_for(Millis timeout)
    {
        if (lock(timeout)) {
            return ScopedLock{handle_};
        }
        return ScopedLock{};
    }

    SemaphoreHandle_t raw_handle() const { return handle_; }

private:
    SemaphoreHandle_t handle_;
};

// RecursiveMutex: for legacy code that really needs to re-enter.
// Prefer restructuring code instead; kept because some AUTOSAR-like
// modules legitimately re-enter their own setters from callbacks.
class RecursiveMutex final {
public:
    RecursiveMutex()
    {
        handle_ = xSemaphoreCreateRecursiveMutex();
        SWOS_CHECK(handle_);
    }

    ~RecursiveMutex() { vSemaphoreDelete(handle_); }

    RecursiveMutex(const RecursiveMutex &) = delete;
    RecursiveMutex &operator=(const RecursiveMutex &) = delete;

    bool lock(Millis timeout = kForever)
    {
        return xSemaphoreTakeRecursive(handle_, to_ticks(timeout)) == pdTRUE;
    }

    void unlock() { SWOS_CHECK(xSemaphoreGiveRecursive(handle_)); }

private:
    SemaphoreHandle_t handle_;
};

} // namespace swos::rtos
