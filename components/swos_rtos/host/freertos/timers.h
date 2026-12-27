// SPDX-License-Identifier: MIT
/*
 * Fake freertos/timers.h — one service thread per timer.
 */

#pragma once

#include "freertos/FreeRTOS.h"

struct FakeTimer;
using TimerHandle_t = FakeTimer *;

using TimerCallbackFunction_t = void (*)(TimerHandle_t);

// ESP-IDF signature: period in ticks, auto-reload flag, timer id, callback.
TimerHandle_t xTimerCreate(const char *name, TickType_t period,
                           UBaseType_t auto_reload, void *id,
                           TimerCallbackFunction_t fn);
BaseType_t xTimerDelete(TimerHandle_t t, TickType_t ticks);
BaseType_t xTimerStart(TimerHandle_t t, TickType_t ticks);
BaseType_t xTimerStop(TimerHandle_t t, TickType_t ticks);
BaseType_t xTimerChangePeriod(TimerHandle_t t, TickType_t period, TickType_t ticks);
BaseType_t xTimerIsTimerActive(TimerHandle_t t);
void *pvTimerGetTimerID(TimerHandle_t t);
