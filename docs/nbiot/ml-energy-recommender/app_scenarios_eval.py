#!/usr/bin/env python3
"""Validate the deployed GLOBE+ energy model on 20 application scenarios.

Each scenario is a practical NB-IoT use case expressed as overrides of the frozen
baseline. It is simulated afresh with seeds that the atlas never used, and the
deployed Random Forest predicts its energy from the same configuration. Outputs:

  results/app_scenarios/raw.csv                      simulator rows (one per seed)
  artifacts/app_scenarios_eval.csv                   per-scenario summary
  ../papers/globe-plus-2026/figures/fig_app_scenarios.{pdf,png}

Usage: python app_scenarios_eval.py [--workers 8] [--seeds 101 202 233] [--plot-only]
"""
from __future__ import annotations

import argparse
import csv
import json
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import joblib
import numpy as np
import pandas as pd

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(ROOT / "nbiot_campaign"))
sys.path.insert(0, str(HERE))
PAPER = HERE.parent / "papers" / "globe-plus-2026"
sys.path.insert(0, str(PAPER))

import run_ml_energy_atlas_fixed as M  # noqa: E402
from train_recommender import atlas_row_to_features  # noqa: E402

OUT = ROOT / "results" / "app_scenarios"
ART = HERE / "artifacts"
FIG = PAPER / "figures"

# (name, mode, overrides). Radio profiles follow the campaign: mild / knee / harsh floors.
MILD = {"errorModel": "true", "dataBlerFloor": "0.1", "ctrlErrorFloor": "0.05"}
KNEE = {"errorModel": "true", "dataBlerFloor": "0.3", "ctrlErrorFloor": "0.15"}
DAILY = {"t3412": "24h", "packetIntervalAppA": "1d"}
SCENARIOS: list[tuple[str, str, dict[str, str]]] = [
    ("Electricity meter (indoor)", "ciot", {"packetSizeAppA": "100", "ceLevel": "1", **DAILY}),
    ("Water meter (basement)", "pur", {"packetSizeAppA": "49", "ceLevel": "2", "appAckMode": "none", **DAILY}),
    ("Gas meter (deep indoor)", "edt", {"packetSizeAppA": "32", "ceLevel": "2", "appAckMode": "none", **DAILY}),
    ("Parking sensor", "edt", {"packetSizeAppA": "20", "appAckMode": "none", **MILD}),
    ("Waste-bin fill level", "pur", {"packetSizeAppA": "32", "appAckMode": "none", "t3412": "6h"}),
    ("Asset tracker (GPS fix)", "ciot", {"packetSizeAppA": "64", "ceLevel": "1", "edrxCycle": "10.24s", "ptw": "0.64s", "t3412": "1h"}),
    ("Livestock collar (rural)", "legacy", {"packetSizeAppA": "49", "ceLevel": "1", "rai": "0", "dataInactivityTimer": "10s"}),
    ("Smoke-alarm heartbeat", "edt", {"packetSizeAppA": "20", **DAILY}),
    ("Street-light controller", "ciot", {"packetSizeAppA": "125", "rai": "0", "dataInactivityTimer": "5s", "enableCdrx": "1", "appAckDelay": "200ms"}),
    ("Air-quality station", "ciot", {"packetSizeAppA": "200", "t3412": "1h", **MILD}),
    ("Soil-moisture probe", "pur", {"packetSizeAppA": "80", "ceLevel": "2", "appAckMode": "none", "t3412": "6h"}),
    ("Structural-health burst", "legacy", {"packetSizeAppA": "500", "ceLevel": "1", "trafficProfile": "multi", "packetsPerSession": "3"}),
    ("Vending-machine telemetry", "ciot", {"packetSizeAppA": "300", "rai": "0", "dataInactivityTimer": "20s", "appAckDelay": "100ms"}),
    ("Bike-share lock (street canyon)", "edt", {"packetSizeAppA": "49", **KNEE}),
    ("Pipeline pressure (remote)", "ciot", {"packetSizeAppA": "64", "ceLevel": "2", **MILD}),
    ("Wearable fall alarm", "legacy", {"packetSizeAppA": "120", "rai": "0", "dataInactivityTimer": "2s", "enableCdrx": "1", "cdrxCycle": "512ms"}),
    ("Cold-chain logger (3 readings)", "ciot", {"packetSizeAppA": "49", "ceLevel": "1", "trafficProfile": "multi", "packetsPerSession": "3"}),
    ("Flood-level sensor", "pur", {"packetSizeAppA": "32", "ceLevel": "1", "appAckMode": "none", **MILD}),
    ("Home-security panel", "ciot", {"packetSizeAppA": "144", "enableCdrx": "1", "appAckDelay": "50ms"}),
    ("Industrial monitor (harsh RF)", "legacy", {"packetSizeAppA": "250", "rai": "0", **KNEE}),
]


def build_jobs(seeds: list[int]) -> list[dict]:
    jobs = []
    for i, (name, mode, ov) in enumerate(SCENARIOS):
        cfg = M.baseline_cfg(mode)
        cfg.update(ov)
        if cfg.get("appAckMode") == "none":
            cfg["appAckDelay"] = "0"
        for s in seeds:
            jobs.append(M.make_job("app", "APP", f"app{i:02d}_{mode}", s, cfg))
    return jobs


def simulate(jobs: list[dict], workers: int) -> None:
    M.set_out(OUT)
    M.ensure_paths()
    done = M.load_completed_job_ids()
    todo = [j for j in jobs if j["job_id"] not in done]
    print(f"{len(todo)} of {len(jobs)} jobs to run", flush=True)
    with ThreadPoolExecutor(max_workers=workers) as ex:
        list(ex.map(M.run_one, todo))


def predict_and_summarise(jobs: list[dict]) -> pd.DataFrame:
    raw = pd.read_csv(OUT / "raw.csv", low_memory=False)
    raw = raw[raw["job_id"].isin({j["job_id"] for j in jobs})].copy()
    raw["scenario"] = raw["tag"].astype(str).str[3:5].astype(int).map(lambda k: SCENARIOS[k][0])
    feature_cols = json.loads((ART / "feature_cols.json").read_text())
    model = joblib.load(ART / "energy_regressor.joblib")

    # Is the exact feature vector present in the training atlas?
    atlas = pd.read_csv(ROOT / "results" / "campaigns" / "ml_energy_atlas" / "raw.csv", low_memory=False)
    atlas_keys = set(
        tuple(np.round([atlas_row_to_features(r)[c] for c in feature_cols], 6)) for _, r in atlas.iterrows()
    )

    rows = []
    for i, (name, mode, _) in enumerate(SCENARIOS):
        g = raw[raw["scenario"] == name]
        if g.empty:
            continue
        f = atlas_row_to_features(g.iloc[0])
        x = np.array([[float(f[c]) for c in feature_cols]])
        pred = float(np.maximum(0.0, np.expm1(model.predict(x)))[0])
        e = pd.to_numeric(g["mean_energy_spent_J"], errors="coerce")
        rows.append(
            {
                "idx": i + 1,
                "scenario": name,
                "mode": mode,
                "n_seeds": len(g),
                "sim_mean_J": float(e.mean()),
                "sim_min_J": float(e.min()),
                "sim_max_J": float(e.max()),
                "pred_J": pred,
                "abs_err_J": abs(pred - float(e.mean())),
                "rel_err_pct": 100.0 * (pred - float(e.mean())) / float(e.mean()),
                "pdr_mean": float(pd.to_numeric(g["pdr"], errors="coerce").mean()),
                "config_in_atlas": tuple(np.round(x[0], 6)) in atlas_keys,
                "multi_outside": float(f["packets_per_session"]) > 1 and float(f["ce_level"]) >= 1,
            }
        )
    df = pd.DataFrame(rows)
    df.to_csv(ART / "app_scenarios_eval.csv", index=False)
    return df


def plot(df: pd.DataFrame) -> None:
    import matplotlib.pyplot as plt
    from figure_style import SOFT, apply_style, polish_axes

    apply_style()
    sim_c, pred_c = "#1f7fb4", "#c0601e"  # validated pair (lightness, chroma, CVD, contrast)
    d = df.sort_values("sim_mean_J").reset_index(drop=True)
    y = np.arange(len(d))
    fig, ax = plt.subplots(figsize=(3.5, 4.8))
    for yi, r in d.iterrows():
        ax.hlines(yi, min(r.sim_mean_J, r.pred_J), max(r.sim_mean_J, r.pred_J), color=SOFT["grid"], linewidth=1.4, zorder=1)
        ax.hlines(yi, r.sim_min_J, r.sim_max_J, color=sim_c, linewidth=2.2, alpha=0.35, zorder=2)
    # open diamond under a smaller dot, so both stay visible when they coincide
    ax.scatter(d.pred_J, y, s=58, marker="D", facecolors="none", edgecolors=pred_c, linewidths=1.3, zorder=3, label="RF prediction")
    ax.scatter(d.sim_mean_J, y, s=20, color=sim_c, edgecolors="white", linewidths=0.6, zorder=4, label="Simulated mean (bar: seed range)")

    def mark(r):
        m = ""
        if r.pdr_mean < 0.999:
            m += r" $\dagger$"
        if r.multi_outside:
            m += r" $\ddagger$"
        return m

    labels = [f"{r.scenario} ({r['mode'].upper()})" + mark(r) for _, r in d.iterrows()]
    ax.set_yticks(y)
    ax.set_yticklabels(labels, fontsize=6.3, color=SOFT["ink"])
    ax.set_xscale("log")
    ticks = [0.02, 0.05, 0.1, 0.2, 0.5, 1, 2, 5]
    ax.set_xticks(ticks)
    ax.set_xticklabels([f"{t:g}" for t in ticks])
    ax.minorticks_off()
    ax.set_xlim(0.018, 5)
    ax.set_xlabel("Session energy [J] (log scale)")
    ax.set_ylim(-0.7, len(d) - 0.3)
    ax.legend(frameon=False, fontsize=6.3, loc="lower right")
    polish_axes(ax)
    for ext in ("pdf", "png"):
        fig.savefig(FIG / f"fig_app_scenarios.{ext}", bbox_inches="tight")
    plt.close(fig)
    print(f"wrote {FIG / 'fig_app_scenarios'}.{{pdf,png}}")


def write_latex_table(df: pd.DataFrame) -> None:
    """Parameter settings and energy per scenario, sorted like the figure."""
    raw = pd.read_csv(OUT / "raw.csv", low_memory=False)
    radio = {("false", "0"): "ideal", ("true", "0.1"): "mild", ("true", "0.3"): "knee", ("true", "0.5"): "harsh"}
    lines = []
    d = df.sort_values("sim_mean_J").reset_index(drop=True)
    for _, r in d.iterrows():
        name, mode, ov = SCENARIOS[int(r.idx) - 1]
        c = M.baseline_cfg(mode)
        c.update(ov)
        if c.get("appAckMode") == "none":
            c["appAckDelay"] = "0"
        ack = "none" if c["appAckMode"] == "none" else ("echo" if c["appAckDelay"] in ("0", "0s") else f"echo {c['appAckDelay'].replace('ms', '')}\\,ms")
        rad = radio[(str(c["errorModel"]).lower(), str(c["dataBlerFloor"]))]
        cdrx = "off" if c["enableCdrx"] == "0" else c["cdrxCycle"].replace("ms", "")
        mark = ("$^{\\dagger}$" if r.pdr_mean < 0.999 else "") + ("$^{\\ddagger}$" if r.multi_outside else "")
        lines.append(
            f"{name}{mark} & { {'ciot': 'CIoT', 'edt': 'EDT', 'pur': 'PUR', 'legacy': 'Legacy'}[mode] } & {c['packetSizeAppA']} & {c['packetsPerSession']} & "
            f"{c['ceLevel']} & {c['rai']} & {c['dataInactivityTimer'].replace('s', '')} & {cdrx} & {ack} & {rad} & "
            f"{r.sim_mean_J:.3f} & {r.pred_J:.3f} & {('$-$' if r.rel_err_pct < 0 else '+') + f'{abs(r.rel_err_pct):.1f}'} & {r.pdr_mean:.2f} \\\\"
        )
    body = "\n".join(lines)
    tex = (
        "\\begin{table*}[!t]\n\\caption{Application scenarios: parameter settings, simulated session energy "
        "(mean of three unseen seeds), RF prediction, relative error, and PDR. Rows are ordered by simulated energy. "
        "Parameters not listed follow the frozen baseline. cDRX gives the cycle in ms. "
        "$^{\\dagger}$not all seeds delivered; $^{\\ddagger}$multi-report session at CE${\\geq}1$, outside the atlas.}\n"
        "\\label{tab:apps}\n\\centering\n\\scriptsize\n\\setlength{\\tabcolsep}{3.2pt}\n"
        "\\begin{tabular}{@{}lccccccccc rrrc@{}}\n\\toprule\n"
        "Scenario & Mode & Size [B] & Pkts & CE & RAI & DIT [s] & cDRX & App ACK & Radio & "
        "$E_{\\mathrm{sim}}$ [J] & $\\hat{E}$ [J] & Err. [\\%] & PDR \\\\\n\\midrule\n"
        + body + "\n\\bottomrule\n\\end{tabular}\n\\end{table*}\n"
    )
    (PAPER / "tables" / "tab_app_scenarios.tex").write_text(tex)
    print(f"wrote {PAPER / 'tables' / 'tab_app_scenarios.tex'}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--workers", type=int, default=8)
    ap.add_argument("--seeds", type=int, nargs="+", default=[101, 202, 233])
    ap.add_argument("--plot-only", action="store_true")
    a = ap.parse_args()
    jobs = build_jobs(a.seeds)
    if not a.plot_only:
        simulate(jobs, a.workers)
    df = predict_and_summarise(jobs)
    pd.set_option("display.width", 200)
    print(df[["idx", "scenario", "mode", "sim_mean_J", "pred_J", "rel_err_pct", "pdr_mean", "config_in_atlas"]].round(4).to_string(index=False))
    print(f"MAE {df.abs_err_J.mean():.4f} J | median |rel err| {df.rel_err_pct.abs().median():.1f}% | "
          f"R2 {1 - ((df.pred_J - df.sim_mean_J) ** 2).sum() / ((df.sim_mean_J - df.sim_mean_J.mean()) ** 2).sum():.3f}")
    plot(df)
    write_latex_table(df)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
