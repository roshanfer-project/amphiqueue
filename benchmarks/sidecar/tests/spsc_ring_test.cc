// SpscRing (include/spsc_ring.hpp). Built twice: spsc_ring_test and
// spsc_ring_tsan_test (-fsanitize=thread). TSAN cannot see across
// processes, so TwoThreads checks the memory model and TwoProcesses checks
// the cross-process futex doorbell.
#include "spsc_ring.hpp"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <gtest/gtest.h>
#include <memory>
#include <new>
#include <random>
#include <sched.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {

constexpr uint32_t kN = 64;
using Ring = SpscRing<kN>;

// Each slot holds `seq` eight times, so a torn or stale read shows up.
RingSlot make_slot(uint64_t seq) {
  RingSlot s;
  for (int i = 0; i < 8; i++)
    std::memcpy(s.bytes + i * 8, &seq, 8);
  return s;
}

// Returns false unless all eight copies equal `want`.
bool slot_is(const RingSlot &s, uint64_t want) {
  for (int i = 0; i < 8; i++) {
    uint64_t v;
    std::memcpy(&v, s.bytes + i * 8, 8);
    if (v != want)
      return false;
  }
  return true;
}

void start_at(Ring &r, uint32_t idx) {
  r.tail.store(idx);
  r.head.store(idx);
}

struct Uring {
  io_uring ring;
  Uring() {
    if (io_uring_queue_init(8, &ring, 0) != 0)
      abort(); // also fails a forked child, where EXPECT goes unreported
  }
  ~Uring() { io_uring_queue_exit(&ring); }
  io_uring_sqe *sqe() {
    io_uring_sqe *s = io_uring_get_sqe(&ring);
    if (s == nullptr)
      abort(); // 8 entries; every caller submits one SQE at a time
    return s;
  }
  // Submits pending SQEs and waits for one CQE; returns its res.
  int submit_wait() {
    io_uring_cqe *cqe;
    if (io_uring_submit_and_wait(&ring, 1) < 0 ||
        io_uring_wait_cqe(&ring, &cqe) != 0)
      abort();
    int res = cqe->res;
    io_uring_cqe_seen(&ring, cqe);
    return res;
  }
  // Submits the wake; a failed wake would post a CQE.
  bool wake(Ring &r) {
    r.prep_wake(sqe());
    if (io_uring_submit(&ring) != 1)
      return false;
    io_uring_cqe *cqe;
    return io_uring_peek_cqe(&ring, &cqe) != 0;
  }
};

TEST(SpscRing, OrderFullAndWrap) {
  auto r = std::make_unique<Ring>();
  start_at(*r, UINT32_MAX - 3); // the second fill crosses UINT32_MAX
  uint64_t next_push = 0, next_read = 0;
  for (int round = 0; round < 2; round++) {
    for (uint32_t i = 0; i < kN; i++)
      ASSERT_TRUE(r->try_push(make_slot(next_push++)));
    EXPECT_FALSE(r->try_push(make_slot(next_push))) << "full at N";
    uint32_t n = r->drain(
        [&](const RingSlot &s) { EXPECT_TRUE(slot_is(s, next_read++)); });
    EXPECT_EQ(n, kN);
    EXPECT_EQ(r->drain([](const RingSlot &) { FAIL(); }), 0u);
  }
}

TEST(SpscRing, DoorbellInOneUring) {
  auto r = std::make_unique<Ring>();
  Uring u;
  // Pushed before the wait: the stale head makes it return at once.
  ASSERT_TRUE(r->try_push(make_slot(0)));
  r->prep_wait(u.sqe());
  EXPECT_EQ(u.submit_wait(), -EAGAIN);
  EXPECT_EQ(r->drain([](const RingSlot &) {}), 1u);

  // Wait armed on an empty ring sleeps until the wake.
  r->prep_wait(u.sqe());
  ASSERT_EQ(io_uring_submit(&u.ring), 1);
  ASSERT_TRUE(r->try_push(make_slot(1)));
  r->prep_wake(u.sqe());
  EXPECT_EQ(u.submit_wait(), 0);
  EXPECT_EQ(r->drain([](const RingSlot &s) { EXPECT_TRUE(slot_is(s, 1)); }),
            1u);
}

// Pushes `total` records in random bursts of 1..N, one wake per burst.
// Returns false on a failed wake, or if the ring stays full for 10 s
// (the consumer stopped).
bool produce(Ring &r, uint64_t total) {
  Uring u;
  using Clock = std::chrono::steady_clock;
  std::mt19937 rng(42);
  std::uniform_int_distribution<uint32_t> burst(1, kN);
  for (uint64_t seq = 0; seq < total;) {
    for (uint32_t b = burst(rng); b > 0 && seq < total; b--) {
      for (auto full_since = Clock::now(); !r.try_push(make_slot(seq));) {
        if (Clock::now() - full_since > std::chrono::seconds(10)) {
          ADD_FAILURE() << "ring full for 10 s at seq " << seq;
          return false;
        }
        sched_yield(); // full: the test waits; the relay would abort
      }
      seq++;
    }
    if (!u.wake(r))
      return false;
  }
  return true;
}

// Sleeps in FUTEX_WAIT and checks every record; returns the count of
// in-order, untorn records read before the first bad one.
uint64_t consume(Ring &r, uint64_t total) {
  Uring u;
  uint64_t next = 0;
  bool bad = false;
  while (next < total && !bad) {
    r.prep_wait(u.sqe());
    int res = u.submit_wait();
    if (res != 0 && res != -EAGAIN)
      return next;
    r.drain([&](const RingSlot &s) {
      if (!bad && slot_is(s, next))
        next++;
      else
        bad = true;
    });
  }
  return next;
}

TEST(SpscRing, TwoThreads) {
  constexpr uint64_t kTotal = 1'000'000;
  auto r = std::make_unique<Ring>();
  start_at(*r, UINT32_MAX - 1000);
  uint64_t got = 0;
  std::thread cons([&] { got = consume(*r, kTotal); });
  EXPECT_TRUE(produce(*r, kTotal));
  cons.join();
  EXPECT_EQ(got, kTotal);
}

TEST(SpscRing, TwoProcesses) {
  constexpr uint64_t kTotal = 10'000'000;
  int fd = memfd_create("spsc_ring_test", 0);
  ASSERT_GE(fd, 0);
  ASSERT_EQ(ftruncate(fd, sizeof(Ring)), 0);
  void *p =
      mmap(nullptr, sizeof(Ring), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  ASSERT_NE(p, MAP_FAILED);
  auto *r = new (p) Ring{};
  start_at(*r, UINT32_MAX - 1000);

  pid_t pid = fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    alarm(60); // a lost wake hangs here; SIGALRM kills the child
    _exit(consume(*r, kTotal) == kTotal ? 0 : 1); // skip gtest teardown
  }
  EXPECT_TRUE(produce(*r, kTotal));
  int status;
  ASSERT_EQ(waitpid(pid, &status, 0), pid);
  EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0)
      << "consumer status " << status;
  munmap(p, sizeof(Ring));
  close(fd);
}

} // namespace
