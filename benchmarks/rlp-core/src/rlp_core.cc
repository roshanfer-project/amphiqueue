#include "rlp_core.h"
#include <algorithm>
#include <climits>
#include <cfloat>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace rlp {

// Prints the failure with its location and aborts (RLP_CHECK).
void die(const char *file, int line, const char *fmt, ...) {
  std::fprintf(stderr, "FATAL rlp-core %s:%d: ", file, line);
  va_list args;
  va_start(args, fmt);
  std::vfprintf(stderr, fmt, args);
  va_end(args);
  std::fputc('\n', stderr);
  std::fflush(stderr);
  std::abort();
}

namespace {

// The credit header (docs/protocol.md, Wire format).
constexpr size_t kHeader = 27;
constexpr uint8_t kCredit = 0x01; // byte 1: Credit Request or Grant
constexpr uint8_t kReturn = 0x02; // byte 1: Credit Return
constexpr uint8_t kGrant = 0x01;  // byte 2: 0x00 request, 0x01 grant
constexpr size_t kIdField = 5; // int64
constexpr size_t kPriorityByte = 13;
constexpr size_t kFanoutByte = 14;
constexpr size_t kSentField = 15; // int64: sender's steady clock, us
constexpr size_t kTimeField = 23; // int32: sender's RTT, then queueing time
// AIMD grows the cap only while the queue averages this share of it.
constexpr float kAimdQueueTh = 0.8F;

// Big-endian int32 at p.
int32_t read_i32(const char *p) {
  return (int32_t)((uint32_t)(unsigned char)p[0] << 24 |
                   (uint32_t)(unsigned char)p[1] << 16 |
                   (uint32_t)(unsigned char)p[2] << 8 |
                   (uint32_t)(unsigned char)p[3]);
}

// Writes v at p, big-endian.
void write_i32(char *p, int32_t v) {
  p[0] = (char)((unsigned char)(v >> 24));
  p[1] = (char)((unsigned char)(v >> 16));
  p[2] = (char)((unsigned char)(v >> 8));
  p[3] = (char)((unsigned char)(v & 0xFF));
}

// Big-endian int64 at p.
int64_t read_i64(const char *p) {
  uint64_t v = 0;
  for (int i = 0; i < 8; i++)
    v = v << 8 | (unsigned char)p[i];
  return (int64_t)v;
}

// Writes v at p, big-endian.
void write_i64(char *p, int64_t v) {
  for (int i = 0; i < 8; i++)
    p[i] = (char)((unsigned char)((uint64_t)v >> (56 - 8 * i)));
}

// Microseconds from `from` to `to`.
int32_t us_between(Time from, Time to) {
  return (int32_t)std::chrono::duration_cast<std::chrono::microseconds>(to -
                                                                        from)
      .count();
}

} // namespace

///// CreditQueue

// One empty queue per endpoint at every priority level, on the core's pool.
CreditQueue::CreditQueue(size_t endpoints, int32_t initial_limit,
                         int32_t global_limit, std::pmr::memory_resource *mr)
    : in_flight_(endpoints, 0), limit_(endpoints, initial_limit),
      global_limit_(global_limit) {
  for (auto &level : levels_) {
    level.queues.reserve(endpoints);
    for (size_t i = 0; i < endpoints; i++)
      level.queues.emplace_back(mr);
  }
}

// Queues a grant for endpoint ep at the given priority.
void CreditQueue::push(Datagram grant, Time enqueued, Ep ep, size_t priority) {
  RLP_CHECK(priority < kPriorities, "priority %zu out of range", priority);
  auto &level = levels_[priority];
  level.queues.at(ep).push_back(Pending{grant, enqueued});
  level.size++;
  size_++;
}

// Round robin over the level's endpoints: the next grant under its limits.
std::optional<CreditQueue::Pending> CreditQueue::pop_level(Level &level) {
  if (level.size == 0)
    return std::nullopt;
  const size_t n = level.queues.size();
  for (size_t tried = 0; tried < n; tried++) {
    const size_t ep = level.next;
    level.next = (level.next + 1) % n;
    auto &q = level.queues[ep];
    if (!q.empty() && in_flight_[ep] < limit_[ep] &&
        total_in_flight_ < global_limit_) {
      in_flight_[ep]++;
      total_in_flight_++;
      Pending p = q.front();
      q.pop_front();
      level.size--;
      return p;
    }
  }
  return std::nullopt;
}

// The next grant to send, serving priorities 16/4/1 rounds each.
std::optional<std::pair<Datagram, Time>> CreditQueue::pop() {
  if (size_ == 0 || total_in_flight_ >= global_limit_)
    return std::nullopt;
  const size_t first = level_;
  while (true) {
    if (auto p = pop_level(levels_[level_])) {
      if (--rounds_left_ == 0) {
        level_ = (level_ + 1) % kPriorities;
        rounds_left_ = kWeights[level_];
      }
      size_--;
      return std::make_pair(p->grant, p->enqueued);
    }
    level_ = (level_ + 1) % kPriorities;
    rounds_left_ = kWeights[level_];
    if (level_ == first)
      return std::nullopt;
  }
}

// One more request in flight for ep and the pod.
void CreditQueue::in_flight_up(Ep ep) {
  in_flight_.at(ep)++;
  total_in_flight_++;
}

// One fewer request in flight for ep and the pod.
void CreditQueue::in_flight_down(Ep ep) {
  in_flight_.at(ep)--;
  total_in_flight_--;
}

///// Core

// Per-endpoint limit before the first update: 2 * cpu + extra.
static int32_t initial_limit(const CoreConfig &cfg) {
  return cfg.cpu_count.value_or(-1) * 2 + cfg.extra_limit;
}

// Pod limit before the first update: leaves only; others are unlimited.
static int32_t initial_global_limit(const CoreConfig &cfg) {
  if (!cfg.routes.empty())
    return INT_MAX; // intermediate services use per-endpoint limits only
  const int32_t max_limit = initial_limit(cfg);
  const int32_t sum_limit = max_limit * (int32_t)cfg.endpoints.size();
  return max_limit + (int32_t)((float)(sum_limit - max_limit) *
                               cfg.over_commitment.value_or(-1));
}

// Blocks up to 64 KiB come from the pool's free lists; libc++'s deque block
// for a Pending grant is about 4.4 KiB.
static constexpr std::pmr::pool_options kPoolOptions{0, 1 << 16};

// Builds the name indexes, estimators and metric ids; checks the config.
Core::Core(CoreConfig cfg)
    : pool_(kPoolOptions), cfg_(std::move(cfg)), rng_(cfg_.seed),
      credits_(cfg_.endpoints.size(), initial_limit(cfg_),
               initial_global_limit(cfg_), &pool_),
      parents_(&pool_), held_(&pool_) {
  for (size_t i = 0; i < cfg_.routes.size(); i++) {
    const auto &name = cfg_.routes[i].name;
    RLP_CHECK(route_index_.emplace(name, (Route)i).second,
              "duplicate route %s", name.c_str());
    RLP_CHECK(kHeader + name.size() <= Datagram{}.bytes.size(),
              "route name too long: %s", name.c_str());
    RouteState r(&pool_);
    r.name = name;
    r.waiting.assign(cfg_.routes[i].replicas.size(), 0);
    r.ds_service_time.set_metric("DS-RT-" + name);
    r.ds_sidecar_rtt.set_metric("DS-RTT-" + name);
    r.wait_to_tx.set_metric("DS-WAIT-TO-CREDIT-" + name);
    routes_.push_back(std::move(r));
  }
  for (size_t i = 0; i < cfg_.endpoints.size(); i++) {
    const auto &e = cfg_.endpoints[i];
    RLP_CHECK(ep_index_.emplace(e.name, (Ep)i).second, "duplicate endpoint %s",
              e.name.c_str());
    for (Route r : e.downstreams)
      RLP_CHECK(r < routes_.size(), "endpoint %s: downstream %u out of range",
                e.name.c_str(), (unsigned)r);
    RLP_CHECK(e.downstreams.size() < kMaxSend,
              "endpoint %s has %zu downstreams, at most %zu", e.name.c_str(),
              e.downstreams.size(), kMaxSend - 1);
    EndpointState s;
    s.cfg = e;
    s.us_service_time.set_metric("US-RT-" + e.name);
    s.us_sidecar_rtt.set_metric("US-RTT-" + e.name);
#ifdef SIDECAR_METRICS
    s.limit_metric = metrics::id("LIMIT LOCAL-" + e.name + " T:T");
    s.local_rt_metric = metrics::id("Measured Local-RT-" + e.name + " T:T");
#endif
    endpoints_.push_back(std::move(s));
  }
#ifdef SIDECAR_METRICS
  global_limit_metric_ = metrics::id("LIMIT GLOBAL T:T");
#endif
  // Late binding releases a route's head on a sequential grant. A parallel or
  // dynamic sub-request queued on the same route would leave on the wrong
  // credit, and its own grant would then find it gone.
  if (cfg_.late_binding != LateBinding::OFF) {
    for (Route r = 0; r < routes_.size(); r++) {
      bool sequential = false, fanout = false;
      for (const auto &e : cfg_.endpoints)
        if (std::find(e.downstreams.begin(), e.downstreams.end(), r) !=
            e.downstreams.end())
          (e.fanout == Fanout::SEQUENTIAL ? sequential : fanout) = true;
      RLP_CHECK(!(sequential && fanout),
                "late binding: route %s is called by both sequential and "
                "fan-out endpoints",
                routes_[r].name.c_str());
    }
  }
  if (cfg_.ingress) {
    const auto &c = *cfg_.ingress;
    RLP_CHECK(c.priority < kPriorities, "ingress priority %u, at most %zu",
              (unsigned)c.priority, kPriorities - 1);
    RLP_CHECK(c.slo_us > 0, "ingress %s has no SLO", c.route.c_str());
    ingress_.emplace(c, route(c.route), &pool_);
    const bool sim = cfg_.metrics_sim_time;
    ingress_->e2e.set_metric("E2E-" + c.route, sim);
    ingress_->queue_mean.set_metric("Ingress-Mean-" + c.route, sim);
    ingress_->concurrency.set_metric("DSC-" + c.route, sim);
#ifdef SIDECAR_METRICS
    ingress_->qs_metric = metrics::id("Measured QS-" + c.route + " T:T");
    ingress_->cap_metric = metrics::id("Measured QS-CAP-" + c.route + " T:T");
    ingress_->err_metric = metrics::id("Measured ERR-" + c.route + " N:N");
#endif
  }
}

// Index of hosted endpoint `name`; aborts if unknown.
Ep Core::ep(std::string_view name) const {
  auto it = ep_index_.find(name);
  RLP_CHECK(it != ep_index_.end(), "unknown endpoint '%.*s'", (int)name.size(),
            name.data());
  return it->second;
}

// Index of downstream route `name`; aborts if unknown.
Route Core::route(std::string_view name) const {
  auto it = route_index_.find(name);
  RLP_CHECK(it != route_index_.end(), "unknown route '%.*s'", (int)name.size(),
            name.data());
  return it->second;
}

// Validates the header and dispatches a request, grant or return.
void Core::on_datagram(const char *data, size_t len, const sockaddr_in &from,
                       Time now, Actions &acts) {
  RLP_CHECK(len >= 3, "RLP datagram too short: %zu", len);
  const size_t declared = (unsigned char)data[0];
  RLP_CHECK(declared >= kHeader && declared <= len,
            "invalid RLP length byte %zu, received %zu", declared, len);
  const uint8_t type = (unsigned char)data[1];
  const uint8_t flag = (unsigned char)data[2];
  std::string_view service(data + kHeader, declared - kHeader);

  if (type == kReturn) {
    in_flight_down(ep(service), now, acts);
  } else if (type == kCredit && flag == kGrant) {
    on_grant(data, len, service, from, now, acts);
  } else if (type == kCredit) {
    RLP_CHECK(flag == 0x00, "unknown Credit Request flag %u", (unsigned)flag);
    RLP_CHECK(len <= Datagram{}.bytes.size(), "Credit Request too long: %zu",
              len);
    on_credit_request(data, len, service, from, now, acts);
  } else {
    die(__FILE__, __LINE__, "unexpected RLP datagram: type %u flag %u",
        (unsigned)type, (unsigned)flag);
  }
}

// Updates limits from the piggybacked RTT and queues the grant.
void Core::on_credit_request(const char *data, size_t len,
                             std::string_view service, const sockaddr_in &from,
                             Time now, Actions &acts) {
  RLP_CHECK(data[3] == 1, "batching is not allowed: %d credits requested",
            (int)data[3]);
  const Ep e = ep(service);
  const int32_t priority = (int32_t)data[kPriorityByte];
  RLP_CHECK(priority >= 0 && priority < (int32_t)kPriorities,
            "invalid priority %d", priority);
  const int32_t rtt = read_i32(data + kTimeField);
  RLP_CHECK(rtt >= 0, "invalid RTT %d", rtt);
  update_limits(e, rtt, now);

  // The grant is the request with the grant flag and one credit.
  Datagram grant;
  grant.addr = from;
  grant.len = (uint8_t)len;
  std::memcpy(grant.bytes.data(), data, len);
  grant.bytes[2] = (char)kGrant;
  grant.bytes[4] = 1;
  credits_.push(grant, now, e, (size_t)priority);
  send_grant(now, acts);
}

// Sends at most one queued grant, stamped with its time in the queue.
void Core::send_grant(Time now, Actions &acts) {
  auto next = credits_.pop();
  if (!next)
    return;
  auto &[grant, enqueued] = *next;
  write_i32(grant.bytes.data() + kTimeField,
            (int32_t)(to_us(now) - to_us(enqueued)));
  acts.send(grant);
}

// One fewer in flight for e, which may let a queued grant out.
void Core::in_flight_down(Ep e, Time now, Actions &acts) {
  credits_.in_flight_down(e);
  send_grant(now, acts);
}

// Credit round trip to route r, minus the server's queueing time.
void Core::sample_ds_rtt(Route r, int32_t us, Time now) {
  auto &route = routes_.at(r);
  route.last_rtt_us = us;
  route.ds_sidecar_rtt.update(us, now, cfg_.metrics_sim_time);
}

///// Credit client (mesh)

// The fan-out entry of child's parent; aborts if there is none.
Core::Parent &Core::parent_of(Id child) {
  auto it = parents_.find((Id)((uint64_t)child >> 32));
  RLP_CHECK(it != parents_.end(), "no parent for sub-request %lld",
            (long long)child);
  return it->second;
}

// The replica with the fewest credits requested; ties broken at random.
Replica Core::bind(Route r, Id id) {
  auto &route = routes_[r];
  const size_t n = route.waiting.size();
  RLP_CHECK(n > 0, "route %s has no replicas", route.name.c_str());
  Replica pick = 0;
  if (n > 1) {
    const int32_t min =
        *std::min_element(route.waiting.begin(), route.waiting.end());
    const auto ties =
        std::count(route.waiting.begin(), route.waiting.end(), min);
    auto k = std::uniform_int_distribution<long>(0, ties - 1)(rng_);
    for (size_t i = 0; i < n; i++)
      if (route.waiting[i] == min && k-- == 0) {
        pick = (Replica)i;
        break;
      }
  }
  RLP_CHECK(route.bindings.emplace(id, pick).second,
            "id %lld is already bound on route %s", (long long)id,
            route.name.c_str());
  route.waiting[pick]++;
  return pick;
}

// Drops id's binding on route r; returns the replica it named.
Replica Core::unbind(Route r, Id id) {
  auto &route = routes_[r];
  auto it = route.bindings.find(id);
  RLP_CHECK(it != route.bindings.end(), "id %lld is not bound on route %s",
            (long long)id, route.name.c_str());
  const Replica replica = it->second;
  route.bindings.erase(it);
  route.waiting[replica]--;
  return replica;
}

// Emits a Credit Request for rpc to the replica, as v2 encodes it.
void Core::request_credit(Route r, Replica replica, Id id, uint8_t priority,
                          Fanout fanout, Time now, Actions &acts) {
  const auto &name = routes_[r].name;
  Datagram d;
  d.addr = cfg_.routes[r].replicas[replica];
  d.len = (uint8_t)(kHeader + name.size());
  char *b = d.bytes.data();
  b[0] = (char)d.len;
  b[1] = (char)kCredit;
  b[2] = 0x00; // request
  b[3] = 1;    // credits requested
  write_i64(b + kIdField, id);
  b[kPriorityByte] = (char)priority;
  b[kFanoutByte] = (char)fanout;
  write_i64(b + kSentField, to_us(now));
  write_i32(b + kTimeField, routes_[r].last_rtt_us);
  std::memcpy(b + kHeader, name.data(), name.size());
  acts.send(d);
}

// Binds replica(s), sends Credit Request(s) and queues the RPC.
void Core::on_new_rpc(const NewRpc &rpc, Time now, Actions &acts) {
  RLP_CHECK((uint64_t)rpc.id >> 32 != 0,
            "sub-request id %lld has no parent bits", (long long)rpc.id);
  RLP_CHECK(rpc.route < routes_.size(), "route %u out of range",
            (unsigned)rpc.route);
  const auto &cfg = endpoints_.at(rpc.parent).cfg;
  auto [it, fresh] =
      parents_.try_emplace((Id)((uint64_t)rpc.id >> 32), Parent{rpc.parent});
  RLP_CHECK(fresh || it->second.ep == rpc.parent,
            "parent of %lld changed endpoint", (long long)rpc.id);

  if (cfg.fanout == Fanout::DYNAMIC) {
    // Ask every downstream; the last grant decides (on_grant).
    it->second.dyn_route = rpc.route;
    for (Route r : cfg.downstreams)
      request_credit(r, bind(r, rpc.id), rpc.id, rpc.priority, cfg.fanout,
                     now, acts);
  } else {
    request_credit(rpc.route, bind(rpc.route, rpc.id), rpc.id, rpc.priority,
                   cfg.fanout, now, acts);
  }

  int64_t key;
  if (cfg_.late_binding == LateBinding::EDF) {
    RLP_CHECK(rpc.deadline != 0, "sub-request %lld has no deadline",
              (long long)rpc.id);
    key = rpc.deadline;
  } else {
    key = rpc.arrived.time_since_epoch().count();
  }
  auto &route = routes_[rpc.route];
  RLP_CHECK(route.ppm.emplace(rpc.id, Queued{key, rpc.arrived}).second,
            "sub-request %lld is already queued", (long long)rpc.id);
  RLP_CHECK(route.ppm_order.emplace(key, rpc.id).second,
            "sub-request %lld is already ordered", (long long)rpc.id);
}

// Removes `id`, or the head, from route r's ppm queue.
std::pair<Id, Time> Core::ppm_pop(Route r, std::optional<Id> id) {
  auto &route = routes_[r];
  Id pick;
  if (id) {
    pick = *id;
  } else {
    RLP_CHECK(!route.ppm_order.empty(), "a grant on route %s found no RPC",
              route.name.c_str());
    pick = route.ppm_order.begin()->second;
  }
  auto it = route.ppm.find(pick);
  RLP_CHECK(it != route.ppm.end(), "sub-request %lld is not queued on %s",
            (long long)pick, route.name.c_str());
  const Queued q = it->second;
  route.ppm_order.erase({q.key, pick});
  route.ppm.erase(it);
  return {pick, q.arrived};
}

// Emits the Release for rpc and samples its wait for a credit.
void Core::release(Route r, Id rpc, Replica replica, Time arrived, Time now,
                   Actions &acts) {
  RLP_CHECK(!acts.release, "two releases in one call");
  acts.release = Release{rpc, r, replica};
  routes_[r].wait_to_tx.update(us_between(arrived, now), now,
                               cfg_.metrics_sim_time);
}

// A grant for one of our requests: release an RPC per its fan-out rule.
void Core::on_grant(const char *data, size_t len, std::string_view service,
                    const sockaddr_in &from, Time now, Actions &acts) {
  RLP_CHECK(len <= Datagram{}.bytes.size(), "Credit Grant too long: %zu", len);
  const Route r = route(service);
  const Id credit_id = read_i64(data + kIdField);
  const int32_t total = (int32_t)(to_us(now) - read_i64(data + kSentField));
  const int32_t rtt = total - read_i32(data + kTimeField);
  RLP_CHECK(rtt > 0, "invalid RTT %d", rtt);
  sample_ds_rtt(r, rtt, now);
  RLP_CHECK(data[3] == data[4], "credits requested %d, granted %d",
            (int)data[3], (int)data[4]);
  RLP_CHECK(data[4] == 1, "granted %d credits, want 1", (int)data[4]);
  if (ingress_) {
    ingress_grant(r, credit_id, now, acts);
    return;
  }

  const auto fanout = (Fanout)data[kFanoutByte];
  if (fanout == Fanout::SEQUENTIAL) {
    const bool head = cfg_.late_binding != LateBinding::OFF;
    auto [rpc, arrived] =
        ppm_pop(r, head ? std::nullopt : std::optional<Id>(credit_id));
    release(r, rpc, unbind(r, credit_id), arrived, now, acts);
    in_flight_down(parent_of(rpc).ep, now, acts);
  } else if (fanout == Fanout::PARALLEL) {
    auto &p = parent_of(credit_id);
    p.req++;
    auto [rpc, arrived] = ppm_pop(r, credit_id);
    release(r, rpc, unbind(r, credit_id), arrived, now, acts);
    // Only the last branch frees the parent's credit.
    if (p.req == endpoints_[p.ep].cfg.downstreams.size())
      in_flight_down(p.ep, now, acts);
  } else if (fanout == Fanout::DYNAMIC) {
    const Id parent = (Id)((uint64_t)credit_id >> 32);
    auto &p = parent_of(credit_id);
    p.req++;
    if (r != p.dyn_route) {
      HeldReturn h{r, credit_id, {}};
      h.d.addr = from;
      h.d.len = (uint8_t)len;
      std::memcpy(h.d.bytes.data(), data, len);
      h.d.bytes[1] = (char)kReturn;
      held_.emplace(parent, h);
    }
    if (p.req != endpoints_[p.ep].cfg.downstreams.size())
      return;
    auto [rpc, arrived] = ppm_pop(p.dyn_route, credit_id);
    release(p.dyn_route, rpc, unbind(p.dyn_route, credit_id), arrived, now,
            acts);
    auto [first, last] = held_.equal_range(parent);
    for (auto it = first; it != last; ++it) {
      unbind(it->second.route, it->second.id);
      acts.send(it->second.d);
    }
    held_.erase(first, last);
    in_flight_down(p.ep, now, acts);
  } else {
    die(__FILE__, __LINE__, "invalid fan-out byte %d", (int)data[kFanoutByte]);
  }
}

// A sub-response: sample it and count the parent as working again.
void Core::on_sub_res_in(Id child, Route r, std::optional<int32_t> service_us,
                         Time now) {
  if (service_us)
    routes_.at(r).ds_service_time.update(*service_us, now,
                                         cfg_.metrics_sim_time);
  auto &p = parent_of(child);
  // A parallel parent counts as working again from its first sub-response.
  if (endpoints_[p.ep].cfg.fanout == Fanout::PARALLEL && ++p.res > 1)
    return;
  credits_.in_flight_up(p.ep);
}

// The parent's response left: sample it, free its credit, drop its entry.
void Core::on_full_res_out(Id parent, Ep e, std::optional<int32_t> service_us,
                           Time now, Actions &acts) {
  if (service_us)
    endpoints_.at(e).us_service_time.update(*service_us, now,
                                            cfg_.metrics_sim_time);
  in_flight_down(e, now, acts);
  parents_.erase(parent);
}

// The endpoint's own time: its upstream service time minus the downstream
// time it waits for (max for parallel, min for dynamic, sum for sequential).
float Core::local_service_time(const EndpointState &e) const {
  auto ds = [&](Route r) {
    return routes_[r].ds_service_time.value() + routes_[r].wait_to_tx.value();
  };
  float wait = 0.0F;
  switch (e.cfg.fanout) {
  case Fanout::PARALLEL:
    for (Route r : e.cfg.downstreams)
      wait = std::max(wait, ds(r));
    break;
  case Fanout::DYNAMIC:
    wait = FLT_MAX;
    for (Route r : e.cfg.downstreams)
      wait = std::min(wait, ds(r));
    break;
  case Fanout::SEQUENTIAL:
    for (Route r : e.cfg.downstreams)
      wait += ds(r);
    break;
  }
  return e.us_service_time.value() - wait;
}

// Only this endpoint's downstreams count (paper Eq. 2), not every one the pod
// calls.
float Core::theo_term(const EndpointState &e) const {
  const bool sequential = e.cfg.fanout == Fanout::SEQUENTIAL;
  float ds_term = 0.0F;
  for (Route r : e.cfg.downstreams) {
    float v = routes_[r].ds_sidecar_rtt.value();
    ds_term = sequential ? ds_term + v : std::max(ds_term, v);
  }
  return e.us_sidecar_rtt.value() + ds_term;
}

// Samples the endpoint's RTT; every 200th sample recomputes its limit.
void Core::update_limits(Ep ep_idx, int32_t rtt, Time now) {
  auto &e = endpoints_[ep_idx];
  e.us_sidecar_rtt.update(rtt, now, cfg_.metrics_sim_time);
  if (e.us_sidecar_rtt.count() % 200 != 0)
    return;

  RLP_CHECK(cfg_.cpu_count.has_value(), "cpu_count is not configured");
  const float local_rt = local_service_time(e);
  const float ratio = theo_term(e) / local_rt;
  // The cast is UB for local_rt <= 0 or a ratio past int32; x86 gave 1.
  const int32_t mult = (local_rt > 0 && ratio < (float)INT32_MAX)
                           ? std::max((int32_t)std::ceil(ratio), 1)
                           : 1;
  int32_t limit = (mult + 1) * *cfg_.cpu_count;
  if (e.cfg.fanout != Fanout::DYNAMIC)
    limit += (int32_t)e.cfg.downstreams.size();
  limit += cfg_.extra_limit;
  credits_.set_limit(ep_idx, limit);

  // Only leaves use the global limit.
  if (cfg_.routes.empty()) {
    RLP_CHECK(cfg_.over_commitment.has_value(),
              "over_commitment is not configured");
    int32_t sum = 0, max = 0;
    for (size_t i = 0; i < endpoints_.size(); i++) {
      sum += credits_.limit((Ep)i);
      max = std::max(max, credits_.limit((Ep)i));
    }
    credits_.set_global_limit(
        max + (int32_t)((float)(sum - max) * *cfg_.over_commitment));
  }

#ifdef SIDECAR_METRICS
  const int64_t ts = metric_ts(now, cfg_.metrics_sim_time);
  metrics::record(global_limit_metric_, (float)credits_.global_limit(), 0, ts);
  metrics::record(e.limit_metric, (float)credits_.limit(ep_idx), 0, ts);
  metrics::record(e.local_rt_metric, (float)(int32_t)local_rt, 0, ts);
#endif
}

///// Credit client (ingress)

// Admits the request unless the queue is at its cap (lb_mode admits all).
bool Core::on_ingress_request(Id id, Time arrived, Time now, Actions &acts) {
  RLP_CHECK(ingress_, "on_ingress_request on a mesh core");
  auto &in = *ingress_;
  if (!in.cfg.lb_mode && in.queue.size() >= in.cap)
    return false;
  in.queue.push_back({id, arrived});
  ingress_queue_changed(now);
  ingress_request_more(now, acts);
  return true;
}

// Samples the response; a flushed e2e tail moves the admission cap.
void Core::on_ingress_response(std::optional<ResponseTimes> t, Time now) {
  RLP_CHECK(ingress_, "on_ingress_response on a mesh core");
  auto &in = *ingress_;
  in.concurrency.down(now);
  if (!t)
    return;
  routes_[in.route].ds_service_time.update(t->service_us, now,
                                           cfg_.metrics_sim_time);
  in.e2e.update(t->e2e_us, now);
  if (in.e2e.consume_flush_updated())
    aimd(now);
}

// A grant releases the queue's head, whichever request it was asked for.
void Core::ingress_grant(Route r, Id credit_id, Time now, Actions &acts) {
  auto &in = *ingress_;
  RLP_CHECK(r == in.route, "ingress grant for route %s, want %s",
            routes_[r].name.c_str(), routes_[in.route].name.c_str());
  RLP_CHECK(!in.queue.empty() && in.requested > 0,
            "an ingress grant found no queued request");
  const auto head = in.queue.front();
  in.queue.pop_front();
  in.requested--;
  ingress_queue_changed(now);
  release(r, head.id, unbind(r, credit_id), head.arrived, now, acts);
  in.concurrency.up(now);
  ingress_request_more(now, acts);
}

// Asks for a credit for each queued request not yet asked for; one at a
// time unless concurrent requests are on.
void Core::ingress_request_more(Time now, Actions &acts) {
  auto &in = *ingress_;
  while (in.queue.size() > in.requested &&
         (in.cfg.concurrent_requests || in.requested == 0)) {
    const Id id = in.queue[in.requested].id;
    request_credit(in.route, bind(in.route, id), id, in.cfg.priority,
                   Fanout::SEQUENTIAL, now, acts);
    in.requested++;
  }
}

// Folds the new queue length into its mean and the QS metric.
void Core::ingress_queue_changed(Time now) {
  auto &in = *ingress_;
  in.queue_mean.update((double)in.queue.size(), now);
#ifdef SIDECAR_METRICS
  metrics::record(in.qs_metric, (float)in.queue.size(), 0,
                  metric_ts(now, cfg_.metrics_sim_time));
#endif
}

// AIMD on the e2e tail's error against the SLO: cut the cap when over it;
// when well under, grow a busy queue or shrink an idle cap toward the
// downstream concurrency.
void Core::aimd(Time now) {
  auto &in = *ingress_;
  const auto &c = in.cfg;
  const double slo = (double)c.slo_us;
  const double err = (in.e2e.value() - slo) / slo;
  if (err > c.aimd_err_d) {
    in.cap = (size_t)std::ceil((float)in.cap / c.aimd_adj_d);
  } else if (err < c.aimd_err_i) {
    const double queue_mean = in.queue_mean.value(now);
    const double concurrency = in.concurrency.value(now);
    if (queue_mean >= (float)in.cap * kAimdQueueTh) {
      in.cap += (size_t)std::ceil((-err) * c.aimd_adj_i);
    } else if ((float)in.cap > c.safe_multiply * concurrency) {
      const double lowered = std::ceil((double)in.cap / (double)c.aimd_adj_d);
      in.cap =
          (size_t)std::max((double)(c.safe_multiply * concurrency), lowered);
    }
  }
  in.cap = std::max((size_t)1, in.cap);
#ifdef SIDECAR_METRICS
  const int64_t ts = metric_ts(now, cfg_.metrics_sim_time);
  metrics::record(in.cap_metric, (float)in.cap, 0, ts);
  metrics::record(in.err_metric, (float)err, 0, ts);
#endif
}

} // namespace rlp
