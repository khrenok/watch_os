// SPDX-License-Identifier: MIT
/*
 * freertos_fake_internal.hpp — shared helpers for the fake kernel .cpp files.
 * Not installed; host test build only.
 */

#pragma once

#include "freertos/FreeRTOS.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

// ---------------------------------------------------------------------------
// wait helper: portMAX_DELAY means "no deadline", 0 means "poll once".
// Returns the predicate result at deadline (true = satisfied).
template <typename Pred>
inline bool fake_cv_wait(std::condition_variable &cv,
                         std::unique_lock<std::mutex> &lk,
                         Pred pred, TickType_t ticks)
{
    if (ticks == portMAX_DELAY) {
        cv.wait(lk, pred);
        return true;
    }
    if (ticks == 0) {
        return pred();
    }
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(ticks);
    while (!pred()) {
        if (cv.wait_until(lk, deadline) == std::cv_status::timeout) {
            return pred();
        }
    }
    return true;
}
