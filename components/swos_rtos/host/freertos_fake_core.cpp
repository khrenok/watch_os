// SPDX-License-Identifier: MIT
/*
 * freertos_fake_core.cpp — ticker, counters, tasks, critical sections.
 * See freertos/FreeRTOS.h for the overall design.
 */

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos_fake_internal.hpp"

#include <string>

// ---------------------------------------------------------------------------
// Counters + ticker. In an anonymous namespace, exposed via fake_kernel::.
namespace fake_kernel {
namespace {

struct Counters {
    std::atomic<std::uint64_t> tasks_c{0}, tasks_d{0};
    std::atomic<std::uint64_t> queues_c{0}, queues_d{0};
    std::atomic<std::uint64_t> sems_c{0}, sems_d{0};
    std::atomic<std::uint64_t> events_c{0}, events_d{0};
    std::atomic<std::uint64_t> timers_c{0}, timers_d{0};
};
Counters g_counters;

std::atomic<TickType_t> g_tick{0};
std::once_flag          g_init_once;

void tick_worker()
{
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        g_tick.fetch_add(1, std::memory_order_relaxed);
    }
}

} // namespace

TickType_t current_tick()
{
    return g_tick.load(std::memory_order_relaxed);
}

void ensure_init()
{
    std::call_once(g_init_once, [] { std::thread(tick_worker).detach(); });
}

void note_task_created()        { g_counters.tasks_c++; }
void note_task_deleted()        { g_counters.tasks_d++; }
void note_queue_created()       { g_counters.queues_c++; }
void note_queue_deleted()       { g_counters.queues_d++; }
void note_sem_created()         { g_counters.sems_c++; }
void note_sem_deleted()         { g_counters.sems_d++; }
void note_event_group_created() { g_counters.events_c++; }
void note_event_group_deleted() { g_counters.events_d++; }
void note_timer_created()       { g_counters.timers_c++; }
void note_timer_deleted()       { g_counters.timers_d++; }

std::uint64_t tasks_created()        { return g_counters.tasks_c.load(); }
std::uint64_t tasks_deleted()        { return g_counters.tasks_d.load(); }
std::uint64_t queues_created()       { return g_counters.queues_c.load(); }
std::uint64_t queues_deleted()       { return g_counters.queues_d.load(); }
std::uint64_t semaphores_created()   { return g_counters.sems_c.load(); }
std::uint64_t semaphores_deleted()   { return g_counters.sems_d.load(); }
std::uint64_t event_groups_created() { return g_counters.events_c.load(); }
std::uint64_t event_groups_deleted() { return g_counters.events_d.load(); }
std::uint64_t timers_created()       { return g_counters.timers_c.load(); }
std::uint64_t timers_deleted()       { return g_counters.timers_d.load(); }

void enter_critical(portMUX_TYPE *mux) { mux->mtx.lock(); }
void exit_critical(portMUX_TYPE *mux)  { mux->mtx.unlock(); }

} // namespace fake_kernel

// ---------------------------------------------------------------------------
// Tasks
struct FakeTask {
    std::thread             thread;
    std::string             name;
    UBaseType_t             prio         = 0;
    std::uint32_t           stack_bytes  = 0;
    std::mutex              park_mtx;
    std::condition_variable park_cv;
    bool                    park_requested = false; // owner asked to reap
    std::atomic<bool>       body_done{false};
};

// Identity of the running fake task. Real FreeRTOS has no "null task":
// every thread of execution IS a task (app_main runs in the main task).
// The fake mirrors that: any thread that asks gets a lazily-created
// ambient identity, unique per OS thread, so code that distinguishes
// callers by handle (the syscall gate) behaves the same on host and
// target. Threads created via xTaskCreate replace the ambient identity
// with their real FakeTask.
static thread_local FakeTask *t_self = nullptr;

namespace {
// Ambient identity: one FakeTask-shaped stub per OS thread that asks
// without owning a spawned task. Never deleted; test binaries are
// short-lived. Registered in a list for leak audits to skip.
std::mutex g_ambient_mtx;
FakeTask *g_ambient_head = nullptr;

FakeTask *ambient_identity()
{
    static thread_local FakeTask *mine = [] {
        auto *t = new FakeTask;
        t->name = "ambient";
        {
            std::lock_guard<std::mutex> lk(g_ambient_mtx);
            g_ambient_head = t; // diagnostic registry, never unwound
        }
        return t;
    }();
    return mine;
}
} // namespace

TickType_t xTaskGetTickCount()
{
    // Ticks are driven by the fake_kernel ticker; the tests do not need
    // real-time precision, only monotonic growth.
    fake_kernel::ensure_init();
    return fake_kernel::current_tick();
}
BaseType_t xTaskCreate(TaskFunction_t fn, const char *name,
                       std::uint32_t stack_depth, void *arg,
                       UBaseType_t prio, TaskHandle_t *created)
{
    fake_kernel::ensure_init();
    auto *t = new FakeTask;
    t->name        = name ? name : "";
    t->prio        = prio;
    t->stack_bytes = stack_depth;
    // No try/catch here: the whole project builds with -fno-exceptions.
    // If std::thread construction fails, the process dies loudly —
    // acceptable for a host test kernel.
    t->thread = std::thread([t, fn, arg] {
        t_self = t;
        fn(arg); // task body; wrapper trampolines never throw
        t->body_done.store(true);
        // Park forever, mirroring the real kernel where a finished
        // task's TCB lives until the owner deletes it. The owner's
        // vTaskDelete sets park_requested and joins.
        std::unique_lock<std::mutex> lk(t->park_mtx);
        t->park_cv.wait(lk, [&] { return t->park_requested; });
    });
    if (created) {
        *created = t;
    }
    fake_kernel::note_task_created();
    return pdPASS;
}

void vTaskDelete(TaskHandle_t t)
{
    if (t == nullptr || t == t_self) {
        // Self-delete (real API never returns; the fake parks instead).
        FakeTask *self = (t == nullptr) ? t_self : t;
        if (self != nullptr) {
            std::lock_guard<std::mutex> lk(self->park_mtx);
            self->park_requested = true;
            self->park_cv.notify_all();
        }
        return;
    }
    // Owner reaping another task. If the body still runs, setting
    // park_requested first lets it park cleanly; join then returns.
    {
        std::lock_guard<std::mutex> lk(t->park_mtx);
        t->park_requested = true;
        t->park_cv.notify_all();
    }
    if (t->thread.joinable()) {
        t->thread.join();
    }
    delete t;
    fake_kernel::note_task_deleted();
}

void vTaskSuspend(TaskHandle_t t)
{
    // Only self-suspend is supported (SWOS uses it from park() and the
    // spawn trampoline). The wait is broken ONLY by vTaskDelete from the
    // owner — mirroring the real kernel, where a suspended task's TCB can
    // be freed by another task at any time. Nobody else wakes it, so for
    // a task nobody deletes this is a true suspend-forever.
    FakeTask *self = (t == nullptr) ? t_self : ((t == t_self) ? t : nullptr);
    if (self == nullptr) {
        return;
    }
    std::unique_lock<std::mutex> lk(self->park_mtx);
    self->park_cv.wait(lk, [&] { return self->park_requested; });
}

void vTaskDelay(TickType_t ticks)
{
    if (ticks == portMAX_DELAY) {
        // Forever sleep: park this thread until process exit. Used by no
        // SWOS code path, but kept to avoid a surprising CPU spin.
        std::this_thread::sleep_for(std::chrono::hours(24));
        return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(ticks));
}

TaskHandle_t xTaskGetCurrentTaskHandle()
{
    if (t_self == nullptr) {
        return ambient_identity(); // main thread / raw std::thread
    }
    return t_self;
}

BaseType_t xTaskAbortDelay(TaskHandle_t)
{
    // No-op on host: threads wake naturally; stop semantics travel via
    // queues/event groups, not abort.
    return pdPASS;
}

std::uint32_t uxTaskGetStackHighWaterMark(TaskHandle_t)
{
    return 512; // constant; wrapper tests only check the call compiles
}

const char *pcTaskGetName(TaskHandle_t t)
{
    static const std::string empty;
    return t ? t->name.c_str() : empty.c_str();
}
