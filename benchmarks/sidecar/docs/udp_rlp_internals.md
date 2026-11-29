# UDP and RLP internals

This page covers how the sidecar moves RLP datagrams: the socket, io_uring, the buffer pools and the event-loop calls. RLP-core decides what to send; [rlp-core/docs/protocol.md](../../rlp-core/docs/protocol.md) has the messages and their byte layout. [rpc_flow.md](rpc_flow.md) shows when `new_rpcs` runs relative to HTTP handling.

## One RLP UDP socket per thread

`State::sockfd` is created in the `State` constructor (`state.cc`) as `AF_INET` / `SOCK_DGRAM`.
- **Mesh** sidecars **`bind`** it to `ingress_listener_port` with **`SO_REUSEPORT`**. TCP and UDP share that port number; the kernel tells them apart by protocol.
- **The ingress** leaves it **unbound**, so each grant comes back to the ephemeral source port of its Credit Request.

The socket **sends** every datagram the core emits (`State::apply`): Credit Requests, Credit Grants and Credit Returns. It **receives** with multishot `recvmsg`.

## Receive: `dispatch_rlp_recv`

After `handle_multishot_recv`, the event loop calls `State::dispatch_rlp_recv` (`state.cc`). It passes every payload, with its source address, to `rlp::Core::on_datagram`, then calls `apply`. The core validates the header and dispatches on bytes 1–2; it aborts on anything unknown.

## io_uring: receive and send

**Receive (multishot recvmsg + buffer selection)**

- `RingWrapper::prepare_rcvmsg(fd, ud)` issues `io_uring_prep_recvmsg_multishot` on `state.get_sockfd()`, sets `IOSQE_BUFFER_SELECT` and **`sqe->buf_group = 1`**, so the kernel picks buffers from the **UDP** buffer ring, not TCP's group `0` (`ring_wrapper.cc`).
- On completion, `RingWrapper::handle_multishot_recv` parses `io_uring_recvmsg_out`, copies the peer address into `Buffer::set_addr`, skips the name and control regions, moves the UDP payload to the start of `buffer->data`, and calls `set_filled(payload_len)`.

**Send**

- `State::apply` copies each `Datagram` the core emitted into a UDP buffer and calls `RingWrapper::prepare_sendmsg_with_serveraddr(sockfd, ...)` with the datagram's address. `Buffer::prepare_sendmsg(servaddr)` fills `iov` and `msg`, then `io_uring_prep_sendmsg` queues the send (`ring_wrapper.cc`, `buffer.cc`).

## Buffer management

**Two io_uring buffer groups** are registered in `RingWrapper`'s constructor: `bgid 0` for TCP reads, `bgid 1` for UDP. `add_buffer_to_ring(buffer, bgid)` returns a slab after use (`ring_wrapper.cc`).

**UDP buffers** live in `BufferManager::udp_buffer_vector`, each `Buffer(256, index)`. UDP slot indices are offset by `count` from the TCP indices (`buffer_manager.cc`). When a CQE carries `IORING_CQE_F_BUFFER`, the sidecar decodes the buffer index, and `get_udp_buffer_by_index` subtracts `count` to recover the UDP slot.

**Pool behaviour:** in both pools, roughly the first 80% of buffers are marked `is_provided` and go back to the io_uring buffer ring on `free_*`. The rest wait on a free queue and are registered only when allocated (`buffer_manager.cc`).

## `UserData` (per-SQE metadata)

`UserData` (`ring_helper.hpp`) carries `Operation op` and, for sends, the `Buffer` (`set_buffer`). The `UDPType` enum remains on `UserData` for logging; receive dispatch does not use it.

Instances come from `BufferManager::get_user_data()` and go back with `free_user_data` (`buffer_manager.cc`).

**Important:** on an **`Operation::RCVMSG`** completion, `event_loop.cc` does **not** call `free_user_data`. A multishot receive stays armed, and the same `UserData` stays tied to it. The `SENDMSG`, `ACCEPT`, `READ` (when not continuing multishot in error paths), `CONNECT` and `CANCEL` paths return their `UserData` to the pool.

## Event-loop calls

| Event | Trigger | Calls |
|---|---|---|
| New sub-requests | after TCP READ handling | `State::new_rpcs` → `Core::on_new_rpc` (mesh) or `Core::on_ingress_request` (ingress) → `State::apply` sends the Credit Request |
| Inbound datagram | `RCVMSG` on `sockfd` | `handle_multishot_recv` → `dispatch_rlp_recv` → `Core::on_datagram` → `State::apply` sends grants and returns, and forwards a released RPC with `send_sub_request` |
| Sub-response in | EGRESS response forwarded | `Core::on_sub_res_in` (mesh) or `Core::on_ingress_response` (ingress) |
| Response out | INGRESS response forwarded | `Core::on_full_res_out` → `State::apply` sends the next queued grant, if any |

![One sequential call](../../rlp-core/docs/img/sequence.svg)

## Related symbols

- **Buffers:** `BufferManager::get_udp_buffer`, `get_udp_buffer_by_index`, `free_udp_buffer`
- **Ring:** `RingWrapper::prepare_rcvmsg`, `handle_multishot_recv`, `prepare_sendmsg`, `prepare_sendmsg_with_serveraddr`
- **State:** `dispatch_rlp_recv`, `apply`, `new_rpcs`, `send_sub_request`; ingress only: `ingress_requests`
- **Types:** `Operation`, `UserData`, `UDPType` in `ring_helper.hpp`
