// SPDX-License-Identifier: MIT
#pragma once
#include "FreeRTOS.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef void (*TaskFunction_t)(void *);
typedef void *TaskHandle_t;
BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
	unsigned prio, TaskHandle_t *handle, BaseType_t core);
void vTaskDelete(TaskHandle_t t); // only NULL (self) is supported
void vTaskDelay(TickType_t ticks);
#ifdef __cplusplus
}
#endif
