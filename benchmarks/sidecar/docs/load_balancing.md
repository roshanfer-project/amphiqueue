# Load Balancing

## Terminology

- **Ingress:**: Sidecar at the gateway, which used to do overload control.
- **Mesh:**: All other sidecars.
- **Early-binding**: There is a 1:1 mapping between RPC and Credit Request/credit. A credit can only be used for the RPC which issued the corresponding Credit Request.
- **Late-binding**: A credit can be used for any RPC which is pending for credit. The mapping is made after the credit arrives, hence **late**.

## Setup

- Each microservice has multiple replicas.
- There can be multiple connections to a single replica (required for HTTP/1).


## Design

- Two-level selection: To get a connection, we must first **load balance** between replicas (to get a `ReplicaPool`) and then choose a connection available for that replica.
- The load balancing policy is based on least-loaded policy with load being the number of RPCs awaiting for credit.
- Ingress uses late-binding (FCFS deque). Mesh sequential RPCs use late-binding when `mesh_late_binding` is true (default); pfanout/dfanout stay early-binding
- Mesh late-bind queue order is `late_binding_type`: `fcfs` (default, by `req_rcv_time`) or `edf` (by absolute `deadline` header from ingress)
- Ingress issues one Credit Request per request in its queue **concurrently** when `ingress_concurrent_credit_requests` is true; default `false`, i.e. one at a time

> **Where it lives.** On every pod, ingress included, the replica pick, the bindings and the queues live in `rlp::Core` (`benchmarks/rlp-core`). `Core::bind` / `unbind` keep a `waiting` count per replica and a `bindings` map per route. A grant comes back as `Release{id, route, replica}`, and `State::apply` sends the RPC on any idle connection to that replica. Replicas are resolved once, in the event loop, and the pools are built in the core's order, so a `ReplicaPool` index equals the core's `Replica`.

## Details
### Two-level selection

1. **Replica:** `Core::bind` picks the replica with the minimum waiting count.
2. **Connection (within replica):** `ReplicaPool::get_any_conn()` round-robins over `available()` connections.
   - HTTP/2 (mesh backends): one connection per replica; multiplexed.
   - HTTP/1.1: multiple connections per replica; same idle/available logic as before.

The two levels run at different times. The replica is chosen when the Credit Request leaves; the connection is chosen when the grant comes back.

```mermaid
flowchart LR
  subgraph cp ["ConnectionPool (one per service)"]
    lb["Core::bind: least waiting"]
  end
  lb -->|"Credit Request sent<br/>bind(route, id)"| r1["ReplicaPool A<br/>waiting = 2"]
  lb -.-> r2["ReplicaPool B<br/>waiting = 5"]
  r1 -->|"Credit Grant arrives<br/>get_any_conn()"| c1["conn fd 12 (busy)"]
  r1 --> c2["conn fd 13 (idle) ✓"]
  r1 --> c3["conn fd 14 (idle)"]
```

The core picks the replica; the sidecar's `ConnectionPool` only picks the connection.

### Waiting count

- Per route, the core keeps `waiting[replica]` and a `bindings` map (`Id -> Replica`). A binding names a replica, never a connection (see [HTTP/1 connections](#http1-connections-ingress--frontend)).
- `bind` raises the count when the Credit Request leaves; `unbind` lowers it when the credit is spent or returned.
- Load counted = outstanding Credit Requests (credits awaited) per replica.

### Binding lifecycle

A binding is created per Credit Request and destroyed once its credit is resolved. Everything is keyed by `RPCID`, unique within a pool (dfanout sends one Credit Request per downstream with the same `RPCID`, but into different pools, so keys never collide).

- `bind(route, id)`: on Credit Request send, pick the replica, store the binding, `waiting++`.
- `unbind(route, id)`: on the grant (or when a held dynamic return goes out), return the bound replica, `waiting--`, erase the binding. The `Release` carries that replica, and `route_request` takes any idle connection to it (`get_any_conn()`).

```mermaid
stateDiagram-v2
  [*] --> Bound: bind(route, id)<br/>bindings[id] = replica, waiting++
  Bound --> [*]: Credit Grant: unbind<br/>Release on that replica
  Bound --> [*]: credit returned (0x02)<br/>unbind
```

Binding by `credit_id` (`route_request` now takes the replica index the binding named):

- **Early-binding:** `credit_id == rpc->get_local_id()` — the credit is spent on its own RPC (the core pops `credit_id`; also mesh fan-out).
- **Late-binding:** `credit_id` selects the LB binding; the RPC served is a queue head: the ingress queue's (FCFS), or the core's ppm head when `mesh_late_binding` is set (FCFS or EDF per `late_binding_type`).

The binding is released first (the core's `unbind`); then `route_request` does `get_replica_pool(replica)->get_any_conn()` → status check. `get_any_conn` returns only UP connections, so the DOWN/TEARDOWN early-outs no longer fire; a grant with no idle connection to its replica aborts with `NoConnectionException`.

### HTTP/1 connections: Ingress → frontend

The ingress → entry-service hop is the only HTTP/1 hop; mesh hops use one HTTP/2 connection per replica.

- **Pool:** the ingress opens `ingress_pool_connections` (generator `connection_pool_size`, default 200) connections **per entry replica** at startup ([`src/state.cc:99`](../src/state.cc#L99)).
- **One RPC per connection:** a connection turns busy in `HTTP1Connection::submit_request` ([`src/connection.cc:1222`](../src/connection.cc#L1222)) and idle again when the response is read ([`src/connection.cc:1033`](../src/connection.cc#L1033)). `send_sub_request` runs `route_request` and `forward_request` back to back ([`src/state.cc:561-563`](../src/state.cc#L561-L563)), so two grants never pick the same connection.
- **Pick at send:** a binding reserves no connection; `route_request` takes any idle one to the granting replica ([`src/state.cc:294`](../src/state.cc#L294)). Connections are held only while an RPC is in flight.
- **Why:** the old design locked one fd per outstanding Credit Request (`binded_fds`). The ingress queue is uncapped in `lb_mode`, so locked fds grew with queue depth until the old `acquire` aborted with `No conn available to acquire` (35 ingress logs, EDF units, alibaba-lb 1,200–1,600 RPS and fanin-lb-scale 1,800 RPS). Raising the pool to 600 only delayed it.
- **Sizing:** connections needed per replica ≈ its credit limit, not the queue depth; leave headroom, since the limit moves at runtime and a new grant can arrive before the previous response is read. An undersized pool aborts at grant time with `No connection available for routing request`.

### Tie-breaking

When multiple replicas have the same waiting count, `Core::bind` picks one **uniformly at random** among the ties, from the core's `mt19937_64` (seeded from `std::random_device` at startup).

### dfanout

- **All downstreams:** `Core::bind(route, id)` → a binding on each downstream route + a Credit Request sent to it.
- **Primary (the core's `Parent::dyn_route`, formerly `dfanout_service`):** the credit is spent — the core unbinds it and emits a `Release`; `route_request` forwards the sub-request to that replica.
- **Others:** credit returned via `0x02`; the core holds each such grant (`held_`) and unbinds it when it flushes the returns, after all credits have arrived.

Example: RPC 7 targets service Y, and the mapping lists downstreams X, Y and Z. The core sets `dyn_route = Y` when it sends the Credit Requests (`on_new_rpc`), waits for all three grants, spends Y's, and returns the others.

```mermaid
sequenceDiagram
  participant S as Sidecar
  participant X as X pool
  participant Y as Y pool (dyn_route)
  participant Z as Z pool
  S->>X: bind(7) + Credit Request
  S->>Y: bind(7) + Credit Request
  S->>Z: bind(7) + Credit Request
  X-->>S: Grant → held return
  Y-->>S: Grant
  Z-->>S: Grant → held return
  Note over S: req == 3: all grants in
  S->>Y: unbind(7) → Release → send RPC 7
  S->>X: return credit (0x02), unbind(7)
  S->>Z: return credit (0x02), unbind(7)
```

### Assumptions

- `State` is thread-local; the event loop processes one RPC step at a time per thread.
- Mesh path has no request drops (drops are ingress-only).
- Ingress may have multiple outstanding Credit Requests; each has its own binding keyed by the request id.

### Performance

- The pick scans the R replicas' waiting counts: O(R), R typically small.
- `bindings` is O(1) per `bind`/`unbind`, with nodes from the core's pool: no heap allocation in steady state.
- The mesh ppm queue (`std::pmr::set` plus a map in `rlp::Core`) is O(log n) push/pop; its nodes come from the core's pool ([`rlp-core/docs/memory.md`](../../rlp-core/docs/memory.md)).

## Call path

**Ingress:** `State::ingress_requests` → `Core::on_ingress_request` (admit, queue the id, `bind` → Credit Request) → *(Credit Grant)* → `Core::on_datagram` → `on_grant` (pop the queue's head, `unbind(credit_id)`) → `Release` → `State::apply` → `Ingress::pop` → `send_sub_request` → `route_request` (`get_replica_pool(replica)`→`get_any_conn`) → `forward_request`.

**Mesh:** `State::new_rpcs` → `register_id_map` → `Core::on_new_rpc` (`bind` per downstream → Credit Request → ppm push, key = deadline or `req_rcv_time`) → *(Credit Grant)* → `Core::on_datagram` → `on_grant` (sequential: pop the head under FCFS/EDF, else pop `credit_id`; fan-out: pop by `credit_id`; `unbind`) → `Release` → `State::apply` → `get_egress_rpc` → `send_sub_request` → `route_request` (`get_replica_pool(replica)`→`get_any_conn`); held returns unbound on flush.

## Key code

Both: `ReplicaPool::get_any_conn`. `ConnectionPool::lb` only serves the INGRESS-side pool to the local app, which has one replica.

Mesh: `rlp::Core::on_new_rpc` / `on_grant` / `bind` / `unbind` / `ppm_pop`, `State::new_rpcs`, `State::apply`, `State::send_sub_request`, `State::route_request`.

Ingress: `rlp::Core::on_ingress_request` / `on_grant` / `on_ingress_response`, `State::ingress_requests`, `State::apply`, `Ingress::pop`.
