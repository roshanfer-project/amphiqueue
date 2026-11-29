# The credit client

Before any sub-request leaves a pod, the core asks a downstream replica for a credit and parks the request until the grant arrives. Mesh pods do this for each call their app makes. The ingress does it for each client request it has admitted. Both paths share the replica binding below. [protocol.md](protocol.md) describes the messages and the server side.

## Replica binding

The core picks the replica when the Credit Request leaves, not when the grant comes back. Each route keeps:
- `waiting[replica]`: credits requested from that replica and not yet used, which includes dynamic fan-out's held grants;
- `bindings`: request id → replica.

`bind(route, id)` picks the replica with the fewest outstanding Credit Requests, breaks ties uniformly at random with the core's `mt19937_64` (seeded from `CoreConfig::seed`), stores the binding and raises the count. `unbind(route, id)` runs when the grant arrives or a held credit is returned; it drops the binding, lowers the count and returns the replica. A `Release` carries that replica, and the sidecar sends the request on any idle connection to it:

![The core picks the replica; the sidecar picks the connection](img/two-level.svg)

The pick scans the route's replicas, O(R) with R small. Bindings are keyed by id; dynamic fan-out binds the same id on several routes, but each route has its own map.

## Mesh client

### Sub-request lifecycle

![Sub-request states](img/subrequest-states.svg)

1. **`on_new_rpc`** binds a replica, emits the Credit Request, and parks the sub-request on its route's ppm queue. The queue is ordered by arrival time, or by the `deadline` header under EDF.
2. **`on_grant`** checks the grant, samples the RTT ([protocol.md](protocol.md#rtt-measurement)), and releases at most one sub-request according to the fan-out byte (a dynamic grant other than the last releases nothing). The `Release` names the sub-request's id, its route, and the replica that granted the credit. Releasing it also samples the sub-request's wait for a credit.
3. **`on_sub_res_in`** samples the downstream service time and counts the parent active again.
4. **`on_full_res_out`** samples the upstream service time, counts the parent inactive, and forgets it.

The parent of a sub-request is the high 32 bits of its id. The core keeps one `Parent` entry for each: its endpoint, and how many grants (`req`) and responses (`res`) its branches have seen.

### Fan-out rules

- **Sequential.** By default (`LateBinding::OFF`), the grant releases the sub-request it was asked for. With late binding (FCFS or EDF), it releases the head of the route's queue instead: the oldest sub-request, or the one closest to its deadline. In both cases the credit's own binding is unbound. The released sub-request's parent then counts as inactive, since it waits on the call.
- **Parallel.** Each branch's grant releases that branch. The parent counts as inactive only after the last branch's grant, and active again from the first sub-response.
- **Dynamic.** See below.

**Late binding needs routes with one kind of caller.** A route has one ppm queue, shared by every endpoint on the pod that calls it. With late binding, a sequential grant pops the head, which could be a parallel or dynamic sub-request; that sub-request would leave on the wrong credit, and its own grant would find it gone. The core therefore refuses to start when late binding is on and a route is called by both sequential and fan-out endpoints.

### Dynamic fan-out

A dynamic endpoint calls one of several downstreams, and only the app knows which. The core asks every downstream for a credit, waits for all of them, spends the credit of the route the app chose (`Parent::dyn_route`), and returns the others.

Example: RPC 7 targets Y, and the endpoint's downstreams are X, Y and Z.

![Dynamic fan-out](img/dfanout.svg)

The returns are held (`held_`) until the last grant arrives, so the parent's credits all resolve in one call.

## Ingress client

An ingress thread has one route (its ingress service), stamps one priority on every Credit Request, and admits client requests up to a cap that AIMD steers toward the SLO.

### Admission and credits

- **`on_ingress_request`** rejects the request when the queue already holds `cap` requests; the sidecar answers it with a 503. With `lb_mode`, every request gets in. An admitted id joins the core's FIFO.
- The core then asks for credits for the queued ids that have none yet. By default it keeps one Credit Request outstanding; with `concurrent_requests`, it sends one per queued id. Each binds the least-waiting replica.
- **A grant releases the head of the FIFO**, whichever id the credit was requested for (late binding). It unbinds the credit's own binding, so the head goes to the replica that granted. The core then asks for the next credit.
- A grant can never find the queue empty, because the core asks only for queued ids. If it does, the core aborts.

### AIMD cap

**`on_ingress_response`** takes the response's downstream service time and end-to-end time; an error response passes neither. The e2e time feeds a `SmoothedQuantileEstimator`. That estimator takes the p99 of each batch of 100 samples, or of whatever arrived within 200 ms, and folds it into an EMA with α = 0.5. Each flush runs `aimd`, with `err = (p99 − slo) / slo`:

| Condition (default) | Action |
|---|---|
| `err > aimd_err_d` (−0.05): near or over the SLO | `cap = ceil(cap / aimd_adj_d)` (1.5) |
| `err < aimd_err_i` (−0.3), and the queue averaged ≥ 0.8 × cap | `cap += ceil(−err × aimd_adj_i)` (1.0) |
| `err < aimd_err_i`, the queue was emptier, and `cap > safe_multiply × concurrency` (2.0) | `cap = max(safe_multiply × concurrency, ceil(cap / aimd_adj_d))`, floored to an integer |
| otherwise | no change |

The cap starts at 10 and never drops below 1. Two `TimeWeightedMean`s supply the averages: the queue length, and the downstream concurrency (releases minus responses). Each one averages over the time since it was last read.

## Estimators (`estimators.h`)

| Estimator | Use |
|---|---|
| `Ema` (α = 0.01) | per route: downstream service time, RTT and wait for a credit; per endpoint: upstream service time and RTT. These feed `update_limits`. |
| `SmoothedQuantileEstimator` | the ingress e2e p99 |
| `TimeWeightedMean` | the ingress queue length and downstream concurrency |

Each takes `now` explicitly, so a simulator can drive the core on simulated time. None allocates after construction ([memory.md](memory.md)).
