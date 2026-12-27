// SPDX-License-Identifier: MIT
/*
 * swos/rtos/task.hpp
 *
 * RAII wrapper around FreeRTOS tasks (jthread-like semantics).
 *
 * Ownership model:
 *  - Move-only handle; exactly one Task object owns one xTaskCreate handle
 *    plus one "done" semaphore used for joining.
 *  - The destructor JOINS: it blocks until the task body returns, then
 *    deletes the task. Like std::jthread, dropping a Task cannot leak a
 *    running task and cannot use a stale handle (the child never deletes
 *    itself; it parks and lets the owner reap it).
 *  - release() detaches a daemon task: the handle is forgotten, the body
 *    keeps running; used for system tasks that outlive their spawner.
 *
 * Shutdown protocol (why it is race-free):
 *    child body returns
 *      -> trampoline gives the Task's own "done" semaphore
 *         (counting; latched if the owner has not called join yet)
 *      -> vTaskSuspend(nullptr): the child parks and touches nothing
 *      -> owner (join or destructor) takes the semaphore, then
 *         vTaskDelete(child) reaps the suspended TCB.
 *  The only task that ever deletes the child is the owner, and only after
 *  the child is parked, so no use-after-free and no double-delete.
 */

#pragma once

#include <utility>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "swos/rtos/checks.hpp"
#include "swos/rtos/chrono.hpp"

namespace swos::rtos {

class Task final {
public:
    // SWOS priority bands. FreeRTOS numbers grow with urgency, so the enum
    // spells intent instead of raw numbers. Realtime is reserved for the
    // future Lua/WASM shell task and must not be used by drivers.
    enum class Prio : UBaseType_t {
        Idle     = tskIDLE_PRIORITY + 1,
        Low      = tskIDLE_PRIORITY + 2,
        Normal   = tskIDLE_PRIORITY + 3,
        High     = tskIDLE_PRIORITY + 4,
        Realtime = configMAX_PRIORITIES - 1,
    };

    // Stack size for typical C++ task bodies (RAII unwinding needs room).
    // ESP-IDF xTaskCreate takes the depth in BYTES, unlike vanilla FreeRTOS.
    static constexpr uint32_t kDefaultStack = 4096;

    // ------------------------------------------------------------------
    // Creation

    // spawn(): create and start a task running `fn`.
    // `Fn` is decayed: spawn accepts lvalue AND rvalue callables and
    // always boxes a movable copy. The callable is freed by the trampoline
    // before `fn` runs, so even if the owner moves/destroys the Task handle
    // while the body executes, the callable itself stays valid until it
    // returns.
    template <typename Fn,
              typename = std::enable_if_t<std::is_invocable_v<Fn>>>
    static Task spawn(const char *name, uint32_t stack_bytes, Prio prio, Fn &&fn)
    {
        using Body = std::decay_t<Fn>;
        // "done" semaphore: given once by the trampoline when the body
        // finishes. Created before xTaskCreate so the child can never race
        // the creation.
        SemaphoreHandle_t done = xSemaphoreCreateCounting(1, 0);
        SWOS_CHECK(done);

        Task t;
        t.done_ = done;
        auto *box = new Box<Body>{std::forward<Fn>(fn), done};
        SWOS_CHECK(xTaskCreate(&Task::trampoline<Body>, name,
                               stack_bytes, box,
                               static_cast<UBaseType_t>(prio), &t.handle_));
        return t;
    }

    // Non-owning view of the currently running task. join()/release() are
    // no-ops on it; useful for name/introspection from inside a body.
    static Task current()
    {
        Task t;
        t.handle_ = xTaskGetCurrentTaskHandle();
        t.borrowed_ = true;
        return t;
    }

    // ------------------------------------------------------------------
    // Ownership (move-only)

    Task(Task &&other) noexcept
        : handle_(std::exchange(other.handle_, nullptr)),
          done_(std::exchange(other.done_, nullptr)),
          borrowed_(std::exchange(other.borrowed_, false)) {}

    Task &operator=(Task &&other) noexcept
    {
        if (this != &other) {
            reap(); // join the previous owned task, if any
            handle_   = std::exchange(other.handle_, nullptr);
            done_     = std::exchange(other.done_, nullptr);
            borrowed_ = std::exchange(other.borrowed_, false);
        }
        return *this;
    }

    Task(const Task &) = delete;
    Task &operator=(const Task &) = delete;

    // jthread semantics: destruction waits for the body to finish and then
    // frees the kernel objects. For daemon tasks call release() beforehand.
    ~Task() { reap(); }

    // ------------------------------------------------------------------
    // Shutdown / lifecycle

    // join(): block until the task body has returned, then delete the task.
    // Safe to call exactly once; afterwards the handle is empty.
    void join()
    {
        if (handle_ == nullptr || borrowed_) {
            return;
        }
        // Wait for the trampoline's "done" give. Latched, so this also
        // works if the body finished long before join() was called.
        SWOS_CHECK(xSemaphoreTake(done_, portMAX_DELAY));
        // The child is parked now; it will never touch kernel or C++ state
        // again, so the owner is the only one left to delete it.
        vTaskDelete(handle_);
        forget();
    }

    // release(): detach a daemon task. The body keeps running; both the
    // task handle and the "done" semaphore are deliberately leaked,
    // because after the body finishes the trampoline still gives `done`
    // once — deleting it here would be a use-after-free. Cost: one
    // counting semaphore per daemon task, reclaimed at reboot. This is
    // the escape hatch for tasks that must outlive their spawner, e.g.
    // started in app_main and stopped only by reboot.
    void release()
    {
        if (handle_ == nullptr || borrowed_) {
            return;
        }
        handle_ = nullptr;
        done_ = nullptr; // leaked on purpose, see above
    }

    // request_stop(): kick the task out of a timed block so it can observe
    // a stop flag / empty-queue condition. FreeRTOS has no per-task stop
    // flag; SWOS tasks stop via their queues/event groups (see queue.hpp).
    void request_stop() const
    {
        if (handle_ != nullptr) {
            xTaskAbortDelay(handle_);
        }
    }

    // park(): suspend the CURRENT task forever; never returns. Call from
    // inside a task body (typically app_main's main task) that must keep
    // its stack frame alive because daemon tasks capture it by reference.
    // The suspended task is never deleted, so the frame stays valid.
    static void park()
    {
        vTaskSuspend(nullptr);
        // The kernel never resumes a self-suspended task. If a port ever
        // violates that, trap here instead of returning to the caller:
        // after park() no stack state is guaranteed to be valid.
        panic("park() returned", __FILE__, __LINE__, "vTaskSuspend(nullptr)");
        for (;;) { } // host build: panic() may return; spin instead
    }

    // ------------------------------------------------------------------
    // Introspection

    TaskHandle_t raw_handle() const { return handle_; }
    explicit operator bool() const { return handle_ != nullptr; }

    // Minimum free stack during the task's lifetime, in bytes
    // (ESP-IDF reports uxTaskGetStackHighWaterMark in bytes).
    uint32_t stack_high_water() const
    {
        return handle_ ? uxTaskGetStackHighWaterMark(handle_) : 0;
    }

    // Kernel-visible name (debug output only).
    const char *name() const { return handle_ ? pcTaskGetName(handle_) : ""; }

    // ------------------------------------------------------------------
private:
    Task() = default;

    // Common tail of join() and the destructor.
    void reap()
    {
        if (handle_ != nullptr && !borrowed_) {
            join();
        } else {
            forget();
        }
    }

    // Drop ownership without touching the task (after join or release).
    void forget()
    {
        if (done_ != nullptr) {
            vSemaphoreDelete(done_);
        }
        handle_ = nullptr;
        done_ = nullptr;
    }

    // Runs `fn`, signals completion, parks until the owner deletes the task.
    template <typename Body>
    static void trampoline(void *arg)
    {
        auto *box = static_cast<Box<Body> *>(arg);
        Body fn = std::move(box->fn);
        SemaphoreHandle_t done = box->done;
        delete box;

        fn(); // task body; exceptions are disabled by policy

        // Tell the owner "the body is done". The give is latched for a
        // later join(), and harmless if the owner released the task.
        xSemaphoreGive(done);
        // Park forever: no kernel or C++ object is touched after this point.
        vTaskSuspend(nullptr);
    }

    template <typename Fn>
    struct Box {
        Fn fn;
        SemaphoreHandle_t done;
    };

    TaskHandle_t      handle_   = nullptr;
    SemaphoreHandle_t done_     = nullptr;
    bool              borrowed_ = false;
};

} // namespace swos::rtos
