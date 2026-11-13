"""Runner: executes a concrete RunUnit and produces raw artifacts.

Responsibilities:
1. Deploy System (via deploy_system)
2. Execute Workload (via run) - Remote RWG execution
3. Teardown System (via teardown_system)
"""

from __future__ import annotations

import csv
import json
import logging
import os
import subprocess
import threading
import time
import traceback
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

from .config import Config
from .models import RunUnit, RunResult, is_sidecar_family, NO_IGNORE_ERRORS_SYSTEMS
from .utils import run_with_logging


def _salient_output_line(text: str, limit: int = 160) -> str:
    """One short line from load-generator output, preferring connection errors."""
    if not text:
        return ""
    lines = [ln.strip() for ln in text.splitlines() if ln.strip()]
    if not lines:
        return ""
    preferred = None
    for ln in lines:
        low = ln.lower()
        if "connection refused" in low or "error" in low or "fail" in low:
            preferred = ln
            break
    chosen = " ".join((preferred or lines[0]).split())
    if len(chosen) > limit:
        return chosen[: limit - 3] + "..."
    return chosen


def _exporter_time(ts: Optional[str]) -> Optional[float]:
    """Epoch seconds from the exporter's RFC3339Nano UTC timestamp; None if missing or malformed."""
    if not ts:
        return None
    try:
        head, _, frac = ts.rstrip("Z").partition(".")
        # Python parses at most 6 fraction digits; Go writes up to 9.
        return datetime.fromisoformat(head + "+00:00").timestamp() + float("0." + (frac or "0"))
    except ValueError:
        return None


def _measure_window(output_dir: Path, apis: List[str], warmup: int, cooldown: int) -> Optional[Tuple[float, float]]:
    """UTC epoch window that rwg/analyzer.py measures: first request + warmup to last request - cooldown."""
    import pandas as pd

    firsts, lasts = [], []
    for api in apis:
        p = output_dir / f"out-{api}.csv"
        if not p.is_file():
            continue
        ts = pd.to_datetime(pd.read_csv(p, usecols=["timestamp"])["timestamp"], utc=True, errors="coerce").dropna()
        if not ts.empty:
            firsts.append(ts.min().timestamp())
            lasts.append(ts.max().timestamp())
    if not firsts:
        return None
    start, end = min(firsts) + warmup, max(lasts) - cooldown
    return (start, end) if start < end else None


class ResourceMonitor:
    def __init__(self, raw_dir: Path, interval: float = 2.0):
        self.cpu_output_file = raw_dir / "cpu_metrics.csv"
        self.interval = interval
        self.stop_event = threading.Event()
        self.thread = threading.Thread(target=self._msg_loop, daemon=True)
        # Cache for rate calculation: (node, ns, pod, container) -> (timestamp, usage_nanoseconds)
        self.prev_cpu: Dict[Tuple[str, str, str, str], Tuple[float, int]] = {} 

    def start(self):
        # Init CPU CSV
        if not self.cpu_output_file.exists():
            with self.cpu_output_file.open("w") as f:
                writer = csv.writer(f)
                writer.writerow([
                    "timestamp", "node", "namespace", "pod", "container",
                    "utilization", "limit", "nr_throttled", "nr_periods",
                ])
                
        self.thread.start()

    def stop(self, window: Optional[Tuple[float, float]] = None):
        self.stop_event.set()
        if self.thread.is_alive():
            self.thread.join(timeout=5)
        self._write_utilization_summary(window)

    def _get_container_metadata(self) -> Dict[str, Dict[str, any]]:
        """Fetch container metadata from kubectl to map container ID -> pod info"""
        try:
            cmd = ["kubectl", "get", "pods", "--all-namespaces", "-o", "json"]
            res = subprocess.run(cmd, capture_output=True, text=True, check=True)
            pods_data = json.loads(res.stdout)
            
            # Build mapping: container_id -> {namespace, pod, container, limit}
            container_map = {}
            
            for pod in pods_data.get("items", []):
                ns = pod["metadata"]["namespace"]
                pod_name = pod["metadata"]["name"]
                
                # Build limits map
                limits = {}
                for container in pod["spec"].get("containers", []):
                    container_name = container["name"]
                    resources = container.get("resources", {})
                    cpu_limit_str = resources.get("limits", {}).get("cpu", "0")
                    limits[container_name] = self._parse_cpu_limit(cpu_limit_str)
                
                # Map container IDs
                for status in pod["status"].get("containerStatuses", []):
                    container_id_full = status.get("containerID", "")
                    if not container_id_full:
                        continue
                    
                    # Extract ID from "containerd://abc123" format
                    if "://" in container_id_full:
                        container_id = container_id_full.split("://", 1)[1]
                    else:
                        container_id = container_id_full
                    
                    container_map[container_id] = {
                        "namespace": ns,
                        "pod": pod_name,
                        "container": status["name"],
                        "limit": limits.get(status["name"], 0.0)
                    }
            
            logging.info(f"ResourceMonitor: Mapped {len(container_map)} containers")
            return container_map
        except Exception as e:
            logging.warning(f"ResourceMonitor: Failed to get container metadata: {e}")
            return {}
    
    def _parse_cpu_limit(self, cpu_str: str) -> float:
        """Parse Kubernetes CPU limit string to float (cores)"""
        try:
            if not cpu_str or cpu_str == "0":
                return 0.0
            if cpu_str.endswith("m"):
                return float(cpu_str[:-1]) / 1000.0
            return float(cpu_str)
        except Exception:
            return 0.0
    
    def _get_nodes_map(self) -> Dict[str, str]:
        """Returns mapping of NodeName -> InternalIP"""
        try:
            cmd = ["kubectl", "get", "nodes", "-o", "wide", "--no-headers"]
            res = subprocess.run(cmd, capture_output=True, text=True, check=True)
            mapping = {}
            for line in res.stdout.splitlines():
                parts = line.split()
                if len(parts) >= 6:
                    name = parts[0]
                    ip = parts[5] # INTERNAL-IP
                    mapping[name] = ip
            return mapping
        except Exception as e:
            logging.warning(f"ResourceMonitor: Failed to get node IPs: {e}")
            return {}

    @staticmethod
    def _throttle_csv_fields(container_data: Dict[str, Any], container: str) -> Tuple[str, str]:
        if container != "app":
            return ("", "")
        nr_throttled = container_data.get("nr_throttled", 0)
        nr_periods = container_data.get("nr_periods", 0)
        return (str(int(nr_throttled)), str(int(nr_periods)))

    def _fetch_metrics_bundle(self, node_name: str, node_ip: str) -> Tuple[str, str, Optional[Dict[str, Any]], Optional[str]]:
        """Fetch JSON from cpu-stats-exporter on node:9100. Used from thread pool — no logging here."""
        try:
            import urllib.request

            url = f"http://{node_ip}:9100/metrics"
            req = urllib.request.Request(url, headers={"User-Agent": "ResourceMonitor/1.0"})
            with urllib.request.urlopen(req, timeout=5) as response:
                data = response.read().decode("utf-8")
                return (node_name, node_ip, json.loads(data), None)
        except Exception as e:
            return (node_name, node_ip, None, str(e))

    def _msg_loop(self):
        node_map = self._get_nodes_map()
        
        # Fetch container metadata once at start and refresh periodically
        container_metadata = self._get_container_metadata()
        metadata_refresh_time = time.time()
        
        while not self.stop_event.is_set():
            start_t = time.time()
            ts_str = datetime.utcnow().isoformat()
            
            # Refresh metadata every 30 seconds
            if time.time() - metadata_refresh_time > 30:
                container_metadata = self._get_container_metadata()
                metadata_refresh_time = time.time()
            
            cpu_rows: List[List[Any]] = []
            current_time = time.time()
            sorted_pairs = sorted(node_map.items(), key=lambda x: x[0])

            bundles: List[Tuple[str, str, Optional[Dict[str, Any]], Optional[str]]] = []
            if sorted_pairs:
                with ThreadPoolExecutor(max_workers=len(sorted_pairs)) as ex:
                    bundles = list(
                        ex.map(
                            lambda p: self._fetch_metrics_bundle(p[0], p[1]),
                            sorted_pairs,
                        )
                    )

            fetch_errors: List[str] = []
            for node_name, node_ip, metrics_data, ferr in bundles:
                if ferr is not None:
                    fetch_errors.append(f"{node_name}({node_ip}): {ferr}")
                    continue
                assert metrics_data is not None

                containers = metrics_data.get("containers", [])
                # Time rates by the exporter's refresh, not by this poll: both run every 2 s, and
                # polling clock deltas read 0 then double when the two drift apart.
                sample_t = _exporter_time(metrics_data.get("timestamp")) or current_time

                for container_data in containers:
                    container_id = container_data.get("container_id", "")
                    cpu_nanos = container_data.get("cpu_usage_nanoseconds", 0)
                    
                    if not container_id:
                        continue
                    
                    # Look up metadata
                    metadata = container_metadata.get(container_id)
                    if not metadata:
                        logging.debug(f"No metadata for container {container_id[:12]}")
                        continue
                    if metadata["namespace"] != "default":
                        continue

                    ns = metadata["namespace"]
                    pod = metadata["pod"]
                    container = metadata["container"]
                    cpu_limit = metadata["limit"]
                    
                    key = (node_name, ns, pod, container)
                    rate = 0.0
                    
                    if key in self.prev_cpu:
                        prev_t, prev_nanos = self.prev_cpu[key]
                        dt = sample_t - prev_t
                        if dt <= 0:
                            continue  # exporter has not refreshed since the last poll; no new sample
                        if cpu_nanos >= prev_nanos:
                            # Calculate rate in cores/second
                            # (current_nanos - prev_nanos) / dt gives nanos/second
                            # Divide by 1e9 to convert to cores/second
                            rate = (cpu_nanos - prev_nanos) / (dt * 1e9)
                    
                    self.prev_cpu[key] = (sample_t, cpu_nanos)
                    
                    # Calculate unnormalized utilization (percentage * 100)
                    # rate is in cores/sec (e.g., 2.5 means 2.5 cores used)
                    # We want 0-500 scale where 500 = 5 cores at 100%
                    # So: utilization = rate * 100
                    utilization = rate * 100.0
                    
                    # Always log all containers found in metrics
                    # Rate will be 0 on first iteration, which is expected
                    cpu_rows.append([
                        ts_str, node_name, ns, pod, container,
                        f"{utilization:.2f}", f"{cpu_limit:.2f}",
                        *self._throttle_csv_fields(container_data, container),
                    ])

            if fetch_errors:
                sample = "; ".join(fetch_errors[:12])
                if len(fetch_errors) > 12:
                    sample += f"; … (+{len(fetch_errors) - 12} more)"
                logging.warning(
                    "ResourceMonitor: fetch failed for %d/%d nodes: %s",
                    len(fetch_errors),
                    len(node_map),
                    sample,
                )

            # Write Rows
            if cpu_rows:
                try:
                    with self.cpu_output_file.open("a") as f:
                        csv.writer(f).writerows(cpu_rows)
                except Exception as e:
                    logging.error(f"ResourceMonitor: Failed to write CPU CSV: {e}")

            elapsed = time.time() - start_t
            sleep_time = max(0.0, self.interval - elapsed)
            self.stop_event.wait(sleep_time)

    def _write_utilization_summary(self, window: Optional[Tuple[float, float]] = None):
        """Write min/avg/max utilization per container to cpu_utilization_summary.csv.

        With a (start, end) UTC epoch window, keep only samples whose whole interval lies inside it.
        """
        if not self.cpu_output_file.exists():
            return
        if window is None:
            logging.warning("ResourceMonitor: no load window; CPU summary uses all samples")
        summary_path = self.cpu_output_file.parent / "cpu_utilization_summary.csv"
        # (ns, pod, container) -> (utils list, limit)
        agg: Dict[Tuple[str, str, str], Tuple[List[float], float]] = {}
        try:
            with self.cpu_output_file.open() as f:
                reader = csv.DictReader(f)
                for row in reader:
                    try:
                        util = float(row["utilization"])
                        limit = float(row["limit"])
                        # Timestamps are naive UTC (datetime.utcnow()); a sample covers the interval before it.
                        t = datetime.fromisoformat(row["timestamp"] + "+00:00").timestamp()
                    except (KeyError, TypeError, ValueError):
                        continue
                    if window is not None and (t - self.interval < window[0] or t > window[1]):
                        continue
                    key = (row["namespace"], row["pod"], row["container"])
                    if key not in agg:
                        agg[key] = ([], limit)
                    agg[key][0].append(util)
        except Exception as e:
            logging.warning(f"ResourceMonitor: Failed to read cpu_metrics for summary: {e}")
            return
        if not agg:
            if window is not None:
                logging.warning(f"ResourceMonitor: no CPU sample inside load window {window}; no summary written")
            return
        try:
            with summary_path.open("w") as f:
                w = csv.writer(f)
                w.writerow(["namespace", "pod", "container", "utilization_min", "utilization_avg", "utilization_max", "limit"])
                for (ns, pod, container), (utils, limit) in sorted(agg.items()):
                    w.writerow([ns, pod, container, f"{min(utils):.2f}", f"{sum(utils) / len(utils):.2f}", f"{max(utils):.2f}", f"{limit:.2f}"])
        except Exception as e:
            logging.warning(f"ResourceMonitor: Failed to write utilization summary: {e}")


def _short_host(name: str) -> str:
    name = name.strip()
    if "@" in name:
        name = name.split("@", 1)[1]
    return name.split(".")[0] if name else ""


class Runner:
    def __init__(self, config: Config):
        self.config = config

    def _resolve_target_addr(self, unit: RunUnit) -> str:
        """NodePort host for generators. For sidecar family, the ingress Pod's node."""
        if is_sidecar_family(unit.system):
            try:
                cp = subprocess.run(
                    ["kubectl", "get", "pod", "ingress", "-o", "jsonpath={.spec.nodeName}"],
                    capture_output=True,
                    text=True,
                    timeout=15,
                )
                if cp.returncode == 0:
                    short = _short_host(cp.stdout)
                    if short:
                        return short
                logging.warning(
                    "TARGET_ADDR: kubectl get pod ingress failed: %s",
                    (cp.stderr or cp.stdout or "").strip()[:300],
                )
            except Exception as e:
                logging.warning("TARGET_ADDR: kubectl get pod ingress failed: %s", e)

        try:
            cp = subprocess.run(
                ["kubectl", "get", "nodes", "-o", "jsonpath={.items[0].metadata.name}"],
                capture_output=True,
                text=True,
                timeout=15,
            )
            if cp.returncode == 0:
                short = _short_host(cp.stdout)
                if short:
                    return short
            logging.warning("TARGET_ADDR: kubectl get nodes failed: %s", (cp.stderr or cp.stdout or "").strip()[:300])
        except Exception as e:
            logging.warning("TARGET_ADDR: kubectl failed: %s", e)

        deploy = unit.deployment_hosts[0] if unit.deployment_hosts else ""
        if deploy:
            try:
                cp = subprocess.run(
                    [
                        "ssh",
                        "-o", "StrictHostKeyChecking=no",
                        "-o", "UserKnownHostsFile=/dev/null",
                        deploy,
                        "hostname -s",
                    ],
                    capture_output=True,
                    text=True,
                    timeout=15,
                )
                if cp.returncode == 0:
                    short = _short_host(cp.stdout)
                    if short:
                        return short
            except Exception as e:
                logging.warning("TARGET_ADDR: ssh hostname failed: %s", e)

            short = _short_host(deploy)
            if short:
                return short

        return "node0"

    def build_system(self, bench: str, system: str, tag: str, status_file: Optional[Path] = None, log_path: Optional[Path] = None) -> None:
        """
        Builds the system using benchmarks/<bench>/build.sh.
        Checks for success status file to potentially skip.
        """
        script_path = Path("benchmarks") / bench / "build.sh"
        if not script_path.exists():
             # If build.sh doesn't exist, we assume no build needed or legacy?
             # User prompt implies we should add it. If missing, warn.
             logging.error(f"Build script not found: {script_path}. Skipping build.")
             return

        logging_msg = f"Building {system} for {bench} (Tag: {tag})..."
        logging.info(logging_msg)

        # Build Args
        cmd = [str(script_path), tag]
        if status_file:
            cmd.append(str(status_file))

        try:
             build_env = os.environ.copy()
             if system == "envoy":
                 build_env["SKIP_SIDECAR_BUILD"] = "1"
             run_with_logging(cmd, env=build_env, log_path=log_path)
             logging.info(f"Build of {system} successful.")
        except subprocess.CalledProcessError as e:
             raise RuntimeError(f"Build failed for {system}: {e}")

    def deploy_system(self, bench: str, system: str, env_vars: Dict[str, Any], deployment_hosts: List[str], tag: str, log_path: Optional[Path] = None, quiet: bool = False) -> None:
        """
        Deploys the system using benchmarks/<bench>/deploy.sh.
        Injection: env_vars as Environment Variables.
        Helpers: Passes DEPLOYMENT_HOSTS as comma-separated env var.
        """
        script_path = Path("benchmarks") / bench / "deploy.sh"
        if not script_path.exists():
            raise FileNotFoundError(f"Deploy script not found: {script_path}")

        logging_msg = f"Deploying {system} on {bench} (Tag: {tag})..."
        if not quiet:
             logging.info(logging_msg)

        # Prepare Environment
        env = os.environ.copy()
        # Inject Env Vars
        for k, v in env_vars.items():
            env[str(k)] = str(v)
        
        env["SYSTEM"] = system
        env["TAG"] = tag
        env["DEPLOYMENT_HOSTS"] = ",".join(deployment_hosts)

        cmd = [str(script_path)]
        if self.config.sidecar_deploy_debug and is_sidecar_family(system):
            cmd.extend([system, "debug"])

        # Run Deploy Script
        try:
            run_with_logging(cmd, env=env, log_path=log_path, verbose=not quiet)
            if not quiet:
                 logging.info(f"Deployment of {system} successful.")
        except subprocess.CalledProcessError as e:
            msg = f"Deployment failed for {system}: {e}"
            if log_path:
                msg += f". Log: {log_path}"
            raise RuntimeError(msg)

    def teardown_system(self, bench: str, system: str, log_path: Optional[Path] = None, quiet: bool = False) -> None:
        """Teardown via benchmarks/<bench>/destroy.sh.

        No conntrack flush: it cut CoreDNS's API watch (via the kubernetes Service NAT)
        for ~30 s, so redeployed headless Services returned NXDOMAIN.
        """
        script_path = Path("benchmarks") / bench / "destroy.sh"
        if not script_path.exists():
             raise FileNotFoundError(f"Destroy script not found: {script_path}")

        if not quiet:
             logging.info(f"Tearing down {system} on {bench}...")
        try:
            env = os.environ.copy()
            env["SYSTEM"] = system
            run_with_logging([str(script_path)], env=env, log_path=log_path, verbose=not quiet)
        except Exception as e:
            logging.warning(f"Teardown warning: {e}")

    def run(self, unit: RunUnit, unit_dir: Path) -> RunResult:
        """
        Runs the workload generator (RWG) remotely on generator hosts.
        One RWG instance per API, assigned to distinct generator hosts.
        """
        start = time.time()
        raw_dir = unit_dir / self.config.raw_artifact_subdir
        raw_dir.mkdir(parents=True, exist_ok=True)
        output_dir = unit_dir / "output"
        output_dir.mkdir(parents=True, exist_ok=True)

        details: dict[str, Any] = {"started_at": start}
        status = "success"
        start_timestamp = ""
        end_timestamp = ""
        
        # Start Resource Monitor (CPU + Network)
        # User requested per-repeat monitoring, output in results.
        # raw_dir is typically specific to this repeat (passed as unit_dir in Executor).
        
        monitor = ResourceMonitor(raw_dir=raw_dir, interval=2.0)
        monitor.start()

        # Determine protocol and version
        http_type = "http"
        
        active_processes = []
        
        try:
            # Persist unit params for reference
            (raw_dir / "unit_runner.json").write_text(json.dumps(unit.to_dict(), indent=2))
            
            # Launch RWG for each API on assigned generator host
            if len(unit.apis) > len(unit.generator_hosts):
                raise ValueError(f"Not enough generator hosts ({len(unit.generator_hosts)}) for {len(unit.apis)} APIs")

            # Phase 1: Prepare commands for all APIs
            target_addr = self._resolve_target_addr(unit)
            logging.info("TARGET_ADDR=%s", target_addr)
            prepared_commands = []
            for idx, api in enumerate(unit.apis):
                host = unit.generator_hosts[idx]
                
                # Path to repo on generator host. When host is localhost, use cwd if not configured.
                remote_repo_path = getattr(self.config, "remote_repo_path", None)
                if not remote_repo_path:
                    host_part = host.split("@")[-1] if "@" in host else host
                    if host_part in ("localhost", "127.0.0.1"):
                        remote_repo_path = str(Path.cwd().resolve())
                    else:
                        remote_repo_path = "~/roshanfer-experiments"
                remote_rwg_path = f"{remote_repo_path}/rwg/rwg"
                
                # ...
                
                # Command construction
                # Protocol logic? RWG takes specific args.
                # Previous runner used "./wrapper/{bench}/run.sh".
                # User wants "SSH -> Run rwg (remote)".
                # We need to construct the RWG arguments directly.
                # wrapper/hotel/run.sh: ./rwg/rwg -u http://... -d ...
                # We should replicate the wrapper logic or call the wrapper remotely?
                # User said: "Execute RWG (Rust Workload Generator) or similar on Generator hosts."
                # Calling wrapper is safer if it encapsulates API-specific URL headers.
                # wrapper scripts are in benchmarks/{bench}/
                remote_wrapper_path = f"{remote_repo_path}/benchmarks/{unit.bench}"
                wrapper_script_name = unit.script if unit.script else "run.sh" 
                # Note: unit.script might be full path "experiments/latency-vs-load/run.py" or just filename?
                # In current config, exp.script is often "experiments/latency-vs-load/run.py".
                # But `build_wrapper_command` used `wrapper/{unit.bench}/{unit.script}` if multiple apis, or `run.sh` if single.
                # Just use `run.sh` for now as generic wrapper if custom script not provided.
                if "/" in str(unit.script):
                     # Likely a local python orchestrator script, not the remote wrapper.
                     # Default to run.sh for the remote wrapper
                     wrapper_cmd = "./run.sh"
                else:
                     wrapper_cmd = f"./{unit.script}" if unit.script else "./run.sh"

                # Command: cd benchmarks/{bench} && {wrapper_cmd} {protocol} {base} {rate} {duration} {api} {output_dir}
                # Output dir on remote? No, usually wrapper writes to local given path.
                # We need to specify a remote temp output dir, then pull it.
                remote_out_dir = f"/tmp/rwg_out_{unit.safe_name()}_{idx}"

                phases = unit.api_phases.get(api, [])
                if phases:
                    rwg_rates = ",".join(str(p.rate) for p in phases)
                    rwg_durations = ",".join(str(p.duration_sec) for p in phases)
                    phase_env = f"RWG_RATES='{rwg_rates}' RWG_DURATIONS='{rwg_durations}' "
                    cmd_base, cmd_rate, cmd_duration = 0, 0, 0
                else:
                    phase_env = ""
                    cmd_base, cmd_rate, cmd_duration = unit.base, unit.rate, unit.duration

                cmd_str = (
                    f"cd {remote_wrapper_path} && "
                    f"mkdir -p {remote_out_dir} && "
                    f"{phase_env}TARGET_ADDR={target_addr} RWG_BINARY={remote_rwg_path} {wrapper_cmd} {http_type} {cmd_base} {cmd_rate} {cmd_duration} {api} {remote_out_dir}"
                )
                if unit.system not in NO_IGNORE_ERRORS_SYSTEMS:
                    # add --ignore-errors
                    cmd_str += " --ignore-errors"
                
                # Add extra execution args
                if unit.execution_args:
                    cmd_str += " " + " ".join(unit.execution_args)

                ssh_cmd = [
                    "ssh", 
                    "-o", "StrictHostKeyChecking=no", 
                    "-o", "UserKnownHostsFile=/dev/null", 
                    host, 
                    cmd_str
                ]
                
                prepared_commands.append({
                    "api": api,
                    "host": host,
                    "ssh_cmd": ssh_cmd,
                    "remote_out_dir": remote_out_dir
                })

            # Phase 2: Launch all processes uniformly
            for item in prepared_commands:
                logging.info(f"Starting load on {item['host']} for {item['api']}...")
                proc = subprocess.Popen(item['ssh_cmd'], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                active_processes.append((item['api'], item['host'], proc, item['remote_out_dir']))

            # Wait for all
            start_timestamp = datetime.now().isoformat()
            
            for api, host, proc, remote_out_dir in active_processes:
                stdout, stderr = proc.communicate()
                
                # Save logs
                (raw_dir / f"wrapper_stdout_{api}_{host}.txt").write_text(stdout)
                (raw_dir / f"wrapper_stderr_{api}_{host}.txt").write_text(stderr)
                
                if proc.returncode != 0:
                    status = "error"
                    snippet = _salient_output_line(stderr) or _salient_output_line(stdout)
                    msg = f"RWG failed on {host} code={proc.returncode}"
                    if snippet:
                        msg += f": {snippet}"
                    details[f"error_{api}"] = msg
                    logging.error(f"Error on {host} (code={proc.returncode}): {stderr} | Stdout snippet: {stdout[:200]}")
                else:
                    # Pull output
                    # Remote: {remote_out_dir}/out-{api}.csv and overall-{api}.json ?
                    # Wrapper usually produces out.csv or out-{api}.csv?
                    # `runner.py` previously expected `out-{api}.csv`.
                    # We will SCP everything from remote_out_dir to local output_dir.
                    scp_cmd = [
                        "scp", 
                        "-o", "StrictHostKeyChecking=no", 
                        "-o", "UserKnownHostsFile=/dev/null", 
                        f"{host}:{remote_out_dir}/*", 
                        str(output_dir)
                    ]
                    subprocess.run(scp_cmd, check=True)
                    
                    # Cleanup remote
                    subprocess.run([
                        "ssh", 
                        "-o", "StrictHostKeyChecking=no", 
                        "-o", "UserKnownHostsFile=/dev/null", 
                        host, 
                        f"rm -rf {remote_out_dir}"
                    ], check=False)

            end_timestamp = datetime.now().isoformat()
            
            # Logic to extract/merge metrics from the pulled files?
            # Result Collector handles aggregation, but Runner usually returns some summary stats?
            # Old runner did extraction here. We can leave that to Collector or do it here.
            # Plan says "Runner runs load", "Collector collects".
            # The files are now in `output_dir`.
            
        except Exception as e:
            status = "error"
            details["exception"] = str(e)
            details["traceback"] = traceback.format_exc()
            logging.error(f"Runner Exception: {e}")
        finally:
            window = None
            try:
                window = _measure_window(output_dir, unit.apis, unit.warmup, unit.cooldown)
            except Exception as e:
                logging.warning(f"ResourceMonitor: failed to read load window: {e}")
            monitor.stop(window)
        
        details["ended_at"] = time.time()
        details["duration_sec"] = details["ended_at"] - start
        
        (raw_dir / "run_details.json").write_text(json.dumps(details, indent=2))

        return RunResult(
            unit_name=unit.name,
            status=status,
            raw_artifact_dir=str(raw_dir),
            details=details,
            start_timestamp=start_timestamp,
            end_timestamp=end_timestamp,
            output_file=str(output_dir) # directory
        )
