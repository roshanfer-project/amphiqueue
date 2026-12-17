# alibaba-large

A 29-service graph from the Alibaba microservice traces: service `S_6624825`, trace `T_20896218181`.

Regenerate from `callgraph.json`:

```bash
cd ../../callgraph-framework
go run ./cmd/gen -systems ../../configs/systems.json -o ../tests/alibaba-large ../tests/alibaba-large/callgraph.json
```

`run_tests.sh --bench alibaba-large` builds, deploys, and runs it. By hand: `./build.sh [tag] && ./deploy.sh <system>`.
