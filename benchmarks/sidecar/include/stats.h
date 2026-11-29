#pragma once

#include "fast_map.hpp"
#include "rlp_core.h"
#include "rpc_message.h"
#include "tdigest.h"
#include <chrono>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#ifdef SIDECAR_METRICS
#include "metrics.h"
#endif

class MovingAverage {
public:
  MovingAverage();

  // delete copy semantics
  MovingAverage(const MovingAverage &) = delete;
  MovingAverage &operator=(const MovingAverage &) = delete;

  // delete move semantics
  MovingAverage(MovingAverage &&) = delete;
  MovingAverage &operator=(MovingAverage &&) = delete;

  void update(int32_t);
  float get_value();
  uint32_t get_count() const;
  void set_description(std::string desc) {
    description = desc;
#ifdef SIDECAR_METRICS
    metric_id = metrics::id("MA " + description + " T:T");
#endif
  }

private:
  uint32_t count;
  float value;
  std::string description;
#ifdef SIDECAR_METRICS
  uint16_t metric_id = 0;
#endif
};

class Counter {
public:
  Counter(std::string);

  void up(int32_t);
  void down(int32_t);
  int32_t get_count();

private:
  int32_t count;
  std::string description;
};

class TDigest {
public:
  TDigest() : td(td_new(200)), count(0), description("") {}

  void add(int32_t);
  double get_quantile(double q) {
    double val = td_value_at(td, q);
    return std::isnan(val) ? 0 : val;
  }
  void set_description(std::string dec) {
    description = dec;
#ifdef SIDECAR_METRICS
    p95_id = metrics::id("TD-95 " + description + " T:T");
    p99_id = metrics::id("TD-99 " + description + " T:T");
#endif
  }

  // delete copy semantics
  TDigest(const TDigest &) = delete;
  TDigest &operator=(const TDigest &) = delete;

  // delete move semantics
  TDigest(TDigest &&) = delete;
  TDigest &operator=(TDigest &&) = delete;

private:
  td_histogram_t *td;
  int64_t count;
  std::string description;
#ifdef SIDECAR_METRICS
  uint16_t p95_id = 0;
  uint16_t p99_id = 0;
#endif
};

class Stats {
public:
  Stats(std::vector<std::string>, std::vector<std::string>);

  // delete copy semantics
  Stats(const Stats &) = delete;
  Stats &operator=(const Stats &) = delete;

  // delete move semantics
  Stats(Stats &&) = delete;
  Stats &operator=(Stats &&) = delete;

  void report_latency(const std::shared_ptr<RPCMessage> &rpc);

public:
  Counter mode2_credits;
  LocalMap<rlp::SmoothedQuantileEstimator> tail_ds_service_time_us;

#ifdef SIDECAR_METRICS
  // Metric ids interned once at construction; only the method varies per RPC.
  struct RpcMetricIds {
    uint16_t e2e = 0;
    uint16_t req_for = 0;
    uint16_t res_for = 0;
    metrics::MethodCache methods;
  };
  LocalMap<RpcMetricIds> rpc_ids_ingress; // keyed by us (hosted) service
  LocalMap<RpcMetricIds> rpc_ids_egress;  // keyed by ds service
#endif
};