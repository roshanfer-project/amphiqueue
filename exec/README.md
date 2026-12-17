# Exec

The orchestrator behind `run_tests.sh`. For each benchmark it tunes, deploys, runs, collects, and plots:

1. **Partition** the hosts: the first `NUM_GENERATORS` run the load generator, the rest form the Kubernetes cluster.
2. **Tune** systems that have a tuner (Rajomon), or load cached parameters.
3. **Deploy** each system once per benchmark.
4. **Run** `rwg` on the generator nodes for every load step and repeat.
5. **Collect** logs and metrics to the control machine, then plot.

```text
exec/
├── executor.py                main loop: tune, deploy, run, collect
├── runner.py                  deploy a system, run rwg, tear down
├── collector.py, extractor.py pull logs; parse rwg CSV into JSON
├── infra.py                   hosts file, provisioning, K3s helpers
├── config.py, models.py       config.json and experiment dataclasses
├── systems.py                 load and validate configs/systems.json
├── namespace.py               resolve config files per namespace
├── cloudlab_hosts.py          CloudLab manifest.xml → hosts file
├── *_tuner.py                 system tuners (tuner_template.py to start a new one)
├── plot_runner.py             per-repeat and per-experiment plots
├── merged_plot_runner.py      overlay plots across systems (merged.yaml)
├── merge_plot_pdfs.py         combine PDFs into all_tests_plots.pdf
├── report.py, timings.py      run report and wall-clock timings
└── plots/                     plotting library (see plots/README.md)
```

## Running the executor directly

`run_tests.sh` is the usual entry point. To run one config by hand:

```bash
python -m exec.executor \
  --experiments-file configs/tests/one-service/experiments.json \
  --config configs/tests/one-service/config.json \
  --num-generators 1
```

| Option | Effect |
| --- | --- |
| `--num-generators N` | Required. The first N hosts run `rwg`. |
| `--hosts-file PATH` | Override `hosts_file` from the config. |
| `--only-types T1,T2` | Run only these experiment types. |
| `--only-names N1,N2` | Run only these experiments. |
| `--name-contains S` | Run experiments whose name contains `S`. |
| `--only-system S1,S2` | Run only these systems. |
| `--only-num-apis N1,N2` | Run only experiments with these API counts. |
| `--shared-generator` | Allow fewer generators than APIs (round-robin). |
| `--metrics` | Build sidecars with in-memory metrics; collect and plot them. |
| `--debug` | Deploy `roshanfer` / `amphiqueue*` with `deploy.sh debug`. |

Experiment names are `{type}-{bench}-{system}`, or `{type}-{bench}-{N}-{system}` when the experiment drives N > 1 APIs, e.g. `latency-vs-throughput-one-service-roshanfer`.

## Config (`config.json`)

```json
{
  "experiment_index": "001",
  "bench": "tests/one-service",
  "slos": { "f1": "20" }
}
```

Optional keys: `hosts_file` (default `hosts.txt`), `post_deploy_wait_sec`, and `tuner` (see [Tuning](#tuning)). The caller sets the output directory with `--output-base-dir`.

## Experiment load schema

Each entry in `experiments.json` tells `rwg` which rates to send. `rwg` plays a list of rate phases per API.

| Style | Set by | Per-API `api_loads` |
| --- | --- | --- |
| Simple | `load_mode` omitted | Not used; `loads`, `base_rate`, `duration_sec` apply to every API |
| Sweep | `load_mode: "sweep"` | Required: `api_loads.<api>.loads` for every API |
| Phases | `load_mode: "phases"` | Required: `api_loads.<api>.phases` for every API |

**Simple and sweep** give each load step two phases: a warmup of `warmup_duration_sec` (default 2) at `base_rate`, then `duration_sec` at the step's rate. Without `base_rate`, the warmup runs at the step's rate. The separate `warmup` field is passed to `rwg parse`.

```json
{
  "loads": { "start": 1600, "end": 1600, "step": 1000 },
  "base_rate": 1000,
  "duration_sec": 15,
  "apis": ["f1", "f2"]
}
```

**Sweep** gives each API its own range. All ranges must have the same number of steps; units are named `{experiment}-rate-{N}`, N being the highest rate at that step. `api_loads.<api>.base_rate` overrides the warmup rate per API.

```json
{
  "load_mode": "sweep",
  "base_rate": 1000,
  "duration_sec": 15,
  "apis": ["f1", "f2"],
  "api_loads": {
    "f1": { "loads": { "start": 1600, "end": 2000, "step": 200 } },
    "f2": { "loads": { "start": 800, "end": 1200, "step": 200 } }
  }
}
```

**Phases** runs one unit with an arbitrary profile per API, e.g. a load spike. Top-level `loads`, `base_rate`, and `duration_sec` are ignored.

```json
{
  "load_mode": "phases",
  "apis": ["f1"],
  "api_loads": {
    "f1": { "phases": [
      { "rate": 1000, "duration_sec": 10 },
      { "rate": 3000, "duration_sec": 5 },
      { "rate": 1000, "duration_sec": 10 }
    ]}
  }
}
```

With `load_mode` set, every API in `apis` needs an `api_loads` entry, unknown keys in `api_loads` are errors, and each API needs at least one phase.

## Config namespaces

A namespace keeps an alternate experiment set next to the default files. `--namespace <ns>` runs a suite only if both its config and experiments files exist; the merged-plot file is optional.

| Suite | Default | Namespace `<ns>` |
| --- | --- | --- |
| `configs/tests/<name>/` | `config.json`, `experiments.json`, `merged.yaml` | `config-<ns>.json`, `experiments-<ns>.json`, `merged-<ns>.yaml` |
| `configs/hotel/` | `config.hotel.json`, `hotel_experiments.json`, `merged.yaml` | `config.hotel-<ns>.json`, `hotel_experiments-<ns>.json`, `merged-<ns>.yaml` |
| `configs/social/` | `config.social.json`, `social_experiments.json`, `merged_social.yaml` | `config.social-<ns>.json`, `social_experiments-<ns>.json`, `merged_social-<ns>.yaml` |

```bash
python -m exec.namespace list-tests --namespace lb
```

Each run records its namespace in `exp_runs_test/<run_id>/.namespace`, which `scripts/regenerate_run_plots.sh` reads.

## Hosts

The executor reads hosts from a text file, one `user@host` per line (`#` starts a comment). The first `NUM_GENERATORS` lines are generators; the rest are Kubernetes nodes.

- **Local mode** (`REQUIRE_REMOTE=0`): the repository's `hosts.txt`.
- **Remote mode** (`--remote`): `run_tests.sh` converts the CloudLab `manifest.xml` into `exp_runs_test/<run_id>/cloudlab_hosts.txt`. With `CONTROL_ON_CLUSTER=1` it drops node0, the control machine.

To convert a manifest by hand:

```bash
python -m exec.cloudlab_hosts --manifest ./manifest.xml -o ./cloudlab_hosts.txt [--user YOUR_USERNAME]
```

Pass `--user` when several users share the experiment. Hosts keep the manifest's `<node>` order. `cloudlab_enter.sh` writes `manifest.xml` on first entry; `scripts/fetch_manifest.sh` refreshes it after nodes change. [docs/execution-modes.md](../docs/execution-modes.md) compares the modes.

## Provisioning

`benchmarks/provisioning/provision.sh` runs before each benchmark and is idempotent. On every host it clones this repository from its `origin` URL, on the control machine's current branch, into `~/amphiqueue`, builds `rwg` at the pinned commit, and writes the marker `~/.amphiqueue_provisioned`. A host on another branch or origin is wiped and recloned; a host behind `origin/<branch>` is pulled.

`--remote-clean` deletes the marker on every host and runs `benchmarks/k8s/delete.sh` on the Kubernetes nodes. Alone it resets the cluster and exits; with `--remote` it resets, then runs.

## Images

`SKIP_BUILD=1` deploys the images already in `REGISTRY`. `SKIP_BUILD=0` builds and pushes them from this working tree. `IMAGE_TAG` fixes the tag; leave it empty to tag images with a hash of the run directory. `./scripts/build.sh --bench <name> [--tag <tag>]` populates the registry by hand.

## Tuning

Before deploying a system, the executor looks for a module `exec/<system>_tuner.py` (dashes become underscores; `rajomon-lb` uses `rajomon_tuner.py`) and takes parameters from the first of:

1. the run cache, `exp-<id>/tuning/<system>/best_params.json`;
2. the suite cache, `tuning/<system>/best_params.json` next to the config file (e.g. `configs/tests/fanin-lb/tuning/rajomon-lb/`);
3. a live tuning run.

To add a tuner, copy `tuner_template.py` to `exec/<system>_tuner.py` and implement `optimize_system`.

**Rajomon** (`rajomon_tuner.py`, also used for `rajomon-lb`) runs Bayesian optimization. The config's `tuner` object sets `tune_api`, the entry API every trial drives (required except for Hotel and Social), and optional integer knobs: `initial_point`, `n_iter`, `maximum_goodput`, `tuner_base`, `tuner_rate`, `trial_duration_sec`, `trial_warmup_sec`, `trial_cooldown_sec`, `trial_collector_freq`.

```json
"tuner": { "tune_api": "f1", "tuner_base": 200, "tuner_rate": 2000, "trial_duration_sec": 15 }
```

Standalone:

```bash
python -m exec.rajomon_tuner --config configs/tests/fanin-lb/config-lb.json \
  --system rajomon-lb --bench tests/fanin-lb --output tuning.json
```

## Merged plots

`merged.yaml` overlays several experiments in one figure. `run_tests.sh` draws them after each benchmark; to draw them by hand:

```bash
python -m exec.merged_plot_runner \
  --merged-config configs/tests/one-service/merged.yaml \
  --experiments-file configs/tests/one-service/experiments.json \
  --config configs/tests/one-service/config.json \
  --experiments-root exp_runs --output-dir merged_plots --experiment-index 001
```

## Output layout

Each benchmark run writes `exp-<index>/` under the output directory:

| Path | Contents |
| --- | --- |
| `run_summary.csv`, `run_summary.jsonl` | Status and path of every repeat |
| `timings.json` | Wall-clock time per phase |
| `tuning/<system>/best_params.json` | Tuned parameters |
| `<experiment>/<unit>/repeat_NNN/output/` | `overall-<api>.json` (totals), `realtime-<api>.csv` (per interval) |
| `<experiment>/<unit>/repeat_NNN/metrics/` | Metrics JSON for plotting |
| `<experiment>/<unit>/repeat_NNN/raw/` | Service and sidecar logs, `rwg` output, `run_details.json` |

## Two clusters from one machine

Each git worktree has its own `benchmarks/k8s/kubeconfig`, and `init_env.sh` points `KUBECONFIG` at it, so two worktrees can each manage their own cluster. `run_tests.sh` holds one lock per machine (`/tmp/amphiqueue-run_tests.lock`), so their runs take turns:

```bash
git worktree add ../amphiqueue-dev dev
```
