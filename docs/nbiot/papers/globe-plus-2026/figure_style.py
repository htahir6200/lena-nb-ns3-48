#!/usr/bin/env python3
"""Shared soft journal styling for GLOBE+ figures."""

from __future__ import annotations

import matplotlib.pyplot as plt

# Soft, low-chroma IEEE-friendly palette (avoid neon / traffic-light contrast)
SOFT = {
    "ink": "#3d4a5c",
    "muted": "#7a8699",
    "grid": "#d9dee7",
    "teal": "#6a9eaf",
    "slate": "#8a96a8",
    "sage": "#8fad9a",
    "sand": "#c4b49a",
    "rose": "#c49a9a",
    "lilac": "#a39bb8",
    "mist": "#e8eef2",
    "panel": "#f7f8fa",
}

MODE_COLORS = {
    "pur": "#6a9eaf",
    "edt": "#8fad9a",
    "ciot": "#c4b49a",
    "legacy": "#a39bb8",
}

PHASE_COLORS = {
    "smoke": "#c4b49a",
    "ofat": "#8fad9a",
    "ofatx": "#b9c99a",
    "fact": "#d4a59a",
    "lhs": "#6a9eaf",
    "stress": "#a39bb8",
}


def apply_style() -> None:
    plt.rcParams.update(
        {
            "font.family": "serif",
            "font.size": 9,
            "axes.labelsize": 9.5,
            "axes.titlesize": 10,
            "legend.fontsize": 8,
            "xtick.labelsize": 8,
            "ytick.labelsize": 8,
            "figure.dpi": 150,
            "savefig.dpi": 300,
            "savefig.bbox": "tight",
            "axes.grid": True,
            "grid.alpha": 0.35,
            "grid.color": SOFT["grid"],
            "axes.edgecolor": SOFT["slate"],
            "axes.labelcolor": SOFT["ink"],
            "xtick.color": SOFT["ink"],
            "ytick.color": SOFT["ink"],
            "text.color": SOFT["ink"],
            "axes.facecolor": SOFT["panel"],
            "figure.facecolor": "white",
            "axes.spines.top": False,
            "axes.spines.right": False,
            "lines.solid_capstyle": "round",
        }
    )


def polish_axes(ax) -> None:
    ax.tick_params(length=3, width=0.6)
    for spine in ("left", "bottom"):
        ax.spines[spine].set_linewidth(0.7)
        ax.spines[spine].set_color(SOFT["slate"])
