# RLP-core memory: the `std::pmr` pool

**Rule:** no handler in the core may touch the heap more than the sidecar did before RLP-core existed. The core meets the rule with one `std::pmr::unsynchronized_pool_resource` per core. Every container that grows per RPC takes its memory from that pool, and the core's handlers stop allocating once the pool has warmed up.

## Before RLP-core

Before RLP-core the sidecar called `operator new` and `operator delete` for every RPC in three places:

| Where | What it allocated |
|---|---|
| `ppm_queue` (`FlexiblePriorityQueue`) | an `unordered_map` node and a `std::set` node on each push; freed on each pop |
| `ConnectionPool::bindings` | an `unordered_map` node on each Credit Request; freed when the binding was released |
| `credit_queue` deques | a block for every 512 queued grants, since each element was an 8-byte `unique_ptr<Buffer>` |

The fan-out counters and the held dynamic returns allocated nothing, because they lived in the pooled `RPCMessage` and in pooled UDP buffers.

## What the core would add with plain containers

Once the client moves into the core, the fan-out state leaves `RPCMessage`. With ordinary std containers that would cost:

- **A fan-out map node** for every parent.
- **A held-return node** for every returned dynamic credit.
- **More `CreditQueue` blocks.** Each element is now a 280-byte `Pending` (the grant plus its enqueue time), and libc++ fits 16 of those in a deque block where it used to fit 512 pointers. That is 32 times as many block allocations; the regression came in when the credit server moved into the core.

## What the pool changes

- **Freed memory goes back to the pool.** When an erase or pop frees a node, the node returns to a free list sized for it, and the next RPC reuses it. The pool asks the upstream allocator for memory only when the number of RPCs in flight passes its previous peak. Below that peak the hot path never reaches `malloc`, so the core allocates less per RPC than the sidecar did before RLP-core.
- **Only container types change.** The code keeps using `std::pmr::unordered_map`, `std::pmr::set` and `std::pmr::deque`. There is no hand-written slab or hash table to maintain.
- **No dependency and no sizing knob.** `<memory_resource>` is part of the standard library, so the core's zero-dependency rule holds. Unlike a fixed-capacity pool, it needs no `max_in_flight` setting and has no "pool full" path that aborts.
- **The API is fixed size as well.** `Datagram`, `NewRpc` and `Release` are plain structs. `Actions` holds an inline `std::array` of datagrams (`kMaxSend` = 32) and an `optional<Release>`, so the caller owns all of it and reuses it on every call.

## Costs

- **Peak memory is never returned to the OS.** It stays with the core until the core is destroyed.
- **Each allocation goes through a virtual call** (`memory_resource::allocate`). That is cheaper than `malloc` on the paths that matter here.
- **The pool is single-threaded** (`unsynchronized_`). That suits the core, because one thread owns each core instance.
- **Blocks over 64 KiB skip the pool** (`pool_options{0, 1 << 16}`). Only an `unordered_map` bucket array that grows past that size does so, and only while the RPCs in flight reach a new peak.
- **The core cannot be copied or moved,** because its containers point into `pool_`. `pool_` is the first member, so it is constructed first and destroyed last.

## How the claim is checked

`RlpCore.SteadyStateDoesNotAllocate` in `tests/rlp_core_test.cc` replaces the global `operator new` with a counting version. Each cycle exercises:
- the server side: queued grants and credit returns;
- the client side: one sequential, one parallel and one dynamic parent.

The test warms up with 100 cycles, runs 1000 more, and asserts that the counter did not change. `RlpCore.IngressSteadyStateDoesNotAllocate` does the same for an ingress cycle (admit, grant, response, with AIMD flushes). The ingress queue is a `std::pmr::deque` on the pool, and the e2e estimator reserves its batch buffers when it is built. Building `held_` on the default resource instead of the pool makes the test fail with 1000 allocations.
