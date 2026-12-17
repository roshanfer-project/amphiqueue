# Benchmarks

Microservice benchmarks, the sidecar, and the scripts that build a cluster for them.

```text
benchmarks/
├── tests/                     generated graphs (one-service, chain-2, fanin-lb, alibaba-large, …)
├── hotel/                     Hotel Reservation (from DeathStarBench)
├── social/                    Social Network (from DeathStarBench)
├── callgraph-framework/       generator: callgraph.json → Go services + K8s manifests
├── sidecar/                   C++ sidecar implementing Roshanfer and AmphiQueue
├── k8s/                       K3s create / reset / delete
├── provisioning/              host bootstrap over SSH: packages, Go, checkout, rwg build
└── common/                    rwg_phases.sh, the load-phase wrapper shared by benchmarks
```

Every generated benchmark has the same files: `callgraph.json`, `services/`, `k8s/`, `build.sh`, `deploy.sh`, `destroy.sh`, `run.sh`, and `collect_logs.sh`. Regenerate all of them with `tests/generate_all.sh`.

## Baseline tuning

- **Rajomon:** Bayesian optimization, as its authors suggest (`exec/rajomon_tuner.py`).
- **DAGOR:** its authors give no tuning procedure, so we tuned each benchmark by hand (the `dagor` section of `callgraph.json`).
