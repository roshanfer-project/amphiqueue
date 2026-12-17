# Call graph framework

Turns a `callgraph.json` into a runnable microservice benchmark: Go services, Kubernetes manifests for every system, and the scripts that build, deploy, and load it.

```text
callgraph-framework/
├── cmd/gen/                   generator CLI
├── cmd/viz/                   call graph visualizer (PDF)
├── gen/                       code generation: services, manifests, Envoy, Rajomon, DAGOR
├── viz/                       graphviz and matplotlib rendering
└── envoy-stats-exporter/      Envoy stats sidecar image
```

## Usage

```bash
go run ./cmd/gen -systems ../../configs/systems.json -o ../tests/<name> ../tests/<name>/callgraph.json
```

The output directory gets the Go services, `k8s/` manifests, `build.sh`, `deploy.sh`, `destroy.sh`, `run.sh`, `collect_logs.sh`, `entry_path.txt`, `callgraph.pdf`, and `mode-comparison.md` / `.csv`. The mode comparison lists, per system, each service's replicas, app and sidecar CPU limits, `GOMAXPROCS`, and sidecar thread and admission settings, with cluster totals. Run `go mod tidy` in the output directory if you open it as a Go module.

`../tests/generate_all.sh` regenerates every benchmark.

**Requirements:** Go 1.25+, `protoc` with `protoc-gen-go` and `protoc-gen-go-grpc`, graphviz, and Docker with Buildx for the images.

### Visualizer

```bash
go run ./cmd/viz <callgraph.json> [-o callgraph.pdf]          # graphviz view
go run ./cmd/viz -paper a.json [b.json …] -o figure.pdf        # endpoint-level figure, ACM style
```

`-paper` renders with `viz/render_service_pdf.py` and needs the repository's `.venv` (`pip install -r requirements.txt`). Several graphs share one legend; `render_service_pdf.py --titles` adds subfigure titles.

## Call graph format

A graph has `nodes` (services) and `edges` (calls). A synthetic `USER` node and its edge mark the entry API.

```json
{
  "nodes": [
    { "id": "USER", "interfaces": [{ "name": "USER" }] },
    { "id": "frontend", "interfaces": [{ "name": "api", "avg_rt": 1.0, "slo": 100, "priority": 1 }] },
    { "id": "backendA", "interfaces": [{ "name": "svc", "avg_rt": 1.0 }] },
    { "id": "backendB", "interfaces": [{ "name": "svc", "exponential": { "mean": 2.0 } }], "replicas": 2 }
  ],
  "edges": [
    { "source": "USER", "target": "frontend:api" },
    { "source": "frontend:api", "target": "backendA:svc", "api": "api", "parallel": true },
    { "source": "frontend:api", "target": "backendB:svc", "api": "api", "parallel": true }
  ]
}
```

### Nodes

| Field | Default | Meaning |
| --- | --- | --- |
| `id` | required | Service name |
| `interfaces` | required | Endpoints (below) |
| `cpu` | 1 | App CPU; also the sidecar's `cpu_count` |
| `replicas` | 1 | Instances. Used by `amphiqueue*`, `p2c`, `wrr`, `rajomon-lb`, `dagor-lb`; other systems run one |
| `sidecar_cpu` | 1 | Sidecar threads. Pods get 2× this CPU in `roshanfer`, 1× in `amphiqueue*`; the ingress pod gets 2 × the number of APIs. In `amphiqueue*` the sidecar's `cpu_count` is `cpu / replicas` |
| `over_commitment` | per system | Sidecar admission slack in [0, 1]; defaults from `configs/systems.json` (`roshanfer` 0, `amphiqueue*` 1) |
| `extra_limit` | 0 | Integer added to the sidecar's admission limits |
| `connection_pool_size` | 200 | Entry service only: ingress and frontend connection pools |

### Interfaces

Each interface has a `name`; entry interfaces add `slo` (ms) and `priority`. Every interface except `USER` sets exactly one service time, in milliseconds:

- `avg_rt`: constant busy loop (calibrated at 320 iterations per ms);
- `exponential`: `{ "mean": m }`;
- `bimodal`: `{ "rt": [t0, t1], "prob": [p0, p1] }`, probabilities in (0, 1) summing to 1.

Random draws use the `ROUTING_SEED` environment variable when set. Examples: [`chain-2-bimodal`](../tests/chain-2-bimodal/callgraph.json), [`fanin-lb`](../tests/fanin-lb/callgraph.json).

### Edges

`source` and `target` are `service:interface`. `api` names the entry API the call belongs to (`f1`, not `frontend:f1`); set it on every internal edge of a multi-API graph. An edge without `api` applies to all APIs.

Two or more edges leaving the same interface for the same API form a fan-out group, which must be one of:

- **Sequential:** no `weight` and not all `parallel: true`. Calls run in order.
- **Parallel:** every edge `parallel: true`. Calls run concurrently.
- **Weighted:** every edge has `weight`, summing to 1. Each request takes one edge at random (a dynamic call graph).

### Optional top-level fields

| Field | Applies to | Meaning |
| --- | --- | --- |
| `features` | all | Compile-time toggles. `queueing_delay_export` adds a queueing-delay histogram at some per-request cost |
| `load_balancing_policy` | `rajomon-lb`, `dagor-lb` | gRPC policy: `least_request` (default), `round_robin`, or `weighted_round_robin` |
| `dagor` | `dagor`, `dagor-lb` | Defaults for `queuing_thresh_ms` (2), `alpha` (0.45), `beta` (0.01) |

### Generated services

The entry service serves HTTP/1 at `/{interface}` (see `entry_path.txt`); the others serve gRPC. The entry service tags outbound calls with gRPC metadata `api`, and downstream handlers pick their calls by it. Behind a sidecar, the entry service also forwards the `rpc-id`, `rpc-local-id`, and `deadline` headers the sidecar adds, so downstream sidecars can tie each call to its request and schedule by deadline.

A sidecar's `mapping` lists downstreams per gRPC method as a union over APIs, so it can over-approximate dependencies when calls differ by API.

## Systems

`deploy.sh <system>` deploys one of these modes; `destroy.sh <system>` removes it. The mode list is fixed in `gen/deploy_spec.go`.

| Mode | Data path | Replicas | Load balancing |
| --- | --- | --- | --- |
| `plain` | Kubernetes Services | no | kube-proxy |
| `roshanfer` | Sidecar in every pod, sidecar ingress | no | kube-proxy |
| `amphiqueue`, `amphiqueue-fcfs`, `amphiqueue-edf` | Sidecar in every replica pod, sidecar ingress | yes | Sidecar: least-waiting replica |
| `p2c`, `wrr` | Envoy ingress, gRPC between services | yes | gRPC client: `least_request` / `round_robin` |
| `envoy` | Envoy sidecars | no | Envoy |
| `rajomon`, `dagor` | gRPC with Rajomon / DAGOR interceptors | no | kube-proxy |
| `rajomon-lb`, `dagor-lb` | As above | yes | gRPC client, `load_balancing_policy` |

- **AmphiQueue modes** differ only in late binding: none, FCFS, or EDF. The generator reads `late_binding` and `ingress_concurrent_credit_requests` from `configs/systems.json`. Services deploy one dependency level at a time, leaves first, so upstream sidecars find their downstreams at startup.
- **Replicated modes** run Deployments with `cpu / replicas` CPU per replica behind headless Services; clients discover every pod by DNS.
- **Rajomon and DAGOR** reach the entry service through a `rajomon-client` pod on NodePort 3000. Rajomon's knobs (`priceUpdateRate`, `latencyThreshold`, `tokenUpdateRate`, `priceStep`, `tokenUpdateStep`) and DAGOR's `Alpha` and `Beta` come from the shell environment at deploy time.

## Deploy-time overrides

`deploy.sh` reads these environment variables; the executor sets them from an experiment's `deploy_env`.

| Variable | Modes | Effect |
| --- | --- | --- |
| `SIDECAR_OVER_COMMIT` | `roshanfer`, `amphiqueue*` | Replaces every `over_commitment` in the sidecar ConfigMaps (needs `perl`) |
| `SIDECAR_AIMD_ERR_D`, `SIDECAR_AIMD_ERR_I`, `SIDECAR_AIMD_ADJ_D`, `SIDECAR_AIMD_ADJ_I`, `SIDECAR_SAFE_MULTIPLY` | `roshanfer` | Set the ingress AIMD parameters |
| `SIDECAR_GLOG_V`, `SIDECAR_GLOG_VMODULE` | `roshanfer`, `amphiqueue*`, with `debug` | Sidecar log verbosity (glog `GLOG_v`, `GLOG_vmodule`) |

`collect_logs.sh` also saves each sidecar thread's in-memory metrics when `COLLECT_SIDECAR_METRICS=1`, which the executor sets under `--metrics`.

**Debug mode:** `./deploy.sh roshanfer debug` (or `amphiqueue* debug`) keeps crashed sidecar pods for inspection (`restartPolicy: Never` where Kubernetes allows it) and applies the glog variables. It needs [yq](https://github.com/mikefarah/yq) v4. A benchmark's `k8s/sidecar-debug-glog.env` can hold defaults; the environment wins.
