// SPDX-License-Identifier: MIT
/*
 * Fake freertos/event_groups.h — 24 usable flag bits over a condvar.
 */

#pragma once

#include "freertos/FreeRTOS.h"

struct FakeEventGroup;
using EventGroupHandle_t = FakeEventGroup *;

EventGroupHandle_t xEventGroupCreate();
void vEventGroupDelete(EventGroupHandle_t g);

using EventBits_t = std::uint32_t;

EventBits_t xEventGroupSetBits(EventGroupHandle_t g, EventBits_t bits);
// FromISR variants queue a command; they return pdPASS/pdFAIL like the
// real kernel (NOT the previous bits).
BaseType_t xEventGroupSetBitsFromISR(EventGroupHandle_t g, EventBits_t bits, BaseType_t *woken);
EventBits_t xEventGroupClearBits(EventGroupHandle_t g, EventBits_t bits);
BaseType_t xEventGroupClearBitsFromISR(EventGroupHandle_t g, EventBits_t bits, BaseType_t *woken);
EventBits_t xEventGroupWaitBits(EventGroupHandle_t g, EventBits_t bits,
                                 BaseType_t clear_on_exit, BaseType_t wait_all,
                                 TickType_t ticks);
EventBits_t xEventGroupGetBits(EventGroupHandle_t g);
