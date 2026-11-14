# Returning to Roshanfer: Migration Plan

Nov 12, 2026 · @Farzad

## Summary

Phase 1 has landed except its closing test, the AmphiQueue sweep. The private repository `roshanfer-project/roshanfer-v2` now holds the merged branches, benchmarks as a directory, the reborn ports, the bounded limit step, the systems registry, the HTTP/1 connection fix, and the cleanup. Three findings shape the remaining work.

- **The capacity cliff likely exists in Roshanfer too.** Reborn's investigation attributes its gap to a stronger baseline and to the `L = 2` leaf window, which the sidecar shares. Old Roshanfer runs from August already show it: EDF collapses at 1,400 RPS on alibaba-lb while p2c degrades gracefully. An ingress crash caused by the HTTP/1 connection reservation contaminates those runs, so this evidence is weaker than first reported.
- **Phase 2 needs no new protocol.** The sidecar already parks each outbound RPC until a grant arrives. Four existing agent records replace the in-process credit code, and the v2 credit wire format matches the agent's byte for byte.
- **A new ring can wait.** A C++ client of reborn-ring's layout (about 150 lines) requires no agent change. Socket passing stays, because op-col pooling requires a per-node agent.

Agents read the code and past run directories; nobody built or ran anything. Each open question at the end carries its evidence, options, and a recommendation. Statements about behavior under load are inferences and carry that label where they appear.

**Decisions.** Farzad decided the Phase 1 questions on 13 November, and Phase 1 carried them out. Seven Phase 2 questions stay open at the end.

## Phase 1: the AmphiQueue sweep

The sweep closes Phase 1. Phase 2 then opens with the `get_theo_term` fix.

- [ ] Sweep fanin-lb-scale and alibaba-lb with the amphiqueue systems and the paper's baselines: release build, 3 repeats, load points that bracket each system's 1% SLO-violation crossing. For alibaba-lb, start from 1,250–1,550 RPS in steps of 50.
- [ ] Check every ingress log for FATAL before reading a number. Since the HTTP/1 fix, `No connection available for routing request` marks an undersized `ingress_pool_connections`, not a long queue.
- [ ] Pass when AmphiQueue's maximum throughput under 1% SLO violation leads by about 20%, consistent with the AmphiQueue paper.

Watch for:

- Open point: Farzad has not yet confirmed which baseline the 20% refers to (p2c, or the best baseline per benchmark). Ask before judging the gate.
- Old debug-build runs from August hint at a collapse near 1,400 RPS on alibaba-lb. The ingress crash contaminates them, so this sweep gives the first clean reading.
- If the gap falls short on alibaba-lb, suspect the leaf window L = 2 (2·cpu + extra, `src/credit_queue.cc:56`): a short request finishes before the grant round trip completes and the core idles. Setting `extra_limit` to 1 removes that cliff but moves the queue into the app's FIFO and erases EDF's lead. Report the result; do not tune in Phase 1.

### The capacity cliff travels with you

`docs/investigations/alibaba-lb-vs-roshanfer.md` concludes that reborn did not regress. It names two causes for the gap: the tonic-p2c baseline reaches 80% of capacity where Roshanfer's Go p2c reached 68%, and a capacity cliff appears near 1,790 RPS. The cliff comes from a leaf's window `L = 2`: when a short request finishes before the grant round trip completes, the core idles.

The sidecar uses the same window and formula (`2·cpu + extra`, `src/credit_queue.cc:56`). Roshanfer's sweep stopped at 1,300 RPS, about 85% of capacity, so it never reached the cliff. Returning to Roshanfer likely returns to the same cliff once sweeps extend to capacity (inference; no measurement exists). The bounded step does not address it.

## Codebase map

Roshanfer lives in one private repository with three public submodules; reborn spans six flat repos.

| Role | Roshanfer | Reborn |
| --- | --- | --- |
| Orchestrator (`exec/`, `configs/`, `scripts/`) | `roshanfer-v2` (private) | `reborn-benchmarks` |
| Benchmarks, generators, k8s | `benchmarks/` (directory) | `reborn-benchmarks/benchmarks/` (subtree of f602804) |
| RPC relay | `benchmarks/sidecar` (submodule, C++, io\_uring) | `reborn-shim` (Rust, in-app) |
| Credit management | Same sidecar process | `reborn-agent` (Rust, mio/epoll, per-node DaemonSet) |
| Relay-to-credit channel | Function calls | `reborn-ring` (shared memory) |
| Ingress | Sidecar in ingress mode | `reborn-ingress` |
| Load generator | `rwg` (submodule) | `rwg` (submodule) |
| Logging | NanoLog in the sidecar | `reborn-log` |

The op-col proposals sit in the worktree `~/files/reborn-benchmarks-wt`.

## Left over from reborn

### Systems registry: the Phase 2 half

Phase 1 built `configs/systems.json` and `exec/systems.py` for naming, validation, and knob lookups; the generator reads `late_binding`, `ingress_concurrent_credit_requests` and the `over_commitment` default from it. Reborn's design goes further: the executor exports `SYS_*` variables to `deploy.sh`, and scripts read knobs instead of comparing system names. Phase 2 owes that half:

- Replace the per-system ConfigMaps with one template filled from `SYS_*`, in `callgraph-framework/gen` and in the hand-written hotel and social scripts.
- Retire the `$MODE` chains in `deploy.sh`, `destroy.sh` and `collect_logs.sh`, and `_resolve_tuner_module`, which still pick by name.
- Give Rajomon and Dagor a knob for their separate deploy paths, and add the `agent` knob reborn already defines.

Suspects the Phase 1 inventory found, still in place:

- wrr's ingress Envoy uses `LEAST_REQUEST`, like p2c (`envoy_gen.go:103`); only the app-level policy differs.
- social roshanfer sets `num_of_followers=15` in `social/k8s/sidecar.env`; every other system uses 20, so the generated data differs.
- The ingress AIMD patches in `deploy.sh` reach roshanfer only.
- An unknown `MODE` silently deploys plain (generated benchmarks) or dagor (hotel); social fails. Hotel and social support only plain, roshanfer, rajomon and dagor.
- dagor-lb replicas all share one Dagor node name.

### Other lessons

| Lesson | Reborn source | Roshanfer site | Effort | Changes past numbers |
| --- | --- | --- | --- | --- |
| Round-robin replica policy, shuffled once per process | reborn-agent 2faa2cc | `ConnectionPool::lb()`, `src/connection.cc` | \~30 lines + key | No (new mode) |
| Fail a repeat on log drops, a missing dump, or a restarted pod | `exec/collector.py` | roshanfer collector | Small | No |
| A collector failure marks the repeat `status: "error"` with `fail_reasons`; plots skip it | 9d196a9 | roshanfer collector | Moderate | No |
| cpu-stats-exporter matches Guaranteed-QoS cgroups | e9884ab, `k8s/cpu-stats-exporter/main.go` | `benchmarks/k8s/cpu-stats-exporter/main.go` | Trivial | No |
| Queue metrics averaged over the load window, not process lifetime | orchestrator-changes.md | Go services, `service_gen.go` | Medium | Yes |

Three items stay behind. The delay-limit policy needs in-app signals (Tokio ready-queue wait) that a sidecar cannot observe. Caller round-robin inside the credit queue (8c06240) lives only on the reverted `delay-limit` branch. `get_theo_term` sums the RTT of every downstream the pod calls, not only the endpoint's own (`state.cc:955`); reborn kept this quirk for parity and it deviates from the paper's Eq. 2; Phase 2 fixes it first.

## Phase 2: separating the RPC path from the credit path

The sidecar already parks every outbound RPC until a credit grant arrives over UDP. Phase 2 moves the far end of that wait from in-process code to the agent: the sidecar parks the RPC, tells the agent, and forwards when the agent says `Release`. The agent's existing shim interface carries almost exactly these events.

> **Diagram not exported:** sidecar and agent · before and after the Phase 2 cut (see the source doc)

The sidecar keeps connections and parked RPCs; the agent takes every credit decision and owns the pod's UDP credit socket.

### The sidecar today

- **Threads.** `main.cc:87-112` starts `num_threads` threads. Each owns a private io\_uring `EventLoop`, connections, queues, and `State`. Threads share only `SharedState`: an atomic `in_local` and the `CreditQueue` behind a spinlock. Mesh pods run exactly 1 thread: the sidecar aborts otherwise (config.cc:276). Only the ingress runs several, one per API.
- **I/O.** liburing directly: multishot recv for TCP, multishot recvmsg for UDP, one blocking `submit_and_wait` loop, no timers. nghttp2 parses HTTP/2; picohttpparser parses HTTP/1.
- **Pod layout.** The sidecar runs as a second container in the app pod. The app reaches it at `localhost:4000`; it reaches the app at `localhost:2000`; peers use port 3000 on TCP and UDP. No iptables, no fd passing.
- **Credit protocol.** Credit messages travel on a separate UDP socket, one credit per RPC. The v2 header (27 bytes) matches the agent's wire format byte for byte; main's 26-byte header does not.
- **Size.** About 1.3k lines of credit code (`state.cc:481-1129`, `credit_queue`, `ppm_queue`, `ingress`) against about 3.5k lines of relay code. Main has no tests; v2 has one 27-line gtest.
- **Baselines.** None live in the sidecar. Dagor and Rajomon generate into the Go apps; p2c and wrr use the gRPC client plus Envoy. Phase 2 moves nothing for them.

### Where the two paths touch

Inbound requests to the local app never consult credits (`state.cc:363-386`), so that direction needs no agent message. The outbound direction carries all the coupling:

| Coupling point | Site | Timing | After the cut |
| --- | --- | --- | --- |
| Park the RPC, build a Credit Request | `protocol_client`, `state.cc:584-616` | Before forwarding | Relay parks; sends `NewRpc` to the agent |
| Grant releases the parked RPC | `fanout_req_management`, `:624-672` | Inline; the only critical decision | Agent sends `Release{id, replica}` |
| Replica pick (least waiting) | `ConnectionPool::acquire` | At Credit Request time | Agent picks the replica; relay takes any idle connection to that replica on `Release` |
| `in_flight` accounting, grant transmission | `:420`, `:670`, `:727-742`, `:891-911` | Async | Agent derives from `SubResIn` and `FullResOut` |
| RTT and service-time samples feeding `update_limits` | `:529-534`, `connection.cc:396,1128` | Async | Timestamps ride in the same records |
| Ingress cap check, 503, AIMD | `ingress.cc:62,98-183` | Inline per ingress request | Stays in the relay (see open questions) |

Cached local tokens do not fit this protocol: a grant comes from the remote node, one per RPC. The relay therefore cannot decide alone, and every outbound RPC pays two ring hops on top of the UDP round trip it already waits for.

### HTTP/1 connection reservation

Phase 1 removed it: a credit binds to a replica, and the ingress takes any idle connection to that replica when it sends (`benchmarks/sidecar/docs/load_balancing.md`, *HTTP/1 connections*). Phase 2 carries the same rule into the relay.

**Phase 2 carry-over.** The agent picks the replica: `Release{id, replica}` already carries it, and the least-waiting counter (`waitings`) moves to the agent with the LB policy. The relay calls `get_any_conn()` when `Release` arrives. If the ingress keeps its credit client in-process (Q12, option A), the Phase 1 fix stays as it is.

### The interface exists already

The agent's hot path defines four fixed 56-byte records (`reborn-agent`, `record.rs:11-95`):

| Record | Direction | Sidecar event |
| --- | --- | --- |
| `NewRpc` | relay to agent | App issues an outbound RPC |
| `SubResIn` | relay to agent | Downstream response ends |
| `FullResOut` | relay to agent | Response to the upstream ends |
| `Release` | agent to relay | Forward parked RPC to replica r |

The control channel is a `SOCK_SEQPACKET` UDS at `/run/reborn/agent.sock`: `Hello` carries routes, the endpoint-to-downstream mapping, `cpu_count`, `over_commitment`, `extra_limit`, late-binding and replica policy, plus four fds. `HelloAck` returns index tables and the ordered replica list per route.

A node agent needs no code change if the C++ sidecar reproduces `Hello`, the memfd layout, and the ring algorithm (inference from reading the interface; nobody tested a non-shim client).

### What the sidecar must change

1. **Add a control client.** Bind the UDP socket, create the memfd and eventfds, send `Hello`, parse `HelloAck`.
2. **Emit records where the credit code runs today.** `protocol_client` writes `NewRpc`; the response paths write `SubResIn` and `FullResOut`; a ring-readable completion handles `Release`.
3. **Delete the server side.** `CreditQueue`, `update_limits`, `protocol_server`, and UDP handling leave the sidecar. Phase 1's bounded step then lives only in the agent, where it already exists.
4. **Adopt the agent's identifiers.** The relay mints `local_id = P<<32 | branch` and tracks slot and generation per parked RPC.
5. **Move fan-out bookkeeping out of `RPCMessage`.** `pfanout_req/res`, `dfanout_service`, and `credit_return_queue` sit inside the message object today (`rpc_message.h:119-121`). The agent tracks fan-out from the `Hello` mapping.
6. **Connect to replicas in `HelloAck` order.** The agent names a replica by index; both sides must agree on the list. v2's DNS shuffle uses an unseeded `std::default_random_engine`, so every sidecar shuffles identically today; the agent's sorted list replaces it.
7. **Generate the deployment.** Agent DaemonSet, hostPath `/run/reborn` mount in every pod, generator and `deploy.sh` changes. The systems registry gains the `agent` knob reborn already defines.

Keep the in-process credit path behind a config switch until the agent path reproduces the Phase 2 reference, then delete it. Wire compatibility helps: an agent-backed pod and an in-process v2 sidecar exchange the same datagrams, so pods can migrate one service at a time.

### Risks

- **Grant latency.** Each release adds two cross-process wakes. Reborn measured 4.4 µs per epoll wake and 175 ns per hand-off to an awake consumer. The capacity cliff shows that grant round-trip time already limits leaves with `L = 2`. Measure the grant round trip end to end before and after the cut.
- **Multi-threaded sidecars.** A `Release` must reach the thread that parked the RPC. One ring pair per thread solves this, but the agent models one instance per pod. Requiring `num_threads = 1` for mesh pods avoids the problem.
- **Agent as a suspect.** After the cut, Roshanfer and reborn differ only in sidecar versus shim. A regression against the Phase 2 reference then points at the agent path; parity points at the shim. Phase 2 doubles as the controlled experiment for the reborn performance question.
- **Failure domain.** A full ring aborts the pod, and an agent restart forces every pod on the node to restart.

## roshanfer-ring

A simpler ring is possible, and the cheapest first step writes no new ring at all: a C++ client for reborn-ring's existing layout. Simplify afterwards, guided by measurement.

### What reborn-ring is

- **Region.** One sealed memfd per pod. A 4 KiB header page (magic `RBRNRING`, version 1, capacities) precedes two rings: app-to-agent with 2^18 slots (16 MiB) and agent-to-app with 2^16 slots (4 MiB). `Region::open` checks seals, size, and header before mapping (`region.rs:97-125`).
- **Slot.** Fixed 64 bytes: an 8-byte `seq` and a 56-byte payload. `RingHeader` and `Slot` are `repr(C)` with size asserts. No C header exists.
- **Algorithm.** Vyukov's bounded MPSC queue in both directions. Producers claim slots with `fetch_add`. A `draining` CAS lock admits one drainer at a time.
- **Wakeup.** A `sleeping` flag plus an eventfd per ring. The consumer sets the flag, fences, and re-checks; one producer writes the eventfd per sleep (`ring.rs:131-158`).
- **Backpressure and failure.** A full ring aborts the pod. Peers detect each other's death through EOF on the control socket.

### Which complexity the shim caused

The shim runs inside arbitrary Tokio worker threads: many producers, and in polling mode any worker may drain. The MPSC claim, the per-slot `seq`, the `draining` lock, and the stale-head handling in `is_empty` all serve that. A sidecar thread owns its event loop, so one ring pair per thread makes both directions single-producer, single-consumer: plain head and tail indices with acquire/release ordering.

The eventfd exists because epoll cannot wait on a futex. io\_uring can (`IORING_OP_FUTEX_WAIT`, kernel 6.7+; the nodes run 6.8). `msg_ring` does not apply: it works only between processes that share the ring fd.

### Three options

| Option | Ring | Doorbell | Agent changes | Sidecar work |
| --- | --- | --- | --- | --- |
| A. Reuse layout v1 | Vyukov MPSC, driven by one producer and one consumer | eventfd; sidecar reads it through io\_uring | None | C++ port of push, pop, and the sleep protocol (about 150 lines) |
| B. SPSC + eventfd | Head/tail SPSC, no `seq`, no `draining` | eventfd | Second ring type in the agent; layout version 2 | Smaller C++ ring |
| C. SPSC + futex | Head/tail SPSC | Futex word, waited through io\_uring on both sides | Requires the agent's io\_uring migration first | Smallest ring; no eventfds |

**Recommendation: start with A, move to B or C only if a measurement asks for it.** Reborn's own numbers place the cost in the wake (4.4 µs through epoll), not in the hand-off (175 ns to an awake consumer). SPSC shortens the hand-off, the smaller term. Option A also keeps the agent untouched, which preserves the controlled comparison against the shim.

Option C delivers the simplicity you described, but only once both sides run io\_uring. That ties it to the agent migration: about 1,000 lines in `agent-io` (`event_loop.rs` 700, `udp.rs` 182, `control.rs` 99, `helper.rs` 73). `agent-core` and the ring crate stay untouched.

### Requirements for any option

- **A shared C header** for the region header, ring header, slot, and the four record payloads, with matching static asserts in Rust and C++. Rust `AtomicU64` and lock-free `std::atomic<uint64_t>` agree in practice (inference); the header should assert it.
- **Fd passing for the ring itself.** The memfd and eventfds reach the agent only through `SCM_RIGHTS`, under either agent placement.
- **A naming fix.** The sidecar's `RingWrapper` class wraps io\_uring. Rename it or name the new component so the two cannot be confused.
- **One ring pair per sidecar thread**, or a single-thread rule for mesh pods.
- **Abort on full**, as today. Blocking or retry adds a corner case that the sizing (2^18 slots) makes unnecessary.
- **A wake-mode decision for the agent.** `sleep` mode pays the epoll wake on every release; `poll` mode burns a core per node. The grant-latency measurement decides.

## Socket passing: required only with a per-node agent

A per-node agent still needs the trick; a per-pod agent does not. The op-col designs demand a per-node agent, so plan to keep it.

**What reborn does.** At startup the shim binds UDP `0.0.0.0:P` inside the pod's network namespace, sends that socket to the node agent with `SCM_RIGHTS` in the `Hello` message, and drops its own copy (`reborn-shim/src/connect.rs:158-189`, `docs/agent-addressing.md`). A socket stays in the namespace that created it, so the agent sends and receives credit datagrams as `podIP:P`. The agent needs no namespace join, no `CAP_NET_ADMIN`, and no agent discovery.

**Why the sidecar does not remove the need.** The trick concerns the credit address, not RPC sockets. A Roshanfer sidecar that terminates and originates every RPC connection still leaves the credit datagrams to the agent, and those datagrams must carry the pod's IP.

| Agent placement | UDP socket passing | Ring fd passing | Supports op-col pooling |
| --- | --- | --- | --- |
| Per-pod container (shared net namespace) | Not needed; the agent binds `podIP:P` itself | Needed (memfd, eventfds) | No |
| Per-node DaemonSet | Needed | Needed (memfd, eventfds) | Yes |

Both op-col proposals (`docs/shared-credit-queue.md`, `docs/shared-request-queue.md`) pool queues across colocated pods. They require one process that holds the credit state, the UDP sockets, and the release rings of every pod on the node. That fixes the placement at per-node.

**Costs that come along** (from `agent-addressing.md`): every pod mounts the hostPath `/run/reborn`; the agent pod needs cluster DNS; a pod's credit address dies with the agent; one agent forms a failure domain for its node.

The sidecar side stays small: bind one UDP socket, send four fds in `Hello` over a `SOCK_SEQPACKET` UDS, close the local copy. Roshanfer's sidecar already speaks the same credit wire format (RLP over UDP, 27-byte header), so the agent's datagrams remain byte-compatible with unmodified sidecars.

## Work sequence

**Phase 1** ends with the AmphiQueue sweep at the top of this document.

**Phase 2**

1. Fix `get_theo_term` in both copies, the C++ sidecar and reborn-agent's Rust port (pinned by test L06), with no flag: about 10 lines in the sidecar, 3 in the agent. The function sums the RTT of every downstream the pod calls, where the paper's Eq. 2 counts only the endpoint's own. Rerun hotel, social, fanin-lb-scale, and alibaba-large as the Phase 2 reference; alibaba-lb stays unaffected.
2. Publish a C header for the ring region, slot, records, and Hello; assert the layout from Rust and C++.
3. Build the C++ ring and control client; test them against a running agent without the sidecar.
4. Emit NewRpc, SubResIn, FullResOut and handle Release behind a `credit_backend` switch.
5. Generate the agent DaemonSet and the hostPath mount; add `agent` to the registry and fold the per-system ConfigMaps into one template.
6. Gate 3: the agent-backed sidecar reproduces the Phase 2 reference; measure the grant round trip on both paths.
7. Delete the in-process credit path.
8. Later, in any order: op-col pooling, agent io\_uring migration, SPSC or futex ring.

## Open questions

The Phase 1 questions are decided and carried out. The Phase 2 questions below keep their original numbers, Q11 to Q17.

**Phase 2**

### Q11. Where does the agent run?

**Evidence.**

- `agent-core` is pure Rust with no dependencies and no I/O. Multi-pod state is a thin wrapper: `Agent { pods: Vec<Option<Instance>>, rng }` (`agent.rs:14-18`).
- One cross-pod coupling exists: every pod on a node shares one random generator for the replica tie-break, so replica choice depends on how pods' events interleave.
- Each pod mounts hostPath `/run/reborn` and runs as root, because the socket carries mode 0755 (`gen/k8s_gen.go:177-201` in reborn-benchmarks).
- The agent resolves a pod's downstreams once, at `Hello`. Callers must deploy after their callees (`deployLevels`, `k8s_gen.go:453`).
- The DaemonSet requests 1 Guaranteed core. The runner collects its CPU, but nothing adds it to a per-system total (inference).
- Both op-col designs need one process that holds every colocated pod's instance and UDP socket.

| Option | Work | Performance | Failure and operations | Op-col | Comparability with the sidecar |
| --- | --- | --- | --- | --- | --- |
| A. Per-node DaemonSet (today) | None | One shared core per node; pods share one thread, so one pod's burst delays another's releases | Agent restart kills every pod on the node; hostPath and root in every pod; deploy order matters | Works | Credit CPU leaves the pod for a node core that per-pod figures omit |
| B. Per-pod container | emptyDir for the socket; set `REBORN_SOCKET` | One extra core, or a fraction, per pod | Blast radius of one pod; no hostPath, no root | Impossible: no process sees the neighbours | Closest: credit CPU stays in the pod |
| C. Per-node, with per-pod kept one switch away | A plus a per-instance random generator (small change in `agent.rs`) | As A | As A | Works | As A; B remains available as a control experiment |
| D. Link `agent-core` into the sidecar through a C FFI | New `agent-ffi` crate (a few hundred lines); the C++ loop must drive the UDP sockets and DNS that `agent-io` drives today; Rust toolchain in the sidecar build | No ring, no wake: a function call | One process, as today | Impossible | Highest: same process and CPU as today |

**Recommendation: C.** Op-col is the reason to have an agent, and only a per-node process supports it. A per-pod run then serves as the control that separates "cost of a process boundary" from "cost of sharing a node agent".

Option D deserves a second look for a different purpose. It would give the sidecar the agent's algorithm (bounded step included) with one implementation and no ring, which removes the C++/Rust parity problem of Q15. It delivers none of Phase 2's goals.

**What would flip it.** Op-col leaving the paper's scope. Then B wins on isolation and CPU accounting, D on comparability.

### Q12. What happens to the ingress?

**Evidence.**

- The in-process C++ ingress interoperates with agent-held frontend sockets, checked field by field against `wire.rs`: length, kind, credit counts, id, fan-out byte, send time, and the RTT/dwell field all agree. The agent replies to the request's source address, so each grant returns to the ingress thread that asked. The agent's server side ignores the id, so v2's concurrent requests work.
- One mismatch: the ingress config accepts priority 0..3 (`ingress.cc:45`), and the agent rejects values above 2. The sidecar also fails there (`credit_queue.at(3)` with 3 levels). Restrict the config to 0..2.
- Service names in a real `Hello` versus the ingress's `ingress_service` remain unchecked.
- The agent contains no AIMD and no admission code.
- reborn-ingress accepts HTTP/1 and emits gRPC to the frontend. Roshanfer's Go entry apps expose HTTP/1 handlers, so reborn-ingress fits the Rust apps and not the Go apps. It reaches the agent through the reborn shim and lists `agent-core` only as a dev-dependency for tests.
- The "head-drop" in earlier sections misnames the mechanism: `Ingress::enqueue` rejects the arriving request with 503 when the queue is at its cap. The queue head never drops.

| Option | Work | Performance | Failure and operations | Comparability |
| --- | --- | --- | --- | --- |
| A. C++ ingress stays fully in-process | Almost none: restrict priority to 0..2 | Today's; no agent on the ingress path | Ingress needs no agent on its node | Identical ingress in sidecar and agent runs |
| B. C++ ingress relays; the agent issues its credits; AIMD and 503 stay in the relay | Root `NewRpc` (parent 0), `Release` dequeues; remove `ingress_pre/post_credit`; solve one thread per API against one ring pair | One ring hop and wake per request | Agent restart kills the ingress | Agent late-binds FCFS by arrival; small difference from the queue-head rule |
| C. AIMD and admission move into the agent | New arrival and decision messages, a response-time record, an AIMD port into `agent-core` | A synchronous round trip per arrival | As B | New code path; duplicates reborn-ingress's port |
| D. Replace it with reborn-ingress | None for Rust apps; for Go apps the frontend relay must accept gRPC | Tokio plus a shim thread | Needs an agent on the ingress node | Different stack from the C++ baseline |

**Recommendation: A.** It costs nothing and holds the ingress constant across the comparison, so any difference between runs comes from the mesh credit path.

**What would flip it.** Phase 2 running the Rust apps. Then D.

### Q13. Do multi-threaded mesh sidecars need support?

**Evidence.** The question mostly dissolves. The sidecar aborts when a mesh pod sets `num_threads > 1` (`config.cc:276` on v2, `:264` on main); the message cites per-thread RPC id maps, shared stats, and a shared id counter. All 47 committed configs with more than one thread configure an ingress, which runs one thread per API (`main.cc:75`). Without the guard, the kernel would hash every grant from one peer to one fixed thread's socket while the parked RPC sits in another thread's map (inference). An earlier section of this document claimed mesh configs with 2 and 3 threads exist; that was wrong and now reads correctly.

| Option | Work | Agent changes | Comparability |
| --- | --- | --- | --- |
| A. Keep the one-thread rule for agent-backed mesh pods | None | None | Identical: the sidecar cannot do more today |
| B. One `Hello` per thread | Per-thread UDP port or BPF steering; split limits and credit queue | None, but more instances | Changes semantics: threads stop sharing a credit queue |
| C. Shared app-to-agent ring, per-thread release rings | Thread id in `NewRpc`; extend `Hello` | Instance with N release rings | Preserved |
| D. One ring pair; the sidecar forwards each `Release` to the owning thread | Per-thread slot ranges; cross-thread hand-off; fix the thread-local maps the guard protects | None | Preserved |

**Recommendation: A.** Scale a service with replicas, which the generator supports. The multi-thread case survives only at the ingress, and Q12's option A keeps the ingress off the ring.

**What would flip it.** A mesh service whose relay saturates one thread at target load. Then D, which mirrors how the shim already serves a multi-threaded app.

### Q14. Which ring?

**Evidence.**

- The ring choice barely moves grant latency. In sleep mode the ring adds about two wakes (roughly 9 µs) to a grant round trip near 100 µs; the UDP hops dominate. No option shortens the 4.4 µs wake.
- reborn-ring's sleep protocol follows Dekker's pattern: the consumer stores `sleeping = 1`, fences (SeqCst), and re-checks; the producer fences, loads, and swaps (`ring.rs:134-159`). Both sides need a StoreLoad barrier. A C++ port must reproduce that fence exactly.
- Capacities come from the region header (`region.rs:98-124`), so a sidecar may create a small ring (2^12 slots) instead of the 20 MiB default.
- The v2 sidecar aborts when a mesh pod sets `num_threads > 1` (`src/config.cc:276`). Each ring therefore has one producer and one consumer per direction.
- The sidecar loop offers a natural batch: push every record produced by one CQE drain, then fence once and ring the doorbell at most once.
- A futex doorbell fails today: mio cannot wait on a futex, so the agent would need a helper thread per pod, poll mode, or io\_uring.

| Option | Sidecar work | Agent work | Cost per RPC | Correctness risk | Later |
| --- | --- | --- | --- | --- | --- |
| A. C++ port of layout v1 | About 150 lines ring, 80 region, 250 `Hello` and record codecs, plus loop hooks | None | About 0.25 µs CPU; wake 4.4 µs | Transcription only; loom still covers the algorithm | Eventfd works under epoll and io\_uring; no layout change when the agent migrates |
| A'. Same layout through a Rust static library and C ABI | About 100 lines of glue; cargo in the sidecar's Docker build | Small `ffi.rs` in reborn-ring | Same, plus about 2 ns per call | None new: the loom-verified code runs unchanged | Same as A |
| B. New SPSC ring, layout v2 | As A, plus layout design | Second ring implementation, version dispatch, new loom models | Saves about 10 ns per record | New algorithm on both sides | Two layouts to carry |
| C. SPSC with futex doorbell | `IORING_OP_FUTEX_WAIT` (kernel 6.7+, liburing 2.5+) | Helper thread per pod, poll mode, or io\_uring first | At best 0.3 µs per wake | New protocol; kernel floor | Sensible only after the agent runs io\_uring |
| D. Unix socket, no shared memory | Smallest: a send SQE and a multishot recv | New transport; EAGAIN handling replaces abort-on-full | 8.4 µs and 8+ syscalls; 17% of a core per pod at 20k RPS, half on the single agent thread | No atomics, but partial failures appear | Throwaway |
| E. `IORING_OP_MSG_RING` doorbell | Pass the io\_uring fd in `Hello` | Agent needs its own io\_uring to send | Saves perhaps 0.5 µs | Agent holds the sidecar's ring fd past its death; payload still needs the shared ring | Revisit after agent io\_uring |

**Recommendation: A, with the layout definition in `reborn-ring`.** Add a hand-written `include/reborn_ring.h` (about 40 lines of offsets) and a header-only C++ client under `cxx/`; the sidecar pulls it in as a submodule. One version number then covers both the shim and the sidecar. A separate roshanfer-ring repo forks the layout from the shim.

Test the port four ways: a cross-language stress test (extend `reborn-ring/tests/stress.rs` with a C++ peer), TSAN on a two-thread C++ test, matching offset asserts in Rust and C++, and a disassembly check of the fence.

**What would flip it.** A port bug in the stress test, or a wish for zero reimplemented atomics, points to A'. An agent migration to io\_uring reopens C and E. The MSG\_RING analysis rests on kernel knowledge, not a test.

### Q15. How long does the in-process credit path live?

**Evidence.** The credit code touches the relay at four points, and they coincide with the four records: new egress request (`state.cc:612-680`, NewRpc), grant (`:682-755`, Release), egress response (SubResIn), ingress response (FullResOut). A runtime `if (config.credit_backend)` at about six sites costs 1–2 ns per event; no `#ifdef` needed (inference). The agent is already a Rust port of this logic (`instance.rs:598` cites `state.cc:600`), so two implementations exist today.

| Option | Work | Risk | Research value |
| --- | --- | --- | --- |
| A. Keep both forever | Six branch sites; every algorithm change written in C++ and Rust | Parity drift grows without bound | A permanent in-process baseline |
| B. Keep both until the agent path reproduces results, then delete | Same sites, temporary | Low | Same-binary A/B isolates the cost of separation, once |
| C. Cut over directly; compare across branches | Least code | The ring integration changes the event loop, so a branch comparison mixes relay changes with credit location | Weak: df21ee2 becomes a stale baseline |

**Recommendation: B, with the in-process algorithm frozen.** New features (bounded step, op-col) land only in the agent. Record the "same relay, credit in-process versus in agent" experiment before deleting.

**What would flip it.** To A: the paper needs the in-process baseline rerun after each algorithm change. To C: the agent's semantics diverge on purpose before parity, which empties the same-binary comparison.

### Q16. Do the shared components keep their reborn names?

**Evidence.** `reborn` appears 276 times in reborn-agent, 35 in reborn-ring, 513 in reborn-shim, and 4,855 in reborn-benchmarks (`/run/reborn` alone: 336 times in 182 files). The socket path already reads `REBORN_SOCKET` (`agent-io/src/config.rs:44,53`). The magic `RBRNRING` is a compile-time constant; changing it breaks the shim.

| Option | Work | Compatibility | Paper angle |
| --- | --- | --- | --- |
| A. Keep reborn names | One sidecar config key for the socket path | Shim and every reborn deployment untouched; one agent serves both systems | Repo names differ from paper names; anonymize once at artifact time |
| B. Rename to roshanfer-\* | About 300 edits in agent and ring, plus git URLs, the magic, and about 570 deployment references | Breaks the shim and reborn-benchmarks unless renamed too | One name, but only if reborn retires |
| C. Neutral name, configurable paths | Mostly done already | Same as A | A third name to explain |

**Recommendation: A.** Q14's option A requires `RBRNRING` version 1 anyway.

**What would flip it.** A paper that presents one system with reborn as an internal codename: run one scripted rename at artifact time.

### Q17. How does priority reach the agent?

**Evidence: it does not reach the mesh today, in either system built on the sidecar.**

- The sidecar sets `priority` and `deadline` only by parsing request headers (`rpc_message.cc:131-139`, `359-366`). A mesh credit request sends the egress RPC's own field (`state.cc:647,653,668`).
- No entry app forwards the header. The generated handler sends `api`, `rpc-id`, `rpc-local-id` (`service_gen.go:741`), plus `deadline` on v2. The hotel frontend and social nginx drop both.
- `RPCMessage::priority` is missing from the constructor's initializer list, and `clear()` never resets it (`rpc_message.cc:29-31`, `200-243`). Pooled objects keep a stale or indeterminate value; the `priority == -1` guard at `state.cc:349` cannot catch that.
- Runs complete, and values above 2 would throw in `credit_queue.at()`, so mesh requests carry 0 in practice (inference). Benchmark `leaf-1-2-p-2-1` sets a non-zero API priority that never reaches mesh scheduling.
- The correct values exist in one place: the frontend sidecar's ingress-side RPC, where the C++ ingress injected them.
- Reborn differs: the shim carries priority and deadline in a task-local context and re-injects them (`ctx.rs:14-73`).

The relay already holds every other `NewRpc` field: route, parent endpoint (`get_ingress_rpc`), P (`local_id >> 32`), arrival time, and, on v2's generated apps, the deadline.

| Option | Work | Past results | Phase 2 |
| --- | --- | --- | --- |
| a. Send priority 0 | Trivial | Matches the sidecar's de facto behavior | The agent schedules one priority class in the mesh; EDF works only where apps forward `deadline` |
| b. The relay copies priority and deadline from its ingress-side RPC onto egress requests; initialize and clear the field | About 20 lines in `forward_request` and `protocol_client` | Fixes a sidecar bug, so reruns diverge wherever priority mattered | Real priorities and deadlines at every hop, hotel and social included, with no app change |
| c. Change the apps to propagate the headers | 3 generator templates and 5 hand-written handlers | As b | As b |

**Recommendation: b, behind the same explicit-key discipline as the roshanfer-mode guards, applied to the sidecar baseline and to Phase 2 alike.** Initialize the field regardless; reading an uninitialized integer is a bug under any option. Rerun `leaf-1-2-p-2-1` to learn how much the fix moves.

**What would flip it.** A requirement that earlier sidecar results stay bit-for-bit comparable. Then a, with the initialization fix only.

This finding bears on the roshanfer-mode guards: the paper's priority experiments exercised priority at the ingress and the frontend's credit queue, not deeper in the mesh. Confirm that reading against Figure 15c before interpreting any rerun.

# Things to add to Phase 2

- [] desinging a simple in-memory logging system for sidecars with an /dump endpoint for collection. No extra thread or persistence needed.
- [] With the new logging system check the maximum number of inflights so that we can potentially reduce the size of connection pool at Ingress and frontends.
