#ifndef DRIFT_ESTIMATOR_H
#define DRIFT_ESTIMATOR_H

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <deque>
#include <vector>

namespace lsl {

/**
 * Robust linear model of the clock offset over the recent time-sync rounds (`[tuning]
 * TimeDriftWindow`).
 *
 * Each round adds either a single `(local time, offset, rtt)` via add(), or all valid probes of a
 * wave via add_wave(). Over the samples of the last `window` seconds (filtered to the lowest-RTT
 * quartile for multi-probe waves) the offset is fit with a Theil-Sen line (slope = median of the
 * pairwise slopes, intercept = median of the residuals), which ignores single outlier rounds and
 * asymmetric fast-path/coalesced probes, and predict() extrapolates that line (clamped to
 * kMaxExtrap) to the query time. Until the fit is usable (at least kMinRounds samples spanning
 * kMinSpan seconds, |slope| <= kMaxSlope) predict() returns the latest round, i.e. the behaviour
 * without drift compensation.
 *
 * A median line resists a change of the clock rate for half a window. So when at least
 * kResetRounds consecutive rounds, spanning at least kResetSpan seconds, miss the prediction in
 * the same direction by more than max(kResetSigmas * sigma, kResetFloor) + (rtt - best rtt in
 * window) / 2 (sigma: robust spread of the fit residuals; the rtt term because a round with x
 * more rtt can be off by x/2 from asymmetric delays), the line no longer describes the clock pair
 * and the samples before the first miss are dropped. Shorter excursions (a few rounds of a
 * different network path, seen for seconds at a time between macOS and Linux) are not a rate
 * change and are left to the median.
 * See docs/internals/time_sync.md for how the constants were chosen.
 *
 * Not thread-safe; the time_receiver guards it with its mutex.
 */
class drift_estimator {
public:
	struct round {
		double t, offset, rtt;
	};

	/// Lightweight snapshot of the current linear model for lock-free/cached timestamp conversion.
	struct linear_model {
		double intercept{0.0};
		double slope{0.0};
		double t_ref{0.0};
		double max_lookback{15.0}; // covers the full fitted window [t_start, t_ref]
		double max_extrap{15.0};   // forward extrapolation bound past t_ref
		bool fitted{false};

		/// Offset (= local - remote) at local time t (clamped).
		double predict_local(double t) const noexcept {
			if (!fitted) return intercept;
			const double dt = std::clamp(t - t_ref, -max_lookback, max_extrap);
			return intercept + slope * dt;
		}

		/// Offset (= local - remote) for a sample stamped at remote_t (clamped).
		double predict_remote(double remote_t) const noexcept {
			if (!fitted) return intercept;
			const double denom = 1.0 - slope;
			const double approx_dt = denom > 0.0 ? (remote_t + intercept - t_ref) / denom : 0.0;
			const double dt = std::clamp(approx_dt, -max_lookback, max_extrap);
			return intercept + slope * dt;
		}
	};

	static constexpr std::size_t kMinRounds = 5;
	static constexpr double kMinSpan = 6.0;		  // s
	static constexpr double kMaxSlope = 500e-6;	  // s/s
	static constexpr double kMinPairDt = 0.25;	  // s, closer pairs give too noisy a slope
	static constexpr double kResetSigmas = 5.0;	  //
	static constexpr double kResetFloor = 30e-6;  // s
	static constexpr int kResetRounds = 3;		  // consecutive misses that drop the history ...
	static constexpr double kResetSpan = 3.0;	  // s, ... if they also span this long
	static constexpr double kMaxExtrap = 15.0;	  // s, clamps extrapolation past last probe
	static constexpr std::size_t kMaxRounds = 256; // bounds single-round history size
	static constexpr std::size_t kMaxMultiProbes = 512; // bounds multi-probe history size
	static constexpr std::size_t kRttDivisor = 4; // lowest-RTT quartile for multi-probe waves

	explicit drift_estimator(double window) : window_(window) {}

	/// Add one round: local time t, offset (any consistent sign convention), round trip time.
	void add(double t, double offset, double rtt) {
		check_miss(t, offset, rtt);
		latest_offset_ = offset;
		rounds_.push_back({t, offset, rtt});
		while (!rounds_.empty() && (rounds_.front().t <= t - window_ || rounds_.size() > kMaxRounds))
			rounds_.pop_front();
		maybe_reset(t);
		fit();
	}

	/// Add all valid probes of one time-sync wave. Change detection runs once per wave, and fit()
	/// uses the lowest-RTT quartile across the window to reject both queued/coalesced packets and
	/// single-packet asymmetric fast-path outliers.
	void add_wave(const std::vector<round> &wave) {
		if (wave.empty()) return;
		multi_probe_ = true;

		// Representative wave summary for change detection and unfitted fallback:
		// pick the lowest-RTT probe for fallback, and the lowest-RTT quartile median for miss check.
		std::vector<round> sorted_rtt(wave.begin(), wave.end());
		std::sort(sorted_rtt.begin(), sorted_rtt.end(),
			[](const round &a, const round &b) { return a.rtt < b.rtt; });
		latest_offset_ = sorted_rtt.front().offset;

		const std::size_t k_rep =
			std::min(sorted_rtt.size(), std::max<std::size_t>(1, sorted_rtt.size() / kRttDivisor));
		std::vector<double> rep_offs, rep_rtts, rep_ts;
		rep_offs.reserve(k_rep);
		rep_rtts.reserve(k_rep);
		rep_ts.reserve(k_rep);
		for (std::size_t i = 0; i < k_rep; ++i) {
			rep_offs.push_back(sorted_rtt[i].offset);
			rep_rtts.push_back(sorted_rtt[i].rtt);
			rep_ts.push_back(sorted_rtt[i].t);
		}
		const double t_rep = median(rep_ts);
		check_miss(t_rep, median(rep_offs), median(rep_rtts));

		// Append all probes of the wave in chronological order.
		std::vector<round> sorted_t(wave.begin(), wave.end());
		std::sort(sorted_t.begin(), sorted_t.end(),
			[](const round &a, const round &b) { return a.t < b.t; });
		for (const auto &p : sorted_t) rounds_.push_back(p);
		const double t_newest = rounds_.back().t;
		while (!rounds_.empty() &&
			   (rounds_.front().t <= t_newest - window_ || rounds_.size() > kMaxMultiProbes))
			rounds_.pop_front();
		maybe_reset(t_rep);
		fit();
	}

	/// The offset at local time t (the latest round's offset while no fit is usable).
	/// Forward extrapolation past the newest sample is clamped to +kMaxExtrap seconds; lookback
	/// covers the full fitted window (at least -kMaxExtrap).
	/// Only valid after at least one add()/add_wave() since the last clear().
	double predict(double t) const {
		if (!fitted_) return latest_offset_;
		const double dt = std::clamp(t - t_ref_, -max_lookback_, kMaxExtrap);
		return intercept_ + slope_ * dt;
	}

	/// Snapshot of the current linear model (for sample-timestamp conversion in time_postprocessor).
	linear_model model() const {
		if (!fitted_)
			return linear_model{latest_offset_, 0.0, 0.0, kMaxExtrap, kMaxExtrap, false};
		return linear_model{intercept_, slope_, t_ref_, max_lookback_, kMaxExtrap, true};
	}

	bool empty() const { return rounds_.empty(); }
	bool fitted() const { return fitted_; }
	double slope() const { return slope_; }

	/// Forget everything, e.g. when the connection switched to another host.
	void clear() {
		rounds_.clear();
		fitted_ = false;
		multi_probe_ = false;
		misses_ = 0;
	}

private:
	void check_miss(double t, double offset, double rtt) {
		if (fitted_) {
			const double miss = offset - predict(t);
			const double threshold =
				std::max(kResetSigmas * sigma_, kResetFloor) + std::max(rtt - min_rtt_, 0.0) / 2;
			if (std::abs(miss) > threshold) {
				const bool positive = miss > 0;
				misses_ = (misses_ > 0 && positive == miss_positive_) ? misses_ + 1 : 1;
				miss_positive_ = positive;
				if (misses_ == 1) first_miss_t_ = t;
			} else
				misses_ = 0;
		} else
			misses_ = 0;
	}

	void maybe_reset(double t) {
		if (misses_ >= kResetRounds && t - first_miss_t_ >= kResetSpan) {
			while (!rounds_.empty() && rounds_.front().t < first_miss_t_) rounds_.pop_front();
			misses_ = 0;
		}
	}

	static double median(std::vector<double> &v) {
		const auto mid = v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2);
		std::nth_element(v.begin(), mid, v.end());
		if (v.size() % 2) return *mid;
		return (*mid + *std::max_element(v.begin(), mid)) / 2;
	}

	void fit() {
		fitted_ = false;
		const std::size_t n_all = rounds_.size();
		if (n_all < kMinRounds || rounds_.back().t - rounds_.front().t < kMinSpan) return;

		// For multi-probe waves, keep the lowest-RTT quartile across the window before fitting.
		std::vector<round> kept(rounds_.begin(), rounds_.end());
		if (multi_probe_ && kept.size() > kMinRounds) {
			const std::size_t n_keep = std::max(kMinRounds, kept.size() / kRttDivisor);
			if (n_keep < kept.size()) {
				std::nth_element(kept.begin(), kept.begin() + static_cast<std::ptrdiff_t>(n_keep),
					kept.end(), [](const round &a, const round &b) { return a.rtt < b.rtt; });
				kept.resize(n_keep);
				std::sort(kept.begin(), kept.end(),
					[](const round &a, const round &b) { return a.t < b.t; });
			}
		}
		if (kept.size() < kMinRounds || kept.back().t - kept.front().t < kMinSpan) return;

		// Subsample evenly if needed to keep the O(n^2) Theil-Sen slope fast.
		const std::size_t stride = kept.size() > 128 ? (kept.size() + 127) / 128 : 1;
		std::vector<std::size_t> idx;
		idx.reserve((kept.size() + stride - 1) / stride);
		for (std::size_t i = 0; i < kept.size(); i += stride) idx.push_back(i);
		if (idx.back() != kept.size() - 1) idx.push_back(kept.size() - 1);

		std::vector<double> v;
		v.reserve(idx.size() * (idx.size() - 1) / 2);
		for (std::size_t a = 0; a < idx.size(); a++)
			for (std::size_t b = a + 1; b < idx.size(); b++) {
				const double dt = kept[idx[b]].t - kept[idx[a]].t;
				if (dt >= kMinPairDt) v.push_back((kept[idx[b]].offset - kept[idx[a]].offset) / dt);
			}
		if (v.empty()) return;
		const double slope = median(v);
		if (!(std::abs(slope) <= kMaxSlope)) return;
		const double t_ref = rounds_.back().t;
		v.clear();
		v.reserve(kept.size());
		for (const auto &r : kept) v.push_back(r.offset - slope * (r.t - t_ref));
		const double intercept = median(v);
		for (auto &x : v) x = std::abs(x - intercept);
		sigma_ = 1.4826 * median(v);
		min_rtt_ = std::min_element(rounds_.begin(), rounds_.end(), [](const round &a,
														const round &b) { return a.rtt < b.rtt; })
					   ->rtt;
		slope_ = slope;
		intercept_ = intercept;
		t_ref_ = t_ref;
		max_lookback_ = std::max(kMaxExtrap, t_ref - rounds_.front().t);
		fitted_ = true;
	}

	double window_;
	std::deque<round> rounds_;
	bool fitted_{false};
	bool multi_probe_{false};
	double latest_offset_{0};
	double slope_{0}, intercept_{0}, t_ref_{0}, max_lookback_{kMaxExtrap}, sigma_{0}, min_rtt_{0},
		first_miss_t_{0};
	int misses_{0};
	bool miss_positive_{false};
};

} // namespace lsl

#endif
