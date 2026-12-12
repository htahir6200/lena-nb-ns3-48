#!/usr/bin/env python3
"""Generate soft-styled OFAT figures for the GLOBE+ paper."""

from __future__ import annotations

from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np
import pandas as pd

from figure_style import MODE_COLORS, SOFT, apply_style, polish_axes

ROOT = Path(__file__).resolve().parents[4]
CSV = ROOT / "results" / "campaigns" / "ml_energy_atlas" / "raw.csv"
OUT = Path(__file__).resolve().parent / "figures"


def _save(fig: plt.Figure, stem: str) -> None:
    OUT.mkdir(parents=True, exist_ok=True)
    fig.savefig(OUT / f"{stem}.pdf")
    fig.savefig(OUT / f"{stem}.png")
    plt.close(fig)
    print(f"wrote {OUT / stem}.{{pdf,png}}")


def main() -> None:
    apply_style()
    df = pd.read_csv(CSV, low_memory=False)
    # Payload slice: the extended OFAT (ofatx) sweeps every payload value under every
    # mode at the frozen baseline (RAI=1, CE0), so each size bin has the same design.
    ph = df["phase"].astype(str).str.lower()
    tag = df["tag"].astype(str)
    ofat = df[(ph == "ofatx") & tag.str.contains("_rai1_packetSizeAppA_")].copy()
    ok = ofat[ofat["failure_class"].astype(str) == "ok"].copy()
    size_col = "packetSizeAppA" if "packetSizeAppA" in ok.columns else "packet_size"
    mode_col = "mode"
    e_col = "mean_energy_spent_J"
    ce_col = "ceLevel" if "ceLevel" in ok.columns else None

    sub = ok.copy()
    if ce_col is not None:
        sub = sub[pd.to_numeric(sub[ce_col], errors="coerce").fillna(0) == 0]
    sub[size_col] = pd.to_numeric(sub[size_col], errors="coerce")
    sub[e_col] = pd.to_numeric(sub[e_col], errors="coerce")
    sub = sub.dropna(subset=[size_col, e_col, mode_col])

    g = (
        sub.groupby([mode_col, size_col], as_index=False)[e_col]
        .agg(median="median", q25=lambda s: s.quantile(0.25), q75=lambda s: s.quantile(0.75), n="count")
        .sort_values(size_col)
    )

    # Soft smooth curves (PCHIP) through median points; light IQR ribbon when n>=3
    fig, ax = plt.subplots(figsize=(3.6, 2.7))
    markers = {"pur": "o", "edt": "s", "ciot": "^", "legacy": "D"}
    for mode in ["pur", "edt", "ciot", "legacy"]:
        m = g[g[mode_col].astype(str).str.lower() == mode].sort_values(size_col)
        if m.empty:
            continue
        c = MODE_COLORS[mode]
        x = m[size_col].to_numpy(dtype=float)
        y = m["median"].to_numpy(dtype=float)
        if (m["n"] >= 2).any():
            ax.fill_between(
                x,
                m["q25"],
                m["q75"],
                color=c,
                alpha=0.10,
                linewidth=0,
            )
        if len(x) >= 4:
            try:
                from scipy.interpolate import PchipInterpolator

                xs = np.linspace(x.min(), x.max(), 200)
                ys = PchipInterpolator(x, y)(xs)
                ax.plot(xs, ys, color=c, linewidth=1.7, alpha=0.95)
            except Exception:
                ax.plot(x, y, color=c, linewidth=1.7, alpha=0.95)
        else:
            ax.plot(x, y, color=c, linewidth=1.7, alpha=0.95)
        ax.plot(
            x,
            y,
            linestyle="none",
            marker=markers[mode],
            color=c,
            label=mode.upper(),
            markersize=4.5,
            markerfacecolor="white",
            markeredgewidth=1.1,
            zorder=3,
        )
    ax.set_xlabel("Payload size [B]")
    ax.set_ylabel("Median session energy [J]")
    ax.legend(frameon=False, ncol=2, loc="upper left")
    polish_axes(ax)
    _save(fig, "fig_ofat_energy_vs_size")

    # Horizontal lollipop at 49 B
    b = sub[np.isclose(sub[size_col], 49.0)]
    med = b.groupby(b[mode_col].astype(str).str.lower())[e_col].median()
    order = [m for m in ["pur", "edt", "ciot", "legacy"] if m in med.index]
    if order:
        fig, ax = plt.subplots(figsize=(3.4, 2.4))
        y = np.arange(len(order))
        vals = [float(med[m]) for m in order]
        colors = [MODE_COLORS[m] for m in order]
        ax.hlines(y, 0, vals, color=colors, linewidth=1.8, alpha=0.85)
        ax.scatter(vals, y, s=55, color=colors, zorder=3, edgecolors="white", linewidths=0.8)
        ax.set_yticks(y)
        ax.set_yticklabels([m.upper() for m in order])
        ax.set_xlabel("Median session energy [J]")
        ax.set_xlim(0, max(vals) * 1.18)
        for yi, v in zip(y, vals):
            ax.text(v + max(vals) * 0.02, yi, f"{v:.3f}", va="center", fontsize=7.5, color=SOFT["muted"])
        polish_axes(ax)
        _save(fig, "fig_ofat_mode_baseline")

    print("ofat ok rows", len(ok))
    print("done")


if __name__ == "__main__":
    main()
