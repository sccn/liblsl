#include "../common/create_streampair.hpp"
#include "../common/lsltypes.hpp"
#include <catch2/catch_approx.hpp>
#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <lsl_cpp.h>
#include <thread>

// clazy:excludeall=non-pod-global-static

TEMPLATE_TEST_CASE(
	"datatransfer", "[datatransfer][basic]", int8_t, int16_t, int32_t, int64_t, float, double) {
	const int numBounces = sizeof(TestType) * 8;
	double timestamps[numBounces][2];
	const char *name = SampleType<TestType>::fmt_string();
	auto cf = static_cast<lsl::channel_format_t>(SampleType<TestType>::chan_fmt);

	Streampair sp(create_streampair(
		lsl::stream_info(name, "Bounce", 2, lsl::IRREGULAR_RATE, cf, "streamid")));
	lsl::stream_inlet &inlet = sp.in_;
	lsl::stream_outlet &outlet = sp.out_;

	inlet.open_stream(2);
	outlet.wait_for_consumers(2);

	TestType sent_data[2] = {0x1, 0x1};
	for (int32_t counter = 0; counter < numBounces; counter++) {
		TestType received_data[2];
		timestamps[counter][0] = lsl::local_clock();
		sent_data[1] = one_minus_wrapping(sent_data[0]);
		outlet.push_sample(sent_data, timestamps[counter][0], true);

		CHECK(inlet.pull_sample(received_data, 2, .5) != 0.0);

		timestamps[counter][1] = lsl::local_clock();
		CHECK(received_data[0] == Catch::Approx(sent_data[0]));
		CHECK(received_data[1] == Catch::Approx(sent_data[1]));
		sent_data[0] = shift_left_wrapping(sent_data[0]);
	}
}

// Conversion to a wider stream type exposes accidental unsigned-char interpretation.
TEST_CASE("int8 conversions preserve negative values", "[datatransfer][int8][basic]") {
	auto sp = create_streampair(lsl::stream_info(
		"signed_int8", "DataType", 4, lsl::IRREGULAR_RATE, lsl::cf_int32, "signed_int8"));
	const int8_t sent[] = {-128, -1, 0, 127};
	const auto outlet = sp.out_.handle().get();
	const auto inlet = sp.in_.handle().get();

	REQUIRE(lsl_push_sample_c(outlet, sent) == lsl_no_error);
	int32_t received[4]{};
	REQUIRE(sp.in_.pull_sample(received, 4, 2.0) != 0.0);
	for (int i = 0; i < 4; ++i) CHECK(received[i] == sent[i]);

	// Also cover C pull conversion from a wider stream type into signed bytes.
	sp.out_.push_sample(received);
	int8_t bytes[4]{};
	int32_t ec = lsl_no_error;
	REQUIRE(lsl_pull_sample_c(inlet, bytes, 4, 2.0, &ec) != 0.0);
	CHECK(ec == lsl_no_error);
	for (int i = 0; i < 4; ++i) CHECK(bytes[i] == sent[i]);

	// Existing C++ char callers keep their overloads and signed-byte semantics.
	std::vector<char> chars(4);
	std::memcpy(chars.data(), sent, sizeof(sent));
	sp.out_.push_sample(chars);
	REQUIRE(sp.in_.pull_sample(received, 4, 2.0) != 0.0);
	for (int i = 0; i < 4; ++i) CHECK(received[i] == sent[i]);
	sp.out_.push_sample(received);
	REQUIRE(sp.in_.pull_sample(chars, 2.0) != 0.0);
	CHECK(std::memcmp(chars.data(), sent, sizeof(sent)) == 0);
}

TEST_CASE("data datatransfer", "[datatransfer][multi][string]") {
	const std::size_t numChannels = 3;

	Streampair sp(create_streampair(lsl::stream_info(
		"cf_string", "DataType", numChannels, lsl::IRREGULAR_RATE, lsl::cf_string, "streamid")));

	std::vector<std::string> sent_data, received_data(numChannels);
	const char nullstr[] = "\0Test\0string\0with\0nulls";
	sent_data.emplace_back(nullstr, sizeof(nullstr));
	sent_data.emplace_back(200, 'x');
	sent_data.emplace_back(1 << 20, 'x');

	sp.out_.push_sample(sent_data);
	CHECK(sp.in_.pull_sample(received_data, 5.) != 0.0);
	CHECK(received_data[0] == sent_data[0]);
	// Manually check second string for equality to avoid printing the entire test string
	if (received_data[1] != sent_data[1])
		FAIL("Sent large string data doesn't match received data");
}

TEST_CASE("string pull timeout preserves output", "[datatransfer][string]") {
	constexpr std::size_t num_channels = 2;
	auto sp = create_streampair(lsl::stream_info(
		"string_timeout", "DataType", num_channels, lsl::IRREGULAR_RATE, lsl::cf_string, "string_timeout"));
	char sentinel;
	char *values[num_channels] = {&sentinel, &sentinel};
	uint32_t lengths[num_channels] = {1, 1};
	int32_t ec = lsl_no_error;

	CHECK(lsl_pull_sample_str(sp.in_.handle().get(), values, num_channels, 0.0, &ec) == 0.0);
	CHECK(values[0] == &sentinel);
	CHECK(values[1] == &sentinel);
	CHECK(lsl_pull_sample_buf(
			  sp.in_.handle().get(), values, lengths, num_channels, 0.0, &ec) == 0.0);
	CHECK(values[0] == &sentinel);
	CHECK(values[1] == &sentinel);
	CHECK(lengths[0] == 1);
	CHECK(lengths[1] == 1);
}

TEST_CASE("TypeConversion", "[datatransfer][types][basic]") {
	Streampair sp{create_streampair(
		lsl::stream_info("TypeConversion", "int2str2int", 1, 1, lsl::cf_string, "TypeConversion"))};
	const int num_bounces = 31;
	std::vector<int32_t> data(num_bounces);
	for (int i = 0; i < num_bounces; ++i) data[i] = 1 << i;

	sp.out_.push_chunk_multiplexed(data);

	for (int32_t val : data) {
		int32_t result;
		sp.in_.pull_sample(&result, 1, 1.);
		CHECK(result == val);
	}
}

TEST_CASE("Flush", "[datatransfer][basic]") {
	Streampair sp{create_streampair(
		lsl::stream_info("FlushTest", "flush", 1, 1, lsl::cf_double64, "FlushTest"))};
	sp.in_.set_postprocessing(lsl::post_dejitter);

	const int n=20;

	std::thread pusher([&](){
		double data = lsl::local_clock();
		for(int i=0; i<n; ++i) {
			sp.out_.push_sample(&data, data, true);
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
			data+=.1;
		}
	});

	double data_in;
	double ts_in = sp.in_.pull_sample(&data_in, 1);
	REQUIRE(ts_in == Catch::Approx(data_in));
	std::this_thread::sleep_for(std::chrono::milliseconds(700));
	auto pulled = sp.in_.flush() + 1;

	for(; pulled < n; ++pulled) {
		INFO(pulled);
		ts_in = sp.in_.pull_sample(&data_in, 1);
		REQUIRE(ts_in == Catch::Approx(data_in));
	}

	pusher.join();
	//sp.in_.set_postprocessing(lsl::post_none);
}

TEST_CASE("Vector chunk pulls can leave samples queued", "[datatransfer][chunk][basic]") {
	auto sp = create_streampair(lsl::stream_info(
		"bounded_chunk", "DataType", 2, lsl::IRREGULAR_RATE, lsl::cf_int32, "bounded_chunk"));
	using Chunk = std::vector<std::vector<int32_t>>;
	const Chunk sent{{1, -1}, {2, -2}, {3, -3}, {4, -4}, {5, -5}, {6, -6}};
	const auto start = lsl::local_clock();
	const std::vector<double> sent_times{
		start, start + 1, start + 2, start + 3, start + 4, start + 5};
	sp.out_.push_chunk(sent, sent_times);

	auto &inlet = sp.in_;
	const auto deadline = lsl::local_clock() + 2;
	while (inlet.samples_available() < sent.size() && lsl::local_clock() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	REQUIRE(inlet.samples_available() == sent.size());

	Chunk chunk;
	std::vector<double> timestamps;
	REQUIRE(inlet.pull_chunk(chunk, timestamps, 2));
	CHECK(chunk == Chunk(sent.begin(), sent.begin() + 2));
	CHECK(timestamps == std::vector<double>(sent_times.begin(), sent_times.begin() + 2));
	CHECK(inlet.samples_available() == 4);

	CHECK(inlet.pull_chunk(chunk, 1) == sent_times[2]);
	CHECK(chunk == Chunk(1, sent[2]));
	CHECK(inlet.pull_chunk<int32_t>(1) == Chunk(1, sent[3]));
	CHECK(inlet.pull_chunk<int32_t>(0) == Chunk(sent.begin() + 4, sent.end()));
	CHECK(inlet.samples_available() == 0);

	CHECK_FALSE(inlet.pull_chunk(chunk, timestamps, 2));
	CHECK(chunk.empty());
	CHECK(timestamps.empty());
	CHECK(inlet.pull_chunk(chunk, 2) == 0.0);
}
