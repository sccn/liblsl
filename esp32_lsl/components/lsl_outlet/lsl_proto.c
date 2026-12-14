// SPDX-License-Identifier: MIT
/**
 * @file lsl_proto.c
 * Platform-independent LSL outlet protocol pieces. See lsl_proto.h.
 *
 * Numbers are formatted with integer arithmetic only, so this works with printf builds that
 * lack floating point support (newlib nano).
 */
#include "lsl_proto.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// lsl_esp_format_t values (kept local so this file has no dependency on the public header)
enum { F_FLOAT32 = 1, F_DOUBLE64 = 2, F_INT32 = 4, F_INT16 = 5, F_INT8 = 6, F_INT64 = 7 };

size_t lslp_format_size(int format) {
	switch (format) {
	case F_FLOAT32: return 4;
	case F_DOUBLE64: return 8;
	case F_INT32: return 4;
	case F_INT16: return 2;
	case F_INT8: return 1;
	case F_INT64: return 8;
	default: return 0;
	}
}

const char *lslp_format_name(int format) {
	switch (format) {
	case F_FLOAT32: return "float32";
	case F_DOUBLE64: return "double64";
	case F_INT32: return "int32";
	case F_INT16: return "int16";
	case F_INT8: return "int8";
	case F_INT64: return "int64";
	default: return NULL;
	}
}

// ---------------------------------------------------------------------------------------------
// number formatting

int lslp_format_us(char *out, size_t cap, int64_t us) {
	const char *sign = "";
	uint64_t mag = (uint64_t)us;
	if (us < 0) {
		sign = "-";
		mag = (uint64_t)0 - (uint64_t)us;
	}
	return snprintf(out, cap, "%s%llu.%06llu", sign, (unsigned long long)(mag / 1000000U),
		(unsigned long long)(mag % 1000000U));
}

/// Format a double with up to 9 decimals, trailing zeros removed ("250", "0.5").
static int format_double(char *out, size_t cap, double v) {
	const char *sign = "";
	if (v < 0) {
		sign = "-";
		v = -v;
	}
	if (v > 9.0e9) {
		v = 9.0e9; // out of any sensible range for these fields
	}
	uint64_t whole = (uint64_t)v;
	uint64_t frac = (uint64_t)(((v - (double)whole) * 1e9) + 0.5);
	if (frac >= 1000000000U) {
		whole++;
		frac -= 1000000000U;
	}
	if (frac == 0) { return snprintf(out, cap, "%s%llu", sign, (unsigned long long)whole); }
	char fbuf[16];
	snprintf(fbuf, sizeof fbuf, "%09llu", (unsigned long long)frac);
	size_t n = strlen(fbuf);
	while (n > 0 && fbuf[n - 1] == '0') { fbuf[--n] = 0; }
	return snprintf(out, cap, "%s%llu.%s", sign, (unsigned long long)whole, fbuf);
}

// ---------------------------------------------------------------------------------------------
// stream info fields and XML

/**
 * Text of an <info> child element, exactly as written to the XML (before escaping).
 * Used both for writing the XML and for query matching, so the two always agree.
 * @return the text, or NULL if the field does not exist.
 */
static const char *field_text(
	const lslp_info_t *info, const char *field, size_t flen, char *buf, size_t cap) {
#define IS(lit) (flen == sizeof(lit) - 1 && memcmp(field, lit, flen) == 0)
	if (IS("name")) { return info->name ? info->name : ""; }
	if (IS("type")) { return info->type ? info->type : ""; }
	if (IS("source_id")) { return info->source_id ? info->source_id : ""; }
	if (IS("uid")) { return info->uid ? info->uid : ""; }
	if (IS("session_id")) { return info->session_id ? info->session_id : ""; }
	if (IS("hostname")) { return info->hostname ? info->hostname : ""; }
	if (IS("channel_format")) { return lslp_format_name(info->format); }
	if (IS("version")) { return "1.1"; }
	if (IS("v4address") || IS("v6address")) {
		return ""; // the resolver fills in the sender
	}
	if (IS("v6data_port") || IS("v6service_port")) { return "0"; }
	if (IS("channel_count")) {
		snprintf(buf, cap, "%d", info->channel_count);
		return buf;
	}
	if (IS("v4data_port")) {
		snprintf(buf, cap, "%u", (unsigned)info->data_port);
		return buf;
	}
	if (IS("v4service_port")) {
		snprintf(buf, cap, "%u", (unsigned)info->service_port);
		return buf;
	}
	if (IS("nominal_srate")) {
		format_double(buf, cap, info->nominal_srate);
		return buf;
	}
	if (IS("created_at")) {
		lslp_format_us(buf, cap, (int64_t)(info->created_at * 1e6));
		return buf;
	}
#undef IS
	return NULL;
}

/// Order of the elements in stream_info_impl::write_xml.
static const char *const k_fields[] = {"name", "type", "channel_count", "channel_format",
	"source_id", "nominal_srate", "version", "created_at", "uid", "session_id", "hostname",
	"v4address", "v4data_port", "v4service_port", "v6address", "v6data_port", "v6service_port"};

typedef struct {
	char *p;
	size_t left;
	bool ok;
} sbuf_t;

static void put(sbuf_t *b, const char *s, size_t n) {
	if (!b->ok || n >= b->left) {
		b->ok = false;
		return;
	}
	memcpy(b->p, s, n);
	b->p += n;
	b->left -= n;
	*b->p = 0;
}

static void puts_(sbuf_t *b, const char *s) { put(b, s, strlen(s)); }

static void put_escaped(sbuf_t *b, const char *s) {
	for (; *s; s++) {
		switch (*s) {
		case '&': puts_(b, "&amp;"); break;
		case '<': puts_(b, "&lt;"); break;
		case '>': puts_(b, "&gt;"); break;
		case '"': puts_(b, "&quot;"); break;
		case '\'': puts_(b, "&apos;"); break;
		default: put(b, s, 1);
		}
	}
}

int lslp_info_xml(char *out, size_t cap, const lslp_info_t *info, bool full) {
	if (cap == 0) { return -1; }
	sbuf_t b = {out, cap, true};
	*out = 0;
	puts_(&b, "<?xml version=\"1.0\"?>\n<info>\n");
	for (size_t i = 0; i < sizeof k_fields / sizeof k_fields[0]; i++) {
		char num[40];
		const char *text = field_text(info, k_fields[i], strlen(k_fields[i]), num, sizeof num);
		puts_(&b, "\t<");
		puts_(&b, k_fields[i]);
		puts_(&b, ">");
		put_escaped(&b, text ? text : "");
		puts_(&b, "</");
		puts_(&b, k_fields[i]);
		puts_(&b, ">\n");
	}
	if (full && info->desc_xml && *info->desc_xml) {
		puts_(&b, "\t<desc>");
		puts_(&b, info->desc_xml);
		puts_(&b, "</desc>\n");
	} else {
		{ puts_(&b, "\t<desc />\n"); }
	}
	puts_(&b, "</info>\n");
	return b.ok ? (int)(cap - b.left) : -1;
}

// ---------------------------------------------------------------------------------------------
// query matching

static const char *skip_ws(const char *p, const char *end) {
	while (p < end && isspace((unsigned char)*p)) { p++; }
	return p;
}

bool lslp_query_matches(const lslp_info_t *info, const char *query, size_t len) {
	const char *p = query;
	const char *end = query + len;
	p = skip_ws(p, end);
	if (p == end) {
		return true; // empty query matches everything
	}

	for (;;) {
		// field name
		const char *f = p;
		while (p < end && (isalnum((unsigned char)*p) || *p == '_')) { p++; }
		size_t flen = (size_t)(p - f);
		if (flen == 0) { return false; }
		p = skip_ws(p, end);
		// operator
		bool negate = false;
		if (p < end && *p == '!') {
			negate = true;
			p++;
		}
		if (p >= end || *p != '=') { return false; }
		p = skip_ws(p + 1, end);
		// quoted literal
		if (p >= end || (*p != '\'' && *p != '"')) { return false; }
		char quote = *p++;
		const char *v = p;
		while (p < end && *p != quote) { p++; }
		if (p >= end) { return false; }
		size_t vlen = (size_t)(p - v);
		p++;

		char num[40];
		const char *text = field_text(info, f, flen, num, sizeof num);
		// XPath: comparing a missing element yields false for both = and !=
		if (!text) { return false; }
		bool eq = strlen(text) == vlen && memcmp(text, v, vlen) == 0;
		if (eq == negate) { return false; }

		p = skip_ws(p, end);
		if (p == end) { return true; }
		if (end - p > 4 && memcmp(p, "and", 3) == 0 && isspace((unsigned char)p[3])) {
			p = skip_ws(p + 3, end);
			continue;
		}
		return false; // `or`, functions, ...: unsupported
	}
}

// ---------------------------------------------------------------------------------------------
// samples

size_t lslp_sample_size(int format, int channel_count, bool with_timestamp) {
	return 1 + (with_timestamp ? 8 : 0) + (lslp_format_size(format) * (size_t)channel_count);
}

static uint8_t *write_header(uint8_t *out, double timestamp, bool with_timestamp) {
	if (with_timestamp) {
		*out++ = LSLP_TAG_TRANSMITTED_TIMESTAMP;
		memcpy(out, &timestamp, 8);
		return out + 8;
	}
	*out++ = LSLP_TAG_DEDUCED_TIMESTAMP;
	return out;
}

size_t lslp_write_sample(uint8_t *out, int format, int channel_count, const void *data,
	double timestamp, bool with_timestamp) {
	uint8_t *p = write_header(out, timestamp, with_timestamp);
	size_t n = lslp_format_size(format) * (size_t)channel_count;
	memcpy(p, data, n);
	return (size_t)(p + n - out);
}

size_t lslp_write_test_pattern(uint8_t *out, int format, int channel_count, int offset) {
	uint8_t *p = write_header(out, LSLP_TEST_PATTERN_TIMESTAMP, true);
	for (int k = 0; k < channel_count; k++) {
		const bool neg = (k % 2) == 1;
		// mirrors test_pattern<T>() in sample.cpp, including the modulo for integer types
		switch (format) {
		case F_FLOAT32: {
			float v = (float)(k + offset);
			if (neg) { v = -v; }
			memcpy(p, &v, 4);
			p += 4;
			break;
		}
		case F_DOUBLE64: {
			double v = (double)(k + offset + 16777217LL);
			if (neg) { v = -v; }
			memcpy(p, &v, 8);
			p += 8;
			break;
		}
		case F_INT32: {
			int32_t v = (int32_t)((k + offset + 65537LL) % 2147483647LL);
			if (neg) { v = -v; }
			memcpy(p, &v, 4);
			p += 4;
			break;
		}
		case F_INT16: {
			int16_t v = (int16_t)((k + offset + 257) % 32767);
			if (neg) { v = (int16_t)-v; }
			memcpy(p, &v, 2);
			p += 2;
			break;
		}
		case F_INT8: {
			int8_t v = (int8_t)((k + offset + 1) % 127);
			if (neg) { v = (int8_t)-v; }
			memcpy(p, &v, 1);
			p += 1;
			break;
		}
		case F_INT64: {
			int64_t v = 2147483649LL + offset + k;
			if (neg) { v = -v; }
			memcpy(p, &v, 8);
			p += 8;
			break;
		}
		default: return 0;
		}
	}
	return (size_t)(p - out);
}

// ---------------------------------------------------------------------------------------------
// streamfeed handshake

/// Parse a whole decimal int (liblsl uses std::stoi for these header values). Returns false if
/// `s` is not a number or is out of range.
static bool parse_int(const char *s, int *out) {
	char *end = NULL;
	errno = 0;
	long v = strtol(s, &end, 10);
	if (errno != 0 || end == s || *end != 0 || v < INT_MIN || v > INT_MAX) { return false; }
	*out = (int)v;
	return true;
}

static bool parse_bool(const char *s) { return strcmp(s, "1") == 0 || strcmp(s, "true") == 0; }

bool lslp_parse_feed_request(
	const char *req, size_t len, const lslp_info_t *info, lslp_feed_request_t *out) {
	static const char prefix[] = "LSL:streamfeed/";
	const char *end = req + len;
	const char *p = skip_ws(req, end);
	if ((size_t)(end - p) < sizeof prefix - 1 || memcmp(p, prefix, sizeof prefix - 1) != 0) {
		return false;
	}
	p += sizeof prefix - 1;

	memset(out, 0, sizeof *out);
	if (p >= end || !isdigit((unsigned char)*p)) { return false; }
	while (p < end && isdigit((unsigned char)*p)) {
		out->request_version = (out->request_version * 10) + (*p++ - '0');
	}
	while (p < end && (*p == ' ' || *p == '\t')) { p++; }
	size_t u = 0;
	while (p < end && !isspace((unsigned char)*p) && u + 1 < sizeof out->uid) {
		out->uid[u++] = *p++;
	}
	out->uid[u] = 0;

	out->data_protocol_version = out->request_version;
	out->value_size = (int)lslp_format_size(info->format);
	out->has_ieee754_floats = true;
	out->supports_subnormals = true;
	out->max_buffer_length = 1;

	// skip to the end of the request line, then read `Key: value` lines until a blank line
	while (p < end && *p != '\n') { p++; }
	while (p < end) {
		p++; // past '\n'
		const char *ls = p;
		while (p < end && *p != '\n') { p++; }
		const char *le = p;
		if (le > ls && le[-1] == '\r') { le--; }
		if (le == ls) {
			break; // blank line ends the headers
		}

		char line[128];
		size_t n = (size_t)(le - ls);
		if (n >= sizeof line) { continue; }
		memcpy(line, ls, n);
		line[n] = 0;
		char *semi = strchr(line, ';'); // strip comments
		if (semi) { *semi = 0; }
		char *colon = strchr(line, ':');
		if (!colon) { continue; }
		*colon = 0;
		for (char *c = line; *c; c++) { *c = (char)tolower((unsigned char)*c); }
		char *key = line;
		char *val = colon + 1;
		while (isspace((unsigned char)*key)) { key++; }
		for (char *e = key + strlen(key); e > key && isspace((unsigned char)e[-1]);) { *--e = 0; }
		while (isspace((unsigned char)*val)) { val++; }
		for (char *e = val + strlen(val); e > val && isspace((unsigned char)e[-1]);) { *--e = 0; }

		if (!strcmp(key, "value-size")) {
			if (!parse_int(val, &out->value_size)) { return false; }
		} else if (!strcmp(key, "has-ieee754-floats")) {
			out->has_ieee754_floats = parse_bool(val);
		} else if (!strcmp(key, "supports-subnormals")) {
			out->supports_subnormals = parse_bool(val);
		} else if (!strcmp(key, "max-buffer-length")) {
			if (!parse_int(val, &out->max_buffer_length)) { return false; }
		} else if (!strcmp(key, "data-protocol-version") || !strcmp(key, "protocol-version")) {
			if (!parse_int(val, &out->data_protocol_version)) { return false; }
		}
	}
	return true;
}

int lslp_feed_response(char *out, size_t cap, const lslp_info_t *info,
	const lslp_feed_request_t *req, bool *accepted) {
	*accepted = false;
	int v = LSLP_PROTOCOL_VERSION;
	if (req->request_version / 100 > v / 100) {
		return snprintf(out, cap, "LSL/%d 505 Version not supported\r\n", v);
	}
	if (req->uid[0] && strcmp(req->uid, info->uid) != 0) {
		return snprintf(out, cap, "LSL/%d 404 Not found\r\n", v);
	}
	// liblsl would fall back to the portable 1.00 protocol in these cases; we only speak 1.10
	if (req->request_version < 110 || req->data_protocol_version < 110 ||
		req->value_size != (int)lslp_format_size(info->format) || !req->has_ieee754_floats) {
		return snprintf(out, cap, "LSL/%d 505 This outlet only supports data protocol 1.10\r\n", v);
	}

	// ask the inlet to flush subnormals if it can't represent them (floating point formats)
	bool suppress =
		(info->format == F_FLOAT32 || info->format == F_DOUBLE64) && !req->supports_subnormals;
	int n = snprintf(out, cap,
		"LSL/%d 200 OK\r\n"
		"UID: %s\r\n"
		"Byte-Order: %d\r\n"
		"Suppress-Subnormals: %d\r\n"
		"Data-Protocol-Version: %d\r\n"
		"\r\n",
		v, info->uid, LSLP_LITTLE_ENDIAN, suppress ? 1 : 0, LSLP_PROTOCOL_VERSION);
	if (n < 0 || (size_t)n >= cap) { return -1; }
	*accepted = true;
	return n;
}

// ---------------------------------------------------------------------------------------------
// time synchronization

int lslp_timedata_reply(
	char *out, size_t cap, const char *body, size_t body_len, int64_t t1_us, int64_t t2_us) {
	const char *p = body;
	const char *end = body + body_len;
	const char *tok[2];
	size_t tlen[2];
	for (int i = 0; i < 2; i++) {
		p = skip_ws(p, end);
		tok[i] = p;
		while (p < end && !isspace((unsigned char)*p)) {
			char c = *p;
			bool ok = isdigit((unsigned char)c) || c == '-' || c == '+' ||
					  (i == 1 && (c == '.' || c == 'e' || c == 'E'));
			if (!ok) { return -1; }
			p++;
		}
		tlen[i] = (size_t)(p - tok[i]);
		if (tlen[i] == 0 || tlen[i] > 40) { return -1; }
	}
	char t1[32];
	char t2[32];
	lslp_format_us(t1, sizeof t1, t1_us);
	lslp_format_us(t2, sizeof t2, t2_us);
	int n = snprintf(out, cap, " %.*s %.*s %s %s", (int)tlen[0], tok[0], (int)tlen[1], tok[1],
		t1, t2);
	return (n < 0 || (size_t)n >= cap) ? -1 : n;
}
