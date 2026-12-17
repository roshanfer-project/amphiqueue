# AmphiQueue

AmphiQueue is a sidecar load balancer for microservices. Each service replica runs a C++ sidecar proxy; the proxies route every request to the replica with the fewest waiting requests and can hold requests until a replica frees up (late binding, FCFS or EDF).

This repository holds AmphiQueue and everything needed to evaluate it on a real cluster:

- the sidecar proxy,
- a generator that turns a JSON call graph into a runnable Go microservice benchmark,
- baselines (Kubernetes Services, and gRPC-client P2C and round robin behind an Envoy ingress, among others),
- an open-loop load generator,
- an orchestrator that provisions the cluster, deploys each system, drives load, collects results, and plots them.

It accompanies the NSDI '27 paper *AmphiQueue: Microservices Need Their Own Load Balancer Too!* ([citation](#citation)).

The README has two parts:

1. **[Quickstart](#quickstart)**: create a CloudLab cluster and run a first experiment end to end.
2. **[Running your own experiments](#running-your-own-experiments)**: define a service graph, pick the systems to compare, describe the load, and run it.

## Repository layout

```text
amphiqueue/
├── run_tests.sh               entry point: run benchmarks end to end
├── init_env.sh                Python venv + KUBECONFIG
├── config.env.example         copy to config.env
├── exec/                      orchestrator: provision, deploy, load, collect, plot
├── configs/                   what to run: config + experiment list per benchmark
│   └── systems.json           every system an experiment can name
├── benchmarks/                service graphs and cluster scripts
│   ├── tests/                 generated graphs (synthetic, Alibaba traces)
│   ├── hotel/, social/        Hotel Reservation, Social Network
│   ├── callgraph-framework/   generator: callgraph.json → Go services + K8s manifests
│   ├── sidecar/               C++ sidecar implementing Roshanfer and AmphiQueue
│   ├── k8s/                   K3s create / reset / delete
│   └── provisioning/          host bootstrap over SSH
├── rwg/                       submodule: open-loop HTTP/1.1 load generator
├── scripts/                   CloudLab enter / leave / fetch, kernel pinning, builds
└── docs/execution-modes.md    other ways to run: external control machine, own hosts
```

---

# Quickstart

This part creates the reference cluster on CloudLab, sets up the control node, and runs a short experiment. It takes about 30 minutes, most of it waiting for CloudLab and for the first provisioning.

## Machines

| Role | Where | Purpose |
| --- | --- | --- |
| **Local machine** | your machine | A clone of this repository. Enters and leaves the control node and downloads results. |
| **Control** | CloudLab `node0` | A clone of this repository. Runs experiments, collects logs, plots. |
| **Generator** | 3 CloudLab nodes | Run `rwg`, the load generator. Not part of Kubernetes. |
| **Workload** | 22 CloudLab nodes | Kubernetes (K3s) nodes that run the services and their sidecars. |

```mermaid
flowchart LR
  LocalMachine["Local machine"]
  subgraph cloudlab [CloudLab cluster]
    Control["Control node0"]
    Gens["3 generators: rwg"]
    Work["22 workload nodes: K3s + services"]
  end
  LocalMachine -->|"cloudlab_enter.sh: SSH + tmux"| Control
  Control -->|"cloudlab_leave.sh: detach"| LocalMachine
  LocalMachine -->|"cloudlab_fetch.sh: rsync"| Control
  Control -->|"SSH + kubeconfig"| Work
  Control -->|"SSH: start rwg"| Gens
  Gens -->|"HTTP"| Work
```

> [!IMPORTANT]
> A cluster runs one experiment at a time.

## Reference environment

| Item | Value |
| --- | --- |
| CloudLab profile | [PortalProfiles/small-lan](https://www.cloudlab.us/p/PortalProfiles/small-lan) |
| Parameter set | [reference cluster parameters](https://www.cloudlab.us/p/PortalProfiles/small-lan&rerun_paramset=f369c1b9-2eff-425f-b5ce-d7493a17fd76) |
| Hardware | CloudLab `c220g2` |
| Roles | 1 control, 3 generators, 22 workload nodes |
| OS / kernel | Ubuntu 24.04, kernel `6.8.0-117-generic` |
| Cluster | K3s |
| Python | 3.12 |
| Images | Docker Hub `farzad1132/*:latest`, deployed with `SKIP_BUILD=1` (no local build) |

We have not tested other hardware types or node counts. [Running your own experiments](#other-clusters) explains how to use a different set of machines.

> [!NOTE]
> The scripts install everything else (K3s, sidecar, Python venv, `rwg`, host packages, container images) during the first `./run_tests.sh`.

## Setup

Each step says **where** to run it, **what** it does, and **what to expect**.

### 1. Add an SSH key to GitHub and CloudLab

**Where:** local machine and browser.

**What:** if you have no OpenSSH key on the local machine, create one:

```bash
ssh-keygen -t ed25519 -f ~/.ssh/id_ed25519 -N ""
```

Add the **same** public key to:

- GitHub: [SSH keys](https://github.com/settings/keys)
- CloudLab portal: [My Account](https://www.cloudlab.us/) → SSH Keys

`cloudlab_enter.sh` copies this key to the control node. The control node then uses it to clone from GitHub and to SSH into the other nodes, so a different key on each site breaks one of those paths.

**Expected:** GitHub and CloudLab both list the key.

### 2. Create the CloudLab cluster

**Where:** browser, [CloudLab portal](https://www.cloudlab.us/). You need an account in a CloudLab project that can create experiments.

**What:**

1. Open the [reference cluster parameters](https://www.cloudlab.us/p/PortalProfiles/small-lan&rerun_paramset=f369c1b9-2eff-425f-b5ce-d7493a17fd76).
2. Instantiate. Fill in only what CloudLab asks for: your **Project** and a **Name**.

> [!IMPORTANT]
> CloudLab reserves an experiment for **16 hours by default**. Extend it from the portal before it expires if you need longer.

**When to proceed:** the experiment status is **Ready** and **all 26 nodes** are Ready. Note the **Name** and **Project**; later steps pass them as `--name` and `--project`.

### 3. Clone on the local machine

**Where:** local machine.

```bash
git clone --recurse-submodules -b main git@github.com:roshanfer-project/amphiqueue.git
cd amphiqueue
```

**Expected:** `scripts/cloudlab_enter.sh` exists and the `rwg` submodule directory is populated.

### 4. Enter the control node

**Where:** local machine, inside the clone.

**What:** SSH to `node0`, clone the repository into `~/amphiqueue`, and attach the tmux session `amphiqueue`.

```bash
./scripts/cloudlab_enter.sh --name NAME --project PROJECT --user USER
# default --url wisc.cloudlab.us
```

`NAME` and `PROJECT` come from the CloudLab experiment page; `USER` is your CloudLab username.

**Expected:** tmux session `amphiqueue`, working directory `~/amphiqueue`.

New tmux panes don't inherit `KUBECONFIG`. `cloudlab_enter.sh` sets up direnv, so `kubectl` works in any pane inside `~/amphiqueue`; otherwise run `source ./init_env.sh`.

### 5. Configure once

**Where:** control node.

```bash
cp config.env.example config.env
```

Set `CLOUDLAB_USER` in `config.env` to your CloudLab username. Keep `NUM_GENERATORS=3` for the reference cluster; `run_tests.sh` reads the generator count only from this key.

**Expected:** `config.env` sets `CLOUDLAB_USER` and `NUM_GENERATORS`.

### 6. Pin the Ubuntu kernel

**Where:** control node.

**What:** Ubuntu 24.04's latest kernel, `6.8.0-138-generic`, has a [bug](https://bugs.launchpad.net/ubuntu/+source/linux/+bug/2162843) that stops the sidecar from registering `io_uring`. This script pins every host to `6.8.0-117-generic`:

```bash
./scripts/pin_k8s_kernel.sh --kernel 6.8.0-117-generic
```

**Expected:** `All checks passed: 6.8.0-117-generic`, in under 10 minutes.

### 7. Run a first experiment

**Where:** control node.

**What:** `./run_tests.sh` provisions the hosts, creates the K3s cluster, deploys the services, drives load, collects results, and plots them. This run sends a constant load to a single-service graph:

```bash
./run_tests.sh --remote \
  --bench one-service \
  --type latency-and-rate-vs-time --num-apis 1 \
  --comment quickstart
```

- `--bench one-service`: the graph in `benchmarks/tests/one-service/` with the config in `configs/tests/one-service/`.
- `--type` and `--num-apis`: keep only the matching entries of `configs/tests/one-service/experiments.json`.
- `--comment`: appended to the output directory name.

Those filters select this entry, a 15-second run of API `f1` at 5000 requests per second, repeated twice:

```json
{
    "type": "latency-and-rate-vs-time",
    "loads": { "start": 5000, "end": 5000, "step": 1000 },
    "duration_sec": 15,
    "apis": ["f1"],
    "system": "roshanfer",
    "repeat": 2
}
```

The `roshanfer` system runs the sidecar in Roshanfer mode; the same sidecar implements both Roshanfer and AmphiQueue. [Running your own experiments](#running-your-own-experiments) shows how to run the AmphiQueue variants (`amphiqueue`, `amphiqueue-fcfs`, `amphiqueue-edf`).

**Expected:** `Run directory: exp_runs_test/<id>_quickstart/`, then `All hosts provisioned successfully.`, then K3s setup, then plots under `exp_runs_test/<id>_quickstart/plots/one-service/`. This takes under 10 minutes.

If a step fails (CloudLab nodes sometimes lose network access while installing packages), rerun the same command. Each run writes to its own directory. See [Troubleshooting](#troubleshooting).

### 8. Inspect the output

**Where:** control node.

```bash
cat exp_runs_test/*_quickstart/one-service/exp-one-service/run_summary.csv
ls exp_runs_test/*_quickstart/plots/one-service/
```

- `run_summary.csv`: status and output path of each repeat.
- `…/repeat_00N/output/overall-f1.json`: totals for the repeat (goodput, SLO violations, drops, errors).
- `…/repeat_00N/output/realtime-f1.csv`: rate and latency per interval, the source of the plots.
- `plots/one-service/…/rate_vs_time_repeat_00N.pdf`: goodput, SLO violations, drops and errors over time.
- `plots/one-service/…/latency_vs_time_repeat_00N.pdf`: P50 and P99 latency over time.

### 9. Leave the control node

**Where:** control node, inside tmux.

```bash
./scripts/cloudlab_leave.sh
# or Ctrl-b d
```

**Expected:** you are back on the local machine; the tmux session keeps running on `node0`. The same `cloudlab_enter.sh` command reattaches.

### 10. Download results

**Where:** local machine, inside the clone.

```bash
./scripts/cloudlab_fetch.sh --name NAME --project PROJECT --user USER
# then open exp_runs_test/*_quickstart/plots/one-service/
# or the merged PDF: exp_runs_test/*_quickstart/plots/all_tests_plots.pdf
```

`--list` prints the run directories on the control node, `--run RUN_ID` copies one run, and `--plots-only` skips raw data.

---

# Running your own experiments

An experiment compares systems on a service graph under a load you describe. You need up to four files, and only the first is new when you reuse an existing graph:

1. a **service graph** (`benchmarks/tests/<name>/callgraph.json`): services, their APIs, service times, replicas, and calls between them;
2. a **config** (`configs/tests/<name>/config.json`): which graph and each API's SLO;
3. an **experiment list** (`configs/tests/<name>/experiments.json`): for each entry, a system, a load, and the kind of plot;
4. optionally, a **merged plot spec** (`configs/tests/<name>/merged.yaml`): which systems to overlay in one figure.

Terms used below:

- A **benchmark** is a service graph plus its config directory.
- An **experiment** is one entry in `experiments.json`: one system, one type, one benchmark.
- A **run** is one `./run_tests.sh` invocation; it writes `exp_runs_test/<run_id>/`.

## 1. Describe the service graph

`callgraph.json` lists nodes (services) and edges (calls). A minimal two-tier graph with two backend replicas:

```json
{
  "nodes": [
    { "id": "USER", "interfaces": [{ "name": "USER" }] },
    {
      "id": "frontend",
      "interfaces": [{ "name": "f1", "avg_rt": 0.2, "slo": 35, "priority": 0 }],
      "cpu": 2
    },
    {
      "id": "backend",
      "interfaces": [{ "name": "f2", "exponential": { "mean": 0.8 } }],
      "cpu": 1,
      "replicas": 2
    }
  ],
  "edges": [
    { "source": "USER", "target": "frontend:f1" },
    { "source": "frontend:f1", "target": "backend:f2", "api": "f1" }
  ]
}
```

Service times in milliseconds can be constant (`avg_rt`), `exponential`, or `bimodal`. Calls can be sequential, parallel, or weighted (a dynamic call graph). [benchmarks/callgraph-framework/README.md](benchmarks/callgraph-framework/README.md#call-graph-format) documents every field. Existing graphs make good starting points: `fanin-lb` (fan-in with replicated backends), `chain-2`, `fan-out`, `alibaba-lb` (8 replicated services), and `alibaba-large` (29 services from Alibaba traces).

Generate the services and manifests:

```bash
cd benchmarks/callgraph-framework
go run ./cmd/gen -systems ../../configs/systems.json \
  -o ../tests/<name> ../tests/<name>/callgraph.json
```

This writes Go services, Kubernetes manifests for every system, `deploy.sh` / `destroy.sh` / `run.sh`, and `callgraph.pdf` into `benchmarks/tests/<name>/`. `benchmarks/tests/generate_all.sh` regenerates every graph at once. Generation needs Go 1.25+, `protoc` with the Go gRPC plugins, and graphviz.

**Images.** A new or changed graph needs new images. Set `SKIP_BUILD=0` and your own `REGISTRY` in `config.env`, and `docker login` on the control node; the first run then builds and pushes the images. Leave `IMAGE_TAG` empty so each run gets its own tag. The traps are in [docs/execution-modes.md](docs/execution-modes.md#what-reaches-the-cluster-without-a-commit).

## 2. Write the config

`configs/tests/<name>/config.json` points at the graph and sets each API's SLO in milliseconds:

```json
{
  "experiment_index": "<name>",
  "bench": "tests/<name>",
  "rwg_binary_path": "./rwg/rwg",
  "slos": { "f1": "35" },
  "post_deploy_wait_sec": 1
}
```

Copy a neighbour such as `configs/tests/fanin-lb/config-lb.json` for the remaining keys.

## 3. Choose the systems

`configs/systems.json` defines every system by its building blocks. Name one in the `system` field of an experiment:

| System | Mesh | Ingress | Load balancing |
| --- | --- | --- | --- |
| `amphiqueue` | sidecar | sidecar | least-waiting across replicas |
| `amphiqueue-fcfs` | sidecar | sidecar | least-waiting, with FCFS late binding |
| `amphiqueue-edf` | sidecar | sidecar | least-waiting, with EDF late binding |
| `p2c` | none | Envoy | gRPC power of two choices |
| `wrr` | none | Envoy | gRPC round robin |
| `plain` | none | none | Kubernetes Service |
| `envoy` | Envoy | Envoy | Envoy |

The file also defines `roshanfer`, which runs the same sidecar in Roshanfer mode, and the admission-control systems `rajomon` and `dagor`.

Only `amphiqueue*`, `p2c`, and `wrr` honour `replicas` in the call graph; the other systems run one instance per service.

The deploy modes are fixed in the generator (`benchmarks/callgraph-framework/gen/deploy_spec.go`). From `systems.json` it reads only `late_binding`, `ingress_concurrent_credit_requests`, and `over_commitment`, so a new system needs generator changes, not just a new entry.

## 4. Describe the load

Each entry in `experiments.json` is one experiment:

```json
{
  "experiments": [
    {
      "type": "latency-vs-throughput",
      "system": "amphiqueue-edf",
      "apis": ["f1"],
      "loads": { "start": 100, "end": 900, "step": 200 },
      "base_rate": 100,
      "duration_sec": 10,
      "repeat": 1
    }
  ]
}
```

- `loads` sweeps the request rate (requests per second): one run unit per step, each with a warmup of `warmup_duration_sec` (default 2 s) at `base_rate`, then `duration_sec` at the step's rate.
- `load_mode: "sweep"` gives each API its own sweep, and `load_mode: "phases"` plays an arbitrary rate profile per API, e.g. a load spike. [exec/README.md](exec/README.md#experiment-load-schema) has the schema.
- `repeat` runs each unit several times.

`type` picks the plot:

| Type | Plot |
| --- | --- |
| `latency-and-rate-vs-time` | Rates (goodput, SLO violations, drops) and P50/P99 latency over time, per repeat |
| `latency-vs-throughput` | SLO violations (%) against throughput |
| `latency-and-goodput-vs-load` | Goodput and latency against offered load |
| `lb-avg-queue` | Average queue per service, next to its allocated CPU |
| `max-queue` | Maximum queue length per service and API |
| `resource-waste` | Share of each service's work spent on requests that missed their SLO |

## 5. Overlay systems in one figure (optional)

`merged.yaml` names the experiments to draw together. Experiment names follow `{type}-{bench}-{system}`, or `{type}-{bench}-{N}-{system}` for experiments with N > 1 APIs:

```yaml
figures:
  latency-vs-throughput-<name>:
    type: latency-vs-throughput
    include:
      latency-vs-throughput-<name>-p2c: {}
      latency-vs-throughput-<name>-amphiqueue-edf: {}
```

## 6. Run

```bash
./run_tests.sh --remote --bench <name> [--system <s>] [--type <t>] [--num-apis <n>] [--comment <label>]
```

- `--bench` takes a comma-separated list; without it, every benchmark under `configs/tests/` that has config and experiment files for the chosen namespace runs.
- `--system`, `--type`, and `--num-apis` keep only the matching experiments.
- `--namespace <ns>` reads `config-<ns>.json`, `experiments-<ns>.json`, and `merged-<ns>.yaml` in place of the defaults, so one benchmark can hold several experiment sets. For example, the load-balancing experiments for `fanin-lb`, `fanin-lb-scale`, `alibaba-lb`, and `chain-2` live in the `lb` namespace:

  ```bash
  ./run_tests.sh --remote --bench fanin-lb --namespace lb --comment fanin
  ```

- `./run_tests.sh --help` lists every flag.

Results land in `exp_runs_test/<run_id>/`, laid out as in [Quickstart step 8](#8-inspect-the-output), with merged figures under `plots/<bench>/merged/`.

## Other clusters

The quickstart drives CloudLab from `node0`. [docs/execution-modes.md](docs/execution-modes.md) covers the two other setups: an external machine driving a CloudLab cluster, and any set of SSH-reachable Ubuntu hosts listed in `hosts.txt` (set `REQUIRE_REMOTE=0` and run without `--remote`). The first `NUM_GENERATORS` hosts run the load generator and the rest form the K3s cluster.

## Troubleshooting

Each run writes `exp_runs_test/<id>/<bench>/exp-<index>/`. Rerunning `run_tests.sh` is safe: the orchestrator is idempotent and every run gets a new directory.

1. **Executor log.** `logs/executor_*.log` records every phase and prints `Logging output to: …` for each detailed transcript (provision, K3s, deploy, teardown, build, tuner). Start there, then open the file it names.
2. **Run summaries.** `run_summary.csv` and `run_summary.jsonl` list every repeat. A `status` other than `success` marks a failure; the `path` column points at the repeat's `raw/` directory.
3. **Repeat details.** Inside `raw/`: service and sidecar logs in `service_logs/`, load-generator output in `wrapper_stdout_*.txt` and `wrapper_stderr_*.txt`, and error fields in `run_details.json`.

---

## Citation

Farzad Mohammadi and Marios Kogias. 2027. AmphiQueue: Microservices Need Their Own Load Balancer Too! In *24th USENIX Symposium on Networked Systems Design and Implementation* (NSDI '27).

```bibtex
@inproceedings{mohammadi2027amphiqueue,
  title     = {AmphiQueue: Microservices Need Their Own Load Balancer Too!},
  author    = {Mohammadi, Farzad and Kogias, Marios},
  booktitle = {24th USENIX Symposium on Networked Systems Design and Implementation (NSDI '27)},
  year      = {2027}
}
```

## Contact

Questions and problems: [open a GitHub issue](https://github.com/roshanfer-project/amphiqueue/issues) or email Farzad Mohammadi, [f.mohammadi24@imperial.ac.uk](mailto:f.mohammadi24@imperial.ac.uk).

## License

Original code in this repository, including `benchmarks/`, `benchmarks/sidecar/`, and the `rwg` submodule, is under the [MIT License](LICENSE), except as noted below.

Third-party components keep their own licenses; see [THIRD_PARTY.md](THIRD_PARTY.md). `benchmarks/hotel/` and `benchmarks/social/` derive from [DeathStarBench](https://github.com/delimitrou/DeathStarBench) (Apache License 2.0).
