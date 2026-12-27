// SPDX-License-Identifier: MIT
/*
 * Fake freertos/task.h — see freertos/FreeRTOS.h for the design.
 * ESP-IDF signature: xTaskCreate takes the stack depth in bytes.
 */

#pragma once

#include "freertos/FreeRTOS.h"

struct FakeTask;
using TaskHandle_t = FakeTask *;

// ESP-IDF convention: stack depth in BYTES.
BaseType_t xTaskCreate(TaskFunction_t fn, const char *name,
                       std::uint32_t stack_depth, void *arg,
                       UBaseType_t prio, TaskHandle_t *created);

void vTaskDelete(TaskHandle_t t);
// Only vTaskSuspend(nullptr) (suspend current task forever) is supported.
void vTaskSuspend(TaskHandle_t t);
void vTaskDelay(TickType_t ticks);
TickType_t xTaskGetTickCount();
TaskHandle_t xTaskGetCurrentTaskHandle();
BaseType_t xTaskAbortDelay(TaskHandle_t t);
// ESP-IDF reports the high-water mark in bytes; the fake returns a constant.
std::uint32_t uxTaskGetStackHighWaterMark(TaskHandle_t t);
const char *pcTaskGetName(TaskHandle_t t);
