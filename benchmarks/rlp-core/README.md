# RLP-core

RLP-core makes every credit decision of the Request Limit Protocol, in plain C++ with no I/O. A host (today the sidecar) reports each event by calling a handler with the current time; the core answers by filling a caller-owned `Actions` with datagrams to send and, at most, one request to release. The core never opens a socket, reads a clock to decide, or logs. It depends only on the standard library, plus `../libs/metrics.h` when built with `SIDECAR_METRICS`.

## Files

| Path | Contents |
|---|---|
| `include/rlp_core.h` | the API (`Core`, `CoreConfig`, `Actions`) and the `CreditQueue` |
| `include/estimators.h` | `Ema`, `TimeWeightedMean`, `SmoothedQuantileEstimator`, `RLP_CHECK` |
| `src/rlp_core.cc` | the server, the mesh client and the ingress client |
| `tests/rlp_core_test.cc` | unit tests, including the no-allocation checks; they build and run under the sidecar's `ctest` |

## Docs

- [protocol.md](docs/protocol.md): the messages and their wire format, active requests, the credit queue, the limits and RTT measurement.
- [client.md](docs/client.md): replica binding, the mesh client's fan-out rules, the ingress client's admission and AIMD cap.
- [sidecar-interface.md](docs/sidecar-interface.md): which sidecar event calls which handler, and how the sidecar applies `Actions`.
- [memory.md](docs/memory.md): how the handlers avoid the heap in steady state.

The diagrams in `docs/img` come from `docs/img/gen_svgs.py`; run `python3 gen_svgs.py` there after editing it.
