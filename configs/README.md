# Configs

What `run_tests.sh` runs. Each directory here pairs with a service graph under `benchmarks/`; `systems.json` defines the systems an experiment can name.

| File | Purpose |
| --- | --- |
| `config.json` | Which graph to run and each API's SLO |
| `experiments.json` | The experiments: system, load, plot type, repeats |
| `merged.yaml` | Optional. Which experiments to overlay in one figure |

`configs/hotel/` and `configs/social/` use the same three files under other names (`config.hotel.json`, `hotel_experiments.json`, …).

A namespace adds a second experiment set next to the default: `--namespace lb` reads `config-lb.json`, `experiments-lb.json`, and `merged-lb.yaml`. For example, the load-balancing experiments for `fanin-lb`, `fanin-lb-scale`, `alibaba-lb`, and `chain-2` live in the `lb` namespace; `python -m exec.namespace list-tests --namespace lb` lists them all.

The top-level [README](../README.md#running-your-own-experiments) explains each file's fields; [exec/README.md](../exec/README.md) has the full schema.

```text
configs/
├── systems.json               every system an experiment can name
├── hotel/                     Hotel Reservation
├── social/                    Social Network
└── tests/
    ├── one-service/           one service; the quickstart example
    ├── fanin-lb/              fan-in with replicated backends
    ├── fanin-lb-scale/        fanin-lb at larger scale
    ├── alibaba-large/         29 services from Alibaba traces
    ├── alibaba-lb/            8 replicated services
    ├── dynamic-large/         dynamic call graph (weighted calls)
    └── …                      other synthetic graphs (chain, fan-out, pfanout, leaf, …)
```
