#include <atomic>
#include <catch2/catch_all.hpp>
#include <chrono>
#include <lsl_cpp.h>
#include <memory>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#endif

// clazy:excludeall=non-pod-global-static

namespace {

bool wait_until_no_consumers(lsl::stream_outlet &outlet, double timeout_sec) {
	auto deadline =
		std::chrono::steady_clock::now() + std::chrono::duration<double>(timeout_sec);
	while (outlet.have_consumers() && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	return !outlet.have_consumers();
}

TEST_CASE("have_consumers becomes false after idle inlet disconnects", "[outlet][basic]") {
	lsl::stream_info info("have_consumers_idle", "Markers", 1, lsl::IRREGULAR_RATE, lsl::cf_int32,
		"have_consumers_idle");
	const auto transport = GENERATE(transp_default, transp_sync_blocking);
	CAPTURE(transport);
	lsl::stream_outlet outlet(info, 0, 360, transport);
	auto found = lsl::resolve_stream("name", info.name(), 1, 2.0);
	REQUIRE(found.size() == 1);

	{
		lsl::stream_inlet inlet(found[0]);
		inlet.open_stream(2);
		REQUIRE(outlet.wait_for_consumers(2));
		REQUIRE(outlet.have_consumers());
		// Intentionally do not push samples; disconnect must still be detected (#267).
	}

	SECTION("have_consumers detects the disconnect") {
		CHECK(wait_until_no_consumers(outlet, 2.0));
	}
	SECTION("wait_for_consumers does not accept the stale connection") {
		auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
		while (outlet.wait_for_consumers(0.0) && std::chrono::steady_clock::now() < deadline)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		CHECK_FALSE(outlet.wait_for_consumers(0.05));
	}
}

TEST_CASE("have_consumers becomes false after disconnect during push", "[outlet][basic]") {
	lsl::stream_info info("have_consumers_busy", "Markers", 1, lsl::IRREGULAR_RATE, lsl::cf_int32,
		"have_consumers_busy");
	const auto transport = GENERATE(transp_default, transp_sync_blocking);
	CAPTURE(transport);
	lsl::stream_outlet outlet(info, 0, 360, transport);
	auto found = lsl::resolve_stream("name", info.name(), 1, 2.0);
	REQUIRE(found.size() == 1);

	std::atomic<bool> keep_pushing{true};
	std::thread pusher([&outlet, &keep_pushing]() {
		int32_t value = 0;
		while (keep_pushing.load(std::memory_order_relaxed)) {
			outlet.push_sample(&value);
			++value;
		}
	});
	// Stop and join even if open_stream() throws or a REQUIRE aborts the test.
	struct stop_and_join {
		std::atomic<bool> &keep_pushing;
		std::thread &pusher;
		~stop_and_join() {
			keep_pushing.store(false, std::memory_order_relaxed);
			pusher.join();
		}
	} pusher_cleanup{keep_pushing, pusher};

	{
		lsl::stream_inlet inlet(found[0]);
		inlet.open_stream(2);
		REQUIRE(outlet.wait_for_consumers(2));
		REQUIRE(outlet.have_consumers());
		int32_t received = 0;
		CHECK(inlet.pull_sample(&received, 1, 1.0) != 0.0);
		// Destroy the inlet while the outlet thread is still producing.
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}

	CHECK(wait_until_no_consumers(outlet, 2.0));
}

TEST_CASE("have_consumers tracks explicit close and reopen", "[outlet][basic]") {
	lsl::stream_info info("have_consumers_reopen", "Markers", 1, lsl::IRREGULAR_RATE,
		lsl::cf_int32, "have_consumers_reopen");
	const auto transport = GENERATE(transp_default, transp_sync_blocking);
	CAPTURE(transport);
	lsl::stream_outlet outlet(info, 0, 360, transport);
	auto found = lsl::resolve_stream("name", info.name(), 1, 2.0);
	REQUIRE(found.size() == 1);

	lsl::stream_inlet inlet(found[0]);
	for (int cycle = 0; cycle < 3; ++cycle) {
		CAPTURE(cycle);
		inlet.open_stream(2);
		REQUIRE(outlet.wait_for_consumers(2));
		// close_stream() instead of destroying the inlet; the outlet must notice either way.
		inlet.close_stream();
		REQUIRE(wait_until_no_consumers(outlet, 2.0));
	}
}

TEST_CASE("have_consumers stays true when one of two inlets disconnects", "[outlet][basic]") {
	lsl::stream_info info("have_consumers_two", "Markers", 1, lsl::IRREGULAR_RATE, lsl::cf_int32,
		"have_consumers_two");
	const auto transport = GENERATE(transp_default, transp_sync_blocking);
	CAPTURE(transport);
	lsl::stream_outlet outlet(info, 0, 360, transport);
	auto found = lsl::resolve_stream("name", info.name(), 1, 2.0);
	REQUIRE(found.size() == 1);

	lsl::stream_inlet keeper(found[0]);
	keeper.open_stream(2);
	REQUIRE(outlet.wait_for_consumers(2));

	{
		lsl::stream_inlet leaver(found[0]);
		leaver.open_stream(2);
		REQUIRE(outlet.have_consumers());
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(500));

	// Unregistering one consumer must leave the other registered and still fed.
	CHECK(outlet.have_consumers());
	int32_t sent = 42, received = 0;
	outlet.push_sample(&sent);
	CHECK(keeper.pull_sample(&received, 1, 2.0) != 0.0);
	CHECK(received == sent);

	keeper.close_stream();
	CHECK(wait_until_no_consumers(outlet, 2.0));
}

#ifndef _WIN32
int open_fds() {
	int n = 0;
	for (int fd = 0; fd < 4096; ++fd) n += fcntl(fd, F_GETFD) != -1;
	return n;
}

TEST_CASE("destroying an outlet releases its io_context (#312)", "[outlet][basic]") {
	lsl::stream_info info("teardown_leak", "EEG", 1, 100., lsl::cf_float32, "teardown_leak");
	const auto cycle = [&info]() { lsl::stream_outlet outlet(info); };
	cycle(); // warm up lazily created singletons
	const int before = open_fds();
	for (int i = 0; i < 10; ++i) cycle();
	// each leaked data io_context keeps ~3 fds (reactor + interrupter) open
	CHECK(open_fds() < before + 10);
}

TEST_CASE("destroying an outlet with a connected inlet releases its io_context (#312)",
	"[outlet][basic]") {
	lsl::stream_info info(
		"teardown_leak_connected", "EEG", 1, 100., lsl::cf_float32, "teardown_leak_connected");
	const auto cycle = [&info]() {
		auto outlet = std::make_unique<lsl::stream_outlet>(info);
		auto found = lsl::resolve_stream("source_id", info.source_id(), 1, 2.0);
		REQUIRE(found.size() == 1);
		lsl::stream_inlet inlet(found[0]);
		inlet.open_stream(2);
		float sample = 1.f;
		outlet->push_sample(&sample);
		REQUIRE(inlet.pull_sample(&sample, 1, 2.0) != 0.0);
		// destroy the outlet while its transfer thread is still serving the inlet
		outlet.reset();
	};
	cycle(); // warm up lazily created singletons
	const int before = open_fds();
	for (int i = 0; i < 10; ++i) cycle();
	CHECK(open_fds() < before + 10);
}
#endif

} // namespace

TEST_CASE("outlet chunk_size sends samples pushed without pushthrough", "[outlet][basic]") {
	const int chunk_size = 5;
	lsl::stream_info info(
		"chunk_size_outlet", "Test", 1, 100, lsl::cf_float32, "chunk_size_outlet");
	lsl::stream_outlet outlet(info, chunk_size);
	auto found = lsl::resolve_stream("name", info.name(), 1, 2.0);
	REQUIRE(found.size() == 1);
	lsl::stream_inlet inlet(found[0]);
	inlet.open_stream(2);
	REQUIRE(outlet.wait_for_consumers(2));

	float sample = 0;
	for (int i = 0; i < chunk_size - 1; ++i) outlet.push_sample(&sample, 0.0, false);
	// an incomplete chunk is held back
	CHECK(inlet.pull_sample(&sample, 1, 0.5) == 0.0);
	outlet.push_sample(&sample, 0.0, false);
	// a full chunk is sent (#327)
	CHECK(inlet.pull_sample(&sample, 1, 2.0) != 0.0);
}

TEST_CASE("bursts to a max_chunklen=1 inlet arrive complete and in order", "[outlet][basic]") {
	// #371: larger than the 64 KiB that are sent in one write
	const int nchan = 64, nsamples = 2000;
	lsl::stream_info info("burst_outlet", "Test", nchan, 1000, lsl::cf_int16, "burst_outlet");
	lsl::stream_outlet outlet(info);
	auto found = lsl::resolve_stream("name", info.name(), 1, 2.0);
	REQUIRE(found.size() == 1);
	lsl::stream_inlet inlet(found[0], 360, 1);
	inlet.open_stream(2);
	REQUIRE(outlet.wait_for_consumers(2));

	std::vector<int16_t> sent(nchan * nsamples), received(nchan * nsamples);
	for (std::size_t i = 0; i < sent.size(); ++i) sent[i] = static_cast<int16_t>(i % 32749);
	// without pushthrough, only max_chunklen=1 gets the samples sent
	outlet.push_chunk_multiplexed(sent.data(), sent.size(), 0.0, false);
	CHECK(inlet.pull_chunk_multiplexed(received.data(), nullptr, received.size(), 0, 5.0) ==
		  received.size());
	CHECK(received == sent);

	// a lone sample is not held back either
	outlet.push_sample(sent.data(), 0.0, false);
	CHECK(inlet.pull_sample(received.data(), nchan, 2.0) != 0.0);
}

TEST_CASE("outlet without chunk_size flushes at its buffer size", "[outlet][basic]") {
	// 10 Hz and a 1 s buffer: unsent samples must be flushed after 10 of them
	lsl::stream_info info("bufsize_flush_outlet", "Test", 1, 10, lsl::cf_float32, "bufsize_flush");
	lsl::stream_outlet outlet(info, 0, 1);
	auto found = lsl::resolve_stream("name", info.name(), 1, 2.0);
	REQUIRE(found.size() == 1);
	lsl::stream_inlet inlet(found[0]);
	inlet.open_stream(2);
	REQUIRE(outlet.wait_for_consumers(2));

	float sample = 0;
	for (int i = 0; i < 30; ++i) {
		outlet.push_sample(&sample, 0.0, false);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	CHECK(inlet.pull_sample(&sample, 1, 0.5) != 0.0);
}
