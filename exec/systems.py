"""System registry: configs/systems.json names every system and its knobs.

Code never compares system names. It asks one of the helpers below, and each
helper states its rule over the knobs in one line.
"""

from __future__ import annotations

import argparse
import json
import sys
from functools import lru_cache
from pathlib import Path
from typing import Any, Dict

DEFAULT_FILE = Path(__file__).resolve().parent.parent / "configs" / "systems.json"
ENUMS = {
    "mesh": ("none", "sidecar", "envoy"),
    "ingress": ("none", "sidecar", "envoy"),
    "lb": ("k8s-service", "least-waiting", "p2c", "rr", "envoy-rr"),
    "late_binding": ("none", "fcfs", "edf"),
}
INGRESS_BOOLS = ("ingress_admission", "ingress_concurrent_credit_requests")
BOOLS = INGRESS_BOOLS + ("fail_on_error",)  # fail_on_error false: the load generator gets --ignore-errors
KNOBS = ("label",) + tuple(ENUMS) + BOOLS + ("over_commitment",)


def load_registry(path: Path = DEFAULT_FILE) -> Dict[str, Dict[str, Any]]:
    data = json.loads(Path(path).read_text())
    if not isinstance(data, dict):
        raise ValueError(f"{path}: expected an object of system name to knobs")
    return data


def check(name: str, entry: Dict[str, Any]) -> None:
    unknown = set(entry) - set(KNOBS)
    if unknown:
        raise ValueError(f"system {name}: unknown knob(s) {sorted(unknown)}")
    missing = set(KNOBS) - set(entry)
    if missing:
        raise ValueError(f"system {name}: missing knob(s) {sorted(missing)}")
    if not isinstance(entry["label"], str) or not entry["label"]:
        raise ValueError(f"system {name}: label must be a non-empty string")
    for knob, values in ENUMS.items():
        if entry[knob] not in values:
            raise ValueError(f"system {name}: {knob} must be one of {values}")
    for knob in BOOLS:
        if not isinstance(entry[knob], bool):
            raise ValueError(f"system {name}: {knob} must be true or false")
    oc = entry["over_commitment"]
    if isinstance(oc, bool) or not isinstance(oc, (int, float)) or not 0 <= oc <= 1:
        raise ValueError(f"system {name}: over_commitment must be a number in [0, 1]")
    if entry["late_binding"] != "none" and entry["lb"] != "least-waiting":
        raise ValueError(f"system {name}: late_binding {entry['late_binding']} needs lb: least-waiting")
    if entry["lb"] == "least-waiting" and entry["mesh"] != "sidecar":
        raise ValueError(f"system {name}: lb: least-waiting needs mesh: sidecar")
    if entry["mesh"] == "sidecar" and entry["ingress"] != "sidecar":
        raise ValueError(f"system {name}: mesh: sidecar needs ingress: sidecar")  # the runner targets the ingress pod
    if entry["lb"] in ("p2c", "rr") and entry["ingress"] != "envoy":
        raise ValueError(f"system {name}: lb: {entry['lb']} needs ingress: envoy")
    if entry["lb"] == "envoy-rr" and entry["mesh"] != "envoy":
        raise ValueError(f"system {name}: lb: envoy-rr needs mesh: envoy")
    for knob in INGRESS_BOOLS:
        if entry[knob] and entry["ingress"] != "sidecar":
            raise ValueError(f"system {name}: {knob} needs ingress: sidecar")


@lru_cache(maxsize=None)
def _registry() -> Dict[str, Dict[str, Any]]:
    registry = load_registry()
    for name, entry in registry.items():
        check(name, entry)
    return registry


def knobs(system: str) -> Dict[str, Any]:
    registry = _registry()
    if system not in registry:
        raise ValueError(f"unknown system {system!r}; known: {sorted(registry)}")
    return registry[system]


# Decisions the orchestrator makes, one rule each.

def label(system: str) -> str:
    return knobs(system)["label"]


def has_sidecar(system: str) -> bool:
    """Sidecar mesh: target the ingress node, sidecar metrics, debug deploy."""
    return knobs(system)["mesh"] == "sidecar"


def has_envoy_mesh(system: str) -> bool:
    """Envoy mesh: skip the sidecar build, collect Envoy metrics."""
    return knobs(system)["mesh"] == "envoy"


def workload_script(system: str) -> str:
    """run.sh sends each API to its own ingress port; run-plain.sh sends all to port 3000."""
    return "run.sh" if knobs(system)["ingress"] != "none" else "run-plain.sh"


def ingress_queue_metrics(system: str) -> tuple:
    """Which computed ingress queue metrics the collector adds."""
    lb = knobs(system)["lb"]
    if lb == "k8s-service":
        return ("mean", "max")
    if lb in ("least-waiting", "p2c", "rr"):
        return ("mean",)
    return ()


def waste_counts_slo_only(system: str) -> bool:
    """Resource waste counts SLO violations only, with no per-service failure propagation."""
    return has_sidecar(system)


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(description="Print and check the system registry")
    p.add_argument("--file", default=str(DEFAULT_FILE))
    args = p.parse_args(argv)
    registry = load_registry(Path(args.file))
    print("  ".join(["system".ljust(16)] + [k.ljust(14) for k in KNOBS]).rstrip())
    failed = False
    for name, entry in registry.items():
        try:
            check(name, entry)
        except ValueError as e:
            print(f"ERROR: {e}", file=sys.stderr)
            failed = True
            continue
        print("  ".join([name.ljust(16)] + [str(entry[k]).ljust(14) for k in KNOBS]).rstrip())
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
