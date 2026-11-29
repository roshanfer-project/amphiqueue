# Returning to Roshanfer: Migration Plan

Nov 12, 2026 · @Farzad · updated Nov 15

## Summary

Phase 1 has landed except its closing test, the AmphiQueue sweep. The private repository `roshanfer-project/roshanfer-v2` now holds the merged branches, benchmarks as a directory, the reborn ports, the systems registry, the HTTP/1 connection fix, and the cleanup. Three findings shape the remaining work.

- **The capacity cliff likely exists in Roshanfer too.** Reborn's investigation attributes its gap to a stronger baseline and to the `L = 2` leaf window, which the sidecar shares. Old Roshanfer runs from August already show it: EDF collapses at 1,400 RPS on alibaba-lb while p2c degrades gracefully. An ingress crash caused by the HTTP/1 connection reservation contaminates those runs, so this evidence is weaker than first reported.
- **Phase 2 splits the sidecar into three components.** RLP-core holds every credit decision as zero-dependency C++ that a simulator can drive. Agent IO runs RLP-core on each node for the mesh pods. Relay keeps connections and parked RPCs. The ingress links Relay and RLP-core into one process. The credit wire format stays as it is.
- **An SPSC ring with a futex doorbell connects the two.** Both sides run io_uring, so `IORING_OP_FUTEX_WAIT` replaces eventfds and the sleep protocol ([futex-ring.md](futex-ring.md)). Socket passing stays, because op-col pooling requires a per-node agent.

Agents read the code and past run directories; nobody built or ran anything. Statements about behavior under load are inferences and carry that label where they appear.

**Decisions.** Farzad decided the Phase 1 questions on 13 November, and Phase 1 carried them out. On 14 November he settled the components, the agent's placement, multi-threaded relays, the ring, and the ingress, and dropped the comparison with the reborn shim; the Phase 2 text below records those choices. He also decided to fix mesh priority propagation without regard for earlier results. No questions stay open.

## Phase 1: the AmphiQueue sweep

The sweep closes Phase 1. Phase 2 then opens with the `get_theo_term` fix.

- [ ] Sweep fanin-lb-scale and alibaba-lb with the amphiqueue systems and the paper's baselines: release build, 3 repeats, load points that bracket each system's 1% SLO-violation crossing. For alibaba-lb, start from 1,250–1,550 RPS in steps of 50.
- [ ] Check every ingress log for FATAL before reading a number. Since the HTTP/1 fix, `No connection available for routing request` marks an undersized `ingress_pool_connections`, not a long queue.
- [ ] Pass when AmphiQueue's maximum throughput under 1% SLO violation leads by about 20%, consistent with the AmphiQueue paper.

Watch for:

- Old debug-build runs from August hint at a collapse near 1,400 RPS on alibaba-lb. The ingress crash contaminates them, so this sweep gives the first clean reading.
- If the gap falls short on alibaba-lb, suspect the leaf window L = 2 (2·cpu + extra, `initial_limit` in `benchmarks/rlp-core/src/rlp_core.cc`): a short request finishes before the grant round trip completes and the core idles. Setting `extra_limit` to 1 removes that cliff but moves the queue into the app's FIFO and erases EDF's lead. Report the result; do not tune in Phase 1.

### The capacity cliff travels with you

`docs/investigations/alibaba-lb-vs-roshanfer.md` concludes that reborn did not regress. It names two causes for the gap: the tonic-p2c baseline reaches 80% of capacity where Roshanfer's Go p2c reached 68%, and a capacity cliff appears near 1,790 RPS. The cliff comes from a leaf's window `L = 2`: when a short request finishes before the grant round trip completes, the core idles.

The sidecar uses the same window and formula (`2·cpu + extra`, `initial_limit` in `benchmarks/rlp-core/src/rlp_core.cc`). Roshanfer's sweep stopped at 1,300 RPS, about 85% of capacity, so it never reached the cliff. Returning to Roshanfer likely returns to the same cliff once sweeps extend to capacity (inference; no measurement exists). Phase 2's ring hops lengthen the grant round trip.

## Codebase map

Roshanfer lives in one private repository with two public submodules.

| Role | Today | After Phase 2 |
| --- | --- | --- |
| Orchestrator (`exec/`, `configs/`, `scripts/`) | `roshanfer-v2` (private) | Same |
| Benchmarks, generators, k8s | `benchmarks/` (directory) | Same, plus the agent DaemonSet |
| RPC relay | `benchmarks/sidecar` (directory, C++, io\_uring) | Same sidecar, relay only |
| Credit management | Same sidecar process | RLP-core, run by Agent IO (one per node) for mesh pods |
| Relay-to-credit channel | Function calls | SPSC rings in a shared memfd, futex doorbell; function calls in the ingress |
| Ingress | Sidecar in ingress mode | Relay + RLP-core in one process |
| Load generator | `rwg` (submodule) | Same |
| Logging | NanoLog in the sidecar | In-memory log with `/dump` (see the end) |

The op-col proposals sit in the worktree `~/files/reborn-benchmarks-wt`.

## Left over from reborn

### Systems registry: the Phase 2 half

Phase 1 built `configs/systems.json` and `exec/systems.py` for naming, validation, and knob lookups; the generator reads `late_binding`, `ingress_concurrent_credit_requests` and the `over_commitment` default from it. Reborn's design goes further: the executor exports `SYS_*` variables to `deploy.sh`, and scripts read knobs instead of comparing system names. Phase 2 owes that half:

- Replace the per-system ConfigMaps with one template filled from `SYS_*`, in `callgraph-framework/gen` and in the hand-written hotel and social scripts.
- Retire the `$MODE` chains in `deploy.sh`, `destroy.sh` and `collect_logs.sh`, and `_resolve_tuner_module`, which still pick by name.
- Give Rajomon and Dagor a knob for their separate deploy paths, and add an `agent` knob.

Suspects the Phase 1 inventory found, still in place:

- wrr's ingress Envoy uses `LEAST_REQUEST`, like p2c (`envoy_gen.go:103`); only the app-level policy differs.
- social roshanfer sets `num_of_followers=15` in `social/k8s/sidecar.env`; every other system uses 20, so the generated data differs.
- The ingress AIMD patches in `deploy.sh` reach roshanfer only.
- An unknown `MODE` silently deploys plain (generated benchmarks) or dagor (hotel); social fails. Hotel and social support only plain, roshanfer, rajomon and dagor.
- dagor-lb replicas all share one Dagor node name.
- **`ingress_admission` does nothing.** Only `exec/systems.py` reads it, and only to validate it; `gen/systems.go` has no field for it. The generator writes `lb_mode: True` into the ingress ConfigMap of every amphiqueue system (`k8s_gen.go:963-970`, `:1036`), and the ingress drops only when `!config.lb_mode` (`src/ingress.cc:65`). Every amphiqueue ingress therefore runs without admission, whatever `systems.json` says. The run `20261115_145806_edf-admission` set the flag on amphiqueue-edf and dropped 0 requests. The fix: the generator reads `ingress_admission` and the sidecar gets its own admission key in place of `lb_mode`.

### Other lessons

| Lesson | Reborn source | Roshanfer site | Effort | Changes past numbers |
| --- | --- | --- | --- | --- |
| Round-robin replica policy, shuffled once per process | reborn-agent 2faa2cc | The agent's replica pick (today `ConnectionPool::lb()`, `src/connection.cc`) | \~30 lines + key | No (new mode) |
| Fail a repeat on log drops, a missing dump, or a restarted pod | `exec/collector.py` | roshanfer collector | Small | No |
| A collector failure marks the repeat `status: "error"` with `fail_reasons`; plots skip it | 9d196a9 | roshanfer collector | Moderate | No |
| cpu-stats-exporter matches Guaranteed-QoS cgroups | e9884ab, `k8s/cpu-stats-exporter/main.go` | `benchmarks/k8s/cpu-stats-exporter/main.go` | Trivial | No |
| Queue metrics averaged over the load window, not process lifetime | orchestrator-changes.md | Go services, `service_gen.go` | Medium | Yes |

Three items stay behind. The delay-limit policy needs in-app signals (Tokio ready-queue wait) that a sidecar cannot observe. Caller round-robin inside the credit queue (8c06240) lives only on the reverted `delay-limit` branch. `get_theo_term` sums the RTT of every downstream the pod calls, not only the endpoint's own (`state.cc:955`), which deviates from the paper's Eq. 2; Phase 2 fixes it first.

## Phase 2: separating the RPC path from the credit path

The sidecar already parks every outbound RPC until a credit grant arrives over UDP. Phase 2 moves the far end of that wait into the agent: the relay parks the RPC, tells the agent, and forwards when the agent says `Release`.

![Sidecar and agent, before and after the Phase 2 cut](phase2-cut.svg)

The relay keeps connections and parked RPCs; the agent takes every credit decision and owns each pod's UDP credit socket.

### Components

| Component | Holds | Depends on |
| --- | --- | --- |
| **RLP-core** | Credit server (credit queue, limits, `update_limits`), credit client (fan-out bookkeeping, `ppm_queue`, replica pick), ingress logic (queue, AIMD, admission), wire encoding | Nothing |
| **Agent IO** | One io\_uring loop: control socket, rings, UDP sockets, DNS; drives one RLP-core instance per pod | io\_uring |
| **Relay** | Connections, HTTP/1 and HTTP/2 parsing, parked RPCs, header injection | io\_uring, nghttp2, picohttpparser |

Three binaries come out of them:

- **Agent** = Agent IO + RLP-core, one per node. The core's top-level object is node-scoped and holds every pod's instance, so op-col pooling lives in the core.
- **Mesh sidecar** = Relay with the ring backend.
- **Ingress** = Relay + RLP-core, linked with the in-process backend. Each API thread owns its own core instance, so the threads share nothing.

**The core's contract.** Events go in: the four records, received datagrams with their source address, and the current time as an argument. Actions come out: `Release{id, replica}`, datagrams to send, and `Admit` or `Reject(503)` at the ingress. The core never reads a clock, opens a socket, logs, or calls the relay. Each call returns its actions, and the caller applies them after its handler finishes, whichever backend it uses. A simulator drives the same code with synthetic time and traffic.

**The backend switch.** `credit_backend` selects the ring or the in-process backend. Both run the same RLP-core, so a mesh pod with the in-process backend serves as a permanent same-binary baseline. Three configurations follow: in-process (no process boundary), Agent IO in the pod serving one instance (a boundary, no sharing), and the per-node agent (a boundary and sharing).

**Metrics.** RLP-core keeps fixed-size counters and histograms as plain fields allocated when the instance is created. Each binary owns an in-memory metrics library and gives every thread its own instance. That instance is preallocated at startup, writes into per-interval buckets, counts drops instead of growing, and needs no extra thread. Each thread serves `/dump` for its own instance on its own port, so no thread reads another's memory and nothing needs synchronization. The orchestrator collects every port at the end of a run.

### The sidecar today

- **Threads.** `main.cc:87-112` starts `num_threads` threads. Each owns a private io\_uring `EventLoop`, connections, queues, and `State`. Threads share only `SharedState`: an atomic `in_local` and the `CreditQueue` behind a spinlock. Mesh pods run exactly 1 thread: the sidecar aborts otherwise (`config.cc:276`). Only the ingress runs several, one per API.
- **I/O.** liburing directly: multishot recv for TCP, multishot recvmsg for UDP, one blocking `submit_and_wait` loop, no timers. nghttp2 parses HTTP/2; picohttpparser parses HTTP/1.
- **Pod layout.** The sidecar runs as a second container in the app pod. The app reaches it at `localhost:4000`; it reaches the app at `localhost:2000`; peers use port 3000 on TCP and UDP. No iptables, no fd passing.
- **Credit protocol.** Credit messages travel on a separate UDP socket, one credit per RPC, with v2's 27-byte header. The agent reuses this code, so agent-backed pods and in-process v2 sidecars exchange the same datagrams.
- **Size.** About 1.3k lines of credit code (`state.cc:481-1129`, `credit_queue`, `ppm_queue`, `ingress`) against about 3.5k lines of relay code. Main has no tests; v2 has one 27-line gtest.
- **Baselines.** None live in the sidecar. Dagor and Rajomon generate into the Go apps; p2c and wrr use the gRPC client plus Envoy. Phase 2 ports p2c and wrr to the Relay (work sequence step 12) and leaves Dagor and Rajomon alone.

### Where the two paths touch

Inbound requests to the local app never consult credits (`state.cc:363-386`), so that direction needs no agent message. The relay keeps the parent's `RPCMessage` to answer upstream anyway. A child's `NewRpc` reads the parent's endpoint from that object, and thread pinning keeps parent and child on one thread. The child's priority and deadline come from its own headers, which the app forwards (see *Priority propagation*). The outbound direction carries all the coupling:

| Coupling point | Site | Timing | After the cut |
| --- | --- | --- | --- |
| Park the RPC, build a Credit Request | `protocol_client`, `state.cc:584-616` | Before forwarding | Relay parks; sends `NewRpc` to the agent |
| Grant releases the parked RPC | `fanout_req_management`, `:624-672` | Inline; the only critical decision | Agent sends `Release{id, replica}` |
| Replica pick (least waiting) | `ConnectionPool::acquire` | At Credit Request time | Agent picks the replica; relay takes any idle connection to that replica on `Release` |
| `in_flight` accounting, grant transmission | `:420`, `:670`, `:727-742`, `:891-911` | Async | Agent derives from `SubResIn` and `FullResOut` |
| RTT and service-time samples feeding `update_limits` | `:529-534`, `connection.cc:396,1128` | Async | Timestamps ride in the same records |
| Ingress cap check, 503, AIMD | `ingress.cc:62,98-183` | Inline per ingress request | Moves into RLP-core; the ingress calls it in-process |

Cached local tokens do not fit this protocol: a grant comes from the remote node, one per RPC. The relay therefore cannot decide alone, and every outbound RPC pays two ring hops on top of the UDP round trip it already waits for.

### HTTP/1 connection reservation

Phase 1 removed it: a credit binds to a replica, and the ingress takes any idle connection to that replica when it sends (`benchmarks/sidecar/docs/load_balancing.md`, *HTTP/1 connections*). Phase 2 carries the same rule into the relay: RLP-core picks the replica, the least-waiting counter (`waitings`) moves into the core with the LB policy, and the relay calls `get_any_conn()` when `Release` arrives. The ingress follows the same path through its in-process core.

### Priority propagation

Priority and deadline reach the mesh only by accident today. The C++ ingress injects `priority` and `deadline` headers, so the frontend's sidecar schedules by them. Below the frontend they get lost:

- The sidecar sets `priority` and `deadline` only by parsing an RPC's own headers (`rpc_message.cc:131-139`, `359-366`). An outgoing credit request carries the outgoing RPC's own field (`state.cc:644,650`).
- No app forwards `priority`. Generated apps forward `deadline` on v2; the hotel frontend and social nginx forward neither.
- `RPCMessage::priority` is missing from the constructor's initializer list, and `clear()` never resets it (`rpc_message.cc:29-31`, `201-243`, `412-449`). Pooled objects therefore carry a stale or indeterminate value, and the `priority == -1` guard at `state.cc:350` never fires.
- As a result, services below the frontend schedule every API as one class (in practice priority 0, an inference: values above 2 would throw in `credit_queue.at()`). `leaf-1-2-p-2-1` sets per-API priorities that never reach mesh scheduling, and the paper's priority experiments exercised priority only at the ingress and the frontend.

**The fix** puts forwarding in the apps, where `deadline` already travels for generated benchmarks:

1. Initialize `priority` to `-1` in the constructor and in both `clear()` methods. The guard at `state.cc:346` then catches any request whose app failed to forward a priority.
2. Each frontend forwards `priority` and `deadline` from the ingress's HTTP request into its gRPC metadata: the generated frontend (`gen/service_gen.go`, which already forwarded `deadline`), the hotel frontend, and social nginx. Services below the frontend need no change: their interceptor copies all incoming metadata onto outgoing calls (`service_gen.go:229`, `social/utils/propagator.go`, `hotel/search/main.go:44`).
3. Restrict ingress priority to 0..2 (`ingress.cc:46`): the credit queue has three levels, so `credit_queue.at(3)` throws.

The sidecar then parses both headers on every hop, so the credit request and the EDF `ppm_queue` push use them. Results change wherever several priorities or deadlines compete below the frontend; Farzad accepted that on 14 November. Rerun `leaf-1-2-p-2-1` to see how far they move. Hotel and social now get deadlines in the mesh, so in EDF mode the `deadline == 0` FATAL at `state.cc:655` becomes live as well. Every new app must forward both headers: a missing `priority` hits the FATAL guard, but a missing `deadline` fails loudly only in EDF mode.

**After the cut** nothing changes: the relay parses the child's own headers into its `NewRpc`.

### The interface

Four 64-byte records cross the ring; [futex-ring.md](futex-ring.md) defines the ring and the doorbell.

| Record | Direction | Relay event |
| --- | --- | --- |
| `NewRpc` | relay to agent | App issues an outbound RPC; the relay parks it |
| `Release{id, replica}` | agent to relay | Forward the parked RPC to replica r |
| `SubResIn` | relay to agent | Downstream response ends |
| `FullResOut` | relay to agent | Response to the upstream ends |

A request with k children costs 3k + 1 records; a leaf costs one.

A `SOCK_SEQPACKET` Unix socket at `/run/rlp/agent.sock`, on a hostPath mount, carries the control messages. `Hello` carries the routes, the endpoint-to-downstream mapping, `cpu_count`, `over_commitment`, `extra_limit`, late binding, the replica policy, and the relay thread count. It also passes two fds: the memfd and the pod's UDP credit socket. `HelloAck` returns index tables and the ordered replica list per route.

### The agent

One agent runs per node. Agent IO can also run inside a pod and serve a single instance, which keeps per-pod placement one switch away. The agent is a single-threaded process: Agent IO on the sidecar's io\_uring `EventLoop`, driving RLP-core. One io\_uring serves every pod instance, and each instance owns its random generator.

Op-col is the reason to have an agent, and only a per-node process supports it. Per-instance generators keep one pod's replica choices independent of its neighbours. A per-pod run therefore serves as a control that separates "cost of a process boundary" from "cost of sharing a node agent".

The placement carries costs:

- **Root and hostPath.** Every pod mounts the hostPath, and in reborn's deployment runs as root because the socket carries mode 0755.
- **Deploy order.** The agent resolves a pod's downstreams once, at `Hello`, so callers must deploy after their callees.
- **CPU accounting.** The agent's CPU sits outside the per-pod totals; add it to each system's total.

### Multiple relay threads

Each relay thread owns one ring pair and listens for the app on its own port, `4000+i`. Ingress-side ids carry the thread index, and the app sends each child to its parent's thread. A parent and its children therefore share one ring, and the agent reads their records in order. Details in [futex-ring.md](futex-ring.md), *Multiple relay threads*. Two points remain unchecked: whether the hotel frontend and social nginx forward `rpc-local-id`, and how much client code the hand-written apps need.

### The ring

An SPSC ring with an `IORING_OP_FUTEX_WAIT` doorbell connects relay and agent ([futex-ring.md](futex-ring.md)). With a C++ agent on io\_uring and no shim to stay compatible with, the reborn-ring layout's MPSC claim, drain lock, sleep protocol, and eventfds serve no purpose.

- **liburing.** Ubuntu noble ships liburing 2.5, which lacks the futex helpers, so the sidecar builds liburing 2.15 statically (`external/setup_deps.sh`).
- **One C++ header.** It defines the region, ring, slot, record, and `Hello` layouts for both binaries.
- **A naming fix.** The sidecar's `RingWrapper` class wraps io\_uring. Rename it or name the new ring so the two cannot be confused.
- **Abort on full**, as today. Blocking or retry adds a corner case that sizing makes unnecessary.
- **A wake-mode decision for the agent.** Sleeping pays a scheduler wake on every release; polling burns a core per node. The grant-latency measurement decides.

### What changes

**RLP-core:**

1. **Extract the credit code from `State`.** `CreditQueue`, `update_limits`, `protocol_server`, `ppm_queue`, fan-out bookkeeping, and wire encoding move into the core. The core works on ids and plain structs. It drops its includes of `rpc_message.h`, `rpc_mapper.h`, `rpc_queue.h`, `stats.h`, `config.h` (yaml-cpp), glog, and NanoLog.
2. **Split `Ingress`.** The queue, AIMD, and admission move into the core. Header injection stays in the relay, which keeps each `RPCMessage` by id.

**Relay:**

1. **Add a control client.** Bind the UDP socket, create the memfd with one ring pair per thread, send `Hello`, parse `HelloAck`.
2. **Emit records where the credit code runs today.** `protocol_client` writes `NewRpc`; the response paths write `SubResIn` and `FullResOut`; the `Release` ring's futex CQE releases parked RPCs.
3. **Move fan-out bookkeeping out of `RPCMessage`.** `pfanout_req/res`, `dfanout_service`, and `credit_return_queue` (`rpc_message.h:119-121`) move to the agent, which tracks fan-out from the `Hello` mapping.
4. **Mint pod-unique ids.** `local_id = P<<32 | branch`, with the thread index in the branch's top 4 bits.
5. **Connect to replicas in `HelloAck` order.** The agent names a replica by index; both sides must agree on the list. v2's DNS shuffle uses an unseeded `std::default_random_engine`, so every sidecar shuffles identically today; the agent's sorted list replaces it.
6. **Pin children to the parent's thread.** Thread i listens for the app on `localhost:4000+i`; the app sends each child to `4000 + (rpc-local-id >> 28)`.
7. **Add both backends.** The ring backend writes records; the in-process backend calls RLP-core. Both apply the returned actions after the handler finishes.

**Agent IO:** one io\_uring loop holding one armed `FUTEX_WAIT` per ring and one UDP recv per pod, a small HTTP/1 listener for `/dump`, and one RLP-core instance per pod.

**Deployment:** agent DaemonSet, hostPath mount in every pod, generator and `deploy.sh` changes, the `agent` registry knob, and app clients that route children by id.

Because the wire format stays the same, pods can migrate one service at a time.

### RLP-core (step 6)

Decided on 29 November while planning step 6.

- **Layout.** `benchmarks/rlp-core/` holds the core and its tests. `benchmarks/libs/` holds what the sidecar and the agent share: the metrics library and `spsc_ring.hpp`. The sidecar, and later the agent, pull both in with `add_subdirectory`, so neither component owns the other's code. Images need no change: each benchmark's `build.sh` compiles the sidecar on the host, and the Dockerfile copies only `build/sidecar`.
- **Contract.** The core names everything by index: `Ep` for a hosted endpoint, `Route` for a downstream, `Replica` within a route. Each handler takes `now` from the steady clock and appends to an `Actions` the caller owns: datagrams to send and `Release{id, route, replica}`. The caller applies them after the handler returns. The handlers are `on_datagram`, `on_full_res_out`, `on_new_rpc`, `on_sub_res_in`, `on_ingress_request` (admit or 503) and `on_ingress_response`. The relay builds a plain `CoreConfig` from its `Config`, so the core never sees yaml.
- **Memory.** No handler touches the heap in steady state: the API types are fixed size, and per-RPC containers draw from a `std::pmr` pool the core owns (`benchmarks/rlp-core/docs/memory.md`).
- **Errors.** `RLP_CHECK` prints `FATAL rlp-core: …` to stderr and aborts; glog's failure handler in the host still dumps the stack. The core keeps no VLOG traces.
- **Metrics.** The core includes the std-only `libs/metrics.h` and records under today's metric names. The host owns `metrics::init` and `/dump`: the relay's loop, Agent IO, or a simulator that writes the dump to a file. Each record's timestamp comes from `metrics_sim_time ? now : wall clock`. Real runs line up with the relay's own records, and a simulator stamps simulated time. Decisions read only `now`.
- **State.** Each thread owns one core instance. `SharedState`, with its spinlock and shared `CreditQueue`, goes away. That relies on two facts: mesh pods run one thread (`config.cc:276`), and nothing sends Credit Requests to the ingress. The core owns the credit queue and limits, `ppm_queue`, fan-out counters keyed by parent id (erased at `FullResOut`), replica bindings and the least-waiting pick with its own seeded generator, the ingress queue of ids with AIMD, and the estimators these decisions read.

### Risks

- **Grant latency.** Each release adds two cross-process wakes. The capacity cliff shows that grant round-trip time already limits leaves with `L = 2`. Measure the grant round trip end to end before and after the cut.
- **The ordering invariant.** A parent and its children must use one ring; otherwise the agent can read a parent's `FullResOut` before its last child's `SubResIn`. Pinning depends on every app routing children by `rpc-local-id`.
- **Agent load.** One agent thread serves every pod on the node. Measure its busy time next to the grant round trip.
- **Failure domain.** A full ring aborts the pod, and an agent restart forces every pod on the node to restart.

## Socket passing

A per-node agent must send and receive credit datagrams as `podIP:P`, and op-col fixes the agent per node. Reborn's trick solves this. At startup the relay binds UDP `0.0.0.0:P` inside the pod's network namespace and passes the socket to the agent with `SCM_RIGHTS` in `Hello`, then closes its own copy (`reborn-shim/src/connect.rs:158-189`, `docs/agent-addressing.md`). A socket stays in the namespace that created it. The agent therefore needs no namespace join, no `CAP_NET_ADMIN`, and no agent discovery.

Both op-col proposals (`docs/shared-credit-queue.md`, `docs/shared-request-queue.md`) pool queues across colocated pods. They need one process that holds the credit state, the UDP sockets, and the rings of every pod on the node.

**Costs that come along** (from `agent-addressing.md`): every pod mounts the hostPath; the agent pod needs cluster DNS; a pod's credit address dies with the agent; one agent forms a failure domain for its node.

## Work sequence

**Phase 1** ends with the AmphiQueue sweep at the top of this document.

**Phase 2**

- [x] **1.** Make `local_id_counter` thread-local. Done: `static thread_local` in `rpc_message.cc:18`, `extern` removed from `rpc_message.h`. Every ingress thread used to increment one global without synchronization, a data race that could hand out an id still in use. Ids now need only per-thread uniqueness, which holds because each thread owns its `id_map` and UDP credit socket; mesh threads must wait for step 14.
- [x] **2.** Fix priority propagation (*Priority propagation*): initialize the sidecar's field to `-1`, have every frontend forward `priority` and `deadline`, and restrict ingress priority to 0..2.
- [x] **3.** Fix `get_theo_term` in the sidecar (about 10 lines), with no flag. The function sums the RTT of every downstream the pod calls, where the paper's Eq. 2 counts only the endpoint's own. Rerun hotel, social, fanin-lb-scale, and alibaba-large as the Phase 2 reference; alibaba-lb stays unaffected.
- [x] **4.** Test a cross-process futex wait and wake through io\_uring on the node kernel. Everything after this step depends on it.
- [x] **5.** Write the generic SPSC ring and futex doorbell header, with opaque 64-byte slots; test it with TSAN and a two-process stress test. The record and `Hello` layouts wait for step 8, because step 6 fixes the core's event and config types they carry.
- [ ] **6.** Extract RLP-core and switch the sidecar and the ingress to the in-process backend. The in-process sidecar must reproduce the Phase 2 reference before the agent work starts. Design in *RLP-core (step 6)*.
    - [x] **6a.** Layout, core types, `RLP_CHECK`, estimators, wire encoding, and the credit server (Credit Requests and returns, `CreditQueue`, `update_limits`); remove `SharedState`. Until 6b, the client paths in `State` feed the core through temporary methods.
    - [x] **6b.** Mesh client: `protocol_client`, `fanout_req_management`, `fanout_res_credit_management`, `ppm_queue` and the mesh replica pick moved into the core (`on_new_rpc`, `on_sub_res_in`, `on_full_res_out` with the parent id and service time, grants through `on_datagram`, `Release` actions). The event loop resolves each route's replicas into `RouteCfg::replicas`, and `State` builds its pools in that order. `RPCMessage` dropped `pfanout_req/res`, `dfanout_service` and `credit_return_queue`, and `Buffer` dropped `ret_service/ret_id`. The core allocates nothing in steady state (`benchmarks/rlp-core/docs/memory.md`): `Actions` is fixed size and per-RPC containers use a `std::pmr` pool.
    - [x] **6c.** Ingress client moved into the core: admission and the queue of ids (`on_ingress_request`), Credit Requests one at a time or concurrent, grants through `on_datagram` releasing the queue's head, and AIMD on the e2e p99 (`on_ingress_response`). `SmoothedQuantileEstimator` and `TimeWeightedMean` moved into `rlp-core/include/estimators.h`, clock-free. `http_read` queues ingress RPCs on `rpc_queue`, and `State::ingress_requests` adds headers, asks the core, then holds the RPC in `Ingress`'s FIFO (a release always names its head) or answers 503. Deleted: `ConnectionPool::acquire`, `replica`, `release`, `bindings`, `waitings` and `KeyValueMinTracker`; `State::ingress_pre_credit`, `ingress_post_credit`, `send_credit_request`, `credit_post_process` and `prepare_credit_return`; `Ingress`'s AIMD; `Stats::tail_e2e_time_us`; and the core's public `sample_ds_service_time`, `sample_wait_to_tx`, `sample_ds_rtt` and `last_rtt_us`. A grant that finds the ingress queue empty aborts, as `Ingress::dequeue` did; the old credit-return branch behind it was unreachable. Tests: admission cap and `lb_mode`, one-at-a-time and concurrent Credit Requests, head release on the granting replica, three AIMD branches, the empty-queue abort, and no steady-state allocation.
    - [ ] **6d.** Release images and rerun hotel, social, fanin-lb-scale and alibaba-large against the Phase 2 reference; check the ingress logs for FATAL; tick step 6 when the numbers match.
    - [x] **6e.** Docs split: `benchmarks/rlp-core/docs` holds the protocol (`protocol.md`: messages, wire format, active requests, credit queue, `update_limits`, RTT) and the client (`client.md`: replica binding, fan-out rules, ingress admission and AIMD), with a `README.md` index. The sidecar docs keep only I/O, HTTP flow and ids; `rlp_logic.md` and `rtt.md` were folded into the core's docs. The last mermaid diagrams became SVGs (`two-level.svg`, `dfanout.svg`), and `docs/img/gen_svgs.py` regenerates all of them.
- [x] **7.** Build the metrics library and per-thread `/dump`; teach the collector to read every port.
- [ ] **8.** Define the record and `Hello` layouts from RLP-core's types; then build Agent IO, and the relay's control client and ring backend.
    - [ ] **Diagram.** Draw one sequential call through the agent, in the same style as `benchmarks/rlp-core/docs/img/sequence.svg` (generated by `gen_svgs.py` there). Add lifelines for the relay, the rings and Agent IO, and place it beside today's in-process diagram so the two can be compared: the records and futex wakes that replace each direct handler call, and the hops the agent adds to the grant round trip.
- [ ] **9.** Generate the agent DaemonSet and the hostPath mount; add `agent` to the registry and fold the per-system ConfigMaps into one template. Wire `ingress_admission` through the template to the ingress (*Systems registry*).
- [ ] **10.** Gate 3: the ring backend reproduces the Phase 2 reference; compare it with the in-process backend, and measure the grant round trip and the agent's busy time.
- [ ] **11.** Investigate whether `update_limits` needs a bound on each step. The ±50% clamp added in Phase 1 was removed on 15 November: nothing had shown a need for it, and on alibaba-lb at 1,200 RPS it raised amphiqueue-edf's p99 from 92–95 ms to 107 ms. Record each endpoint's limit over time during the Gate 3 runs and look for limits that oscillate or overshoot after a deploy or a load step. Re-add a bound only if the traces show such swings and a run shows it improves tail latency.
- [ ] **12.** Port p2c and wrr to the Relay, so the baselines and AmphiQueue forward RPCs through the same relay instead of the gRPC client plus Envoy.
- [ ] **13.** Re-evaluate the maximum connection pool sizes (`ingress_pool_connections`, `frontend_pool_connections`). Use the metrics library to record the maximum queueing at the frontends during the Gate 3 runs, then size the pools to that maximum.
- [ ] **14.** Multi-threaded mesh relays: thread bits in ids, per-thread app ports, app routing by id. Step 1 made `local_id_counter` thread-local, so two mesh threads can mint the same `P`. A child that lands on the wrong thread could then silently match an unrelated parent there, so the mesh guard (`config.cc:313`) stays until this step ships all four pieces:
    - the thread index in the top 4 bits of the branch (`get_new_local_id`, `rpc_message.cc`), which makes ids unique across threads;
    - thread i listening on `4000+i` instead of the shared `SO_REUSEPORT` port 4000 (`listener.cc:31`);
    - every app sending each child to `4000 + (rpc-local-id >> 28)`;
    - each grant reaching the thread that parked the RPC. Mesh threads share the credit port through `SO_REUSEPORT` today (`state.cc:171`), so this holds only once the agent owns the UDP socket and releases on the parent's ring.

    Then remove the guard and update `benchmarks/sidecar/docs/rpc_ids.md`.
- [ ] **15.** Later: op-col pooling.
