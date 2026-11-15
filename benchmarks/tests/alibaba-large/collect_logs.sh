#!/bin/bash
MODE=${1:-${SYSTEM:-plain}}
OUTPUT_DIR=${OUTPUT_DIR:-./logs}
mkdir -p "$OUTPUT_DIR"
declare -a log_pids=()
for svc in ms-12657 ms-14758 ms-18750 ms-19439 ms-21298 ms-25781 ms-25806 ms-2687 ms-33572 ms-38190 ms-40087 ms-41667 ms-43032 ms-43754 ms-44246 ms-45067 ms-51783 ms-51787 ms-53792 ms-56113 ms-5720 ms-58796 ms-62039 ms-64512 ms-66921 ms-67465 ms-70124 ms-7103 ms-9105 ms-64512-grpc rajomon-client; do
  for pod in $(kubectl get pods -l app=$svc -o jsonpath='{.items[*].metadata.name}'); do
    (
      kubectl logs "$pod" > "$OUTPUT_DIR/${pod}.log" 2>&1
      if [ "$MODE" = "roshanfer" ] || [ "$MODE" = "amphiqueue" ] || [ "$MODE" = "amphiqueue-fcfs" ] || [ "$MODE" = "amphiqueue-edf" ]; then
        {
          kubectl logs "$pod" -c sidecar --previous 2>/dev/null || true
          kubectl logs "$pod" -c sidecar
        } > "$OUTPUT_DIR/${pod}-sidecar.log" 2>&1
      fi
      if [ "$MODE" = "envoy" ]; then
        kubectl logs "$pod" -c envoy > "$OUTPUT_DIR/${pod}-envoy.log" 2>&1
      fi
    ) &
    log_pids+=($!)
  done
done
for pid in "${log_pids[@]}"; do wait "$pid" || true; done

if [ "$MODE" = "roshanfer" ] || [ "$MODE" = "amphiqueue" ] || [ "$MODE" = "amphiqueue-fcfs" ] || [ "$MODE" = "amphiqueue-edf" ]; then
  declare -a ing_pids=()
  for pod in $(kubectl get pods -l app=ingress -o jsonpath='{.items[*].metadata.name}'); do
    (
      {
        kubectl logs "$pod" -c sidecar --previous 2>/dev/null || true
        kubectl logs "$pod" -c sidecar
      } > "$OUTPUT_DIR/${pod}-sidecar.log" 2>&1
    ) &
    ing_pids+=($!)
  done
  for pid in "${ing_pids[@]}"; do wait "$pid" || true; done
fi

if [ "$MODE" = "envoy" ] || [ "$MODE" = "p2c" ] || [ "$MODE" = "wrr" ]; then
  declare -a ing_pids=()
  for pod in $(kubectl get pods -l app=ingress -o jsonpath='{.items[*].metadata.name}'); do
    (
      kubectl logs "$pod" -c envoy > "$OUTPUT_DIR/${pod}-envoy.log" 2>&1
    ) &
    ing_pids+=($!)
  done
  for pid in "${ing_pids[@]}"; do wait "$pid" || true; done
fi

if [ "$MODE" = "envoy" ]; then
  ENVOY_METRICS_DIR=${ENVOY_METRICS_DIR:-./metrics/envoy}
  mkdir -p "$ENVOY_METRICS_DIR"
  declare -a stats_pids=()
  for svc in ms-12657 ms-14758 ms-18750 ms-19439 ms-21298 ms-25781 ms-25806 ms-2687 ms-33572 ms-38190 ms-40087 ms-41667 ms-43032 ms-43754 ms-44246 ms-45067 ms-51783 ms-51787 ms-53792 ms-56113 ms-5720 ms-58796 ms-62039 ms-64512 ms-66921 ms-67465 ms-70124 ms-7103 ms-9105 ms-64512-grpc rajomon-client ingress; do
    for pod in $(kubectl get pods -l app=$svc -o jsonpath='{.items[*].metadata.name}' 2>/dev/null); do
      [ -z "$pod" ] && continue
      app=$(kubectl get pod "$pod" -o jsonpath='{.metadata.labels.app}' 2>/dev/null)
      [ -z "$app" ] && continue
      ( kubectl cp "$pod:/tmp/envoy_stats.csv" "$ENVOY_METRICS_DIR/${app}.csv" -c envoy-stats 2>/dev/null || true ) &
      stats_pids+=($!)
    done
  done
  for pid in "${stats_pids[@]}"; do wait "$pid" || true; done
fi

if { [ "$MODE" = "roshanfer" ] || [ "$MODE" = "amphiqueue" ] || [ "$MODE" = "amphiqueue-fcfs" ] || [ "$MODE" = "amphiqueue-edf" ]; } && [ "${COLLECT_SIDECAR_METRICS:-}" = "1" ]; then
  # Sidecar thread i serves its in-memory metrics on 127.0.0.1:(5000+i)/dump;
  # fetch t0, t1, ... until a port does not answer.
  fetch_metrics() {
    local pod=$1 stem=$2 i=0
    while kubectl exec "$pod" -c sidecar -- wget -qO- "http://127.0.0.1:$((5000 + i))/dump" > "$OUTPUT_DIR/${stem}.metrics.t$i" 2>/dev/null; do
      i=$((i + 1))
    done
    rm -f "$OUTPUT_DIR/${stem}.metrics.t$i"
  }
  declare -a cp_pids=()
  for svc in ms-12657 ms-14758 ms-18750 ms-19439 ms-21298 ms-25781 ms-25806 ms-2687 ms-33572 ms-38190 ms-40087 ms-41667 ms-43032 ms-43754 ms-44246 ms-45067 ms-51783 ms-51787 ms-53792 ms-56113 ms-5720 ms-58796 ms-62039 ms-64512 ms-66921 ms-67465 ms-70124 ms-7103 ms-9105 ms-64512-grpc rajomon-client; do
    for pod in $(kubectl get pods -l app=$svc -o jsonpath='{.items[*].metadata.name}' 2>/dev/null); do
      fetch_metrics "$pod" "${pod}-sidecar" &
      cp_pids+=($!)
    done
  done
  for pod in $(kubectl get pods -l app=ingress -o jsonpath='{.items[*].metadata.name}' 2>/dev/null); do
    fetch_metrics "$pod" "${pod}-ingress-sidecar" &
    cp_pids+=($!)
  done
  for pid in "${cp_pids[@]}"; do wait "$pid" || true; done
fi

echo "Logs collected."
