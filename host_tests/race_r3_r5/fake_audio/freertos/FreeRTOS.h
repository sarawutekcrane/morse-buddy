#pragma once
// HOST STUB (not production): FreeRTOS scalar types, tick macros, spinlock.
#include <stddef.h>
#include <stdint.h>
typedef uint32_t TickType_t;
typedef int BaseType_t;
typedef unsigned UBaseType_t;
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define portMAX_DELAY ((TickType_t)0xffffffffUL)
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))  // configTICK_RATE_HZ = 1000 on Arduino-ESP32
struct portMUX_TYPE { int unused; };
#define portMUX_INITIALIZER_UNLOCKED {0}
void hostEnterCritical(portMUX_TYPE* mux);
void hostExitCritical(portMUX_TYPE* mux);
#define portENTER_CRITICAL(mux) hostEnterCritical(mux)
#define portEXIT_CRITICAL(mux) hostExitCritical(mux)
