#!/usr/bin/env python3
"""Dataset / learning-curve / feature-importance figures (soft style)."""

from __future__ import annotations

import sys
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np
import pandas as pd
from sklearn.ensemble import RandomForestRegressor
from sklearn.metrics import mean_absolute_error, r2_score
from sklearn.model_selection import train_test_split

from figure_style import PHASE_COLORS, SOFT, apply_style, polish_axes

HERE = Path(__file__).resolve().parent
ROOT = HERE
while ROOT != ROOT.parent and not (ROOT / "results" / "campaigns" / "ml_energy_atlas" / "raw.csv").exists():
    ROOT = ROOT.parent
CSV = ROOT / "results" / "campaigns" / "ml_energy_atlas" / "raw.csv"
ML = ROOT / "docs" / "nbiot" / "ml-energy-recommender"
FIG = HERE / "figures"
TAB = HERE / "tables"
ART = ML / "artifacts"


def _save(fig: plt.Figure, stem: str) -> None:
    FIG.mkdir(parents=True, exist_ok=True)
    fig.savefig(FIG / f"{stem}.pdf")
    fig.savefig(FIG / f"{stem}.png")
    plt.close(fig)
    print(f"wrote {FIG / stem}.{{pdf,png}}")


def _delivered(df: pd.DataFrame) -> pd.Series:
    """Delivery label used for training: full delivery and no failure class.

    Neighbour-cell classes only record the path a delivered resume took.
    """
    fc = df["failure_class"].astype(str).str.lower()
    pdr = pd.to_numeric(df["pdr"], errors="coerce").fillna(0)
    return (pdr >= 1.0 - 1e-9) & ((fc == "ok") | fc.str.startswith("neighbour_"))


def fig_composition(df: pd.DataFrame) -> None:
    counts = df["phase"].astype(str).str.lower().value_counts()
    order = [p for p in ["smoke", "ofat", "ofatx", "fact", "lhs", "stress"] if p in counts.index]
    vals = [int(counts[p]) for p in order]
    colors = [PHASE_COLORS[p] for p in order]
    fig, ax = plt.subplots(figsize=(3.3, 3.0))
    wedges, texts, autotexts = ax.pie(
        vals,
        labels=None,
        colors=colors,
        startangle=90,
        wedgeprops=dict(width=0.42, edgecolor="white", linewidth=1.2),
        autopct=lambda pct: f"{pct:.1f}%" if pct >= 3 else "",
        pctdistance=0.78,
    )
    for t in autotexts:
        t.set_fontsize(7)
        t.set_color(SOFT["ink"])
    ax.legend(
        [{"ofatx": "OFAT-X", "fact": "FACTORIAL"}.get(p, p.upper()) for p in order],
        frameon=False,
        loc="center left",
        bbox_to_anchor=(0.98, 0.5),
        fontsize=7.5,
    )
    ax.text(0, 0, f"{sum(vals):,}\njobs", ha="center", va="center", fontsize=9, color=SOFT["ink"])
    ax.set_title("Atlas composition by phase", pad=8)
    _save(fig, "fig_dataset_composition")


def fig_label_balance(df: pd.DataFrame) -> None:
    ok = int(_delivered(df).sum())
    fail = len(df) - ok
    # Soft stacked share bar + annotation (not a loud two-bar chart)
    fig, ax = plt.subplots(figsize=(3.6, 1.6))
    ax.barh([0], [ok], color=SOFT["sage"], height=0.45, label="ok")
    ax.barh([0], [fail], left=[ok], color=SOFT["lilac"], height=0.45, label="fail")
    ax.set_yticks([])
    ax.set_xlabel("Rows in raw atlas")
    total = ok + fail
    ax.text(ok / 2, 0, f"ok\n{ok:,}\n({100*ok/total:.1f}%)", ha="center", va="center", fontsize=7.5, color="white")
    ax.text(ok + fail / 2, 0, f"fail\n{fail:,}\n({100*fail/total:.1f}%)", ha="center", va="center", fontsize=7.5, color="white")
    ax.set_xlim(0, total)
    polish_axes(ax)
    ax.spines["left"].set_visible(False)
    _save(fig, "fig_label_balance")


def write_tables(df: pd.DataFrame) -> None:
    TAB.mkdir(parents=True, exist_ok=True)
    rows = []
    for phase, g in df.groupby(df["phase"].astype(str).str.lower()):
        ok = _delivered(g).sum()
        rows.append(
            {
                "phase": phase,
                "n_jobs": len(g),
                "n_ok": int(ok),
                "n_fail_or_other": int(len(g) - ok),
                "median_energy_J_ok": float(
                    pd.to_numeric(g.loc[_delivered(g), "mean_energy_spent_J"], errors="coerce").median()
                )
                if ok
                else float("nan"),
            }
        )
    rows.append(
        {
            "phase": "TOTAL",
            "n_jobs": len(df),
            "n_ok": int(_delivered(df).sum()),
            "n_fail_or_other": int((~_delivered(df)).sum()),
            "median_energy_J_ok": float(
                pd.to_numeric(
                    df.loc[_delivered(df), "mean_energy_spent_J"],
                    errors="coerce",
                ).median()
            ),
        }
    )
    pd.DataFrame(rows).to_csv(TAB / "tab_dataset_summary.csv", index=False)

    params = [
        ("Sending mode", "legacy, ciot, edt, pur", "TS 36.331 Rel-13/15/16 procedures", "OFAT+LHS"),
        ("RAI", "0, 1", "TS 24.301 Release Assistance Indication", "OFAT+LHS"),
        ("Packet size [B]", "20--500", "Short-data TBS limits + mid-size stress", "OFAT+LHS"),
        ("Packets/session", "1--5", "Sparse CIoT traffic shapes", "OFAT-X/stress"),
        ("CE level", "0, 1, 2", "TS 36.213 / TR 45.820 CE classes", "OFAT+LHS"),
        ("Radio profile", "ideal/mild/knee/harsh", "Campaign error floors for stress", "OFAT+LHS"),
        ("Data BLER floor", "0--0.5", "Stress proxy (not a 3GPP IE)", "OFAT+LHS"),
        ("Ctrl error floor", "0--0.35", "Stress proxy (not a 3GPP IE)", "OFAT+LHS"),
        ("App ACK", "none, echo", "Application reliability coupling", "OFAT+LHS"),
        ("App ACK delay", "0--5 s", "DL response latency sweep", "OFAT+LHS"),
        ("SGi delay", "1--200 ms", "Core/SGi latency sweep", "OFAT+LHS"),
        ("DIT", "2--60 s", "TS 36.331 DataInactivityTimer (subset)", "OFAT+LHS"),
        ("T3324 / T3412", "0--186 min / 1 h--54 d", "TS 24.301 / 24.008 PSM timers", "OFAT+LHS"),
        ("eDRX / PTW", "2.56--163.84 s / 8 ms--2.56 s", "TS 24.008 / 36.304 eDRX", "OFAT+LHS"),
        ("cDRX enable", "0, 1", "TS 36.331 connected DRX", "OFAT+LHS"),
        ("Cell size [m]", "250--5000", "Coverage geometry sweep", "OFAT"),
        ("Neighbour / eNBs", "1--2; setup/retrieve", "Neighbour-resume cases", "OFAT/stress"),
    ]
    pd.DataFrame(params, columns=["parameter", "value_range", "motivation", "where"]).to_csv(
        TAB / "tab_parameter_ranges.csv", index=False
    )
    print(f"wrote {TAB / 'tab_dataset_summary.csv'}")
    print(f"wrote {TAB / 'tab_parameter_ranges.csv'}")


def learning_curves_and_importance() -> None:
    sys.path.insert(0, str(ML))
    from train_recommender import (  # noqa: E402
        ATLAS_RAW,
        SENSORS_FALLBACK,
        load_atlas,
        load_sensors_fallback,
        prepare_training_frame,
    )

    atlas = load_atlas(ATLAS_RAW)
    sensors = load_sensors_fallback(SENSORS_FALLBACK)
    df, feature_cols, _ = prepare_training_frame(atlas, sensors)
    X = df[feature_cols].to_numpy(dtype=float)
    y = df["mean_energy_spent_J"].to_numpy(dtype=float)
    y_log = np.log1p(y)
    y_fail = df["fail"].to_numpy(dtype=int)

    Xtr, Xte, ytr, yte, yf_tr, yf_te = train_test_split(
        X, y_log, y_fail, test_size=0.20, random_state=42, stratify=y_fail
    )

    # Deployed (Optuna-selected) RF energy hyperparameters from the tuned run.
    import json

    best = json.loads((ML / "artifacts" / "metrics.json").read_text())["metrics"]["best_energy_params"]
    rf_params = {k: best[k] for k in ("n_estimators", "max_depth", "min_samples_leaf", "max_features")}
    fracs = [0.05, 0.1, 0.2, 0.4, 0.6, 0.8, 1.0]
    mae_n, r2_n = [], []
    rng = np.random.RandomState(42)
    ns = []
    for f in fracs:
        n = max(500, int(len(Xtr) * f))
        ns.append(n)
        idx = rng.choice(len(Xtr), size=n, replace=False)
        model = RandomForestRegressor(**rf_params, n_jobs=6, random_state=42)
        model.fit(Xtr[idx], ytr[idx])
        pred = np.expm1(model.predict(Xte))
        true = np.expm1(yte)
        mae_n.append(float(mean_absolute_error(true, pred)))
        r2_n.append(float(r2_score(true, pred)))
        print(f"  frac={f:.2f} n={n} MAE={mae_n[-1]:.4f}")

    fig, ax1 = plt.subplots(figsize=(3.5, 2.6))
    ax1.fill_between(ns, mae_n, color=SOFT["teal"], alpha=0.15, linewidth=0)
    ax1.plot(ns, mae_n, "o-", color=SOFT["teal"], label="Test MAE", markersize=4.5, linewidth=1.6, markerfacecolor="white")
    ax1.set_xlabel("Training rows")
    ax1.set_ylabel("Test MAE [J]", color=SOFT["teal"])
    ax2 = ax1.twinx()
    ax2.plot(ns, r2_n, "s--", color=SOFT["sand"], label="Test $R^2$", markersize=4.5, linewidth=1.4, markerfacecolor="white")
    ax2.set_ylabel("Test $R^2$", color=SOFT["sand"])
    ax2.set_ylim(0, 1.05)
    ax2.spines["right"].set_visible(True)
    ax2.spines["right"].set_color(SOFT["sand"])
    h1, l1 = ax1.get_legend_handles_labels()
    h2, l2 = ax2.get_legend_handles_labels()
    ax1.legend(h1 + h2, l1 + l2, loc="center right", fontsize=7, frameon=False)
    polish_axes(ax1)
    _save(fig, "fig_learning_curve_n")

    # Feature importance from deployed-like RF on full train
    model = RandomForestRegressor(**rf_params, n_jobs=6, random_state=42)
    model.fit(Xtr, ytr)
    imp = pd.Series(model.feature_importances_, index=feature_cols).sort_values(ascending=True)
    # Show top-12 for readability
    top = imp.tail(12)
    fig, ax = plt.subplots(figsize=(3.6, 3.4))
    y = np.arange(len(top))
    ax.hlines(y, 0, top.values, color=SOFT["teal"], linewidth=1.6, alpha=0.8)
    ax.scatter(top.values, y, s=42, color=SOFT["teal"], edgecolors="white", linewidths=0.7, zorder=3)
    ax.set_yticks(y)
    ax.set_yticklabels([_pretty_feat(f) for f in top.index], fontsize=7.5)
    ax.set_xlabel("RF impurity importance")
    polish_axes(ax)
    _save(fig, "fig_feature_importance")

    pd.DataFrame({"train_rows": ns, "test_mae_J": mae_n, "test_r2": r2_n}).to_csv(
        TAB / "tab_learning_curve_n.csv", index=False
    )
    top.sort_values(ascending=False).to_csv(TAB / "tab_feature_importance.csv", header=["importance"])


def _pretty_feat(name: str) -> str:
    mapping = {
        "packet_size": "packet size",
        "packets_per_session": "packets / session",
        "ce_level": "CE level",
        "error_model": "error model",
        "data_error_floor": "data BLER floor",
        "data_bler": "data BLER",
        "ctrl_error_floor": "ctrl error floor",
        "ctrl_error": "ctrl error",
        "dit_s": "DIT",
        "t3324_s": "T3324",
        "t3412_s": "T3412",
        "app_ack_echo": "app ACK",
        "app_ack_delay_s": "ACK delay",
        "sgi_delay_s": "SGi delay",
        "cdrx_enable": "cDRX",
        "enable_cdrx": "cDRX",
        "edrx_enable": "eDRX",
        "psm_enable": "PSM",
        "neighbour_resume": "neighbour resume",
        "retrieve_context": "retrieve context",
        "num_enb": "num eNB",
        "cell_size_m": "cell size",
        "los": "LoS",
        "mode_legacy": "mode: legacy",
        "mode_ciot": "mode: CIoT",
        "mode_edt": "mode: EDT",
        "mode_pur": "mode: PUR",
        "rai": "RAI",
    }
    return mapping.get(name, name.replace("_", " "))


def main() -> None:
    apply_style()
    print("Loading", CSV)
    df = pd.read_csv(CSV, low_memory=False)
    fig_composition(df)
    fig_label_balance(df)
    write_tables(df)
    print("Learning curves + importance...")
    learning_curves_and_importance()
    print("done")


if __name__ == "__main__":
    main()
