# The Request Limit Protocol (RLP)

RLP lets a service receive only as many requests as it can work on. Before a client sends a request downstream, it asks the downstream sidecar for a credit and waits for the grant. The downstream sidecar hands out credits up to a limit that it recomputes from measured service times and round trips. This page covers the messages, the server side and the limits. [client.md](client.md) covers the client side.

## Messages

Three UDP datagrams carry the protocol:

- **Credit Request** (client → server): "I have one request for endpoint E." The client sends one per request. It never batches, retries or times out; servers are assumed not to crash.
- **Credit Grant** (server → client): the request copied back with the grant flag set and one credit. Each Credit Request gets exactly one grant, possibly after a wait in the server's queue. The server never sends an empty grant.
- **Credit Return** (client → server): the grant copied back with byte 1 set to `0x02`. A client returns a credit it will not use; only dynamic fan-out does so (see [client.md](client.md#dynamic-fan-out)).

### Wire format

Every datagram has a 27-byte header followed by the endpoint name, at most 255 bytes in all (`Datagram::bytes`). Integers are big-endian.

| Bytes | Field | Credit Request | Credit Grant |
|---|---|---|---|
| 0 | length | header + name length | copied |
| 1 | type | `0x01` (`0x02` in a Credit Return) | `0x01` |
| 2 | flag | `0x00` | `0x01` |
| 3 | credits requested | always 1; the server aborts otherwise | copied |
| 4 | credits granted | 0 | 1 |
| 5–12 | RPC id (int64) | the client's local id | copied |
| 13 | priority, 0–2 | from the request's `priority` header | copied |
| 14 | fan-out: 1 sequential, 2 parallel, 3 dynamic | the client endpoint's fan-out | copied |
| 15–22 | send time, µs (int64) | the client's steady clock | copied |
| 23–26 | time, µs (int32) | the client's last RTT to this route | time the grant waited in the server's queue |
| 27… | endpoint name | the downstream service | copied |

The client reads bytes 3–4 to validate a grant and byte 14 to pick the fan-out rule. The server addresses every grant to the source address of its request, and the client sends a Credit Return to the address the grant came from.

## Active requests

The server limits **active** requests: requests whose thread is running in the local service, as opposed to waiting on a downstream call. The core counts them per endpoint (`CreditQueue::in_flight_`) and for the whole pod (`total_in_flight_`).

| The count goes up when | The count goes down when |
|---|---|
| a grant leaves the server | a sequential sub-request is granted (the parent now waits on it) |
| a sub-response comes back (`on_sub_res_in`; for parallel fan-out, only the first) | the last parallel branch, or the dynamic fan-out's last grant, comes in |
| | the response leaves for upstream (`on_full_res_out`) |
| | a Credit Return arrives |

The service is assumed synchronous: a thread that calls downstream sleeps until the answer arrives, so the parent stops counting while it waits.

## Server side

![One sequential call](img/sequence.svg)

1. `on_datagram` checks the length byte and dispatches on bytes 1–2. An unknown type aborts.
2. `on_credit_request` checks bytes 3 and 13 and that the piggybacked RTT is not negative, feeds that RTT to `update_limits`, and builds the grant.
3. The grant joins the `CreditQueue` with its enqueue time, and `send_grant` tries to send one grant.
4. When a grant leaves, `send_grant` overwrites bytes 23–26 with the time it spent in the queue.

Every decrement of the active count also calls `send_grant`, so each freed slot lets one queued grant out. `send_grant` sends at most one grant per event: when `update_limits` raises a limit, the backlog drains one grant per later Credit Request or decrement, not all at once.

### The credit queue

The `CreditQueue` keeps one FIFO per endpoint at each of the three priority levels. `pop` serves the levels by weighted round robin: 16 grants from priority 0, then 4 from priority 1, then 1 from priority 2, skipping a level that has nothing eligible. Within a level it round-robins over the endpoints. A grant is eligible only while its endpoint is under its limit and the pod is under the global limit; sending it raises both counts.

### Limits

`cpu_count` is required, and so is `over_commitment` on a leaf: without them the starting limits go negative, nothing is granted, and the first `update_limits` aborts.

Each endpoint starts at `2 × cpu_count + extra_limit`. The global limit starts unlimited on a pod that calls downstream. On a leaf it starts at `max + (sum − max) × over_commitment`, over the endpoint limits.

`update_limits` runs on every Credit Request. It folds the piggybacked RTT into the endpoint's upstream RTT average (an `Ema` with α = 0.01) and recomputes the limit on every 200th sample:

- **Local time:** the endpoint's upstream service time minus the time it waits downstream. Each downstream contributes its service time plus its wait for a credit, combined by fan-out: summed for sequential, the maximum for parallel, the minimum for dynamic.
- **Network term:** the upstream RTT plus the downstream RTTs of this endpoint's own routes, summed for sequential and the maximum otherwise.
- **Limit:** `mult = max(ceil(network / local), 1)` (1 when local ≤ 0 or the ratio overflows int32), then `limit = (mult + 1) × cpu_count + extra_limit`, plus one per downstream unless the fan-out is dynamic.
- A leaf then recomputes its global limit with the same formula as at start.

The idea: enough credits to keep `cpu_count` cores busy while a credit spends `network / local` service times in transit.

## RTT measurement

The client stamps bytes 15–22 when it builds a Credit Request, and the server copies them into the grant. When the grant arrives, the client computes:

- **total** = now − bytes 15–22;
- **RTT** = total − bytes 23–26, the round trip without the server's queueing.

The client aborts if the RTT is not positive. It folds the RTT into the route's downstream RTT average and piggybacks the latest value in bytes 23–26 of its next Credit Request to that route; the first Credit Request on a route carries 0. The server's `update_limits` reads it there. Both ends use their own steady clock: the client compares only its own stamps, and the server measures only its own queue.
