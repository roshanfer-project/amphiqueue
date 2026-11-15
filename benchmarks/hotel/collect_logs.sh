#!/bin/bash

OUTPUT_DIR=${OUTPUT_DIR:-"./logs"}
mkdir -p "$OUTPUT_DIR"

echo "Collecting logs to $OUTPUT_DIR..."

SERVICES="frontend profile search geo rate reservation user frontend-grpc rajomon-client"

declare -a log_pids=()
for svc in $SERVICES; do
  for pod in $(kubectl get pods -l app=$svc -o jsonpath='{.items[*].metadata.name}'); do
    (
      kubectl logs "$pod" > "$OUTPUT_DIR/${pod}.log" 2>&1
      {
        kubectl logs "$pod" -c sidecar --previous 2>/dev/null || true
        kubectl logs "$pod" -c sidecar
      } > "$OUTPUT_DIR/${pod}-sidecar.log" 2>&1 || rm -f "$OUTPUT_DIR/${pod}-sidecar.log"
      kubectl logs "$pod" -c app > "$OUTPUT_DIR/${pod}-app.log" 2>&1 || rm -f "$OUTPUT_DIR/${pod}-app.log"
    ) &
    log_pids+=($!)
  done
done

for pod in $(kubectl get pods -l app=ingress -o jsonpath='{.items[*].metadata.name}'); do
  (
    kubectl logs "$pod" > "$OUTPUT_DIR/${pod}.log" 2>&1
    {
      kubectl logs "$pod" -c sidecar --previous 2>/dev/null || true
      kubectl logs "$pod" -c sidecar
    } > "$OUTPUT_DIR/${pod}-sidecar.log" 2>&1 || rm -f "$OUTPUT_DIR/${pod}-sidecar.log"
  ) &
  log_pids+=($!)
done

for pid in "${log_pids[@]}"; do wait "$pid" || true; done

if [ "${COLLECT_SIDECAR_METRICS:-}" = "1" ]; then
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
  for svc in $SERVICES; do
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
