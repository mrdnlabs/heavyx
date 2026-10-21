#!/usr/bin/env bash
# Fine-tune the deployed HeavyX model on corrected site captures.
#
# Input: a capture batch with CORRECTED labels (after audit_captures.py +
# human review). Do NOT feed HeavyX's raw predictions back in — that just
# teaches the model its own mistakes.
#
#   BATCH=captures/2026-10-20_site  LABELS=labels_corrected  bash scripts/finetune_from_captures.sh
#
# Guards against catastrophic forgetting by mixing in a REPLAY sample of the
# original stage3 training data: site data alone would sharpen the two machines
# in view and quietly destroy the other ten classes.
set -euo pipefail

WORK=$HOME/machinery
PY=$WORK/env-train/bin/python
YOLO=$WORK/yolov5
REPO=/mnt/c/20260812_ConstructionYoloModel

BATCH=${BATCH:-captures/2026-10-20_site}
LABELS=${LABELS:-labels_corrected}     # subdir of BATCH holding reviewed labels
BASE_WEIGHTS=${BASE_WEIGHTS:-$WORK/runs/stage3/weights/best.pt}
REPLAY=${REPLAY:-1500}                 # images sampled from the original set
EPOCHS=${EPOCHS:-40}
BATCHSZ=${BATCHSZ:-4}
VAL_FRAC=${VAL_FRAC:-0.15}
OUT=$WORK/datasets/finetune

SRC=$REPO/$BATCH
[ -d "$SRC/images" ] || { echo "no images in $SRC"; exit 1; }
[ -d "$SRC/$LABELS" ] || { echo "no corrected labels in $SRC/$LABELS -- run the audit and review first"; exit 1; }

echo "== building fine-tune dataset =="
rm -rf "$OUT"
mkdir -p "$OUT"/images/{train,val} "$OUT"/labels/{train,val}

"$PY" - "$SRC" "$LABELS" "$OUT" "$WORK/datasets/stage3" "$REPLAY" "$VAL_FRAC" <<'PYEOF'
import os, random, shutil, sys
src, labels_dir, out, stage3, replay, val_frac = sys.argv[1:7]
replay, val_frac = int(replay), float(val_frac)
random.seed(17)

imgs = sorted(f for f in os.listdir(os.path.join(src, "images")) if f.endswith(".jpg"))
random.shuffle(imgs)
n_val = max(1, int(len(imgs) * val_frac))
site = 0
for i, f in enumerate(imgs):
    split = "val" if i < n_val else "train"
    lbl = os.path.join(src, labels_dir, f[:-4] + ".txt")
    if not os.path.exists(lbl):        # unreviewed frame -> skip, don't guess
        continue
    shutil.copy2(os.path.join(src, "images", f), os.path.join(out, "images", split, "site_" + f))
    shutil.copy2(lbl, os.path.join(out, "labels", split, "site_" + f[:-4] + ".txt"))
    site += 1

# replay buffer from the original corpus (train split only)
rep = 0
s3i = os.path.join(stage3, "images", "train")
s3l = os.path.join(stage3, "labels", "train")
if os.path.isdir(s3i):
    pool = sorted(f for f in os.listdir(s3i) if f.endswith((".jpg", ".png")))
    random.shuffle(pool)
    for f in pool[:replay]:
        lbl = os.path.join(s3l, os.path.splitext(f)[0] + ".txt")
        if not os.path.exists(lbl):
            continue
        shutil.copy2(os.path.join(s3i, f), os.path.join(out, "images", "train", "rep_" + f))
        shutil.copy2(lbl, os.path.join(out, "labels", "train", "rep_" + os.path.splitext(f)[0] + ".txt"))
        rep += 1
else:
    print("WARNING: stage3 dataset missing -- training WITHOUT replay risks "
          "forgetting the classes not present on this site")

names = ["excavator","dump truck","wheel loader","truck","person","bulldozer",
         "roller","mobile crane","tower crane","pump truck","concrete mixer","pile driver"]
with open(os.path.join(out, "finetune.yaml"), "w") as f:
    f.write(f"path: {out}\ntrain: images/train\nval: images/val\nnames:\n")
    for i, n in enumerate(names):
        f.write(f"  {i}: {n}\n")
print(f"site frames: {site} (val {n_val})   replay frames: {rep}")
PYEOF

echo "== fine-tuning from $(basename "$BASE_WEIGHTS") =="
export TORCH_FORCE_NO_WEIGHTS_ONLY_LOAD=1
export YOLOv5_AUTOINSTALL=false
cd "$YOLO"
# low LR + frozen backbone: adapt to the site without destroying the features
"$PY" train.py \
    --name finetune_site \
    --exist-ok \
    --data "$OUT/finetune.yaml" \
    --weights "$BASE_WEIGHTS" \
    --hyp data/hyps/hyp.finetune.yaml 2>/dev/null || \
"$PY" train.py \
    --name finetune_site \
    --exist-ok \
    --data "$OUT/finetune.yaml" \
    --weights "$BASE_WEIGHTS" \
    --epochs "$EPOCHS" \
    --batch-size "$BATCHSZ" \
    --imgsz 640 \
    --freeze 10 \
    --workers 2 \
    --project "$WORK/runs"

echo "== done: $WORK/runs/finetune_site/weights/best.pt =="
echo "Next: bash scripts/export_stage3.sh $WORK/runs/finetune_site/weights/best.pt"
echo "then bake into acap/heavyx/app/model/model.tflite and rebuild the .eap"
