#pragma once

// Single-producer single-consumer ring with an io_uring futex doorbell
// (docs/plan/futex-ring.md). It lives in shared memory (a MAP_SHARED memfd);
// the creator placement-news it, and both processes map the same pages.
// The header only preps SQEs; the caller sets user_data and submits.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <liburing.h>
#include <linux/futex.h>

// Opaque 64-byte slot; callers overlay their records on `bytes`.
struct alignas(64) RingSlot {
  std::byte bytes[64];
};
static_assert(sizeof(RingSlot) == 64);
static_assert(std::atomic<uint32_t>::is_always_lock_free);
static_assert(sizeof(std::atomic<uint32_t>) == sizeof(uint32_t));

template <uint32_t N> struct SpscRing {
  static_assert(N > 0 && (N & (N - 1)) == 0, "N must be a power of two");

  // `tail` is the futex word; only the producer writes it.
  alignas(64) std::atomic<uint32_t> tail{0};
  // Only the consumer writes `head`.
  alignas(64) std::atomic<uint32_t> head{0};
  RingSlot slots[N];

  // Producer: false when full; the caller decides what a full ring means.
  // shortcut: loads `head` on every push (a cross-core line), not a cached
  // copy; add a producer-side cache if the grant round trip shows the cost.
  [[nodiscard]] bool try_push(const RingSlot &slot) {
    uint32_t t = tail.load(std::memory_order_relaxed);
    if (t - head.load(std::memory_order_acquire) == N)
      return false;
    slots[t & (N - 1)] = slot;
    tail.store(t + 1, std::memory_order_release);
    return true;
  }

  // Producer: wake the consumer once after a batch of pushes. Shared futex
  // (no FUTEX2_PRIVATE), so the kernel keys it on the memfd page; a
  // successful wake posts no CQE.
  void prep_wake(io_uring_sqe *sqe) {
    io_uring_prep_futex_wake(sqe, futex_word(), 1, FUTEX_BITSET_MATCH_ANY,
                             FUTEX2_SIZE_U32, 0);
    sqe->flags |= IOSQE_CQE_SKIP_SUCCESS;
  }

  // Consumer: sleep until `tail` moves past `head`. Completes at once with
  // -EAGAIN if the producer already pushed; re-arm after every CQE.
  void prep_wait(io_uring_sqe *sqe) {
    io_uring_prep_futex_wait(sqe, futex_word(),
                             head.load(std::memory_order_relaxed),
                             FUTEX_BITSET_MATCH_ANY, FUTEX2_SIZE_U32, 0);
  }

  // Consumer: calls fn(const RingSlot &) for each pushed slot, then frees
  // them. Returns the number of slots read.
  template <class F> uint32_t drain(F &&fn) {
    uint32_t h = head.load(std::memory_order_relaxed);
    uint32_t t = tail.load(std::memory_order_acquire);
    for (uint32_t i = h; i != t; i++)
      fn(static_cast<const RingSlot &>(slots[i & (N - 1)]));
    head.store(t, std::memory_order_release);
    return t - h;
  }

private:
  uint32_t *futex_word() { return reinterpret_cast<uint32_t *>(&tail); }
};
