// SPDX-License-Identifier: MIT
/*
 * Fake freertos/queue.h — copy-by-value queues with blocking semantics.
 */

#pragma once

#include "freertos/FreeRTOS.h"

struct FakeQueue;
using QueueHandle_t = FakeQueue *;

QueueHandle_t xQueueCreate(UBaseType_t depth, UBaseType_t item_size);
void vQueueDelete(QueueHandle_t q);

BaseType_t xQueueSendToBack(QueueHandle_t q, const void *item, TickType_t ticks);
BaseType_t xQueueSendToFront(QueueHandle_t q, const void *item, TickType_t ticks);
BaseType_t xQueueSendToBackFromISR(QueueHandle_t q, const void *item, BaseType_t *woken);
BaseType_t xQueueReceive(QueueHandle_t q, void *out, TickType_t ticks);
BaseType_t xQueuePeek(QueueHandle_t q, void *out, TickType_t ticks);
UBaseType_t uxQueueMessagesWaiting(QueueHandle_t q);
