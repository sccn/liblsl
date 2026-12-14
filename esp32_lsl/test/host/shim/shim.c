// SPDX-License-Identifier: MIT
// pthread implementation of the FreeRTOS / ESP-IDF subset used by lsl_outlet.c.
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

// ---- tasks
typedef struct { TaskFunction_t fn; void *arg; } start_t;
static void *trampoline(void *p) {
	start_t s = *(start_t *)p;
	free(p);
	s.fn(s.arg);
	return NULL;
}
BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
	unsigned prio, TaskHandle_t *handle, BaseType_t core) {
	(void)name; (void)stack; (void)prio; (void)core;
	start_t *s = malloc(sizeof *s);
	s->fn = fn;
	s->arg = arg;
	pthread_t t;
	if (pthread_create(&t, NULL, trampoline, s)) { free(s); return 0; }
	pthread_detach(t);
	if (handle) { *handle = NULL; }
	return pdPASS;
}
void vTaskDelete(TaskHandle_t t) { (void)t; pthread_exit(NULL); }
void vTaskDelay(TickType_t ticks) {
	struct timespec ts = {ticks / 1000, (long)(ticks % 1000) * 1000000L};
	nanosleep(&ts, NULL);
}

// ---- mutex
struct shim_mutex { pthread_mutex_t m; };
SemaphoreHandle_t xSemaphoreCreateMutex(void) {
	SemaphoreHandle_t s = malloc(sizeof *s);
	pthread_mutex_init(&s->m, NULL);
	return s;
}
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t t) { (void)t; pthread_mutex_lock(&s->m); return pdTRUE; }
BaseType_t xSemaphoreGive(SemaphoreHandle_t s) { pthread_mutex_unlock(&s->m); return pdTRUE; }
void vSemaphoreDelete(SemaphoreHandle_t s) { pthread_mutex_destroy(&s->m); free(s); }

// ---- stream buffer (ring buffer, one writer, one reader)
struct shim_sb {
	pthread_mutex_t m;
	pthread_cond_t c;
	unsigned char *buf;
	size_t size, head, count;
};
StreamBufferHandle_t xStreamBufferCreate(size_t size, size_t trigger) {
	(void)trigger;
	StreamBufferHandle_t sb = calloc(1, sizeof *sb);
	sb->buf = malloc(size);
	sb->size = size;
	pthread_mutex_init(&sb->m, NULL);
	pthread_cond_init(&sb->c, NULL);
	return sb;
}
size_t xStreamBufferSend(StreamBufferHandle_t sb, const void *data, size_t len, TickType_t t) {
	(void)t; // non-blocking only
	pthread_mutex_lock(&sb->m);
	size_t n = sb->size - sb->count;
	if (len < n) { n = len; }
	for (size_t i = 0; i < n; i++) {
		sb->buf[(sb->head + sb->count + i) % sb->size] = ((const unsigned char *)data)[i];
	}
	sb->count += n;
	pthread_cond_signal(&sb->c);
	pthread_mutex_unlock(&sb->m);
	return n;
}
size_t xStreamBufferReceive(StreamBufferHandle_t sb, void *out, size_t len, TickType_t ticks) {
	pthread_mutex_lock(&sb->m);
	if (sb->count == 0) {
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_nsec += (long)(ticks % 1000) * 1000000L;
		ts.tv_sec += (ticks / 1000) + (ts.tv_nsec / 1000000000L);
		ts.tv_nsec %= 1000000000L;
		while (sb->count == 0 && pthread_cond_timedwait(&sb->c, &sb->m, &ts) == 0) {}
	}
	size_t n = sb->count < len ? sb->count : len;
	for (size_t i = 0; i < n; i++) {
		((unsigned char *)out)[i] = sb->buf[(sb->head + i) % sb->size];
	}
	sb->head = (sb->head + n) % sb->size;
	sb->count -= n;
	pthread_mutex_unlock(&sb->m);
	return n;
}
size_t xStreamBufferSpacesAvailable(StreamBufferHandle_t sb) {
	pthread_mutex_lock(&sb->m);
	size_t n = sb->size - sb->count;
	pthread_mutex_unlock(&sb->m);
	return n;
}
void vStreamBufferDelete(StreamBufferHandle_t sb) {
	pthread_mutex_destroy(&sb->m);
	pthread_cond_destroy(&sb->c);
	free(sb->buf);
	free(sb);
}

// ---- esp_timer / esp_random
int64_t esp_timer_get_time(void) {
	// like the ESP32: microseconds since "boot" (here: first call), plus a fixed offset so that
	// the host test can tell this clock apart from liblsl's
	static int64_t boot = 0;
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	int64_t now = ((int64_t)ts.tv_sec * 1000000) + (ts.tv_nsec / 1000);
	if (!boot) { boot = now; }
	return now - boot + 1000000000; // 1000 s after "boot"
}
uint32_t esp_random(void) { return arc4random(); }
