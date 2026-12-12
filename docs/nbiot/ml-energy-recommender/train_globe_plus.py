#!/usr/bin/env python3
"""GLOBE+ multi-model bake-off for NB-IoT energy + fail-risk.

Compares classical ML and a small MLP (Apple MPS GPU when available),
selects winners by hold-out MAE / ROC-AUC, refits on all data, and writes
artifacts for the web recommender.

Usage:
  cd docs/nbiot/ml-energy-recommender
  .venv/bin/python train_globe_plus.py --n-jobs 8
"""

from __future__ import annotations

import argparse
import json
import os
import time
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
from sklearn.linear_model import LogisticRegression, Ridge
from sklearn.metrics import (
    accuracy_score,
    f1_score,
    mean_absolute_error,
    r2_score,
    roc_auc_score,
)
from sklearn.model_selection import train_test_split
from sklearn.neural_network import MLPClassifier, MLPRegressor
from sklearn.pipeline import Pipeline
from sklearn.preprocessing import StandardScaler

HERE = Path(__file__).resolve().parent
ARTIFACTS = HERE / "artifacts"

# Reuse data prep from the existing trainer.
from train_recommender import (  # noqa: E402
    ATLAS_RAW,
    SENSORS_FALLBACK,
    prepare_training_frame,
    recommend,
    load_atlas,
    load_sensors_fallback,
)

warnings.filterwarnings("ignore", category=UserWarning)
warnings.filterwarnings("ignore", category=FutureWarning)

def _thread_budget() -> int:
    return max(1, int(os.environ.get("GLOBE_N_JOBS", "0")) or ((os.cpu_count() or 2) // 2))



def _device_info() -> Dict[str, Any]:
    info: Dict[str, Any] = {"cpus": os.cpu_count() or 1, "mps": False, "cuda": False}
    try:
        import torch

        info["torch"] = torch.__version__
        info["mps"] = bool(torch.backends.mps.is_available())
        info["cuda"] = bool(torch.cuda.is_available())
    except Exception:
        info["torch"] = None
    return info


def _make_xgb_reg():
    import xgboost as xgb

    # CUDA gpu_hist is unavailable on Apple Silicon; hist on all CPU cores is fast.
    return xgb.XGBRegressor(
        n_estimators=300,
        max_depth=6,
        learning_rate=0.08,
        subsample=0.9,
        colsample_bytree=0.9,
        tree_method="hist",
        n_jobs=_thread_budget(),
        random_state=42,
        objective="reg:squarederror",
    )


def _make_xgb_clf():
    import xgboost as xgb

    return xgb.XGBClassifier(
        n_estimators=300,
        max_depth=5,
        learning_rate=0.08,
        subsample=0.9,
        colsample_bytree=0.9,
        tree_method="hist",
        n_jobs=_thread_budget(),
        random_state=42,
        eval_metric="logloss",
        use_label_encoder=False,
    )


def _make_lgb_reg():
    import lightgbm as lgb

    return lgb.LGBMRegressor(
        n_estimators=400,
        max_depth=-1,
        num_leaves=63,
        learning_rate=0.08,
        subsample=0.9,
        colsample_bytree=0.9,
        n_jobs=_thread_budget(),
        random_state=42,
        verbose=-1,
    )


def _make_lgb_clf():
    import lightgbm as lgb

    return lgb.LGBMClassifier(
        n_estimators=400,
        max_depth=-1,
        num_leaves=63,
        learning_rate=0.08,
        subsample=0.9,
        colsample_bytree=0.9,
        n_jobs=_thread_budget(),
        random_state=42,
        verbose=-1,
    )


class TorchMLPRegressor:
    """Small MLP regressor; uses Apple MPS when available."""

    def __init__(self, hidden=(128, 64), epochs=40, batch=4096, lr=1e-3, seed=42):
        self.hidden = hidden
        self.epochs = epochs
        self.batch = batch
        self.lr = lr
        self.seed = seed
        self.model_ = None
        self.device_ = "cpu"
        self.x_mean_ = None
        self.x_std_ = None
        self.y_mean_ = None
        self.y_std_ = None

    def _build(self, n_in: int):
        import torch
        import torch.nn as nn

        layers: List[nn.Module] = []
        d = n_in
        for h in self.hidden:
            layers += [nn.Linear(d, h), nn.ReLU(), nn.Dropout(0.05)]
            d = h
        layers.append(nn.Linear(d, 1))
        return nn.Sequential(*layers)

    def fit(self, X, y):
        import torch
        from torch.utils.data import DataLoader, TensorDataset

        torch.manual_seed(self.seed)
        self.device_ = "mps" if torch.backends.mps.is_available() else "cpu"
        X = np.asarray(X, dtype=np.float32)
        y = np.asarray(y, dtype=np.float32).reshape(-1, 1)
        self.x_mean_ = X.mean(0)
        self.x_std_ = X.std(0) + 1e-6
        self.y_mean_ = y.mean()
        self.y_std_ = y.std() + 1e-6
        Xs = (X - self.x_mean_) / self.x_std_
        ys = (y - self.y_mean_) / self.y_std_
        self.model_ = self._build(Xs.shape[1]).to(self.device_)
        opt = torch.optim.Adam(self.model_.parameters(), lr=self.lr)
        loss_fn = torch.nn.MSELoss()
        ds = TensorDataset(
            torch.from_numpy(Xs),
            torch.from_numpy(ys),
        )
        loader = DataLoader(ds, batch_size=self.batch, shuffle=True)
        self.model_.train()
        for _ in range(self.epochs):
            for xb, yb in loader:
                xb = xb.to(self.device_)
                yb = yb.to(self.device_)
                opt.zero_grad()
                pred = self.model_(xb)
                loss = loss_fn(pred, yb)
                loss.backward()
                opt.step()
        return self

    def predict(self, X):
        import torch

        X = np.asarray(X, dtype=np.float32)
        Xs = (X - self.x_mean_) / self.x_std_
        self.model_.eval()
        with torch.no_grad():
            t = torch.from_numpy(Xs).to(self.device_)
            out = self.model_(t).cpu().numpy().reshape(-1)
        return out * self.y_std_ + self.y_mean_


class TorchMLPClassifier:
    """Binary MLP classifier on MPS/CPU; exposes predict_proba."""

    def __init__(self, hidden=(128, 64), epochs=40, batch=4096, lr=1e-3, seed=42):
        self.hidden = hidden
        self.epochs = epochs
        self.batch = batch
        self.lr = lr
        self.seed = seed
        self.model_ = None
        self.device_ = "cpu"
        self.x_mean_ = None
        self.x_std_ = None
        self.classes_ = np.array([0, 1])

    def _build(self, n_in: int):
        import torch.nn as nn

        layers: List[nn.Module] = []
        d = n_in
        for h in self.hidden:
            layers += [nn.Linear(d, h), nn.ReLU(), nn.Dropout(0.05)]
            d = h
        layers.append(nn.Linear(d, 1))
        return nn.Sequential(*layers)

    def fit(self, X, y):
        import torch
        from torch.utils.data import DataLoader, TensorDataset

        torch.manual_seed(self.seed)
        self.device_ = "mps" if torch.backends.mps.is_available() else "cpu"
        X = np.asarray(X, dtype=np.float32)
        y = np.asarray(y, dtype=np.float32).reshape(-1, 1)
        self.x_mean_ = X.mean(0)
        self.x_std_ = X.std(0) + 1e-6
        Xs = (X - self.x_mean_) / self.x_std_
        self.model_ = self._build(Xs.shape[1]).to(self.device_)
        opt = torch.optim.Adam(self.model_.parameters(), lr=self.lr)
        loss_fn = torch.nn.BCEWithLogitsLoss()
        ds = TensorDataset(torch.from_numpy(Xs), torch.from_numpy(y))
        loader = DataLoader(ds, batch_size=self.batch, shuffle=True)
        self.model_.train()
        for _ in range(self.epochs):
            for xb, yb in loader:
                xb = xb.to(self.device_)
                yb = yb.to(self.device_)
                opt.zero_grad()
                logits = self.model_(xb)
                loss = loss_fn(logits, yb)
                loss.backward()
                opt.step()
        return self

    def predict_proba(self, X):
        import torch

        X = np.asarray(X, dtype=np.float32)
        Xs = (X - self.x_mean_) / self.x_std_
        self.model_.eval()
        with torch.no_grad():
            t = torch.from_numpy(Xs).to(self.device_)
            logits = self.model_(t).cpu().numpy().reshape(-1)
        p1 = 1.0 / (1.0 + np.exp(-logits))
        return np.column_stack([1.0 - p1, p1])

    def predict(self, X):
        return (self.predict_proba(X)[:, 1] >= 0.5).astype(int)


def regressor_candidates() -> Dict[str, Any]:
    cpus = _thread_budget()
    out: Dict[str, Any] = {
        "ridge": Pipeline(
            [
                ("scaler", StandardScaler()),
                ("model", Ridge(alpha=1.0)),
            ]
        ),
        "random_forest": RandomForestRegressor(
            n_estimators=200,
            max_depth=12,
            n_jobs=max(1, cpus // 2),
            random_state=42,
        ),
        "hist_gradient_boosting": HistGradientBoostingRegressor(
            max_depth=8,
            learning_rate=0.08,
            max_iter=300,
            random_state=42,
        ),
        "mlp_sklearn": Pipeline(
            [
                ("scaler", StandardScaler()),
                (
                    "model",
                    MLPRegressor(
                        hidden_layer_sizes=(128, 64),
                        max_iter=80,
                        random_state=42,
                        early_stopping=True,
                    ),
                ),
            ]
        ),
    }
    try:
        out["xgboost"] = _make_xgb_reg()
    except Exception as e:
        print("skip xgboost reg:", e)
    try:
        out["lightgbm"] = _make_lgb_reg()
    except Exception as e:
        print("skip lightgbm reg:", e)
    try:
        import torch  # noqa: F401

        out["mlp_torch_mps"] = TorchMLPRegressor(epochs=35, batch=8192)
    except Exception as e:
        print("skip torch mlp reg:", e)
    return out


def classifier_candidates() -> Dict[str, Any]:
    cpus = _thread_budget()
    out: Dict[str, Any] = {
        "logistic": Pipeline(
            [
                ("scaler", StandardScaler()),
                (
                    "model",
                    LogisticRegression(max_iter=500, n_jobs=max(1, cpus // 2), random_state=42),
                ),
            ]
        ),
        "random_forest": RandomForestClassifier(
            n_estimators=200,
            max_depth=12,
            n_jobs=max(1, cpus // 2),
            random_state=42,
            class_weight="balanced_subsample",
        ),
        "hist_gradient_boosting": HistGradientBoostingClassifier(
            max_depth=8,
            learning_rate=0.08,
            max_iter=300,
            random_state=42,
            class_weight="balanced",
        ),
        "mlp_sklearn": Pipeline(
            [
                ("scaler", StandardScaler()),
                (
                    "model",
                    MLPClassifier(
                        hidden_layer_sizes=(128, 64),
                        max_iter=80,
                        random_state=42,
                        early_stopping=True,
                    ),
                ),
            ]
        ),
    }
    try:
        out["xgboost"] = _make_xgb_clf()
    except Exception as e:
        print("skip xgboost clf:", e)
    try:
        out["lightgbm"] = _make_lgb_clf()
    except Exception as e:
        print("skip lightgbm clf:", e)
    try:
        import torch  # noqa: F401

        out["mlp_torch_mps"] = TorchMLPClassifier(epochs=35, batch=8192)
    except Exception as e:
        print("skip torch mlp clf:", e)
    return out


def _eval_regressor(name: str, model: Any, Xtr, Xte, ytr, yte) -> Dict[str, Any]:
    t0 = time.time()
    model.fit(Xtr, ytr)
    train_s = time.time() - t0
    t1 = time.time()
    pred_log = model.predict(Xte)
    infer_s = time.time() - t1
    pred = np.maximum(0.0, np.expm1(pred_log))
    true = np.maximum(0.0, np.expm1(yte))
    return {
        "name": name,
        "task": "energy_regression",
        "mae_J": float(mean_absolute_error(true, pred)),
        "r2": float(r2_score(true, pred)),
        "train_s": float(train_s),
        "infer_s": float(infer_s),
        "model": model,
    }


def _eval_classifier(name: str, model: Any, Xtr, Xte, ytr, yte) -> Dict[str, Any]:
    t0 = time.time()
    model.fit(Xtr, ytr)
    train_s = time.time() - t0
    t1 = time.time()
    pred = model.predict(Xte)
    infer_s = time.time() - t1
    row: Dict[str, Any] = {
        "name": name,
        "task": "fail_classification",
        "accuracy": float(accuracy_score(yte, pred)),
        "f1": float(f1_score(yte, pred, zero_division=0)),
        "train_s": float(train_s),
        "infer_s": float(infer_s),
        "model": model,
        "roc_auc": None,
    }
    if hasattr(model, "predict_proba") and len(np.unique(yte)) > 1:
        try:
            proba = model.predict_proba(Xte)[:, 1]
            row["roc_auc"] = float(roc_auc_score(yte, proba))
        except Exception:
            row["roc_auc"] = None
    return row


def run_bakeoff(
    X: np.ndarray,
    y_energy_log: np.ndarray,
    y_fail: np.ndarray,
    n_jobs: int = 4,
) -> Tuple[pd.DataFrame, pd.DataFrame, Any, Any, Dict[str, Any]]:
    Xtr, Xte, ye_tr, ye_te, yf_tr, yf_te = train_test_split(
        X, y_energy_log, y_fail, test_size=0.25, random_state=42, stratify=y_fail
    )

    # Parallel CPU models; torch MPS models run separately to avoid MPS thread issues.
    reg_cands = regressor_candidates()
    clf_cands = classifier_candidates()

    cpu_regs = {k: v for k, v in reg_cands.items() if not k.startswith("mlp_torch")}
    mps_regs = {k: v for k, v in reg_cands.items() if k.startswith("mlp_torch")}
    cpu_clfs = {k: v for k, v in clf_cands.items() if not k.startswith("mlp_torch")}
    mps_clfs = {k: v for k, v in clf_cands.items() if k.startswith("mlp_torch")}

    print(f"GLOBE+ bake-off: {len(reg_cands)} regressors, {len(clf_cands)} classifiers; n_jobs={n_jobs}")
    print("device:", _device_info(), flush=True)

    # Sequential CPU fits: nested joblib threads + OpenMP (XGB/LGB) deadlocks on macOS.
    # Each model still uses its own n_jobs / OMP threads.
    reg_rows = []
    for n, m in list(cpu_regs.items()) + list(mps_regs.items()):
        kind = "MPS" if n.startswith("mlp_torch") else "CPU"
        print(f"  {kind} regressor {n} ...", flush=True)
        reg_rows.append(_eval_regressor(n, m, Xtr, Xte, ye_tr, ye_te))

    clf_rows = []
    for n, m in list(cpu_clfs.items()) + list(mps_clfs.items()):
        kind = "MPS" if n.startswith("mlp_torch") else "CPU"
        print(f"  {kind} classifier {n} ...", flush=True)
        clf_rows.append(_eval_classifier(n, m, Xtr, Xte, yf_tr, yf_te))

    # Drop model objects for CSV; keep winners.
    reg_df = pd.DataFrame([{k: v for k, v in r.items() if k != "model"} for r in reg_rows])
    clf_df = pd.DataFrame([{k: v for k, v in r.items() if k != "model"} for r in clf_rows])
    reg_df = reg_df.sort_values(["mae_J", "train_s"]).reset_index(drop=True)
    clf_df = clf_df.sort_values(
        ["roc_auc", "f1", "accuracy"], ascending=[False, False, False], na_position="last"
    ).reset_index(drop=True)

    best_reg_name = reg_df.iloc[0]["name"]
    best_clf_name = clf_df.iloc[0]["name"]
    best_reg = next(r["model"] for r in reg_rows if r["name"] == best_reg_name)
    best_clf = next(r["model"] for r in clf_rows if r["name"] == best_clf_name)

    print("\n=== Energy regressors (hold-out) ===")
    print(reg_df.to_string(index=False))
    print("\n=== Fail classifiers (hold-out) ===")
    print(clf_df.to_string(index=False))
    print(f"\nWinners: energy={best_reg_name}, fail={best_clf_name}")

    # Refit winners on full data for deployment.
    print("Refitting winners on full dataset ...")
    t0 = time.time()
    # Fresh instances for full fit
    fresh_reg = regressor_candidates()[best_reg_name]
    fresh_clf = classifier_candidates()[best_clf_name]
    fresh_reg.fit(X, y_energy_log)
    fresh_clf.fit(X, y_fail)
    print(f"Full refit done in {time.time() - t0:.1f}s")

    meta = {
        "framework": "GLOBE+",
        "best_energy_model": best_reg_name,
        "best_fail_model": best_clf_name,
        "device": _device_info(),
        "holdout": {"energy": reg_df.iloc[0].to_dict(), "fail": clf_df.iloc[0].to_dict()},
    }
    return reg_df, clf_df, fresh_reg, fresh_clf, meta


def main() -> None:
    ap = argparse.ArgumentParser(description="GLOBE+ multi-model bake-off")
    ap.add_argument("--n-jobs", type=int, default=max(1, (os.cpu_count() or 4) // 2))
    ap.add_argument("--artifacts", type=Path, default=ARTIFACTS)
    ap.add_argument("--min-pdr-demo", type=float, default=0.95)
    args = ap.parse_args()
    # Per-model thread budget (avoid outer joblib Parallel + OpenMP nesting).
    os.environ["GLOBE_N_JOBS"] = str(max(1, args.n_jobs))
    os.environ.setdefault("OMP_NUM_THREADS", str(max(1, args.n_jobs)))

    print("=== GLOBE+ training bake-off ===", flush=True)
    atlas = load_atlas(ATLAS_RAW)
    sensors = load_sensors_fallback(SENSORS_FALLBACK)
    df, feature_cols, load_meta = prepare_training_frame(atlas, sensors)
    print(f"Rows={len(df)} features={len(feature_cols)} sources={load_meta.get('sources')}")

    X = df[feature_cols].to_numpy(dtype=float)
    y_energy_log = np.log1p(df["mean_energy_spent_J"].to_numpy(dtype=float))
    y_fail = df["fail"].to_numpy(dtype=int)

    reg_df, clf_df, energy_model, fail_model, bake_meta = run_bakeoff(
        X, y_energy_log, y_fail, n_jobs=args.n_jobs
    )

    out = Path(args.artifacts)
    out.mkdir(parents=True, exist_ok=True)
    reg_df.to_csv(out / "bakeoff_regressors.csv", index=False)
    clf_df.to_csv(out / "bakeoff_classifiers.csv", index=False)
    joblib.dump(energy_model, out / "energy_regressor.joblib")
    joblib.dump(fail_model, out / "fail_classifier.joblib")
    with open(out / "feature_cols.json", "w") as f:
        json.dump(feature_cols, f, indent=2)

    metrics = {
        "framework": "GLOBE+",
        "energy_mae_J": float(reg_df.iloc[0]["mae_J"]),
        "energy_r2": float(reg_df.iloc[0]["r2"]),
        "fail_accuracy": float(clf_df.iloc[0]["accuracy"]),
        "fail_roc_auc": clf_df.iloc[0]["roc_auc"],
        "fail_f1": float(clf_df.iloc[0]["f1"]),
        "best_energy_model": bake_meta["best_energy_model"],
        "best_fail_model": bake_meta["best_fail_model"],
    }
    payload = {
        "metrics": metrics,
        "meta": {**load_meta, **bake_meta, "feature_cols": feature_cols, "n_train_rows": len(df)},
    }
    with open(out / "metrics.json", "w") as f:
        json.dump(payload, f, indent=2, default=str)
    with open(out / "bakeoff_summary.json", "w") as f:
        json.dump(
            {
                "regressors": reg_df.to_dict(orient="records"),
                "classifiers": clf_df.to_dict(orient="records"),
                "winners": {
                    "energy": bake_meta["best_energy_model"],
                    "fail": bake_meta["best_fail_model"],
                },
            },
            f,
            indent=2,
            default=str,
        )

    demo_ctx = {
        "packet_size": 49,
        "packets_per_session": 1,
        "ce_level": 0,
        "error_model": 0,
        "data_bler": 0.0,
        "ctrl_error": 0.0,
        "app_ack_echo": 0,
        "app_ack_delay_s": 0.0,
        "sgi_delay_s": 0.01,
        "enable_cdrx": 0,
        "force_resume_neighbor": 0,
        "retrieve_resume_context": 0,
        "num_enb": 1,
        "cell_size_m": 500,
        "line_of_sight": 0,
        "enable_edrx": 1,
        "enable_psm": 1,
        "t3324_s": 3.5,
        "t3412_s": 5 * 86400,
    }
    rec = recommend(demo_ctx, args.min_pdr_demo, energy_model, fail_model, feature_cols)
    print("\nDemo recommendation:", json.dumps(rec["recommendation"], indent=2))
    print(f"\nArtifacts written to {out}")


if __name__ == "__main__":
    main()
