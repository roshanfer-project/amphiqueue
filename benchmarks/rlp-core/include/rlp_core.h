#pragma once

// RLP-core: every credit decision, as plain C++. Events go in with the current time; actions come out
// in a caller-owned Actions, which the caller applies after the call returns.
// The core never opens a socket, logs, or reads a clock for a decision.
//
// The credit server (Credit Requests, returns, limits), the mesh credit
// client (fan-out bookkeeping, the ppm queue, replica bindings) and the
// ingress client (admission, AIMD, the queue of admitted requests).
//
// No handler touches the heap in steady state: the API types are fixed size,
// and per-RPC containers draw from the core's pool (docs/memory.md).

#include "estimators.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory_resource>
#include <netinet/in.h>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace rlp {

using Id = int64_t;
using Ep = uint16_t;    // hosted endpoint
using Route = uint16_t; // downstream route
using Replica = uint16_t; // index into RouteCfg::replicas
constexpr size_t kPriorities = 3;
// Datagrams one handler call may emit; every endpoint has fewer downstreams.
constexpr size_t kMaxSend = 32;

enum class Fanout : uint8_t { SEQUENTIAL = 1, PARALLEL = 2, DYNAMIC = 3 };
// OFF: a grant releases the RPC it was requested for. FCFS and EDF: it
// releases the head of the route's queue, by arrival or by deadline.
enum class LateBinding : uint8_t { OFF, FCFS, EDF };

struct EndpointCfg {
  std::string name;
  Fanout fanout = Fanout::SEQUENTIAL;
  std::vector<Route> downstreams;
};

struct RouteCfg {
  std::string name;
  std::vector<sockaddr_in> replicas; // the host connects in this order
};

// An ingress thread's client: one route, one priority, AIMD on its SLO.
struct IngressCfg {
  std::string route; // the thread's ingress service
  uint8_t priority = 0; // 0..2, stamped on every Credit Request
  int64_t slo_us = 0;
  float aimd_err_d = -0.05F;
  float aimd_err_i = -0.3F;
  float aimd_adj_d = 1.5F;
  float aimd_adj_i = 1.0F;
  float safe_multiply = 2.0F;
  bool lb_mode = false;             // admit past the cap
  bool concurrent_requests = false; // else one Credit Request in flight
};

struct CoreConfig {
  std::vector<EndpointCfg> endpoints;
  std::vector<RouteCfg> routes; // empty for a leaf
  std::optional<int> cpu_count;
  int extra_limit = 0;
  std::optional<float> over_commitment;
  LateBinding late_binding = LateBinding::OFF;
  uint64_t seed = 0; // the replica pick's tie-break generator
  std::optional<IngressCfg> ingress; // set on an ingress thread only
  // Stamp metrics with `now` instead of the wall clock (simulators).
  bool metrics_sim_time = false;
};

// v2's credit datagram: a 27-byte header, then the service name.
struct Datagram {
  sockaddr_in addr{};
  uint8_t len = 0;
  std::array<char, 255> bytes{};
};

// Send RPC `id` on `route` to `replica`.
struct Release {
  Id id;
  Route route;
  Replica replica;
};

// Fixed size, so a handler never allocates. The host applies the release
// first, then the datagrams.
struct Actions {
  std::array<Datagram, kMaxSend> send_buf{};
  size_t n_send = 0;
  std::optional<Release> release;

  // Appends d; aborts past kMaxSend.
  void send(const Datagram &d) {
    RLP_CHECK(n_send < kMaxSend, "more than %zu datagrams in one call",
              kMaxSend);
    send_buf[n_send++] = d;
  }
  // The datagrams appended since the last clear().
  std::span<const Datagram> sent() const { return {send_buf.data(), n_send}; }
  // Empties the actions for the next call.
  void clear() {
    n_send = 0;
    release.reset();
  }
};

// A sub-request the app sent; `parent` is the endpoint serving its parent.
struct NewRpc {
  Id id; // the parent's id in the upper 32 bits
  Ep parent;
  Route route;
  uint8_t priority;
  int64_t deadline; // EDF key
  Time arrived;     // FCFS key and the start of wait-to-tx
};

// Timings of a response the ingress sent back to its client.
struct ResponseTimes {
  int32_t service_us; // since the request went downstream
  int32_t e2e_us;     // since the request reached the ingress
};

// Per-priority, per-endpoint queues of pending grants, gated by per-endpoint
// and global in-flight limits. Priorities are served 16/4/1 rounds each.
class CreditQueue {
public:
  CreditQueue(size_t endpoints, int32_t initial_limit, int32_t global_limit,
              std::pmr::memory_resource *);

  void push(Datagram grant, Time enqueued, Ep, size_t priority);
  // Next grant whose endpoint and the pod are under their limits; counts it
  // as in flight.
  std::optional<std::pair<Datagram, Time>> pop();

  // Count a request in or out of flight for ep and the pod.
  void in_flight_up(Ep);
  void in_flight_down(Ep);
  // Limits and counters, per endpoint and for the pod.
  void set_limit(Ep ep, int32_t limit) { limit_.at(ep) = limit; }
  void set_global_limit(int32_t limit) { global_limit_ = limit; }
  int32_t limit(Ep ep) const { return limit_.at(ep); }
  int32_t global_limit() const { return global_limit_; }
  int32_t in_flight(Ep ep) const { return in_flight_.at(ep); }
  size_t size() const { return size_; } // grants waiting

private:
  struct Pending {
    Datagram grant;
    Time enqueued;
  };
  // One priority level: a queue per endpoint, served round robin.
  struct Level {
    std::vector<std::pmr::deque<Pending>> queues;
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
  // Containers point into pool_.
  Core(const Core &) = delete;
  Core &operator=(const Core &) = delete;

  // A Credit Request, Return or (mesh) Grant from a peer.
  void on_datagram(const char *data, size_t len, const sockaddr_in &from,
                   Time now, Actions &);
  // The app sent a sub-request: bind a replica and ask it for a credit.
  void on_new_rpc(const NewRpc &, Time now, Actions &);
  // The response to sub-request `child` arrived after `service_us`; nullopt
  // (an error response) skips the service-time sample.
  void on_sub_res_in(Id child, Route, std::optional<int32_t> service_us,
                     Time now);
  // The response to upstream request `parent` left after `service_us`.
  void on_full_res_out(Id parent, Ep, std::optional<int32_t> service_us,
                       Time now, Actions &);

  // A client request reached the ingress; false: over the cap, answer 503.
  bool on_ingress_request(Id, Time arrived, Time now, Actions &);
  // The ingress answered a client; nullopt (an error) samples nothing.
  void on_ingress_response(std::optional<ResponseTimes>, Time now);

  // Name to index; aborts on an unknown name.
  Ep ep(std::string_view) const;
  Route route(std::string_view) const;
  const std::vector<sockaddr_in> &replicas(Route r) const {
    return cfg_.routes.at(r).replicas;
  }
  // Parents with sub-requests in progress.
  size_t fanouts() const { return parents_.size(); }
  // RPCs waiting for a credit on route r.
  size_t queued(Route r) const { return routes_.at(r).ppm.size(); }
  int32_t waiting(Route r, Replica i) const {
    return routes_.at(r).waiting.at(i);
  }

  // The ingress's admission cap and queue length.
  size_t ingress_cap() const { return ingress_.value().cap; }
  size_t ingress_queued() const { return ingress_.value().queue.size(); }

  // The credit server's queue and limits, read-only.
  const CreditQueue &credit_queue() const { return credits_; }

private:
  friend struct CoreTestPeer; // tests seed the downstream estimators
  struct EndpointState {
    EndpointCfg cfg;
    Ema us_service_time;
    Ema us_sidecar_rtt;
#ifdef SIDECAR_METRICS
    uint16_t limit_metric = 0;
    uint16_t local_rt_metric = 0;
#endif
  };
  struct Queued {
    int64_t key;
    Time arrived;
  };
  struct RouteState {
    explicit RouteState(std::pmr::memory_resource *mr)
        : bindings(mr), ppm(mr), ppm_order(mr) {}
    std::string name;
    std::vector<int32_t> waiting; // credits requested, not yet used
    std::pmr::unordered_map<Id, Replica> bindings;
    // The ppm queue: RPCs waiting for a credit, ordered by (key, id).
    std::pmr::unordered_map<Id, Queued> ppm;
    std::pmr::set<std::pair<int64_t, Id>> ppm_order;
    Ema ds_service_time;
    Ema ds_sidecar_rtt;
    Ema wait_to_tx;
    int32_t last_rtt_us = 0;
  };
  // A parent with sub-requests, keyed by its id (child id >> 32).
  struct Parent {
    Ep ep;
    uint8_t req = 0; // grants used (parallel, dynamic)
    uint8_t res = 0; // sub-responses (parallel)
    Route dyn_route = 0;
  };
  // A dynamic fan-out grant held until the last grant arrives.
  struct HeldReturn {
    Route route;
    Id id;
    Datagram d;
  };
  // An ingress thread's client state.
  struct IngressState {
    struct Entry {
      Id id;
      Time arrived;
    };
    IngressState(IngressCfg c, Route r, std::pmr::memory_resource *mr)
        : cfg(std::move(c)), route(r), queue(mr) {}
    IngressCfg cfg;
    Route route;
    std::pmr::deque<Entry> queue; // admitted, waiting for a credit, FIFO
    size_t requested = 0; // Credit Requests in flight, for queue[0..requested)
    size_t cap = 10;      // admission cap, moved by AIMD
    SmoothedQuantileEstimator e2e;
    TimeWeightedMean queue_mean;  // queue length over time
    TimeWeightedMean concurrency; // released, not yet answered (DSC)
#ifdef SIDECAR_METRICS
    uint16_t qs_metric = 0;
    uint16_t cap_metric = 0;
    uint16_t err_metric = 0;
#endif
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
  void on_grant(const char *data, size_t len, std::string_view service,
                const sockaddr_in &from, Time now, Actions &);
  void send_grant(Time now, Actions &);
  void in_flight_down(Ep, Time now, Actions &);
  Parent &parent_of(Id child);
  Replica bind(Route, Id);
  Replica unbind(Route, Id);
  void request_credit(Route, Replica, Id, uint8_t priority, Fanout, Time now,
                      Actions &);
  void sample_ds_rtt(Route, int32_t us, Time now);
  void ingress_grant(Route, Id credit_id, Time now, Actions &);
  void ingress_request_more(Time now, Actions &);
  void ingress_queue_changed(Time now);
  void aimd(Time now);
  // Pops `id`, or the head when id is nullopt; returns the id and arrival.
  std::pair<Id, Time> ppm_pop(Route, std::optional<Id>);
  void release(Route, Id rpc, Replica, Time arrived, Time now, Actions &);
  void update_limits(Ep, int32_t rtt, Time now);
  float local_service_time(const EndpointState &) const;
  float theo_term(const EndpointState &) const;

  // First member: everything below allocates from it.
  std::pmr::unsynchronized_pool_resource pool_;
  CoreConfig cfg_;
  std::mt19937_64 rng_;
  std::vector<EndpointState> endpoints_;
  std::vector<RouteState> routes_;
  Index ep_index_;
  Index route_index_;
  CreditQueue credits_;
  std::pmr::unordered_map<Id, Parent> parents_;
  std::pmr::unordered_multimap<Id, HeldReturn> held_; // by parent id
  std::optional<IngressState> ingress_;
#ifdef SIDECAR_METRICS
  uint16_t global_limit_metric_ = 0;
#endif
};

} // namespace rlp
