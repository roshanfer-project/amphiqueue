# Request flow

Every deployment has one ingress sidecar at the gateway and one frontend sidecar at the entry service; the rest are backends.

External clients —HTTP/1, no RLP→ **Ingress** —HTTP/1 + RLP→ **Frontend** —HTTP/2 + RLP→ **Backend 1** —HTTP/2 + RLP→ …

RLP-core makes the credit decisions on every pod ([rlp-core/docs/client.md](../../rlp-core/docs/client.md)); this page follows the HTTP side.

# Ingress

The ingress handles each client request as **EGRESS downstream** toward the frontend pool, because that matches RLP routing: requests arrive on the listener typed `INGRESS`, but each parsed RPC leaves as an outbound call. Responses take the reverse path. The `ConnectionType::INGRESS` TCP path is not used for ingress HTTP. Only HTTP/1.

## Request

Requests arrive on `ConnectionDirection::DOWNSTREAM` on the EGRESS listener.

1. The event loop handles a `READ` completion.
2. `HTTPConnection::http_read` parses the request, allocates the `RPCMessage` and queues it on **`rpc_queue` EGRESS DOWNSTREAM**, as the frontend does.

### Admission (`State::ingress_requests`, called from `State::new_rpcs`)

3. For each queued RPC, **`Ingress::add_headers`** adds **`rpc-id`** (which sets the local id), **`priority`** and **`deadline`**.
4. **`rlp::Core::on_ingress_request(local id, req_rcv_time, now, acts)`** admits or rejects it ([client.md](../../rlp-core/docs/client.md#ingress-client)):
   - **Rejected:** the sidecar calls **`Ingress::drop_rpc`**, which queues a **503** on **`rpc_queue` EGRESS UPSTREAM**.
   - **Admitted:** **`Ingress::push`** holds the `RPCMessage`, and `State::apply` sends the Credit Request the core emitted, if any.
5. After the loop, **`forward(EGRESS, UPSTREAM)`** flushes the queued responses, 503s included.

The ingress needs **`routing.slo`** and **`routing.priority`** for its service; `config_to_core` checks both.

### Credit Grant → forward

6. `dispatch_rlp_recv` hands the grant to **`Core::on_datagram`**, which releases the head of the core's queue.
7. **`State::apply`** takes the released RPC from **`Ingress::pop(id)`** (FATAL unless it is the head) and forwards it with **`send_sub_request`** ([load_balancing.md](load_balancing.md)).

## Response

Upstream READ → parse → `RPCQueue` → `forward` → `write_http`. On the way out, `State::forward` reports the downstream service time and the end-to-end time to **`Core::on_ingress_response`** (neither for an error response), which steers the admission cap.

---

# Frontend

HTTP/1 on the `ConnectionType::INGRESS` side and gRPC on the `ConnectionType::EGRESS` side.

## Request

Direction `DOWNSTREAM`.

1. READ → `http_read` → the RPC lands in **`RPCQueue`** (HTTP/2 uses nghttp2 callbacks; see Backend).

### `ConnectionType::INGRESS` requests

2. `forward` → `route_request` → `forward_request` → `write_http`.

### `ConnectionType::EGRESS` requests

3. **`State::new_rpcs`** drains **`rpc_queue`** into **`rlp::Core::on_new_rpc`**, which sends the Credit Request and parks the RPC. On a Credit Grant the core emits a **`Release`**, and **`State::apply`** forwards the RPC ([load_balancing.md](load_balancing.md)).

## Response

Same as the ingress response. `State::forward` reports each sub-response to `Core::on_sub_res_in` and each response it sends upstream to `Core::on_full_res_out`.

---

# Backend services

gRPC on both sides; the EGRESS path matches the frontend's.

## nghttp2 callbacks

1. `HTTP2Connection::http_read` drives callbacks.
2. `on_begin_headers_callback` allocates the RPC.
3. `on_header_callback` fills the headers.
4. `on_data_chunk_recv_callback` handles DATA.
5. `frame_recv_callback` detects that the RPC is complete and queues it on **`RPCQueue`**.
6. From there, the same **`forward` / `new_rpcs`** flow as the frontend's EGRESS path.
