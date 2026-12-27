// SPDX-License-Identifier: MIT
/*
 * Fake FreeRTOS kernel for HOST unit tests (not for the target!).
 *
 * Mirrors the subset of the ESP-IDF FreeRTOS API used by the SWOS RAII
 * wrapper, backed by real OS threads so tests exercise true concurrency:
 *   tasks        -> std::thread + park/kill condition variables
 *   semaphores   -> mutex + condition_variable
 *   queues       -> mutex + two condvars (not-empty / not-full)
 *   event groups -> mutex + condvar over a bits word
 *   timers       -> one service thread per timer
 *   ticks        -> global 1 kHz ticker thread
 *
 * Conventions kept identical to ESP-IDF:
 *   - xTaskCreate() stack depth is in BYTES
 *   - 1 tick = 1 ms (CONFIG_FREERTOS_HZ = 1000)
 *   - portMAX_DELAY means "wait forever"
 */

#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <thread>

// ---------------------------------------------------------------------------
// Base types
using BaseType_t     = int;
using UBaseType_t    = unsigned int;
using TickType_t     = std::uint32_t;
using StackType_t    = std::uint32_t;
using TaskFunction_t = void (*)(void *);

inline constexpr BaseType_t pdTRUE  = 1;
inline constexpr BaseType_t pdFALSE = 0;
inline constexpr BaseType_t pdPASS  = 1;
inline constexpr BaseType_t pdFAIL  = 0;

inline constexpr TickType_t portMAX_DELAY    = 0xFFFFFFFFU;
inline constexpr unsigned   portTICK_PERIOD_MS = 1; // CONFIG_FREERTOS_HZ = 1000

#define pdMS_TO_TICKS(ms) (static_cast<TickType_t>(ms))
#define configMAX_PRIORITIES 25
#define configMAX_TASK_NAME_LEN 16

inline constexpr UBaseType_t tskIDLE_PRIORITY = 0;

// ---------------------------------------------------------------------------
// Critical sections: one recursive mutex per portMUX_TYPE.
struct portMUX_TYPE {
    std::recursive_mutex mtx;
};
#define portMUX_INITIALIZER_UNLOCKED {}

// ---------------------------------------------------------------------------
// Internal fake state (implemented in freertos_fake.cpp).
namespace fake_kernel {

// Start the ticker thread etc. Called automatically by every create call.
void ensure_init();

// Current tick count (monotonic, 1 tick = 1 ms).
TickType_t current_tick();

// Allocation counters, so tests can assert "no kernel object leaked".
void note_task_created();   void note_task_deleted();
void note_queue_created();  void note_queue_deleted();
void note_sem_created();    void note_sem_deleted();
void note_event_group_created(); void note_event_group_deleted();
void note_timer_created();  void note_timer_deleted();

std::uint64_t tasks_created();
std::uint64_t tasks_deleted();
std::uint64_t queues_created();
std::uint64_t queues_deleted();
std::uint64_t semaphores_created();
std::uint64_t semaphores_deleted();
std::uint64_t event_groups_created();
std::uint64_t event_groups_deleted();
std::uint64_t timers_created();
std::uint64_t timers_deleted();

void enter_critical(portMUX_TYPE *mux);
void exit_critical(portMUX_TYPE *mux);

} // namespace fake_kernel

#define taskENTER_CRITICAL(mux) ::fake_kernel::enter_critical(mux)
#define taskEXIT_CRITICAL(mux)  ::fake_kernel::exit_critical(mux)
#define portYIELD_FROM_ISR()    do { } while (0)
