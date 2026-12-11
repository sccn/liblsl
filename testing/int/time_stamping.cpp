#include "../common/comma_locale.hpp"
#include "common.h"
#include "socket_utils.h"
#include "stream_info_impl.h"
#include "udp_server.h"
#include <asio/io_context.hpp>
#include <asio/ip/udp.hpp>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using asio::ip::udp;

TEST_CASE("locale-independent timedata formatting and parsing", "[timesync][locale]") {
	CommaLocale comma;
	char buf[64];
	const double val = 123456.789012345;
	const int n = lsl::format_c_double(buf, sizeof(buf), val);
	REQUIRE(n > 0);
	CHECK(std::strchr(buf, ',') == nullptr);
	CHECK(std::strchr(buf, '.') != nullptr);

	const char *p = buf;
	double parsed = 0.0;
	REQUIRE(lsl::parse_c_double(p, buf + n, parsed));
	CHECK(parsed == Catch::Approx(val).epsilon(1e-14));

	const char *csv = " 42 123.456,789.012,-17";
	const char *end = csv + std::strlen(csv);
	int a = 0, d = 0;
	double b = 0.0, c = 0.0;
	p = csv;
	REQUIRE(lsl::parse_c_int(p, end, a));
	REQUIRE(lsl::parse_c_double(p, end, b));
	REQUIRE(p < end);
	REQUIRE(*p == ',');
	++p;
	REQUIRE(lsl::parse_c_double(p, end, c));
	REQUIRE(p < end);
	REQUIRE(*p == ',');
	++p;
	REQUIRE(lsl::parse_c_int(p, end, d));
	CHECK(a == 42);
	CHECK(b == Catch::Approx(123.456));
	CHECK(c == Catch::Approx(789.012));
	CHECK(d == -17);
}

#if defined(__linux__) || defined(__APPLE__)
TEST_CASE("socket kernel receive and transmit timestamps", "[timesync][basic]") {
	asio::io_context ctx;
	udp_socket rx_sock(ctx, udp::endpoint(asio::ip::address_v4::loopback(), 0));
	udp_socket tx_sock(ctx, udp::endpoint(asio::ip::address_v4::loopback(), 0));
	const auto rx_caps = lsl::enable_socket_timestamps(rx_sock);
	const auto tx_caps = lsl::enable_socket_timestamps(tx_sock);
	REQUIRE(rx_caps.rx_kernel);

	const char payload[] = "ping";
	uint32_t tx_counter = 0;
	lsl::tx_timestamps tx{};
	asio::error_code ec;
	// Send one warm-up packet (Linux occasionally skips stamping the very first datagram after
	// enabling SO_TIMESTAMPING) and drain it.
	lsl::send_with_tx_timestamp(tx_sock, payload, sizeof(payload), rx_sock.local_endpoint(),
		tx_caps.tx_kernel, tx_counter, tx, ec);
	REQUIRE_FALSE(ec);
	std::this_thread::sleep_for(std::chrono::milliseconds(5));
	char buf[64];
	udp::endpoint from;
	lsl::rx_timestamps rx{};
	lsl::receive_with_rx_timestamp(rx_sock, buf, sizeof(buf), from, rx, ec);

	// Now send a packet and sleep 50 ms before reading: kernel RX stamp must precede user stamp
	// by ~50 ms.
	lsl::send_with_tx_timestamp(tx_sock, payload, sizeof(payload), rx_sock.local_endpoint(),
		tx_caps.tx_kernel, tx_counter, tx, ec);
	REQUIRE_FALSE(ec);
	CHECK(tx.after >= tx.before);

	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	const std::size_t n = lsl::receive_with_rx_timestamp(rx_sock, buf, sizeof(buf), from, rx, ec);
	REQUIRE_FALSE(ec);
	REQUIRE(n == sizeof(payload));
	REQUIRE(rx.has_kernel);
	CHECK(rx.user - rx.kernel > 0.03);
	CHECK(rx.user - rx.kernel < 0.5);
	CHECK(std::abs(rx.kernel - tx.midpoint()) < 0.02);

#ifdef __linux__
	// SOF_TIMESTAMPING_OPT_ID/OPT_TSONLY need Linux >= 4.0; older kernels fall back to RX-only.
	if (!tx_caps.tx_kernel) {
		WARN("Kernel TX timestamps unavailable (Linux < 4.0?); RX-only fallback in use");
		return;
	}
	REQUIRE(tx.has_ts_id);
	std::vector<std::pair<uint32_t, double>> drained;
	lsl::drain_tx_timestamps(tx_sock, drained);
	bool found = false;
	for (const auto &entry : drained) {
		if (entry.first == tx.ts_id) {
			found = true;
			CHECK(std::abs(entry.second - tx.before) < 0.01);
		}
	}
	CHECK(found);
#endif
}
#endif

TEST_CASE("udp_server piggybacks exact post-send t2_tx in trailing tx token", "[timesync][basic]") {
	CommaLocale comma;
	auto info =
		std::make_shared<lsl::stream_info_impl>("PiggyTest", "Test", 1, 1.0, cft_float32, "piggy1");
	asio::io_context ctx;
	auto srv = std::make_shared<lsl::udp_server>(info, ctx, udp::v4());
	udp::endpoint ep(asio::ip::address_v4::loopback(), info->v4service_port());
	srv->begin_serving();
	std::thread iothread([&ctx]() { ctx.run(); });

	udp_socket cli(ctx, udp::endpoint(asio::ip::address_v4::loopback(), 0));

	auto exchange = [&](int wave, double t0) -> std::string {
		char req[128];
		int n = std::snprintf(req, sizeof(req), "LSL:timedata\r\n%d ", wave);
		n += lsl::format_c_double(req + n, sizeof(req) - static_cast<std::size_t>(n), t0);
		req[n++] = '\r';
		req[n++] = '\n';
		cli.send_to(asio::buffer(req, static_cast<std::size_t>(n)), ep);
		char buf[512];
		udp::endpoint from;
		std::size_t len = cli.receive_from(asio::buffer(buf), from);
		return std::string(buf, len);
	};

	const double t0_1 = 100.125;
	const std::string rep1 = exchange(77, t0_1);
	std::this_thread::sleep_for(std::chrono::milliseconds(5));
	const double t0_2 = 100.25;
	const std::string rep2 = exchange(77, t0_2);

	srv->end_serving();
	ctx.stop();
	iothread.join();

	// Reply 1: standard 4 fields + optional clock_id + tx=<t1_rx>,<t2_est> (no prev yet)
	const char *p1 = rep1.data(), *e1 = rep1.data() + rep1.size();
	int w1 = 0;
	double rt0_1 = 0, t1_1 = 0, t2_1 = 0;
	REQUIRE(lsl::parse_c_int(p1, e1, w1));
	REQUIRE(w1 == 77);
	REQUIRE(lsl::parse_c_double(p1, e1, rt0_1));
	REQUIRE(lsl::parse_c_double(p1, e1, t1_1));
	REQUIRE(lsl::parse_c_double(p1, e1, t2_1));
	CHECK(rt0_1 == Catch::Approx(t0_1));
	CHECK(rep1.find(" tx=") != std::string::npos);

	// Reply 2: tx=<t1_rx>,<t2_est>,<prev_wave>,<prev_t0>,<prev_t2_tx>
	const auto tx_pos = rep2.find("tx=");
	REQUIRE(tx_pos != std::string::npos);
	const char *q = rep2.data() + tx_pos + 3;
	const char *e2 = rep2.data() + rep2.size();
	double t1_rx = 0, t2_est = 0, prev_t0 = 0, prev_t2_tx = 0;
	int prev_wave = 0;
	REQUIRE(lsl::parse_c_double(q, e2, t1_rx));
	REQUIRE(q < e2);
	REQUIRE(*q++ == ',');
	REQUIRE(lsl::parse_c_double(q, e2, t2_est));
	REQUIRE(q < e2);
	REQUIRE(*q++ == ',');
	REQUIRE(lsl::parse_c_int(q, e2, prev_wave));
	REQUIRE(q < e2);
	REQUIRE(*q++ == ',');
	REQUIRE(lsl::parse_c_double(q, e2, prev_t0));
	REQUIRE(q < e2);
	REQUIRE(*q++ == ',');
	REQUIRE(lsl::parse_c_double(q, e2, prev_t2_tx));

	CHECK(prev_wave == 77);
	CHECK(prev_t0 == Catch::Approx(t0_1));
	// Exact post-send t2_tx of reply 1 must be at or just after t2_before of reply 1.
	CHECK(prev_t2_tx >= t2_1 - 1e-4);
	CHECK(prev_t2_tx < t2_1 + 0.05);
}
