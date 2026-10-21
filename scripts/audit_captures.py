#!/usr/bin/env python3
"""Model-assisted audit of HeavyX SD captures.

HeavyX's saved labels are its own PREDICTIONS, not ground truth. This runs an
open-vocabulary detector (YOLO-World) over the same frames and diffs the two,
so a human reviews only the disagreements instead of every frame.

Verdicts per box:
  MISS   auditor sees machinery HeavyX did not         -> false negative
  FALSE  HeavyX labelled something the auditor denies  -> likely false positive
  CLASS  both see an object, disagree on the class
  OK     agreement

Outputs (under <batch>/audit/):
  report.csv            every box, with verdict + confidences
  review/*.jpg          annotated frames, disagreements only
  labels_suggested/     auditor-derived YOLO labels (STARTING POINT to correct)

Run inside WSL:
  ~/machinery/env-audit/bin/python scripts/audit_captures.py \
      --batch captures/2026-10-20_site
"""
import argparse
import csv
import os
from pathlib import Path

# HeavyX class order == acap/heavyx/app/model/labels.txt
CLASSES = ["excavator", "dump truck", "wheel loader", "truck", "person",
           "bulldozer", "roller", "mobile crane", "tower crane", "pump truck",
           "concrete mixer", "pile driver"]

# Open-vocab prompts -> HeavyX class id. Several phrasings per class because
# the auditor is text-driven and construction terms vary regionally.
PROMPTS = [
    ("excavator", 0), ("tracked excavator", 0), ("yellow excavator", 0),
    ("dump truck", 1), ("articulated dump truck", 1),
    ("wheel loader", 2), ("front end loader", 2),
    ("semi truck", 3), ("pickup truck", 3),
    ("person", 4), ("construction worker", 4),
    ("bulldozer", 5), ("crawler dozer", 5),
    # Crawler (track) loaders are labelled bulldozer by decision, 2026-10-21.
    # The 12-class model has no loader-on-tracks class; visually it is a dozer
    # (tracks, rear cab, low profile) carrying a bucket, so this is the class
    # the model can learn it as. Probed on site: HeavyX saw nothing at any
    # confidence down to 15%, while this auditor called it "crawler loader"
    # 0.48 -- "bulldozer"/"crawler dozer" did not fire, hence these prompts.
    ("crawler loader", 5), ("track loader", 5),
    ("road roller", 6), ("soil compactor", 6),
    ("mobile crane", 7),
    ("tower crane", 8),
    ("concrete pump truck", 9),
    ("concrete mixer truck", 10), ("cement mixer truck", 10),
    ("pile driver", 11),
]

COLORS = {"OK": (90, 208, 126), "MISS": (255, 60, 60),
          "FALSE": (255, 196, 0), "CLASS": (0, 200, 215)}


def load_yolo(path, w, h):
    """YOLO txt -> [(cls, (x1,y1,x2,y2))] in pixels."""
    out = []
    if not os.path.exists(path):
        return out
    for line in open(path, encoding="utf-8"):
        p = line.split()
        if len(p) < 5:
            continue
        c = int(p[0])
        cx, cy, bw, bh = (float(v) for v in p[1:5])
        out.append((c, ((cx - bw / 2) * w, (cy - bh / 2) * h,
                        (cx + bw / 2) * w, (cy + bh / 2) * h)))
    return out


def iou(a, b):
    ax1, ay1, ax2, ay2 = a
    bx1, by1, bx2, by2 = b
    ix1, iy1 = max(ax1, bx1), max(ay1, by1)
    ix2, iy2 = min(ax2, bx2), min(ay2, by2)
    iw, ih = max(0.0, ix2 - ix1), max(0.0, iy2 - iy1)
    inter = iw * ih
    if inter <= 0:
        return 0.0
    ua = (ax2 - ax1) * (ay2 - ay1) + (bx2 - bx1) * (by2 - by1) - inter
    return inter / ua if ua > 0 else 0.0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--batch", required=True, help="dir with images/ and labels/")
    ap.add_argument("--weights", default="yolov8x-worldv2.pt")
    ap.add_argument("--conf", type=float, default=0.10,
                    help="auditor confidence floor (low on purpose: we want its "
                         "opinion on faint objects HeavyX may have missed)")
    ap.add_argument("--iou", type=float, default=0.45, help="box match threshold")
    ap.add_argument("--limit", type=int, default=0)
    args = ap.parse_args()

    from PIL import Image, ImageDraw
    from ultralytics import YOLO

    batch = Path(os.path.expanduser(args.batch))
    imgs = sorted((batch / "images").glob("*.jpg"))
    if args.limit:
        imgs = imgs[:args.limit]
    if not imgs:
        raise SystemExit(f"no images under {batch/'images'}")
    out = batch / "audit"
    (out / "review").mkdir(parents=True, exist_ok=True)
    (out / "labels_suggested").mkdir(parents=True, exist_ok=True)

    model = YOLO(args.weights)
    model.set_classes([p for p, _ in PROMPTS])
    prompt_to_cls = [c for _, c in PROMPTS]

    rows = []
    tally = {"OK": 0, "MISS": 0, "FALSE": 0, "CLASS": 0}

    for n, img_path in enumerate(imgs, 1):
        im = Image.open(img_path).convert("RGB")
        W, H = im.size
        hx = load_yolo(str(batch / "labels" / (img_path.stem + ".txt")), W, H)

        res = model.predict(str(img_path), conf=args.conf, verbose=False)[0]
        aud = []
        for b in res.boxes:
            cls = prompt_to_cls[int(b.cls)]
            x1, y1, x2, y2 = (float(v) for v in b.xyxy[0])
            aud.append((cls, (x1, y1, x2, y2), float(b.conf)))

        used_a = set()
        verdicts = []
        # HeavyX boxes -> OK / CLASS / FALSE
        for c, box in hx:
            best, bi = 0.0, -1
            for i, (ac, abox, _) in enumerate(aud):
                if i in used_a:
                    continue
                v = iou(box, abox)
                if v > best:
                    best, bi = v, i
            if best >= args.iou:
                used_a.add(bi)
                ac, _, aconf = aud[bi]
                verdicts.append(("OK" if ac == c else "CLASS",
                                 c, ac, box, aconf, best))
            else:
                verdicts.append(("FALSE", c, None, box, 0.0, best))
        # auditor boxes nobody matched -> MISS
        for i, (ac, abox, aconf) in enumerate(aud):
            if i not in used_a:
                verdicts.append(("MISS", None, ac, abox, aconf, 0.0))

        disagree = False
        for verd, hc, ac, box, aconf, ov in verdicts:
            tally[verd] += 1
            if verd != "OK":
                disagree = True
            rows.append({
                "image": img_path.name,
                "verdict": verd,
                "heavyx_class": CLASSES[hc] if hc is not None else "",
                "auditor_class": CLASSES[ac] if ac is not None else "",
                "auditor_conf": round(aconf, 3),
                "iou": round(ov, 3),
                "box": " ".join(f"{v:.0f}" for v in box),
            })

        # suggested labels = auditor's view, for a human to correct
        with open(out / "labels_suggested" / (img_path.stem + ".txt"), "w",
                  encoding="utf-8") as f:
            for ac, (x1, y1, x2, y2), _ in aud:
                f.write(f"{ac} {((x1 + x2) / 2) / W:.6f} "
                        f"{((y1 + y2) / 2) / H:.6f} "
                        f"{(x2 - x1) / W:.6f} {(y2 - y1) / H:.6f}\n")

        if disagree:
            d = ImageDraw.Draw(im)
            for verd, hc, ac, box, aconf, _ in verdicts:
                col = COLORS[verd]
                d.rectangle(box, outline=col, width=3)
                if verd == "MISS":
                    lbl = f"MISS {CLASSES[ac]} {aconf:.2f}"
                elif verd == "FALSE":
                    lbl = f"FALSE? {CLASSES[hc]}"
                elif verd == "CLASS":
                    lbl = f"{CLASSES[hc]} -> {CLASSES[ac]}"
                else:
                    lbl = CLASSES[hc]
                d.text((box[0] + 4, max(0.0, box[1] - 12)), lbl, fill=col)
            im.save(out / "review" / img_path.name, quality=88)

        if n % 10 == 0:
            print(f"  {n}/{len(imgs)}")

    with open(out / "report.csv", "w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        w.writeheader()
        w.writerows(rows)

    print(f"\n=== audit of {len(imgs)} frames ===")
    for k in ("OK", "MISS", "FALSE", "CLASS"):
        print(f"  {k:6} {tally[k]}")
    print(f"frames needing review: {len(list((out / 'review').glob('*.jpg')))}")
    print(f"report: {out / 'report.csv'}")

    miss = {}
    for r in rows:
        if r["verdict"] == "MISS":
            miss[r["auditor_class"]] = miss.get(r["auditor_class"], 0) + 1
    if miss:
        print("\nmost-missed classes (false negatives):")
        for k, v in sorted(miss.items(), key=lambda x: -x[1]):
            print(f"  {v:4} x {k}")

    false = {}
    for r in rows:
        if r["verdict"] == "FALSE":
            false[r["heavyx_class"]] = false.get(r["heavyx_class"], 0) + 1
    if false:
        print("\nlikely false positives (auditor saw nothing there):")
        for k, v in sorted(false.items(), key=lambda x: -x[1]):
            print(f"  {v:4} x {k}")


if __name__ == "__main__":
    main()
