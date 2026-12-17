#pragma once
// HOST STUB (not production): fixed-size copy-in/copy-out queue.
#include "freertos/FreeRTOS.h"
struct HostQueue;
typedef HostQueue* QueueHandle_t;
QueueHandle_t xQueueCreate(UBaseType_t length, UBaseType_t itemSize);
BaseType_t xQueueSend(QueueHandle_t q, const void* item, TickType_t ticksToWait);
BaseType_t xQueueReceive(QueueHandle_t q, void* item, TickType_t ticksToWait);
BaseType_t xQueuePeek(QueueHandle_t q, void* item, TickType_t ticksToWait);
UBaseType_t uxQueueMessagesWaiting(QueueHandle_t q);
void vQueueDelete(QueueHandle_t q);
