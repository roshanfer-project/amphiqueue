# A futex ring between sidecar and agent

Nov 14, 2026 · @Farzad

## Summary

The agent becomes a single-threaded C++ process on the sidecar's io_uring `EventLoop`, and Roshanfer drops the comparison with the reborn shim. Nothing ties the ring to reborn-ring's layout any more. Each relay thread owns one ring pair, so every ring has exactly one producer and one consumer. A plain SPSC ring fits, with `IORING_OP_FUTEX_WAIT` as its doorbell.

Compared with reborn-ring v1, this drops the MPSC claim and per-slot `seq`, the `draining` lock, the `sleeping` flag and its fences, and the eventfds. One C++ header defines the layout for both binaries.

## `IORING_OP_FUTEX_WAIT`

Linux 6.7 added futex wait and wake to io_uring. A wait SQE names a 32-bit word and an expected value `t`. If the word differs from `t`, the request completes at once with `-EAGAIN`; otherwise it sleeps until a wake. Either way, the result arrives as a CQE beside network completions. Without `FUTEX2_PRIVATE`, the kernel keys waiters by the backing page, so two processes that map one memfd meet on the same futex. A wait completes once; the consumer re-arms it.

## The ring

![One ring direction with a futex doorbell](futex-ring.svg)

`head` and `tail` are `uint32_t` on separate cache lines; slots are 64 bytes; N is a power of two.

`benchmarks/sidecar/include/spsc_ring.hpp` implements it as `SpscRing<N>` with opaque `RingSlot`s; `tests/spsc_ring_test.cc` tests it under TSAN and across two processes.

- **Producer:** write `slot[tail mod N]`, store `tail + 1` (release). After the last push of a loop iteration, queue one `FUTEX_WAKE(&tail)` SQE; the loop's next submit carries it, so it costs no extra syscall. A full ring aborts the pod.
- **Consumer:** arm `FUTEX_WAIT(&tail, t)`. On the CQE, load `tail` (acquire), read the slots up to it, store `head` (release), re-arm with the new `t`.

The kernel compares `tail` with `t` under the futex bucket lock, so no wakeup gets lost. If the producer stores first, the wait returns `-EAGAIN`. If the wait queues first, the producer's wake finds it.

## Records per RPC

| Record | Direction | When |
| --- | --- | --- |
| `NewRpc` | relay → agent | The app sends a child RPC; the relay parks it |
| `Release{id, replica}` | agent → relay | A credit arrives; the relay forwards the child |
| `SubResIn` | relay → agent | The child's response ends |
| `FullResOut` | relay → agent | The response to the upstream ends |

A request with k children costs 3k + 1 records: three per child, one for the parent. A leaf costs one. Inbound requests need no record. The relay keeps the parent's `RPCMessage` to answer upstream, so it copies the parent's endpoint, priority and deadline into each child's `NewRpc`. It also injects priority and deadline as headers on the child request, so the next hop knows them. Wakes come per loop iteration, not per record.

## Multiple relay threads

![Thread pinning](thread-pinning.svg)

**Invariant: a parent and its children travel on one ring.** Otherwise the agent could read the parent's `FullResOut` before its last child's `SubResIn`.

1. Each thread mints ingress-side ids with its index in the top 4 bits of the 32-bit branch. The ids stay unique across the pod.
2. Thread i accepts the app on `localhost:4000+i`.
3. The app sends each child to `4000 + (rpc-local-id >> 28)`. Generated apps already forward `rpc-local-id` (`service_gen.go:999,1046`).
4. Peers reach port 3000 through `SO_REUSEPORT`. A parent may land on any thread, and its children follow it.
5. The agent answers each `NewRpc` on the matching Release ring.

`Hello` announces the thread count. The agent's one io_uring keeps one `FUTEX_WAIT` armed per ring and tags each with `user_data`. With one thread, nothing changes for the app.

## Check first

- **Cross-process futex through io_uring:** untested. Write a two-process wait/wake test before anything else.
- **liburing:** Ubuntu noble ships 2.5, which lacks `io_uring_prep_futex_*`, so the sidecar builds liburing 2.15 statically (`external/setup_deps.sh`).
- **Kernel:** 6.7+ required. This machine runs 6.8; the CloudLab image is unchecked.
- **Apps:** the hand-written hotel and social clients must route by id. Whether the hotel frontend and social nginx forward `rpc-local-id` is unchecked.
- **Agent load:** more relay threads push more records into one agent loop. Measure its busy time next to the grant round trip.
