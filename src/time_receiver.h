#ifndef TIME_RECEIVER_H
#define TIME_RECEIVER_H

#include "drift_estimator.h"
#include "socket_utils.h"
#include <asio/io_context.hpp>
#include <asio/ip/udp.hpp>
#include <asio/steady_timer.hpp>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

using asio::ip::udp;
using err_t = const asio::error_code &;

namespace lsl {
using steady_timer = asio::basic_waitable_timer<asio::chrono::steady_clock, asio::wait_traits<asio::chrono::steady_clock>, asio::io_context::executor_type>;

class inlet_connection;
class api_config;

/// list of time estimates with error bounds
using estimate_list = std::vector<std::pair<double, double>>;

/// Whether a time probe is consistent with outlet and inlet sharing one clock: each reading
/// comes no earlier than the one before it (t0 <= t1 <= t2 <= t3, i.e. |offset| <= rtt/2)
inline bool zero_offset_consistent(double t0, double t1, double t2, double t3) {
	return t0 <= t1 && t1 <= t2 && t2 <= t3;
}

/**
 * Same-clock detection for outlets that send no clock identity token (older liblsl).
 * Only used when the outlet's address is one of this machine's. A round counts if it had replies
 * and all of them were tokenless and zero_offset_consistent(); after `rounds` such rounds in a
 * row the offset is reported as 0, and any other round resets the count.
 * steady_clock is boot-relative, so distinct clocks differ by seconds or more and fail the check
 * at once; a false positive still lies within the probe's [t2-t3, t1-t0] offset interval.
 */
class same_clock_fallback {
public:
	explicit same_clock_fallback(int rounds = 0) : rounds_(rounds) {}
	void start_round() { round_ok_ = true; any_ = false; }
	void add_probe(bool has_token, double t0, double t1, double t2, double t3) {
		any_ = true;
		round_ok_ = round_ok_ && !has_token && zero_offset_consistent(t0, t1, t2, t3);
	}
	/// Ends a round; returns whether its estimate should be reported as offset 0.
	bool end_round() {
		count_ = (any_ && round_ok_) ? count_ + 1 : 0;
		return rounds_ > 0 && count_ >= rounds_;
	}

private:
	int rounds_, count_{0};
	bool round_ok_{true}, any_{false};
};

/**
 * Internal class of an inlet that's responsible for retrieving time-correction data of the inlet.
 * The actual communication runs in an internal background thread, while the public function
 * (time_correction()) waits for the thread to finish.
 * The public function has an optional timeout after which it gives up, while the background thread
 * continues to do its job (so the next public-function call may succeed within the timeout).
 * The background thread terminates only if the time_receiver is destroyed or the underlying
 * connection is lost or shut down.
 */
class time_receiver {
public:
	/// Construct a new time receiver for a given connection.
	time_receiver(inlet_connection &conn);

	/// Destructor. Stops the background activities.
	~time_receiver();

	/**
	 * Retrieve an estimated time correction offset for the given stream.
	 *
	 * The first call to this function takes several msec for an initial estimate, subsequent calls
	 * are instantaneous.
	 * The correction offset is periodically re-estimated in the background (once every few sec.).
	 * With `[tuning] TimeDriftWindow` > 0 the returned offset is a robust line fit over the recent
	 * measurements, evaluated at the current lsl_clock(); remote_time and uncertainty still
	 * describe the most recent measurement.
	 * @param remote_time Time of this measurment on remote computer
	 * @param uncertainty Maximum uncertainty of this measurement (maps to round-trip-time).
	 * @param timeout Timeout for first time-correction estimate.
	 * @return The time correction estimate.
	 * @throws timeout_error If the initial estimate times out.
	 */
	double time_correction(double timeout = 2);
	double time_correction(double *remote_time, double *uncertainty, double timeout);

	/// Retrieve a lightweight linear model for sample-timestamp conversion in time_postprocessor.
	drift_estimator::linear_model time_correction_model(double timeout = 5);

	/**
	 * Determine whether the clock was (potentially) reset since the last call to was_reset()
	 *
	 * This can happen if the stream got lost (e.g., app crash) and the computer got restarted or
	 * swapped out
	 */
	bool was_reset();

private:
	/// One sent probe in the current wave (kept locally to upgrade t0 via midpoint or kernel TX).
	struct sent_probe {
		double t0_wire{0.0};
		double t0_before{0.0};
		double t0_tx{0.0};
		uint32_t tx_ts_id{0};
		bool has_tx_ts_id{false};
		bool tx_resolved{false};
	};

	/// One received probe reply in the current wave (upgraded in-place when piggybacked t2_tx or
	/// kernel TX t0 arrives).
	struct wave_probe {
		double t0_wire{0.0};
		double t0_tx{0.0};
		double t1_rx{0.0};
		double t2_tx{0.0};
		double t3_rx{0.0};
		double rtt{0.0};
		double offset{0.0};
		double local_time{0.0};
		double remote_time{0.0};
		bool has_tx_ext{false};
		bool same_clock{false};
		void recompute() {
			if (same_clock) {
				rtt = 0.0;
				offset = 0.0;
			} else {
				rtt = (t3_rx - t0_tx) - (t2_tx - t1_rx);
				offset = ((t1_rx - t0_tx) + (t2_tx - t3_rx)) / 2.0;
			}
			local_time = 0.5 * (t3_rx + t0_tx);
			remote_time = 0.5 * (t2_tx + t1_rx);
		}
	};

	/// Wait until at least one time offset estimate is available (lock held on entry).
	void wait_for_initial_estimate(std::unique_lock<std::mutex> &lock, double timeout);

	/// The time reader / updater thread.
	void time_thread();

	/// Start a new multi-packet exchange for time estimation
	void start_time_estimation();

	/// Send the next packet in an exchange
	void send_next_packet(int packet_num);

	/// Request reception of the next time packet
	void receive_next_packet();

	/// Handler that gets called once reception of a time packet has completed
	void handle_receive_outcome(uint64_t sock_gen, err_t err, std::size_t len);

	/// Drain any pending Linux SO_TIMESTAMPING TX timestamps and upgrade sent/received probes
	void drain_inlet_tx_timestamps();

	/// Handlers that gets called once the time estimation results shall be aggregated.
	void result_aggregation_scheduled(err_t err);

	/// Aggregate the current wave's probes (called early when all replies arrive, or on timer).
	void aggregate_wave();

	/// Ensures that the time-offset is reset when the underlying connection is recovered (e.g.,
	/// switches to another host)
	void reset_timeoffset_on_recovery();

	/// the underlying connection
	inlet_connection &conn_;

	// background reader thread and the data generated by it
	/// updates time offset
	std::thread time_thread_;
	/// whether the clock was reset
	bool was_reset_;
	/// the current time offset (or NOT_ASSIGNED if not yet assigned)
	double timeoffset_;
	/// remote computer time at the specified timeoffset_
	double remote_time_;
	/// round trip time (a.k.a. uncertainty) at the specficied timeoffset_
	double uncertainty_;
	/// drift model over the recent measurements (used if TimeDriftWindow > 0)
	drift_estimator drift_;
	/// mutex to protect the time offset and drift_
	std::mutex timeoffset_mut_;
	/// condition variable to indicate that an update for the time offset is available
	std::condition_variable timeoffset_upd_;


	// data used internally by the background thread
	/// the configuration object
	const api_config *cfg_;
	/// an IO service for async time operations
	asio::io_context time_io_;
	/// a buffer to hold inbound packet contents
	char recv_buffer_[1024]{0};
	/// the socket through which the time thread communicates
	udp_socket time_sock_;
	/// kernel timestamping capabilities on time_sock_
	socket_timestamp_caps ts_caps_{};
	/// receive timestamps for the packet currently being handled
	rx_timestamps rx_ts_{};
	/// counter for Linux SOF_TIMESTAMPING_OPT_ID matching
	uint32_t tx_ts_counter_{0};
	/// scratch buffer for draining Linux MSG_ERRQUEUE TX timestamps
	std::vector<std::pair<uint32_t, double>> drained_tx_;
	/// current outlet address
	udp::endpoint outlet_addr_;
	/// schedule the next time estimate
	steady_timer next_estimate_;
	/// schedules result aggregation
	steady_timer aggregate_results_;
	/// schedules the next packet transfer
	steady_timer next_packet_;
	/// a dummy endpoint
	udp::endpoint remote_endpoint_;
	/// probes sent in the current wave
	std::vector<sent_probe> sent_probes_;
	/// replies collected so far during the current exchange
	std::vector<wave_probe> wave_probes_;
	/// an id for the current wave of time packets (monotonically incremented, randomly seeded)
	int current_wave_id_{0};
	/// whether the current wave has already been aggregated (prevents double-aggregation)
	bool wave_aggregated_{false};
	/// whether at least one estimate has been produced since start/recovery (for fast cold-start)
	std::atomic<bool> has_estimate_{false};
	/// whether a receive operation is pending on time_sock_ (only touched by the time thread)
	bool receiving_{false};
	/// incremented each time time_sock_ is reopened so stale abort callbacks are ignored
	uint64_t sock_gen_{0};
	/// same-clock detection for tokenless (older) outlets on this machine
	same_clock_fallback fallback_;
};
} // namespace lsl

#endif
