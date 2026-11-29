#pragma once

// RLP-core: every credit decision, as plain C++ (docs/plan/migration-plan.md,
// "RLP-core (step 6)"). Events go in with the current time; actions come out
// in a caller-owned Actions, which the caller applies after the call returns.
// The core never opens a socket, logs, or reads a clock for a decision.
//
// Step 6a: the credit server (Credit Requests, returns, limits). The client
// paths still live in the sidecar's State and feed the core through the
// methods marked "until 6b".

#include "estimators.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <netinet/in.h>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace rlp {

using Id = int64_t;
using Ep = uint16_t;    // hosted endpoint
using Route = uint16_t; // downstream route
constexpr size_t kPriorities = 3;

enum class Fanout : uint8_t { SEQUENTIAL = 1, PARALLEL = 2, DYNAMIC = 3 };

struct EndpointCfg {
  std::string name;
  Fanout fanout = Fanout::SEQUENTIAL;
  std::vector<Route> downstreams;
};

struct RouteCfg {
  std::string name;
};

struct CoreConfig {
  std::vector<EndpointCfg> endpoints;
  std::vector<RouteCfg> routes; // empty for a leaf
  std::optional<int> cpu_count;
  int extra_limit = 0;
  std::optional<float> over_commitment;
  // Stamp metrics with `now` instead of the wall clock (simulators).
  bool metrics_sim_time = false;
};

// v2's credit datagram: a 27-byte header, then the service name.
struct Datagram {
  sockaddr_in addr{};
  uint8_t len = 0;
  std::array<char, 255> bytes{};
};

struct Actions {
  std::vector<Datagram> send;
  void clear() { send.clear(); }
};

// Per-priority, per-endpoint queues of pending grants, gated by per-endpoint
// and global in-flight limits. Priorities are served 16/4/1 rounds each.
class CreditQueue {
public:
  CreditQueue(size_t endpoints, int32_t initial_limit, int32_t global_limit);

  void push(Datagram grant, Time enqueued, Ep, size_t priority);
  // Next grant whose endpoint and the pod are under their limits; counts it
  // as in flight.
  std::optional<std::pair<Datagram, Time>> pop();

  void in_flight_up(Ep);
  void in_flight_down(Ep);
  void set_limit(Ep ep, int32_t limit) { limit_.at(ep) = limit; }
  void set_global_limit(int32_t limit) { global_limit_ = limit; }
  int32_t limit(Ep ep) const { return limit_.at(ep); }
  int32_t global_limit() const { return global_limit_; }
  int32_t in_flight(Ep ep) const { return in_flight_.at(ep); }
  size_t size() const { return size_; }

private:
  struct Pending {
    Datagram grant;
    Time enqueued;
  };
  // One priority level: a queue per endpoint, served round robin.
  struct Level {
    std::vector<std::deque<Pending>> queues;
    size_t next = 0;
    size_t size = 0;
  };
  std::optional<Pending> pop_level(Level &);

  std::array<Level, kPriorities> levels_;
  static constexpr std::array<size_t, kPriorities> kWeights{16, 4, 1};
  size_t level_ = 0;
  size_t rounds_left_ = kWeights[0];
  size_t size_ = 0;
  std::vector<int32_t> in_flight_;
  std::vector<int32_t> limit_;
  int32_t total_in_flight_ = 0;
  int32_t global_limit_;
};

class Core {
public:
  explicit Core(CoreConfig);

  // A Credit Request or a Credit Return from a peer. Grants are not handled
  // here until 6b.
  void on_datagram(const char *data, size_t len, const sockaddr_in &from,
                   Time now, Actions &);
  // The response to an upstream request finished: one fewer in flight.
  void on_full_res_out(Ep, Time now, Actions &);

  // Until 6b: the client paths in State call these.
  void in_flight_up(Ep);
  void in_flight_down(Ep, Time now, Actions &);
  void sample_us_service_time(Ep, int32_t us, Time now);
  void sample_ds_service_time(Route, int32_t us, Time now);
  void sample_wait_to_tx(Route, int32_t us, Time now);
  void sample_ds_rtt(Route, int32_t us, Time now);
  int32_t last_rtt_us(Route r) const { return routes_.at(r).last_rtt_us; }

  // Name to index; aborts on an unknown name.
  Ep ep(std::string_view) const;
  Route route(std::string_view) const;

  const CreditQueue &credit_queue() const { return credits_; }

private:
  struct EndpointState {
    EndpointCfg cfg;
    Ema us_service_time;
    Ema us_sidecar_rtt;
#ifdef SIDECAR_METRICS
    uint16_t limit_metric = 0;
    uint16_t local_rt_metric = 0;
#endif
  };
  struct RouteState {
    std::string name;
    Ema ds_service_time;
    Ema ds_sidecar_rtt;
    Ema wait_to_tx;
    int32_t last_rtt_us = 0;
  };
  struct StrHash {
    using is_transparent = void;
    size_t operator()(std::string_view s) const noexcept {
      return std::hash<std::string_view>{}(s);
    }
  };
  using Index =
      std::unordered_map<std::string, uint16_t, StrHash, std::equal_to<>>;

  void on_credit_request(const char *data, size_t len,
                         std::string_view service, const sockaddr_in &from,
                         Time now, Actions &);
  void send_grant(Time now, Actions &);
  void update_limits(Ep, int32_t rtt, Time now);
  float local_service_time(const EndpointState &) const;
  float theo_term(const EndpointState &) const;

  CoreConfig cfg_;
  std::vector<EndpointState> endpoints_;
  std::vector<RouteState> routes_;
  Index ep_index_;
  Index route_index_;
  CreditQueue credits_;
#ifdef SIDECAR_METRICS
  uint16_t global_limit_metric_ = 0;
#endif
};

} // namespace rlp
