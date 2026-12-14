// SPDX-License-Identifier: MIT
#pragma once
#include "FreeRTOS.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct shim_sb *StreamBufferHandle_t;
StreamBufferHandle_t xStreamBufferCreate(size_t size, size_t trigger);
size_t xStreamBufferSend(StreamBufferHandle_t sb, const void *data, size_t len, TickType_t ticks);
size_t xStreamBufferReceive(StreamBufferHandle_t sb, void *out, size_t len, TickType_t ticks);
size_t xStreamBufferSpacesAvailable(StreamBufferHandle_t sb);
void vStreamBufferDelete(StreamBufferHandle_t sb);
#ifdef __cplusplus
}
#endif
