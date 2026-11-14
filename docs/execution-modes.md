# Execution modes

`run_tests.sh` drives a set of hosts: the first `NUM_GENERATORS` run the load generator (rwg), and the rest form the K3s cluster. Two keys in `config.env` decide where the host list comes from and which machine plays the control role:

| Mode | `CONTROL_ON_CLUSTER` | `REQUIRE_REMOTE` | Host list | Control machine |
| --- | --- | --- | --- | --- |
| [Control on node0](#1-control-on-node0) | `1` | `1` | CloudLab `manifest.xml`, minus node0 | CloudLab node0 |
| [External control](#2-external-control) | `0` | `1` | CloudLab `manifest.xml`, every node | A machine outside the cluster, e.g. octopus1 |
| [Hand-listed hosts](#3-hand-listed-hosts) | unused | `0` | `hosts.txt` | The machine holding `hosts.txt` |

To learn which mode a clone runs in, read those two keys:

```bash
grep -E '^(CONTROL_ON_CLUSTER|REQUIRE_REMOTE|NUM_GENERATORS)=' config.env
```

```mermaid
flowchart LR
  subgraph m1 ["1. Control on node0"]
    direction TB
    n0["node0: run_tests.sh"] --> g1["node1..N: generators"]
    n0 --> w1["remaining nodes: K3s"]
  end
  subgraph m2 ["2. External control"]
    direction TB
    oc["octopus1: run_tests.sh"] --> g2["node0..N-1: generators"]
    oc --> w2["remaining nodes: K3s"]
  end
  subgraph m3 ["3. Hand-listed hosts"]
    direction TB
    lm["any machine: run_tests.sh"] --> g3["first N lines of hosts.txt"]
    lm --> w3["remaining lines: K3s"]
  end
```

## Keys every mode needs

`config.env` is gitignored, so each clone carries its own copy. Start from the example:

```bash
cp config.env.example config.env
```

- `NUM_GENERATORS` (required): generator nodes in the current cluster. `run_tests.sh` refuses to start without it, and no command-line flag overrides it. The paper cluster uses 3.
- `REGISTRY`, `IMAGE_TAG`, `SKIP_BUILD`: where images come from. `SKIP_BUILD=1` deploys prebuilt images and skips the build. `SKIP_BUILD=0` builds on the control machine and pushes, so that machine needs `docker login` to `REGISTRY`.

## 1. Control on node0

The paper setup and the artifact evaluation use this mode. node0 joins the CloudLab experiment as an extra node and runs nothing but the orchestrator.

- **Keys:** `CONTROL_ON_CLUSTER=1`, `REQUIRE_REMOTE=1`, `CLOUDLAB_USER`, `NUM_GENERATORS`.
- **Files:** `manifest.xml`. `scripts/fetch_manifest.sh` fetches it with `geni-get`, which exists only on CloudLab nodes.
- **Setup:**
  1. From your laptop, run `scripts/cloudlab_enter.sh --name <exp> --project <proj> --user <user>`. It clones your current branch onto node0, fetches the manifest, and attaches tmux.
  2. On node0, create `config.env` and set `CLOUDLAB_USER` and `NUM_GENERATORS`.
- **Run:** `./run_tests.sh --remote --bench <name>`. `exec.cloudlab_hosts` drops node0, the first manifest node, from the host list.

## 2. External control

A long-lived machine outside CloudLab (octopus1 today) drives the cluster. Results, kubeconfig and build caches stay on that machine across CloudLab experiments.

- **Keys:** `CONTROL_ON_CLUSTER=0`, `REQUIRE_REMOTE=1`, `CLOUDLAB_USER`, `NUM_GENERATORS`.
- **Files:** `manifest.xml`, downloaded from the experiment page on the CloudLab portal to `CLOUDLAB_MANIFEST`. `fetch_manifest.sh` refuses to run in this mode.
- **Access:** an SSH key that CloudLab accepts for `CLOUDLAB_USER`, and a GitHub key that `scripts/pick_github_ssh_key.sh` can find; `provision.sh` copies it to the nodes so they can clone.
- **Run:** `./run_tests.sh --remote --bench <name>`. Every manifest node serves, so the first `NUM_GENERATORS` nodes in manifest order become generators.
- **After a swap-in:** download the new manifest. Hosts change with every CloudLab experiment.

## 3. Hand-listed hosts

Any set of SSH-reachable Ubuntu machines, CloudLab or not.

- **Keys:** `REQUIRE_REMOTE=0`, `NUM_GENERATORS`. `CONTROL_ON_CLUSTER` plays no part without `--remote`, since no manifest is read.
- **Files:** `hosts.txt` at the repo root (copy `hosts.txt.example`). Write one `user@host` per line; the first `NUM_GENERATORS` lines become generators.
- **Run:** `./run_tests.sh --bench <name>`, without `--remote`. `--remote` still works in this mode when a manifest is present.

## What reaches the cluster without a commit

The control machine builds and applies most of a run from its own working tree. The nodes execute a few files from their own git checkout, which `provision.sh` pulls from `origin/<current branch>`.

| Comes from | Parts | Uncommitted edits |
| --- | --- | --- |
| Control machine's working tree | Service and sidecar images (`benchmarks/<bench>/build.sh` compiles the sidecar with `build.sh Release` and pushes to `REGISTRY`) | Take effect only with `SKIP_BUILD=0` |
| Control machine's working tree | k8s manifests and ConfigMaps; `deploy.sh`, `destroy.sh`, `collect_logs.sh`; all of `exec/` | Always take effect; re-read for every unit |
| Control machine's working tree | K3s setup (`create.sh`) and the cpu-stats-exporter (always pushed as `:latest`) | Take effect only when the cluster is created, e.g. after `--remote-clean`; a ready cluster skips both |
| Nodes' git checkout (`~/roshanfer-experiments`) | The rwg binary, built on each node at the pinned commit; `benchmarks/<bench>/run.sh` and its `rwg_phases.sh`, which wrap rwg on the generators | Ignored; commit and push first |

In mode 1, "the control machine's working tree" means node0's clone. `cloudlab_enter.sh` clones it from `origin`, so laptop edits reach node0 only after a push.

The nodes also check out the pinned sidecar commit, but nothing builds or runs it there.

Traps:

- `SKIP_BUILD=1` deploys whatever the registry holds under the tag, not your tree.
- Pods pull with `imagePullPolicy: Always`. A fixed `IMAGE_TAG` (e.g. `latest`) shared with another branch or machine lets the last push win. Leave `IMAGE_TAG` empty for a tag hashed from the run directory.
- A run builds each tag once; image edits (service or sidecar code) made while a run is in flight do not reach later units of that run.
- Local mode (mode 3) used to take a per-benchmark generator count from the suite JSON. Now one `NUM_GENERATORS` covers every benchmark, so a multi-API benchmark needs at least one generator per API, or `--shared-generator`.
