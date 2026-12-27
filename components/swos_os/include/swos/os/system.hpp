// SPDX-License-Identifier: MIT
/*
 * swos/os/system.hpp
 *
 * System: ordered module registry + lifecycle driver. This is SWOS's
 * take on the AUTOSAR "OS" duties that live above scheduling itself:
 * startup/shutdown sequencing and supervision bookkeeping.
 *
 *     auto &sys = swos::os::System::instance();
 *     sys.register_module(com);
 *     sys.register_module(ui);
 *     sys.bringup();    // init all, then start all, in registration order
 *     ...
 *     sys.shutdown();   // stop all, in reverse order
 *
 * System objects can also be created directly — unit tests use one per
 * scenario; instance() is just the conventional singleton for firmware.
 *
 * Task registry: modules may publish their tasks for stack supervision
 * (health monitoring, watchdog data). Entries borrow the Task handle;
 * the owner keeps the object alive (unregister in stop(), or rely on
 * shutdown() clearing the table).
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <cstddef>

#include "swos/rtos/checks.hpp"
#include "swos/rtos/chrono.hpp"
#include "swos/rtos/mutex.hpp"
#include "swos/rtos/task.hpp"

#include "swos/os/module.hpp"

namespace swos::os {

class System final {
public:
    static constexpr std::size_t kMaxModules = 12;
    static constexpr std::size_t kMaxTasks   = 12;

    enum class State : std::uint8_t {
        Constructed, // modules may register
        Initialized, // bringup() completed the init phase
        Running,     // all modules started
        Stopped,     // shutdown() completed
    };

    System() = default;
    ~System() = default;
    System(const System &) = delete;
    System &operator=(const System &) = delete;

    // The conventional firmware singleton. Constructed on first use;
    // first use must happen in a single task (typically app_main)
    // before fan-out starts touching it.
    static System &instance()
    {
        static System sys;
        return sys;
    }

    // ------------------------------------------------------------------
    // Module registry

    // register_module(): wire a module into the bring-up sequence.
    // Must run before bringup(). A wrong state, a full registry or a
    // duplicate name is a configuration error -> panic (and a safe
    // no-op return afterwards, so host tests can continue).
    void register_module(Module &m)
    {
        auto guard = mutex_.lock_guard();
        if (state_.load(std::memory_order_relaxed) != State::Constructed) {
            SWOS_CHECK_MSG(false, "register_module() outside the Constructed state");
            return;
        }
        if (count_ >= kMaxModules) {
            SWOS_CHECK_MSG(false, "module registry overflow");
            return;
        }
        if (find_locked(m.name()) != nullptr) {
            SWOS_CHECK_MSG(false, "duplicate module name");
            return;
        }
        modules_[count_++] = &m;
    }

    // bringup(): init every module in registration order, then start
    // every module in the same order. After this call the system runs.
    // Not resumable after a partial failure: by policy that ends in a
    // reboot, and System is intentionally not reusable after it.
    void bringup()
    {
        {
            auto guard = mutex_.lock_guard();
            if (state_.load(std::memory_order_relaxed) != State::Constructed) {
                SWOS_CHECK_MSG(false, "bringup() from a wrong state");
                return;
            }
        }
        for (std::size_t i = 0; i < count_; ++i) {
            modules_[i]->init();
        }
        {
            auto guard = mutex_.lock_guard();
            state_.store(State::Initialized, std::memory_order_relaxed);
        }
        for (std::size_t i = 0; i < count_; ++i) {
            modules_[i]->start();
        }
        started_at_.store(rtos::now_ms(), std::memory_order_relaxed);
        started_.store(true, std::memory_order_release);
        state_.store(State::Running, std::memory_order_relaxed);
    }

    // shutdown(): stop every module in reverse registration order.
    // All tasks are expected to be joined by their modules' stop().
    void shutdown()
    {
        {
            auto guard = mutex_.lock_guard();
            if (state_.load(std::memory_order_relaxed) != State::Running) {
                SWOS_CHECK_MSG(false, "shutdown() from a wrong state");
                return;
            }
        }
        for (std::size_t i = count_; i-- > 0;) {
            modules_[i]->stop();
        }
        auto guard = mutex_.lock_guard();
        task_count_ = 0; // task entries die with the tasks they described
        state_.store(State::Stopped, std::memory_order_relaxed);
    }

    // ------------------------------------------------------------------
    // Introspection

    State state() const { return state_.load(std::memory_order_relaxed); }

    const char *state_name() const
    {
        switch (state()) {
        case State::Constructed: return "constructed";
        case State::Initialized: return "initialized";
        case State::Running:    return "running";
        case State::Stopped:    return "stopped";
        }
        return "?";
    }

    std::size_t module_count() const
    {
        auto guard = mutex_.lock_guard();
        return count_;
    }

    // find(): registered module by name, or nullptr.
    const Module *find(const char *name) const
    {
        auto guard = mutex_.lock_guard();
        return find_locked(name);
    }

    // uptime(): milliseconds since bringup() finished (0 before that).
    // Wrap-safe unsigned subtraction; ~49.7 days before wrap.
    rtos::Millis uptime() const
    {
        if (!started_.load(std::memory_order_acquire)) {
            return 0;
        }
        return rtos::now_ms() - started_at_.load(std::memory_order_relaxed);
    }

    // ------------------------------------------------------------------
    // Task registry (stack supervision)

    void register_task(const char *name, const rtos::Task *t)
    {
        auto guard = mutex_.lock_guard();
        for (std::size_t i = 0; i < task_count_; ++i) {
            if (std::strcmp(tasks_[i].name, name) == 0) {
                tasks_[i].task = t; // re-register under the same name
                return;
            }
        }
        if (task_count_ >= kMaxTasks) {
            SWOS_CHECK_MSG(false, "task registry overflow");
            return;
        }
        tasks_[task_count_++] = TaskEntry{name, t};
    }

    void unregister_task(const char *name)
    {
        auto guard = mutex_.lock_guard();
        for (std::size_t i = 0; i < task_count_; ++i) {
            if (std::strcmp(tasks_[i].name, name) == 0) {
                tasks_[i] = tasks_[--task_count_]; // swap with last
                return;
            }
        }
    }

    // for_each_task(): call cb(name, stack_high_water_bytes, ctx) for
    // every registered task with a live handle. Read-only snapshot;
    // safe to call while modules are running.
    void for_each_task(void (*cb)(const char *, std::uint32_t, void *),
                       void *ctx) const
    {
        auto guard = mutex_.lock_guard();
        for (std::size_t i = 0; i < task_count_; ++i) {
            const rtos::Task *t = tasks_[i].task;
            if (t != nullptr && *t) {
                cb(tasks_[i].name, t->stack_high_water(), ctx);
            }
        }
    }

    // min_stack_bytes(): smallest stack high-water mark among live
    // registered tasks; kNoTasks when the table is empty. Health checks
    // compare this against a per-project minimum.
    static constexpr std::uint32_t kNoTasks = 0;
    std::uint32_t min_stack_bytes() const
    {
        std::uint32_t min = 0xFFFFFFFFU;
        auto guard = mutex_.lock_guard();
        for (std::size_t i = 0; i < task_count_; ++i) {
            const rtos::Task *t = tasks_[i].task;
            if (t != nullptr && *t) {
                const std::uint32_t hw = t->stack_high_water();
                if (hw < min) {
                    min = hw;
                }
            }
        }
        return min == 0xFFFFFFFFU ? kNoTasks : min;
    }

private:
    const Module *find_locked(const char *name) const
    {
        for (std::size_t i = 0; i < count_; ++i) {
            if (std::strcmp(modules_[i]->name(), name) == 0) {
                return modules_[i];
            }
        }
        return nullptr;
    }

    struct TaskEntry {
        const char      *name;
        const rtos::Task *task;
    };

    mutable rtos::Mutex     mutex_; // guards both tables
    Module                 *modules_[kMaxModules] = {};
    std::size_t             count_ = 0;
    std::atomic<State>      state_{State::Constructed};
    std::atomic<rtos::Millis> started_at_{0};
    std::atomic<bool>       started_{false};
    TaskEntry               tasks_[kMaxTasks] = {};
    std::size_t             task_count_ = 0;
};

} // namespace swos::os
