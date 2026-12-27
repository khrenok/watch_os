// SPDX-License-Identifier: MIT
/*
 * swos/wdg/supervisor.hpp
 *
 * Wdg: software supervision of named checkpoints — the AUTOSAR
 * watchdog pattern adapted to a single-core FreeRTOS watch.
 *
 *   swos::wdg::Wdg wdg{on_miss, this};          // miss -> reboot hook
 *   auto *ckpt = wdg.register_checkpoint("sensor", 1000);
 *   wdg.start();                                 // monitor scans every 50 ms
 *   // the supervised task:
 *   for (;;) { work(); ckpt->hit(); ... }
 *
 * Contract per checkpoint:
 *  - hit() at least once per period_ms (atomic store; ISR-usable);
 *  - a checkpoint is "missed" when no hit arrived within
 *    period + grace, where grace = grace_ms if non-zero, else one
 *    extra period (i.e. two periods total by default — one missed
 *    beat is noise, two is a hang);
 *  - each miss is reported ONCE (latched); a later hit() re-arms the
 *    checkpoint and clears the latch;
 *  - misses are reported to the handler in the MONITOR task context
 *    — keep it fast: log + os::request_reboot() is the intended body.
 *
 * No handler installed? A miss is a fatal configuration error — panic.
 *
 * This stage is pure software supervision (task watchdog/RTC WDT
 * integration lands with the BSP stage); the API is final.
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "swos/rtos/checks.hpp"
#include "swos/rtos/chrono.hpp"
#include "swos/rtos/panic.hpp"
#include "swos/rtos/task.hpp"

namespace swos::wdg {

class Wdg;

// Checkpoint: borrowed handle owned by a Wdg slot (stable address).
class Checkpoint final {
public:
    // hit(): "I am alive". ISR-safe (relaxed atomic stores).
    void hit()
    {
        last_hit_.store(rtos::now_ms(), std::memory_order_relaxed);
        missed_.store(false, std::memory_order_relaxed); // re-arm on recovery
    }

    rtos::Millis last_hit_ms() const
    {
        return last_hit_.load(std::memory_order_relaxed);
    }

    bool missed() const { return missed_.load(std::memory_order_relaxed); }

    const char *name() const { return name_; }

private:
    friend class Wdg;
    Checkpoint() = default;

    const char             *name_ = "";
    rtos::Millis            period_ms_ = 0;
    std::atomic<rtos::Millis> last_hit_{0};
    std::atomic<bool>       missed_{false};
};

class Wdg final {
public:
    static constexpr std::size_t kMaxCheckpoints = 8;
    static constexpr rtos::Millis kDefaultScanMs = 50;

    // MissHandler: called once per latched miss, monitor context.
    using MissHandler = void (*)(const char *checkpoint_name, void *ctx);

    explicit Wdg(MissHandler handler = nullptr, void *ctx = nullptr,
                 rtos::Millis grace_ms = 0)
        : handler_(handler), ctx_(ctx), grace_ms_(grace_ms)
    {
    }

    ~Wdg() { stop(); }

    Wdg(const Wdg &) = delete;
    Wdg &operator=(const Wdg &) = delete;
    Wdg(Wdg &&) = delete; // Checkpoint addresses are handed out
    Wdg &operator=(Wdg &&) = delete;

    // register_checkpoint(): add a supervised slot. Init-time only:
    // registering while the monitor runs is a config error (the new
    // checkpoint's first grace window would be scanned mid-cycle).
    // Arms immediately. Nullptr = rejected (table full / wrong state);
    // the caller checks or panics by policy.
    Checkpoint *register_checkpoint(const char *name, rtos::Millis period_ms)
    {
        if (running_.load(std::memory_order_acquire)) {
            SWOS_CHECK_MSG(false,
                           "register_checkpoint() while the watchdog runs");
            return nullptr;
        }
        if (count_ >= kMaxCheckpoints) {
            SWOS_CHECK_MSG(false, "watchdog checkpoint table overflow");
            return nullptr;
        }
        Checkpoint &c = slots_[count_++];
        c.name_ = name;
        c.period_ms_ = period_ms;
        c.hit(); // armed at registration
        return &c;
    }

    // start(): spawn the monitor task; re-arms every checkpoint.
    // Idempotent (false if already running).
    bool start(rtos::Millis scan_period_ms = kDefaultScanMs)
    {
        if (running_.exchange(true, std::memory_order_acq_rel)) {
            return false;
        }
        for (std::size_t i = 0; i < count_; ++i) {
            slots_[i].hit(); // fresh grace window from now
        }
        monitor_ = std::make_unique<rtos::Task>(rtos::Task::spawn(
            "wdg_monitor", rtos::Task::kDefaultStack, rtos::Task::Prio::High,
            [this, scan_period_ms] {
                while (running_.load(std::memory_order_acquire)) {
                    rtos::sleep_ms(scan_period_ms);
                    scan();
                }
            }));
        return true;
    }

    // stop(): request exit and join the monitor.
    void stop()
    {
        if (!running_.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        monitor_.reset();
    }

    bool is_running() const
    {
        return running_.load(std::memory_order_acquire);
    }

    std::size_t checkpoint_count() const { return count_; }

    const char *last_miss_name() const { return last_miss_; }

    // scan(): one supervision pass. Public so tests drive it
    // deterministically; the monitor task calls it periodically.
    void scan()
    {
        const rtos::Millis now = rtos::now_ms();
        for (std::size_t i = 0; i < count_; ++i) {
            Checkpoint &c = slots_[i];
            const rtos::Millis grace =
                grace_ms_ != 0 ? grace_ms_ : c.period_ms_;
            if (now - c.last_hit_ms() > c.period_ms_ + grace) {
                if (!c.missed_.exchange(true, std::memory_order_acq_rel)) {
                    last_miss_ = c.name_;
                    if (handler_ != nullptr) {
                        handler_(c.name_, ctx_);
                    } else {
                        // No handler: fatal configuration error.
                        swos::rtos::panic("watchdog miss without a handler",
                                          __FILE__, __LINE__, c.name_);
                    }
                }
            }
        }
    }

private:
    Checkpoint slots_[kMaxCheckpoints];
    std::size_t count_ = 0;
    std::unique_ptr<rtos::Task> monitor_;
    std::atomic<bool> running_{false};
    MissHandler  handler_;
    void        *ctx_;
    rtos::Millis grace_ms_;
    const char  *last_miss_ = nullptr;
};

} // namespace swos::wdg
