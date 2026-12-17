# Plots

Matplotlib plots of experiment results in ACM paper style. The orchestrator calls these after every run; `scripts/regenerate_run_plots.sh` redraws a finished run.

```text
plots/
├── plugins/                   one module per experiment type and level (repeat, unit, experiment)
├── plotting_primitives.py     shared figure style
├── data_loader.py             loads rwg output and metrics JSON
├── aggregation.py             aggregates series across repeats
└── latency_rate_vs_time.py    rate and latency over time; also runnable on its own
```

Plot one experiment by hand:

```bash
python -m exec.plots.latency_rate_vs_time \
  --experiment-index fan-out \
  --experiment-name latency-and-rate-vs-time-fan-out-roshanfer \
  --experiments-root exp_runs_test/<run_id>/fan-out \
  --output-dir generated_plots
```

This writes `rate_vs_time.pdf` and `latency_vs_time.pdf` under `generated_plots/<experiment-name>/`.
