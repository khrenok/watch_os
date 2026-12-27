// SPDX-License-Identifier: MIT
/*
 * swos/os/reboot.hpp
 *
 * Reboot request + reason bookkeeping.
 *
 * On the target this ends in esp_restart(). The reason is currently
 * kept in RAM only — persistence across resets (NVS / RTC slow memory)
 * is planned as part of the storage module in a later stage; the API
 * shape is final, only the storage backend will change.
 *
 * On the host a request never exits: it bumps a counter so unit tests
 * can assert "this code path would have rebooted".
 */

#pragma once

#include <cstdint>

#include "swos/rtos/panic.hpp" // SWOS_ON_IDF

#if SWOS_ON_IDF
#include "esp_system.h"
#else
#include <atomic>
#endif

namespace swos::os {

enum class RebootReason : std::uint8_t {
    Unknown,     // no reason recorded yet (not persisted today)
    PowerOn,     // cold boot
    User,        // user-visible restart (menu action, OTA)
    Watchdog,    // supervision detected a dead/starved task
    InitFailure, // bringup failed (see panic logs)
    Runtime,     // runtime error path (see panic logs)
};

inline const char *reason_name(RebootReason r)
{
    switch (r) {
    case RebootReason::PowerOn:     return "power-on";
    case RebootReason::User:        return "user";
    case RebootReason::Watchdog:    return "watchdog";
    case RebootReason::InitFailure: return "init-failure";
    case RebootReason::Runtime:     return "runtime";
    default:                        return "unknown";
    }
}

#if SWOS_ON_IDF

// request_reboot(): reset the SoC. The reason travels to the crash log
// only until NVS-backed persistence lands (TODO(stage: storage)).
inline void request_reboot(RebootReason r)
{
    (void)r;
    esp_restart();
}

inline RebootReason last_reboot_reason()
{
    return RebootReason::Unknown; // TODO(stage: storage) read from NVS
}

#else // host build: record, never exit

namespace fake {
inline std::atomic<int> reboot_count{0};
inline std::atomic<int> last_reason{static_cast<int>(RebootReason::Unknown)};
} // namespace fake

inline void request_reboot(RebootReason r)
{
    fake::last_reason.store(static_cast<int>(r), std::memory_order_relaxed);
    fake::reboot_count.fetch_add(1, std::memory_order_relaxed);
}

inline RebootReason last_reboot_reason()
{
    return static_cast<RebootReason>(
        fake::last_reason.load(std::memory_order_relaxed));
}

#endif

} // namespace swos::os
