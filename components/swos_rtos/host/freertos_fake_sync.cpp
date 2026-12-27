// SPDX-License-Identifier: MIT
/*
 * freertos_fake_sync.cpp — semaphores and queues of the fake kernel.
 * See freertos/FreeRTOS.h for the overall design.
 */

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos_fake_internal.hpp"

#include <cstring>
#include <deque>
#include <vector>

// ---------------------------------------------------------------------------
// Semaphores
struct FakeSemaphore {
    enum Kind { Counting, Mutex, Recursive } kind;
    UBaseType_t max   = 0;
    long        count = 0; // mutex/binary: 0 taken / 1 free; counting: permits
    std::thread::id owner{};
    int depth = 0;         // recursive take depth
    std::mutex mtx;
    std::condition_variable cv;
};

static void sem_notify_release(FakeSemaphore *s)
{
    // Wake one waiter; the counting max is enforced by the predicate.
    s->cv.notify_one();
}

SemaphoreHandle_t xSemaphoreCreateMutex()
{
    fake_kernel::ensure_init();
    auto *s = new FakeSemaphore;
    s->kind  = FakeSemaphore::Mutex;
    s->max   = 1;
    s->count = 1; // free
    fake_kernel::note_sem_created();
    return s;
}

SemaphoreHandle_t xSemaphoreCreateRecursiveMutex()
{
    fake_kernel::ensure_init();
    auto *s = new FakeSemaphore;
    s->kind  = FakeSemaphore::Recursive;
    s->max   = 1;
    s->count = 1;
    fake_kernel::note_sem_created();
    return s;
}

SemaphoreHandle_t xSemaphoreCreateCounting(UBaseType_t max, UBaseType_t initial)
{
    fake_kernel::ensure_init();
    auto *s = new FakeSemaphore;
    s->kind  = FakeSemaphore::Counting;
    s->max   = max;
    s->count = static_cast<long>(initial);
    fake_kernel::note_sem_created();
    return s;
}

SemaphoreHandle_t xSemaphoreCreateBinary()
{
    return xSemaphoreCreateCounting(1, 0);
}

void vSemaphoreDelete(SemaphoreHandle_t s)
{
    if (s) {
        fake_kernel::note_sem_deleted();
        delete s;
    }
}

static BaseType_t sem_take(FakeSemaphore *s, TickType_t ticks)
{
    std::unique_lock<std::mutex> lk(s->mtx);
    if (s->kind == FakeSemaphore::Recursive &&
        s->owner == std::this_thread::get_id() && s->depth > 0) {
        s->depth++;
        return pdTRUE;
    }
    const bool ok = fake_cv_wait(s->cv, lk, [&] { return s->count > 0; }, ticks);
    if (!ok) {
        return pdFAIL;
    }
    if (s->kind == FakeSemaphore::Recursive) {
        s->owner = std::this_thread::get_id();
        s->depth = 1;
        s->count = 0;
    } else {
        s->count--;
    }
    return pdTRUE;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks)
{
    return sem_take(s, ticks);
}

BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t s, TickType_t ticks)
{
    return sem_take(s, ticks);
}

static BaseType_t sem_give(FakeSemaphore *s, bool allow_recursive_owner)
{
    std::lock_guard<std::mutex> lk(s->mtx);
    switch (s->kind) {
    case FakeSemaphore::Counting:
        if (s->count >= static_cast<long>(s->max)) {
            return pdFAIL; // overflow: give without matching take
        }
        s->count++;
        break;
    case FakeSemaphore::Mutex:
        if (s->count >= 1) {
            return pdFAIL; // give without take
        }
        s->count = 1;
        break;
    case FakeSemaphore::Recursive:
        if (!allow_recursive_owner ||
            s->owner != std::this_thread::get_id() || s->depth <= 0) {
            return pdFAIL;
        }
        if (--s->depth == 0) {
            s->count = 1;
            s->owner = std::thread::id{};
        }
        break;
    }
    sem_notify_release(s);
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    return sem_give(s, /*allow_recursive_owner=*/false);
}

BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t s)
{
    return sem_give(s, /*allow_recursive_owner=*/true);
}

BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t s, BaseType_t *woken)
{
    BaseType_t r = xSemaphoreGive(s);
    if (woken) {
        *woken = pdFALSE; // host threads preempt immediately anyway
    }
    return r;
}

UBaseType_t uxSemaphoreGetCount(SemaphoreHandle_t s)
{
    std::lock_guard<std::mutex> lk(s->mtx);
    return static_cast<UBaseType_t>(s->count);
}

// ---------------------------------------------------------------------------
// Queues
struct FakeQueue {
    UBaseType_t depth     = 0;
    UBaseType_t item_size = 0;
    std::deque<std::vector<unsigned char>> slots;
    std::mutex mtx;
    std::condition_variable not_empty;
    std::condition_variable not_full;
};

QueueHandle_t xQueueCreate(UBaseType_t depth, UBaseType_t item_size)
{
    fake_kernel::ensure_init();
    auto *q = new FakeQueue;
    q->depth     = depth;
    q->item_size = item_size;
    fake_kernel::note_queue_created();
    return q;
}

void vQueueDelete(QueueHandle_t q)
{
    if (q) {
        fake_kernel::note_queue_deleted();
        delete q;
    }
}

static bool q_send(FakeQueue *q, const void *item, TickType_t ticks, bool to_front)
{
    std::unique_lock<std::mutex> lk(q->mtx);
    if (!fake_cv_wait(q->not_full, lk,
                      [&] { return q->slots.size() < q->depth; }, ticks)) {
        return false;
    }
    const auto *bytes = static_cast<const unsigned char *>(item);
    std::vector<unsigned char> storage(bytes, bytes + q->item_size);
    if (to_front) {
        q->slots.push_front(std::move(storage));
    } else {
        q->slots.push_back(std::move(storage));
    }
    q->not_empty.notify_one();
    return true;
}

BaseType_t xQueueSendToBack(QueueHandle_t q, const void *item, TickType_t ticks)
{
    return q_send(q, item, ticks, false) ? pdTRUE : pdFAIL;
}

BaseType_t xQueueSendToFront(QueueHandle_t q, const void *item, TickType_t ticks)
{
    return q_send(q, item, ticks, true) ? pdTRUE : pdFAIL;
}

BaseType_t xQueueSendToBackFromISR(QueueHandle_t q, const void *item, BaseType_t *woken)
{
    const BaseType_t r = xQueueSendToBack(q, item, 0);
    if (woken) {
        *woken = pdFALSE;
    }
    return r;
}

BaseType_t xQueueReceive(QueueHandle_t q, void *out, TickType_t ticks)
{
    std::unique_lock<std::mutex> lk(q->mtx);
    if (!fake_cv_wait(q->not_empty, lk, [&] { return !q->slots.empty(); }, ticks)) {
        return pdFAIL;
    }
    std::memcpy(out, q->slots.front().data(), q->item_size);
    q->slots.pop_front();
    q->not_full.notify_one();
    return pdTRUE;
}

BaseType_t xQueuePeek(QueueHandle_t q, void *out, TickType_t ticks)
{
    std::unique_lock<std::mutex> lk(q->mtx);
    if (!fake_cv_wait(q->not_empty, lk, [&] { return !q->slots.empty(); }, ticks)) {
        return pdFAIL;
    }
    std::memcpy(out, q->slots.front().data(), q->item_size);
    return pdTRUE;
}

UBaseType_t uxQueueMessagesWaiting(QueueHandle_t q)
{
    std::lock_guard<std::mutex> lk(q->mtx);
    return static_cast<UBaseType_t>(q->slots.size());
}
