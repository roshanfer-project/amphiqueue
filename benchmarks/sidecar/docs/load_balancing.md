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
- Ingress issues one Credit Request per request in its queue **concurrently** (`credit_requests_on_fly`) when `ingress_concurrent_credit_requests` is true; default `false`, i.e. one at a time

> **Where it lives.** On mesh pods the replica pick, the bindings and the ppm queue live in `rlp::Core` (`benchmarks/rlp-core`): `Core::bind` / `unbind` keep a `waiting` count per replica and a `bindings` map per route, with the same least-waiting rule; ties use the core's seeded `mt19937_64`. A grant comes back as `Release{id, route, replica}`, and `State::apply` sends the RPC on any idle connection to that replica. The `ConnectionPool` calls below (`acquire`, `replica`, `release`, `KeyValueMinTracker`) serve only the ingress, whose credit client still lives in `State`. Replicas are resolved once, in the event loop, and the pools are built in the core's order, so a `ReplicaPool` index equals the core's `Replica`.

## Details
### Two-level selection

1. **Replica:** `ConnectionPool::lb()` picks the replica with the minimum waiting count.
2. **Connection (within replica):** `ReplicaPool::get_any_conn()` round-robins over `available()` connections.
   - HTTP/2 (mesh backends): one connection per replica; multiplexed.
   - HTTP/1.1: multiple connections per replica; same idle/available logic as before.

The two levels run at different times. The replica is chosen when the Credit Request leaves; the connection is chosen when the grant comes back.

```mermaid
flowchart LR
  subgraph cp ["ConnectionPool (one per service)"]
    lb["lb(): least waitings"]
  end
  lb -->|"Credit Request sent<br/>acquire(id)"| r1["ReplicaPool A<br/>waitings = 2"]
  lb -.-> r2["ReplicaPool B<br/>waitings = 5"]
  r1 -->|"Credit Grant arrives<br/>get_any_conn()"| c1["conn fd 12 (busy)"]
  r1 --> c2["conn fd 13 (idle) ✓"]
  r1 --> c3["conn fd 14 (idle)"]
```

LB logic lives in the connection pool (when asking for a connection/replica).

### Waiting count tracker

- One `KeyValueMinTracker` (`waitings`) per `ConnectionPool` (i.e. per service), alongside a `bindings` map (`RPCID -> replica_index`). A binding names a replica, never a connection (see [HTTP/1 connections](#http1-connections-ingress--frontend)).
- `increase(replica_index)` on Credit Request send (`acquire`); `decrease(replica_index)` when the credit is resolved (`release`).
- Load counted = outstanding Credit Requests (credits awaited) per replica; used by `lb()` to pick the least-loaded replica.
- All replicas initialized to 0 at startup via `init(index)` in `add_replica`.

### Binding lifecycle

A binding is created per Credit Request and destroyed once its credit is resolved. Everything is keyed by `RPCID`, unique within a pool (dfanout sends one Credit Request per downstream with the same `RPCID`, but into different pools, so keys never collide).

- `acquire(id)` — on Credit Request send: `lb()` picks the replica, store the binding, `increase`.
- `replica(id)` — on routing: return the bound replica, **no mutation**. `route_request` then takes any idle connection to it (`get_any_conn()`).
- `release(id)` — on route success or credit return: `decrease` + erase the binding.

```mermaid
stateDiagram-v2
  [*] --> Bound: acquire(id)<br/>bindings[id] = replica, waitings++
  Bound --> Routed: Credit Grant<br/>replica(id)->get_any_conn()
  Routed --> [*]: release(id)<br/>waitings--, erase binding
  Bound --> [*]: credit returned (0x02)<br/>release(id)
```

Binding by `credit_id` (`route_request` now takes the replica index the binding named):

- **Early-binding:** `credit_id == rpc->get_local_id()` — the credit is spent on its own RPC (the core pops `credit_id`; also mesh fan-out).
- **Late-binding:** `credit_id` selects the LB binding; the RPC served is queue head — ingress `dequeue` (FCFS), or the core's ppm head when `mesh_late_binding` is set (FCFS or EDF per `late_binding_type`).

The binding is released first (the core's `unbind`, or the ingress's `release(credit_id)`); then `route_request` does `get_replica_pool(replica)->get_any_conn()` → status check. `get_any_conn` returns only UP connections, so the DOWN/TEARDOWN early-outs no longer fire; a grant with no idle connection to its replica aborts with `NoConnectionException`.

### HTTP/1 connections: Ingress → frontend

The ingress → entry-service hop is the only HTTP/1 hop; mesh hops use one HTTP/2 connection per replica.

- **Pool:** the ingress opens `ingress_pool_connections` (generator `connection_pool_size`, default 200) connections **per entry replica** at startup ([`src/state.cc:98`](../src/state.cc#L98)).
- **One RPC per connection:** a connection turns busy in `HTTP1Connection::submit_request` ([`src/connection.cc:1259`](../src/connection.cc#L1259)) and idle again when the response is read ([`src/connection.cc:1070`](../src/connection.cc#L1070)). `send_sub_request` runs `route_request` and `forward_request` back to back ([`src/state.cc:791-794`](../src/state.cc#L791-L794)), so two grants never pick the same connection.
- **Pick at send:** `acquire` reserves no connection; `route_request` takes any idle one to the granting replica ([`src/state.cc:294`](../src/state.cc#L294)). Connections are held only while an RPC is in flight.
- **Why:** the old design locked one fd per outstanding Credit Request (`binded_fds`). The ingress queue is uncapped in `lb_mode` ([`src/ingress.cc:63`](../src/ingress.cc#L63)), so locked fds grew with queue depth until `acquire` aborted with `No conn available to acquire` (35 ingress logs, EDF units, alibaba-lb 1,200–1,600 RPS and fanin-lb-scale 1,800 RPS). Raising the pool to 600 only delayed it.
- **Sizing:** connections needed per replica ≈ its credit limit, not the queue depth; leave headroom, since the limit moves at runtime and a new grant can arrive before the previous response is read. An undersized pool aborts at grant time with `No connection available for routing request`.

### Tie-breaking

When multiple replicas have the same waiting count, one is chosen **uniformly at random** among those ties (`KeyValueMinTracker::get_min`).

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
- Ingress may have multiple outstanding Credit Requests (`credit_requests_on_fly`); each has its own binding keyed by `RPCID`.

### Performance

- `KeyValueMinTracker` does O(log R) per update and O(t) min lookup over the tie group (t ≤ R, R typically small).
- `bindings` is O(1) per `acquire`/`replica`/`release`. No heap allocations on the LB hot path.
- The mesh ppm queue (`std::pmr::set` plus a map in `rlp::Core`) is O(log n) push/pop; its nodes come from the core's pool ([`rlp-core/docs/memory.md`](../../rlp-core/docs/memory.md)).

## Call path

**Ingress:** `ingress_pre_credit` → `ConnectionPool::acquire(id)` (bind + waiting++) → `send_credit_request` → *(Credit Grant)* → `ingress_post_credit` → `Ingress::dequeue` (head) → `send_sub_request(head, credit_id)` → `route_request` (`replica`→`get_any_conn`→`release`) → `forward_request`. Empty queue → return credit (`0x02`) + `release(credit_id)`.

```mermaid
sequenceDiagram
  participant Q as Ingress queue
  participant I as Ingress sidecar (State)
  participant P as ConnectionPool (entry service)
  participant U as Entry sidecar
  I->>P: ingress_pre_credit → acquire(id)
  I->>U: send_credit_request
  U-->>I: Credit Grant
  I->>Q: ingress_post_credit → dequeue (head)
  alt queue has an RPC
    I->>P: route_request: replica(id)->get_any_conn(), release(id)
    I->>U: forward_request (HTTP/1)
  else queue empty
    I->>U: return credit (0x02)
    I->>P: release(id)
  end
```

**Mesh:** `State::new_rpcs` → `register_id_map` → `Core::on_new_rpc` (`bind` per downstream → Credit Request → ppm push, key = deadline or `req_rcv_time`) → *(Credit Grant)* → `Core::on_datagram` → `on_grant` (sequential: pop the head under FCFS/EDF, else pop `credit_id`; fan-out: pop by `credit_id`; `unbind`) → `Release` → `State::apply` → `get_egress_rpc` → `send_sub_request` → `route_request` (`get_replica_pool(replica)`→`get_any_conn`); held returns unbound on flush.

## Key code

Ingress only: `ConnectionPool::acquire` / `replica` / `release` / `lb`, `KeyValueMinTracker`. Both: `ReplicaPool::get_any_conn`.

Mesh: `rlp::Core::on_new_rpc` / `on_grant` / `bind` / `unbind` / `ppm_pop`, `State::new_rpcs`, `State::apply`, `State::send_sub_request`, `State::route_request`.

Ingress: `State::ingress_pre_credit`, `State::ingress_post_credit`, `State::send_sub_request`, `State::route_request`.
