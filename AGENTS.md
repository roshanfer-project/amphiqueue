This is a research project in systems. General working rules (communication, writing, simplicity, plans, review, C++, slides) come from the personal-toolkit plugin.

# Cluster and run instructions

Full reference: `docs/execution-modes.md`. Read it instead of rediscovering the run path.

- **Which machine is this?** Read only these keys from `config.env` (never print the rest): `grep -E '^(CONTROL_ON_CLUSTER|REQUIRE_REMOTE|NUM_GENERATORS)=' config.env`.
  - `CONTROL_ON_CLUSTER=1`, `REQUIRE_REMOTE=1`: this clone is on CloudLab node0, the control node.
  - `CONTROL_ON_CLUSTER=0`, `REQUIRE_REMOTE=1`: this machine (e.g. octopus1) sits outside the cluster and drives it through `manifest.xml`.
  - `REQUIRE_REMOTE=0`: hosts come from `hosts.txt`.
- **Launch:** `./run_tests.sh --remote --bench <name> [--namespace <ns>] [--type <t>] [--system <s>] [--comment <label>]`. The generator count comes only from `NUM_GENERATORS`; there is no CLI flag. One run at a time per machine (lock in `/tmp`). Output lands in `exp_runs_test/<run_id>/`. Check the ingress logs for FATAL before trusting a number.
- **Uncommitted changes:** manifests, ConfigMaps, `deploy.sh` and `exec/` come from this working tree and always take effect; images (sidecar included) are built from it only with `SKIP_BUILD=0`; `create.sh` and the cpu-stats-exporter apply only when the cluster is created. rwg and `benchmarks/<bench>/run.sh` / `rwg_phases.sh` run from the nodes' checkout of `origin/<branch>`, so they need a commit and push.

# Running tests
Run from the repo root unless noted.
- Python (`exec/`): tests live in `exec/tests/`. Run one with `.venv/bin/python -m exec.tests.<module>` (e.g. `exec.tests.test_cpu_clock`).
- Sidecar (C++ gtest): `cd benchmarks/sidecar && ./build.sh Release && cd build && ctest`. Set `SIDECAR_CONFIGMAP_ROOT=<repo>/benchmarks` to make `config_test` also parse every generated ConfigMap.
- Config generator (Go): `cd benchmarks/callgraph-framework && go test ./gen`.
- Generated configs: `benchmarks/tests/generate_all.sh` regenerates every benchmark; `git status` must show no unexpected diff.
