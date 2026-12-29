#include "time_postprocessor.h"
#include "api_config.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wdouble-promotion"
#elif defined(__clang__)
#pragma clang diagnostic ignored "-Wimplicit-int-float-conversion"
#endif

// === implementation of the time_postprocessor class ===

using namespace lsl;

/// maximum number of samples between lsl_clock() refresh checks on high-rate streams
const uint8_t max_samples_between_clocksyncs = 50;

time_postprocessor::time_postprocessor(postproc_callback_t query_correction,
	postproc_callback_t query_srate, reset_callback_t query_reset, model_callback_t query_model)
	: samples_since_last_clocksync_(max_samples_between_clocksyncs),
	  samples_between_clocksyncs_(1), query_srate_(std::move(query_srate)), options_(proc_none),
	  halftime_(api_config::get_instance()->smoothing_halftime()),
	  break_seconds_(api_config::get_instance()->smoothing_break_threshold_seconds()),
	  break_samples_(api_config::get_instance()->smoothing_break_threshold_samples()),
	  query_correction_(std::move(query_correction)), query_model_(std::move(query_model)),
	  query_reset_(std::move(query_reset)), next_query_time_(0.0), last_model_(),
	  last_value_(std::numeric_limits<double>::lowest()) {}

void time_postprocessor::set_options(uint32_t options)
{
	// bitmask which options actually changed (XOR)
	auto changed = options_ ^ options;

	// dejitter option changed? -> Reset it
	// in case it got enabled, it'll be initialized with the correct t0 when
	// the next sample comes in
	if(changed & proc_dejitter)
		dejitter = postproc_dejitterer();

	if(changed & proc_monotonize)
		last_value_ = std::numeric_limits<double>::lowest();

	options_ = options;
}

double time_postprocessor::process_timestamp(double value) {
	if (options_ & proc_threadsafe) {
		std::lock_guard<std::mutex> lock(processing_mut_);
		return process_internal(value);
	}
	return process_internal(value);
}

void time_postprocessor::skip_samples(uint32_t skipped_samples) {
	if (options_ & proc_dejitter && dejitter.smoothing_applicable())
		dejitter.samples_since_t0_ += skipped_samples;
}

double time_postprocessor::process_internal(double value) {
	// --- clock synchronization ---
	if (options_ & proc_clocksync) {
		// Refresh the cached correction model at most twice per second. The sample stride adapts
		// to srate so high-rate streams avoid calling lsl_clock() every sample, while low-rate
		// and irregular streams still refresh promptly instead of stalling for 50 samples.
		if (++samples_since_last_clocksync_ >= samples_between_clocksyncs_) {
			const double now = lsl_clock();
			if (now > next_query_time_) {
				auto fetch_model = [this]() {
					if (query_model_) return query_model_();
					return drift_estimator::linear_model{query_correction_(), 0.0, 0.0,
						drift_estimator::kMaxExtrap, drift_estimator::kMaxExtrap, false};
				};
				last_model_ = fetch_model();
				samples_since_last_clocksync_ = 0;
				const double srate = query_srate_();
				samples_between_clocksyncs_ =
					srate > 0.0
						? static_cast<uint8_t>(std::clamp(
							  static_cast<int>(srate * 0.25), 1, int(max_samples_between_clocksyncs)))
						: uint8_t(1);
				if (query_reset_()) {
					// reset state to uninitialized
					last_model_ = fetch_model();
					last_value_ = std::numeric_limits<double>::lowest();
					// reset the dejitterer to an uninitialized state so it's
					// initialized on the next use
					dejitter = postproc_dejitterer();
				}
				next_query_time_ = now + 0.5;
			} else {
				samples_since_last_clocksync_ = 0;
			}
		}
		// Map the sample's remote timestamp into the local clock (extrapolating drift directly at
		// `value` when a drift model is fitted, avoiding inter-query sawtooth and buffer lag).
		value += last_model_.predict_remote(value);
	}

	// --- jitter removal ---
	if (options_ & proc_dejitter) {
		// initialize the smoothing state if not yet done so, or restart it after a break
		if (!dejitter.is_initialized() || dejitter.is_break(value)) {
			double srate = query_srate_();
			dejitter = postproc_dejitterer(value, srate, halftime_, break_seconds_, break_samples_);
		}
		value = dejitter.dejitter(value);
	}

	// --- force monotonic timestamps ---
	if (options_ & proc_monotonize) {
		if (value < last_value_) value = last_value_;
		else
			last_value_ = value;
	}

	return value;
}

postproc_dejitterer::postproc_dejitterer(
	double t0, double srate, double halftime, double break_seconds, double break_samples)
	: t0_(static_cast<uint_fast32_t>(t0)) {
	if (srate > 0) {
		w1_ = 1. / srate;
		lam_ = pow(2, -1 / (srate * halftime));
		break_threshold_ = std::max(break_seconds, break_samples / srate);
	}
}

bool postproc_dejitterer::is_break(double t) const noexcept {
	// same prediction error as `al` in dejitter(); judged per sample so a burst is no break
	return break_threshold_ > 0 &&
		   std::fabs(t - t0_ - (w0_ + samples_since_t0_ * w1_)) > break_threshold_;
}

double postproc_dejitterer::dejitter(double t) noexcept {
	if (!smoothing_applicable()) return t;

	// remove baseline for better numerical accuracy
	t -= t0_;

	// RLS update
	const double u1 = samples_since_t0_++,	 // u = np.matrix([[1.0], [samples_seen]])
		pi0 = P00_ + u1 * P01_,				 // pi = u.T * P
		pi1 = P01_ + u1 * P11_,				 // ..
		al = t - (w0_ + u1 * w1_),			 // a = t - w.T * u	# prediction error
		g_inv = 1 / (lam_ + pi0 + pi1 * u1), // g_inv = 1/(lam_ + pi * u)
		il_ = 1 / lam_;						 // ...
	P00_ = il_ * (P00_ - pi0 * pi0 * g_inv); // P = (P - k*pi) / lam_
	P01_ = il_ * (P01_ - pi0 * pi1 * g_inv); // ...
	P11_ = il_ * (P11_ - pi1 * pi1 * g_inv); // ...
	w0_ += al * (P00_ + P01_ * u1);			 // w += k*a
	w1_ += al * (P01_ + P11_ * u1);			 // ...
	return w0_ + u1 * w1_ + t0_;			 // t = float(w.T * u) + t0
}

void postproc_dejitterer::skip_samples(uint_fast32_t skipped_samples) noexcept {
	samples_since_t0_ += skipped_samples;
}
