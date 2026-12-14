// SPDX-License-Identifier: MIT
/**
 * @file lsl_outlet.c
 * Sockets and tasks of the ESP32 LSL outlet. See lsl_outlet.h.
 *
 * Layout:
 *  - one server task select()s on
 *      - a UDP socket on port 16571 joined to the LSL multicast groups (discovery queries),
 *      - the stream's UDP service port (unicast discovery from KnownPeers, time sync),
 *      - the stream's TCP listening socket (accepts connections);
 *  - each accepted TCP connection gets a short-lived client task that reads one request.
 *    For a streamfeed the task stays alive and drains that inlet's stream buffer into
 *    the socket;
 *  - push functions serialize samples into every streaming inlet's buffer without blocking.
 */
#include "lsl_outlet.h"
#include "lsl_proto.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

static const char *TAG = "lsl_outlet";

/// Multicast groups liblsl sends discovery queries to (api_config.cpp: LinkAddresses and
/// SiteAddresses). 255.255.255.255 broadcasts arrive without joining anything.
static const char *const k_mcast_groups[] = {"224.0.0.1", "224.0.0.183", "239.255.172.215"};

#define SERVER_STACK 5120
#define REQUEST_MAX 2048	   // max bytes of a TCP request we read
#define UDP_MAX 1500		   // max bytes of a UDP packet we read
#define REQUEST_TIMEOUT_MS 5000
#define SEND_TIMEOUT_MS 5000

// Bytes handed to each send(). Overridable from the build: at high data rates a larger chunk
// means fewer, fuller TCP segments. The buffer lives on the client task's stack, so the stack
// grows with it.
#ifndef LSL_ESP_SEND_CHUNK
#define LSL_ESP_SEND_CHUNK 1024
#endif
#define SEND_CHUNK LSL_ESP_SEND_CHUNK
#define CLIENT_STACK (5120 + SEND_CHUNK)

typedef struct {
	lsl_esp_outlet_t *outlet;
	int sock;
	bool in_use;
	bool streaming;			   // receiving pushed samples
	bool need_timestamp;	   // next queued sample must carry an explicit timestamp
	StreamBufferHandle_t sb;
	uint32_t dropped;
} client_t;

struct lsl_esp_outlet {
	// stream description; strings are owned
	lslp_info_t info;
	char uid[40];
	char *short_xml, *full_xml;
	int short_len, full_len;
	size_t value_bytes; // bytes of one sample's values

	int udp_mcast, udp_service, tcp_listen;
	volatile bool running;
	SemaphoreHandle_t lock; // guards clients[], live_tasks, dropped_total
	client_t *clients;
	int n_slots, max_inlets;
	size_t buffer_bytes;
	int live_tasks;
	uint32_t dropped_total;
	int task_priority, task_core;

	uint8_t *udp_buf;	// server task only
	char *udp_reply;	// server task only
	size_t udp_reply_cap;
	uint8_t *push_scratch; // under lock
};

// ---------------------------------------------------------------------------------------------
// helpers

double lsl_esp_local_clock(void) { return (double)esp_timer_get_time() / 1e6; }

static char *dup_or(const char *s, const char *dflt) {
	const char *src = s ? s : dflt;
	size_t n = strlen(src) + 1;
	char *d = malloc(n);
	if (d) { memcpy(d, src, n); }
	return d;
}

static void make_uuid(char out[40]) {
	uint8_t b[16];
	for (int i = 0; i < 16; i += 4) {
		uint32_t r = esp_random();
		memcpy(b + i, &r, 4);
	}
	b[6] = (uint8_t)((b[6] & 0x0f) | 0x40); // version 4
	b[8] = (uint8_t)((b[8] & 0x3f) | 0x80); // variant 1
	snprintf(out, 40, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[0],
		b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14],
		b[15]);
}

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static bool send_all(int sock, const void *data, size_t len) {
	const char *p = data;
	while (len > 0) {
		ssize_t n = send(sock, p, len, MSG_NOSIGNAL);
		if (n < 0) {
			if (errno == EINTR) { continue; }
			return false;
		}
		p += n;
		len -= (size_t)n;
	}
	return true;
}

static void set_timeouts(int sock, int rcv_ms, int snd_ms) {
	struct timeval tv;
	tv.tv_sec = rcv_ms / 1000;
	tv.tv_usec = (rcv_ms % 1000) * 1000;
	setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	tv.tv_sec = snd_ms / 1000;
	tv.tv_usec = (snd_ms % 1000) * 1000;
	setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

static void task_exit(lsl_esp_outlet_t *o) {
	xSemaphoreTake(o->lock, portMAX_DELAY);
	o->live_tasks--;
	xSemaphoreGive(o->lock);
	vTaskDelete(NULL);
}

static bool spawn(lsl_esp_outlet_t *o, TaskFunction_t fn, const char *name, int stack, void *arg) {
	xSemaphoreTake(o->lock, portMAX_DELAY);
	o->live_tasks++;
	xSemaphoreGive(o->lock);
	BaseType_t ok = xTaskCreatePinnedToCore(fn, name, stack, arg, o->task_priority, NULL,
		o->task_core < 0 ? tskNO_AFFINITY : o->task_core);
	if (ok != pdPASS) {
		xSemaphoreTake(o->lock, portMAX_DELAY);
		o->live_tasks--;
		xSemaphoreGive(o->lock);
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------------------------
// TCP client sessions

/// Read until `terminator` appears at or after buf + from, or the buffer is full.
/// Returns the total bytes in buf, or -1.
static int read_until(
	int sock, char *buf, size_t cap, size_t have, size_t from, const char *terminator) {
	for (;;) {
		buf[have] = 0;
		if (have >= from && strstr(buf + from, terminator)) { return (int)have; }
		if (have + 1 >= cap) { return -1; }
		ssize_t n = recv(sock, buf + have, cap - 1 - have, 0);
		if (n <= 0) { return -1; }
		have += (size_t)n;
	}
}

static void handle_streamfeed(client_t *c, char *req, int req_len) {
	lsl_esp_outlet_t *o = c->outlet;
	int have = read_until(c->sock, req, REQUEST_MAX, (size_t)req_len, 0, "\r\n\r\n");
	if (have < 0) { return; }

	lslp_feed_request_t fr;
	if (!lslp_parse_feed_request(req, (size_t)have, &o->info, &fr)) { return; }
	char hdr[256];
	bool accepted;
	int hl = lslp_feed_response(hdr, sizeof hdr, &o->info, &fr, &accepted);
	if (hl < 0) { return; }

	if (accepted && fr.max_buffer_length > 0) {
		xSemaphoreTake(o->lock, portMAX_DELAY);
		int streaming = 0;
		for (int i = 0; i < o->n_slots; i++) { streaming += o->clients[i].streaming; }
		xSemaphoreGive(o->lock);
		if (streaming >= o->max_inlets) {
			ESP_LOGW(TAG, "refusing inlet: already serving %d", streaming);
			hl = snprintf(hdr, sizeof hdr, "LSL/%d 503 Too many inlets\r\n", LSLP_PROTOCOL_VERSION);
			accepted = false;
		}
	}
	if (!accepted) {
		ESP_LOGW(TAG, "rejected streamfeed: %.*s", hl > 2 ? hl - 2 : hl, hdr);
		send_all(c->sock, hdr, (size_t)hl);
		return;
	}

	// header and two test-pattern samples (tcp_server.cpp: offsets 4, then 2)
	size_t tp_size = lslp_sample_size(o->info.format, o->info.channel_count, true);
	uint8_t *tp = malloc(tp_size);
	if (!tp) { return; }
	bool ok = send_all(c->sock, hdr, (size_t)hl);
	for (int off = 4; ok && off >= 2; off -= 2) {
		size_t n = lslp_write_test_pattern(tp, o->info.format, o->info.channel_count, off);
		ok = send_all(c->sock, tp, n);
	}
	free(tp);
	if (!ok || fr.max_buffer_length <= 0) {
		return; // max_buffer_length 0: header only
	}

	c->sb = xStreamBufferCreate(o->buffer_bytes, 1);
	if (!c->sb) {
		ESP_LOGE(TAG, "no memory for a %u byte inlet buffer", (unsigned)o->buffer_bytes);
		return;
	}
	xSemaphoreTake(o->lock, portMAX_DELAY);
	c->need_timestamp = true;
	c->streaming = true;
	xSemaphoreGive(o->lock);
	ESP_LOGI(TAG, "inlet connected");

	uint8_t buf[SEND_CHUNK];
	while (o->running) {
		size_t n = xStreamBufferReceive(c->sb, buf, sizeof buf, pdMS_TO_TICKS(100));
		if (n > 0 && !send_all(c->sock, buf, n)) { break; }
	}

	xSemaphoreTake(o->lock, portMAX_DELAY);
	c->streaming = false;
	xSemaphoreGive(o->lock);
	// push functions only touch the buffer while streaming is set (under the lock)
	vStreamBufferDelete(c->sb);
	c->sb = NULL;
	ESP_LOGI(TAG, "inlet disconnected");
}

static void client_task(void *arg) {
	client_t *c = arg;
	lsl_esp_outlet_t *o = c->outlet;
	char *req = malloc(REQUEST_MAX);
	int one = 1;
	setsockopt(c->sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE // macOS host builds; lwIP never raises SIGPIPE
	setsockopt(c->sock, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
	set_timeouts(c->sock, REQUEST_TIMEOUT_MS, SEND_TIMEOUT_MS);

	int have = req ? read_until(c->sock, req, REQUEST_MAX, 0, 0, "\r\n") : -1;
	if (have > 0) {
		if (!strncmp(req, "LSL:fullinfo", 12)) {
			send_all(c->sock, o->full_xml, (size_t)o->full_len);
		} else if (!strncmp(req, "LSL:shortinfo", 13)) {
			// second line is the query (resolve_attempt_tcp.cpp)
			size_t qoff = (size_t)(strstr(req, "\r\n") + 2 - req);
			have = read_until(c->sock, req, REQUEST_MAX, (size_t)have, qoff, "\r\n");
			char *q = req + qoff;
			char *qe = have > 0 ? strstr(q, "\r\n") : NULL;
			if (qe && lslp_query_matches(&o->info, q, (size_t)(qe - q))) {
				send_all(c->sock, o->short_xml, (size_t)o->short_len);
			}
		} else if (!strncmp(req, "LSL:streamfeed/", 15)) {
			handle_streamfeed(c, req, have);
		} else {
			// includes the legacy `LSL:streamfeed` (protocol 1.00) which is not supported
			ESP_LOGW(TAG, "unsupported request: %.*s", (int)strcspn(req, "\r\n"), req);
		}
	}
	free(req);
	shutdown(c->sock, SHUT_RDWR);
	close(c->sock);

	xSemaphoreTake(o->lock, portMAX_DELAY);
	c->sock = -1;
	c->in_use = false;
	xSemaphoreGive(o->lock);
	task_exit(o);
}

static void accept_client(lsl_esp_outlet_t *o) {
	struct sockaddr_in addr;
	socklen_t alen = sizeof addr;
	int s = accept(o->tcp_listen, (struct sockaddr *)&addr, &alen);
	if (s < 0) { return; }

	client_t *c = NULL;
	xSemaphoreTake(o->lock, portMAX_DELAY);
	for (int i = 0; i < o->n_slots; i++) {
		if (!o->clients[i].in_use) {
			c = &o->clients[i];
			c->in_use = true;
			c->sock = s;
			break;
		}
	}
	xSemaphoreGive(o->lock);
	if (!c) {
		ESP_LOGW(TAG, "connection refused: all %d slots busy", o->n_slots);
		close(s);
		return;
	}
	if (!spawn(o, client_task, "lsl_client", CLIENT_STACK, c)) {
		ESP_LOGE(TAG, "could not create client task");
		close(s);
		xSemaphoreTake(o->lock, portMAX_DELAY);
		c->sock = -1;
		c->in_use = false;
		xSemaphoreGive(o->lock);
	}
}

// ---------------------------------------------------------------------------------------------
// UDP: discovery and time sync

static void handle_udp(lsl_esp_outlet_t *o, int sock) {
	struct sockaddr_in from;
	socklen_t flen = sizeof from;
	ssize_t n = recvfrom(sock, o->udp_buf, UDP_MAX - 1, 0, (struct sockaddr *)&from, &flen);
	int64_t t1 = esp_timer_get_time();
	if (n <= 0) { return; }
	char *msg = (char *)o->udp_buf;
	msg[n] = 0;
	char *eol = strchr(msg, '\n');
	if (!eol) { return; }
	char *body = eol + 1;
	char *me = eol;
	while (me > msg && (me[-1] == '\r' || me[-1] == ' ')) { me--; }
	size_t mlen = (size_t)(me - msg);

	if (mlen == 12 && !memcmp(msg, "LSL:timedata", 12)) {
		// reply to the sender (udp_server.cpp: process_timedata_request)
		int64_t t2 = esp_timer_get_time();
		int rl = lslp_timedata_reply(
			o->udp_reply, o->udp_reply_cap, body, strlen(body), t1, t2);
		if (rl > 0) { sendto(sock, o->udp_reply, (size_t)rl, 0, (struct sockaddr *)&from, flen); }
	} else if (mlen == 13 && !memcmp(msg, "LSL:shortinfo", 13)) {
		// "<query>\r\n<return port> <query id>\r\n" (udp_server.cpp: process_shortinfo_request)
		char *qe = strchr(body, '\n');
		if (!qe) { return; }
		char *q_end = qe;
		if (q_end > body && q_end[-1] == '\r') { q_end--; }
		char *pe = NULL;
		errno = 0;
		unsigned long port = strtoul(qe + 1, &pe, 10);
		if (errno != 0 || pe == qe + 1 || port == 0 || port > 65535) { return; }
		while (*pe == ' ' || *pe == '\t') { pe++; }
		char qid[64];
		size_t qid_len = strcspn(pe, " \t\r\n");
		if (qid_len == 0 || qid_len >= sizeof qid) { return; }
		memcpy(qid, pe, qid_len);
		qid[qid_len] = 0;
		if (!lslp_query_matches(&o->info, body, (size_t)(q_end - body))) { return; }
		int rl = snprintf(o->udp_reply, o->udp_reply_cap, "%s\r\n%s", qid, o->short_xml);
		if (rl <= 0 || (size_t)rl >= o->udp_reply_cap) { return; }
		from.sin_port = htons((uint16_t)port);
		sendto(sock, o->udp_reply, (size_t)rl, 0, (struct sockaddr *)&from, flen);
	}
}

static void server_task(void *arg) {
	lsl_esp_outlet_t *o = arg;
	while (o->running) {
		fd_set rd;
		FD_ZERO(&rd);
		int maxfd = -1;
		int socks[3] = {o->udp_mcast, o->udp_service, o->tcp_listen};
		for (int i = 0; i < 3; i++) {
			if (socks[i] >= 0) {
				FD_SET(socks[i], &rd);
				if (socks[i] > maxfd) { maxfd = socks[i]; }
			}
		}
		struct timeval tv = {0, 200 * 1000};
		int r = select(maxfd + 1, &rd, NULL, NULL, &tv);
		if (r < 0) {
			if (errno == EINTR) { continue; }
			ESP_LOGE(TAG, "select failed: errno %d", errno);
			vTaskDelay(pdMS_TO_TICKS(100));
			continue;
		}
		if (r == 0) { continue; }
		if (o->udp_mcast >= 0 && FD_ISSET(o->udp_mcast, &rd)) { handle_udp(o, o->udp_mcast); }
		if (FD_ISSET(o->udp_service, &rd)) { handle_udp(o, o->udp_service); }
		if (FD_ISSET(o->tcp_listen, &rd)) { accept_client(o); }
	}
	task_exit(o);
}

// ---------------------------------------------------------------------------------------------
// setup

static int open_multicast_socket(void) {
	int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (s < 0) { return -1; }
	int one = 1;
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
	setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
#endif
	struct sockaddr_in a = {0};
	a.sin_family = AF_INET;
	a.sin_port = htons(LSLP_MULTICAST_PORT);
	a.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(s, (struct sockaddr *)&a, sizeof a) < 0) {
		ESP_LOGE(TAG, "cannot bind UDP port %d (errno %d)", LSLP_MULTICAST_PORT, errno);
		close(s);
		return -1;
	}
	int joined = 0;
	for (size_t i = 0; i < sizeof k_mcast_groups / sizeof k_mcast_groups[0]; i++) {
		struct ip_mreq m;
		m.imr_multiaddr.s_addr = inet_addr(k_mcast_groups[i]);
		m.imr_interface.s_addr = htonl(INADDR_ANY);
		if (setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m) == 0) {
			joined++;
		} else {
			ESP_LOGD(TAG, "could not join %s (errno %d)", k_mcast_groups[i], errno);
		}
	}
	if (!joined) { ESP_LOGW(TAG, "joined no multicast group; only broadcast/unicast discovery"); }
	return s;
}

/// Bind the UDP service socket and TCP listener to the first port free for both.
static bool open_stream_ports(lsl_esp_outlet_t *o, uint16_t base) {
	for (int p = base; p < base + LSLP_PORT_RANGE && p <= 65535; p++) {
		struct sockaddr_in a = {0};
		a.sin_family = AF_INET;
		a.sin_port = htons((uint16_t)p);
		a.sin_addr.s_addr = htonl(INADDR_ANY);

		int u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		if (u < 0) { return false; }
		if (bind(u, (struct sockaddr *)&a, sizeof a) < 0) {
			close(u);
			continue;
		}
		int t = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (t < 0) {
			close(u);
			return false;
		}
		int one = 1;
		setsockopt(t, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
		if (bind(t, (struct sockaddr *)&a, sizeof a) < 0 || listen(t, 4) < 0) {
			close(u);
			close(t);
			continue;
		}
		o->udp_service = u;
		o->tcp_listen = t;
		o->info.service_port = (uint16_t)p;
		o->info.data_port = (uint16_t)p;
		return true;
	}
	return false;
}

static void free_outlet(lsl_esp_outlet_t *o) {
	if (o->udp_mcast >= 0) { close(o->udp_mcast); }
	if (o->udp_service >= 0) { close(o->udp_service); }
	if (o->tcp_listen >= 0) { close(o->tcp_listen); }
	if (o->lock) { vSemaphoreDelete(o->lock); }
	free((char *)o->info.name);
	free((char *)o->info.type);
	free((char *)o->info.source_id);
	free((char *)o->info.session_id);
	free((char *)o->info.hostname);
	free((char *)o->info.desc_xml);
	free(o->short_xml);
	free(o->full_xml);
	free(o->clients);
	free(o->udp_buf);
	free(o->udp_reply);
	free(o->push_scratch);
	free(o);
}

/// Allocate and render one of the info XML documents.
static char *render_xml(const lslp_info_t *info, bool full, int *len) {
	size_t cap = 1024 + (full && info->desc_xml ? strlen(info->desc_xml) * 2 : 0);
	for (int attempt = 0; attempt < 4; attempt++, cap *= 2) {
		char *buf = malloc(cap);
		if (!buf) { return NULL; }
		*len = lslp_info_xml(buf, cap, info, full);
		if (*len >= 0) { return buf; }
		free(buf);
	}
	return NULL;
}

lsl_esp_outlet_t *lsl_esp_outlet_create(const lsl_esp_outlet_config_t *config) {
	if (!config || !config->name || !*config->name || config->channel_count < 1 ||
		!lslp_format_size(config->format) || config->nominal_srate < 0) {
		ESP_LOGE(TAG, "invalid outlet config");
		return NULL;
	}
	lsl_esp_outlet_t *o = calloc(1, sizeof *o);
	if (!o) { return NULL; }
	o->udp_mcast = o->udp_service = o->tcp_listen = -1;

	make_uuid(o->uid);
	o->info.uid = o->uid;
	o->info.name = dup_or(config->name, "");
	o->info.type = dup_or(config->type, "");
	o->info.source_id = dup_or(config->source_id, "");
	o->info.session_id = dup_or(config->session_id, "default");
	o->info.hostname = dup_or(config->hostname, "esp32");
	o->info.desc_xml = config->desc_xml ? dup_or(config->desc_xml, "") : NULL;
	o->info.channel_count = config->channel_count;
	o->info.format = config->format;
	o->info.nominal_srate = config->nominal_srate;
	o->info.created_at = lsl_esp_local_clock();
	o->value_bytes = lslp_format_size(config->format) * (size_t)config->channel_count;

	o->max_inlets = config->max_inlets > 0 ? config->max_inlets : 2;
	o->n_slots = o->max_inlets + 2; // spare slots for info / discovery requests
	o->buffer_bytes = config->buffer_bytes > 0 ? config->buffer_bytes : 16384;
	o->task_priority = config->task_priority > 0 ? config->task_priority : 5;
	o->task_core = config->task_core;
	o->lock = xSemaphoreCreateMutex();
	o->clients = calloc((size_t)o->n_slots, sizeof(client_t));
	o->udp_buf = malloc(UDP_MAX);
	o->push_scratch = malloc(lslp_sample_size(config->format, config->channel_count, true));

	size_t max_sample = lslp_sample_size(config->format, config->channel_count, true);
	if (max_sample + 16 > o->buffer_bytes) {
		ESP_LOGE(TAG, "buffer_bytes (%u) is smaller than one sample (%u)",
			(unsigned)o->buffer_bytes, (unsigned)max_sample);
		free_outlet(o);
		return NULL;
	}
	if (!o->info.name || !o->info.type || !o->info.source_id || !o->info.session_id ||
		!o->info.hostname || (config->desc_xml && !o->info.desc_xml) || !o->lock || !o->clients ||
		!o->udp_buf || !o->push_scratch) {
		ESP_LOGE(TAG, "out of memory");
		free_outlet(o);
		return NULL;
	}
	for (int i = 0; i < o->n_slots; i++) {
		o->clients[i].outlet = o;
		o->clients[i].sock = -1;
	}

	if (!open_stream_ports(o, config->base_port ? config->base_port : LSLP_BASE_PORT)) {
		ESP_LOGE(TAG, "no free port in the LSL port range");
		free_outlet(o);
		return NULL;
	}
	o->udp_mcast = open_multicast_socket();
	if (o->udp_mcast < 0) {
		ESP_LOGW(TAG, "multicast discovery unavailable; inlets need KnownPeers");
	}

	// the XML embeds the chosen ports, so render after binding
	o->short_xml = render_xml(&o->info, false, &o->short_len);
	o->full_xml = render_xml(&o->info, true, &o->full_len);
	o->udp_reply_cap = (size_t)(o->short_len > 0 ? o->short_len : 0) + 128;
	o->udp_reply = malloc(o->udp_reply_cap);
	if (!o->short_xml || !o->full_xml || !o->udp_reply) {
		ESP_LOGE(TAG, "out of memory");
		free_outlet(o);
		return NULL;
	}
	if (o->short_len + 80 > UDP_MAX - 28) {
		ESP_LOGW(
			TAG, "stream info is %d bytes; UDP discovery replies may be fragmented", o->short_len);
	}

	o->running = true;
	if (!spawn(o, server_task, "lsl_server", SERVER_STACK, o)) {
		ESP_LOGE(TAG, "could not create server task");
		o->running = false;
		free_outlet(o);
		return NULL;
	}
	ESP_LOGI(TAG, "outlet '%s' (%d x %s, %s rate) on port %u, uid %s", o->info.name,
		o->info.channel_count, lslp_format_name(o->info.format),
		o->info.nominal_srate > 0 ? "regular" : "irregular", (unsigned)o->info.data_port, o->uid);
	return o;
}

void lsl_esp_outlet_destroy(lsl_esp_outlet_t *o) {
	if (!o) { return; }
	o->running = false;
	// unblock client tasks waiting in recv() for a request
	xSemaphoreTake(o->lock, portMAX_DELAY);
	for (int i = 0; i < o->n_slots; i++) {
		if (o->clients[i].in_use && o->clients[i].sock >= 0) {
			shutdown(o->clients[i].sock, SHUT_RDWR);
		}
	}
	xSemaphoreGive(o->lock);
	for (;;) {
		xSemaphoreTake(o->lock, portMAX_DELAY);
		int live = o->live_tasks;
		xSemaphoreGive(o->lock);
		if (live == 0) { break; }
		vTaskDelay(pdMS_TO_TICKS(20));
	}
	free_outlet(o);
}

// ---------------------------------------------------------------------------------------------
// pushing

/// Queue one sample for every streaming inlet. Caller holds the lock.
static void queue_sample(lsl_esp_outlet_t *o, const void *values, double ts, bool may_deduce,
	int *queued, bool *any) {
	uint8_t *s = o->push_scratch;
	for (int i = 0; i < o->n_slots; i++) {
		client_t *c = &o->clients[i];
		if (!c->streaming) { continue; }
		bool with_ts = !may_deduce || c->need_timestamp;
		size_t n = lslp_write_sample(s, o->info.format, o->info.channel_count, values, ts, with_ts);
		// a single writer (us, under the lock) means the free space can only grow until we send
		if (xStreamBufferSpacesAvailable(c->sb) >= n) {
			xStreamBufferSend(c->sb, s, n, 0);
			c->need_timestamp = false;
			queued[i] = 1;
		} else {
			// after a gap the inlet can't deduce the next timestamp; send it explicitly
			c->need_timestamp = true;
			c->dropped++;
			o->dropped_total++;
		}
		*any = true;
	}
}

int lsl_esp_push_chunk(
	lsl_esp_outlet_t *o, const void *data, size_t n_samples, double timestamp) {
	if (!o || !data || n_samples == 0) { return 0; }
	if (timestamp == 0.0) { timestamp = lsl_esp_local_clock(); }
	const double dt = o->info.nominal_srate > 0 ? 1.0 / o->info.nominal_srate : 0.0;
	const bool deduce = dt > 0;

	int queued[o->n_slots];
	memset(queued, 0, sizeof queued);
	bool any = false;
	xSemaphoreTake(o->lock, portMAX_DELAY);
	const uint8_t *p = data;
	for (size_t k = 0; k < n_samples; k++, p += o->value_bytes) {
		double ts = timestamp - (dt * (double)(n_samples - 1 - k));
		// the first sample of a chunk always carries its timestamp (like liblsl's push_chunk)
		queue_sample(o, p, ts, deduce && k > 0, queued, &any);
		if (!any) {
			break; // nobody listening
		}
	}
	xSemaphoreGive(o->lock);
	int count = 0;
	for (int i = 0; i < o->n_slots; i++) { count += queued[i]; }
	return count;
}

int lsl_esp_push_sample(lsl_esp_outlet_t *o, const void *data, double timestamp) {
	return lsl_esp_push_chunk(o, data, 1, timestamp);
}

int lsl_esp_have_consumers(lsl_esp_outlet_t *o) {
	if (!o) { return 0; }
	int n = 0;
	xSemaphoreTake(o->lock, portMAX_DELAY);
	for (int i = 0; i < o->n_slots; i++) { n += o->clients[i].streaming; }
	xSemaphoreGive(o->lock);
	return n;
}

uint32_t lsl_esp_dropped_samples(lsl_esp_outlet_t *o) {
	if (!o) { return 0; }
	xSemaphoreTake(o->lock, portMAX_DELAY);
	uint32_t d = o->dropped_total;
	xSemaphoreGive(o->lock);
	return d;
}

const char *lsl_esp_outlet_uid(const lsl_esp_outlet_t *o) { return o ? o->uid : NULL; }
