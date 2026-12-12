#!/usr/bin/env bash
# Launch Optuna-tuned GLOBE+ bake-off with macOS libomp (from torch).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
cd "$ROOT"
TORCH_LIB="$ROOT/.venv/lib/python3.9/site-packages/torch/lib"
export DYLD_LIBRARY_PATH="${TORCH_LIB}${DYLD_LIBRARY_PATH:+:$DYLD_LIBRARY_PATH}"
export OMP_NUM_THREADS="${OMP_NUM_THREADS:-8}"
export PYTHONUNBUFFERED=1
exec .venv/bin/python train_globe_plus_tuned.py "$@"
