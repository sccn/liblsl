#ifndef UDP_SERVER_H
#define UDP_SERVER_H

#include "forward.h"
#include "socket_utils.h"
#include <asio/ip/udp.hpp>
#include <cstdint>
#include <deque>
#include <exception>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using asio::ip::udp;
using err_t = const asio::error_code &;

namespace lsl {
/// shared pointer to a socket
using udp_socket_p = std::shared_ptr<udp_socket>;

/**
 * A lightweight UDP responder service.
 *
 * Understands the following messages:
 *  - `LSL:shortinfo`. This is a request for the stream_info that comes with a query string (and a
 * return address). A packet is returned only if the query matches.
 *  - `LSL:timedata`. This is a request for time synchronization info that comes with a time stamp
 * (t0). The t0 stamp and two more time stamps (t1 and t2) are returned (similar to the NTP packet
 * exchange).
 */
class udp_server : public std::enable_shared_from_this<udp_server> {
public:
	/**
	 * Create a UDP responder that listens "side by side" with a TCP server.
	 *
	 * This server will listen on a free local port for timedata and shortinfo requests -- mainly
	 * for timing information (unless shortinfo is needed by clients).
	 * @param info The stream_info of the stream to serve (shared). After success, the appropriate
	 * service port will be assigned.
	 * @param io asio::io_context that runs the server's async operations
	 * @param protocol The protocol stack to use (tcp::v4() or tcp::v6()).
	 */
	udp_server(stream_info_impl_p info, asio::io_context &io, udp protocol);

	/**
	 * Create a new UDP server in multicast mode.
	 *
	 * This server will listen on a multicast address and responds only to LSL:shortinfo requests.
	 * This is for multicast/broadcast (and optionally unicast) local service discovery.
	 */
	udp_server(stream_info_impl_p info, asio::io_context &io, asio::ip::address addr,
		uint16_t port, int ttl, const std::string &listen_address);


	/// Start serving UDP traffic.
	/// Call this only after the (shared) info object has been initialized by every involved party.
	void begin_serving();

	/// Initiate teardown of UDP traffic.
	void end_serving();

private:
	/// Initiate next packet request.
	/// The result of the operation will eventually trigger the handle_receive_outcome() handler.
	void request_next_packet();

	/// Handler that gets called when a the next packet was received (or the op was cancelled).
	void handle_receive_outcome(err_t err, std::size_t len);

	/// Parse and process a LSL::shortinfo request
	void process_shortinfo_request(std::istream &request_stream);

	/// Parse and process a LSL::timedata request directly from the raw packet buffer
	void process_timedata_request(const char *body, const char *end, const rx_timestamps &rx);

	/// Drain any completed Linux SO_TIMESTAMPING TX timestamps and update peer reply records
	void drain_outlet_tx_timestamps();

	/// Running median of (t2_tx - t2_before) for pre-send estimation
	double median_tx_lag() const;

	struct peer_reply_state {
		udp::endpoint endpoint;
		int wave_id{0};
		double t0{0.0};
		double t2_before{0.0};
		double t2_tx{0.0};
		uint32_t tx_ts_id{0};
		bool has_tx_ts_id{false};
		bool tx_resolved{false};
	};

	/// stream_info reference
	stream_info_impl_p info_;
	/// IO service reference
	asio::io_context &io_;
	udp_socket_p socket_;

	/// a buffer of data (we're receiving on it)
	char buffer_[65536]{0};
	bool time_services_enabled_;
	/// kernel timestamp capabilities on unicast time-service socket
	socket_timestamp_caps ts_caps_{};
	/// timestamps of the packet currently being handled
	rx_timestamps rx_ts_{};
	/// counter for Linux SOF_TIMESTAMPING_OPT_ID matching
	uint32_t tx_ts_counter_{0};
	/// last reply sent to each recent peer (for piggybacking exact post-send t2_tx)
	std::deque<peer_reply_state> peer_replies_;
	/// recent (t2_tx - t2_before) lags for pre-send t2 estimation on the last probe of a wave
	std::deque<double> tx_lag_history_;
	/// scratch buffer for draining Linux MSG_ERRQUEUE TX timestamps
	std::vector<std::pair<uint32_t, double>> drained_tx_;
	/// the endpoint that we're currently talking to)
	udp::endpoint remote_endpoint_;
	/// pre-computed server response
	std::string shortinfo_msg_;
};
} // namespace lsl

#endif
