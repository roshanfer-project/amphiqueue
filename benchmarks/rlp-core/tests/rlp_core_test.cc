// RLP-core's credit server, driven with synthetic time. Built with
// SIDECAR_METRICS so metric timestamps can be checked.
#include "rlp_core.h"

#include <arpa/inet.h>
#include <cstring>
#include <gtest/gtest.h>
#include <string>
#include <sys/prctl.h>
#include <vector>

namespace {

using rlp::Actions;
using rlp::Core;
using rlp::CoreConfig;
using rlp::Fanout;
using rlp::Time;
using std::chrono::microseconds;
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

// A Credit Request laid out byte by byte as State::send_credit_request
// writes it.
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
    return acts.send;
  }
  std::vector<rlp::Datagram> down(rlp::Ep e, Time now = kT0) {
    acts.clear();
    core.in_flight_down(e, now, acts);
    return acts.send;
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
  h.acts.clear();
  h.core.on_full_res_out(a, kT0, h.acts);
  ASSERT_EQ(h.acts.send.size(), 1u);
  EXPECT_EQ(service_of(h.acts.send[0]), "a");
  EXPECT_EQ(h.core.credit_queue().size(), 0u);
  EXPECT_EQ(h.core.credit_queue().in_flight(a), 2);
  EXPECT_EQ(h.core.credit_queue().in_flight(b), 1);
}

TEST_F(RlpCore, PrioritiesServedSixteenFourOne) {
  CoreConfig c;
  c.endpoints = {{"a", Fanout::SEQUENTIAL, {0}}};
  c.routes = {{"down"}}; // not a leaf: no global limit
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
    h.core.sample_us_service_time(e, us_rt, kT0);
    h.core.sample_ds_service_time(0, 50, kT0);
    h.core.sample_wait_to_tx(0, 450, kT0);
    h.core.sample_ds_rtt(0, 2050, kT0);
    h.core.sample_ds_service_time(1, 500, kT0);
    h.core.sample_wait_to_tx(1, 300, kT0);
    h.core.sample_ds_rtt(1, 1900, kT0);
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
  c.routes = {{"r1"}, {"r2"}};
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
    h.core.sample_us_service_time(x, 1000, kT0);
    h.core.sample_us_service_time(y, 110, kT0);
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
    h.core.sample_us_service_time(0, 100, kT0);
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
  c.routes = {{"r"}};
  c.endpoints = {{"a", Fanout::SEQUENTIAL, {0}}};
  c.cpu_count = 1;
  Harness h(std::move(c));
  for (int i = 0; i < 999; i++) {
    h.core.sample_us_service_time(0, 1000, kT0);
    h.core.sample_ds_service_time(0, 100, kT0);
    h.core.sample_wait_to_tx(0, 10, kT0);
    h.core.sample_ds_rtt(0, 50, kT0);
  }
  EXPECT_TRUE(recorded("EMA US-RT-a T:T").empty());
  h.core.sample_us_service_time(0, 1000, kT0);
  h.core.sample_ds_service_time(0, 100, kT0);
  h.core.sample_wait_to_tx(0, 10, kT0);
  h.core.sample_ds_rtt(0, 50, kT0);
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
  b[2] = 0x01; // a grant: the client still handles these in 6a
  EXPECT_DEATH(feed(b), "FATAL rlp-core.*unexpected");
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

} // namespace
