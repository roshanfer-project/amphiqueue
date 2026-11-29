#pragma once

// Time, checks and estimators for RLP-core. Standard library only (plus
// libs/metrics.h under SIDECAR_METRICS).

#include <chrono>
#include <cstdint>
#include <string_view>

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

} // namespace rlp
