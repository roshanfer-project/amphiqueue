# Sidecar

C++ HTTP sidecar that implements Roshanfer and AmphiQueue. Each service pod runs one; a dedicated ingress pod runs another at the cluster edge. Sidecars exchange credits over UDP with the Request Limit Protocol (RLP) to admit, queue, and route requests. The sidecar uses io_uring and reads a YAML config.

## Build and test

Needs Clang 18 with `libc++-18-dev` and `libc++abi-18-dev`. `external/setup_deps.sh` builds glog, googletest, yaml-cpp, and a static liburing on first configure.

```bash
./build.sh release      # or: debug
./test.sh               # build, then run the gtest suite with ctest
```

Set `SIDECAR_ENABLE_METRICS=1` at build time to compile in per-thread metrics, served at `127.0.0.1:5000+i/dump`. The benchmarks build the container image from `Dockerfile` (`ubuntu:noble`).

## Layout

```text
sidecar/
├── src/                       event loop, ingress and agent, RLP, HTTP handling
├── include/                   headers for the same
├── tests/                     unit tests (gtest)
├── docs/                      design notes (below)
├── external/                  third-party dependencies
├── build.sh                   CMake wrapper (release / debug)
├── test.sh                    build, then run ctest
└── Dockerfile                 ubuntu:noble image
```

## Design notes

| Document | Topic |
| --- | --- |
| [rpc_flow.md](docs/rpc_flow.md) | How a request moves through ingress and agent sidecars |
| [rlp_logic.md](docs/rlp_logic.md) | Request Limit Protocol: messages and limits |
| [udp_rlp_internals.md](docs/udp_rlp_internals.md) | RLP over UDP: sockets, io_uring, buffers |
| [load_balancing.md](docs/load_balancing.md) | Replica selection and late binding |
| [rpc_ids.md](docs/rpc_ids.md) | RPC ids and egress-to-ingress mapping |
| [rtt.md](docs/rtt.md) | RTT measurement on RLP messages |
| [adding_headers.md](docs/adding_headers.md) | Injecting headers into HTTP/1 and gRPC requests |
| [coding_standards.md](docs/coding_standards.md), [faq.md](docs/faq.md) | Coding rules and known issues |
