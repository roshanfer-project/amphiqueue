This is a research project in systems. Details are important. Use direct and clear language when communicating. Do not assume anything, always ask clarifying questions if necessary.

Simplicity comes first. Avoid complicated algorithms for corner cases of a design. When such corner cases show up, treat them as a sign that the high-level design is wrong, and simplify the design so the cases do not arise.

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

