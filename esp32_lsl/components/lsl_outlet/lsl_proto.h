// SPDX-License-Identifier: MIT
/**
 * @file lsl_proto.h
 * Platform-independent pieces of the LSL outlet wire protocol (private to the component).
 *
 * Everything here is pure C with no OS or socket dependencies, so it can be unit tested on
 * a host. The references point at the liblsl sources this mirrors.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "lsl_outlet assumes a little-endian target (as the ESP32 is)"
#endif

/// Data protocol version spoken (1.10). See tcp_server.cpp / data_receiver.cpp.
#define LSLP_PROTOCOL_VERSION 110
/// Port that multicast/broadcast discovery queries are sent to (api_config: MulticastPort).
#define LSLP_MULTICAST_PORT 16571
/// First per-stream port (api_config: BasePort) and number of ports tried (PortRange).
#define LSLP_BASE_PORT 16572
#define LSLP_PORT_RANGE 32
/// Byte order value sent on the wire for little endian (util/endian.hpp: LSL_LITTLE_ENDIAN).
#define LSLP_LITTLE_ENDIAN 1234

/// Sample tags (sample.h).
#define LSLP_TAG_DEDUCED_TIMESTAMP 1
#define LSLP_TAG_TRANSMITTED_TIMESTAMP 2
/// Timestamp of the two test-pattern samples (sample.cpp: assign_test_pattern).
#define LSLP_TEST_PATTERN_TIMESTAMP 123456.789

/// Stream description (the fields of liblsl's stream_info_impl that go on the wire).
typedef struct {
	const char *name;
	const char *type;
	const char *source_id;
	const char *uid;
	const char *session_id;
	const char *hostname;
	const char *desc_xml; // inner XML of <desc> in the full info (may be NULL)
	int channel_count;
	int format; // lsl_esp_format_t value
	double nominal_srate;
	double created_at;
	uint16_t data_port;	   // TCP
	uint16_t service_port; // UDP
} lslp_info_t;

/// Bytes per value of a channel format, or 0 if unsupported.
size_t lslp_format_size(int format);

/// Format name as used in the <channel_format> element, or NULL if unsupported.
const char *lslp_format_name(int format);

/**
 * Write the stream info XML (stream_info_impl::write_xml).
 * @param full true for the full info (with desc_xml inside <desc>), false for the short info.
 * @return Length written (excluding NUL), or -1 if it did not fit.
 */
int lslp_info_xml(char *out, size_t cap, const lslp_info_t *info, bool full);

/**
 * Evaluate a resolver query against the info.
 *
 * liblsl evaluates queries as XPath. This supports the subset that liblsl's own resolve
 * functions generate: `field='value'` or `field!='value'` terms (either quote style) joined
 * with `and`. Anything else (functions, `or`, comparisons) does not match.
 */
bool lslp_query_matches(const lslp_info_t *info, const char *query, size_t len);

/// Serialized size of one sample: tag + optional timestamp + values.
size_t lslp_sample_size(int format, int channel_count, bool with_timestamp);

/**
 * Serialize one sample in data protocol 1.10 (sample::save_streambuf, little endian).
 * @param timestamp written only if with_timestamp; otherwise the deduced-timestamp tag is used.
 * @return Bytes written (lslp_sample_size()).
 */
size_t lslp_write_sample(uint8_t *out, int format, int channel_count, const void *data,
	double timestamp, bool with_timestamp);

/**
 * Serialize the test-pattern sample with the given offset (sample::assign_test_pattern).
 * The outlet sends offsets 4 then 2 right after the streamfeed response header; the inlet
 * compares them byte for byte with its own.
 * @return Bytes written, or 0 for an unsupported format.
 */
size_t lslp_write_test_pattern(uint8_t *out, int format, int channel_count, int offset);

/// Parsed `LSL:streamfeed/<ver> <uid>` request (tcp_server.cpp: handle_read_feedparams).
typedef struct {
	int request_version;	   // from the request line
	char uid[64];			   // requested UID (may be empty)
	int data_protocol_version; // client's Data-Protocol-Version header
	int value_size;			   // client's Value-Size (defaults to ours)
	bool has_ieee754_floats;
	bool supports_subnormals;
	int max_buffer_length; // samples the client wants buffered; 0 = no data, header only
} lslp_feed_request_t;

/**
 * Parse a streamfeed request: the request line and the header block ending in a blank line.
 * @return false if the request line is not `LSL:streamfeed/<number>`.
 */
bool lslp_parse_feed_request(
	const char *req, size_t len, const lslp_info_t *info, lslp_feed_request_t *out);

/**
 * Build the response header for a parsed streamfeed request.
 * @param accepted set to true if streaming should go ahead (status 200).
 * @return Length written, or -1 if it did not fit.
 */
int lslp_feed_response(char *out, size_t cap, const lslp_info_t *info,
	const lslp_feed_request_t *req, bool *accepted);

/**
 * Build the reply to an `LSL:timedata` UDP packet (udp_server.cpp: process_timedata_request).
 * @param body the packet after the `LSL:timedata` line: `<wave_id> <t0>`.
 * @param t1_us receive time, t2_us send time, both lsl_esp_local_clock() in microseconds.
 * @return Length written, or -1 if the body is malformed or the reply does not fit.
 *
 * The reply is ` <wave_id> <t0> <t1> <t2>`. wave_id and t0 are echoed verbatim, so the
 * inlet gets back exactly the value it sent; t1/t2 are formatted without floating point.
 */
int lslp_timedata_reply(
	char *out, size_t cap, const char *body, size_t body_len, int64_t t1_us, int64_t t2_us);

/// Format a microsecond time as seconds with 6 decimals ("12.000345"). Returns length.
int lslp_format_us(char *out, size_t cap, int64_t us);

#ifdef __cplusplus
}
#endif
