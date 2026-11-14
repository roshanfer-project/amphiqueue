# Returning to Roshanfer: Migration Plan

Nov 12, 2026 · @Farzad

## Summary

The return to Roshanfer looks tractable: the branch merge produces three small text conflicts, most quality-of-life ports stay under 50 lines, and reborn-agent already exposes the interface Phase 2 needs. Five findings shape the plan.

- **The merge hides a behavior change.** `lb-explore-v2` makes plain roshanfer mode send concurrent credit requests and late-bind by default. Main's paper results may not reproduce until guards restore the old behavior.
- **Merge before anything else, into `lb-explore-v2`, against `origin/main`.** Local `main` is stale. Absorbing `benchmarks` before the merge would create add/add conflicts across the whole directory.
- **The capacity cliff likely exists in Roshanfer too.** Reborn's investigation attributes its gap to a stronger baseline and to the `L = 2` leaf window, which the sidecar shares. Old Roshanfer runs from August already show it: EDF collapses at 1,400 RPS on alibaba-lb while p2c degrades gracefully. An ingress crash caused by the HTTP/1 connection reservation contaminates those runs, so this evidence is weaker than first reported.
- **Phase 2 needs no new protocol.** The sidecar already parks each outbound RPC until a grant arrives. Four existing agent records replace the in-process credit code, and the v2 credit wire format matches the agent's byte for byte.
- **A new ring can wait.** A C++ client of reborn-ring's layout (about 150 lines) requires no agent change. Socket passing stays, because op-col pooling requires a per-node agent.

Agents read the code and past run directories; nobody built or ran anything. Each open question at the end carries its evidence, options, and a recommendation. Statements about behavior under load are inferences and carry that label where they appear.

**Decisions.** Farzad decided the ten Phase 1 questions on 13 November. The Phase 1 implementation checklist below carries them as steps. The migration lives in one private repository, which Step 0 creates. Seven Phase 2 questions stay open at the end.

## Phase 1 implementation checklist

Work through the steps in order; each gate must pass before the next step starts. Every decision below is final (Farzad, 13 November). The later sections of this document hold the evidence and file-level detail, and each step names its background section.

**Ground rules.**

- [ ] Work in the clone of the private repository (Step 0), on `lb-explore-v2`. Merge against `origin/main`.
- [ ] Push parent and benchmarks work only to the private repository. Sidecar and rwg commits go to their public repositories.
- [ ] Keep two untouched reference checkouts for the gates: pure `origin/main` (5905de2), and `lb-explore-v2` at 6ed6e1c with benchmarks d825e11.
- [ ] Build one image set per run and deploy it to every pod. The v2 credit-request header has 27 bytes against main's 26, so mixed images break.
- [ ] Before reading any LB result, grep the ingress log for `No conn available to acquire`. A crashed ingress looks like a latency collapse (step 14 removes the cause).

### Step 0. Create the private repository

The migration lives in one private repository (Farzad, 13 November). It carries the full history of `roshanfer-experiments` and, from Step 5, of `benchmarks`. It builds on the public `roshanfer-sidecar` and `rwg` repositories, which stay submodules.

- [x] Create an empty private repository on GitHub. Ask Farzad for the owner and the name. Done: `roshanfer-project/roshanfer-v2`.
- [x] Push every branch and tag of the public `roshanfer-experiments` to it: `main`, `lb-explore-v2`, `artifact-evaluation`, and the four paper tags. Done: only these three branches; `artifact-evaluation` from the local checkout (eedd5e9, two commits ahead of the public branch).
- [x] Clone the private repository beside the existing checkout, into a directory named `roshanfer-experiments`, with `origin` set to the private URL. On `lb-explore-v2`, `provision.sh` and `cloudlab_enter.sh` take the clone URL from `origin` and the branch from the current branch, so the cluster follows the clone. Done: the clone lives in `~/files/roshanfer-v2`; the directory name matters only on the nodes.
- [x] Leave the submodule URLs for sidecar, rwg, and formal on their current repositories.

Watch for:

- Five places hardcode the directory name `roshanfer-experiments` on the nodes: `exec/runner.py:526`, `cloudlab_enter.sh:8`, `cloudlab_fetch.sh:6`, `benchmarks/k8s/update_repo.sh:21`, and `provision.sh`. A repository with another name still works when cloned into that directory.
- `scripts/config_env.sh` builds all five repository URLs from one `GIT_ORG` and exports `REPO_URL`. With the private repository under another owner, changing `GIT_ORG` points the sidecar and rwg submodules at an owner that lacks them, and leaving it points `REPO_URL` at the public parent. Give the parent its own owner setting.
- Benchmarks work never reaches the public benchmarks repository. Step 3 merges its two branches on the local disk, and Step 5 imports that merge into the private repository before the first cluster run.
- The sidecar stays public. Every sidecar commit from Steps 1, 9, and 13, and from Phase 2, becomes public on push.
- Never push the migration branches to the public `roshanfer-experiments`; its `main` serves the artifact.
- `exp_runs` (19 GB) is git-ignored and exists only in the old checkout. Read the gate references from there.

### Step 1. Merge the sidecar

Merge `main` (060c236) into `lb-explore-v2` (df21ee2) in `benchmarks/sidecar`. Background: *Merging main and lb-explore-v2*.

Done: merge commit 80f8883 on the new sidecar branch `v2` (public). `late_binding_type` also accepts `none`; `mesh_late_binding: true` with `none` is fatal.

- [x] Resolve `include/config.h` by keeping both sides: main's five AIMD floats and v2's `lb_mode`, `mesh_late_binding`, `late_binding_type`.
- [x] Change the default of `mesh_late_binding` to false in `config.cc`.
- [x] Add the key `ingress_concurrent_credit_requests`, default false, beside it. When false, the ingress keeps one outstanding Credit Request per queue, as main does (`has_credit_request_on_fly`, main `state.cc:827`). When true, it sends one per queued RPC, as v2 does today (`ingress.cc:201`, `state.cc:912`).
- [x] Run the gtest `tests/flexible_priority_queue_test.cc`.

Watch for:

- The `aimd_*` keys from 060c236 must survive the merge; paper section 6.11 (ingress parameter sensitivity) depends on them.
- Leave the deadline header and the 27-byte credit header in place for every mode. They matter only under EDF.
- Leave the ingress alone otherwise: it late-binds on both branches, and head-drop still applies in roshanfer mode.
- Both defaults restore main's behavior, so a missing key turns an AmphiQueue system into roshanfer behavior without an error. Step 3 closes that hole by writing both keys for every system.

### Step 2. Fast-forward rwg

- [x] Fast-forward rwg `main` to 97cdb2f. No conflict exists. Done: pushed to `origin/main`.

### Step 3. Merge benchmarks

On the local disk only, with no push, merge f602804 into `lb-explore-v2` (d825e11).

Done: merge commit 37f1d4d plus fix 31a5f37 on local benchmarks branch `v2` (not pushed). The fix: main's `patch_ingress_aimd_key` insert regex swallowed the newline after `name: ingress`, which broke `ingress.yaml` once the new keys followed that line. The generator writes all three keys into the ingress config too. `tests/generate_all.sh` later ran in full with a root `.venv` (it covers `alibaba-large` too) and changed nothing. Sidecar cd1a23b adds `config_test`, which parses every generated ConfigMap through `load_config`, and fixes `config.cc` reading the global `is_ingress`. Against main, the roshanfer configs also differ in `cpu_count`, `extra_limit`, and some routing entries; those differences already existed between d825e11 and main (v2's generator). Against the merge before regeneration, only the three keys differ.

- [x] Keep both edits of `callgraph-framework/README.md`.
- [x] Pin the merged sidecar commit from step 1.
- [x] Make the generator write `mesh_late_binding`, `late_binding_type`, and `ingress_concurrent_credit_requests` into every sidecar ConfigMap, for every sidecar system (`k8s_gen.go:835`, `:938-945`; today it writes them only for amphiqueue modes).
- [x] Add the same keys to the hand-written hotel and social sidecar configs.
- [x] Rerun `tests/generate_all.sh`. It regenerates alibaba-large and gives the LB benchmarks `patch_ingress_aimd_key`, which their `deploy.sh` lacks today.
- [x] Run `go test ./gen` in `callgraph-framework`.
- [x] Diff the generated roshanfer-mode `sidecar-configs.yaml` against main's. Only the explicit keys may differ.

Values per system:

| System | `mesh_late_binding` | `late_binding_type` | `ingress_concurrent_credit_requests` |
| --- | --- | --- | --- |
| roshanfer | false | none | false |
| amphiqueue | false | none | true |
| amphiqueue-fcfs | true | fcfs | true |
| amphiqueue-edf | true | edf | true |

Watch for: `SIDECAR_AIMD_*` overrides apply only to `MODE=roshanfer`. In `lb_mode` the ingress never drops, so the LB systems ignore them by design.

### Step 4. Merge the parent repo

Merge `origin/main` (5905de2) into `lb-explore-v2` (6ed6e1c). Background: *Text conflicts*, *Semantic conflicts*.

Done: merge commit 2ac3aac (local, not pushed). The submodule pins resolved without conflict: benchmarks fast-forwarded to e450bcc, which contains f602804. A scratch script expanded every experiments file in three trees (v2 b1a9ab5, main 5905de2, merged). All 971 v2 units match exactly, and all 128 sensitivity units match main in name, rate, `deploy_env` and metadata.

- [x] Rewrite main's ingress-param-sensitivity block in `exec/executor.py` (`_expand_experiment_to_units`). Follow the style v2 uses for throughput-vs-overcommitment: loop over parameter values, set `deploy_env[env_key]`, call `_expand_load_units`, then set `metadata["parameter"]` and `metadata["param_value"]`.
- [x] Pin the merged benchmarks commit, rwg 97cdb2f, and formal bd8485d.
- [x] Dry-expand every config through the executor. Compare unit names and `deploy_env` against both pre-merge branches.

Watch for:

- Kept verbatim, main's block raises a NameError on every sensitivity config (`start`, `end`, `step` moved into `load.py:legacy_sweep_steady_rates`) and builds `RunUnit` without `api_phases`.
- Main sets marker size 3 and Type-42 fonts globally, so v2's plots change their look, not their data.
- Ignore branch `lb-metric-fix` (77446c9); v2 already contains its sibling.

### Step 5. Absorb benchmarks as a directory

Background: *benchmarks as a directory*, which lists every reference to fix.

Done (local, not pushed): 573387f drops the gitlink; 25c8781 is `git subtree add` of benchmarks e450bcc with its 348 commits (read old history with `git log 25c8781^2 -- k8s/...`, since old commits store paths without the `benchmarks/` prefix); 2bebec3 registers the sidecar as submodule `sidecar` at `benchmarks/sidecar`; d7f1a96 fixes references; 239123a removes the branch matching. `REPO_URL` in `config_env.sh` now defaults to the parent's `origin`: before, `init_env.sh` exported the public `roshanfer-experiments` URL and `provision.sh` preferred it over origin. `provision.sh` also wipes a node checkout whose origin differs from the control node's. A fresh `git clone --recurse-submodules` fills every submodule, and the dry expansion is unchanged.

Incident: benchmarks `v2` (37f1d4d, 31a5f37, e450bcc) reached the public benchmarks repository on 13 November through an amend-and-push run in the wrong directory. The branch was deleted from GitHub the same day; its parents were already public.

- [x] In the private repository, follow reborn's method: drop the benchmarks gitlink in the parent, then `git subtree add --prefix=benchmarks` with history. Take the Step 3 merge commit straight from the local benchmarks checkout.
- [x] Keep sidecar, formal, and rwg as submodules. The sidecar becomes a submodule of the parent at `benchmarks/sidecar`; update `.gitmodules`.
- [x] Fix the references in `config_env.sh`, `ensure_build_deps.sh`, `cloudlab_enter.sh`, `provision.sh:131`, `config.env.example`, and the READMEs.
- [x] Delete v2's branch preflight (`PARENT_BRANCH`, `BENCH_BRANCH`, `--branch` in `run_tests.sh`; `exec/config.py:43`; `executor.py:448`; the auto-pull block in `provision.sh`; `k8s/update_repo.sh`).
- [x] Make `provision.sh` check out the sidecar at the pinned gitlink on every node, recursively.

Watch for:

- Absorb after the merge, never before. An absorb on each branch before the merge produces add/add conflicts across all of `benchmarks/`.
- Absorb before Gate 1. The first cluster run then reads benchmarks from the private repository, and the public benchmarks repository receives nothing.
- Between Step 3 and this step the merged benchmarks commit exists only on the local disk. Run nothing on the cluster until this step lands.
- Gate 1 now tests the merge and the absorb together. An absorb fault breaks a script path and fails loudly; a numeric drift points at the merge.
- `provision.sh` checks out by branch name today, so a node can run another sidecar commit than the control node.
- The sidecar carries four nested submodules: NanoLog, HdrHistogram\_c, yaml-cpp, and `test/rwg`.
- The artifact README tells reviewers to clone with `--recurse-submodules` and expects `benchmarks/sidecar`, `rwg`, and `formal`. Those paths must keep working.

### Step 6. Port the CPU clock fix and the figure rework

Both land before the first gate run.

Done (local, not pushed): bab5c54 ports the clock part of 203df03 (no shim columns) with a parser test in `exec/tests/`, the new home of exec tests. 7a1fd55 ports 92fc9af and 2ec8e20. The rest of the rework was already in the tree: reborn's 4f5d14a copied it from v2 (6ed6e1c), and Step 4 carried it in. On an old testbench run the SLO-% and SLO bar figures render byte-identical before and after; the P50/P99 plot gains the missing load points. f4dcd33 was skipped: the merged queue figure already passes `include_cpu=False`.

- [x] Port the CPU clock fix (reborn 203df03): time each CPU rate by the exporter's own timestamp, not the poller's wall clock. About 15 lines in `runner.py`; roshanfer's exporter already emits the timestamp.
- [x] Port the figure rework (reborn 4f5d14a, 92fc9af, 2ec8e20, f4dcd33): SLO-violation percentage, a combined P50/P99 plot capped at 1.2× SLO, and an SLO bar.

Watch for:

- The clock fix cannot repair old data. `cpu_metrics.csv` stores only the computed rate, so any run collected before this step keeps the alternating 0 and 2× samples.
- Main's `merged_plot_runner.py` differs from reborn's base by 736 lines, so a cherry-pick will not apply. After Step 4 only two small fixes were missing (see Done).
- The rework replaces paper Figure 14. From here on the gates compare the numbers behind a figure (latency percentiles and goodput per load point), never the plot.

### Step 7. Gate 1: the merged, absorbed tree reproduces both branches

Background and config list: *Phase 1 exit criteria*.

- [ ] Before the first provisioning run, confirm that the cluster's GitHub key can read the private repository (Step 0): `git ls-remote git@github.com:roshanfer-project/roshanfer-v2.git` from a node.
- [ ] Mainline side, against the `origin/main` reference: `configs/tests/one-service/experiments.json` first (cheapest smoke test), then hotel, social, and alibaba-large.
- [ ] LB side, against the v2 reference: `configs/tests/fanin-lb-scale/experiments-lb.json` and `configs/tests/alibaba-lb/experiments-lb.json`.
- [ ] Pass when each result falls within run-to-run variance of its reference.

Watch for:

- The mainline runs test the guards from step 1. The priority experiments (paper section 6.6, Figure 15c) react most to late binding and to concurrent Credit Requests; check them first if hotel or social drift.
- Exclude LB units whose ingress crashed, in the reference or in the new run. They carry no comparable number.

### Step 8. Move alibaba-large under tests

`alibaba-large` comes from the same generator as every test bench, yet five places treat it as an optional suite beside hotel and social. Make it one more test bench; the bench name stays `alibaba-large`, so plot paths keep their names.

- [x] `git mv benchmarks/alibaba-large benchmarks/tests/alibaba-large` and `git mv configs/alibaba-large configs/tests/alibaba-large`. Rename `config.alibaba.json` to `config.json` and set `"bench": "tests/alibaba-large"`.
- [x] `exec/namespace.py`: drop the `alibaba` entry from `_SUITE_PATTERNS` and `alibaba-large` from `_OPTIONAL_SUITES`.
- [x] `run_tests.sh`: delete `--also-alibaba` (flag, help text, examples, the `ALSO_ALIBABA` block) and `alibaba-large` from the skip list in the `--bench` check.
- [x] `benchmarks/tests/generate_all.sh`: delete the `ALIBABA_DIR` block. `scripts/build.sh`: drop `alibaba-large` from the extra names.
- [x] Update the docs that name the old paths or flag: `README.md`, `benchmarks/README.md`, `benchmarks/callgraph-framework/README.md`, `configs/README.md`, `exec/README.md`, `scripts/regenerate_run_plots.sh`, `scripts/run_paper_experiments.sh`.
- [x] Check: `generate_all.sh` produces no diff beyond the move, and `./run_tests.sh --bench alibaba-large` resolves the suite (dry run, no cluster).

Watch for:

- A plain `./run_tests.sh` with no `--bench` now runs alibaba-large too, about 1.5 h per system. Today it needs `--also-alibaba`.
- The Go module path (`alibabalarge`) and the image names do not depend on the directory, so images and deploys stay the same.

### Step 9. Port the small items

Background: *Average CPU over the load window*, *Image tags from the run identifier*, *Further items found in reborn*.

- [x] CPU window (reborn 2e374a5, about 40 lines in `exec/runner.py`): `_measure_window` and the windowed `_write_utilization_summary`. The windowed value replaces `utilization_avg`; write no second column. Drop reborn's `shim_utilization` columns. Port `exec/test_cpu_summary_window.py` into `exec/tests/`.
- ~~`RUN_IMAGE_TAG` (reborn 809b457)~~. Not needed: runs don't overlap, and each `SKIP_BUILD=0` run builds, pushes and pulls its own `latest`.
- [x] `run_bench ... </dev/null` in `run_tests.sh` (reborn 31f6d07).
- [x] Flannel route flush in `cleanup_node` (`benchmarks/k8s/delete.sh`).
- ~~`scripts/sync_remotes.sh` (reborn af4c0d6)~~. Not needed: `provision.sh` already pulls, updates submodules and rebuilds rwg on provisioned nodes.
- ~~Close the unclosed quote in the rwg build line of `provision.sh`~~. Already fixed.

Watch for:

- `utilization_avg` keeps its name and changes its meaning. Re-window an old run with a script before comparing it against a new one. No paper number reads this column.

### Step 10. Add the bounded limit step

Background: *Bounded limit step (±50%)*.

- [x] Add the key `bounded_limit_step`, default true, beside `extra_limit` in `include/config.h` and `src/config.cc`.
- [x] In `State::update_limits` (`src/state.cc`, near `:1060`), read the previous limit with `credit_queue.get_per_endpoint_limit(service)` and clamp the new one to `[L − floor(L/2), L + ceil(L/2)]` before `update_endpoint_limit`. About 7 lines.
- [x] Guard `local_rt <= 0` explicitly at the division (near `:1078`); `(int32_t)ceil(theo/local_rt)` is undefined behavior there.
- [x] Add a unit test for the clamp: 5 → 57 takes six updates, and a limit of 1 can reach 2.
- [x] Expose the key to a config or `deploy_env`, so Gate 2 can switch it off. Set `SIDECAR_BOUNDED_LIMIT_STEP=false` in `deploy_env`; `deploy.sh` adds the key after every `over_commitment:` line.

Watch for:

- Clamp the per-endpoint local limit only. The global limit follows from the bounded local limits.
- ~~Confirm that the sidecar's 2,000-RTT-sample counter ticks like reborn's 2,000 Credit Requests.~~ Settled: `protocol_server` calls `update_limits` once per Credit Request, so both count Credit Requests.
- The read-then-set spans two lock acquisitions. Mesh sidecars run one thread, so no race occurs; do not add locking.
- The clamp will bind on the paper's static graphs: hotel frontend `search_hotel` (10–30% of its updates) and social nginx and compose. Hotel and social numbers will move.
- An endpoint below about 80 requests per second never updates inside a 25 s unit, and each unit redeploys, so a low-rate limit can stay near its start value of 2·cpu + extra.
- The agent needs no off switch: both sides clamp when Phase 2 compares them.

### Step 11. Introduce the systems registry

Scope for Phase 1: naming, validation, and knob lookups. `deploy.sh` and its `MODE` chains stay untouched. Background: *Systems registry (systems.json)*.

- [x] Add `configs/systems.json` and port `exec/systems.py` with the executor hook that writes `raw/system.json` per repeat. JSON, not YAML: the Go generator reads it with its standard library. An unknown system now fails before any cluster work.
- [x] List the systems: plain, roshanfer, amphiqueue, amphiqueue-fcfs, amphiqueue-edf, p2c, wrr, envoy, rajomon, dagor. Drop rajomon-lb and dagor-lb; no config uses them.
- [x] Give each system these knobs: `label`, `mesh` (none, sidecar, envoy), `ingress` (none, sidecar, envoy), `ingress_admission`, `lb` (k8s-service, least-waiting, p2c, rr, envoy-rr), `late_binding` (none, fcfs, edf), `ingress_concurrent_credit_requests`, `fail_on_error` (false adds `--ignore-errors` to the load generator; false for rajomon and dagor), `over_commitment` (the default when `callgraph.json` leaves it unset).
- [x] Replace the name tuples in `exec/models.py` and `exec/collector.py` with named helpers in `exec/systems.py`, one rule each: `has_sidecar`, `has_envoy_mesh`, `workload_script`, `ingress_queue_metrics`, `waste_counts_slo_only`, `label`. Every rule reproduces the old behaviour except `waste_counts_slo_only`, which stops treating P2C and WRR as Roshanfer-like in the resource-waste plot.
- [x] Move plot labels into the registry. `merged*.yaml` keeps a `label` only where it differs from the registry (wrr as `RR`, API names).
- [x] Make the generator read `late_binding`, `ingress_concurrent_credit_requests` and the `over_commitment` default from `systems.json` (`gen -systems <path>`, required), replacing the values hard-coded in step 3 and the 0/1 default keyed on the `lb` flag.
- [x] Check with `python -m exec.systems`, which prints every system and validates knob combinations.
- [x] Regenerate every benchmark and diff against step 3's output. Nothing changed.

Watch for:

- The system labelled wrr configures plain gRPC `round_robin`, not a weighted policy. Name the knob value `rr` and check the label against the paper.
- Folding the per-system ConfigMaps into one template waits for Phase 2. So do the `$MODE` chains in `deploy.sh`, `destroy.sh` and `collect_logs.sh`, and `_resolve_tuner_module`, which still pick by name.
- Suspects the Step 11 inventory found, kept as-is so Gate 2 compares like with like:
  - wrr's ingress Envoy uses `LEAST_REQUEST`, like p2c (`envoy_gen.go:103`); only the app-level policy differs.
  - social roshanfer sets `num_of_followers=15` in `social/k8s/sidecar.env`; every other system uses 20, so the generated data differs.
  - The ingress AIMD patches in `deploy.sh` reach roshanfer only.
  - An unknown `MODE` silently deploys plain (generated benchmarks) or dagor (hotel); social fails. Hotel and social support only plain, roshanfer, rajomon and dagor.
  - dagor-lb replicas all share one Dagor node name.

### Step 12. Gate 2: the ports changed nothing

- [ ] Rerun the Gate 1 set, both sides, with `bounded_limit_step` off and every other switch at its default.
- [ ] Pass when each result falls within run-to-run variance of its reference.

Watch for: the references ran without the clamp, so a Gate 2 run with the clamp on tests the clamp, not the ports.

### Step 13. Re-baseline with the bounded step on

- [ ] Rerun hotel, social, and alibaba-large with `bounded_limit_step` at its default (on).
- [ ] Store these runs as the Roshanfer reference for Phase 2.

Watch for: expect hotel and social to move. Expect alibaba-large to hold: its traces show no update beyond ±50%. A shift there points at a bug in the clamp.

### Step 14. Remove the HTTP/1 connection reservation

Background and evidence: *HTTP/1 connection reservation*.

- [x] Make `ConnectionPool::acquire` (`connection.cc:506`) store only `id → replica` and keep the least-waiting count. Reserve no fd.
- [x] Make `route_request` (`state.cc:291`) take any idle connection to that replica with `get_any_conn()` when the grant arrives.
- [x] Delete `binded_fds`, the `lb_fd` half of `bindings`, the `exclude` argument, and `peek`. About 20 lines in total.
- [ ] Rerun one unit that crashed before (alibaba-lb, amphiqueue-edf, 1,400 RPS) and confirm that the ingress log holds no `No conn available to acquire`.

Watch for:

- Land this after Gate 2. Units that aborted now finish, so high-load numbers move against the v2 reference.
- Size the ingress pool (`ingress_pool_connections`, default 200) by the entry replica's limit. If no connection sits idle at grant time, abort as main does; that abort now marks a sizing error (inference from the protocol, not measured).
- The change alters no credit decision.

### Step 15. Run the AmphiQueue sweep

- [ ] Sweep fanin-lb-scale and alibaba-lb with the amphiqueue systems and the paper's baselines: release build, 3 repeats, load points that bracket each system's 1% SLO-violation crossing. For alibaba-lb, start from 1,250–1,550 RPS in steps of 50.
- [ ] Check every ingress log for the fatal before reading a number.
- [ ] Pass when AmphiQueue's maximum throughput under 1% SLO violation leads by about 20%, consistent with the AmphiQueue paper.

Watch for:

- Open point: Farzad has not yet confirmed which baseline the 20% refers to (p2c, or the best baseline per benchmark). Ask before judging the gate.
- Old debug-build runs from August hint at a collapse near 1,400 RPS on alibaba-lb. The ingress crash contaminates them, so this sweep gives the first clean reading.
- If the gap falls short on alibaba-lb, suspect the leaf window L = 2 (2·cpu + extra, `src/credit_queue.cc:56`): a short request finishes before the grant round trip completes and the core idles. Setting `extra_limit` to 1 removes that cliff but moves the queue into the app's FIFO and erases EDF's lead. Report the result; do not tune in Phase 1.

### Step 16. Clean up

Step 15 has passed, so the tree carries every Phase 1 change. Strip what Phase 1 leaves unused before Phase 2 builds on it.

- [x] Decide whether the sidecar needs HdrHistogram\_c. Decision: no. `Utilization` and the dependency are deleted; `in_local` stays for `dump_state`. Its only user, `Utilization` (`include/stats.h`, `src/stats.cc`), records `in_local` on every update (`state.cc:411`, `:452`) and reads P50/P70/P90/P100 in `report()`, which feeds a single `VLOG(1)` line; the matching `NANO_LOG` lines sit commented out. If nobody reads that line, drop the histogram, `add_subdirectory(external/HdrHistogram_c)` and `hdr_histogram_static` in `CMakeLists.txt`, the submodule in `.gitmodules`, and the row in `THIRD_PARTY.md`.

Watch for: a sidecar commit here becomes public on push, like those from Steps 1, 9, and 13.

Phase 1 ends when step 16 lands. Phase 2 then opens with the `get_theo_term` fix.

### Step 17: Adding cluster run info
- [x] Explaining uncommited changes can be tested on the cluster. (both root and sidecar repo) Done: `docs/execution-modes.md`, "What reaches the cluster without a commit".
- [x] Implementing a way of remembering the current cluster so no need to remember --num-generators. This way I don't have to also explain this the control node (it should capture the cluster type). Done: `NUM_GENERATORS` in `config.env` is required and the only source; `--num-generators` left `run_tests.sh` and `num_generators` left the suite JSONs. Modes in `docs/execution-modes.md`.
- [x] Add to AGENTS.md to not rediscover everything every time.

## Codebase map

Roshanfer spans four git repos nested as submodules; reborn spans six flat repos. Reborn's orchestrator started as a merge of Roshanfer's `origin/main` (5905de2), not of `lb-explore-v2`, and later copied the LB commits across.

| Role | Roshanfer | Reborn |
| --- | --- | --- |
| Orchestrator (`exec/`, `configs/`, `scripts/`) | `roshanfer-experments` | `reborn-benchmarks` |
| Benchmarks, generators, k8s | `benchmarks` (submodule) | `reborn-benchmarks/benchmarks/` (subtree of f602804) |
| RPC relay | `benchmarks/sidecar` (nested submodule, C++, io\_uring) | `reborn-shim` (Rust, in-app) |
| Credit management | Same sidecar process | `reborn-agent` (Rust, mio/epoll, per-node DaemonSet) |
| Relay-to-credit channel | Function calls | `reborn-ring` (shared memory) |
| Ingress | Sidecar in ingress mode | `reborn-ingress` |
| Load generator | `rwg` (submodule) | `rwg` (submodule) |
| Logging | NanoLog in the sidecar | `reborn-log` |

Local checkouts: `~/files/roshanfer-experments` holds both branches; its local `main` trails `origin/main` by the artifact-evaluation merge. The op-col proposals sit in the worktree `~/files/reborn-benchmarks-wt`.

## Phase 1a: quality of life

Two of your three examples port in under 50 lines each and leave published figures untouched; absorbing `benchmarks` takes more care and must follow the branch merge.

### Average CPU over the load window

**Reborn** (commit 2e374a5, `exec/runner.py`): `_measure_window(output_dir, apis, warmup, cooldown)` reads the `timestamp` column of each `output/out-<api>.csv` and returns (first request + warmup, last request − cooldown). `ResourceMonitor.stop(window)` hands the window to `_write_utilization_summary`, which keeps only samples whose whole interval falls inside it. Test: `exec/test_cpu_summary_window.py`.

**Roshanfer.** Both branches carry the unwindowed `ResourceMonitor.stop()` and `_write_utilization_summary()` (`runner.py` near :266; `monitor.stop()` at :649 on main, :679 on v2). Every input exists already: `unit.apis`, `unit.warmup`, `unit.cooldown`, and the CSV timestamps. The port spans about 40 lines; drop reborn's `shim_utilization` columns.

**Effect on past results.** None on figures. No plot on either branch reads `utilization_avg` or `utilization_min`; only `raw/cpu_utilization_summary.csv` changes. Even with warmup and cooldown at 0, the window removes idle samples taken during deploy and collect.

A related fix inside 203df03 times each CPU rate by the exporter's own timestamp instead of the poll clock, which removes alternating 0 and 2× rates. That one alters per-sample values in `cpu_metrics.csv` and so the CPU-versus-time plot on v2. Checklist step 5 ports it before the first gate.

### Image tags from the run identifier

**Reborn** (commit 809b457): with `RUN_IMAGE_TAG=1` and `SKIP_BUILD=0`, `run_tests.sh` exports `IMAGE_TAG=run-<first 8 hex of sha256(RUN_DIR_ID)>`. `scripts/config_env.sh` defaults the switch to 0; `config.env.example` documents it.

**Roshanfer.** The downstream plumbing matches on both branches: `exec/executor.py` turns `IMAGE_TAG` into `tag`, `runner.build_system` passes it to `benchmarks/<bench>/build.sh`, and `deploy.sh` rewrites `<img>:latest` to `${REGISTRY}/<img>:${TAG}`. The port touches the same three files, about 10 lines.

**How stale code runs today** (inference from code). Manifests use `imagePullPolicy: Always`, so node caches play no part. With `IMAGE_TAG=latest`, runs from main and v2, with and without nanolog, push and pull one shared `sidecar-sidecar:latest`. The switch does not protect `SKIP_BUILD=1` runs, which deploy whatever was pushed last.

**Tags that ignore `TAG`:**

| Site | Value |
| --- | --- |
| `k8s/create.sh:234`, `k8s/cpu-stats-daemonset.yaml:21` | `cpu-stats-exporter:latest` |
| `hotel/deploy.sh:9`, `social/deploy.sh:9` | Today's date when `TAG` is unset |
| Every `build.sh`, generated ones included (`k8s_gen.go`) | Default `latest` |
| `scripts/build.sh --tag` | Default `latest`; ignores `IMAGE_TAG` |

### benchmarks as a directory

**Reborn's method.** Merge the parent (6850c2f) to drop the gitlinks, then `git subtree add --prefix=benchmarks` of f602804 with history (49cb4d9), then delete the nested `sidecar` submodule (74bfd5f). `rwg` remains a submodule.

**Order.** Absorb after the branch merge. Absorbing on each branch first yields two independent subtree adds; merging them produces add/add conflicts across every file under `benchmarks/`.

**Sidecar.** Roshanfer keeps its sidecar, which reborn deleted. After the absorb it becomes a submodule of the parent at path `benchmarks/sidecar`.

**References to fix:**

- `.gitmodules`, `config.env.example:21`, `exec/README.md:39`, README lines 26, 55-58, 170-174, 559
- `scripts/config_env.sh`: `REPO_BENCHMARKS(_URL)` and both `_set_submodule_url` calls
- `scripts/ensure_build_deps.sh:85-92`, `scripts/cloudlab_enter.sh:133-135`
- `benchmarks/provisioning/provision.sh:131`
- v2 only: the branch preflight in `run_tests.sh` (`PARENT_BRANCH`, `BENCH_BRANCH`, `--branch`), `exec/config.py:43`, `executor.py:448`, the branch-matching auto-pull block in `provision.sh`, `k8s/update_repo.sh`

The absorb deletes v2's parent-versus-benchmarks branch matching outright: one repo cannot disagree with itself.

### Further items found in reborn

| Item | Reborn source | Port | Changes past figures |
| --- | --- | --- | --- |
| `run_bench ... </dev/null`: the executor's SSH consumed the remaining suite list from stdin and silently skipped tests | 31f6d07, `run_tests.sh` | Trivial | No |
| Flush stale flannel routes (`ip route flush root 10.42.0.0/16`) in `cleanup_node` | Uncommitted, `benchmarks/k8s/delete.sh` | Trivial | No |
| `scripts/sync_remotes.sh`: pull, update submodules, rebuild rwg per host, report failed hosts | af4c0d6 | Moderate | No |
| cpu-stats-exporter matches Guaranteed-QoS cgroups | e9884ab, `k8s/cpu-stats-exporter/main.go` | Trivial | No |
| A collector failure marks the repeat `status: "error"` with `fail_reasons`; plots skip it | 9d196a9 | Moderate | No |
| AmphiQueue figure rework: p50/p99 versus throughput, SLO-capped y-axis | 4f5d14a, 92fc9af, 2ec8e20, f4dcd33 | Moderate | Yes |

The branch merge itself delivers the LB pieces reborn copied from v2 (phase load model, `common/rwg_phases.sh`, LB plots). They need no port.

One bug waits on v2: `provision.sh` builds rwg with an unclosed quote (`"cd '$DIR_NAME/rwg && ..."`), so the rebuild after an auto-pull always fails.

## Phase 1b: improvements

The bounded limit step costs about 10 lines in one sidecar function; the systems registry costs about 100 lines in the orchestrator plus a rework of every `deploy.sh`. Both need care to keep past results reproducible.

### Bounded limit step (±50%)

**Rule in reborn** (`reborn-agent` commit deb5797, `crates/agent-core/src/limits.rs` `bounded_step`, doc `crates/agent-core/docs/limits.md`):

```latex
L_e \leftarrow \mathrm{clamp}\left(\text{formula},\; L_e - \lfloor L_e/2 \rfloor,\; L_e + \lceil L_e/2 \rceil\right)
```

The clamp applies per endpoint to the local limit. The global limit takes no clamp; the agent recomputes it from the bounded local limits. The upper bound rounds up, so a limit of 1 can reach 2.

**Why it helped.** The formula divides by `local_rt = us_service_time - sum(ds cost)`, a difference of two noisy EMAs. On dynamic-large a `local_rt` of 10.7 µs pushed backend2's limit from 5 to 57, and 2 µs pushed the frontend from 7 to 508. P99 rose to 114 ms and 378 ms against a 55 ms SLO. Cost of the clamp: climbing from 5 to 57 takes 6 updates.

**Landing site.** `State::update_limits` in `src/state.cc` (main :974, lb-explore-v2 :1060). The function matches on both branches apart from log formatting. Today it applies `new_limit` unbounded through `credit_queue.update_endpoint_limit`. The port reads the previous limit with `credit_queue.get_per_endpoint_limit(service)` and clamps before the update.

**Two details to settle:**

- **Flag.** The clamp changes limits, so past results need a config key (for example `bounded_limit_step`) that defaults to on; the reproduction gates switch it off, beside `extra_limit` in `include/config.h` and `src/config.cc`.
- **Update period.** Reborn recomputes every 2,000 Credit Requests per endpoint. The sidecar recomputes on every 2,000th RTT sample (state.cc:974-1033), so the clamp should react at a comparable pace; confirm that the two counters tick at the same rate.

The read-then-set spans two lock acquisitions and could race with `num_threads > 1`. Mesh pods run 1 thread in 127 of 128 alibaba-large configs (inference: harmless in practice).

### Systems registry (`systems.json`)

**Reborn's design** (`configs/systems.yaml`, `exec/systems.py`, `docs/plan/orchestrator-changes.md`): a system is a name, a label, and six knobs: `agent`, `ingress_admission`, `lb`, `late_binding`, `replica_policy`, `over_commitment`. The executor resolves the system per repeat (`exec/executor.py:551-555`), writes `raw/system.json`, and exports `SYS_*` variables to `deploy.sh`. Scripts read knobs and never compare system names. `python -m exec.systems` prints every system and validates knob combinations.

**What it replaces in roshanfer:**

| Scattered knowledge | Location (lb-explore-v2) |
| --- | --- |
| Name tuples: `AMPHIQUEUE_SYSTEMS`, `ROSHANFER_FAMILY`, `RUN_SH_SYSTEMS`, `NO_IGNORE_ERRORS_SYSTEMS`, `SYSTEM_DISPLAY_LABELS`, `is_sidecar_family` | `exec/models.py` |
| `INGRESS_MEAN_ONLY_SYSTEMS` | `exec/collector.py:31` |
| `if [ "$MODE" = ... ]` chains over plain, p2c, wrr, roshanfer, amphiqueue\*, envoy, rajomon, dagor, `*-lb` | every generated `deploy.sh`, `collect_logs.sh` |
| One sidecar ConfigMap per system per benchmark, differing only in `over_commitment`, `mesh_late_binding`, `late_binding_type`, `lb_mode` | `sidecar-configs.yaml`, `amphiqueue{,-fcfs,-edf}-configs.yaml` |
| `deploy_env` overrides such as `SIDECAR_OVER_COMMIT`, patched with perl/awk | `deploy.sh:132` |

**Port.** Copy `systems.py` and the executor hook. Roshanfer's knob set (Step 11 lists it) adds `mesh` and `ingress` for its sidecar and Envoy topologies and `fail_on_error` for the baselines. Rajomon and Dagor still own separate deploy paths that `deploy.sh` picks by name; Phase 2 needs a knob for them. The bulk of the work replaces the per-system ConfigMaps with one template filled from `SYS_*`, in `callgraph-framework/gen` and in the hand-written hotel and social scripts. Do this after the branch merge: the merge already forces a regeneration of every `deploy.sh`.

**Phase 1 scope (decided).** Phase 1 builds the registry for naming, validation, and knob lookups only, about 200 lines, and leaves `deploy.sh` untouched. Its one reach into generation: the generator reads `late_binding`, `ingress_concurrent_credit_requests` and the `over_commitment` default from `systems.json` when it writes a sidecar ConfigMap. The single ConfigMap template described above waits for Phase 2.

The registry also gives the merge's roshanfer-mode guards a home: `late_binding: none` for the `roshanfer` system states the intent that today hides in a C++ default.

### Other lessons from reborn

| Lesson | Reborn source | Roshanfer site | Effort | Changes past numbers |
| --- | --- | --- | --- | --- |
| Handle `local_rt <= 0` explicitly; `(int32_t)ceil(theo/local_rt)` is undefined behavior in C++ | agent-design.md, test L07 | `state.cc:992` main, `:1078` v2 | 3 lines | No (same result on x86) |
| Round-robin replica policy, shuffled once per process | reborn-agent 2faa2cc | `ConnectionPool::lb()`, `src/connection.cc:488` (v2) | \~30 lines + key | No (new mode) |
| Fail a repeat on log drops, a missing dump, or a restarted pod | `exec/collector.py` | roshanfer collector | Small | No |
| Queue metrics averaged over the load window, not process lifetime | orchestrator-changes.md | Go services, `service_gen.go` | Medium | Yes |

Three items stay behind. The delay-limit policy needs in-app signals (Tokio ready-queue wait) that a sidecar cannot observe. Caller round-robin inside the credit queue (8c06240) lives only on the reverted `delay-limit` branch. `get_theo_term` sums the RTT of every downstream the pod calls, not only the endpoint's own (`state.cc:955`); reborn kept this quirk for parity and it deviates from the paper's Eq. 2; Phase 2 fixes it first.

### The capacity cliff travels with you

`docs/investigations/alibaba-lb-vs-roshanfer.md` concludes that reborn did not regress. It names two causes for the gap: the tonic-p2c baseline reaches 80% of capacity where Roshanfer's Go p2c reached 68%, and a capacity cliff appears near 1,790 RPS. The cliff comes from a leaf's window `L = 2`: when a short request finishes before the grant round trip completes, the core idles.

The sidecar uses the same window and formula (`2·cpu + extra`, `src/credit_queue.cc:56`). Roshanfer's sweep stopped at 1,300 RPS, about 85% of capacity, so it never reached the cliff. Returning to Roshanfer likely returns to the same cliff once sweeps extend to capacity (inference; no measurement exists). The bounded step does not address it.

## Merging main and lb-explore-v2

The merge produces three small text conflicts; the danger sits in the sidecar, where `lb-explore-v2` changes plain `roshanfer` mode even when no LB key is set. A merged sidecar may not reproduce main's paper results until config switches restore the old behavior. Findings come from `git merge-tree` trial merges and code reading; nobody built or ran anything.

### Four repos, and a stale local main

The merge spans four repos, because `benchmarks/sidecar` is itself a submodule (roshanfer-sidecar).

| Repo | Mainline tip | lb-explore-v2 tip | Divergence |
| --- | --- | --- | --- |
| roshanfer-experments | `origin/main` 5905de2 (2026-11-04) | 6ed6e1c (2026-09-24) | main +21, v2 +62 since 63b01e9 |
| benchmarks | f602804 (2026-09-01) | d825e11 (2026-09-24) | main +4, v2 +45 since 8c8702b |
| sidecar | 060c236 | df21ee2 | main +1, v2 +10 since faa9967 |
| rwg | 94456c2 | 97cdb2f | fast-forward, 1 commit |

Local `main` (f88ad5c, 2026-09-02) trails `origin/main`, which already contains `artifact-evaluation`. Merge against `origin/main`. `lb-explore-v2` absorbed mainline up to 63b01e9, so only main's last 21 commits are new to it.

### Text conflicts

| Repo | File | Conflict | Resolution |
| --- | --- | --- | --- |
| sidecar | `include/config.h` | Both sides append fields to `struct Config`: main 5 AIMD floats, v2 `lb_mode`, `mesh_late_binding`, `late_binding_type` | Keep both |
| benchmarks | `callgraph-framework/README.md` | Both edit the Scripts paragraph | Keep both |
| roshanfer-experments | `exec/executor.py`, `_expand_experiment_to_units` | main adds an `ingress-param-sensitivity` block on the old inline load loop; v2 replaced that loop with `_expand_load_units` | Rewrite main's block (below) |

Submodule pointers conflict in each parent repo and resolve to the new merged commits.

### Semantic conflicts

These merge cleanly, or nearly so, and then break behavior.

1. **The v2 sidecar alters plain roshanfer mode.** Three changes apply regardless of `lb_mode`:
   - The ingress sends one credit request per queued RPC (`credit_requests_on_fly` counter, `State::ingress_pre_credit`, `state.cc:912`). Main allowed one outstanding request (`has_credit_request_on_fly`).
   - `mesh_late_binding` defaults to `true` in `config.cc`. The generator writes the key only for amphiqueue modes (`k8s_gen.go:938-945`), so roshanfer-mode configs silently get FCFS late binding. Main binds early (`ppm_queue.pop(service, id)`, `state.cc:631/665`).
   - Every RPC carries a new `deadline` header, and the credit-request header grows from 26 to 27 bytes. Mixed images break; a uniform image does not.

   Main's AIMD sensitivity sweeps measure ingress dynamics that these changes touch. Fix: default `mesh_late_binding` to `false` outside `lb_mode`, and gate the concurrent credit-request loop on `lb_mode` (decided: a new key, ingress\_concurrent\_credit\_requests, default false, gates the loop instead).
2. **Executor NameError.** Main's sensitivity block uses `range(start, end, step)`; v2 moved those locals into `load.py:legacy_sweep_steady_rates`. Kept verbatim, the block crashes every sensitivity config. It also builds `RunUnit` without `api_phases`, skipping v2's phase model. Fix: rewrite it in the style v2 already uses for `throughput-vs-overcommitment`: loop over parameter values, set `deploy_env[env_key]`, call `_expand_load_units`, then set `metadata["parameter"]` and `metadata["param_value"]`.
3. **LB benchmarks ignore `SIDECAR_AIMD_*`.** `tests/{alibaba-lb,chain2-lb,chain4-lb,fanin-lb,fanin-lb-scale}/deploy.sh` lack `patch_ingress_aimd_key`. Fix: rerun `tests/generate_all.sh` after the merge, which also regenerates alibaba-large.
4. **Plot styling.** Main sets marker size 3 and Type-42 fonts globally. v2's plots keep their data and change their look.

AIMD overrides apply only to `MODE=roshanfer`. In `lb_mode` the ingress never drops, so this gap looks harmless (inference).

### Merge order

Merge mainline into `lb-explore-v2` in each repo, bottom-up, because v2 already holds most of mainline.

1. **sidecar**: merge 060c236 into v2; keep both sides of `config.h`; add the roshanfer-mode guards from item 1.
2. **rwg**: fast-forward main to 97cdb2f.
3. **benchmarks**: merge f602804 into v2; keep both README edits; pin the new sidecar; rerun `tests/generate_all.sh`; diff the generated roshanfer `sidecar-configs.yaml` against main's.
4. **roshanfer-experments**: merge `origin/main` into v2; rewrite the executor hunk; pin benchmarks, rwg 97cdb2f, formal bd8485d.

Ignore branch `lb-metric-fix` (77446c9): v2 already contains its sibling `lb-metric-fix2`.

## Phase 1 exit criteria

Phase 1 ends when the merged tree reproduces one reference result per branch within run-to-run variance, and the AmphiQueue sweep lands near the paper's 20% gap. Run the reproduction gate twice: once after the merge, once after the ports. The bounded limit step defaults on, so Gate 2 runs with that key off; every other new switch stays at its default. The figure rework changes Figure 14, so compare numbers, not plots.

**Cheap checks, no cluster:**

- Dry-expand every config through the executor; compare unit names and `deploy_env` against the pre-merge branches.
- `go test ./gen` in `callgraph-framework` (`deploy_spec_test.go`).
- Diff generated roshanfer-mode `sidecar-configs.yaml` against main's.
- Sidecar gtest `tests/flexible_priority_queue_test.cc`.

**Cluster runs, mainline side** (reference: a build of pure `origin/main`):

- `configs/tests/one-service/experiments.json`: cheapest `ingress-param-sensitivity` smoke test.
- `configs/hotel/hotel_experiments.json`, `configs/social/social_experiments.json`: `latency-and-goodput-vs-load`, `max-queue`, `ingress-param-sensitivity`.
- `configs/tests/alibaba-large/experiments.json`.

**Cluster runs, LB side** (reference: `lb-explore-v2` at 6ed6e1c with benchmarks d825e11):

- `configs/tests/fanin-lb-scale/experiments-lb.json`: the AmphiQueue synthetic reference (30 pods, 100–2000 RPS).
- `configs/tests/alibaba-lb/experiments-lb.json`.

The mainline runs test the riskiest item: whether the roshanfer-mode guards restore `main`'s behavior in roshanfer mode. The guards go in with the merge, so Gate 1 already runs the roshanfer system with early binding in the mesh and one credit request at a time at the ingress.

## Phase 2: separating the RPC path from the credit path

The sidecar already parks every outbound RPC until a credit grant arrives over UDP. Phase 2 moves the far end of that wait from in-process code to the agent: the sidecar parks the RPC, tells the agent, and forwards when the agent says `Release`. The agent's existing shim interface carries almost exactly these events.

> **Diagram not exported:** sidecar and agent · before and after the Phase 2 cut (see the source doc)

The sidecar keeps connections and parked RPCs; the agent takes every credit decision and owns the pod's UDP credit socket.

### The sidecar today

- **Threads.** `main.cc:87-112` starts `num_threads` threads. Each owns a private io\_uring `EventLoop`, connections, queues, and `State`. Threads share only `SharedState`: an atomic `in_local` and the `CreditQueue` behind a spinlock. Mesh pods run exactly 1 thread: the sidecar aborts otherwise (config.cc:276). Only the ingress runs several, one per API.
- **I/O.** liburing directly: multishot recv for TCP, multishot recvmsg for UDP, one blocking `submit_and_wait` loop, no timers. nghttp2 parses HTTP/2; picohttpparser parses HTTP/1.
- **Pod layout.** The sidecar runs as a second container in the app pod. The app reaches it at `localhost:4000`; it reaches the app at `localhost:2000`; peers use port 3000 on TCP and UDP. No iptables, no fd passing.
- **Credit protocol.** Credit messages travel on a separate UDP socket, one credit per RPC. The v2 header (27 bytes) matches the agent's wire format byte for byte; main's 26-byte header does not.
- **Size.** About 1.3k lines of credit code (`state.cc:481-1129`, `credit_queue`, `ppm_queue`, `ingress`) against about 3.5k lines of relay code. Main has no tests; v2 has one 27-line gtest.
- **Baselines.** None live in the sidecar. Dagor and Rajomon generate into the Go apps; p2c and wrr use the gRPC client plus Envoy. Phase 2 moves nothing for them.

### Where the two paths touch

Inbound requests to the local app never consult credits (`state.cc:363-386`), so that direction needs no agent message. The outbound direction carries all the coupling:

| Coupling point | Site | Timing | After the cut |
| --- | --- | --- | --- |
| Park the RPC, build a Credit Request | `protocol_client`, `state.cc:584-616` | Before forwarding | Relay parks; sends `NewRpc` to the agent |
| Grant releases the parked RPC | `fanout_req_management`, `:624-672` | Inline; the only critical decision | Agent sends `Release{id, replica}` |
| Replica pick and HTTP/1 fd reservation (v2) | `ConnectionPool::acquire` | At Credit Request time | Agent picks the replica; relay takes any idle connection to that replica, with no reservation, on `Release` |
| `in_flight` accounting, grant transmission | `:420`, `:670`, `:727-742`, `:891-911` | Async | Agent derives from `SubResIn` and `FullResOut` |
| RTT and service-time samples feeding `update_limits` | `:529-534`, `connection.cc:396,1128` | Async | Timestamps ride in the same records |
| Ingress cap check, 503, AIMD | `ingress.cc:62,98-183` | Inline per ingress request | Stays in the relay (see open questions) |

Cached local tokens do not fit this protocol: a grant comes from the remote node, one per RPC. The relay therefore cannot decide alone, and every outbound RPC pays two ring hops on top of the UDP round trip it already waits for.

### HTTP/1 connection reservation

The reservation is unnecessary, and it crashes the ingress under load. The fix lands at the end of Phase 1, before the AmphiQueue tests: a credit binds to a replica, and the ingress picks a connection only when it sends. Phase 2 carries the same rule into the relay.

**What v2 does.** `ConnectionPool::acquire` (`connection.cc:506`, added by b7e65fe) runs when the ingress sends a Credit Request. It picks the least-waiting replica, picks one connection to it, and stores `id → (fd, replica)`. For HTTP/1 it also adds the fd to `binded_fds`, so no other Credit Request can bind that connection. `route_request` (`state.cc:291`) later sends the RPC on exactly that fd and releases the binding. Only the ingress → entry-service hop takes this path. Mesh hops hold one HTTP/2 connection per replica, and the entry sidecar → app hop already picks its HTTP/1 connection at send time.

**Why it is unnecessary.** Once v2 binds an fd, HTTP/1 forces the binding to be exclusive: two credits bound to one connection would both send on it, and `set_rpc_message` aborts. But the credit protocol needs only the replica. A grant from replica R obliges the RPC to go to R, and any idle connection to R serves. `main` works this way: its ingress calls `get_any_connection()` at send time and reserves nothing (`state.cc:267-271` at 060c236).

**What it costs.**

| Design | Connection held while | Connections needed per replica |
| --- | --- | --- |
| v2 reservation | Credit Request waits, then RPC in flight | Ingress queue depth + in-flight RPCs |
| Pick at send (`main`, Phase 2) | RPC in flight | In-flight RPCs, bounded by the replica's limit |

v2's ingress sends one Credit Request per queued RPC (`ingress.cc:201`), and `lb_mode` disables the queue cap (`ingress.cc:63`). Queue depth therefore has no bound. Once waiting plus in-flight RPCs reach the pool size, `acquire` aborts the sidecar with `No conn available to acquire` (`connection.cc:512`).

**Evidence from past runs.** 35 ingress logs under `exp_runs_test` carry that fatal, across 31 run directories from 27 July to 3 September: fanin-lb-scale at 1,800 RPS and alibaba-lb at 1,200–1,600 RPS. Every one is an EDF unit (`approx-edf`, `amphiqueue-edf`). In the 14 logs I timed, the abort fires 6–24 s after the event loop starts. Pool sizes in those logs climb from 200 to 300, 500, and 600, and the crash persists: one log shows a pool of 500 against a single resolved replica aborting 5.7 s in, at RPC id 3182. Raising the pool treats the symptom.

**Fix at the end of Phase 1.**

1. `ConnectionPool::acquire` stores only `id → replica` and keeps the least-waiting count. It reserves no fd.
2. `route_request` asks that replica's pool for any idle connection (`get_any_conn()`) when the grant arrives. `binded_fds`, the `lb_fd` half of `bindings`, the `exclude` argument, and `peek` leave the code. About 20 lines in `connection.cc` and `state.cc`.
3. Size the pool by the entry replica's limit, not by queue depth. If no connection sits idle at grant time, abort as `main` does. The replica grants at most its limit, so that abort now marks a sizing error and no longer a long queue (inference from the protocol, not measured).
4. Land the change after Gate 2 and before the AmphiQueue sweep. It alters no credit decision, but units that aborted before now finish, so high-load numbers shift against the v2 reference; Gate 2 therefore compares the unfixed code first.
5. Check: rerun one unit that crashed (alibaba-lb, amphiqueue-edf, 1,400 RPS) and confirm that the ingress log carries no `No conn available to acquire`.

**Phase 2 carry-over.** The agent picks the replica: `Release{id, replica}` already carries it, and the least-waiting counter (`waitings`) moves to the agent with the LB policy. The relay calls `get_any_conn()` when `Release` arrives. If the ingress keeps its credit client in-process (Q12, option A), the Phase 1 fix stays as it is.

### The interface exists already

The agent's hot path defines four fixed 56-byte records (`reborn-agent`, `record.rs:11-95`):

| Record | Direction | Sidecar event |
| --- | --- | --- |
| `NewRpc` | relay to agent | App issues an outbound RPC |
| `SubResIn` | relay to agent | Downstream response ends |
| `FullResOut` | relay to agent | Response to the upstream ends |
| `Release` | agent to relay | Forward parked RPC to replica r |

The control channel is a `SOCK_SEQPACKET` UDS at `/run/reborn/agent.sock`: `Hello` carries routes, the endpoint-to-downstream mapping, `cpu_count`, `over_commitment`, `extra_limit`, late-binding and replica policy, plus four fds. `HelloAck` returns index tables and the ordered replica list per route.

A node agent needs no code change if the C++ sidecar reproduces `Hello`, the memfd layout, and the ring algorithm (inference from reading the interface; nobody tested a non-shim client).

### What the sidecar must change

1. **Add a control client.** Bind the UDP socket, create the memfd and eventfds, send `Hello`, parse `HelloAck`.
2. **Emit records where the credit code runs today.** `protocol_client` writes `NewRpc`; the response paths write `SubResIn` and `FullResOut`; a ring-readable completion handles `Release`.
3. **Delete the server side.** `CreditQueue`, `update_limits`, `protocol_server`, and UDP handling leave the sidecar. Phase 1's bounded step then lives only in the agent, where it already exists.
4. **Adopt the agent's identifiers.** The relay mints `local_id = P<<32 | branch` and tracks slot and generation per parked RPC.
5. **Move fan-out bookkeeping out of `RPCMessage`.** `pfanout_req/res`, `dfanout_service`, and `credit_return_queue` sit inside the message object today (`rpc_message.h:119-121`). The agent tracks fan-out from the `Hello` mapping.
6. **Connect to replicas in `HelloAck` order.** The agent names a replica by index; both sides must agree on the list. v2's DNS shuffle uses an unseeded `std::default_random_engine`, so every sidecar shuffles identically today; the agent's sorted list replaces it.
7. **Generate the deployment.** Agent DaemonSet, hostPath `/run/reborn` mount in every pod, generator and `deploy.sh` changes. The systems registry gains the `agent` knob reborn already defines.

Keep the in-process credit path behind a config switch until the agent path reproduces Phase 1 results, then delete it. Wire compatibility helps: an agent-backed pod and an in-process v2 sidecar exchange the same datagrams, so pods can migrate one service at a time.

### Risks

- **Grant latency.** Each release adds two cross-process wakes. Reborn measured 4.4 µs per epoll wake and 175 ns per hand-off to an awake consumer. The capacity cliff shows that grant round-trip time already limits leaves with `L = 2`. Measure the grant round trip end to end before and after the cut.
- **Multi-threaded sidecars.** A `Release` must reach the thread that parked the RPC. One ring pair per thread solves this, but the agent models one instance per pod. Requiring `num_threads = 1` for mesh pods avoids the problem.
- **Agent as a suspect.** After the cut, Roshanfer and reborn differ only in sidecar versus shim. A regression against Phase 1 results then points at the agent path; parity points at the shim. Phase 2 doubles as the controlled experiment for the reborn performance question.
- **Failure domain.** A full ring aborts the pod, and an agent restart forces every pod on the node to restart.

## roshanfer-ring

A simpler ring is possible, and the cheapest first step writes no new ring at all: a C++ client for reborn-ring's existing layout. Simplify afterwards, guided by measurement.

### What reborn-ring is

- **Region.** One sealed memfd per pod. A 4 KiB header page (magic `RBRNRING`, version 1, capacities) precedes two rings: app-to-agent with 2^18 slots (16 MiB) and agent-to-app with 2^16 slots (4 MiB). `Region::open` checks seals, size, and header before mapping (`region.rs:97-125`).
- **Slot.** Fixed 64 bytes: an 8-byte `seq` and a 56-byte payload. `RingHeader` and `Slot` are `repr(C)` with size asserts. No C header exists.
- **Algorithm.** Vyukov's bounded MPSC queue in both directions. Producers claim slots with `fetch_add`. A `draining` CAS lock admits one drainer at a time.
- **Wakeup.** A `sleeping` flag plus an eventfd per ring. The consumer sets the flag, fences, and re-checks; one producer writes the eventfd per sleep (`ring.rs:131-158`).
- **Backpressure and failure.** A full ring aborts the pod. Peers detect each other's death through EOF on the control socket.

### Which complexity the shim caused

The shim runs inside arbitrary Tokio worker threads: many producers, and in polling mode any worker may drain. The MPSC claim, the per-slot `seq`, the `draining` lock, and the stale-head handling in `is_empty` all serve that. A sidecar thread owns its event loop, so one ring pair per thread makes both directions single-producer, single-consumer: plain head and tail indices with acquire/release ordering.

The eventfd exists because epoll cannot wait on a futex. io\_uring can (`IORING_OP_FUTEX_WAIT`, kernel 6.7+; the nodes run 6.8). `msg_ring` does not apply: it works only between processes that share the ring fd.

### Three options

| Option | Ring | Doorbell | Agent changes | Sidecar work |
| --- | --- | --- | --- | --- |
| A. Reuse layout v1 | Vyukov MPSC, driven by one producer and one consumer | eventfd; sidecar reads it through io\_uring | None | C++ port of push, pop, and the sleep protocol (about 150 lines) |
| B. SPSC + eventfd | Head/tail SPSC, no `seq`, no `draining` | eventfd | Second ring type in the agent; layout version 2 | Smaller C++ ring |
| C. SPSC + futex | Head/tail SPSC | Futex word, waited through io\_uring on both sides | Requires the agent's io\_uring migration first | Smallest ring; no eventfds |

**Recommendation: start with A, move to B or C only if a measurement asks for it.** Reborn's own numbers place the cost in the wake (4.4 µs through epoll), not in the hand-off (175 ns to an awake consumer). SPSC shortens the hand-off, the smaller term. Option A also keeps the agent untouched, which preserves the controlled comparison against the shim.

Option C delivers the simplicity you described, but only once both sides run io\_uring. That ties it to the agent migration: about 1,000 lines in `agent-io` (`event_loop.rs` 700, `udp.rs` 182, `control.rs` 99, `helper.rs` 73). `agent-core` and the ring crate stay untouched.

### Requirements for any option

- **A shared C header** for the region header, ring header, slot, and the four record payloads, with matching static asserts in Rust and C++. Rust `AtomicU64` and lock-free `std::atomic<uint64_t>` agree in practice (inference); the header should assert it.
- **Fd passing for the ring itself.** The memfd and eventfds reach the agent only through `SCM_RIGHTS`, under either agent placement.
- **A naming fix.** The sidecar's `RingWrapper` class wraps io\_uring. Rename it or name the new component so the two cannot be confused.
- **One ring pair per sidecar thread**, or a single-thread rule for mesh pods.
- **Abort on full**, as today. Blocking or retry adds a corner case that the sizing (2^18 slots) makes unnecessary.
- **A wake-mode decision for the agent.** `sleep` mode pays the epoll wake on every release; `poll` mode burns a core per node. The grant-latency measurement decides.

## Socket passing: required only with a per-node agent

A per-node agent still needs the trick; a per-pod agent does not. The op-col designs demand a per-node agent, so plan to keep it.

**What reborn does.** At startup the shim binds UDP `0.0.0.0:P` inside the pod's network namespace, sends that socket to the node agent with `SCM_RIGHTS` in the `Hello` message, and drops its own copy (`reborn-shim/src/connect.rs:158-189`, `docs/agent-addressing.md`). A socket stays in the namespace that created it, so the agent sends and receives credit datagrams as `podIP:P`. The agent needs no namespace join, no `CAP_NET_ADMIN`, and no agent discovery.

**Why the sidecar does not remove the need.** The trick concerns the credit address, not RPC sockets. A Roshanfer sidecar that terminates and originates every RPC connection still leaves the credit datagrams to the agent, and those datagrams must carry the pod's IP.

| Agent placement | UDP socket passing | Ring fd passing | Supports op-col pooling |
| --- | --- | --- | --- |
| Per-pod container (shared net namespace) | Not needed; the agent binds `podIP:P` itself | Needed (memfd, eventfds) | No |
| Per-node DaemonSet | Needed | Needed (memfd, eventfds) | Yes |

Both op-col proposals (`docs/shared-credit-queue.md`, `docs/shared-request-queue.md`) pool queues across colocated pods. They require one process that holds the credit state, the UDP sockets, and the release rings of every pod on the node. That fixes the placement at per-node.

**Costs that come along** (from `agent-addressing.md`): every pod mounts the hostPath `/run/reborn`; the agent pod needs cluster DNS; a pod's credit address dies with the agent; one agent forms a failure domain for its node.

The sidecar side stays small: bind one UDP socket, send four fds in `Hello` over a `SOCK_SEQPACKET` UDS, close the local copy. Roshanfer's sidecar already speaks the same credit wire format (RLP over UDP, 27-byte header), so the agent's datagrams remain byte-compatible with unmodified sidecars.

## Work sequence

Merge first, absorb, gate, port, gate again, re-baseline, fix the reservation, sweep; Phase 2 starts only from a tree that reproduces both branches.

> **Diagram not exported:** roadmap · 5 stages, 3 gates (see the source doc)

**No sweep before Phase 1.** Today's lb-explore-v2 aborts at the ingress under the loads a capacity sweep needs (see the HTTP/1 connection reservation section in Phase 2). The sweep closes Phase 1, after the fix.

**Phase 1**

Follow the Phase 1 implementation checklist near the top of this document: Steps 0 to 15, with Gate 1 after the merge and the absorb, and Gate 2 after the ports, then the re-baseline, the reservation fix, the AmphiQueue sweep, and the cleanup.

**Phase 2**

1. Fix `get_theo_term` in both copies, the C++ sidecar and reborn-agent's Rust port (pinned by test L06), with no flag: about 10 lines in the sidecar, 3 in the agent. The function sums the RTT of every downstream the pod calls, where the paper's Eq. 2 counts only the endpoint's own. Rerun hotel, social, fanin-lb-scale, and alibaba-large as the Phase 2 reference; alibaba-lb stays unaffected.
2. Publish a C header for the ring region, slot, records, and Hello; assert the layout from Rust and C++.
3. Build the C++ ring and control client; test them against a running agent without the sidecar.
4. Emit NewRpc, SubResIn, FullResOut and handle Release behind a `credit_backend` switch.
5. Generate the agent DaemonSet and the hostPath mount; add `agent` to the registry and fold the per-system ConfigMaps into one template.
6. Gate 3: the agent-backed sidecar reproduces the Phase 2 reference; measure the grant round trip on both paths.
7. Delete the in-process credit path.
8. Later, in any order: op-col pooling, agent io\_uring migration, SPSC or futex ring.

## Open questions

The ten Phase 1 questions are decided and live in the Phase 1 implementation checklist. The Phase 2 questions below keep their original numbers, Q11 to Q17.

**Phase 2**

### Q11. Where does the agent run?

**Evidence.**

- `agent-core` is pure Rust with no dependencies and no I/O. Multi-pod state is a thin wrapper: `Agent { pods: Vec<Option<Instance>>, rng }` (`agent.rs:14-18`).
- One cross-pod coupling exists: every pod on a node shares one random generator for the replica tie-break, so replica choice depends on how pods' events interleave.
- Each pod mounts hostPath `/run/reborn` and runs as root, because the socket carries mode 0755 (`gen/k8s_gen.go:177-201` in reborn-benchmarks).
- The agent resolves a pod's downstreams once, at `Hello`. Callers must deploy after their callees (`deployLevels`, `k8s_gen.go:453`).
- The DaemonSet requests 1 Guaranteed core. The runner collects its CPU, but nothing adds it to a per-system total (inference).
- Both op-col designs need one process that holds every colocated pod's instance and UDP socket.

| Option | Work | Performance | Failure and operations | Op-col | Comparability with the sidecar |
| --- | --- | --- | --- | --- | --- |
| A. Per-node DaemonSet (today) | None | One shared core per node; pods share one thread, so one pod's burst delays another's releases | Agent restart kills every pod on the node; hostPath and root in every pod; deploy order matters | Works | Credit CPU leaves the pod for a node core that per-pod figures omit |
| B. Per-pod container | emptyDir for the socket; set `REBORN_SOCKET` | One extra core, or a fraction, per pod | Blast radius of one pod; no hostPath, no root | Impossible: no process sees the neighbours | Closest: credit CPU stays in the pod |
| C. Per-node, with per-pod kept one switch away | A plus a per-instance random generator (small change in `agent.rs`) | As A | As A | Works | As A; B remains available as a control experiment |
| D. Link `agent-core` into the sidecar through a C FFI | New `agent-ffi` crate (a few hundred lines); the C++ loop must drive the UDP sockets and DNS that `agent-io` drives today; Rust toolchain in the sidecar build | No ring, no wake: a function call | One process, as today | Impossible | Highest: same process and CPU as today |

**Recommendation: C.** Op-col is the reason to have an agent, and only a per-node process supports it. A per-pod run then serves as the control that separates "cost of a process boundary" from "cost of sharing a node agent".

Option D deserves a second look for a different purpose. It would give the sidecar the agent's algorithm (bounded step included) with one implementation and no ring, which removes the C++/Rust parity problem of Q15. It delivers none of Phase 2's goals.

**What would flip it.** Op-col leaving the paper's scope. Then B wins on isolation and CPU accounting, D on comparability.

### Q12. What happens to the ingress?

**Evidence.**

- The in-process C++ ingress interoperates with agent-held frontend sockets, checked field by field against `wire.rs`: length, kind, credit counts, id, fan-out byte, send time, and the RTT/dwell field all agree. The agent replies to the request's source address, so each grant returns to the ingress thread that asked. The agent's server side ignores the id, so v2's concurrent requests work.
- One mismatch: the ingress config accepts priority 0..3 (`ingress.cc:45`), and the agent rejects values above 2. The sidecar also fails there (`credit_queue.at(3)` with 3 levels). Restrict the config to 0..2.
- Service names in a real `Hello` versus the ingress's `ingress_service` remain unchecked.
- The agent contains no AIMD and no admission code.
- reborn-ingress accepts HTTP/1 and emits gRPC to the frontend. Roshanfer's Go entry apps expose HTTP/1 handlers, so reborn-ingress fits the Rust apps and not the Go apps. It reaches the agent through the reborn shim and lists `agent-core` only as a dev-dependency for tests.
- The "head-drop" in earlier sections misnames the mechanism: `Ingress::enqueue` rejects the arriving request with 503 when the queue is at its cap. The queue head never drops.

| Option | Work | Performance | Failure and operations | Comparability |
| --- | --- | --- | --- | --- |
| A. C++ ingress stays fully in-process | Almost none: restrict priority to 0..2 | Today's; no agent on the ingress path | Ingress needs no agent on its node | Identical ingress in sidecar and agent runs |
| B. C++ ingress relays; the agent issues its credits; AIMD and 503 stay in the relay | Root `NewRpc` (parent 0), `Release` dequeues; remove `ingress_pre/post_credit`; solve one thread per API against one ring pair | One ring hop and wake per request | Agent restart kills the ingress | Agent late-binds FCFS by arrival; small difference from the queue-head rule |
| C. AIMD and admission move into the agent | New arrival and decision messages, a response-time record, an AIMD port into `agent-core` | A synchronous round trip per arrival | As B | New code path; duplicates reborn-ingress's port |
| D. Replace it with reborn-ingress | None for Rust apps; for Go apps the frontend relay must accept gRPC | Tokio plus a shim thread | Needs an agent on the ingress node | Different stack from the C++ baseline |

**Recommendation: A.** It costs nothing and holds the ingress constant across the comparison, so any difference between runs comes from the mesh credit path.

**What would flip it.** Phase 2 running the Rust apps. Then D.

### Q13. Do multi-threaded mesh sidecars need support?

**Evidence.** The question mostly dissolves. The sidecar aborts when a mesh pod sets `num_threads > 1` (`config.cc:276` on v2, `:264` on main); the message cites per-thread RPC id maps, shared stats, and a shared id counter. All 47 committed configs with more than one thread configure an ingress, which runs one thread per API (`main.cc:75`). Without the guard, the kernel would hash every grant from one peer to one fixed thread's socket while the parked RPC sits in another thread's map (inference). An earlier section of this document claimed mesh configs with 2 and 3 threads exist; that was wrong and now reads correctly.

| Option | Work | Agent changes | Comparability |
| --- | --- | --- | --- |
| A. Keep the one-thread rule for agent-backed mesh pods | None | None | Identical: the sidecar cannot do more today |
| B. One `Hello` per thread | Per-thread UDP port or BPF steering; split limits and credit queue | None, but more instances | Changes semantics: threads stop sharing a credit queue |
| C. Shared app-to-agent ring, per-thread release rings | Thread id in `NewRpc`; extend `Hello` | Instance with N release rings | Preserved |
| D. One ring pair; the sidecar forwards each `Release` to the owning thread | Per-thread slot ranges; cross-thread hand-off; fix the thread-local maps the guard protects | None | Preserved |

**Recommendation: A.** Scale a service with replicas, which the generator supports. The multi-thread case survives only at the ingress, and Q12's option A keeps the ingress off the ring.

**What would flip it.** A mesh service whose relay saturates one thread at target load. Then D, which mirrors how the shim already serves a multi-threaded app.

### Q14. Which ring?

**Evidence.**

- The ring choice barely moves grant latency. In sleep mode the ring adds about two wakes (roughly 9 µs) to a grant round trip near 100 µs; the UDP hops dominate. No option shortens the 4.4 µs wake.
- reborn-ring's sleep protocol follows Dekker's pattern: the consumer stores `sleeping = 1`, fences (SeqCst), and re-checks; the producer fences, loads, and swaps (`ring.rs:134-159`). Both sides need a StoreLoad barrier. A C++ port must reproduce that fence exactly.
- Capacities come from the region header (`region.rs:98-124`), so a sidecar may create a small ring (2^12 slots) instead of the 20 MiB default.
- The v2 sidecar aborts when a mesh pod sets `num_threads > 1` (`src/config.cc:276`). Each ring therefore has one producer and one consumer per direction.
- The sidecar loop offers a natural batch: push every record produced by one CQE drain, then fence once and ring the doorbell at most once.
- A futex doorbell fails today: mio cannot wait on a futex, so the agent would need a helper thread per pod, poll mode, or io\_uring.

| Option | Sidecar work | Agent work | Cost per RPC | Correctness risk | Later |
| --- | --- | --- | --- | --- | --- |
| A. C++ port of layout v1 | About 150 lines ring, 80 region, 250 `Hello` and record codecs, plus loop hooks | None | About 0.25 µs CPU; wake 4.4 µs | Transcription only; loom still covers the algorithm | Eventfd works under epoll and io\_uring; no layout change when the agent migrates |
| A'. Same layout through a Rust static library and C ABI | About 100 lines of glue; cargo in the sidecar's Docker build | Small `ffi.rs` in reborn-ring | Same, plus about 2 ns per call | None new: the loom-verified code runs unchanged | Same as A |
| B. New SPSC ring, layout v2 | As A, plus layout design | Second ring implementation, version dispatch, new loom models | Saves about 10 ns per record | New algorithm on both sides | Two layouts to carry |
| C. SPSC with futex doorbell | `IORING_OP_FUTEX_WAIT` (kernel 6.7+, liburing 2.5+) | Helper thread per pod, poll mode, or io\_uring first | At best 0.3 µs per wake | New protocol; kernel floor | Sensible only after the agent runs io\_uring |
| D. Unix socket, no shared memory | Smallest: a send SQE and a multishot recv | New transport; EAGAIN handling replaces abort-on-full | 8.4 µs and 8+ syscalls; 17% of a core per pod at 20k RPS, half on the single agent thread | No atomics, but partial failures appear | Throwaway |
| E. `IORING_OP_MSG_RING` doorbell | Pass the io\_uring fd in `Hello` | Agent needs its own io\_uring to send | Saves perhaps 0.5 µs | Agent holds the sidecar's ring fd past its death; payload still needs the shared ring | Revisit after agent io\_uring |

**Recommendation: A, with the layout definition in `reborn-ring`.** Add a hand-written `include/reborn_ring.h` (about 40 lines of offsets) and a header-only C++ client under `cxx/`; the sidecar pulls it in as a submodule. One version number then covers both the shim and the sidecar. A separate roshanfer-ring repo forks the layout from the shim.

Test the port four ways: a cross-language stress test (extend `reborn-ring/tests/stress.rs` with a C++ peer), TSAN on a two-thread C++ test, matching offset asserts in Rust and C++, and a disassembly check of the fence.

**What would flip it.** A port bug in the stress test, or a wish for zero reimplemented atomics, points to A'. An agent migration to io\_uring reopens C and E. The MSG\_RING analysis rests on kernel knowledge, not a test.

### Q15. How long does the in-process credit path live?

**Evidence.** The credit code touches the relay at four points, and they coincide with the four records: new egress request (`state.cc:612-680`, NewRpc), grant (`:682-755`, Release), egress response (SubResIn), ingress response (FullResOut). A runtime `if (config.credit_backend)` at about six sites costs 1–2 ns per event; no `#ifdef` needed (inference). The agent is already a Rust port of this logic (`instance.rs:598` cites `state.cc:600`), so two implementations exist today.

| Option | Work | Risk | Research value |
| --- | --- | --- | --- |
| A. Keep both forever | Six branch sites; every algorithm change written in C++ and Rust | Parity drift grows without bound | A permanent in-process baseline |
| B. Keep both until the agent path reproduces results, then delete | Same sites, temporary | Low | Same-binary A/B isolates the cost of separation, once |
| C. Cut over directly; compare across branches | Least code | The ring integration changes the event loop, so a branch comparison mixes relay changes with credit location | Weak: df21ee2 becomes a stale baseline |

**Recommendation: B, with the in-process algorithm frozen.** New features (bounded step, op-col) land only in the agent. Record the "same relay, credit in-process versus in agent" experiment before deleting.

**What would flip it.** To A: the paper needs the in-process baseline rerun after each algorithm change. To C: the agent's semantics diverge on purpose before parity, which empties the same-binary comparison.

### Q16. Do the shared components keep their reborn names?

**Evidence.** `reborn` appears 276 times in reborn-agent, 35 in reborn-ring, 513 in reborn-shim, and 4,855 in reborn-benchmarks (`/run/reborn` alone: 336 times in 182 files). The socket path already reads `REBORN_SOCKET` (`agent-io/src/config.rs:44,53`). The magic `RBRNRING` is a compile-time constant; changing it breaks the shim.

| Option | Work | Compatibility | Paper angle |
| --- | --- | --- | --- |
| A. Keep reborn names | One sidecar config key for the socket path | Shim and every reborn deployment untouched; one agent serves both systems | Repo names differ from paper names; anonymize once at artifact time |
| B. Rename to roshanfer-\* | About 300 edits in agent and ring, plus git URLs, the magic, and about 570 deployment references | Breaks the shim and reborn-benchmarks unless renamed too | One name, but only if reborn retires |
| C. Neutral name, configurable paths | Mostly done already | Same as A | A third name to explain |

**Recommendation: A.** Q14's option A requires `RBRNRING` version 1 anyway.

**What would flip it.** A paper that presents one system with reborn as an internal codename: run one scripted rename at artifact time.

### Q17. How does priority reach the agent?

**Evidence: it does not reach the mesh today, in either system built on the sidecar.**

- The sidecar sets `priority` and `deadline` only by parsing request headers (`rpc_message.cc:131-139`, `359-366`). A mesh credit request sends the egress RPC's own field (`state.cc:647,653,668`).
- No entry app forwards the header. The generated handler sends `api`, `rpc-id`, `rpc-local-id` (`service_gen.go:741`), plus `deadline` on v2. The hotel frontend and social nginx drop both.
- `RPCMessage::priority` is missing from the constructor's initializer list, and `clear()` never resets it (`rpc_message.cc:29-31`, `200-243`). Pooled objects keep a stale or indeterminate value; the `priority == -1` guard at `state.cc:349` cannot catch that.
- Runs complete, and values above 2 would throw in `credit_queue.at()`, so mesh requests carry 0 in practice (inference). Benchmark `leaf-1-2-p-2-1` sets a non-zero API priority that never reaches mesh scheduling.
- The correct values exist in one place: the frontend sidecar's ingress-side RPC, where the C++ ingress injected them.
- Reborn differs: the shim carries priority and deadline in a task-local context and re-injects them (`ctx.rs:14-73`).

The relay already holds every other `NewRpc` field: route, parent endpoint (`get_ingress_rpc`), P (`local_id >> 32`), arrival time, and, on v2's generated apps, the deadline.

| Option | Work | Past results | Phase 2 |
| --- | --- | --- | --- |
| a. Send priority 0 | Trivial | Matches the sidecar's de facto behavior | The agent schedules one priority class in the mesh; EDF works only where apps forward `deadline` |
| b. The relay copies priority and deadline from its ingress-side RPC onto egress requests; initialize and clear the field | About 20 lines in `forward_request` and `protocol_client` | Fixes a sidecar bug, so reruns diverge wherever priority mattered | Real priorities and deadlines at every hop, hotel and social included, with no app change |
| c. Change the apps to propagate the headers | 3 generator templates and 5 hand-written handlers | As b | As b |

**Recommendation: b, behind the same explicit-key discipline as the roshanfer-mode guards, applied to the sidecar baseline and to Phase 2 alike.** Initialize the field regardless; reading an uninitialized integer is a bug under any option. Rerun `leaf-1-2-p-2-1` to learn how much the fix moves.

**What would flip it.** A requirement that earlier sidecar results stay bit-for-bit comparable. Then a, with the initialization fix only.

This finding bears on the roshanfer-mode guards: the paper's priority experiments exercised priority at the ingress and the frontend's credit queue, not deeper in the mesh. Confirm that reading against Figure 15c before interpreting any rerun.

# Things to add to Phase 2

- [] desinging a simple in-memory logging system for sidecars with an /dump endpoint for collection. No extra thread or persistence needed.
- [] With the new logging system check the maximum number of inflights so that we can potentially reduce the size of connection pool at Ingress and frontends.
