// SPDX-License-Identifier: MIT
// Host shim: just enough FreeRTOS for lsl_outlet.c (1 tick = 1 ms).
#pragma once
#include <stddef.h>
#include <stdint.h>
typedef int BaseType_t;
typedef uint32_t TickType_t;
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define pdPASS 1
#define pdTRUE 1
#define pdFALSE 0
#define portMAX_DELAY 0xffffffffu
#define tskNO_AFFINITY 0x7fffffff
