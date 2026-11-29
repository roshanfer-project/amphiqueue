// RLP-core's credit server, mesh client and ingress client, driven with
// synthetic time. Built with SIDECAR_METRICS so metric timestamps can be
// checked.
#include "rlp_core.h"

#include <arpa/inet.h>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <new>
#include <gtest/gtest.h>
#include <string>
#include <sys/prctl.h>
#include <vector>

// Counts heap allocations, for the steady-state test.
static std::atomic<long> g_allocs{0};
void *operator new(size_t n) {
  g_allocs++;
  if (void *p = std::malloc(n ? n : 1))
    return p;
  throw std::bad_alloc();
}
void *operator new[](size_t n) { return operator new(n); }
void *operator new(size_t n, std::align_val_t a) {
  g_allocs++;
  const size_t al = (size_t)a;
  if (void *p = std::aligned_alloc(al, (n + al - 1) / al * al))
    return p;
  throw std::bad_alloc();
}
void *operator new[](size_t n, std::align_val_t a) { return operator new(n, a); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, size_t) noexcept { std::free(p); }
void operator delete[](void *p, size_t) noexcept { std::free(p); }
void operator delete(void *p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void *p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void *p, size_t, std::align_val_t) noexcept {
  std::free(p);
}
void operator delete[](void *p, size_t, std::align_val_t) noexcept {
  std::free(p);
}

namespace rlp {
// Seeds route r's downstream estimators, which only grants and
// sub-responses feed otherwise.
struct CoreTestPeer {
  static void ds(Core &c, Route r, int32_t service_us, int32_t wait_us,
                 int32_t rtt_us, Time now) {
    auto &route = c.routes_.at(r);
    route.ds_service_time.update(service_us, now, c.cfg_.metrics_sim_time);
    route.wait_to_tx.update(wait_us, now, c.cfg_.metrics_sim_time);
    c.sample_ds_rtt(r, rtt_us, now);
  }
};
} // namespace rlp

namespace {

using rlp::Actions;
using rlp::CoreTestPeer;
using rlp::Core;
using rlp::CoreConfig;
using rlp::Fanout;
using rlp::Id;
using rlp::LateBinding;
using rlp::NewRpc;
using rlp::Time;
using std::chrono::microseconds;
using std::chrono::milliseconds;
using std::chrono::seconds;

const Time kT0 = Time{} + seconds(1000);

void put_be(std::string &b, size_t at, uint64_t v, int bytes) {
  for (int i = 0; i < bytes; i++)
    b[at + (size_t)i] = (char)(unsigned char)(v >> (8 * (bytes - 1 - i)));
}

uint64_t get_be(const char *p, int bytes) {
  uint64_t v = 0;
  for (int i = 0; i < bytes; i++)
    v = v << 8 | (unsigned char)p[i];
  return v;
}

// A Credit Request laid out byte by byte as v2 encodes it.
std::string request(std::string_view service, int64_t id, int priority,
                    int32_t rtt, int64_t ts_us = 0x1122334455667788) {
  std::string b(27 + service.size(), '\0');
  b[0] = (char)b.size();
  b[1] = 0x01; // credit request
  b[2] = 0x00; // request, not grant
  b[3] = 1;    // credits requested
  put_be(b, 5, (uint64_t)id, 8);
  b[13] = (char)priority;
  b[14] = (char)Fanout::SEQUENTIAL;
  put_be(b, 15, (uint64_t)ts_us, 8);
  put_be(b, 23, (uint32_t)rtt, 4);
  std::memcpy(b.data() + 27, service.data(), service.size());
  return b;
}

std::string credit_return(std::string_view service) {
  std::string b = request(service, 7, 0, 0);
  b[1] = 0x02;
  return b;
}

sockaddr_in addr(uint16_t port) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = htonl(0x0a000001);
  return a;
}

std::string_view service_of(const rlp::Datagram &d) {
  return {d.bytes.data() + 27, (size_t)d.len - 27};
}

int priority_of(const rlp::Datagram &d) { return d.bytes[13]; }

struct Harness {
  Core core;
  Actions acts;
  explicit Harness(CoreConfig cfg) : core(std::move(cfg)) {}

  // Feeds one datagram; returns the grants it sent.
  std::vector<rlp::Datagram> feed(const std::string &b, Time now = kT0,
                                  uint16_t port = 9000) {
    acts.clear();
    core.on_datagram(b.data(), b.size(), addr(port), now, acts);
    return sent();
  }
  // One response leaves endpoint e (no parent); returns the grants it sent.
  std::vector<rlp::Datagram> down(rlp::Ep e, Time now = kT0,
                                  int32_t service_us = 0) {
    acts.clear();
    core.on_full_res_out(-1, e, service_us, now, acts);
    return sent();
  }
  std::vector<rlp::Datagram> sent() const {
    return {acts.sent().begin(), acts.sent().end()};
  }
};

// Leaf with endpoints a and b: limit 2 each, global 2 + (4 - 2) * 0.5 = 3.
CoreConfig leaf_ab() {
  CoreConfig c;
  c.endpoints = {{"a", Fanout::SEQUENTIAL, {}}, {"b", Fanout::SEQUENTIAL, {}}};
  c.cpu_count = 1;
  c.extra_limit = 0;
  c.over_commitment = 0.5F;
  return c;
}

class RlpCore : public ::testing::Test {
protected:
  void SetUp() override { metrics::init("rlp_core_test", 1 << 16, false); }
};

TEST_F(RlpCore, GrantIsTheRequestWithGrantFlagAndQueueTime) {
  Harness h(leaf_ab());
  EXPECT_EQ(h.core.credit_queue().limit(h.core.ep("a")), 2);
  EXPECT_EQ(h.core.credit_queue().global_limit(), 3);

  const std::string req = request("a", 0x0102030405060708, 1, 500);
  auto sent = h.feed(req, kT0, 9001);
  ASSERT_EQ(sent.size(), 1u);
  std::string want = req;
  want[2] = 0x01;                    // grant
  want[4] = 1;                       // credits granted
  put_be(want, 23, 0, 4);            // no time in the queue
  EXPECT_EQ(std::string(sent[0].bytes.data(), sent[0].len), want);
  EXPECT_EQ(sent[0].addr.sin_port, htons(9001));
  EXPECT_EQ(sent[0].addr.sin_addr.s_addr, htonl(0x0a000001));

  // Fill a's limit; the third grant waits 250 us and carries that time.
  ASSERT_EQ(h.feed(request("a", 2, 1, 500)).size(), 1u);
  ASSERT_TRUE(h.feed(request("a", 3, 1, 500)).empty());
  sent = h.down(h.core.ep("a"), kT0 + microseconds(250));
  ASSERT_EQ(sent.size(), 1u);
  EXPECT_EQ(get_be(sent[0].bytes.data() + 23, 4), 250u);
  EXPECT_EQ(get_be(sent[0].bytes.data() + 5, 8), 3u);
}

TEST_F(RlpCore, EndpointAndGlobalLimitsHoldGrants) {
  Harness h(leaf_ab());
  const rlp::Ep a = h.core.ep("a"), b = h.core.ep("b");
  EXPECT_EQ(h.feed(request("a", 1, 0, 1)).size(), 1u);
  EXPECT_EQ(h.feed(request("a", 2, 0, 1)).size(), 1u);
  EXPECT_TRUE(h.feed(request("a", 3, 0, 1)).empty()) << "a at its limit";
  EXPECT_EQ(h.feed(request("b", 4, 0, 1)).size(), 1u);
  EXPECT_TRUE(h.feed(request("b", 5, 0, 1)).empty()) << "pod at global 3";
  EXPECT_EQ(h.core.credit_queue().size(), 2u);

  // A credit return for b frees the pod: b's own request goes out, since a
  // is still at its limit.
  auto sent = h.feed(credit_return("b"));
  ASSERT_EQ(sent.size(), 1u);
  EXPECT_EQ(service_of(sent[0]), "b");
  // The response to an upstream frees a.
  sent = h.down(a);
  ASSERT_EQ(sent.size(), 1u);
  EXPECT_EQ(service_of(sent[0]), "a");
  EXPECT_EQ(h.core.credit_queue().size(), 0u);
  EXPECT_EQ(h.core.credit_queue().in_flight(a), 2);
  EXPECT_EQ(h.core.credit_queue().in_flight(b), 1);
}

TEST_F(RlpCore, PrioritiesServedSixteenFourOne) {
  CoreConfig c;
  c.endpoints = {{"a", Fanout::SEQUENTIAL, {0}}};
  c.routes = {{"down", {}}}; // not a leaf: no global limit
  c.cpu_count = 1;       // limit 2
  Harness h(std::move(c));
  // Two priority-2 grants take the limit and leave the scan at priority 0.
  ASSERT_EQ(h.feed(request("a", 1, 2, 1)).size(), 1u);
  ASSERT_EQ(h.feed(request("a", 2, 2, 1)).size(), 1u);
  for (int p = 0; p < 3; p++)
    for (int i = 0; i < 20; i++)
      ASSERT_TRUE(h.feed(request("a", 100 * p + i, p, 1)).empty());

  std::vector<int> got;
  for (int i = 0; i < 25; i++) {
    auto sent = h.down(0);
    ASSERT_EQ(sent.size(), 1u);
    got.push_back(priority_of(sent[0]));
  }
  std::vector<int> want(16, 0);
  want.insert(want.end(), 4, 1);
  want.push_back(2);
  want.insert(want.end(), 4, 0); // priority 0 runs dry after 20
  EXPECT_EQ(got, want);
}

// Feeds constant samples: after 2000, an alpha-0.01 EMA sits at the value.
// r1: ds 50 + wait 450 = 500, rtt 2050. r2: ds 500 + wait 300 = 800, rtt
// 1900. Chosen so that swapping any fan-out rule (max, min, sum, or dropping
// wait-to-tx) changes the resulting limit.
void settle(Harness &h, rlp::Ep e, int32_t us_rt) {
  for (int i = 0; i < 2000; i++) {
    h.down(e, kT0, us_rt);
    CoreTestPeer::ds(h.core, 0, 50, 450, 2050, kT0);
    CoreTestPeer::ds(h.core, 1, 500, 300, 1900, kT0);
  }
}

void requests(Harness &h, std::string_view service, int n, int32_t rtt,
              Time now = kT0) {
  for (int i = 0; i < n; i++)
    h.feed(request(service, i, 0, rtt), now);
}

TEST_F(RlpCore, UpdateLimitsPerFanout) {
  // us_rt 1500, us_rtt 600, cpu 2, extra 1; downstreams as in settle().
  CoreConfig c;
  c.routes = {{"r1", {}}, {"r2", {}}};
  c.endpoints = {{"s", Fanout::SEQUENTIAL, {0, 1}},
                 {"p", Fanout::PARALLEL, {0, 1}},
                 {"d", Fanout::DYNAMIC, {0, 1}}};
  c.cpu_count = 2;
  c.extra_limit = 1;
  Harness h(std::move(c));
  for (rlp::Ep e = 0; e < 3; e++)
    settle(h, e, 1500);
  for (auto name : {"s", "p", "d"})
    requests(h, name, 2000, 600);
  // s: local 1500 - (500 + 800), theo 600 + (2050 + 1900): ceil(22.75) = 23
  //    -> 24 * 2 + 2 downstreams + 1
  EXPECT_EQ(h.core.credit_queue().limit(h.core.ep("s")), 51);
  // p: local 1500 - max = 700, theo 600 + max = 2650: ceil(3.79) = 4
  //    -> 5 * 2 + 2 + 1
  EXPECT_EQ(h.core.credit_queue().limit(h.core.ep("p")), 13);
  // d: local 1500 - min = 1000, theo 2650: ceil(2.65) = 3 -> 4 * 2 + 0 + 1
  EXPECT_EQ(h.core.credit_queue().limit(h.core.ep("d")), 9);
  EXPECT_EQ(h.core.credit_queue().global_limit(), INT32_MAX);
}

TEST_F(RlpCore, UpdateLimitsLeafGlobal) {
  CoreConfig c;
  c.endpoints = {{"x", Fanout::SEQUENTIAL, {}}, {"y", Fanout::SEQUENTIAL, {}}};
  c.cpu_count = 2;
  c.extra_limit = 1;
  c.over_commitment = 0.5F;
  Harness h(std::move(c));
  EXPECT_EQ(h.core.credit_queue().global_limit(), 5 + (10 - 5) / 2);
  const rlp::Ep x = h.core.ep("x"), y = h.core.ep("y");
  for (int i = 0; i < 2000; i++) {
    h.down(x, kT0, 1000);
    h.down(y, kT0, 110);
  }
  requests(h, "x", 2000, 400); // ceil(0.4) = 1 -> 2 * 2 + 1 = 5
  requests(h, "y", 2000, 400); // ceil(3.6) = 4 -> 5 * 2 + 1 = 11
  EXPECT_EQ(h.core.credit_queue().limit(x), 5);
  EXPECT_EQ(h.core.credit_queue().limit(y), 11);
  EXPECT_EQ(h.core.credit_queue().global_limit(), 11 + (int)((16 - 11) * 0.5F));
}

TEST_F(RlpCore, LimitsChangeOnlyEvery200thRequest) {
  CoreConfig c = leaf_ab();
  c.cpu_count = 2; // initial limit 4
  Harness h(std::move(c));
  for (int i = 0; i < 2000; i++)
    h.down(0, kT0, 100);
  requests(h, "a", 199, 400);
  EXPECT_EQ(h.core.credit_queue().limit(0), 4);
  // us_rtt after 200 samples: 400 * (1 - 0.99^200) = 346; ceil(3.46) = 4
  // -> 5 * 2
  requests(h, "a", 1, 400);
  EXPECT_EQ(h.core.credit_queue().limit(0), 10);
  requests(h, "a", 199, 4000); // a much larger RTT changes nothing until 400
  EXPECT_EQ(h.core.credit_queue().limit(0), 10);
  requests(h, "a", 1, 4000);
  EXPECT_GT(h.core.credit_queue().limit(0), 10);
}

TEST_F(RlpCore, MetricsStampSimulatedTime) {
  for (bool sim : {true, false}) {
    metrics::init("rlp_core_test", 1 << 16, false);
    CoreConfig c = leaf_ab();
    c.metrics_sim_time = sim;
    Harness h(std::move(c));
    const Time t = kT0 + seconds(5);
    requests(h, "a", 200, 400, t);
    const uint16_t id = metrics::id("LIMIT GLOBAL T:T");
    std::vector<int64_t> ts;
    for (size_t i = 0; i < metrics::sink.size; i++)
      if (metrics::sink.data[i].id == id)
        ts.push_back(metrics::sink.data[i].ts_us);
    ASSERT_EQ(ts.size(), 1u) << "sim " << sim;
    if (sim)
      EXPECT_EQ(ts[0], rlp::to_us(t));
    else
      EXPECT_NEAR((double)ts[0], (double)metrics::now_us(), 1e6);
  }
}

TEST_F(RlpCore, RoundRobinResumesAfterLastGrant) {
  Harness h(leaf_ab()); // a, b limit 2; global 3
  const rlp::Ep a = h.core.ep("a"), b = h.core.ep("b");
  ASSERT_EQ(h.feed(request("b", 1, 0, 1)).size(), 1u);
  ASSERT_EQ(h.feed(request("b", 2, 0, 1)).size(), 1u);
  ASSERT_EQ(h.feed(request("a", 3, 0, 1)).size(), 1u); // pod full; scan at b
  ASSERT_TRUE(h.feed(request("a", 4, 0, 1)).empty());
  ASSERT_TRUE(h.feed(request("b", 5, 0, 1)).empty());
  // Both are eligible now; the scan resumes after a's grant, at b.
  auto sent = h.down(b);
  ASSERT_EQ(sent.size(), 1u);
  EXPECT_EQ(get_be(sent[0].bytes.data() + 5, 8), 5u);
  // b is empty, so the next slot goes to a.
  sent = h.down(b);
  ASSERT_EQ(sent.size(), 1u);
  EXPECT_EQ(get_be(sent[0].bytes.data() + 5, 8), 4u);
  // a is at its limit and b is empty: nothing to send.
  EXPECT_TRUE(h.down(b).empty());
  EXPECT_EQ(h.core.credit_queue().in_flight(a), 2);
}

TEST_F(RlpCore, LowerPriorityServedWhenHigherIsBlocked) {
  Harness h(leaf_ab());
  ASSERT_EQ(h.feed(request("a", 1, 0, 1)).size(), 1u);
  ASSERT_EQ(h.feed(request("a", 2, 0, 1)).size(), 1u);
  ASSERT_TRUE(h.feed(request("a", 3, 0, 1)).empty()); // a at its limit
  auto sent = h.feed(request("b", 4, 2, 1));
  ASSERT_EQ(sent.size(), 1u) << "b's priority-2 grant passes a's blocked one";
  EXPECT_EQ(priority_of(sent[0]), 2);
}

// Every value recorded under `name`.
std::vector<float> recorded(const std::string &name) {
  const uint16_t id = metrics::id(name);
  std::vector<float> v;
  for (size_t i = 0; i < metrics::sink.size; i++)
    if (metrics::sink.data[i].id == id)
      v.push_back(metrics::sink.data[i].value);
  return v;
}

TEST_F(RlpCore, MetricNamesAndEmaEvery1000th) {
  CoreConfig c;
  c.routes = {{"r", {}}};
  c.endpoints = {{"a", Fanout::SEQUENTIAL, {0}}};
  c.cpu_count = 1;
  Harness h(std::move(c));
  for (int i = 0; i < 999; i++) {
    h.down(0, kT0, 1000);
    CoreTestPeer::ds(h.core, 0, 100, 10, 50, kT0);
  }
  EXPECT_TRUE(recorded("EMA US-RT-a T:T").empty());
  h.down(0, kT0, 1000);
  CoreTestPeer::ds(h.core, 0, 100, 10, 50, kT0);
  EXPECT_EQ(recorded("EMA US-RT-a T:T").size(), 1u);
  EXPECT_EQ(recorded("EMA DS-RT-r T:T").size(), 1u);
  EXPECT_EQ(recorded("EMA DS-WAIT-TO-CREDIT-r T:T").size(), 1u);
  EXPECT_EQ(recorded("EMA DS-RTT-r T:T").size(), 1u);

  requests(h, "a", 200, 100);
  EXPECT_EQ(recorded("EMA US-RTT-a T:T").size(), 0u);
  ASSERT_EQ(recorded("LIMIT LOCAL-a T:T").size(), 1u);
  EXPECT_EQ(recorded("LIMIT LOCAL-a T:T")[0],
            (float)h.core.credit_queue().limit(0));
  EXPECT_EQ(recorded("Measured Local-RT-a T:T").size(), 1u);
  EXPECT_EQ(recorded("LIMIT GLOBAL T:T").size(), 1u);
}

///// Mesh client

// Routes r1 (replicas on ports 7001, 7002) and r2 (7003); limit 2 each.
CoreConfig mesh(LateBinding lb = LateBinding::OFF, uint64_t seed = 1) {
  CoreConfig c;
  c.routes = {{"r1", {addr(7001), addr(7002)}}, {"r2", {addr(7003)}}};
  c.endpoints = {{"s", Fanout::SEQUENTIAL, {0}},
                 {"p", Fanout::PARALLEL, {0, 1}},
                 {"d", Fanout::DYNAMIC, {0, 1}},
                 {"s2", Fanout::SEQUENTIAL, {1}}};
  c.cpu_count = 1;
  c.late_binding = lb;
  c.seed = seed;
  return c;
}

Id child(Id parent, int n) { return (Id)((uint64_t)parent << 32 | (uint32_t)n); }

NewRpc new_rpc(Id id, rlp::Ep parent, rlp::Route route, int64_t deadline = 0,
               Time arrived = kT0, uint8_t priority = 0) {
  return NewRpc{id, parent, route, priority, deadline, arrived};
}

// The grant a credit server sends back for request d, after no queueing.
std::string grant_of(const rlp::Datagram &d) {
  std::string b(d.bytes.data(), d.len);
  b[2] = 0x01;
  b[4] = 1;
  put_be(b, 23, 0, 4);
  return b;
}

uint16_t port_of(const rlp::Datagram &d) { return ntohs(d.addr.sin_port); }

struct Mesh : Harness {
  using Harness::Harness;
  std::vector<rlp::Datagram> rpc(const NewRpc &r, Time now = kT0) {
    acts.clear();
    core.on_new_rpc(r, now, acts);
    return sent();
  }
  // The grant for request d, from the replica it went to.
  std::vector<rlp::Datagram> grant(const rlp::Datagram &d,
                                   Time now = kT0 + microseconds(100)) {
    return feed(grant_of(d), now, port_of(d));
  }
  // An upstream Credit Request for endpoint `name`: one in flight.
  void upstream(std::string_view name) {
    ASSERT_EQ(feed(request(name, 99, 0, 1)).size(), 1u);
  }
};

TEST_F(RlpCore, SequentialRequestGrantRelease) {
  Mesh h(mesh());
  const rlp::Ep s = h.core.ep("s");
  h.upstream("s");
  const Id id = child(1, 1);
  auto reqs = h.rpc(new_rpc(id, s, 0, 0, kT0, 2), kT0 + microseconds(5));
  ASSERT_EQ(reqs.size(), 1u);
  const auto &r = reqs[0];
  EXPECT_EQ(service_of(r), "r1");
  EXPECT_EQ(r.bytes[1], 0x01);
  EXPECT_EQ(r.bytes[2], 0x00);
  EXPECT_EQ(r.bytes[3], 1);
  EXPECT_EQ(get_be(r.bytes.data() + 5, 8), (uint64_t)id);
  EXPECT_EQ(priority_of(r), 2);
  EXPECT_EQ(r.bytes[14], (char)Fanout::SEQUENTIAL);
  EXPECT_EQ(get_be(r.bytes.data() + 15, 8),
            (uint64_t)rlp::to_us(kT0 + microseconds(5)));
  const rlp::Replica rep = port_of(r) == 7001 ? 0 : 1;
  EXPECT_EQ(h.core.waiting(0, rep), 1);
  EXPECT_EQ(h.core.queued(0), 1u);

  EXPECT_TRUE(h.grant(r).empty());
  ASSERT_TRUE(h.acts.release.has_value());
  EXPECT_EQ(h.acts.release->id, id);
  EXPECT_EQ(h.acts.release->route, 0);
  EXPECT_EQ(h.acts.release->replica, rep);
  EXPECT_EQ(h.core.waiting(0, rep), 0);
  EXPECT_EQ(h.core.queued(0), 0u);
  EXPECT_EQ(h.core.credit_queue().in_flight(s), 0) << "waiting on its child";

  h.core.on_sub_res_in(id, 0, std::nullopt, kT0); // an error: no sample
  EXPECT_EQ(h.core.credit_queue().in_flight(s), 1);
  EXPECT_EQ(h.core.fanouts(), 1u);
  h.acts.clear();
  h.core.on_full_res_out(1, s, 100, kT0, h.acts);
  EXPECT_EQ(h.core.credit_queue().in_flight(s), 0);
  EXPECT_EQ(h.core.fanouts(), 0u);
}

TEST_F(RlpCore, ParallelReleasesEachBranchAndFreesOnLast) {
  Mesh h(mesh());
  const rlp::Ep p = h.core.ep("p");
  h.upstream("p");
  const Id a = child(2, 1), b = child(2, 2);
  auto ra = h.rpc(new_rpc(a, p, 0));
  auto rb = h.rpc(new_rpc(b, p, 1));
  ASSERT_EQ(ra.size(), 1u);
  ASSERT_EQ(rb.size(), 1u);
  EXPECT_EQ(ra[0].bytes[14], (char)Fanout::PARALLEL);

  h.grant(ra[0]);
  ASSERT_TRUE(h.acts.release.has_value());
  EXPECT_EQ(h.acts.release->id, a);
  EXPECT_EQ(h.core.credit_queue().in_flight(p), 1) << "one branch left";
  h.grant(rb[0]);
  ASSERT_TRUE(h.acts.release.has_value());
  EXPECT_EQ(h.acts.release->id, b);
  EXPECT_EQ(h.acts.release->route, 1);
  EXPECT_EQ(h.core.credit_queue().in_flight(p), 0);

  h.core.on_sub_res_in(a, 0, 50, kT0);
  EXPECT_EQ(h.core.credit_queue().in_flight(p), 1);
  h.core.on_sub_res_in(b, 1, 50, kT0);
  EXPECT_EQ(h.core.credit_queue().in_flight(p), 1) << "only the first counts";
  h.acts.clear();
  h.core.on_full_res_out(2, p, 100, kT0, h.acts);
  EXPECT_EQ(h.core.credit_queue().in_flight(p), 0);
  EXPECT_EQ(h.core.fanouts(), 0u);
}

TEST_F(RlpCore, DynamicWaitsForEveryGrantThenReturnsTheRest) {
  Mesh h(mesh());
  const rlp::Ep d = h.core.ep("d");
  h.upstream("d");
  const Id id = child(3, 1);
  auto reqs = h.rpc(new_rpc(id, d, 1)); // the RPC goes to r2
  ASSERT_EQ(reqs.size(), 2u);
  EXPECT_EQ(service_of(reqs[0]), "r1");
  EXPECT_EQ(service_of(reqs[1]), "r2");
  EXPECT_EQ(reqs[0].bytes[14], (char)Fanout::DYNAMIC);
  EXPECT_EQ(get_be(reqs[0].bytes.data() + 5, 8), (uint64_t)id);
  EXPECT_EQ(h.core.queued(0), 0u);
  EXPECT_EQ(h.core.queued(1), 1u);

  EXPECT_TRUE(h.grant(reqs[0]).empty());
  EXPECT_FALSE(h.acts.release.has_value()) << "r2's grant is still out";
  EXPECT_EQ(h.core.credit_queue().in_flight(d), 1);

  auto sent = h.grant(reqs[1]);
  ASSERT_TRUE(h.acts.release.has_value());
  EXPECT_EQ(h.acts.release->id, id);
  EXPECT_EQ(h.acts.release->route, 1);
  ASSERT_EQ(sent.size(), 1u);
  std::string want = grant_of(reqs[0]);
  want[1] = 0x02; // the r1 grant, returned
  EXPECT_EQ(std::string(sent[0].bytes.data(), sent[0].len), want);
  EXPECT_EQ(port_of(sent[0]), port_of(reqs[0]));
  EXPECT_EQ(h.core.waiting(0, 0) + h.core.waiting(0, 1), 0);
  EXPECT_EQ(h.core.waiting(1, 0), 0);
  EXPECT_EQ(h.core.credit_queue().in_flight(d), 0);
}

TEST_F(RlpCore, LateBindingPicksByArrivalOrDeadline) {
  // A arrives first with the later deadline; the grant is for B's id.
  for (auto [lb, want_a] : {std::pair{LateBinding::FCFS, true},
                            std::pair{LateBinding::EDF, false},
                            std::pair{LateBinding::OFF, false}}) {
    CoreConfig c = mesh(lb);
    c.endpoints = {{"s2", Fanout::SEQUENTIAL, {1}}}; // r2 for sequential only
    Mesh h(c);
    const rlp::Ep s2 = h.core.ep("s2");
    const Id a = child(4, 1), b = child(5, 1);
    h.rpc(new_rpc(a, s2, 1, 200, kT0));
    auto rb = h.rpc(new_rpc(b, s2, 1, 100, kT0 + microseconds(10)));
    h.grant(rb[0]);
    ASSERT_TRUE(h.acts.release.has_value());
    EXPECT_EQ(h.acts.release->id, want_a ? a : b) << (int)lb;
    EXPECT_EQ(h.core.queued(1), 1u);
  }
}

// The replicas each route picks for 20 RPCs whose credits come back at once.
std::vector<rlp::Replica> picks(uint64_t seed) {
  Mesh h(mesh(LateBinding::OFF, seed));
  std::vector<rlp::Replica> got;
  for (int i = 1; i <= 20; i++) {
    auto r = h.rpc(new_rpc(child(i, 1), h.core.ep("s"), 0));
    got.push_back(port_of(r[0]) == 7001 ? 0 : 1);
    h.grant(r[0]);
  }
  return got;
}

TEST_F(RlpCore, LeastWaitingPickWithSeededTies) {
  Mesh h(mesh());
  const rlp::Ep s = h.core.ep("s");
  auto first = h.rpc(new_rpc(child(1, 1), s, 0));
  auto second = h.rpc(new_rpc(child(2, 1), s, 0));
  EXPECT_NE(port_of(first[0]), port_of(second[0]))
      << "the second RPC goes to the idle replica";
  EXPECT_EQ(h.core.waiting(0, 0), 1);
  EXPECT_EQ(h.core.waiting(0, 1), 1);

  EXPECT_EQ(picks(7), picks(7));
  auto p = picks(7);
  EXPECT_NE(std::count(p.begin(), p.end(), 0), 0) << "ties reach replica 0";
  EXPECT_NE(std::count(p.begin(), p.end(), 1), 0) << "ties reach replica 1";
}

TEST_F(RlpCore, SteadyStateDoesNotAllocate) {
  Core core(mesh());
  Actions acts;
  const rlp::Ep s = core.ep("s"), p = core.ep("p"), d = core.ep("d");
  const std::string up_s = request("s", 1, 0, 100), ret_s = credit_return("s");
  const std::string up_p = request("p", 1, 0, 100), up_d = request("d", 1, 0, 100);
  const sockaddr_in from = addr(9000);
  char g[255];
  auto grant = [&](const rlp::Datagram &req, Time now) {
    std::memcpy(g, req.bytes.data(), req.len);
    g[2] = 0x01;
    g[4] = 1;
    std::memset(g + 23, 0, 4);
    acts.clear();
    core.on_datagram(g, req.len, req.addr, now, acts);
  };
  // Credits a request emitted in acts; copied since grant() clears acts.
  std::array<rlp::Datagram, 2> reqs;
  auto cycle = [&](int i) {
    const Time now = kT0 + microseconds(1000 * i);
    const Time later = now + microseconds(100);
    // Server side: three requests for s (one waits in the queue), two
    // returns; the third credit is the sequential parent's below. One
    // request each for p and d, freed by their parents.
    for (int k = 0; k < 3; k++) {
      acts.clear();
      core.on_datagram(up_s.data(), up_s.size(), from, now, acts);
    }
    for (int k = 0; k < 2; k++) {
      acts.clear();
      core.on_datagram(ret_s.data(), ret_s.size(), from, now, acts);
    }
    for (const auto *up : {&up_p, &up_d}) {
      acts.clear();
      core.on_datagram(up->data(), up->size(), from, now, acts);
    }
    // Client side: one sequential, one parallel, one dynamic parent.
    const Id ps = 3 * i + 1, pp = 3 * i + 2, pd = 3 * i + 3;
    acts.clear();
    core.on_new_rpc(new_rpc(child(ps, 1), s, 0, 0, now), now, acts);
    reqs[0] = acts.sent()[0];
    grant(reqs[0], later);
    core.on_sub_res_in(child(ps, 1), 0, 50, later);
    acts.clear();
    core.on_full_res_out(ps, s, 100, later, acts);

    for (int k = 0; k < 2; k++) {
      acts.clear();
      core.on_new_rpc(new_rpc(child(pp, k), p, (rlp::Route)k, 0, now), now,
                      acts);
      reqs[(size_t)k] = acts.sent()[0];
    }
    for (int k = 0; k < 2; k++) {
      grant(reqs[(size_t)k], later);
      core.on_sub_res_in(child(pp, k), (rlp::Route)k, 50, later);
    }
    acts.clear();
    core.on_full_res_out(pp, p, 100, later, acts);

    acts.clear();
    core.on_new_rpc(new_rpc(child(pd, 1), d, 1, 0, now), now, acts);
    reqs[0] = acts.sent()[0];
    reqs[1] = acts.sent()[1];
    grant(reqs[0], later);
    grant(reqs[1], later);
    core.on_sub_res_in(child(pd, 1), 1, 50, later);
    acts.clear();
    core.on_full_res_out(pd, d, 100, later, acts);
  };
  for (int i = 1; i <= 100; i++)
    cycle(i);
  ASSERT_EQ(core.fanouts(), 0u);
  const long before = g_allocs.load();
  for (int i = 101; i <= 1100; i++)
    cycle(i);
  EXPECT_EQ(g_allocs.load() - before, 0);
  EXPECT_EQ(core.fanouts(), 0u);
  EXPECT_EQ(core.queued(0) + core.queued(1), 0u);
  EXPECT_EQ(core.credit_queue().size(), 0u);
  EXPECT_EQ(core.credit_queue().in_flight(s), 0);
  EXPECT_EQ(core.credit_queue().in_flight(p), 0);
  EXPECT_EQ(core.credit_queue().in_flight(d), 0);
}

///// Ingress client

// Route fe on replicas 7001 and 7002; priority 1, SLO 10 ms, AIMD defaults.
CoreConfig ingress(bool concurrent = false, bool lb_mode = false) {
  CoreConfig c;
  c.routes = {{"fe", {addr(7001), addr(7002)}}};
  c.endpoints = {{"fe", Fanout::SEQUENTIAL, {0}}};
  c.cpu_count = 1;
  c.seed = 1;
  rlp::IngressCfg in;
  in.route = "fe";
  in.priority = 1;
  in.slo_us = 10000;
  in.lb_mode = lb_mode;
  in.concurrent_requests = concurrent;
  c.ingress = in;
  return c;
}

struct Ingress : Mesh {
  using Mesh::Mesh;
  // Admits request id at now; the Credit Requests it sent are in sent().
  bool admit(Id id, Time now = kT0) {
    acts.clear();
    return core.on_ingress_request(id, now, now, acts);
  }
  void respond(int32_t e2e_us, Time now) {
    core.on_ingress_response(rlp::ResponseTimes{e2e_us / 2, e2e_us}, now);
  }
  // Admits id and grants its Credit Request at now: one more in flight.
  void release(Id id, Time now = kT0) {
    ASSERT_TRUE(admit(id, now));
    auto reqs = sent();
    ASSERT_EQ(reqs.size(), 1u);
    grant(reqs[0], now + microseconds(100));
    ASSERT_TRUE(acts.release.has_value());
  }
};

TEST_F(RlpCore, IngressAdmitsUpToTheCap) {
  Ingress h(ingress());
  for (Id id = 1; id <= 10; id++)
    EXPECT_TRUE(h.admit(id)) << id;
  EXPECT_FALSE(h.admit(11));
  EXPECT_EQ(h.core.ingress_queued(), 10u);

  Ingress lb(ingress(false, true));
  for (Id id = 1; id <= 20; id++)
    EXPECT_TRUE(lb.admit(id)) << id;
}

TEST_F(RlpCore, IngressRequestsOneAtATimeUnlessConcurrent) {
  Ingress h(ingress());
  ASSERT_TRUE(h.admit(1));
  auto reqs = h.sent();
  ASSERT_EQ(reqs.size(), 1u);
  const auto &r = reqs[0];
  EXPECT_EQ(service_of(r), "fe");
  EXPECT_EQ(get_be(r.bytes.data() + 5, 8), 1u);
  EXPECT_EQ(priority_of(r), 1);
  EXPECT_EQ(r.bytes[14], (char)Fanout::SEQUENTIAL);
  ASSERT_TRUE(h.admit(2));
  EXPECT_TRUE(h.sent().empty()) << "one Credit Request in flight";
  auto next = h.grant(r);
  ASSERT_EQ(next.size(), 1u) << "the grant asks for the next request";
  EXPECT_EQ(get_be(next[0].bytes.data() + 5, 8), 2u);

  Ingress c(ingress(true));
  for (Id id = 1; id <= 3; id++) {
    ASSERT_TRUE(c.admit(id));
    auto one = c.sent();
    ASSERT_EQ(one.size(), 1u);
    EXPECT_EQ(get_be(one[0].bytes.data() + 5, 8), (uint64_t)id);
  }
}

TEST_F(RlpCore, IngressGrantReleasesTheHead) {
  Ingress h(ingress(true));
  ASSERT_TRUE(h.admit(1));
  const auto r1 = h.sent()[0];
  ASSERT_TRUE(h.admit(2));
  const auto r2 = h.sent()[0];
  ASSERT_NE(port_of(r1), port_of(r2)) << "the least-waiting replica";
  const rlp::Replica rep2 = port_of(r2) == 7001 ? 0 : 1;
  EXPECT_TRUE(h.grant(r2).empty());
  ASSERT_TRUE(h.acts.release.has_value());
  EXPECT_EQ(h.acts.release->id, 1) << "late binding: the head goes first";
  EXPECT_EQ(h.acts.release->replica, rep2) << "on the granting replica";
  EXPECT_EQ(h.core.waiting(0, rep2), 0);
  EXPECT_EQ(h.core.ingress_queued(), 1u);
}

// The e2e tail flushes at the first response 200 ms after its first sample.
TEST_F(RlpCore, IngressAimdCutsOverTheSlo) {
  Ingress h(ingress());
  for (Id id = 1; id <= 4; id++)
    h.release(id);
  h.respond(20000, kT0 + microseconds(200));
  h.respond(20000, kT0 + milliseconds(200) + microseconds(200));
  EXPECT_EQ(h.core.ingress_cap(), 7u); // ceil(10 / 1.5)
  // From here every response is a period after the last flush.
  h.respond(20000, kT0 + milliseconds(400) + microseconds(200));
  EXPECT_EQ(h.core.ingress_cap(), 5u); // ceil(7 / 1.5)
  h.respond(20000, kT0 + milliseconds(600) + microseconds(200));
  EXPECT_EQ(h.core.ingress_cap(), 4u); // ceil(5 / 1.5)
}

TEST_F(RlpCore, IngressAimdGrowsABusyQueue) {
  Ingress h(ingress());
  h.release(1);
  h.release(2);
  for (Id id = 3; id <= 11; id++) // the queue sits at its cap of 10
    ASSERT_TRUE(h.admit(id, kT0 + microseconds(100)));
  h.respond(1000, kT0 + microseconds(200));
  h.respond(1000, kT0 + milliseconds(200) + microseconds(200));
  EXPECT_EQ(h.core.ingress_cap(), 11u); // + ceil(0.9 * 1.0)
}

TEST_F(RlpCore, IngressAimdShrinksAnIdleCap) {
  Ingress h(ingress());
  h.release(1);
  h.release(2);
  h.respond(1000, kT0 + microseconds(200));
  h.respond(1000, kT0 + milliseconds(200) + microseconds(200));
  // Concurrency averaged 1 and the queue 0: max(2 * 1, ceil(10 / 1.5)).
  EXPECT_EQ(h.core.ingress_cap(), 7u);
}

TEST_F(RlpCore, IngressSteadyStateDoesNotAllocate) {
  Ingress h(ingress());
  char g[255];
  // Calls the core directly: the harness's helpers return vectors.
  auto cycle = [&](int i) {
    const Time now = kT0 + microseconds(1000 * i);
    h.acts.clear();
    h.core.on_ingress_request(i, now, now, h.acts);
    const auto req = h.acts.sent()[0];
    std::memcpy(g, req.bytes.data(), req.len);
    g[2] = 0x01;
    g[4] = 1;
    std::memset(g + 23, 0, 4);
    h.acts.clear();
    h.core.on_datagram(g, req.len, req.addr, now + microseconds(100), h.acts);
    h.respond(1000, now + microseconds(500)); // flushes every 100 samples
  };
  for (int i = 1; i <= 100; i++)
    cycle(i);
  const long before = g_allocs.load();
  for (int i = 101; i <= 1100; i++)
    cycle(i);
  EXPECT_EQ(g_allocs.load() - before, 0);
  EXPECT_EQ(h.core.ingress_queued(), 0u);
}

using RlpCoreDeath = RlpCore;

TEST_F(RlpCoreDeath, MalformedDatagramsAbort) {
  auto feed = [](std::string b) {
    prctl(PR_SET_DUMPABLE, 0); // skip apport's ~1 s core dump per abort
    Harness h(leaf_ab());
    h.feed(b);
  };
  const std::string ok = request("a", 1, 0, 1);
  EXPECT_DEATH(feed(ok.substr(0, 2)), "FATAL rlp-core.*too short");
  std::string b = ok;
  b[0] = 26;
  EXPECT_DEATH(feed(b), "FATAL rlp-core.*length byte");
  b = ok;
  b[0] = (char)(ok.size() + 1);
  EXPECT_DEATH(feed(b), "FATAL rlp-core.*length byte");
  b = ok;
  b[1] = 0x03;
  EXPECT_DEATH(feed(b), "FATAL rlp-core.*unexpected");
  b = ok;
  b[2] = 0x01; // a grant on a leaf, which has no routes
  EXPECT_DEATH(feed(b), "FATAL rlp-core.*unknown route");
  b = ok;
  b[2] = 0x02;
  EXPECT_DEATH(feed(b), "FATAL rlp-core.*flag");
  b = ok;
  b[3] = 2;
  EXPECT_DEATH(feed(b), "FATAL rlp-core.*batching");
  EXPECT_DEATH(feed(request("a", 1, 3, 1)), "FATAL rlp-core.*priority");
  EXPECT_DEATH(feed(request("a", 1, 0, -1)), "FATAL rlp-core.*RTT");
  EXPECT_DEATH(feed(request("zz", 1, 0, 1)), "FATAL rlp-core.*unknown endpoint");
  EXPECT_DEATH(feed(credit_return("zz")), "FATAL rlp-core.*unknown endpoint");
}

TEST_F(RlpCoreDeath, ClientAbortsOnUnknownParent) {
  auto run = [](auto f) {
    prctl(PR_SET_DUMPABLE, 0);
    Mesh h(mesh());
    f(h);
  };
  // A parallel grant for a parent with no sub-requests.
  EXPECT_DEATH(run([](Mesh &h) {
                 std::string g = request("r1", child(9, 1), 0, 0, 0);
                 g[2] = 0x01;
                 g[4] = 1;
                 g[14] = (char)Fanout::PARALLEL;
                 h.feed(g, kT0 + seconds(1));
               }),
               "FATAL rlp-core.*no parent");
  EXPECT_DEATH(run([](Mesh &h) { h.core.on_sub_res_in(child(9, 1), 0, 1, kT0); }),
               "FATAL rlp-core.*no parent");
}

TEST_F(RlpCoreDeath, IngressGrantWithNothingQueuedAborts) {
  EXPECT_DEATH(
      {
        prctl(PR_SET_DUMPABLE, 0);
        Ingress h(ingress());
        ASSERT_TRUE(h.admit(1));
        const auto r = h.sent()[0];
        h.grant(r);
        h.grant(r, kT0 + seconds(1)); // the same grant again
      },
      "FATAL rlp-core.*no queued request");
}

TEST_F(RlpCoreDeath, LateBindingRejectsMixedFanoutRoutes) {
  // mesh(): r1 is called by the sequential s and the fan-out p and d.
  EXPECT_DEATH(Core core(mesh(LateBinding::FCFS)),
               "FATAL rlp-core.*route r1 is called by both");
  CoreConfig c = mesh(LateBinding::EDF);
  c.endpoints = {{"p", Fanout::PARALLEL, {0, 1}}, {"d", Fanout::DYNAMIC, {0, 1}}};
  Core ok(c); // fan-out only: late binding never pops their queue's head
}

} // namespace
