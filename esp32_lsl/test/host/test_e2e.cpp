// SPDX-License-Identifier: MIT
// End-to-end test: ESP32 outlet component (on the host shim) <-> real liblsl inlets.
//
// For every channel format an outlet pushes a known sequence; liblsl inlets resolve it, read the
// full info, and check every value and timestamp. Also checks raw multicast/broadcast discovery,
// time correction, two inlets on one outlet, and that a non-matching query finds nothing.
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <lsl_cpp.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "lsl_outlet.h"

static int failures = 0;
#define CHECK(cond, ...)                                                                           \
	do {                                                                                           \
		if (!(cond)) {                                                                             \
			failures++;                                                                            \
			std::printf("FAIL %s:%d: ", __FILE__, __LINE__);                                       \
			std::printf(__VA_ARGS__);                                                              \
			std::printf("\n");                                                                     \
		}                                                                                          \
	} while (0)

// value of channel k in sample i: fits every format, alternating sign
static double expected_value(uint64_t i, int k) {
	auto v = static_cast<double>((i + static_cast<uint64_t>(k)) % 100);
	return (k % 2) ? -v : v;
}

struct Producer {
	const char *fmt_name;
	lsl_esp_format_t fmt;
	double srate;
	int chunk; // samples per push (1 = push_sample)
	int nch;
	lsl_esp_outlet_t *outlet = nullptr;
	double t0 = 0;
	std::atomic<bool> stop{false};
	std::thread th;

	std::string name() const { return std::string("EspHost_") + fmt_name; }

	template <typename T> void fill(std::vector<uint8_t> &buf, uint64_t first, int n) {
		buf.resize(sizeof(T) * nch * n);
		T *p = reinterpret_cast<T *>(buf.data());
		for (int s = 0; s < n; s++) {
			for (int k = 0; k < nch; k++) {
				p[(s * nch) + k] = static_cast<T>(expected_value(first + s, k));
			}
		}
	}

	void run() {
		std::vector<uint8_t> buf;
		t0 = lsl_esp_local_clock();
		uint64_t i = 0;
		auto start = std::chrono::steady_clock::now();
		while (!stop) {
			switch (fmt) {
			case LSL_ESP_FLOAT32: fill<float>(buf, i, chunk); break;
			case LSL_ESP_DOUBLE64: fill<double>(buf, i, chunk); break;
			case LSL_ESP_INT32: fill<int32_t>(buf, i, chunk); break;
			case LSL_ESP_INT16: fill<int16_t>(buf, i, chunk); break;
			case LSL_ESP_INT8: fill<int8_t>(buf, i, chunk); break;
			case LSL_ESP_INT64: fill<int64_t>(buf, i, chunk); break;
			}
			double t_last = t0 + (static_cast<double>(i + chunk - 1) / srate);
			if (chunk == 1) {
				lsl_esp_push_sample(outlet, buf.data(), t_last);
			} else {
				lsl_esp_push_chunk(outlet, buf.data(), chunk, t_last);
			}
			i += chunk;
			std::this_thread::sleep_until(start + std::chrono::microseconds(static_cast<int64_t>(
													  1e6 * static_cast<double>(i) / srate)));
		}
	}
};

template <typename T> static void check_stream(Producer &p) {
	auto found = lsl::resolve_stream("name", p.name(), 1, 5.0);
	CHECK(found.size() == 1, "%s: resolve found %zu streams", p.name().c_str(), found.size());
	if (found.empty()) { return; }
	CHECK(found[0].channel_count() == p.nch, "%s: channel_count", p.name().c_str());
	CHECK(found[0].nominal_srate() == p.srate, "%s: srate %f", p.name().c_str(),
		found[0].nominal_srate());
	CHECK(found[0].type() == "Test", "%s: type", p.name().c_str());

	lsl::stream_inlet inlet(found[0], 360, 0, false);
	inlet.open_stream(5.0);

	auto full = inlet.info(5.0);
	std::string label = full.desc().child("channels").child("channel").child_value("label");
	CHECK(label == "C0", "%s: desc label '%s'", p.name().c_str(), label.c_str());

	std::vector<T> s;
	int n_ok = 0;
	int n_bad = 0;
	double prev_ts = 0;
	for (int n = 0; n < 300; n++) {
		double ts = inlet.pull_sample(s, 5.0);
		if (ts == 0.0) {
			CHECK(false, "%s: pull timed out after %d samples", p.name().c_str(), n);
			break;
		}
		// the timestamp identifies the sample index exactly
		double fi = (ts - p.t0) * p.srate;
		auto i = static_cast<uint64_t>(std::llround(fi));
		bool ok = std::fabs(fi - static_cast<double>(i)) < 1e-3;
		for (int k = 0; k < p.nch; k++) {
			ok = ok && static_cast<double>(s[k]) == expected_value(i, k);
		}
		if (n > 0) { ok = ok && std::fabs(((ts - prev_ts) * p.srate) - 1.0) < 1e-3; }
		if (!ok && n_bad++ < 3) {
			std::printf("  %s sample %d: ts index %.4f ch0 %g ch1 %g\n", p.name().c_str(), n, fi,
				static_cast<double>(s[0]), static_cast<double>(s[1]));
		}
		n_ok += ok;
		prev_ts = ts;
	}
	CHECK(n_bad == 0, "%s: %d bad samples", p.name().c_str(), n_bad);
	std::printf("  %-18s %d samples ok\n", p.name().c_str(), n_ok);
}

// send a raw discovery query and wait for the reply
static bool raw_query(const char *addr, const std::string &query, std::string *reply) {
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	int one = 1;
	setsockopt(s, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
	sockaddr_in me{};
	me.sin_family = AF_INET;
	if (bind(s, reinterpret_cast<sockaddr *>(&me), sizeof me) != 0) {
		close(s);
		return false;
	}
	socklen_t ml = sizeof me;
	getsockname(s, reinterpret_cast<sockaddr *>(&me), &ml);
	std::string msg =
		"LSL:shortinfo\r\n" + query + "\r\n" + std::to_string(ntohs(me.sin_port)) + " 4242\r\n";
	sockaddr_in to{};
	to.sin_family = AF_INET;
	to.sin_port = htons(16571);
	inet_pton(AF_INET, addr, &to.sin_addr);
	timeval tv{1, 0};
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	sendto(s, msg.data(), msg.size(), 0, reinterpret_cast<sockaddr *>(&to), sizeof to);
	char buf[4096];
	ssize_t n = recv(s, buf, sizeof buf - 1, 0);
	close(s);
	if (n <= 0) { return false; }
	reply->assign(buf, static_cast<size_t>(n));
	return true;
}

static int run() {
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	Producer producers[] = {
		{"float32", LSL_ESP_FLOAT32, 100, 1, 8},
		{"double64", LSL_ESP_DOUBLE64, 100, 1, 3},
		{"int32", LSL_ESP_INT32, 200, 4, 5},
		{"int16", LSL_ESP_INT16, 500, 5, 3},
		{"int8", LSL_ESP_INT8, 250, 10, 7},
		{"int64", LSL_ESP_INT64, 100, 1, 2},
	};
	for (auto &p : producers) {
		std::string desc = "<channels>";
		for (int k = 0; k < p.nch; k++) {
			desc += "<channel><label>C" + std::to_string(k) + "</label></channel>";
		}
		desc += "</channels>";
		std::string name = p.name();
		// name, type, source_id, channel_count, format, nominal_srate, desc_xml; the rest default
		lsl_esp_outlet_config_t cfg{
			name.c_str(), "Test", name.c_str(), p.nch, p.fmt, p.srate, desc.c_str()};
		cfg.max_inlets = 2;
		cfg.task_core = -1;
		p.outlet = lsl_esp_outlet_create(&cfg); // copies all strings
		CHECK(p.outlet, "create %s", name.c_str());
		if (!p.outlet) { return 1; }
		p.th = std::thread([&p] { p.run(); });
	}

	try {
		std::printf("raw discovery:\n");
		for (const char *addr : {"239.255.172.215", "224.0.0.183", "255.255.255.255"}) {
			std::string reply;
			bool got = raw_query(addr, "session_id='default' and name='EspHost_float32'", &reply);
			bool ok = got && reply.rfind("4242\r\n<?xml", 0) == 0 &&
					  reply.find(lsl_esp_outlet_uid(producers[0].outlet)) != std::string::npos;
			const char *result = "no reply";
			if (ok) {
				result = "ok";
			} else if (got) {
				result = "bad reply";
			}
			std::printf("  %-16s %s\n", addr, result);
			CHECK(ok, "discovery via %s", addr);
		}

		std::printf("streams:\n");
		check_stream<float>(producers[0]);
		check_stream<double>(producers[1]);
		check_stream<int32_t>(producers[2]);
		check_stream<int16_t>(producers[3]);
		check_stream<char>(producers[4]);
		check_stream<int64_t>(producers[5]);

		std::printf("time correction:\n");
		{
			auto found = lsl::resolve_stream("name", producers[0].name(), 1, 5.0);
			lsl::stream_inlet inlet(found.at(0));
			double tc = inlet.time_correction(5.0);
			double expected = lsl::local_clock() - lsl_esp_local_clock();
			std::printf("  correction %.6f s, expected %.6f s\n", tc, expected);
			CHECK(std::fabs(tc - expected) < 0.002, "time correction off by %g s", tc - expected);
		}

		std::printf("two inlets on one outlet:\n");
		{
			auto found = lsl::resolve_stream("name", producers[1].name(), 1, 5.0);
			lsl::stream_inlet a(found.at(0));
			lsl::stream_inlet b(found.at(0));
			a.open_stream(5.0);
			b.open_stream(5.0);
			std::vector<double> s;
			double ta = a.pull_sample(s, 5.0);
			double tb = b.pull_sample(s, 5.0);
			int consumers = lsl_esp_have_consumers(producers[1].outlet);
			const bool both = ta > 0 && tb > 0;
			std::printf("  consumers %d, both received: %s\n", consumers, both ? "yes" : "no");
			const bool two_inlets_ok = consumers == 2 && both;
			CHECK(two_inlets_ok, "two inlets");
			// a third one is refused by max_inlets = 2 while these are open
			lsl::stream_inlet c(found.at(0));
			bool refused = false;
			try {
				c.open_stream(2.0);
			} catch (std::exception &) { refused = true; }
			std::printf("  third inlet refused: %s\n", refused ? "yes" : "no");
		}

		std::printf("queries:\n");
		{
			auto none = lsl::resolve_stream("name", "does_not_exist", 1, 1.0);
			CHECK(none.empty(), "non-matching name found %zu", none.size());
			auto by_type = lsl::resolve_stream("type", "Test", 6, 3.0);
			std::printf("  by type: %zu streams (expect 6)\n", by_type.size());
			CHECK(by_type.size() == 6, "type query");
			auto all = lsl::resolve_streams(2.0);
			size_t ours = 0;
			for (auto &i : all) { ours += i.name().rfind("EspHost_", 0) == 0; }
			CHECK(ours == 6, "resolve_streams found %zu of ours", ours);
		}
	} catch (const std::exception &e) {
		// e.g. a stream that was not found (found.at(0)); still stop the producers below
		CHECK(false, "unexpected exception: %s", e.what());
	}

	for (auto &p : producers) {
		p.stop = true;
		p.th.join();
		lsl_esp_outlet_destroy(p.outlet);
	}
	std::printf(failures ? "\n%d FAILURE(S)\n" : "\nALL OK\n", failures);
	return failures ? 1 : 0;
}

int main() {
	try {
		return run();
	} catch (const std::exception &e) {
		std::printf("\nFAILURE: unexpected exception: %s\n", e.what());
		return 1;
	}
}
