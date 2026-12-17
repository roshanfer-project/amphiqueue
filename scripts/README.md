# Scripts

Helpers for the local machine and the control node.

```text
scripts/
├── cloudlab_enter.sh          local → node0: SSH, clone, fetch manifest on first entry, attach tmux
├── cloudlab_leave.sh          detach tmux, back to the local machine
├── cloudlab_fetch.sh          local ← exp_runs_test/ from node0 (--list, --run, --plots-only)
├── fetch_manifest.sh          write or refresh manifest.xml on the control node
├── pin_k8s_kernel.sh          pin the Ubuntu kernel on every host
├── build.sh                   build and push sidecar + benchmark images
├── regenerate_run_plots.sh    redraw all plots of an existing run
├── run_paper_experiments.sh   run the Roshanfer paper's experiments one after another
├── queue_size.py              largest ingress queue per API that meets each SLO (see queue_size.md)
├── config_env.sh              sourced: defaults, then config.env
├── elapsed.sh                 sourced: print elapsed time on exit
├── pick_github_ssh_key.sh     pick the OpenSSH key used for GitHub
├── ensure_build_deps.sh       host packages for the image build
└── ensure_rwg.sh              build ./rwg/rwg if missing
```

All scripts except `cloudlab_enter.sh` and `cloudlab_fetch.sh` run on the control node.
