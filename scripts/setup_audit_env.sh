#!/usr/bin/env bash
# Auditor env: open-vocabulary detector used to CHECK HeavyX's captures.
# Kept separate from env (yolov5 export, pinned TF) and env-train (yolov5 training)
# because ultralytics drags its own dependency set.
set -euo pipefail
WORK=$HOME/machinery
MAMBA=$WORK/micromamba
ENVDIR=$WORK/env-audit

[ -d "$ENVDIR" ] || "$MAMBA" create -y -p "$ENVDIR" -c conda-forge python=3.11 pip
PY="$ENVDIR/bin/python"
"$PY" -m pip install --quiet --upgrade pip
# CUDA torch first so ultralytics doesn't pull a CPU build
"$PY" -m pip install --quiet torch torchvision --index-url https://download.pytorch.org/whl/cu124
"$PY" -m pip install --quiet ultralytics pillow pandas
"$PY" - <<'PYEOF'
import torch, ultralytics
print("torch", torch.__version__, "cuda:", torch.cuda.is_available())
print("ultralytics", ultralytics.__version__)
PYEOF
echo "== audit env ready: $ENVDIR =="
