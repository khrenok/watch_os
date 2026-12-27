// SPDX-License-Identifier: MIT
/*
 * freertos_fake_event_timer.cpp — event groups and software timers.
 * See freertos/FreeRTOS.h for the overall design.
 */

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/timers.h"
#include "freertos_fake_internal.hpp"

#include <string>

// ---------------------------------------------------------------------------
// Event groups
struct FakeEventGroup {
    EventBits_t bits = 0;
    std::mutex mtx;
    std::condition_variable cv;
};

EventGroupHandle_t xEventGroupCreate()
{
    fake_kernel::ensure_init();
    fake_kernel::note_event_group_created();
    return new FakeEventGroup;
}

void vEventGroupDelete(EventGroupHandle_t g)
{
    if (g) {
        fake_kernel::note_event_group_deleted();
        delete g;
    }
}

EventBits_t xEventGroupSetBits(EventGroupHandle_t g, EventBits_t bits)
{
    std::lock_guard<std::mutex> lk(g->mtx);
    g->bits |= bits;
    g->cv.notify_all(); // wake waiters of Any and All kinds
    return g->bits;
}

BaseType_t xEventGroupSetBitsFromISR(EventGroupHandle_t g, EventBits_t bits,
                                     BaseType_t *woken)
{
    // The real kernel queues a command to the timer task; the fake applies
    // it immediately and reports "no yield needed".
    xEventGroupSetBits(g, bits);
    if (woken) {
        *woken = pdFALSE;
    }
    return pdPASS;
}

EventBits_t xEventGroupClearBits(EventGroupHandle_t g, EventBits_t bits)
{
    std::lock_guard<std::mutex> lk(g->mtx);
    const EventBits_t prev = g->bits;
    g->bits &= ~bits;
    return prev;
}

BaseType_t xEventGroupClearBitsFromISR(EventGroupHandle_t g, EventBits_t bits,
                                      BaseType_t *woken)
{
    xEventGroupClearBits(g, bits);
    if (woken) {
        *woken = pdFALSE;
    }
    return pdPASS;
}

EventBits_t xEventGroupWaitBits(EventGroupHandle_t g, EventBits_t bits,
                                 BaseType_t clear_on_exit, BaseType_t wait_all,
                                 TickType_t ticks)
{
    std::unique_lock<std::mutex> lk(g->mtx);
    const auto satisfied = [&] {
        if (wait_all) {
            return (g->bits & bits) == bits;
        }
        return (g->bits & bits) != 0;
    };
    if (!fake_cv_wait(g->cv, lk, satisfied, ticks)) {
        return g->bits; // timeout: current bits, nothing cleared
    }
    const EventBits_t out = g->bits;
    if (clear_on_exit) {
        g->bits &= ~bits;
    }
    return out;
}

EventBits_t xEventGroupGetBits(EventGroupHandle_t g)
{
    std::lock_guard<std::mutex> lk(g->mtx);
    return g->bits;
}

// ---------------------------------------------------------------------------
// Software timers: a worker thread per timer, started by xTimerStart.
struct FakeTimer {
    std::string             name;
    TickType_t              period       = 0;
    bool                    auto_reload  = false;
    void                   *id           = nullptr;
    TimerCallbackFunction_t fn           = nullptr;
    std::thread             worker;
    std::mutex              mtx;
    std::condition_variable cv;
    bool                    running = false;
    bool                    deleted = false;
};

TimerHandle_t xTimerCreate(const char *name, TickType_t period,
                           UBaseType_t auto_reload, void *id,
                           TimerCallbackFunction_t fn)
{
    fake_kernel::ensure_init();
    auto *t = new FakeTimer;
    t->name        = name ? name : "";
    t->period      = period;
    t->auto_reload = auto_reload != 0;
    t->id          = id;
    t->fn          = fn;
    fake_kernel::note_timer_created();
    return t;
}

BaseType_t xTimerDelete(TimerHandle_t t, TickType_t)
{
    if (!t) {
        return pdFAIL;
    }
    {
        std::lock_guard<std::mutex> lk(t->mtx);
        if (t->deleted) {
            return pdPASS;
        }
        t->deleted = true;
        t->running = false;
    }
    t->cv.notify_all();
    if (t->worker.joinable()) {
        t->worker.join();
    }
    fake_kernel::note_timer_deleted();
    delete t;
    return pdPASS;
}

BaseType_t xTimerStart(TimerHandle_t t, TickType_t)
{
    if (!t) {
        return pdFAIL;
    }
    {
        std::lock_guard<std::mutex> lk(t->mtx);
        if (t->deleted || t->running) {
            return pdPASS; // idempotent like the real command queue
        }
        t->running = true;
    }
    // A previous one-shot worker (or a stopped periodic one) may still be
    // winding down; reaping it here avoids assigning over a joinable
    // std::thread, which would call std::terminate.
    if (t->worker.joinable()) {
        t->cv.notify_all();
        t->worker.join();
    }
    // The worker thread is joined by xTimerDelete before the object is
    // freed, so the raw `t` capture is safe.
    t->worker = std::thread([t] {
        std::unique_lock<std::mutex> lk(t->mtx);
        while (t->running && !t->deleted) {
            const TickType_t p = t->period;
            const bool timed_out =
                t->cv.wait_for(lk, std::chrono::milliseconds(p),
                               [&] { return !t->running || t->deleted; });
            (void)timed_out;
            if (!t->running || t->deleted) {
                break;
            }
            lk.unlock();
            t->fn(t); // callback; must be short and non-blocking
            lk.lock();
            if (!t->auto_reload) {
                t->running = false;
                break;
            }
        }
    });
    return pdPASS;
}

BaseType_t xTimerStop(TimerHandle_t t, TickType_t)
{
    if (!t) {
        return pdFAIL;
    }
    {
        std::lock_guard<std::mutex> lk(t->mtx);
        t->running = false;
    }
    t->cv.notify_all();
    return pdPASS;
}

BaseType_t xTimerChangePeriod(TimerHandle_t t, TickType_t period, TickType_t)
{
    if (!t) {
        return pdFAIL;
    }
    {
        std::lock_guard<std::mutex> lk(t->mtx);
        t->period = period;
        if (!t->running && !t->deleted) {
            t->running = true; // IDF semantics: change_period restarts
        }
    }
    t->cv.notify_all();
    return pdPASS;
}

BaseType_t xTimerIsTimerActive(TimerHandle_t t)
{
    if (!t) {
        return pdFALSE;
    }
    std::lock_guard<std::mutex> lk(t->mtx);
    return t->running ? pdTRUE : pdFALSE;
}

void *pvTimerGetTimerID(TimerHandle_t t)
{
    return t ? t->id : nullptr;
}
