"""Tests for the system registry. Run: python -m exec.tests.test_systems"""

from exec import systems
from exec.systems import check, load_registry

AQ = {"amphiqueue", "amphiqueue-fcfs", "amphiqueue-edf"}


def test_real_registry_passes() -> None:
    for name, entry in load_registry().items():
        check(name, entry)


def test_rules_reject() -> None:
    base = load_registry()["roshanfer"]
    bad = {
        "missing knob": {k: v for k, v in base.items() if k != "lb"},
        "unknown knob": {**base, "agent": True},
        "bad enum": {**base, "mesh": "istio"},
        "late binding without least-waiting": {**base, "late_binding": "fcfs"},
        "least-waiting without sidecar mesh": {**base, "lb": "least-waiting", "mesh": "none"},
        "admission without sidecar ingress": {**base, "ingress": "none"},
        "sidecar mesh with envoy ingress": {**base, "ingress": "envoy", "ingress_admission": False},
        "p2c without envoy ingress": {**base, "mesh": "none", "ingress": "none", "ingress_admission": False, "lb": "p2c"},
        "envoy-rr without envoy mesh": {**base, "mesh": "none", "ingress": "envoy", "ingress_admission": False, "lb": "envoy-rr"},
        "non-bool fail_on_error": {**base, "fail_on_error": "no"},
        "over_commitment out of range": {**base, "over_commitment": 1.5},
    }
    for case, entry in bad.items():
        try:
            check("x", entry)
        except ValueError:
            continue
        raise AssertionError(f"check accepted: {case}")


def test_helpers_match_old_name_sets() -> None:
    names = set(load_registry())
    pick = lambda f: {s for s in names if f(s)}
    assert pick(systems.has_sidecar) == {"roshanfer"} | AQ
    assert pick(lambda s: systems.workload_script(s) == "run.sh") == {"roshanfer", "envoy", "p2c", "wrr"} | AQ
    assert pick(lambda s: not systems.knobs(s)["fail_on_error"]) == {"rajomon", "dagor"}
    assert pick(systems.has_envoy_mesh) == {"envoy"}
    assert pick(lambda s: systems.ingress_queue_metrics(s) == ("mean",)) == {"p2c", "wrr"} | AQ
    assert pick(lambda s: systems.ingress_queue_metrics(s) == ("mean", "max")) == {"plain", "roshanfer", "rajomon", "dagor"}
    # The one intended change: P2C and WRR no longer count as Roshanfer-like.
    assert pick(systems.waste_counts_slo_only) == {"roshanfer"} | AQ


def test_unknown_system_fails() -> None:
    try:
        systems.knobs("rajomon-lb")
    except ValueError:
        return
    raise AssertionError("knobs accepted an unknown system")


if __name__ == "__main__":
    test_real_registry_passes()
    test_rules_reject()
    test_helpers_match_old_name_sets()
    test_unknown_system_fails()
    print("ok")
