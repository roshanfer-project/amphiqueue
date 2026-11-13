"""Tests for the exporter timestamp parser. Run: python -m exec.tests.test_cpu_clock"""

from exec.runner import _exporter_time


def test_exporter_time() -> None:
    assert abs(_exporter_time("2026-11-06T13:58:22.123456789Z") - 1793973502.123456789) < 1e-6
    assert _exporter_time("2026-11-06T13:58:22Z") == 1793973502.0
    assert _exporter_time("") is None and _exporter_time("junk") is None


if __name__ == "__main__":
    test_exporter_time()
    print("ok")
