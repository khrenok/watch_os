// SPDX-License-Identifier: MIT
/*
 * swos/rtos/queue.hpp
 *
 * Type-safe RAII message queue over xQueueCreate.
 *
 * FreeRTOS queues copy elements by value. The wrapper restricts T to
 * trivially copyable types: on a watch OS, messages are sensor samples,
 * button events, small structs — never owners of heap memory. This keeps
 * queues memcpy-safe, ISR-safe and allocation-free by construction.
 *
 * API:
 *   Queue<ButtonEvent> q{10};
 *   q.push(evt);                 // blocks up to kForever when full
 *   q.push_isr(evt, woken);      // ISR variant
 *   auto evt = q.pop();          // std::optional<ButtonEvent>
 *   auto evt = q.pop_for(100);   // with timeout
 */

#pragma once

#include <optional>
#include <type_traits>
#include <utility>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#include "swos/rtos/checks.hpp"
#include "swos/rtos/chrono.hpp"

namespace swos::rtos {

template <typename T>
class Queue final {
    static_assert(std::is_trivially_copyable_v<T>,
                  "Queue<T> requires trivially copyable T: FreeRTOS copies "
                  "elements by value and ISRs may push without constructors");

public:
    explicit Queue(size_t depth) : capacity_(depth)
    {
        handle_ = xQueueCreate(depth, sizeof(T));
        SWOS_CHECK(handle_);
    }

    ~Queue() { vQueueDelete(handle_); }

    Queue(Queue &&o) noexcept : handle_(std::exchange(o.handle_, nullptr)) {}

    Queue &operator=(Queue &&o) noexcept
    {
        if (this != &o) {
            reset();
            handle_ = std::exchange(o.handle_, nullptr);
        }
        return *this;
    }

    Queue(const Queue &) = delete;
    Queue &operator=(const Queue &) = delete;

    // ------------------------------------------------------------------
    // Producer side

    // push(): copy `v` into the queue, blocking up to `timeout_ms` when
    // full. false on timeout (caller decides whether that is an error).
    bool push(const T &v, Millis timeout = kForever)
    {
        return xQueueSendToBack(handle_, &v, to_ticks(timeout)) == pdTRUE;
    }

    // push_front(): "next out" semantics, for high-priority messages.
    bool push_front(const T &v, Millis timeout = kForever)
    {
        return xQueueSendToFront(handle_, &v, to_ticks(timeout)) == pdTRUE;
    }

    // push_isr(): from an interrupt handler; see Semaphore::give_from_isr.
    bool push_isr(const T &v, BaseType_t &woken)
    {
        return xQueueSendToBackFromISR(handle_, &v, &woken) == pdTRUE;
    }

    // ------------------------------------------------------------------
    // Consumer side

    // pop(): blocking take with timeout; std::optional style.
    std::optional<T> pop(Millis timeout = kForever)
    {
        T out{};
        if (xQueueReceive(handle_, &out, to_ticks(timeout)) == pdTRUE) {
            return out;
        }
        return std::nullopt;
    }

    // peek(): look at the front element without removing it.
    std::optional<T> peek(Millis timeout = kForever)
    {
        T out{};
        if (xQueuePeek(handle_, &out, to_ticks(timeout)) == pdTRUE) {
            return out;
        }
        return std::nullopt;
    }

    // ------------------------------------------------------------------
    // Introspection

    size_t size() const { return uxQueueMessagesWaiting(handle_); }
    bool empty() const { return size() == 0; }
    size_t capacity() const { return capacity_; }

    QueueHandle_t raw_handle() const { return handle_; }

private:
    void reset()
    {
        if (handle_) {
            vQueueDelete(handle_);
            handle_ = nullptr;
        }
    }

    QueueHandle_t handle_ = nullptr;
    // Informational; the kernel owns the real depth.
    size_t capacity_ = 0;
};

} // namespace swos::rtos
