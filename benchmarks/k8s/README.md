# K3s cluster scripts

Create, reset, and delete the K3s cluster that runs the benchmarks. `run_tests.sh` calls these as needed; run them by hand only to manage a cluster directly.

```text
k8s/
├── create.sh                  install K3s server + agents, write kubeconfig, deploy cpu-stats-exporter
├── delete.sh                  uninstall K3s everywhere, remove local kubeconfig (destructive)
├── reset.sh                   delete.sh, then create.sh (destructive)
├── install_cpu_stats.sh       apply the cpu-stats-exporter DaemonSet
├── cpu-stats-daemonset.yaml   DaemonSet manifest
├── cpu-stats-exporter/        per-node CPU stats image
└── config.env                 K3s version, CIDRs, kubelet reservations, CPU manager policy
```

`create.sh` leaves a Ready cluster alone; otherwise it runs `delete.sh` first, then installs. It also builds the `cpu-stats-exporter` image with Docker and pushes it to `REGISTRY`.

## Requirements

- SSH from the control machine to every node, and passwordless sudo on each.
- A hosts file with one `user@host` per line: the repository's `hosts.txt`, or `HOSTS_FILE`. The scripts skip the first `NUM_GENERATORS` lines; the next host becomes the K3s server and the rest become agents.

## Cluster settings

- **Networking:** Flannel `host-gw` (nodes must share an L2 network), Traefik disabled, NodePort range `3000-32767`.
- **CPU pinning:** kubelet runs the `static` CPU manager, so pods with integer CPU requests get exclusive cores.
- **Public NodePorts blocked:** `create.sh` drops new connections to ports 3000–3009 that arrive on a node's public interface, and a systemd unit (`block-public-nodeports.service`) restores the rule at boot. Internet scanners hitting the ingress NodePort had crashed the ingress sidecar. Reach NodePorts through the private `10.10.1.x` addresses, also from inside the cluster.
