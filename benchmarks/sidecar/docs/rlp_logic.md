Request Limit Protocol (RLP) is a protocol that ensures services only receive requests up to their configured limit.

# Message Types

1. Credit Request: Used to inform a server that the client has a number of requests to send. An important field is "requested credits". Note that this is only sent for new arriving requests to the client (for now it's always 1). There are no retries in the protocol. No timeouts are required (in fact not implemented in the current version) if we assume servers don't crash, which is out of our scope.
2. Credit Grant: It uses a the same header and structure as Credit Request. It is distinguished from Credit Request by setting a field. An important field is "granted credits". This type is the explciit response to a Credit Request. In other words, there is a 1-to-1 mapping between Credit Request and Credit Grant. **NOTE: In the new version of the protocol, we do not send back Credit Grants with no granted credits.** This message only goes back when there is a credit.
3. Credit return (`data[1] == 0x02`): Sent by a **client** to release a granted slot without forwarding an HTTP request (e.g. dfanout unused branches, or **ingress** when **`ingress_post_credit`** has no RPC to forward—**`0x02`** path—or legacy/defensive empty-dequeue handling). Handled by **`rlp::Core::on_datagram`** → **`in_flight_down`**.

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

2. **Ingress-only**: There is **no ppm queue** step for externally originated HTTP requests on the normal ingress HTTP path—pending RPCs live only in **`Ingress`’s deque**, and **`rpc_queue` EGRESS downstream** stays empty so **`State::new_rpcs`** hands nothing to the core. Ingress issues **one Credit Request per queued RPC concurrently** (`Ingress::send_credit_request_checker` increments **`credit_requests_on_fly`** and returns that RPC’s id/priority; **`ingress_pre_credit`** loops until the count matches the deque). The core does not see ingress grants; **`ingress_post_credit`** handles them.

## Server-side

1. in_flight (bad name by the way!): This number keeps track of total active requests in the sidecar.
2. in_flight_per_endpoint: This is a map of endpoint to the number of active requests for that endpoint.
3. credit_queue: This is a queue of all Credit Requests that the sidecar has recieved and **haven't been able to credit immediately**. It helps the sidecar to keep track of rejected Credit Requests in case it wants to send a credit when a slot becomes available. There are two ways a credit can become available, which are the two ways active requests are decreased.

# Logic

## Client-side

### Ingress

1. After TCP READ handling, **`ingress_pre_credit`** loops **`send_credit_request_checker`** and **`send_credit_request`** for every queued RPC that does not yet have an outstanding Credit Request.
2. **`Ingress::enqueue`**: **Admission** is gated by **`ingress_size_cap`** unless **`lb_mode`** (**`drop_rpc` / 503** when the deque would exceed the cap). Adds **`rpc-id`** and **`priority`** headers. Tracks occupancy via **`ingress_mean.update(queue.size())`** on admit and dequeue for AIMD (see **`rpc_flow.md`**, subsection **AIMD cap**).
3. On UDP Credit Grant, **`ingress_post_credit`** (exactly **one** credit): **`Ingress::dequeue`** pops the head RPC (**`credit_requests_on_fly--`**, **`ingress_mean.update(queue.size())`**) → **`send_sub_request`** when present; otherwise **`prepare_credit_return`** / **`0x02`**. Then **`forward` EGRESS UPSTREAM** flushes 503s; then **`ingress_pre_credit`** (no ppm queue).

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
  - **Drops**: **Head-drop when the ingress deque reaches `ingress_size_cap`**, unless **`lb_mode`** (**`Ingress::drop_rpc`** → 503). Other roles do not drop.
  - **Credits**: Ingress uses **RLP Credit Requests and grants** toward the frontend but buffers pending HTTP RPCs in **`Ingress::queue`**, not the core's ppm queue. It may send **`0x02` credit return** when a grant arrives but **`dequeue`** yields no RPC (**`ingress_post_credit`** path). Frontend **`rlp::Core::on_datagram`** treats **`0x02`** like other clients (**`decrement_in_flight`**).
- **Mesh Services**: Strictly enforce RLP credits and do not drop requests (at all).
