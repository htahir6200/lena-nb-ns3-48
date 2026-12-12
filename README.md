# LENA-NB on ns-3.48

Private source tree: **ns-3.48** with the LENA-NB (`src/lte`) port.

```bash
cd ns-3-dev-ns-3.48
./ns3 configure --enable-examples --enable-tests
./ns3 build
./ns3 run "lena-nb-5G-scenario --simTime=60s --stopFactor=1 --numUeAppA=1 --ciot=1"
```

## GLOBE+: NB-IoT energy atlas and configuration recommender

Code and data for *GLOBE+: Learning Constrained NB-IoT Configurations from an Energy Atlas of Short-Data Features and Radio Stress* (M. T. Abbas).

| Path | Contents |
|------|----------|
| `ns-3-dev-ns-3.48/src/lte/` | LENA-NB with the NB-IoT short-data, AS RAI, DRX and scheduler fixes; scenario `examples/lena-nb-5G-scenario.cc` |
| `GLOBE_PLUS_TRACE_FINDINGS.md` | Simulator issues traced while building the atlas, mechanism checks and regression results |
| `nbiot_campaign/run_ml_energy_atlas_fixed.py` | Campaign driver: smoke, OFAT, stress, OFAT-X, factorial and LHS phases; resumes by `job_id` |
| `nbiot_campaign/verify/simrun.py` | Runs the frozen baseline with overrides and reports energy, PDR and per-state dwell |
| `results/campaigns/ml_energy_atlas/raw.csv` | Energy atlas: 105,705 simulated sessions (one row per job) |
| `results/app_scenarios/raw.csv` | 20 application scenarios × 3 unseen seeds |
| `docs/nbiot/ml-energy-recommender/` | Feature engineering and recommender (`train_recommender.py`), Optuna bake-off (`train_globe_plus_tuned.py`), figures, scenario validation (`app_scenarios_eval.py`) |
| `docs/nbiot/ml-energy-recommender/artifacts/` | Metrics, tuned model tables, feature list, scenario results (trained models are not stored; retrain to regenerate them) |
| `docs/nbiot/papers/globe-plus-2026/*.py` | Dataset and OFAT figure scripts |

### Reproduce

```bash
# 1. Build the simulator (see above), then run the atlas (long; resumable)
python3 nbiot_campaign/run_ml_energy_atlas_fixed.py --help

# 2. Train and evaluate on the published atlas
cd docs/nbiot/ml-energy-recommender
python3 -m venv .venv && .venv/bin/pip install -r requirements.txt
.venv/bin/python train_globe_plus_tuned.py      # Optuna bake-off, T=50 trials per model
.venv/bin/python make_paper_figures.py
.venv/bin/python app_scenarios_eval.py --plot-only
```

The `worker` option of the scenario is `uint8_t`, and the driver passes the seed there, so seeds must be at most 255.
