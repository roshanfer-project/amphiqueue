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

// v2's credit header (benchmarks/sidecar/docs/udp_rlp_internals.md).
constexpr size_t kHeader = 27;
constexpr uint8_t kCredit = 0x01; // byte 1: Credit Request or Grant
constexpr uint8_t kReturn = 0x02; // byte 1: Credit Return
constexpr uint8_t kGrant = 0x01;  // byte 2: 0x00 request, 0x01 grant
constexpr size_t kPriorityByte = 13;
constexpr size_t kTimeField = 23; // int32: sender's RTT, then queueing time

int32_t read_i32(const char *p) {
  return (int32_t)((uint32_t)(unsigned char)p[0] << 24 |
                   (uint32_t)(unsigned char)p[1] << 16 |
                   (uint32_t)(unsigned char)p[2] << 8 |
                   (uint32_t)(unsigned char)p[3]);
}

void write_i32(char *p, int32_t v) {
  p[0] = (char)((unsigned char)(v >> 24));
  p[1] = (char)((unsigned char)(v >> 16));
  p[2] = (char)((unsigned char)(v >> 8));
  p[3] = (char)((unsigned char)(v & 0xFF));
}

} // namespace

///// CreditQueue

CreditQueue::CreditQueue(size_t endpoints, int32_t initial_limit,
                         int32_t global_limit)
    : in_flight_(endpoints, 0), limit_(endpoints, initial_limit),
      global_limit_(global_limit) {
  for (auto &level : levels_)
    level.queues.resize(endpoints);
}

void CreditQueue::push(Datagram grant, Time enqueued, Ep ep, size_t priority) {
  RLP_CHECK(priority < kPriorities, "priority %zu out of range", priority);
  auto &level = levels_[priority];
  level.queues.at(ep).push_back(Pending{grant, enqueued});
  level.size++;
  size_++;
}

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

void CreditQueue::in_flight_up(Ep ep) {
  in_flight_.at(ep)++;
  total_in_flight_++;
}

void CreditQueue::in_flight_down(Ep ep) {
  in_flight_.at(ep)--;
  total_in_flight_--;
}

///// Core

static int32_t initial_limit(const CoreConfig &cfg) {
  return cfg.cpu_count.value_or(-1) * 2 + cfg.extra_limit;
}

static int32_t initial_global_limit(const CoreConfig &cfg) {
  if (!cfg.routes.empty())
    return INT_MAX; // intermediate services use per-endpoint limits only
  const int32_t max_limit = initial_limit(cfg);
  const int32_t sum_limit = max_limit * (int32_t)cfg.endpoints.size();
  return max_limit + (int32_t)((float)(sum_limit - max_limit) *
                               cfg.over_commitment.value_or(-1));
}

Core::Core(CoreConfig cfg)
    : cfg_(std::move(cfg)), credits_(cfg_.endpoints.size(), initial_limit(cfg_),
                                     initial_global_limit(cfg_)) {
  for (size_t i = 0; i < cfg_.routes.size(); i++) {
    const auto &name = cfg_.routes[i].name;
    RLP_CHECK(route_index_.emplace(name, (Route)i).second,
              "duplicate route %s", name.c_str());
    RouteState r;
    r.name = name;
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
}

Ep Core::ep(std::string_view name) const {
  auto it = ep_index_.find(name);
  RLP_CHECK(it != ep_index_.end(), "unknown endpoint '%.*s'", (int)name.size(),
            name.data());
  return it->second;
}

Route Core::route(std::string_view name) const {
  auto it = route_index_.find(name);
  RLP_CHECK(it != route_index_.end(), "unknown route '%.*s'", (int)name.size(),
            name.data());
  return it->second;
}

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
  } else if (type == kCredit && flag != kGrant) {
    RLP_CHECK(flag == 0x00, "unknown Credit Request flag %u", (unsigned)flag);
    RLP_CHECK(len <= Datagram{}.bytes.size(), "Credit Request too long: %zu",
              len);
    on_credit_request(data, len, service, from, now, acts);
  } else {
    die(__FILE__, __LINE__, "unexpected RLP datagram: type %u flag %u",
        (unsigned)type, (unsigned)flag);
  }
}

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
  acts.send.push_back(grant);
}

void Core::on_full_res_out(Ep e, Time now, Actions &acts) {
  in_flight_down(e, now, acts);
}

void Core::in_flight_up(Ep e) { credits_.in_flight_up(e); }

void Core::in_flight_down(Ep e, Time now, Actions &acts) {
  credits_.in_flight_down(e);
  send_grant(now, acts);
}

void Core::sample_us_service_time(Ep e, int32_t us, Time now) {
  endpoints_.at(e).us_service_time.update(us, now, cfg_.metrics_sim_time);
}

void Core::sample_ds_service_time(Route r, int32_t us, Time now) {
  routes_.at(r).ds_service_time.update(us, now, cfg_.metrics_sim_time);
}

void Core::sample_wait_to_tx(Route r, int32_t us, Time now) {
  routes_.at(r).wait_to_tx.update(us, now, cfg_.metrics_sim_time);
}

void Core::sample_ds_rtt(Route r, int32_t us, Time now) {
  auto &route = routes_.at(r);
  route.last_rtt_us = us;
  route.ds_sidecar_rtt.update(us, now, cfg_.metrics_sim_time);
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

} // namespace rlp
