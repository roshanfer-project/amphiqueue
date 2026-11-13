"""High-level experiment executor.
Refactored for CloudLab orchestration.
"""

from __future__ import annotations

import argparse
import copy
import csv
import hashlib
import json
import os
import shutil
from pathlib import Path
import sys
import time
import logging
from datetime import datetime, timezone
from typing import Any, Dict, Iterable, List, Sequence, Tuple
import subprocess

from dataclasses import replace as dc_replace
from .config import load_config, Config
from .models import ExperimentConfig, RunUnit, RunResult, CollectorResult, RUN_SH_SYSTEMS
from .load import (
    expand_sweep_steady_rates,
    legacy_sweep_steady_rates,
    metadata_from_phases,
    resolve_phases_mode,
    resolve_sweep_api_phases,
)
from .runner import Runner
from .collector import Collector
from .infra import InfraBuilder
from . import report as report_module
from .timings import empty_timings, write_timings, log_executor_summary
import traceback as tb

def _timestamp() -> str:
    return datetime.now(timezone.utc).strftime("%Y%m%d_%H%M%S")


def _write_infra_partition(
    run_root: Path,
    config: Config,
    generators: List[str],
    deployment: List[str],
    filters: Dict[str, Any] | None,
) -> None:
    data = {
        "hosts_file": str(Path(config.hosts_file).resolve()),
        "generators": generators,
        "kubernetes_nodes_ssh_hosts": deployment,
        "num_generators": config.num_generators,
        "shared_generator": bool(filters and filters.get("shared_generator")),
    }
    (run_root / "infra_partition.json").write_text(json.dumps(data, indent=2) + "\n")


def _write_kubernetes_nodes_listing(run_root: Path, k8s_ran: bool) -> None:
    out = run_root / "kubernetes_nodes.txt"
    if not k8s_ran:
        out.write_text("# k8s_script not configured or skipped; no cluster snapshot.\n")
        return
    try:
        cp = subprocess.run(
            ["kubectl", "get", "nodes", "-o", "wide"],
            capture_output=True,
            text=True,
            timeout=120,
        )
        lines = []
        if cp.returncode != 0:
            lines.append(f"# kubectl exit code {cp.returncode}")
        if cp.stdout:
            lines.append(cp.stdout.rstrip())
        if cp.stderr:
            lines.append("# stderr:")
            lines.append(cp.stderr.rstrip())
        out.write_text("\n".join(lines) + ("\n" if lines else ""))
        if cp.returncode != 0:
            logging.warning("kubectl get nodes failed; see kubernetes_nodes.txt")
    except Exception as e:
        out.write_text(f"# error running kubectl: {e}\n")
        logging.warning(f"kubectl get nodes: {e}")

def _load_experiments_file(path: Path) -> List[ExperimentConfig]:
    with path.open() as f:
        data = json.load(f)
    exps_raw = data.get("experiments", [])
    exps: List[ExperimentConfig] = []
    for raw in exps_raw:
        exps.append(ExperimentConfig.from_dict(raw))
    return exps

_INGRESS_AIMD_PARAMS = {
    "aimd_err_d": "SIDECAR_AIMD_ERR_D",
    "aimd_err_i": "SIDECAR_AIMD_ERR_I",
    "aimd_adj_d": "SIDECAR_AIMD_ADJ_D",
    "aimd_adj_i": "SIDECAR_AIMD_ADJ_I",
    "safe_multiply": "SIDECAR_SAFE_MULTIPLY",
}


def _derive_experiment_name(exp: ExperimentConfig, bench: str) -> str:
    """Derive name from type, bench, system. Include api count when > 1 for uniqueness."""
    bench_slug = bench.split("/")[-1] if bench else ""
    if exp.type == "ingress-param-sensitivity":
        param = (exp.params or {}).get("parameter", "")
        if len(exp.apis) > 1:
            return f"{exp.type}-{param}-{bench_slug}-{len(exp.apis)}-{exp.system}"
        return f"{exp.type}-{param}-{bench_slug}-{exp.system}"
    if len(exp.apis) > 1:
        return f"{exp.type}-{bench_slug}-{len(exp.apis)}-{exp.system}"
    return f"{exp.type}-{bench_slug}-{exp.system}"


def _float_range(start: float, end: float, step: float) -> List[float]:
    if step <= 0:
        raise ValueError("param_range.step must be > 0")
    if end < start:
        raise ValueError("param_range.end must be >= start")
    values: List[float] = []
    n = 0
    while True:
        v = start + n * step
        if v > end + abs(step) * 1e-9:
            break
        values.append(v)
        n += 1
        if n > 10000:
            raise ValueError("param_range produced too many values")
    return values


def _fmt_param_value(v: float) -> str:
    return f"{v:g}"

def _assign_derived_names(exps: List[ExperimentConfig], config: Config) -> List[ExperimentConfig]:
    """Assign derived names when missing, adding suffix for duplicates."""
    seen: Dict[str, int] = {}
    result = []
    for exp in exps:
        if exp.name:
            result.append(exp)
            continue
        bench = exp.bench or getattr(config, "bench", None) or config.extra.get("bench", "")
        base = _derive_experiment_name(exp, bench)
        if base in seen:
            seen[base] += 1
            name = f"{base}-{seen[base]}"
        else:
            seen[base] = 0
            name = base
        result.append(dc_replace(exp, name=name))
    return result

def _make_run_unit(
    exp: ExperimentConfig,
    *,
    name: str,
    script: str,
    bench: str,
    api_phases: Dict[str, List],
    generator_hosts: List[str],
    deployment: List[str],
) -> RunUnit:
    base, rate, duration = metadata_from_phases(api_phases)
    return RunUnit(
        name=name,
        type=exp.type,
        script=script,
        base=base,
        rate=rate,
        duration=duration,
        system=exp.system,
        apis=exp.apis,
        bench=bench,
        collector_freq=exp.collector_freq,
        warmup=exp.warmup,
        cooldown=exp.cooldown,
        services=exp.services,
        cleanup_args=exp.cleanup_args,
        execution_args=exp.execution_args,
        metadata={},
        repeats=exp.repeat,
        generator_hosts=generator_hosts,
        deployment_hosts=deployment,
        params=exp.params,
        api_phases=api_phases,
    )


def _expand_load_units(
    exp: ExperimentConfig,
    config: Config,
    generator_hosts: List[str],
    deployment: List[str],
    script: str,
    bench: str,
) -> Iterable[RunUnit]:
    if exp.load_mode == "phases":
        api_phases = resolve_phases_mode(exp)
        yield _make_run_unit(
            exp,
            name=exp.name,
            script=script,
            bench=bench,
            api_phases=api_phases,
            generator_hosts=generator_hosts,
            deployment=deployment,
        )
        return

    if exp.load_mode == "sweep":
        steady_rate_steps = expand_sweep_steady_rates(exp)
        for steady_rates in steady_rate_steps:
            api_phases = resolve_sweep_api_phases(exp, steady_rates)
            max_rate = max(steady_rates.values())
            variant_name = f"{exp.name}-rate-{max_rate}"
            yield _make_run_unit(
                exp,
                name=variant_name,
                script=script,
                bench=bench,
                api_phases=api_phases,
                generator_hosts=generator_hosts,
                deployment=deployment,
            )
        return

    # Legacy: global loads / base_rate / duration_sec
    if exp.loads is None and not exp.base_rate:
        api_phases = resolve_sweep_api_phases(exp, {api: 0 for api in exp.apis}) if exp.apis else {}
        yield _make_run_unit(
            exp,
            name=exp.name,
            script=script,
            bench=bench,
            api_phases=api_phases,
            generator_hosts=generator_hosts,
            deployment=deployment,
        )
        return

    for steady_rates in legacy_sweep_steady_rates(exp):
        api_phases = resolve_sweep_api_phases(exp, steady_rates)
        load = max(steady_rates.values()) if steady_rates else exp.base_rate
        variant_name = f"{exp.name}-rate-{load}"
        yield _make_run_unit(
            exp,
            name=variant_name,
            script=script,
            bench=bench,
            api_phases=api_phases,
            generator_hosts=generator_hosts,
            deployment=deployment,
        )


def _expand_experiment_to_units(exp: ExperimentConfig, config: Config, generator_hosts: List[str], deployment: List[str]) -> Iterable[RunUnit]:
    bench = exp.bench or getattr(config, "bench", None) or config.extra.get("bench", "")
    script = exp.script or ("run.sh" if exp.system in RUN_SH_SYSTEMS else "run-plain.sh")

    if exp.type == "throughput-vs-overcommitment":
        raw_ocs = exp.params.get("overcommitments") if exp.params else None
        if not raw_ocs:
            raise ValueError(
                f"Experiment '{exp.name}' type throughput-vs-overcommitment "
                "requires a non-empty overcommitments list"
            )
        for raw_oc in raw_ocs:
            oc = float(raw_oc)
            pct = int(round(oc * 100))
            params = copy.deepcopy(exp.params) if exp.params else {}
            deploy_env = dict(params.get("deploy_env") or {})
            deploy_env["SIDECAR_OVER_COMMIT"] = str(int(oc)) if oc == int(oc) else str(oc)
            params["deploy_env"] = deploy_env
            oc_exp = dc_replace(exp, params=params)
            for unit in _expand_load_units(oc_exp, config, generator_hosts, deployment, script, bench):
                unit.name = unit.name.replace(exp.name, f"{exp.name}-oc-{pct}", 1)
                unit.metadata["overcommitment"] = oc
                yield unit
        return

    if exp.type == "ingress-param-sensitivity":
        parameter = (exp.params or {}).get("parameter")
        if parameter not in _INGRESS_AIMD_PARAMS:
            raise ValueError(
                f"Experiment '{exp.name}' type ingress-param-sensitivity "
                f"requires parameter in {sorted(_INGRESS_AIMD_PARAMS)}"
            )
        raw_range = (exp.params or {}).get("param_range")
        if not isinstance(raw_range, dict):
            raise ValueError(
                f"Experiment '{exp.name}' type ingress-param-sensitivity "
                "requires param_range {{start, end, step}}"
            )
        try:
            p_start = float(raw_range["start"])
            p_end = float(raw_range["end"])
            p_step = float(raw_range["step"])
        except (KeyError, TypeError, ValueError) as e:
            raise ValueError(
                f"Experiment '{exp.name}' param_range must have numeric start, end, step"
            ) from e
        param_values = _float_range(p_start, p_end, p_step)
        if not param_values:
            raise ValueError(
                f"Experiment '{exp.name}' param_range produced no values"
            )
        env_key = _INGRESS_AIMD_PARAMS[parameter]
        for pval in param_values:
            pstr = _fmt_param_value(pval)
            params = copy.deepcopy(exp.params) if exp.params else {}
            deploy_env = dict(params.get("deploy_env") or {})
            deploy_env[env_key] = pstr
            params["deploy_env"] = deploy_env
            p_exp = dc_replace(exp, params=params)
            for unit in _expand_load_units(p_exp, config, generator_hosts, deployment, script, bench):
                unit.name = unit.name.replace(exp.name, f"{exp.name}-{parameter}-v{pstr}", 1)
                unit.metadata["parameter"] = parameter
                unit.metadata["param_value"] = pval
                yield unit
        return

    yield from _expand_load_units(exp, config, generator_hosts, deployment, script, bench)

def _get_max_apis_needed(exps: List[ExperimentConfig]) -> int:
    mx = 0
    for e in exps:
        mx = max(mx, len(e.apis))
    return mx if mx > 0 else 1


def _resolve_tuner_module(system: str) -> str:
    aliases = {"rajomon-lb": "rajomon", "sidecar": "roshanfer"}
    base = aliases.get(system, system.replace("-", "_"))
    return f"exec.{base}_tuner"


def _system_has_tuner(system: str) -> bool:
    import importlib

    try:
        module = importlib.import_module(_resolve_tuner_module(system))
    except ImportError:
        return False
    return hasattr(module, "optimize_system")


def _config_tuning_params_path(config_path: Path, system: str) -> Path:
    return config_path.parent / "tuning" / _safe_name(system) / "best_params.json"


def _load_best_params(path: Path) -> Dict[str, Any]:
    try:
        return json.loads(path.read_text())
    except Exception as e:
        logging.warning(f"Failed to read best params from {path}: {e}")
        return {}


def _resolve_tuning_params(
    system: str,
    bench: str,
    tuning_dir: Path,
    logs_dir: Path,
    config_path: Path,
    tag: str,
    generators: List[str],
    deployment: List[str],
) -> Tuple[Dict[str, Any], bool]:
    if not _system_has_tuner(system):
        return {}, False

    system_tuning_dir = tuning_dir / _safe_name(system)
    system_tuning_dir.mkdir(parents=True, exist_ok=True)
    run_cache = system_tuning_dir / "best_params.json"
    config_cache = _config_tuning_params_path(config_path, system)

    if run_cache.exists():
        tuning_params = _load_best_params(run_cache)
        if tuning_params:
            logging.info(f"Using tuning parameters from run cache {run_cache}. Skipping tuning.")
            return tuning_params, False
        logging.warning(f"Run cache at {run_cache} unreadable. Trying other sources.")

    if config_cache.exists():
        tuning_params = _load_best_params(config_cache)
        if tuning_params:
            logging.info(f"Using tuning parameters from config dir {config_cache}. Skipping tuning.")
            return tuning_params, True
        logging.warning(f"Config cache at {config_cache} unreadable. Proceeding with tuning.")

    return _run_tuner(system, bench, tuning_dir, logs_dir, config_path, tag=tag, generators=generators, deployment=deployment), True


def _run_tuner(system: str, bench: str, tuning_dir: Path, logs_dir: Path, config_path: Path, tag: str, generators: List[str], deployment: List[str]) -> Dict[str, Any]:
    """Run tuner module natively and return params."""
    try:
        import importlib
        import contextlib

        module_name = _resolve_tuner_module(system)

        try:
            module = importlib.import_module(module_name)
        except ImportError:
            logging.warning(f"Could not import tuner module {module_name}. Skipping tuning.")
            return {}

        logging.info(f"Running tuner {module_name} for {system} (Tag: {tag})...")
        
        # Log to a separate file for the tuner
        tuner_log_path = logs_dir / f"tuner_{system}_{_timestamp()}.log"
        
        # Detach executor file handlers to prevent pollution
        root_logger = logging.getLogger()
        executor_handlers = []
        for h in root_logger.handlers:
            if isinstance(h, logging.FileHandler) and "executor_" in str(Path(h.baseFilename).name):
                executor_handlers.append(h)
        
        for h in executor_handlers:
            root_logger.removeHandler(h)

        try:
            # Capture stdout/stderr to the log file with line buffering
            with tuner_log_path.open("w", buffering=1) as f:
                with contextlib.redirect_stdout(f), contextlib.redirect_stderr(f):
                     # Check if module has optimize_system
                     if hasattr(module, "optimize_system"):
                          return module.optimize_system(str(config_path), system, bench, tag=tag, generators=generators, deployment=deployment, logs_dir=logs_dir)
                     else:
                          print(f"Module {module_name} has no optimize_system function.")
                          return {}
        except Exception as e:
            logging.warning(f"Tuner failed for {system}: {e}")
            # Log exception to tuner log if possible
            try:
                 with (logs_dir / f"tuner_{system}_error.log").open("a") as ef:
                     ef.write(str(e) + "\n")
                     import traceback
                     ef.write(traceback.format_exc())
            except: 
                pass
        finally:
            # Re-attach executor handlers
            for h in executor_handlers:
                root_logger.addHandler(h)
    
    except Exception as e:
        logging.warning(f"Top-level Tuner error for {system}: {e}")
    
    return {}

    all_exps = _load_experiments_file(experiments_file)
    
    # Filter Experiments (Assuming ns passed or arguments available)
    # We need to access the Namespace arguments here.
    # Updated execute signature to accept Namespace or filter args?
    # Better: Update execute signature to take filter args.
    
    # Wait, I need to update execute signature first. 
    # Let's pivot to updating execute signature to accept 'filters' dict or specific args.
    pass
    
def execute(experiments_file: Path, config: Config, config_path: Path, filters: Dict[str, Any] = None) -> int:
    start_all = time.time()
    all_exps = _load_experiments_file(experiments_file)
    all_exps = _assign_derived_names(all_exps, config)

    if filters:
        if filters.get("only_names"):
            names = set(filters["only_names"].split(","))
            all_exps = [e for e in all_exps if e.name in names]
        if filters.get("only_types"):
            types = set(filters["only_types"].split(","))
            all_exps = [e for e in all_exps if e.type in types]
        if filters.get("name_contains"):
            sub = filters["name_contains"]
            all_exps = [e for e in all_exps if sub in e.name]
        if filters.get("only_system"):
            systems = set(s.strip() for s in filters["only_system"].split(","))
            all_exps = [e for e in all_exps if e.system in systems]
        if filters.get("only_num_apis"):
            nums = set(int(x.strip()) for x in filters["only_num_apis"].split(","))
            all_exps = [e for e in all_exps if len(e.apis) in nums]

    if not all_exps:
        logging.warning("No experiments found matching filters.")
        return 0

    # 1. Prepare Output Root (Moved before Infra for logging)
    run_root = Path(config.output_base_dir) / f"exp-{config.experiment_index}"
    run_root.mkdir(parents=True, exist_ok=True)
    tuning_dir = run_root / "tuning"
    tuning_dir.mkdir(parents=True, exist_ok=True)
    logs_dir = run_root / "logs"
    logs_dir.mkdir(parents=True, exist_ok=True)
    
    # Configure Global Logging
    log_file = logs_dir / f"executor_{_timestamp()}.log"
    logging.basicConfig(
        level=logging.INFO,
        format="%(asctime)s [%(levelname)s] %(message)s",
        handlers=[
            logging.FileHandler(log_file),
            logging.StreamHandler(sys.stdout)
        ]
    )
    logging.info(f"Execution started. Logs at {logs_dir}")

    timings = empty_timings()
    timings_path = run_root / "timings.json"

    if config.nanolog_debug:
        os.environ["SIDECAR_ENABLE_NANOLOG"] = "1"
        logging.info("nanolog_debug: SIDECAR_ENABLE_NANOLOG=1 for sidecar builds")

    if config.sidecar_deploy_debug:
        logging.info("sidecar_deploy_debug: deploy.sh roshanfer/amphiqueue* debug enabled")

    if getattr(config, "branch", None):
        logging.info("Provision branch: %s (same name for roshanfer-experments and benchmarks)", config.branch)

    # 2. Infrastructure Setup
    infra = InfraBuilder(Path(config.hosts_file))
    max_apis = _get_max_apis_needed(all_exps)
    shared_generator = filters.get("shared_generator") if filters else False
    if shared_generator:
        effective_min_required = 1
        effective_num_gens = min(len(infra.hosts) - 1, config.num_generators)
    else:
        effective_min_required = max_apis
        effective_num_gens = config.num_generators
    k8s_ran = False
    try:
        generators, deployment = infra.partition_hosts(effective_num_gens, min_required=effective_min_required)
        
        # Define log paths for infra steps
        prov_log = logs_dir / f"provision_{_timestamp()}.log"
        k8s_log = logs_dir / f"k8s_setup_{_timestamp()}.log"
        prov_host_logs_dir = logs_dir / "provision_hosts"
        t0 = time.time()
        infra.provision_hosts(
            Path(config.provisioning_script),
            log_path=prov_log,
            provision_host_logs_dir=prov_host_logs_dir,
            branch=getattr(config, "branch", None),
        )
        timings["setup"]["provision_sec"] = time.time() - t0
        
        if hasattr(config, "k8s_script") and config.k8s_script:
            t0 = time.time()
            infra.setup_k8s(Path(config.k8s_script), effective_num_gens, log_path=k8s_log)
            timings["setup"]["k8s_sec"] = time.time() - t0
            k8s_ran = True

        _write_infra_partition(run_root, config, generators, deployment, filters)
        _write_kubernetes_nodes_listing(run_root, k8s_ran)
             
    except Exception as e:
        logging.error(f"Infra failure: {e}")
        timings["total_sec"] = time.time() - start_all
        write_timings(timings_path, timings)
        log_executor_summary(timings)
        return 1

    # 3. Initialize Runner & Collector
    # run_root already created above
    
    runner = Runner(config)
    collector = Collector(config)
    summary_csv = run_root / "run_summary.csv"
    summary_jsonl = run_root / "run_summary.jsonl"
    _init_csv(summary_csv)

    run_results = []
    repeat_outcomes: List[Dict[str, Any]] = []
    system_failures: List[Tuple[str, str]] = []

    # 3. Group by System
    by_system: Dict[str, List[ExperimentConfig]] = {}
    for e in all_exps:
        by_system.setdefault(e.system, []).append(e)

    # 4. Orchestration Loop
    for system, system_exps in by_system.items():
        logging.info(f"=== Process System: {system} ===")
        
        if not system_exps:
             logging.warning(f"No experiments for system {system}?")
             continue
        
        # Simplify: Pick the first benchmark and assume all experiments for this system use it.
        bench = system_exps[0].bench or getattr(config, "bench", None) or config.extra.get("bench", "")
        
        # A. Build & Deploy (Moved before Tuning so images exist)
        t_build = time.time()
        try:
            # Build Step
            image_tag = (os.environ.get("IMAGE_TAG") or "").strip()
            if image_tag:
                tag = _safe_name(image_tag)
            else:
                path_hash = hashlib.sha256(str(Path(config.output_base_dir).resolve()).encode()).hexdigest()[:8]
                tag = _safe_name(f"{config.experiment_index}-{path_hash}")
            logging.info(f"Tag: {tag}")

            _bsuf = "_nanolog" if config.nanolog_debug else ""
            build_status_file = run_root / f"build_success_{tag}{_bsuf}"
            skip_build = os.environ.get("SKIP_BUILD", "0").strip().lower() in ("1", "true", "yes")

            t_build = time.time()
            if skip_build:
                logging.info("SKIP_BUILD set; skipping build.sh (deploy will pull %s)", tag)
                timings["setup"]["build"][system] = 0.0
            elif not build_status_file.exists():
                build_log = logs_dir / f"build_{system}_{_timestamp()}.log"
                runner.build_system(bench, system, tag, build_status_file, log_path=build_log)
                timings["setup"]["build"][system] = time.time() - t_build
            else:
                logging.info(f"Build for tag {tag} already successful. Skipping.")
                timings["setup"]["build"][system] = 0.0

        except Exception as e:
            timings["setup"]["build"][system] = time.time() - t_build
            logging.error(f"Skipping system {system} due to build failure: {e}")
            system_failures.append((system, _short_text(f"build failed: {e}")))
            continue

        # B. Tuning
        tuning_params, persist_tuning = _resolve_tuning_params(
            system, bench, tuning_dir, logs_dir, config_path, tag=tag,
            generators=generators, deployment=deployment,
        )
        deploy_params = tuning_params.get("parameters", tuning_params)
        best_params_file = tuning_dir / _safe_name(system) / "best_params.json"

        if deploy_params and persist_tuning:
            try:
                best_params_file.parent.mkdir(parents=True, exist_ok=True)
                best_params_file.write_text(json.dumps(deploy_params, indent=2))
                logging.info(f"Persisted best parameters to {best_params_file}")
            except Exception as e:
                logging.warning(f"Failed to persist best params: {e}")
        
        # C. Run Experiments
        try:
            for exp in system_exps:
                logging.info(f"  Running Experiment: {exp.name}")
                t_exp = time.time()
                exp_dir = run_root / _safe_name(exp.name)
                exp_dir.mkdir(parents=True, exist_ok=True)
                
                # Get params for this experiment's benchmark
                # deploy_params is already set above for the single 'bench'
                unit_generator_hosts = [generators[i % len(generators)] for i in range(len(exp.apis))]
                for unit in _expand_experiment_to_units(exp, config, unit_generator_hosts, deployment):
                    unit_dir = exp_dir / unit.safe_name()
                    unit_dir.mkdir(parents=True, exist_ok=True)
                    
                    # Repeats
                    start_r, end_r = _get_next_repeat_range(unit_dir, unit.repeats)
                    for r in range(start_r, end_r):
                        repeat_dir = unit_dir / f"repeat_{r:03d}"
                        repeat_dir.mkdir(parents=True, exist_ok=True)
                        
                        try:
                            # Merge tuning params with experiment-specific env vars
                            # Priority: deploy_env (exp config) > deploy_params (tuning result)
                            raw_env = unit.params.get("deploy_env")
                            extra_env = raw_env if isinstance(raw_env, dict) else {}
                            final_env_vars = {**deploy_params, **extra_env}

                            # Deploy per repeat
                            deploy_log = logs_dir / f"deploy_{system}_{unit.safe_name()}_r{r}_{_timestamp()}.log"
                            runner.deploy_system(bench, system, final_env_vars, deployment, tag=tag, log_path=deploy_log)
                            
                            wait_sec = getattr(config, "post_deploy_wait_sec", 0.1)
                            if wait_sec > 0:
                                logging.info(f"    Waiting {wait_sec}s for service readiness...")
                                time.sleep(wait_sec)
                            
                            # Add tuning metadata
                            unit.metadata["tuning_params"] = deploy_params
                            
                            # Run
                            res = runner.run(unit, repeat_dir)
                            
                            # Failure Handling from Run (application failure)
                            if res.status != "success":
                                logging.warning(
                                    "    Repeat %s failed. Status: %s. %s",
                                    r, res.status, _failure_reason(res.details),
                                )
                            
                            # Collect
                            col_res = collector.collect(unit, res, repeat_dir)
                            _log_result(summary_csv, summary_jsonl, exp, unit, res, col_res, r, unit.repeats)
                            run_results.append(res)
                            repeat_outcomes.append(_repeat_outcome(exp.name, unit.name, r, res.status, res.details))
                            
                        except Exception as e:
                            logging.error(f"Experiment {exp.name} Unit {unit.name} Repeat {r} failed: {e}")
                            # Mark as failed in logs?
                            # Create a failed result to log
                            fail_res = RunResult(
                                unit_name=unit.name,
                                status="error",
                                raw_artifact_dir=str(repeat_dir / "raw"), # approximation
                                details={"error": str(e), "traceback": tb.format_exc()},
                                repeat_index=r
                            )
                            # Create dummy collector result
                            fail_col = CollectorResult(unit.name, str(repeat_dir/"metrics"), [], "failed")
                            _log_result(summary_csv, summary_jsonl, exp, unit, fail_res, fail_col, r, unit.repeats)
                            repeat_outcomes.append(_repeat_outcome(exp.name, unit.name, r, "error", fail_res.details))
                            
                            # Log to main error file
                            try:
                                with (logs_dir / f"errors_{system}_{_timestamp()}.log").open("a") as ef:
                                    ef.write(f"Ref: {exp.name}/{unit.name}/{r}\n")
                                    ef.write(tb.format_exc() + "\n")
                            except: pass
                            
                        finally:
                            # Ensure Teardown per repeat
                            td_log = logs_dir / f"teardown_{system}_{unit.safe_name()}_r{r}_{_timestamp()}.log"
                            try:
                                runner.teardown_system(bench, system, deployment, log_path=td_log)
                            except Exception as te:
                                logging.warning(f"Teardown failed for repeat {r}: {te}")

                tune_sec = float((timings["tuning"].get(system) or {}).get("sec") or 0)
                run_sec = time.time() - t_exp
                timings["experiments"].append({
                    "name": exp.name,
                    "system": system,
                    "run_sec": run_sec,
                    "tune_sec": tune_sec,
                    "plot_sec": 0.0,
                    "e2e_sec": run_sec + tune_sec,
                })

        except Exception as e:
            logging.error(f"System {system} loop aborted (Unexpected top-level error): {e}", exc_info=True)
            system_failures.append((system, _short_text(f"aborted: {e}")))

    # 5. Report
    # report_module.generate_report(...) # Optional
    timings["total_sec"] = time.time() - start_all
    write_timings(timings_path, timings)
    log_executor_summary(timings)
    exit_code = _print_repeat_summary(repeat_outcomes, system_failures)
    logging.info(f"Execution finished. Results in {run_root}")
    return exit_code

def _short_text(text: str, limit: int = 180) -> str:
    s = " ".join(str(text).split())
    if len(s) > limit:
        return s[: limit - 3] + "..."
    return s


def _failure_reason(details: Dict[str, Any] | None) -> str:
    details = details or {}
    if details.get("error"):
        return _short_text(details["error"])
    if details.get("exception"):
        return _short_text(details["exception"])
    parts = [str(v) for k, v in details.items() if str(k).startswith("error_") and v]
    if parts:
        return _short_text("; ".join(parts))
    return "status=error"


def _repeat_outcome(experiment: str, unit: str, repeat: int, status: str, details: Dict[str, Any] | None) -> Dict[str, Any]:
    reason = "" if status == "success" else _failure_reason(details)
    return {
        "experiment": experiment,
        "unit": unit,
        "repeat": repeat,
        "status": status,
        "reason": reason,
    }


def _print_repeat_summary(outcomes: List[Dict[str, Any]], system_failures: List[Tuple[str, str]]) -> int:
    ok = [o for o in outcomes if o.get("status") == "success"]
    bad = [o for o in outcomes if o.get("status") != "success"]
    print("")
    print("=== Repeat summary ===")
    print(f"Successful repeats: {len(ok)}")
    print(f"Failed repeats: {len(bad)}")
    for o in bad:
        label = f"{o['experiment']} / {o['unit']} repeat_{int(o['repeat']):03d}"
        reason = o.get("reason") or "status=error"
        print(f"  failed: {label}: {reason}")
    for system, reason in system_failures:
        print(f"  failed system: {system}: {reason}")
    if bad or system_failures:
        print("Overall: failed")
        return 1
    print("Overall: success")
    return 0


def _safe_name(s: str) -> str:
    import re
    return re.sub(r"[^A-Za-z0-9_.-]", "_", s)

def _get_next_repeat_range(path: Path, needed: int) -> Tuple[int, int]:
    existing = list(path.glob("repeat_*"))
    start = len(existing)
    return start, start + needed

def _init_csv(path: Path):
    if not path.exists():
        with path.open("w") as f:
            writer = csv.writer(f)
            writer.writerow(["experiment_name", "unit", "system", "status", "duration", "path"])

def _log_result(csv_path: Path, jsonl_path: Path, exp: ExperimentConfig, unit: RunUnit, run: RunResult, col: CollectorResult, r: int, total: int):
    # CSV
    with csv_path.open("a") as f:
        writer = csv.writer(f)
        writer.writerow([exp.name, unit.name, unit.system, run.status, run.details.get("duration_sec"), run.raw_artifact_dir])
    
    # JSONL
    # Match plot_runner.py expectations: flat structure
    # keys: type, experiment_name, run_unit_name, group_name, repeat_index, artifact_dir, metrics_dir, status ...
    data = {
        "status": run.status,
        "type": exp.type,
        "experiment_name": exp.name,
        "run_unit_name": unit.name,
        "group_name": run.group_name or unit.name,
        "repeat_index": r,
        "artifact_dir": run.raw_artifact_dir.replace("/raw", ""), # Artifact dir is parent of raw
        "raw_artifact_dir": run.raw_artifact_dir,
        "metrics_dir": col.metrics_dir,
        "metric_files": col.metrics_files, # Legacy support
        "start_timestamp": run.start_timestamp,
        "end_timestamp": run.end_timestamp,
        "duration_sec": run.details.get("duration_sec"),
        "config": exp.params, # Store full config params for reference
        "apis": exp.apis,
        "load": unit.rate
    }
    with jsonl_path.open("a") as f:
        f.write(json.dumps(data) + "\n")

def parse_args(argv: List[str]) -> argparse.Namespace:
    p = argparse.ArgumentParser()
    p.add_argument("--experiments-file", required=True)
    p.add_argument("--config", required=False)
    p.add_argument("--only-names", help="Comma-separated list of experiment names to run.")
    p.add_argument("--only-types", help="Comma-separated list of experiment types to run.")
    p.add_argument("--name-contains", help="Run experiments whose name contains this substring.")
    p.add_argument("--only-system", help="Comma-separated list of systems (plain, roshanfer, amphiqueue, amphiqueue-fcfs, amphiqueue-edf, envoy, ...).")
    p.add_argument("--only-num-apis", help="Comma-separated list of API counts (e.g. 1,3).")
    p.add_argument("--output-base-dir", help="Override output_base_dir from config.json")
    p.add_argument("--hosts-file", help="Override hosts_file from config.json")
    p.add_argument("--num-generators", type=int, help="Override num_generators from config.json")
    p.add_argument("--shared-generator", action="store_true", help="Allow fewer generators than APIs; assign round-robin")
    p.add_argument("--nanolog-debug", action="store_true", help="Build sidecar with NanoLog metrics; collect/decompress/plot for roshanfer and amphiqueue* units.")
    p.add_argument("--debug", action="store_true", help="Deploy roshanfer/amphiqueue* with deploy.sh debug (glog via sidecar-debug-glog.env, debug restart behavior).")
    p.add_argument(
        "--branch",
        help="Git branch to provision on remotes (same name for roshanfer-experments and benchmarks). Default: local active branch.",
    )
    return p.parse_args(argv)


def _local_git_branch(repo: Path | None = None) -> str:
    cwd = str(repo) if repo is not None else None
    try:
        out = subprocess.check_output(
            ["git", "branch", "--show-current"],
            cwd=cwd,
            text=True,
            stderr=subprocess.DEVNULL,
        ).strip()
        return out
    except (subprocess.CalledProcessError, FileNotFoundError):
        return ""


def main(argv: List[str] | None = None) -> int:
    ns = parse_args(argv or sys.argv[1:])
    config = load_config(ns.config)
    if ns.output_base_dir:
        config = dc_replace(config, output_base_dir=ns.output_base_dir)
    if ns.hosts_file:
        config = dc_replace(config, hosts_file=ns.hosts_file)
    if ns.num_generators is not None:
        config = dc_replace(config, num_generators=ns.num_generators)
    if getattr(ns, "nanolog_debug", False):
        config = dc_replace(config, nanolog_debug=True)
    if getattr(ns, "debug", False):
        config = dc_replace(config, sidecar_deploy_debug=True)
    branch = getattr(ns, "branch", None) or config.branch
    if not branch:
        branch = _local_git_branch() or None
    if branch:
        config = dc_replace(config, branch=branch)
    cfg_path = Path(ns.config) if ns.config else Path("config.json")
    
    filters = {
        "only_names": ns.only_names,
        "only_types": ns.only_types,
        "name_contains": ns.name_contains,
        "only_system": ns.only_system,
        "only_num_apis": ns.only_num_apis,
        "shared_generator": ns.shared_generator,
    }
    
    return execute(Path(ns.experiments_file), config, cfg_path, filters)

if __name__ == "__main__":
    sys.exit(main())
