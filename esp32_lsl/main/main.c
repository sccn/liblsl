// SPDX-License-Identifier: MIT
/**
 * Example: stream 4 channels of sine waves over LSL from an ESP32.
 *
 * Set the Wi-Fi credentials with `idf.py menuconfig` -> "LSL example", build and flash,
 * then on a PC on the same network:
 *
 *     python -c "import pylsl; i = pylsl.StreamInlet(pylsl.resolve_byprop('name', 'ESP32Sine')[0]); print(i.pull_sample())"
 *
 * or open the stream in LabRecorder.
 */
#include <math.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lsl_outlet.h"
#include "nvs_flash.h"

static const char *TAG = "example";

#define N_CHANNELS 4
#define SRATE CONFIG_EXAMPLE_SRATE
#define LOOP_PERIOD_MS 20 // push every 20 ms (5 samples per chunk at 250 Hz)
#define MAX_CHUNK 64

// ---- Wi-Fi station (standard ESP-IDF boilerplate) ----

static EventGroupHandle_t s_wifi_events;
#define GOT_IP_BIT BIT0

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
	if (base == WIFI_EVENT && (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_DISCONNECTED)) {
		if (id == WIFI_EVENT_STA_DISCONNECTED) { ESP_LOGW(TAG, "Wi-Fi disconnected, retrying"); }
		esp_wifi_connect();
	} else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
		ip_event_got_ip_t *e = data;
		ESP_LOGI(TAG, "got IP " IPSTR, IP2STR(&e->ip_info.ip));
		xEventGroupSetBits(s_wifi_events, GOT_IP_BIT);
	}
}

static void wifi_connect(void) {
	esp_err_t err = nvs_flash_init();
	if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
		ESP_ERROR_CHECK(nvs_flash_erase());
		err = nvs_flash_init();
	}
	ESP_ERROR_CHECK(err);

	s_wifi_events = xEventGroupCreate();
	ESP_ERROR_CHECK(esp_netif_init());
	ESP_ERROR_CHECK(esp_event_loop_create_default());
	esp_netif_t *netif = esp_netif_create_default_wifi_sta();
	esp_netif_set_hostname(netif, "esp32-lsl");

	wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
	ESP_ERROR_CHECK(esp_wifi_init(&init));
	ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
	ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, NULL));

	wifi_config_t cfg = {0};
	strncpy((char *)cfg.sta.ssid, CONFIG_EXAMPLE_WIFI_SSID, sizeof cfg.sta.ssid);
	strncpy((char *)cfg.sta.password, CONFIG_EXAMPLE_WIFI_PASSWORD, sizeof cfg.sta.password);
	ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
	ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
	ESP_ERROR_CHECK(esp_wifi_start());

	// Power save makes the station sleep through multicast discovery queries and adds latency.
	ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

	xEventGroupWaitBits(s_wifi_events, GOT_IP_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
}

// ---- LSL ----

void app_main(void) {
	wifi_connect();

	lsl_esp_outlet_config_t cfg = {
		.name = CONFIG_EXAMPLE_STREAM_NAME,
		.type = "Sine",
		.source_id = "esp32-sine-1", // make this unique per device, e.g. from the MAC address
		.channel_count = N_CHANNELS,
		.format = LSL_ESP_FLOAT32,
		.nominal_srate = SRATE,
		.hostname = "esp32-lsl",
		.desc_xml = "<channels>"
					"<channel><label>S1</label><unit>au</unit></channel>"
					"<channel><label>S2</label><unit>au</unit></channel>"
					"<channel><label>S3</label><unit>au</unit></channel>"
					"<channel><label>S4</label><unit>au</unit></channel>"
					"</channels>"
					"<acquisition><manufacturer>Espressif</manufacturer></acquisition>",
		.task_core = 0, // network on core 0, acquisition below on core 1
	};
	lsl_esp_outlet_t *outlet = lsl_esp_outlet_create(&cfg);
	if (!outlet) {
		ESP_LOGE(TAG, "could not create the outlet");
		return;
	}

	// Acquisition loop. Samples are produced on an exact SRATE grid derived from the start
	// time, so timestamps stay accurate however late the task wakes up. With real hardware
	// you would read the ADC's FIFO here and timestamp from its data-ready interrupt.
	static float chunk[MAX_CHUNK][N_CHANNELS];
	const double t_start = lsl_esp_local_clock();
	uint64_t n_sent = 0;
	TickType_t wake = xTaskGetTickCount();
	double last_report = t_start;

	for (;;) {
		vTaskDelayUntil(&wake, pdMS_TO_TICKS(LOOP_PERIOD_MS));
		double now = lsl_esp_local_clock();
		uint64_t due = (uint64_t)((now - t_start) * SRATE);
		size_t n = due > n_sent ? (size_t)(due - n_sent) : 0;
		if (n > MAX_CHUNK) { n = MAX_CHUNK; }
		if (n == 0) { continue; }

		for (size_t k = 0; k < n; k++) {
			double t = (double)(n_sent + k) / SRATE;
			for (int ch = 0; ch < N_CHANNELS; ch++) {
				chunk[k][ch] = (float)sin(2 * M_PI * (1.0 + ch) * t); // 1, 2, 3, 4 Hz
			}
		}
		double t_last = t_start + ((double)(n_sent + n - 1) / SRATE);
		lsl_esp_push_chunk(outlet, chunk, n, t_last);
		n_sent += n;

		if (now - last_report > 5.0) {
			last_report = now;
			ESP_LOGI(TAG, "%llu samples, %d inlet(s), %lu dropped", (unsigned long long)n_sent,
				lsl_esp_have_consumers(outlet), (unsigned long)lsl_esp_dropped_samples(outlet));
		}
	}
}
