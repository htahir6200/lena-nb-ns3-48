#!/usr/bin/env python3
"""GLOBE+ — merit-based models + Optuna hyperparameter tuning + pick best predictors.

Protocol (journal-style, like GLOBE Optuna MAE minimization):
  1. Choose models for tabular energy/fail prediction by *merit* (not speed).
  2. Split: train / validation / test (stratified on fail).
  3. For each model family, Optuna searches hyperparameters to minimize
     validation MAE (energy) or maximize validation ROC-AUC (fail).
  4. Refit best params on train+val; score on **held-out test** (never used in tuning).
  5. Deploy the test-winner(s) for the web recommender.

Usage:
  cd docs/nbiot/ml-energy-recommender
  .venv/bin/python train_globe_plus_tuned.py --trials 40 --n-jobs 8
"""

from __future__ import annotations

import argparse
import json
import os
import time
import warnings
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Tuple

import joblib
import numpy as np
import optuna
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
from sklearn.svm import LinearSVR, LinearSVC

HERE = Path(__file__).resolve().parent
ARTIFACTS = HERE / "artifacts"


def _ensure_libomp() -> None:
    """macOS: XGBoost/LightGBM need libomp; torch ships one under .venv."""
    torch_lib = HERE / ".venv" / "lib" / "python3.9" / "site-packages" / "torch" / "lib"
    if not torch_lib.is_dir():
        # Fall back to whatever python the script is using.
        import sys

        for p in sys.path:
            cand = Path(p) / "torch" / "lib"
            if cand.is_dir():
                torch_lib = cand
                break
    if torch_lib.is_dir():
        prev = os.environ.get("DYLD_LIBRARY_PATH", "")
        path = str(torch_lib)
        if path not in prev.split(":"):
            os.environ["DYLD_LIBRARY_PATH"] = f"{path}:{prev}" if prev else path


_ensure_libomp()

from train_recommender import (  # noqa: E402
    ATLAS_RAW,
    SENSORS_FALLBACK,
    load_atlas,
    load_sensors_fallback,
    prepare_training_frame,
    recommend,
)
from train_globe_plus import TorchMLPClassifier, TorchMLPRegressor, _device_info  # noqa: E402

warnings.filterwarnings("ignore")
optuna.logging.set_verbosity(optuna.logging.WARNING)

# Merit-based set: baselines + strong tabular learners + NN (+ linear SVM for GLOBE parity).
ENERGY_MODELS = [
    "ridge",
    "linear_svr",
    "random_forest",
    "hist_gradient_boosting",
    "xgboost",
    "lightgbm",
    "mlp_sklearn",
    "mlp_torch_mps",
]
FAIL_MODELS = [
    "logistic",
    "linear_svc",
    "random_forest",
    "hist_gradient_boosting",
    "xgboost",
    "lightgbm",
    "mlp_sklearn",
    "mlp_torch_mps",
]


def _safe_log_pred(y_log_pred: np.ndarray) -> np.ndarray:
    """Keep log1p predictions finite so a diverged trial scores badly instead of raising."""
    y = np.nan_to_num(np.asarray(y_log_pred, dtype=float), nan=0.0, posinf=20.0, neginf=0.0)
    return np.clip(y, 0.0, 20.0)


def _expm1_mae(y_log_true: np.ndarray, y_log_pred: np.ndarray) -> float:
    true = np.maximum(0.0, np.expm1(y_log_true))
    pred = np.maximum(0.0, np.expm1(_safe_log_pred(y_log_pred)))
    return float(mean_absolute_error(true, pred))


def _normalize_params(params: Dict[str, Any]) -> Dict[str, Any]:
    """Convert Optuna best_params into constructor-ready values."""
    out = dict(params)
    h = out.get("hidden")
    if isinstance(h, str):
        out["hidden"] = [int(x) for x in h.split("-")]
    return out


def _build_energy(name: str, params: Dict[str, Any], n_jobs: int) -> Any:
    if name == "ridge":
        return Pipeline(
            [("scaler", StandardScaler()), ("model", Ridge(alpha=params["alpha"]))]
        )
    if name == "linear_svr":
        return Pipeline(
            [
                ("scaler", StandardScaler()),
                (
                    "model",
                    LinearSVR(
                        C=params["C"],
                        epsilon=params["epsilon"],
                        max_iter=2000,
                        tol=1e-3,
                        dual=False,
                        loss="squared_epsilon_insensitive",
                        random_state=42,
                    ),
                ),
            ]
        )
    if name == "random_forest":
        return RandomForestRegressor(
            n_estimators=params["n_estimators"],
            max_depth=params["max_depth"],
            min_samples_leaf=params["min_samples_leaf"],
            max_features=params["max_features"],
            n_jobs=n_jobs,
            random_state=42,
        )
    if name == "hist_gradient_boosting":
        return HistGradientBoostingRegressor(
            max_depth=params["max_depth"],
            learning_rate=params["learning_rate"],
            max_iter=params["max_iter"],
            min_samples_leaf=params["min_samples_leaf"],
            l2_regularization=params["l2_regularization"],
            random_state=42,
        )
    if name == "xgboost":
        import xgboost as xgb

        return xgb.XGBRegressor(
            n_estimators=params["n_estimators"],
            max_depth=params["max_depth"],
            learning_rate=params["learning_rate"],
            subsample=params["subsample"],
            colsample_bytree=params["colsample_bytree"],
            min_child_weight=params["min_child_weight"],
            reg_lambda=params["reg_lambda"],
            tree_method="hist",
            n_jobs=n_jobs,
            random_state=42,
            objective="reg:squarederror",
        )
    if name == "lightgbm":
        import lightgbm as lgb

        return lgb.LGBMRegressor(
            n_estimators=params["n_estimators"],
            num_leaves=params["num_leaves"],
            learning_rate=params["learning_rate"],
            subsample=params["subsample"],
            colsample_bytree=params["colsample_bytree"],
            min_child_samples=params["min_child_samples"],
            reg_lambda=params["reg_lambda"],
            n_jobs=1 if name == "lightgbm" else n_jobs,  # macOS: avoid OpenMP segfaults
            random_state=42,
            verbose=-1,
        )
    if name == "mlp_sklearn":
        return Pipeline(
            [
                ("scaler", StandardScaler()),
                (
                    "model",
                    MLPRegressor(
                        hidden_layer_sizes=tuple(params["hidden"]),
                        alpha=params["alpha"],
                        learning_rate_init=params["lr"],
                        max_iter=params["max_iter"],
                        early_stopping=True,
                        random_state=42,
                    ),
                ),
            ]
        )
    if name == "mlp_torch_mps":
        return TorchMLPRegressor(
            hidden=tuple(params["hidden"]),
            epochs=params["epochs"],
            batch=params["batch"],
            lr=params["lr"],
            seed=42,
        )
    raise KeyError(name)


def _build_fail(name: str, params: Dict[str, Any], n_jobs: int) -> Any:
    if name == "logistic":
        return Pipeline(
            [
                ("scaler", StandardScaler()),
                (
                    "model",
                    LogisticRegression(
                        C=params["C"],
                        max_iter=800,
                        n_jobs=n_jobs,
                        random_state=42,
                    ),
                ),
            ]
        )
    if name == "linear_svc":
        # Calibrated via decision_function → sigmoid in eval helper
        return Pipeline(
            [
                ("scaler", StandardScaler()),
                (
                    "model",
                    LinearSVC(
                        C=params["C"],
                        max_iter=4000,
                        random_state=42,
                    ),
                ),
            ]
        )
    if name == "random_forest":
        return RandomForestClassifier(
            n_estimators=params["n_estimators"],
            max_depth=params["max_depth"],
            min_samples_leaf=params["min_samples_leaf"],
            max_features=params["max_features"],
            class_weight="balanced_subsample",
            n_jobs=n_jobs,
            random_state=42,
        )
    if name == "hist_gradient_boosting":
        return HistGradientBoostingClassifier(
            max_depth=params["max_depth"],
            learning_rate=params["learning_rate"],
            max_iter=params["max_iter"],
            min_samples_leaf=params["min_samples_leaf"],
            l2_regularization=params["l2_regularization"],
            class_weight="balanced",
            random_state=42,
        )
    if name == "xgboost":
        import xgboost as xgb

        return xgb.XGBClassifier(
            n_estimators=params["n_estimators"],
            max_depth=params["max_depth"],
            learning_rate=params["learning_rate"],
            subsample=params["subsample"],
            colsample_bytree=params["colsample_bytree"],
            min_child_weight=params["min_child_weight"],
            reg_lambda=params["reg_lambda"],
            tree_method="hist",
            n_jobs=n_jobs,
            random_state=42,
            eval_metric="logloss",
            use_label_encoder=False,
        )
    if name == "lightgbm":
        import lightgbm as lgb

        return lgb.LGBMClassifier(
            n_estimators=params["n_estimators"],
            num_leaves=params["num_leaves"],
            learning_rate=params["learning_rate"],
            subsample=params["subsample"],
            colsample_bytree=params["colsample_bytree"],
            min_child_samples=params["min_child_samples"],
            reg_lambda=params["reg_lambda"],
            class_weight="balanced",
            n_jobs=1 if name == "lightgbm" else n_jobs,
            random_state=42,
            verbose=-1,
        )
    if name == "mlp_sklearn":
        return Pipeline(
            [
                ("scaler", StandardScaler()),
                (
                    "model",
                    MLPClassifier(
                        hidden_layer_sizes=tuple(params["hidden"]),
                        alpha=params["alpha"],
                        learning_rate_init=params["lr"],
                        max_iter=params["max_iter"],
                        early_stopping=True,
                        random_state=42,
                    ),
                ),
            ]
        )
    if name == "mlp_torch_mps":
        return TorchMLPClassifier(
            hidden=tuple(params["hidden"]),
            epochs=params["epochs"],
            batch=params["batch"],
            lr=params["lr"],
            seed=42,
        )
    raise KeyError(name)


def _suggest_energy(trial: optuna.Trial, name: str) -> Dict[str, Any]:
    if name == "ridge":
        return {"alpha": trial.suggest_float("alpha", 1e-4, 1e2, log=True)}
    if name == "linear_svr":
        return {
            "C": trial.suggest_float("C", 1e-3, 10.0, log=True),
            "epsilon": trial.suggest_float("epsilon", 1e-3, 0.5, log=True),
        }
    if name == "random_forest":
        return {
            "n_estimators": trial.suggest_int("n_estimators", 100, 500),
            "max_depth": trial.suggest_int("max_depth", 6, 24),
            "min_samples_leaf": trial.suggest_int("min_samples_leaf", 1, 20),
            "max_features": trial.suggest_categorical("max_features", ["sqrt", "log2", 0.5, 0.8]),
        }
    if name == "hist_gradient_boosting":
        return {
            "max_depth": trial.suggest_int("max_depth", 3, 12),
            "learning_rate": trial.suggest_float("learning_rate", 0.01, 0.2, log=True),
            "max_iter": trial.suggest_int("max_iter", 100, 500),
            "min_samples_leaf": trial.suggest_int("min_samples_leaf", 5, 50),
            "l2_regularization": trial.suggest_float("l2_regularization", 1e-4, 10.0, log=True),
        }
    if name in ("xgboost",):
        return {
            "n_estimators": trial.suggest_int("n_estimators", 100, 600),
            "max_depth": trial.suggest_int("max_depth", 3, 12),
            "learning_rate": trial.suggest_float("learning_rate", 0.01, 0.2, log=True),
            "subsample": trial.suggest_float("subsample", 0.6, 1.0),
            "colsample_bytree": trial.suggest_float("colsample_bytree", 0.6, 1.0),
            "min_child_weight": trial.suggest_float("min_child_weight", 1.0, 20.0),
            "reg_lambda": trial.suggest_float("reg_lambda", 1e-3, 10.0, log=True),
        }
    if name == "lightgbm":
        return {
            "n_estimators": trial.suggest_int("n_estimators", 100, 600),
            "num_leaves": trial.suggest_int("num_leaves", 15, 127),
            "learning_rate": trial.suggest_float("learning_rate", 0.01, 0.2, log=True),
            "subsample": trial.suggest_float("subsample", 0.6, 1.0),
            "colsample_bytree": trial.suggest_float("colsample_bytree", 0.6, 1.0),
            "min_child_samples": trial.suggest_int("min_child_samples", 5, 50),
            "reg_lambda": trial.suggest_float("reg_lambda", 1e-3, 10.0, log=True),
        }
    if name == "mlp_sklearn":
        hkey = trial.suggest_categorical(
            "hidden", ["64-32", "128-64", "256-128", "128-64-32"]
        )
        return {
            "hidden": [int(x) for x in hkey.split("-")],
            "alpha": trial.suggest_float("alpha", 1e-5, 1e-1, log=True),
            "lr": trial.suggest_float("lr", 1e-4, 1e-2, log=True),
            "max_iter": trial.suggest_int("max_iter", 60, 150),
        }
    if name == "mlp_torch_mps":
        hkey = trial.suggest_categorical("hidden", ["64-32", "128-64", "256-128"])
        return {
            "hidden": [int(x) for x in hkey.split("-")],
            "epochs": trial.suggest_int("epochs", 20, 60),
            "batch": trial.suggest_categorical("batch", [2048, 4096, 8192]),
            "lr": trial.suggest_float("lr", 1e-4, 5e-3, log=True),
        }
    raise KeyError(name)


def _suggest_fail(trial: optuna.Trial, name: str) -> Dict[str, Any]:
    if name == "logistic":
        return {"C": trial.suggest_float("C", 1e-3, 10.0, log=True)}
    if name == "linear_svc":
        return {"C": trial.suggest_float("C", 1e-3, 10.0, log=True)}
    # Reuse energy spaces where structure matches
    if name in (
        "random_forest",
        "hist_gradient_boosting",
        "xgboost",
        "lightgbm",
        "mlp_sklearn",
        "mlp_torch_mps",
    ):
        return _suggest_energy(trial, name)
    raise KeyError(name)


def _fail_proba(model: Any, X: np.ndarray) -> np.ndarray:
    if hasattr(model, "predict_proba"):
        p = model.predict_proba(X)
        return p[:, 1] if p.shape[1] > 1 else p.ravel()
    if hasattr(model, "decision_function"):
        z = model.decision_function(X)
        return 1.0 / (1.0 + np.exp(-z))
    return model.predict(X).astype(float)


def tune_energy_model(
    name: str,
    Xtr: np.ndarray,
    ytr: np.ndarray,
    Xva: np.ndarray,
    yva: np.ndarray,
    trials: int,
    n_jobs: int,
) -> Tuple[Dict[str, Any], float]:
    def objective(trial: optuna.Trial) -> float:
        params = _suggest_energy(trial, name)
        model = _build_energy(name, params, n_jobs=max(1, n_jobs // 2))
        model.fit(Xtr, ytr)
        pred = model.predict(Xva)
        return _expm1_mae(yva, pred)

    study = optuna.create_study(direction="minimize", study_name=f"energy_{name}")
    study.optimize(objective, n_trials=trials, show_progress_bar=False)
    return _normalize_params(study.best_params), float(study.best_value)


def tune_fail_model(
    name: str,
    Xtr: np.ndarray,
    ytr: np.ndarray,
    Xva: np.ndarray,
    yva: np.ndarray,
    trials: int,
    n_jobs: int,
) -> Tuple[Dict[str, Any], float]:
    def objective(trial: optuna.Trial) -> float:
        params = _suggest_fail(trial, name)
        model = _build_fail(name, params, n_jobs=max(1, n_jobs // 2))
        model.fit(Xtr, ytr)
        proba = _fail_proba(model, Xva)
        if len(np.unique(yva)) < 2:
            return 0.5
        return float(roc_auc_score(yva, proba))

    study = optuna.create_study(direction="maximize", study_name=f"fail_{name}")
    study.optimize(objective, n_trials=trials, show_progress_bar=False)
    return _normalize_params(study.best_params), float(study.best_value)


def _ckpt_path(out: Path) -> Path:
    return out / "tuned_checkpoint.json"


def _load_ckpt(out: Path) -> Dict[str, Any]:
    p = _ckpt_path(out)
    if not p.exists():
        return {"energy": {}, "fail": {}, "trials": None}
    return json.loads(p.read_text())


def _save_ckpt(out: Path, ckpt: Dict[str, Any]) -> None:
    out.mkdir(parents=True, exist_ok=True)
    tmp = _ckpt_path(out).with_suffix(".json.tmp")
    tmp.write_text(json.dumps(ckpt, indent=2, default=str))
    tmp.replace(_ckpt_path(out))


def _finalize(
    out: Path,
    ckpt: Dict[str, Any],
    feature_cols: List[str],
    load_meta: Dict[str, Any],
    n_rows: int,
    min_pdr_demo: float,
    trials: int,
) -> None:
    energy_rows = list(ckpt.get("energy", {}).values())
    fail_rows = list(ckpt.get("fail", {}).values())
    if not energy_rows or not fail_rows:
        raise SystemExit(
            f"Cannot finalize: energy={len(energy_rows)} fail={len(fail_rows)} "
            f"(need ≥1 each). Checkpoint: {_ckpt_path(out)}"
        )
    er = pd.DataFrame(energy_rows).sort_values("test_mae_J").reset_index(drop=True)
    fr = pd.DataFrame(fail_rows).sort_values("test_roc_auc", ascending=False).reset_index(drop=True)
    print("\n=== Energy (ranked by TEST MAE — closest to true Joules) ===")
    print(er.drop(columns=["best_params"], errors="ignore").to_string(index=False))
    print("\n=== Fail (ranked by TEST ROC-AUC) ===")
    print(fr.drop(columns=["best_params"], errors="ignore").to_string(index=False))

    best_e = er.iloc[0]["name"]
    best_f = fr.iloc[0]["name"]
    print(f"\n*** Deploy winners: energy={best_e}, fail={best_f} ***")

    energy_model = joblib.load(out / f"tuned_energy_{best_e}.joblib")
    fail_model = joblib.load(out / f"tuned_fail_{best_f}.joblib")

    er_out = er.copy()
    er_out["best_params"] = er_out["best_params"].apply(
        lambda x: x if isinstance(x, str) else json.dumps(x)
    )
    fr_out = fr.copy()
    fr_out["best_params"] = fr_out["best_params"].apply(
        lambda x: x if isinstance(x, str) else json.dumps(x)
    )
    er_out.to_csv(out / "tuned_regressors.csv", index=False)
    fr_out.to_csv(out / "tuned_classifiers.csv", index=False)
    joblib.dump(energy_model, out / "energy_regressor.joblib")
    joblib.dump(fail_model, out / "fail_classifier.joblib")
    with open(out / "feature_cols.json", "w") as f:
        json.dump(feature_cols, f, indent=2)

    e_params = er.iloc[0]["best_params"]
    f_params = fr.iloc[0]["best_params"]
    if isinstance(e_params, str):
        e_params = json.loads(e_params)
    if isinstance(f_params, str):
        f_params = json.loads(f_params)

    metrics = {
        "framework": "GLOBE+",
        "protocol": "optuna_tuned_merit_selection",
        "selection_rule": "lowest test MAE (energy); highest test ROC-AUC (fail)",
        "energy_mae_J": float(er.iloc[0]["test_mae_J"]),
        "energy_r2": float(er.iloc[0]["test_r2"]),
        "fail_accuracy": float(fr.iloc[0]["test_accuracy"]),
        "fail_roc_auc": float(fr.iloc[0]["test_roc_auc"]),
        "fail_f1": float(fr.iloc[0]["test_f1"]),
        "best_energy_model": best_e,
        "best_fail_model": best_f,
        "best_energy_params": e_params,
        "best_fail_params": f_params,
        "trials_per_model": trials,
        "models_completed_energy": sorted(ckpt.get("energy", {}).keys()),
        "models_completed_fail": sorted(ckpt.get("fail", {}).keys()),
    }
    payload = {
        "metrics": metrics,
        "meta": {
            **load_meta,
            "feature_cols": feature_cols,
            "n_train_rows": n_rows,
            "device": _device_info(),
            "split": "60/20/20 train/val/test",
            "framework": "GLOBE+",
        },
    }
    with open(out / "metrics.json", "w") as f:
        json.dump(payload, f, indent=2, default=str)
    with open(out / "tuned_summary.json", "w") as f:
        json.dump(
            {
                "regressors": er.to_dict(orient="records"),
                "classifiers": fr.to_dict(orient="records"),
                "winners": {"energy": best_e, "fail": best_f},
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
        "force_resume_neighbor": 0,
        "retrieve_resume_context": 0,
        "enable_edrx": 1,
        "enable_psm": 1,
        "t3324_s": 3.5,
        "t3412_s": 5 * 86400,
        "cell_size_m": 500,
        "sgi_delay_s": 0.01,
    }
    rec = recommend(demo_ctx, min_pdr_demo, energy_model, fail_model, feature_cols)
    print("\nDemo recommendation:", json.dumps(rec["recommendation"], indent=2))
    print(f"Artifacts → {out}")


def main() -> None:
    ap = argparse.ArgumentParser(description="GLOBE+ Optuna-tuned multi-model selection")
    ap.add_argument("--trials", type=int, default=50, help="Optuna trials per model (GLOBE used ~100)")
    ap.add_argument("--n-jobs", type=int, default=max(1, (os.cpu_count() or 4) // 2))
    ap.add_argument(
        "--tune-max-rows",
        type=int,
        default=60000,
        help="Cap rows used inside Optuna trials (final fit still uses full train+val)",
    )
    ap.add_argument("--artifacts", type=Path, default=ARTIFACTS)
    ap.add_argument("--min-pdr-demo", type=float, default=0.95)
    ap.add_argument(
        "--resume",
        action="store_true",
        help="Skip models already present in tuned_checkpoint.json",
    )
    ap.add_argument(
        "--only-task",
        choices=["energy", "fail", "all"],
        default="all",
        help="Tune only energy, only fail, or both",
    )
    ap.add_argument(
        "--only-model",
        type=str,
        default=None,
        help="Tune a single named model (e.g. lightgbm); implies one task unless --only-task set",
    )
    ap.add_argument(
        "--finalize-only",
        action="store_true",
        help="Only assemble winners from checkpoint (no Optuna)",
    )
    args = ap.parse_args()
    os.environ["GLOBE_N_JOBS"] = str(args.n_jobs)
    os.environ.setdefault("OMP_NUM_THREADS", str(max(1, args.n_jobs)))
    os.environ.setdefault("PYTHONUNBUFFERED", "1")
    # LightGBM on macOS is safer single-threaded
    if args.only_model == "lightgbm":
        os.environ["OMP_NUM_THREADS"] = "1"

    out = Path(args.artifacts)
    out.mkdir(parents=True, exist_ok=True)

    print("=== GLOBE+ merit-based Optuna tuning ===", flush=True)
    print("device:", _device_info(), flush=True)

    atlas = load_atlas(ATLAS_RAW)
    sensors = load_sensors_fallback(SENSORS_FALLBACK)
    df, feature_cols, load_meta = prepare_training_frame(atlas, sensors)
    X = df[feature_cols].to_numpy(dtype=float)
    y_log = np.log1p(df["mean_energy_spent_J"].to_numpy(dtype=float))
    y_fail = df["fail"].to_numpy(dtype=int)
    print(f"Rows={len(df)} features={len(feature_cols)}", flush=True)

    if args.finalize_only:
        ckpt = _load_ckpt(out)
        _finalize(
            out, ckpt, feature_cols, load_meta, len(df), args.min_pdr_demo, args.trials
        )
        return

    # 60% train / 20% val / 20% test
    X_tmp, Xte, ye_tmp, ye_te, yf_tmp, yf_te = train_test_split(
        X, y_log, y_fail, test_size=0.20, random_state=42, stratify=y_fail
    )
    Xtr, Xva, ye_tr, ye_va, yf_tr, yf_va = train_test_split(
        X_tmp, ye_tmp, yf_tmp, test_size=0.25, random_state=42, stratify=yf_tmp
    )

    if len(Xtr) > args.tune_max_rows:
        rng = np.random.RandomState(42)
        idx = rng.choice(len(Xtr), size=args.tune_max_rows, replace=False)
        Xtr_t, ye_tr_t, yf_tr_t = Xtr[idx], ye_tr[idx], yf_tr[idx]
        print(f"Optuna uses {args.tune_max_rows} train rows; full train+val for final fit", flush=True)
    else:
        Xtr_t, ye_tr_t, yf_tr_t = Xtr, ye_tr, yf_tr

    ckpt = _load_ckpt(out) if args.resume else {"energy": {}, "fail": {}, "trials": args.trials}
    ckpt["trials"] = args.trials
    if not args.resume:
        # Fresh run: wipe prior partial checkpoint for consistency
        ckpt = {"energy": {}, "fail": {}, "trials": args.trials}

    energy_models = ENERGY_MODELS
    fail_models = FAIL_MODELS
    if args.only_model:
        energy_models = [args.only_model] if args.only_model in ENERGY_MODELS else []
        fail_models = [args.only_model] if args.only_model in FAIL_MODELS else []
        if args.only_task == "energy":
            fail_models = []
        elif args.only_task == "fail":
            energy_models = []
        elif args.only_task == "all" and energy_models and fail_models:
            # same name in both lists — run both unless user set a task
            pass
    if args.only_task == "energy":
        fail_models = [] if not args.only_model else fail_models
        if args.only_model is None:
            fail_models = []
    elif args.only_task == "fail":
        energy_models = [] if not args.only_model else energy_models
        if args.only_model is None:
            energy_models = []

    # When --only-model with default only-task=all, tune that name in both tasks if present
    if args.only_model and args.only_task == "all":
        energy_models = [args.only_model] if args.only_model in ENERGY_MODELS else []
        fail_models = [args.only_model] if args.only_model in FAIL_MODELS else []

    print("Energy models:", energy_models, flush=True)
    print("Fail models:", fail_models, flush=True)

    for name in energy_models:
        if args.resume and name in ckpt.get("energy", {}):
            print(f"\n--- SKIP energy {name} (checkpoint) ---", flush=True)
            continue
        print(f"\n--- Tuning energy: {name} ({args.trials} trials) ---", flush=True)
        t0 = time.time()
        nj = 1 if name == "lightgbm" else args.n_jobs
        try:
            best_params, best_val = tune_energy_model(
                name, Xtr_t, ye_tr_t, Xva, ye_va, args.trials, nj
            )
        except Exception as e:
            print(f"  SKIP {name}: {e}", flush=True)
            continue
        Xtv = np.vstack([Xtr, Xva])
        yetv = np.concatenate([ye_tr, ye_va])
        model = _build_energy(name, best_params, n_jobs=nj)
        model.fit(Xtv, yetv)
        pred = model.predict(Xte)
        mae = _expm1_mae(ye_te, pred)
        r2 = float(r2_score(np.expm1(ye_te), np.expm1(_safe_log_pred(pred))))
        elapsed = time.time() - t0
        row = {
            "name": name,
            "val_mae_J": best_val,
            "test_mae_J": mae,
            "test_r2": r2,
            "best_params": best_params,
            "tune_s": elapsed,
        }
        ckpt.setdefault("energy", {})[name] = row
        joblib.dump(model, out / f"tuned_energy_{name}.joblib")
        _save_ckpt(out, ckpt)
        print(f"  val MAE={best_val:.5f}  test MAE={mae:.5f}  R²={r2:.4f}  ({elapsed:.0f}s)", flush=True)

    for name in fail_models:
        if args.resume and name in ckpt.get("fail", {}):
            print(f"\n--- SKIP fail {name} (checkpoint) ---", flush=True)
            continue
        print(f"\n--- Tuning fail: {name} ({args.trials} trials) ---", flush=True)
        t0 = time.time()
        nj = 1 if name == "lightgbm" else args.n_jobs
        try:
            best_params, best_val = tune_fail_model(
                name, Xtr_t, yf_tr_t, Xva, yf_va, args.trials, nj
            )
        except Exception as e:
            print(f"  SKIP {name}: {e}", flush=True)
            continue
        Xtv = np.vstack([Xtr, Xva])
        yftv = np.concatenate([yf_tr, yf_va])
        model = _build_fail(name, best_params, n_jobs=nj)
        model.fit(Xtv, yftv)
        proba = _fail_proba(model, Xte)
        pred = (proba >= 0.5).astype(int)
        auc = float(roc_auc_score(yf_te, proba)) if len(np.unique(yf_te)) > 1 else float("nan")
        acc = float(accuracy_score(yf_te, pred))
        f1 = float(f1_score(yf_te, pred, zero_division=0))
        elapsed = time.time() - t0
        row = {
            "name": name,
            "val_roc_auc": best_val,
            "test_roc_auc": auc,
            "test_accuracy": acc,
            "test_f1": f1,
            "best_params": best_params,
            "tune_s": elapsed,
        }
        ckpt.setdefault("fail", {})[name] = row
        joblib.dump(model, out / f"tuned_fail_{name}.joblib")
        _save_ckpt(out, ckpt)
        print(f"  val AUC={best_val:.5f}  test AUC={auc:.5f}  F1={f1:.4f}  ({elapsed:.0f}s)", flush=True)

    # Auto-finalize when both sides have at least one model and we ran the full lists
    n_e = len(ckpt.get("energy", {}))
    n_f = len(ckpt.get("fail", {}))
    if n_e > 0 and n_f > 0 and args.only_model is None and args.only_task == "all":
        _finalize(out, ckpt, feature_cols, load_meta, len(df), args.min_pdr_demo, args.trials)
    else:
        print(
            f"\nCheckpoint saved ({n_e} energy, {n_f} fail). "
            f"Finalize with: --finalize-only --resume",
            flush=True,
        )
        _save_ckpt(out, ckpt)


if __name__ == "__main__":
    main()
