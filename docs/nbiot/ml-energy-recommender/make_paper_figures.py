#!/usr/bin/env python3
"""Soft-styled bake-off / parity / residual figures for GLOBE+.

Writes into artifacts/figures/ and copies PDF/PNG into the paper figures/ folder.
"""

from __future__ import annotations

import argparse
import json
import shutil
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np
import pandas as pd
from matplotlib.colors import LinearSegmentedColormap

# Allow running from ml-energy-recommender/ or importing style from paper dir
HERE = Path(__file__).resolve().parent
ART = HERE / "artifacts"
FIG = ART / "figures"
STYLE_DIR = HERE.parent / "papers" / "globe-plus-2026"
PAPER_FIG = STYLE_DIR / "figures"
import sys

sys.path.insert(0, str(STYLE_DIR))
from figure_style import SOFT, apply_style, polish_axes  # noqa: E402


def _save(fig: plt.Figure, stem: str) -> None:
    FIG.mkdir(parents=True, exist_ok=True)
    PAPER_FIG.mkdir(parents=True, exist_ok=True)
    for d in (FIG, PAPER_FIG):
        fig.savefig(d / f"{stem}.png")
        fig.savefig(d / f"{stem}.pdf")
    plt.close(fig)
    print(f"wrote {stem}.{{png,pdf}} → artifacts + paper figures")


def _load_energy(prefer: str) -> pd.DataFrame:
    tuned = ART / "tuned_regressors.csv"
    bake = ART / "bakeoff_regressors.csv"
    if prefer == "tuned" and tuned.exists():
        df = pd.read_csv(tuned)
        if "test_mae_J" in df.columns:
            df = df.rename(columns={"test_mae_J": "mae_J", "test_r2": "r2"})
        return df
    return pd.read_csv(bake)


def _load_fail(prefer: str) -> pd.DataFrame:
    tuned = ART / "tuned_classifiers.csv"
    bake = ART / "bakeoff_classifiers.csv"
    if prefer == "tuned" and tuned.exists():
        df = pd.read_csv(tuned)
        if "test_roc_auc" in df.columns:
            df = df.rename(
                columns={
                    "test_roc_auc": "roc_auc",
                    "test_accuracy": "accuracy",
                    "test_f1": "f1",
                }
            )
        return df
    return pd.read_csv(bake)


def _pretty_name(n: str) -> str:
    return (
        str(n)
        .replace("random_forest", "Random Forest")
        .replace("hist_gradient_boosting", "HistGB")
        .replace("mlp_sklearn", "MLP (sklearn)")
        .replace("mlp_torch_mps", "MLP (Torch)")
        .replace("linear_svr", "Linear SVR")
        .replace("linear_svc", "Linear SVC")
        .replace("logistic", "Logistic")
        .replace("ridge", "Ridge")
        .replace("xgboost", "XGBoost")
        .replace("lightgbm", "LightGBM")
    )


def fig_energy_ranked(df: pd.DataFrame) -> None:
    """Ranked MAE lollipops with R² printed beside each stem (no overlapping bubbles)."""
    d = df.sort_values("mae_J", ascending=False).copy()  # best at top after invert
    d["label"] = d["name"].map(_pretty_name)
    fig, ax = plt.subplots(figsize=(4.4, 3.5))
    y = np.arange(len(d))
    colors = []
    for _, row in d.iterrows():
        name = str(row["name"]).lower()
        if "forest" in name:
            colors.append("#3d7a8c")  # winner: slightly stronger teal
        elif "ridge" in name or "svr" in name:
            colors.append("#9a8fb0")
        elif "mlp" in name:
            colors.append("#b89a78")
        else:
            colors.append("#6f9a86")
    ax.hlines(y, 0, d["mae_J"], color=colors, linewidth=1.7, alpha=0.9)
    ax.scatter(
        d["mae_J"],
        y,
        s=52,
        c=colors,
        zorder=3,
        edgecolors="white",
        linewidths=0.9,
    )
    xmax = float(d["mae_J"].max())
    # Dedicated R² column for good models; for linear models place text past the marker
    r2_col = 0.095
    for yi, (_, row) in enumerate(d.iterrows()):
        if row["mae_J"] < 0.12:
            x_txt = r2_col
        else:
            x_txt = float(row["mae_J"]) + 0.028
        ax.text(
            x_txt,
            yi,
            f"$R^2$={row['r2']:.3f}",
            va="center",
            ha="left",
            fontsize=7,
            color="#4a5564",
        )
    ax.set_yticks(y)
    ax.set_yticklabels(d["label"], fontsize=8)
    ax.set_xlabel("Test MAE [J]  (lower better)")
    ax.set_xlim(0, xmax + 0.09)
    # Light band separating ensembles from linear cliff
    if (d["mae_J"] > 0.15).any() and (d["mae_J"] < 0.15).any():
        ax.axvline(0.15, color=SOFT["grid"], linestyle=":", linewidth=0.9)
    polish_axes(ax)
    ax.set_facecolor("white")
    _save(fig, "fig_energy_mae_r2")


def fig_fail_lollipop(df: pd.DataFrame) -> None:
    d = df.sort_values("roc_auc", ascending=True).copy()
    d["label"] = d["name"].map(_pretty_name)
    fig, ax = plt.subplots(figsize=(4.0, 3.4))
    y = np.arange(len(d))
    ax.hlines(y, 0.7, d["roc_auc"], color="#3d7a8c", linewidth=1.5, alpha=0.85)
    ax.scatter(d["roc_auc"], y, s=48, color="#3d7a8c", zorder=3, edgecolors="white", linewidths=0.7, label="ROC-AUC")
    ax.scatter(d["f1"], y, s=36, color="#b89a78", zorder=3, marker="D", edgecolors="white", linewidths=0.6, label="F1")
    ax.set_yticks(y)
    ax.set_yticklabels(d["label"], fontsize=7.5)
    ax.set_xlabel("Score")
    ax.set_xlim(0.7, 1.02)
    ax.legend(frameon=False, loc="lower right", fontsize=7)
    polish_axes(ax)
    ax.set_facecolor("white")
    _save(fig, "fig_fail_auc_f1")


def fig_parity_from_predictions() -> None:
    pred_path = ART / "energy_test_predictions.csv"
    if not pred_path.exists():
        print("skip parity: no energy_test_predictions.csv yet")
        return
    p = pd.read_csv(pred_path)
    y = p["y_true_J"].to_numpy()
    yhat = p["y_pred_J"].to_numpy()
    # Stronger contrast: lowest bin already teal enough to see on white/print
    cmap = LinearSegmentedColormap.from_list(
        "parity_vis",
        ["#9ec9d4", "#5a9eae", "#2f6f7e", "#163943"],
    )

    fig, ax = plt.subplots(figsize=(3.6, 3.6))
    ax.set_facecolor("white")
    fig.patch.set_facecolor("white")
    hb = ax.hexbin(
        y,
        yhat,
        gridsize=30,
        cmap=cmap,
        mincnt=1,
        linewidths=0.25,
        edgecolors="#ffffff",
        bins="log",
    )
    lim = [0, max(float(y.max()), float(yhat.max())) * 1.02]
    ax.plot(lim, lim, color="#6b4f2e", linestyle="--", linewidth=1.6, label="ideal $\\hat{E}=E$", zorder=4)
    ax.set_xlim(lim)
    ax.set_ylim(lim)
    ax.set_xlabel("Simulated energy [J]")
    ax.set_ylabel("Predicted energy [J]")
    cb = fig.colorbar(hb, ax=ax, fraction=0.046, pad=0.04)
    cb.set_label("count (log bins)", fontsize=7)
    cb.ax.tick_params(labelsize=6.5)
    ax.legend(loc="upper left", frameon=True, framealpha=0.95, fontsize=7, edgecolor="#c5ccd4", fancybox=False)
    polish_axes(ax)
    _save(fig, "fig_energy_parity")

    err = yhat - y
    fig, ax = plt.subplots(figsize=(4.2, 2.8))
    ax.set_facecolor("white")
    # Show the central 99% of residuals on fine bins; a few large tail misses
    # would otherwise stretch the axis and force coarse bins.
    lo, hi = np.percentile(err, [0.5, 99.5])
    half = max(abs(lo), abs(hi))
    inside = (err >= -half) & (err <= half)
    edges = np.linspace(-half, half, 121)
    # density over all residuals, so the outside share is not redistributed
    ax.hist(err[inside], bins=edges, color="#3d7a8c", alpha=0.45, edgecolor="white",
            weights=np.full(inside.sum(), 1.0 / (len(err) * (edges[1] - edges[0]))))
    from scipy.stats import gaussian_kde

    # Silverman bandwidth on the robust spread (IQR), which tracks the central peak.
    q25, q75 = np.percentile(err, [25, 75])
    sigma = min(np.std(err), (q75 - q25) / 1.349)
    bw = 0.9 * sigma * len(err) ** (-0.2)
    kde = gaussian_kde(err, bw_method=bw / np.std(err))
    xs = np.linspace(-half, half, 600)
    ax.plot(xs, kde(xs), color="#1a4550", linewidth=1.6, label="Gaussian KDE")
    ax.legend(frameon=False, fontsize=7)
    ax.text(0.98, 0.95, f"{100 * (1 - inside.mean()):.1f}% of residuals\noutside $\\pm${half:.2f} J",
            transform=ax.transAxes, ha="right", va="top", fontsize=7, color="#4a5560")
    ax.set_xlim(-half, half)
    ax.axvline(0, color="#8a6a45", linewidth=1.2, linestyle="--")
    ax.set_xlabel("Prediction error [J] (pred − true)")
    ax.set_ylabel("Density")
    polish_axes(ax)
    _save(fig, "fig_pred_error_hist")


def main() -> None:
    apply_style()
    ap = argparse.ArgumentParser()
    ap.add_argument("--prefer", choices=["tuned", "bakeoff"], default="tuned")
    args = ap.parse_args()
    prefer = args.prefer
    metrics = ART / "metrics.json"
    if prefer == "tuned" and metrics.exists():
        m = json.loads(metrics.read_text())
        trials = m.get("metrics", {}).get("trials_per_model", 0)
        if trials is not None and int(trials) < 20:
            print(f"note: trials_per_model={trials}")
    edf = _load_energy(prefer)
    fdf = _load_fail(prefer)
    if "mae_J" not in edf.columns and "test_mae_J" in edf.columns:
        edf = edf.rename(columns={"test_mae_J": "mae_J", "test_r2": "r2"})
    fig_energy_ranked(edf)
    fig_fail_lollipop(fdf)
    fig_parity_from_predictions()
    print("done")


if __name__ == "__main__":
    main()
