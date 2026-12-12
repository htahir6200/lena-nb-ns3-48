#!/usr/bin/env python3
"""Export test-set predictions for the deployed energy winner (parity plots).

Recomputes the same 60/20/20 stratified split (seed 42) as train_globe_plus_tuned.py,
loads artifacts/energy_regressor.joblib, writes artifacts/energy_test_predictions.csv.
"""

from __future__ import annotations

import json
from pathlib import Path

import joblib
import numpy as np
import pandas as pd
from sklearn.model_selection import train_test_split

from train_recommender import (
    ATLAS_RAW,
    SENSORS_FALLBACK,
    load_atlas,
    load_sensors_fallback,
    prepare_training_frame,
)

HERE = Path(__file__).resolve().parent
ART = HERE / "artifacts"


def main() -> None:
    atlas = load_atlas(ATLAS_RAW)
    sensors = load_sensors_fallback(SENSORS_FALLBACK)
    df, feature_cols, _ = prepare_training_frame(atlas, sensors)
    X = df[feature_cols].to_numpy(dtype=float)
    y = df["mean_energy_spent_J"].to_numpy(dtype=float)
    y_log = np.log1p(y)
    y_fail = df["fail"].to_numpy(dtype=int)

    X_tmp, Xte, ye_tmp, ye_te, yf_tmp, yf_te = train_test_split(
        X, y_log, y_fail, test_size=0.20, random_state=42, stratify=y_fail
    )
    # Drop unused temps; keep indices via a second pass on full y
    _, _, y_tmp, y_te = train_test_split(
        X, y, test_size=0.20, random_state=42, stratify=y_fail
    )

    model = joblib.load(ART / "energy_regressor.joblib")
    pred_log = model.predict(Xte)
    pred = np.maximum(0.0, np.expm1(pred_log))
    true = np.maximum(0.0, np.expm1(ye_te))

    out = pd.DataFrame({"y_true_J": true, "y_pred_J": pred})
    out_path = ART / "energy_test_predictions.csv"
    out.to_csv(out_path, index=False)
    mae = float(np.mean(np.abs(pred - true)))
    print(f"wrote {out_path}  n={len(out)}  MAE={mae:.5f} J")
    meta = ART / "metrics.json"
    if meta.exists():
        m = json.loads(meta.read_text())
        print("deployed energy model:", m.get("metrics", {}).get("best_energy_model"))


if __name__ == "__main__":
    main()
