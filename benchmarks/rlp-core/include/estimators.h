#pragma once

// Time, checks and estimators for RLP-core. Standard library only (plus
// libs/metrics.h under SIDECAR_METRICS).

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#ifdef SIDECAR_METRICS
#include "metrics.h"
#include <string>
#endif

namespace rlp {

using Time = std::chrono::steady_clock::time_point;

// Microseconds since the clock's epoch, truncated as the sidecar always has.
inline int64_t to_us(Time t) {
  return std::chrono::duration_cast<std::chrono::microseconds>(
             t.time_since_epoch())
      .count();
}

// Timestamp of a metric record, us: the wall clock, as the host's own
// records use, or `now` when a simulator asks for simulated time.
inline int64_t metric_ts([[maybe_unused]] Time now,
                         [[maybe_unused]] bool sim_time) {
#ifdef SIDECAR_METRICS
  if (!sim_time)
    return metrics::now_us();
#endif
  return to_us(now);
}

// Prints "FATAL rlp-core file:line: <message>" to stderr and aborts; the
// host's failure handler (glog in the sidecar) then dumps the stack.
[[noreturn]] void die(const char *file, int line, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

#define RLP_CHECK(cond, ...)                                                   \
  do {                                                                         \
    if (!(cond)) [[unlikely]]                                                  \
      ::rlp::die(__FILE__, __LINE__, __VA_ARGS__);                             \
  } while (0)

// Exponential moving average, alpha 0.01; every 1000th update records the
// value as metric "EMA <name> T:T".
class Ema {
public:
  // Records under "EMA <name> T:T"; without a name nothing is recorded.
  void set_metric([[maybe_unused]] std::string_view name) {
#ifdef SIDECAR_METRICS
    metric_ = metrics::id("EMA " + std::string(name) + " T:T");
#endif
  }

  // Folds in sample v; every 1000th update records the value at `now`.
  void update(int32_t v, [[maybe_unused]] Time now,
              [[maybe_unused]] bool sim_time) {
    count_++;
    value_ = kAlpha * (float)v + (1 - kAlpha) * value_;
#ifdef SIDECAR_METRICS
    if (count_ % 1000 == 0 && metric_ != 0)
      metrics::record(metric_, value_, 0, metric_ts(now, sim_time));
#endif
  }

  float value() const { return value_; }   // the current average
  uint32_t count() const { return count_; } // samples so far

private:
  static constexpr float kAlpha = 0.01F;
  uint32_t count_ = 0;
  float value_ = 0;
#ifdef SIDECAR_METRICS
  uint16_t metric_ = 0;
#endif
};

// Time-weighted mean of a piecewise-constant x: the integral of x dt since
// the last value() call, divided by the window. Records "TwAvg <name> N:N"
// on value() and every 250 ms between calls, once a name is set.
class TimeWeightedMean {
public:
  // Records under "TwAvg <name> N:N"; without a name nothing is recorded.
  void set_metric([[maybe_unused]] std::string_view name,
                  [[maybe_unused]] bool sim_time = false) {
#ifdef SIDECAR_METRICS
    metric_ = metrics::id("TwAvg " + std::string(name) + " N:N");
    sim_time_ = sim_time;
#endif
  }

  // x += 1 at t.
  void up(Time t) { update(last_flush_ ? last_x_ + 1.0 : 1.0, t); }
  // x -= 1 at t; aborts below zero.
  void down(Time t) {
    const double b = last_flush_ ? last_x_ : 0.0;
    RLP_CHECK(b - 1 >= 0, "TimeWeightedMean went negative");
    update(b - 1.0, t);
  }
  // x = sample from t on.
  void update(double sample, Time t) {
    if (!last_flush_) {
      last_flush_ = t;
      last_t_ = t;
      last_x_ = sample;
      return;
    }
    const double dt = std::chrono::duration<double>(t - last_t_).count();
    if (dt > 0.0)
      area_ += last_x_ * dt;
    last_x_ = sample;
    last_t_ = t;
#ifdef SIDECAR_METRICS
    if (metric_ != 0 && last_value_call_ && t - *last_value_call_ >= kSnapshot &&
        (!last_snapshot_ || t - *last_snapshot_ >= kSnapshot)) {
      metrics::record(metric_, (float)snapshot_mean(t), 0,
                      metric_ts(t, sim_time_));
      last_snapshot_ = t;
    }
#endif
  }
  // The mean since the previous call; starts a new window.
  double value(Time now) {
    if (!last_flush_ || !(now > *last_flush_))
      return 0;
    if (now > last_t_)
      area_ += last_x_ * std::chrono::duration<double>(now - last_t_).count();
    area_ /= std::chrono::duration<double>(now - *last_flush_).count();
    last_flush_ = now;
    last_t_ = now;
#ifdef SIDECAR_METRICS
    if (metric_ != 0)
      metrics::record(metric_, (float)area_, 0, metric_ts(now, sim_time_));
    last_value_call_ = now;
    last_snapshot_ = now;
#endif
    return std::exchange(area_, 0.0);
  }
  bool empty() const { return !last_flush_; } // no sample yet

private:
#ifdef SIDECAR_METRICS
  static constexpr std::chrono::milliseconds kSnapshot{250};
  // The running mean at now, without starting a new window.
  double snapshot_mean(Time now) const {
    if (!last_flush_ || !(now > *last_flush_))
      return 0.0;
    double snap = area_;
    if (now > last_t_)
      snap += last_x_ * std::chrono::duration<double>(now - last_t_).count();
    return snap / std::chrono::duration<double>(now - *last_flush_).count();
  }
  uint16_t metric_ = 0;
  bool sim_time_ = false;
  std::optional<Time> last_value_call_;
  std::optional<Time> last_snapshot_;
#endif
  std::optional<Time> last_flush_;
  Time last_t_{};
  double area_ = 0.0;
  double last_x_ = 0.0;
};

// Batches samples; every time_period or sample_period samples it takes the
// batch's target quantile and folds it into an EMA, value(). Buffers are
// reserved up front, so update() never allocates.
class SmoothedQuantileEstimator {
public:
  explicit SmoothedQuantileEstimator(
      double ema_alpha = 0.5,
      std::chrono::milliseconds time_period = std::chrono::milliseconds(200),
      size_t sample_period = 100, double target_quantile = 0.99)
      : ema_alpha_(ema_alpha), time_period_(time_period),
        sample_period_(sample_period), target_q_(target_quantile) {
    const size_t cap = std::max(sample_period_, size_t{1});
    buf_.reserve(cap);
    scratch_.reserve(cap);
  }

  // Records "Tail-<q> <name> T:T" and its "-Smooth" twin on each flush.
  void set_metric([[maybe_unused]] std::string_view name,
                  [[maybe_unused]] bool sim_time = false) {
#ifdef SIDECAR_METRICS
    const std::string tail = "Tail-" + std::to_string(target_q_);
    raw_id_ = metrics::id(tail + " " + std::string(name) + " T:T");
    smooth_id_ = metrics::id(tail + "-Smooth " + std::string(name) + " T:T");
    sim_time_ = sim_time;
#endif
  }

  // Adds a sample; flushes when the batch is full or its period is over.
  void update(double sample, Time now) {
    buf_.push_back(sample);
    if (!next_flush_)
      next_flush_ = now + time_period_;
    if (buf_.size() >= sample_period_ || now >= *next_flush_)
      flush_at(now);
  }

  double value() const { return has_value() ? smoothed_ : 0.0; }
  bool has_value() const { return std::isfinite(smoothed_); }
  // True once per flush that moved value(); clears on read.
  bool consume_flush_updated() { return std::exchange(flush_updated_, false); }

private:
  // Index of the highest sample the quantile interpolation reads.
  static int max_index(int n, double q) {
    if (n <= 1)
      return std::max(0, n - 1);
    if (q <= 0)
      return 0;
    if (q >= 1)
      return n - 1;
    return (int)std::ceil((n - 1) * q);
  }
  // Interpolated quantile q of sorted s (only s[0..max_index] need be sorted).
  static double quantile_sorted(const std::vector<double> &s, double q) {
    if (s.empty())
      return std::numeric_limits<double>::quiet_NaN();
    const int n = (int)s.size();
    if (n == 1 || q <= 0)
      return s[0];
    if (q >= 1)
      return s[(size_t)(n - 1)];
    const double h = (n - 1) * q;
    const int lo = (int)std::floor(h);
    const int hi = (int)std::ceil(h);
    if (lo >= hi)
      return s[(size_t)lo];
    return s[(size_t)lo] + (h - lo) * (s[(size_t)hi] - s[(size_t)lo]);
  }
  // Folds the batch's quantile into the EMA and starts a new batch.
  void flush_at(Time now) {
    next_flush_ = now + time_period_;
    if (buf_.empty())
      return;
    scratch_.assign(buf_.begin(), buf_.end());
    buf_.clear();
    const size_t need = (size_t)max_index((int)scratch_.size(), target_q_) + 1;
    if (need >= scratch_.size())
      std::sort(scratch_.begin(), scratch_.end());
    else
      std::partial_sort(scratch_.begin(),
                        scratch_.begin() + (std::ptrdiff_t)need,
                        scratch_.end());
    const double q = quantile_sorted(scratch_, target_q_);
    scratch_.clear();
    if (!std::isfinite(q))
      return;
    smoothed_ = std::isfinite(smoothed_)
                    ? ema_alpha_ * q + (1.0 - ema_alpha_) * smoothed_
                    : q;
    flush_updated_ = true;
#ifdef SIDECAR_METRICS
    if (raw_id_ != 0) {
      const int64_t ts = metric_ts(now, sim_time_);
      metrics::record(raw_id_, (float)q, 0, ts);
      metrics::record(smooth_id_, (float)smoothed_, 0, ts);
    }
#endif
  }

  double ema_alpha_;
  std::chrono::milliseconds time_period_;
  size_t sample_period_;
  double target_q_;
  std::vector<double> buf_;
  std::vector<double> scratch_;
  std::optional<Time> next_flush_;
  double smoothed_ = std::numeric_limits<double>::quiet_NaN();
  bool flush_updated_ = false;
#ifdef SIDECAR_METRICS
  uint16_t raw_id_ = 0;
  uint16_t smooth_id_ = 0;
  bool sim_time_ = false;
#endif
};

} // namespace rlp
