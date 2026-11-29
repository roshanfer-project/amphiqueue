# Request Limit Protocol (RLP) / UDP RTT measurement

All times are **microseconds** (`steady_clock`). The RLP header is **27 bytes** plus the service name; byte `[2]` is `0x00` for a Credit Request and `0x01` for a Credit Grant. Byte `[14]` is fanout type (not used for RTT).

## Client → server (Credit Request)

- **Bytes 15–22:** Send time when the client builds the Credit Request (`rlp::Core::request_credit` on mesh pods, `State::send_credit_request` on the ingress). Same clock is used when the Credit Grant is received.
- **Bytes 23–26:** Piggyback `last_rtt_us` from the client’s **previous** credit measurement (signed, big-endian). The **server** (`rlp::Core::on_credit_request`, `benchmarks/rlp-core`) reads this for `update_limits`; it is **not** queue dwell.

## Server Credit Grant

1. `rlp::Core::on_credit_request` builds a Credit Grant (copy of the request) and pushes it on the core's `CreditQueue` with the time it entered.
2. When the Credit Grant is actually sent, `rlp::Core::send_grant` sets **bytes 23–26** to **credit-queue dwell**: `now − enqueued` (time spent in `CreditQueue` only). This **replaces** the copied piggyback from the request on the wire.
3. Bytes **15–22** stay the **client’s** send stamp from the original Credit Request (echoed by the copy).

## Client (`rlp::Core::on_grant`; the ingress's `credit_post_process`)

- **Total elapsed:** `now_us −` bytes **15–22** (client-local round-trip until the Credit Grant is processed).
- **Queue dwell:** bytes **23–26** (unsigned decode); written by the server on the **Credit Grant** only.
- **Stored RTT:** `total − queueing_time` (approx. total time minus server credit-queue wait). Used for `last_rtt_us` and the next Credit Request’s piggyback.

## Limits

`update_limits` still uses the piggyback on **incoming Credit Requests** (bytes 23–26 on **requests**), then applies its own scaling; that path is independent of the dwell field on **Credit Grants**.
