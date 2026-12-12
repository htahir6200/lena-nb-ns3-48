#!/usr/bin/env python3
"""Train NB-IoT energy regressor + failure classifier; catalog recommender.

Primary data: results/campaigns/ml_energy_atlas/raw.csv
Optional augment: results/campaigns/sensors_fallback_raw.csv (tag-parsed features)
"""

from __future__ import annotations

import argparse
import json
import re
import warnings
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

import joblib
import numpy as np
import pandas as pd
from sklearn.ensemble import (
    HistGradientBoostingClassifier,
    HistGradientBoostingRegressor,
    RandomForestClassifier,
    RandomForestRegressor,
)
from sklearn.metrics import (
    accuracy_score,
    mean_absolute_error,
    r2_score,
    roc_auc_score,
)
from sklearn.model_selection import train_test_split

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
ATLAS_RAW = REPO / "results" / "campaigns" / "ml_energy_atlas" / "raw.csv"
SENSORS_FALLBACK = REPO / "results" / "campaigns" / "sensors_fallback_raw.csv"
OFAT_SUMMARY = REPO / "results" / "campaigns" / "p53_ofat_energy_summary.csv"
ARTIFACTS = HERE / "artifacts"

# Canonical feature names used by both trainer and recommender / web app.
FEATURE_CANDIDATES = [
    "mode_legacy",
    "mode_ciot",
    "mode_edt",
    "mode_pur",
    "rai",
    "packet_size",
    "packets_per_session",
    "ce_level",
    "error_model",
    "data_bler",
    "ctrl_error",
    "dit_s",
    "t3324_s",
    "t3412_s",
    "app_ack_echo",
    "app_ack_delay_s",
    "sgi_delay_s",
    "enable_cdrx",
    "force_resume_neighbor",
    "retrieve_resume_context",
    "num_enb",
    "cell_size_m",
    "line_of_sight",
    "enable_edrx",
    "enable_psm",
]

MODE_ORDER = ["legacy", "ciot", "edt", "pur"]

# Known OFAT means (J) from p53_ofat_energy_summary — used only if raw.csv is missing.
OFAT_DEMO_MEANS = {
    "legacy": 0.538631725,
    "ciot": 0.5349805975,
    "edt": 0.04928053975,
    "pur": 0.011272489,
    "rai": 0.048992107,  # ciot+rai
    "pur_rai": 0.011272489,
}


def _parse_time_to_seconds(val: Any) -> float:
    if val is None or (isinstance(val, float) and np.isnan(val)):
        return np.nan
    if isinstance(val, (int, float)):
        return float(val)
    s = str(val).strip().lower()
    if s in ("", "nan", "none"):
        return np.nan
    m = re.fullmatch(r"([+-]?\d+(?:\.\d+)?)([a-z]*)", s)
    if not m:
        try:
            return float(s)
        except ValueError:
            return np.nan
    num = float(m.group(1))
    unit = m.group(2) or "s"
    scale = {
        "ms": 1e-3,
        "s": 1.0,
        "m": 60.0,
        "min": 60.0,
        "h": 3600.0,
        "d": 86400.0,
    }.get(unit)
    if scale is None:
        return np.nan
    return num * scale


def _as_float(val: Any, default: float = np.nan) -> float:
    if val is None or (isinstance(val, float) and np.isnan(val)):
        return default
    if isinstance(val, (int, float, np.integer, np.floating)):
        return float(val)
    s = str(val).strip().lower()
    if s in ("", "nan", "none"):
        return default
    if s in ("true", "yes", "on"):
        return 1.0
    if s in ("false", "no", "off"):
        return 0.0
    try:
        return float(s)
    except ValueError:
        return default


def _coalesce_energy(df: pd.DataFrame) -> pd.Series:
    """Prefer mean_energy_spent_J; fall back to lowercase duplicate from harness quirks."""
    out = pd.Series(np.nan, index=df.index, dtype=float)
    for col in ("mean_energy_spent_J", "mean_energy_spent_j"):
        if col in df.columns:
            out = out.fillna(pd.to_numeric(df[col], errors="coerce"))
    return out


def _mode_one_hot(mode: str) -> Dict[str, float]:
    mode = (mode or "ciot").lower()
    return {f"mode_{m}": 1.0 if mode == m else 0.0 for m in MODE_ORDER}


def _infer_mode_from_flags(row: pd.Series) -> str:
    if "mode" in row.index and str(row.get("mode", "")).strip():
        m = str(row["mode"]).strip().lower()
        if m in MODE_ORDER:
            return m
    pur = _as_float(row.get("pur"), 0.0)
    edt = _as_float(row.get("edt"), 0.0)
    ciot = _as_float(row.get("ciot"), 0.0)
    if pur >= 0.5:
        return "pur"
    if edt >= 0.5:
        return "edt"
    if ciot >= 0.5:
        return "ciot"
    return "legacy"


def parse_sensors_tag(tag: str) -> Dict[str, float]:
    """Map sensors_fallback / paper_exploration tags to numeric features."""
    t = (tag or "").lower()
    feats: Dict[str, float] = {
        "rai": 1.0,
        "packet_size": 49.0,
        "packets_per_session": 1.0,
        "ce_level": 0.0,
        "error_model": 0.0,
        "data_bler": 0.0,
        "ctrl_error": 0.0,
        "dit_s": 10.0,
        "t3324_s": 3.5,
        "t3412_s": 5.0 * 86400.0,
        "app_ack_echo": 0.0,
        "app_ack_delay_s": 0.0,
        "sgi_delay_s": 0.01,
        "enable_cdrx": 0.0,
        "force_resume_neighbor": 0.0,
        "retrieve_resume_context": 0.0,
        "num_enb": 1.0,
        "cell_size_m": 500.0,
        "line_of_sight": 0.0,
        "enable_edrx": 1.0,
        "enable_psm": 1.0,
    }

    mode = "ciot"
    if t.startswith("mode_"):
        rest = t[len("mode_") :]
        if rest == "pur_rai":
            mode, feats["rai"] = "pur", 1.0
        elif rest == "rai":
            mode, feats["rai"] = "ciot", 1.0
        elif rest in MODE_ORDER:
            mode = rest
            feats["rai"] = 0.0 if rest in ("legacy", "ciot", "edt", "pur") else 1.0
            # mode_* OFAT in sensors set: legacy/ciot/edt/pur typically RAI=0;
            # mode_rai / mode_pur_rai set above.
            if rest == "legacy":
                feats["rai"] = 0.0
            elif rest in ("ciot", "edt", "pur"):
                feats["rai"] = 0.0
    elif t.startswith("pur_"):
        mode = "pur"
    elif t.startswith("edt_"):
        mode = "edt"
    elif t.startswith("rai_"):
        mode = "ciot"
        feats["rai"] = 1.0
    elif t.startswith("ciot_"):
        mode = "ciot"
        feats["rai"] = 0.0
    elif "neighbor" in t or t.startswith("home_") or t.startswith("same_cell"):
        mode = "pur" if "pur" in t else "ciot"

    feats.update(_mode_one_hot(mode))

    m = re.search(r"sz(\d+)", t)
    if m:
        feats["packet_size"] = float(m.group(1))
    m = re.search(r"dit(\d+)s", t)
    if m:
        feats["dit_s"] = float(m.group(1))
    m = re.search(r"burst(\d+)", t)
    if m:
        feats["packets_per_session"] = float(m.group(1))
    m = re.search(r"cell(\d+)", t)
    if m:
        feats["cell_size_m"] = float(m.group(1))
    m = re.search(r"ue(\d+)", t)
    if m:
        pass  # load proxy unused in feature list
    m = re.search(r"t(\d+)$", t)
    if m and "dit" not in t:
        # long-IAT markers like edt_sz100_t180 → keep as packet interval hint only
        pass

    if "radio_harsh" in t:
        feats["error_model"] = 1.0
        feats["data_bler"] = 0.5
        feats["ctrl_error"] = 0.25
    elif "radio_knee" in t:
        feats["error_model"] = 1.0
        feats["data_bler"] = 0.3
        feats["ctrl_error"] = 0.15
    elif "radio_mild" in t:
        feats["error_model"] = 1.0
        feats["data_bler"] = 0.1
        feats["ctrl_error"] = 0.05
    elif "radio_ideal" in t:
        feats["error_model"] = 0.0
        feats["data_bler"] = 0.0
        feats["ctrl_error"] = 0.0

    if "neighbor" in t or "no_retrieve" in t:
        feats["num_enb"] = 2.0
        feats["force_resume_neighbor"] = 1.0
        feats["retrieve_resume_context"] = 1.0 if "retrieve" in t and "no_retrieve" not in t else 0.0
    if "home_pur" in t or "same_cell" in t:
        feats["force_resume_neighbor"] = 0.0
        feats["num_enb"] = 2.0 if "same_cell" in t or "home" in t else 1.0

    return feats


def synthesize_demo_csv(path: Path) -> pd.DataFrame:
    """Tiny demo rows from known OFAT means — only when atlas raw.csv is missing."""
    rows = []
    for case, energy in OFAT_DEMO_MEANS.items():
        if case == "rai":
            mode, rai = "ciot", 1
        elif case == "pur_rai":
            mode, rai = "pur", 1
        else:
            mode, rai = case, 0
        rows.append(
            {
                "job_id": f"demo_{case}",
                "phase": "demo",
                "family": "demo_ofat",
                "tag": case,
                "seed": 5,
                "mode": mode,
                "rc": 0,
                "ciot": int(mode in ("ciot", "edt", "pur")),
                "edt": int(mode == "edt"),
                "pur": int(mode == "pur"),
                "rai": rai,
                "packetsPerSession": 1,
                "packetSizeAppA": 49,
                "ceLevel": 0,
                "errorModel": 0,
                "dataBlerFloor": 0,
                "ctrlErrorFloor": 0,
                "dataInactivityTimer": "10s",
                "t3324": "3.5s",
                "t3412": "5d",
                "appAckMode": "none",
                "appAckDelay": 0,
                "sgiDelay": "10ms",
                "enableCdrx": 0,
                "forceResumeNeighbor": 0,
                "retrieveResumeContext": 0,
                "numEnb": 1,
                "cellSize": 500,
                "lineOfSight": 0,
                "enableEdrx": 1,
                "enablePsm": 1,
                "pdr": 1.0,
                "failure_class": "ok",
                "mean_energy_spent_J": energy,
            }
        )
    path.parent.mkdir(parents=True, exist_ok=True)
    df = pd.DataFrame(rows)
    df.to_csv(path, index=False)
    return df


def load_atlas(path: Path) -> pd.DataFrame:
    if not path.exists():
        print(f"[warn] atlas raw missing at {path}; synthesizing demo CSV from OFAT means")
        return synthesize_demo_csv(path)
    return pd.read_csv(path)


def load_sensors_fallback(path: Path) -> Optional[pd.DataFrame]:
    if not path.exists():
        return None
    raw = pd.read_csv(path)
    if raw.empty:
        return None
    records = []
    for _, row in raw.iterrows():
        feats = parse_sensors_tag(str(row.get("tag", "")))
        feats["pdr"] = _as_float(row.get("pdr"), np.nan)
        feats["rc"] = _as_float(row.get("rc"), 0.0)
        feats["mean_energy_spent_J"] = _as_float(row.get("mean_energy_spent_J"), np.nan)
        fc = row.get("failure_class", "")
        if pd.isna(fc) or str(fc).strip() == "":
            pdr = feats["pdr"]
            feats["failure_class"] = "ok" if (not np.isnan(pdr) and pdr >= 1.0 - 1e-9) else "undelivered"
        else:
            feats["failure_class"] = str(fc)
        feats["source"] = "sensors_fallback"
        records.append(feats)
    return pd.DataFrame(records)


def atlas_row_to_features(row: pd.Series) -> Dict[str, float]:
    mode = _infer_mode_from_flags(row)
    feats = _mode_one_hot(mode)
    feats["rai"] = _as_float(row.get("rai"), 0.0)
    feats["packet_size"] = _as_float(
        row.get("packetSizeAppA", row.get("packet_size_B", row.get("packet_size"))), 49.0
    )
    feats["packets_per_session"] = _as_float(
        row.get("packetsPerSession", row.get("packets_per_session")), 1.0
    )
    feats["ce_level"] = _as_float(row.get("ceLevel", row.get("ce_level")), 0.0)
    em = row.get("errorModel", row.get("error_model", 0))
    feats["error_model"] = _as_float(em, 0.0)
    feats["data_bler"] = _as_float(row.get("dataBlerFloor", row.get("data_bler_floor", row.get("data_bler"))), 0.0)
    feats["ctrl_error"] = _as_float(row.get("ctrlErrorFloor", row.get("ctrl_error_floor")), 0.0)
    feats["dit_s"] = _parse_time_to_seconds(row.get("dataInactivityTimer", row.get("data_inactivity_timer", "10s")))
    feats["t3324_s"] = _parse_time_to_seconds(row.get("t3324", "3.5s"))
    feats["t3412_s"] = _parse_time_to_seconds(row.get("t3412", "5d"))
    ack = str(row.get("appAckMode", row.get("app_ack_mode", "none"))).strip().lower()
    feats["app_ack_echo"] = 1.0 if ack in ("echo", "1", "true", "ack") else 0.0
    feats["app_ack_delay_s"] = _parse_time_to_seconds(row.get("appAckDelay", row.get("app_ack_delay", 0)))
    feats["sgi_delay_s"] = _parse_time_to_seconds(row.get("sgiDelay", row.get("sgi_delay", "10ms")))
    feats["enable_cdrx"] = _as_float(row.get("enableCdrx", row.get("enable_cdrx")), 0.0)
    feats["force_resume_neighbor"] = _as_float(
        row.get("forceResumeNeighbor", row.get("force_resume_neighbor")), 0.0
    )
    feats["retrieve_resume_context"] = _as_float(
        row.get("retrieveResumeContext", row.get("retrieve_resume_context")), 0.0
    )
    feats["num_enb"] = _as_float(row.get("numEnb", row.get("num_enb")), 1.0)
    feats["cell_size_m"] = _as_float(row.get("cellSize", row.get("cell_size_m")), 500.0)
    feats["line_of_sight"] = _as_float(row.get("lineOfSight", row.get("line_of_sight")), 0.0)
    feats["enable_edrx"] = _as_float(row.get("enableEdrx", row.get("enable_edrx")), 1.0)
    feats["enable_psm"] = _as_float(row.get("enablePsm", row.get("enable_psm")), 1.0)
    return feats


def prepare_training_frame(
    atlas: pd.DataFrame, sensors: Optional[pd.DataFrame]
) -> Tuple[pd.DataFrame, List[str], Dict[str, Any]]:
    meta: Dict[str, Any] = {"n_atlas_raw": len(atlas), "n_sensors": 0, "sources": ["atlas"]}

    atlas = atlas.copy()
    atlas["mean_energy_spent_J"] = _coalesce_energy(atlas)
    atlas["rc"] = pd.to_numeric(atlas.get("rc", 0), errors="coerce").fillna(0)
    atlas = atlas[atlas["rc"] == 0].copy()
    atlas = atlas.dropna(subset=["mean_energy_spent_J"])

    feat_rows = []
    for _, row in atlas.iterrows():
        f = atlas_row_to_features(row)
        f["mean_energy_spent_J"] = float(row["mean_energy_spent_J"])
        f["pdr"] = _as_float(row.get("pdr"), np.nan)
        fc = row.get("failure_class", "ok")
        if pd.isna(fc) or str(fc).strip() == "":
            pdr = f["pdr"]
            f["failure_class"] = "ok" if (not np.isnan(pdr) and pdr >= 1.0 - 1e-9) else "undelivered"
        else:
            f["failure_class"] = str(fc)
        f["source"] = "atlas"
        feat_rows.append(f)

    df = pd.DataFrame(feat_rows)
    if sensors is not None and not sensors.empty:
        sensors = sensors.copy()
        sensors = sensors[pd.to_numeric(sensors["rc"], errors="coerce").fillna(0) == 0]
        sensors = sensors.dropna(subset=["mean_energy_spent_J"])
        meta["n_sensors"] = int(len(sensors))
        meta["sources"].append("sensors_fallback")
        df = pd.concat([df, sensors], ignore_index=True, sort=False)

    if df.empty:
        raise RuntimeError("No training rows after filtering rc==0 and non-null energy")

    # Keep features that exist; coerce numeric; fill missing with medians / 0.
    feature_cols = [c for c in FEATURE_CANDIDATES if c in df.columns]
    for c in feature_cols:
        df[c] = pd.to_numeric(df[c], errors="coerce")
    for c in feature_cols:
        if df[c].isna().all():
            df[c] = 0.0
        else:
            df[c] = df[c].fillna(df[c].median())

    # Fail = the report was not fully delivered. Neighbour-cell classes
    # (neighbour_setup / neighbour_retrieve) only record which path a delivered
    # resume took, so they count as fail only when PDR < 1.
    fc = df["failure_class"].astype(str).str.lower()
    informational = fc.str.startswith("neighbour_") | (fc == "ok")
    df["fail"] = (
        (pd.to_numeric(df["pdr"], errors="coerce").fillna(0) < 1.0 - 1e-9) | ~informational
    ).astype(int)

    meta["n_train_rows"] = int(len(df))
    meta["n_fail"] = int(df["fail"].sum())
    meta["feature_cols"] = feature_cols
    return df, feature_cols, meta


def _pick_regressor(n: int):
    if n >= 40:
        return HistGradientBoostingRegressor(max_depth=6, learning_rate=0.08, max_iter=200, random_state=42)
    return RandomForestRegressor(n_estimators=min(200, max(20, n * 5)), max_depth=6, random_state=42)


def _pick_classifier(n: int):
    if n >= 40:
        return HistGradientBoostingClassifier(max_depth=5, learning_rate=0.08, max_iter=200, random_state=42)
    return RandomForestClassifier(n_estimators=min(200, max(20, n * 5)), max_depth=5, random_state=42)


def train_models(
    df: pd.DataFrame, feature_cols: List[str]
) -> Tuple[Any, Any, Dict[str, Any]]:
    X = df[feature_cols].to_numpy(dtype=float)
    y_energy = np.log1p(df["mean_energy_spent_J"].to_numpy(dtype=float))
    y_fail = df["fail"].to_numpy(dtype=int)

    metrics: Dict[str, Any] = {}
    n = len(df)
    # Hold-out only when enough rows; else fit on all and report in-sample (weak-model note).
    if n >= 20 and y_fail.sum() not in (0, n):
        Xtr, Xte, ye_tr, ye_te, yf_tr, yf_te = train_test_split(
            X, y_energy, y_fail, test_size=0.25, random_state=42, stratify=y_fail
        )
    elif n >= 20:
        idx = np.arange(n)
        tr_idx, te_idx = train_test_split(idx, test_size=0.25, random_state=42)
        Xtr, Xte = X[tr_idx], X[te_idx]
        ye_tr, ye_te = y_energy[tr_idx], y_energy[te_idx]
        yf_tr, yf_te = y_fail[tr_idx], y_fail[te_idx]
    else:
        Xtr = Xte = X
        ye_tr = ye_te = y_energy
        yf_tr = yf_te = y_fail
        metrics["eval"] = "in_sample_small_n"

    reg = _pick_regressor(n)
    clf = _pick_classifier(n)
    with warnings.catch_warnings():
        warnings.simplefilter("ignore")
        reg.fit(Xtr, ye_tr)
        # Classifier needs both classes; if only one class, fit a constant stub.
        if len(np.unique(yf_tr)) < 2:
            from sklearn.dummy import DummyClassifier

            clf = DummyClassifier(strategy="most_frequent")
            clf.fit(Xtr, yf_tr)
            metrics["classifier_note"] = "single_class_dummy"
        else:
            clf.fit(Xtr, yf_tr)

    pred_log = reg.predict(Xte)
    pred_e = np.maximum(0.0, np.expm1(pred_log))
    true_e = np.maximum(0.0, np.expm1(ye_te))
    metrics["energy_mae_J"] = float(mean_absolute_error(true_e, pred_e))
    metrics["energy_r2"] = float(r2_score(true_e, pred_e)) if len(true_e) > 1 else float("nan")

    pred_f = clf.predict(Xte)
    metrics["fail_accuracy"] = float(accuracy_score(yf_te, pred_f))
    if hasattr(clf, "predict_proba") and len(np.unique(yf_te)) > 1:
        try:
            proba = clf.predict_proba(Xte)[:, 1]
            metrics["fail_roc_auc"] = float(roc_auc_score(yf_te, proba))
        except Exception:
            metrics["fail_roc_auc"] = None
    else:
        metrics["fail_roc_auc"] = None

    # Refit on all data for deployment artifacts.
    reg_full = _pick_regressor(n)
    clf_full = _pick_classifier(n)
    with warnings.catch_warnings():
        warnings.simplefilter("ignore")
        reg_full.fit(X, y_energy)
        if len(np.unique(y_fail)) < 2:
            from sklearn.dummy import DummyClassifier

            clf_full = DummyClassifier(strategy="most_frequent")
            clf_full.fit(X, y_fail)
        else:
            clf_full.fit(X, y_fail)

    return reg_full, clf_full, metrics


def build_catalog(
    context: Dict[str, Any],
    modes: Optional[List[str]] = None,
) -> List[Dict[str, Any]]:
    """Enumerate controllable configs for a fixed traffic/radio context."""
    modes = modes or MODE_ORDER
    rais = [0, 1]
    dits = [2.0, 5.0, 10.0, 20.0, 30.0]
    ack_modes = [0, 1]  # none / echo
    t3324s = [3.5, 30.0]
    # Respect context locks when provided.
    if "rai" in context and context.get("lock_rai"):
        rais = [int(context["rai"])]
    if "dit_s" in context and context.get("lock_dit"):
        dits = [float(context["dit_s"])]
    if "app_ack_echo" in context and context.get("lock_ack"):
        ack_modes = [int(context["app_ack_echo"])]

    packet_size = float(context.get("packet_size", 49))
    pps = float(context.get("packets_per_session", 1))
    catalog = []
    for mode in modes:
        for rai in rais:
            for dit in dits:
                for ack in ack_modes:
                    for t3324 in t3324s:
                        row = {
                            "mode": mode,
                            "rai": int(rai),
                            "dit_s": float(dit),
                            "app_ack_echo": int(ack),
                            "t3324_s": float(t3324),
                            "packet_size": packet_size,
                            "packets_per_session": pps,
                            "ce_level": float(context.get("ce_level", 0)),
                            "error_model": float(context.get("error_model", 0)),
                            "data_bler": float(context.get("data_bler", 0)),
                            "ctrl_error": float(context.get("ctrl_error", 0)),
                            "t3412_s": float(context.get("t3412_s", 5 * 86400)),
                            "app_ack_delay_s": float(context.get("app_ack_delay_s", 0)),
                            "sgi_delay_s": float(context.get("sgi_delay_s", 0.01)),
                            "enable_cdrx": float(context.get("enable_cdrx", 0)),
                            "force_resume_neighbor": float(context.get("force_resume_neighbor", 0)),
                            "retrieve_resume_context": float(context.get("retrieve_resume_context", 0)),
                            "num_enb": float(context.get("num_enb", 1)),
                            "cell_size_m": float(context.get("cell_size_m", 500)),
                            "line_of_sight": float(context.get("line_of_sight", 0)),
                            "enable_edrx": float(context.get("enable_edrx", 1)),
                            "enable_psm": float(context.get("enable_psm", 1)),
                        }
                        row.update(_mode_one_hot(mode))
                        catalog.append(row)
    return catalog


def _vectorize(rows: List[Dict[str, Any]], feature_cols: List[str]) -> np.ndarray:
    X = np.zeros((len(rows), len(feature_cols)), dtype=float)
    for i, row in enumerate(rows):
        for j, c in enumerate(feature_cols):
            X[i, j] = float(row.get(c, 0.0))
    return X


def recommend(
    context: Dict[str, Any],
    min_pdr: float,
    energy_model: Any,
    fail_model: Any,
    feature_cols: List[str],
    top_k: int = 5,
) -> Dict[str, Any]:
    """Return best catalog config under predicted PDR / fail-probability constraint."""
    catalog = build_catalog(context)
    X = _vectorize(catalog, feature_cols)
    pred_energy = np.maximum(0.0, np.expm1(energy_model.predict(X)))
    if hasattr(fail_model, "predict_proba"):
        proba = fail_model.predict_proba(X)
        # Column 1 is P(fail=1) when both classes were seen in training.
        fail_prob = proba[:, 1] if proba.shape[1] > 1 else np.zeros(len(catalog))
    else:
        fail_prob = fail_model.predict(X).astype(float)

    # Map min_pdr → max allowed fail probability (conservative).
    max_fail = max(0.0, min(1.0, 1.0 - float(min_pdr)))
    warnings_base: List[str] = []
    pkt = float(context.get("packet_size", 49))
    if pkt > 125:
        warnings_base.append(
            f"payload {pkt:.0f} B is near/above typical EDT/PUR fit (~1000 bit heuristic); "
            "PUR/EDT may fall back or fail mid-size delivery"
        )
    if float(context.get("force_resume_neighbor", 0)) >= 0.5:
        warnings_base.append(
            "neighbour resume risk set: PUR context may be missing without retrieveResumeContext"
        )

    scored = []
    for i, cfg in enumerate(catalog):
        ok = fail_prob[i] <= max_fail + 1e-9
        warns = list(warnings_base)
        if cfg["mode"] == "pur" and pkt > 120:
            warns.append("near PUR size limit — prefer EDT/CIoT if PDR drops")
        if cfg["mode"] == "edt" and pkt > 125:
            warns.append("near EDT size limit — expect possible fallback to CIoT/legacy")
        if cfg["mode"] == "pur" and float(context.get("force_resume_neighbor", 0)) >= 0.5:
            if float(context.get("retrieve_resume_context", 0)) < 0.5:
                warns.append("PUR + neighbour without context retrieve is high risk")
        scored.append(
            {
                "mode": cfg["mode"],
                "rai": cfg["rai"],
                "dit_s": cfg["dit_s"],
                "app_ack_mode": "echo" if cfg["app_ack_echo"] else "none",
                "t3324_s": cfg["t3324_s"],
                "predicted_energy_J": float(pred_energy[i]),
                "fail_prob": float(fail_prob[i]),
                "predicted_pdr": float(max(0.0, 1.0 - fail_prob[i])),
                "feasible": bool(ok),
                "warnings": warns,
            }
        )

    feasible = [s for s in scored if s["feasible"]]
    pool = feasible if feasible else scored
    pool.sort(key=lambda s: (s["predicted_energy_J"], s["fail_prob"]))
    best = pool[0]
    if not feasible:
        best = dict(best)
        best["warnings"] = list(best.get("warnings", [])) + [
            f"no catalog entry met min_pdr={min_pdr}; returning lowest-energy unconstrained pick"
        ]
    return {
        "recommendation": best,
        "alternatives": pool[1:top_k],
        "n_catalog": len(catalog),
        "n_feasible": len(feasible),
        "min_pdr": float(min_pdr),
    }


def save_artifacts(
    energy_model: Any,
    fail_model: Any,
    feature_cols: List[str],
    metrics: Dict[str, Any],
    meta: Dict[str, Any],
    out_dir: Path,
) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)
    joblib.dump(energy_model, out_dir / "energy_regressor.joblib")
    joblib.dump(fail_model, out_dir / "fail_classifier.joblib")
    with open(out_dir / "feature_cols.json", "w") as f:
        json.dump(feature_cols, f, indent=2)
    payload = {"metrics": metrics, "meta": meta}
    with open(out_dir / "metrics.json", "w") as f:
        json.dump(payload, f, indent=2)

    note_path = out_dir / "DATA_NOTE.txt"
    n = meta.get("n_train_rows", 0)
    lines = [
        f"Training rows after filter: {n}",
        f"Atlas raw rows (pre-filter): {meta.get('n_atlas_raw')}",
        f"Sensors fallback rows used: {meta.get('n_sensors')}",
        f"Sources: {', '.join(meta.get('sources', []))}",
    ]
    if n < 100:
        lines.append(
            "NOTE: fewer than 100 training rows — models are weak / exploratory. "
            "Re-run train_recommender.py after the OFAT/LHS campaigns finish."
        )
    note_path.write_text("\n".join(lines) + "\n")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--atlas", type=Path, default=ATLAS_RAW)
    ap.add_argument("--sensors", type=Path, default=SENSORS_FALLBACK)
    ap.add_argument("--no-sensors", action="store_true", help="Do not augment with sensors_fallback_raw.csv")
    ap.add_argument("--artifacts", type=Path, default=ARTIFACTS)
    ap.add_argument("--min-pdr-demo", type=float, default=0.95, help="Demo recommend constraint")
    args = ap.parse_args()

    atlas = load_atlas(args.atlas)
    sensors = None if args.no_sensors else load_sensors_fallback(args.sensors)
    df, feature_cols, meta = prepare_training_frame(atlas, sensors)
    print(f"Training rows: {len(df)} (atlas usable + sensors={meta['n_sensors']})")
    print(f"Features ({len(feature_cols)}): {feature_cols}")
    print(f"Fail rate: {df['fail'].mean():.3f}")

    energy_model, fail_model, metrics = train_models(df, feature_cols)
    print(f"Energy MAE (J): {metrics['energy_mae_J']:.6g}")
    print(f"Energy R2:      {metrics['energy_r2']:.4f}" if metrics["energy_r2"] == metrics["energy_r2"] else "Energy R2:      n/a")
    print(f"Fail accuracy:  {metrics['fail_accuracy']:.4f}")
    if metrics.get("fail_roc_auc") is not None:
        print(f"Fail ROC-AUC:   {metrics['fail_roc_auc']:.4f}")
    if len(df) < 100:
        print(
            "[note] <100 training rows — weak model saved; retrain after campaigns. "
            f"See {args.artifacts / 'DATA_NOTE.txt'}"
        )

    save_artifacts(energy_model, fail_model, feature_cols, metrics, meta, args.artifacts)

    demo_ctx = {
        "packet_size": 49,
        "packets_per_session": 1,
        "ce_level": 0,
        "error_model": 0,
        "data_bler": 0,
        "force_resume_neighbor": 0,
        "retrieve_resume_context": 0,
    }
    rec = recommend(demo_ctx, args.min_pdr_demo, energy_model, fail_model, feature_cols)
    print("Demo recommendation:", json.dumps(rec["recommendation"], indent=2))
    print(f"Artifacts → {args.artifacts}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
