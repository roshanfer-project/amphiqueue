Request Limit Protocol (RLP) is a protocol that ensures services only receive requests up to their configured limit.

# Message Types

1. Credit Request: Used to inform a server that the client has a number of requests to send. An important field is "requested credits". Note that this is only sent for new arriving requests to the client (for now it's always 1). There are no retries in the protocol. No timeouts are required (in fact not implemented in the current version) if we assume servers don't crash, which is out of our scope.
2. Credit Grant: It uses a the same header and structure as Credit Request. It is distinguished from Credit Request by setting a field. An important field is "granted credits". This type is the explciit response to a Credit Request. In other words, there is a 1-to-1 mapping between Credit Request and Credit Grant. **NOTE: In the new version of the protocol, we do not send back Credit Grants with no granted credits.** This message only goes back when there is a credit.
3. Credit return (`data[1] == 0x02`): Sent by a **client** to release a granted slot without forwarding an HTTP request (dynamic fan-out's unused branches). Handled by **`rlp::Core::on_datagram`** → **`in_flight_down`**.

# Parameters

Non-ingress services have two parameters:

1. global limit (GL): This is the maximum total number of requests a service can have **active** at any time.
2. Per-Endpoint Limit: This is a cap for each endpoint.

# What are **Active** requests?

A request is active if it is being processed (or at least we know its thread is not blocked) in the local service of the sidecar.
Active requests are increases when:

1. A request is received from the `INGRESS` side.
2. A response is received from the `EGRESS` side.

Active requests are decreases when:

1. A response is sent from the `INGRESS` side.
2. A request is sent from the `EGRESS` side (we assume synchronous RPCs, so the corresponding thread goes to sleep).

# Protocol State

RLP is a stateful protocol, so both client and server rely on some state variables.

## Client-side

1. **The ppm queue** (non-ingress mesh nodes, inside `rlp::Core` in `benchmarks/rlp-core`): Holds RPCs that already triggered a Credit Request and are waiting for credit before `forward_request`. The core also keeps the replica bindings and, per parent id, the fan-out counters and held dynamic returns.

2. **The ingress queue** (ingress threads, also inside `rlp::Core`): a FIFO of admitted request ids, the count of Credit Requests in flight for its first entries, and the AIMD admission cap. `Ingress` holds the matching `RPCMessage`s in the same order.

## Server-side

1. in_flight (bad name by the way!): This number keeps track of total active requests in the sidecar.
2. in_flight_per_endpoint: This is a map of endpoint to the number of active requests for that endpoint.
3. credit_queue: This is a queue of all Credit Requests that the sidecar has recieved and **haven't been able to credit immediately**. It helps the sidecar to keep track of rejected Credit Requests in case it wants to send a credit when a slot becomes available. There are two ways a credit can become available, which are the two ways active requests are decreased.

# Logic

## Client-side

### Ingress

1. **`Core::on_ingress_request`** admits a request unless the queue holds `cap` (`lb_mode` admits all); a rejected one gets a 503 from `Ingress::drop_rpc`.
2. The core sends a Credit Request for each queued id without one: one in flight at a time, or one per id with `ingress_concurrent_credit_requests`.
3. A Credit Grant releases the queue's head on the granting replica, then asks for the next credit. AIMD moves `cap` on each flush of the e2e p99 (`rpc_flow.md`, **AIMD cap**).

### Every request (non-ingress clients)

1. At some point `State::new_rpcs` runs (`rpc_flow.md`).
2. Each new RPC from **`rpc_queue`** EGRESS downstream goes to **`rlp::Core::on_new_rpc`**, which binds a replica, emits the Credit Request, and pushes the RPC on the route's ppm queue.
3. A **Credit Request is sent per RPC** (no batching); dynamic fan-out sends one to every downstream.

### On every Credit Grant (non-ingress clients)

1. `State::dispatch_rlp_recv` passes the grant to `rlp::Core::on_datagram` (`on_grant`).
2. The core pops the ppm queue and emits a **`Release{id, route, replica}`**; `State::apply` sends that RPC to the replica (`send_sub_request`). Fan-out and early binding pop by `credit_id`; sequential late binding (`mesh_late_binding`) pops the head (`late_binding_type`: FCFS by `req_rcv_time`, or EDF by `deadline`).
3. Decrement **`in_flight`** where applicable (fan-out nuances unchanged).

> Parallel fan-out (`pfanout`): credit **`in_flight`** decrement only on the **last** branch (existing behavior).

### On responses

Clients receive responses on their **EGRESS** side and bump **`in_flight`** / accounting as before.

> Parallel fan-out: increment only on the **first** branch (existing behavior).

## Server-side

### On every Credit Request

1. `rlp::Core::on_datagram` gets called (`benchmarks/rlp-core`).
2. Checks if the in_flight is less than global limit and in_flight_per_endpoint is less than per_endpoint_limit.
3. If the in_flight is less than limit, the grant it and increment in_flight and in_flight_per_endpoint. Otherwise, store the Credit Grant in the thread's credit queue until a slot frees.

### When a credit becomes available

1. Increment in_flight and in_flight_per_endpoint by 1.
2. We pop from the credit queue and send a Credit Grant.

# Note about sidecar roles

In every deployment, we definitely have one sidecar as Ingress, one as Frontend. Rest of the sidecars are neither ingress nor frontend.

A simple topology is shown below:

External clients --HTTP/1 (without RLP)--> Ingress --HTTP/1 (with RLP)--> Frontend --HTTP/2 (with RLP)--> Backend 1 --HTTP/2 (with RLP)--> ...

**Role-Specific Logic:**

- **Ingress**: 
  - **Drops**: a new request gets a 503 (**`Ingress::drop_rpc`**) when the core's ingress queue holds `cap` requests, unless **`lb_mode`**. Other roles do not drop.
  - **Credits**: Ingress uses **RLP Credit Requests and grants** toward the frontend; the core queues admitted ids in its ingress queue, not the ppm queue, and each grant releases the head.
- **Mesh Services**: Strictly enforce RLP credits and do not drop requests (at all).
