# Load balancing

The sidecar picks a connection in two steps. RLP-core picks the **replica** when it sends the Credit Request: the one with the fewest outstanding Credit Requests ([rlp-core/docs/client.md](../../rlp-core/docs/client.md#replica-binding)). The sidecar picks the **connection** when the grant comes back and the core emits `Release{id, route, replica}`.

![The core picks the replica; the sidecar picks the connection](../../rlp-core/docs/img/two-level.svg)

## From `Release` to a connection

- **Pools.** `UpstreamRouteMapper` holds one `ConnectionPool` per downstream service, with one `ReplicaPool` per replica. The event loop resolves the replicas once and builds the pools in the core's order, so a `ReplicaPool` index equals the core's `Replica`.
- **The pick.** `State::apply` passes the released RPC to `send_sub_request`, which runs `route_request` (`get_replica_pool(replica)->get_any_conn()`) and then `forward_request`. `get_any_conn` round-robins over the replica's available connections: UP and idle for HTTP/1, just UP for HTTP/2. When none is available it throws `NoConnectionException` and the sidecar aborts.
- **HTTP/2** (mesh hops): one multiplexed connection per replica.
- **HTTP/1** (ingress → entry service): many connections per replica; see below.
- **The app side.** `ConnectionPool::lb` serves only the pool toward the local app, which has one replica.

## HTTP/1 connections: ingress → frontend

The ingress → entry-service hop is the only HTTP/1 hop.

- **Pool:** the ingress opens `ingress_pool_connections` (generator `connection_pool_size`, default 200) connections **per entry replica** at startup ([`src/state.cc:97`](../src/state.cc#L97)).
- **One RPC per connection:** a connection turns busy in `HTTP1Connection::submit_request` ([`src/connection.cc:1222`](../src/connection.cc#L1222)) and idle again when the response is read ([`src/connection.cc:1033`](../src/connection.cc#L1033)). `send_sub_request` runs `route_request` and `forward_request` back to back ([`src/state.cc:557-559`](../src/state.cc#L557-L559)), so two grants never pick the same connection.
- **Pick at send:** a binding reserves no connection; `route_request` takes any idle one to the granting replica ([`src/state.cc:292`](../src/state.cc#L292)). A connection is held only while its RPC is in flight.
- **Why:** an older design locked one connection per outstanding Credit Request. The ingress queue is uncapped in `lb_mode`, so locked connections grew with the queue until the pool ran dry and the ingress aborted (`No conn available to acquire`, seen on alibaba-lb at 1,200–1,600 RPS and fanin-lb-scale at 1,800 RPS). Raising the pool to 600 only delayed it.
- **Sizing:** a replica needs about as many connections as its credit limit, not the queue depth. Leave headroom: the limit moves at runtime, and a new grant can arrive before the previous response is read. An undersized pool aborts at grant time with `No connection available for routing request`.

## Assumptions

- `State` is thread-local; each thread handles one event at a time.
- Only the ingress drops requests; mesh pods never do.
