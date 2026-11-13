"""CPU summary keeps only samples inside the load window. Run: python -m exec.tests.test_cpu_summary_window"""

import csv
import tempfile
from datetime import datetime, timezone
from pathlib import Path

from exec.runner import ResourceMonitor, _measure_window

HEADER = "timestamp,node,namespace,pod,container,utilization,limit,nr_throttled,nr_periods"


def test_window() -> None:
    with tempfile.TemporaryDirectory() as d:
        raw, out = Path(d) / "raw", Path(d) / "out"
        raw.mkdir(); out.mkdir()
        # Load runs 10:00:00..10:00:30 (-06:00 = 16:00 UTC); warmup 10 s, cooldown 0.
        (out / "out-f1.csv").write_text(
            "url,latency,status_code,error,timestamp,current_workers\n"
            "u,1,200,,2026-11-10T10:00:00.123456789-06:00,1\n"
            "u,1,200,,2026-11-10T10:00:30.000000000-06:00,1\n"
        )
        window = _measure_window(out, ["f1"], 10, 0)
        assert window[0] == datetime(2026, 11, 10, 16, 0, 10, 123457, timezone.utc).timestamp(), window
        # Samples every 2 s (naive UTC): idle outside the window, 50% inside.
        rows = [HEADER]
        for s in range(0, 40, 2):
            util = 50.0 if 14 <= s <= 30 else 0.0
            rows.append(f"2026-11-10T16:00:{s:02d}.000000,n,default,shared,app,{util},2.00,0,0")
        (raw / "cpu_metrics.csv").write_text("\n".join(rows) + "\n")
        ResourceMonitor(raw)._write_utilization_summary(window)
        row = next(csv.DictReader((raw / "cpu_utilization_summary.csv").open()))
        assert row["utilization_avg"] == "50.00" and row["utilization_min"] == "50.00", row


if __name__ == "__main__":
    test_window()
    print("ok")
