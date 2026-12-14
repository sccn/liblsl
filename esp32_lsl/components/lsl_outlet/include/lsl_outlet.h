// SPDX-License-Identifier: MIT
/**
 * @file lsl_outlet.h
 * Minimal Lab Streaming Layer (LSL) outlet for the ESP32.
 *
 * This is not a port of liblsl. It is a small, from-scratch implementation of the outlet
 * side of the LSL wire protocol (data protocol 1.10) so that any regular liblsl inlet
 * (pylsl, LabRecorder, LSL apps, ...) can discover the device, synchronize clocks with it,
 * and receive its samples.
 *
 * Supported:
 *  - discovery via UDP multicast/broadcast (port 16571) and unicast (KnownPeers)
 *  - time synchronization (LSL:timedata)
 *  - LSL:shortinfo / LSL:fullinfo / LSL:streamfeed/110 over TCP
 *  - numeric channel formats (float32, double64, int8/16/32/64)
 *  - multiple simultaneous inlets
 *
 * Not supported:
 *  - string streams, IPv6, the legacy 1.00 data protocol
 *  - full XPath queries: only `field='value'` terms joined with `and` are matched
 *    (this covers resolve_stream(), resolve_byprop() and resolve_streams()).
 *
 * Thread safety: all functions may be called from any task. Pushing is non-blocking; if an
 * inlet's send buffer is full the sample is dropped for that inlet.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Channel formats. Values match liblsl's lsl_channel_format_t.
// A C enum cannot choose a smaller base type, so performance-enum-size does not apply.
typedef enum { // NOLINT(performance-enum-size)
	LSL_ESP_FLOAT32 = 1,
	LSL_ESP_DOUBLE64 = 2,
	LSL_ESP_INT32 = 4,
	LSL_ESP_INT16 = 5,
	LSL_ESP_INT8 = 6,
	LSL_ESP_INT64 = 7,
} lsl_esp_format_t;

/// Use as nominal_srate for irregular streams (markers, events).
#define LSL_ESP_IRREGULAR_RATE 0.0

typedef struct {
	const char *name;		  ///< Stream name (required).
	const char *type;		  ///< Content type, e.g. "EEG" (may be NULL).
	const char *source_id;	  ///< Unique source id, e.g. serial number (recommended, may be NULL).
	int channel_count;		  ///< Number of channels (required, >= 1).
	lsl_esp_format_t format;  ///< Channel format (required).
	double nominal_srate;	  ///< Nominal sampling rate in Hz, or LSL_ESP_IRREGULAR_RATE.

	/// Optional XML placed inside <desc>...</desc> of the full stream info, for example
	/// "<channels><channel><label>C3</label></channel></channels>". Sent verbatim, so it must
	/// be well-formed. May be NULL.
	const char *desc_xml;

	const char *hostname;	  ///< Reported hostname. NULL = "esp32".
	const char *session_id;	  ///< Must match the inlets' lab.SessionID. NULL = "default".

	/// First port to try for the per-stream UDP service port and TCP data port. The outlet
	/// takes the first free one in [base_port, base_port + 32). 0 = 16572 (liblsl's BasePort).
	uint16_t base_port;

	int max_inlets;			  ///< Max simultaneous inlets. 0 = 2.
	size_t buffer_bytes;	  ///< Per-inlet send buffer in bytes. 0 = 16384.
	int task_priority;		  ///< Priority of the network tasks. 0 = 5.
	int task_core;			  ///< Core to pin the network tasks to, or -1 for no affinity. 0 = core 0.
} lsl_esp_outlet_config_t;

typedef struct lsl_esp_outlet lsl_esp_outlet_t;

/**
 * Create an outlet and start serving it.
 *
 * The network interface must already be up and have an IPv4 address; multicast group
 * membership is set up here. For reliable discovery over Wi-Fi, disable Wi-Fi power save
 * first (esp_wifi_set_ps(WIFI_PS_NONE)), or the station will miss multicast queries.
 *
 * @return The outlet, or NULL on error (details are logged).
 */
lsl_esp_outlet_t *lsl_esp_outlet_create(const lsl_esp_outlet_config_t *config);

/// Stop serving and free the outlet. Blocks until its tasks have exited.
void lsl_esp_outlet_destroy(lsl_esp_outlet_t *outlet);

/**
 * The LSL clock of this device, in seconds (monotonic, arbitrary epoch).
 * Use it to timestamp samples at acquisition time.
 */
double lsl_esp_local_clock(void);

/**
 * Push one sample.
 * @param data channel_count values of the outlet's channel format.
 * @param timestamp Capture time from lsl_esp_local_clock(), or 0.0 for "now".
 * @return Number of inlets the sample was queued for (0 if none are connected).
 */
int lsl_esp_push_sample(lsl_esp_outlet_t *outlet, const void *data, double timestamp);

/**
 * Push n_samples samples stored back to back (sample-major).
 * @param timestamp Capture time of the *last* sample, or 0.0 for "now". With a regular
 *   nominal_srate the earlier samples are back-dated by 1/srate each and only the first one
 *   carries an explicit timestamp on the wire; with an irregular rate all samples get this
 *   timestamp.
 * @return Number of inlets the chunk was queued for.
 */
int lsl_esp_push_chunk(
	lsl_esp_outlet_t *outlet, const void *data, size_t n_samples, double timestamp);

/// Number of inlets currently receiving data.
int lsl_esp_have_consumers(lsl_esp_outlet_t *outlet);

/// Total samples dropped because an inlet's buffer was full (summed over inlets).
uint32_t lsl_esp_dropped_samples(lsl_esp_outlet_t *outlet);

/// The stream's UID (useful for logging).
const char *lsl_esp_outlet_uid(const lsl_esp_outlet_t *outlet);

#ifdef __cplusplus
}
#endif
