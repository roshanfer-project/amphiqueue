This is a research project in systems. Details are important. Use direct and clear language when communicating. Do not assume anything, always ask clarifying questions if necessary.

Simplicity comes first. Avoid complicated algorithms for corner cases of a design. When such corner cases show up, treat them as a sign that the high-level design is wrong, and simplify the design so the cases do not arise.

## Presenting plans and changes

I need to keep a working mental model of this codebase without reading every line, so lead with what matters and keep the rest brief.

**When presenting a plan (before writing code), put these first:**
1. **Interfaces:** new or changed public APIs, function signatures, types, schemas, config, and file or module boundaries.
2. **State:** what state is added or changed, where it lives, who owns it, and its lifecycle (including concurrency and caching concerns).
3. **Data flow:** how data moves through the change, from input to output, naming the components it passes through.
4. **Risks and uncertainty:** invariants you're relying on, assumptions you couldn't verify, and anything that deviates from existing patterns.

Then list the remaining changes (glue code, renames, boilerplate, simple tests) in one line each, or summarize them as a group. Don't give them equal weight.

**When reporting finished work:**
- Say which 2–3 hunks deserve a careful read, and why.
- Say what you did not test or verify.

**Don't:** narrate every file touched, restate the diff in prose, or present trivial and critical changes with the same emphasis. If a change is purely mechanical, say so in a few words.

# Writing guide/style
For design documents, your writing style should be top-down. Use the following guidlines in your writing: Vary sentence length and structure; avoid repetitive vocabulary.

Prefer active voice and name the agent.
Keep subjects close to their verbs.
Use concrete nouns and vivid verbs.
Remove cluttering words (e.g., dummy it/this/that/there, forms of be, dead-weight phrases such as "As it is well known").
Replace predictable academic verbs (e.g., show, indicate).
Minimise nominalisations (-ance, -ence, -ity, -ness, -ion, -ment, -ism).
Reduce prepositional chains.
Illustrate abstract ideas with concrete examples.
Avoid adverbs that don't add meaning (e.g., very, really, basically, generally)
Use illustrative diagrams and visuals to accompany technical details. Never use ASCII diagrams; use rendered diagrams (e.g., images or SVG) instead.

For slides, give each slide one topic. Keep slides simple: when a slide needs two ideas, split it into two slides.

# Coding and testing guidlines
The general rule here again is simplicity. If something is complicated to implement or introduces a lot of corner cases then the initial plan is probably wrong and you need to bring me in the loop to chnage the design.

## C++-specific
Use modern C++ (C++ 11 onwards).
Always prefer moving objects instead of copying unless it is necessary with my explicit approval.
Avoid using raw pointer and use smart ones instead.

## Review
After a implementing a functionality, start a subagent with fresh context window to check your implementation.
If you want to write tests, present what is your plan for testing by providing short and to-the-point description of exact functionality we want to test.

## Running tests
Run from the repo root unless noted.
- Python (`exec/`): tests live in `exec/tests/`. Run one with `.venv/bin/python -m exec.tests.<module>` (e.g. `exec.tests.test_cpu_clock`).
- Sidecar (C++ gtest): `cd benchmarks/sidecar && ./build.sh Release && cd build && ctest`. Set `SIDECAR_CONFIGMAP_ROOT=<repo>/benchmarks` to make `config_test` also parse every generated ConfigMap.
- Config generator (Go): `cd benchmarks/callgraph-framework && go test ./gen`.
- Generated configs: `benchmarks/tests/generate_all.sh` regenerates every benchmark; `git status` must show no unexpected diff.

# Cluster and run instructions

Full reference: `docs/execution-modes.md`. Read it instead of rediscovering the run path.

- **Which machine is this?** Read only these keys from `config.env` (never print the rest): `grep -E '^(CONTROL_ON_CLUSTER|REQUIRE_REMOTE|NUM_GENERATORS)=' config.env`.
  - `CONTROL_ON_CLUSTER=1`, `REQUIRE_REMOTE=1`: this clone is on CloudLab node0, the control node.
  - `CONTROL_ON_CLUSTER=0`, `REQUIRE_REMOTE=1`: this machine (e.g. octopus1) sits outside the cluster and drives it through `manifest.xml`.
  - `REQUIRE_REMOTE=0`: hosts come from `hosts.txt`.
- **Launch:** `./run_tests.sh --remote --bench <name> [--namespace <ns>] [--type <t>] [--system <s>] [--comment <label>]`. The generator count comes only from `NUM_GENERATORS`; there is no CLI flag. One run at a time per machine (lock in `/tmp`). Output lands in `exp_runs_test/<run_id>/`. Check the ingress logs for FATAL before trusting a number.
- **Uncommitted changes:** manifests, ConfigMaps, `deploy.sh` and `exec/` come from this working tree and always take effect; images (sidecar included) are built from it only with `SKIP_BUILD=0`; `create.sh` and the cpu-stats-exporter apply only when the cluster is created. rwg and `benchmarks/<bench>/run.sh` / `rwg_phases.sh` run from the nodes' checkout of `origin/<branch>`, so they need a commit and push.
