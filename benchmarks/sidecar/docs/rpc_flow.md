# Request Flow

# Ingress

We use `ConnectionType::EGRESS` for mesh-facing TCP because it matches Request Limit Protocol (RLP) routing: requests arrive on the listener typed `INGRESS`, but each parsed RPC is handled as **EGRESS downstream** toward the frontend pool. Responses follow the reverse path. **`ConnectionType::INGRESS` TCP path is not used for ingress HTTP.** Only HTTP/1.

## Request

Requests are received on `ConnectionDirection::DOWNSTREAM` on the EGRESS listener.

1. Event loop handles a `READ` completion.
2. `HTTPConnection::http_read` parses the request, allocates the `RPCMessage` and queues it on **`rpc_queue` EGRESS DOWNSTREAM**, as the frontend does.

### Admission (`State::ingress_requests`, called from `State::new_rpcs`)

3. For each queued RPC, **`Ingress::add_headers`** adds **`rpc-id`** (which sets the local id), **`priority`** and **`deadline`**.
4. **`rlp::Core::on_ingress_request(local id, req_rcv_time, now, acts)`** decides:
   - **Rejected** when **`!lb_mode`** and the core's queue holds **`cap`** RPCs. The sidecar calls **`Ingress::drop_rpc`**, which queues a **503** on **`rpc_queue` EGRESS UPSTREAM**.
   - **Admitted:** the core appends the id to its FIFO queue, and **`Ingress::push`** holds the `RPCMessage`. The core asks for a credit for every queued id that has none yet: one Credit Request at a time, or one per id with **`ingress_concurrent_credit_requests`**. Each goes to the least-waiting replica.
5. After the loop, **`forward(EGRESS, UPSTREAM)`** sends the 503s.

The ingress needs **`routing.slo`** and **`routing.priority`** for its service; `config_to_core` checks both.

### Credit Grant → forward

6. `dispatch_rlp_recv` hands the grant to **`Core::on_datagram`**. On an ingress core, `on_grant` releases the queue's **head**, whatever id the credit was asked for (late binding), on the replica that granted it. It then asks for the next credit.
7. **`State::apply`** takes the released RPC from **`Ingress::pop(id)`** (FATAL unless it is the head) and forwards it with **`send_sub_request`**.
8. A grant that finds the queue empty aborts. It cannot happen: the core asks only for queued ids.

### AIMD cap

The response path calls **`Core::on_ingress_response`**, with the DS service time and the e2e time (both omitted for an error response). The core feeds e2e into a **`SmoothedQuantileEstimator`**, which reports the empirical p99 of each batch of **100** samples or **200 ms**, EMA-smoothed with α = 0.5. Each flush runs **`Core::aimd`**:
- **`err = (p99 − slo_us) / slo_us`**.
- **`err > aimd_err_d`:** `cap = ceil(cap / aimd_adj_d)`.
- **`err < aimd_err_i`:** if the time-averaged queue length is at least 0.8 × cap, `cap += ceil(−err × aimd_adj_i)`. Otherwise, if `cap > safe_multiply ×` the time-averaged downstream concurrency (releases minus responses), `cap = max(safe_multiply × concurrency, ceil(cap / aimd_adj_d))`. Both averages restart their window when read.
- **`cap ≥ 1`** always.

### Dropped request (ingress only)

A rejected request gets a 503 from **`Ingress::drop_rpc`**. Downstream sidecars never drop.

## Response

Same as before: upstream READ → parse → `RPCQueue` → `forward` → `write_http`.

---

# Frontend

For this sidecar, HTTP/1 for `ConnectionType::INGRESS` and gRPC for `ConnectionType::EGRESS`.

## Request

Direction `DOWNSTREAM`.

1. READ → `http_read` → RPC admitted into **`RPCQueue`** (HTTP/2 uses nghttp2 callbacks; see Backend).

### `ConnectionType::INGRESS` requests

2. `forward` → `route_request` → `forward_request` → `write_http`.

### `ConnectionType::EGRESS` requests

3. Same RLP client pattern as other mesh nodes: **`State::new_rpcs`** drains **`rpc_queue`** into **`rlp::Core::on_new_rpc`**, which sends the Credit Request and queues the RPC on its ppm queue; on a Credit Grant the core emits a **`Release`** and **`State::apply`** forwards the RPC. Replica and connection selection: see **`load_balancing.md`**.

## Response

Same pattern as ingress responses above.

---

# Backend services

gRPC on both sides; same idea as frontend EGRESS path. See **`HTTP2Connection::http_read`** / nghttp2 callbacks.

## nghttp2 callbacks

1. `HTTP2Connection::http_read` drives callbacks.
2. `on_begin_headers_callback` allocates RPC.
3. `on_header_callback` fills headers.
4. `on_data_chunk_recv_callback` for DATA.
5. `frame_recv_callback` detects RPC completion → **`RPCQueue`**.
6. Same **`forward` / `new_rpcs`** flow as frontend EGRESS. Replica and connection selection: see **`load_balancing.md`**.
