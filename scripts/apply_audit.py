#!/usr/bin/env python3
"""Turn an audit report into a corrected YOLO label set.

Bridges audit_captures.py -> finetune_from_captures.sh. HeavyX's own
predictions are the base; the auditor is used only where the evidence in
report.csv justifies overriding them, under three conservative rules:

  DROP     classes whose precision in this batch is hopeless (default:
           anything under --drop-precision with >= --drop-min-n detections).
           On the 2026-10-20 batch that is 'person': 12 detections, 0 correct
           -- every one a stack of horizontal concrete pipes.

  ADD      auditor boxes the model missed entirely, for classes named with
           --add-class, at >= --add-conf and not overlapping any kept box.
           On that batch the mixer was present in 17 frames and detected in
           0, so without this the fine-tune can never learn it.

  RELABEL  verdict==CLASS where the auditor is confident (--relabel-conf) AND
           the two boxes agree on location (--relabel-iou). Same object, and
           the auditor named it better.

Everything else is left exactly as HeavyX wrote it. Frames that still hold a
disagreement nobody resolved are listed in needs_review.txt -- those want
human eyes before training, not another heuristic.

  python scripts/apply_audit.py captures/2026-10-20_site --add-class "concrete mixer"
"""
import argparse, collections, csv, os, sys

def parse_box(s):
    x1, y1, x2, y2 = (float(v) for v in s.split())
    return x1, y1, x2, y2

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
    ap.add_argument("batch", help="capture batch dir (holds images/, labels/, audit/)")
    ap.add_argument("--labels-file", default="acap/heavyx/app/model/labels.txt")
    ap.add_argument("--out", default="labels_corrected")
    ap.add_argument("--add-class", action="append", default=[],
                    help="class name the auditor may ADD (repeatable)")
    ap.add_argument("--add-conf", type=float, default=0.50)
    ap.add_argument("--relabel-conf", type=float, default=0.80)
    ap.add_argument("--relabel-iou", type=float, default=0.70)
    ap.add_argument("--drop-precision", type=float, default=0.10,
                    help="drop a class whose correct/total falls below this")
    ap.add_argument("--drop-min-n", type=int, default=5,
                    help="...only if it has at least this many detections")
    ap.add_argument("--keep-class", action="append", default=[],
                    help="never drop this class, whatever its precision")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--force", action="store_true",
                    help="overwrite an existing output folder, including corrections made by hand")
    args = ap.parse_args()

    repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    batch = args.batch if os.path.isabs(args.batch) else os.path.join(repo, args.batch)
    report = os.path.join(batch, "audit", "report.csv")
    if not os.path.exists(report):
        sys.exit(f"no audit report at {report} -- run audit_captures.py first")

    lf = args.labels_file if os.path.isabs(args.labels_file) else os.path.join(repo, args.labels_file)
    names = [l.strip() for l in open(lf) if l.strip()]
    cid = {n: i for i, n in enumerate(names)}

    rows = list(csv.DictReader(open(report)))
    by_img = collections.defaultdict(list)
    for r in rows:
        by_img[r["image"]].append(r)

    # ---- per-class precision from the batch, so the DROP rule is visible ----
    tot = collections.Counter()
    good = collections.Counter()
    for r in rows:
        hx = r["heavyx_class"]
        if not hx:
            continue
        tot[hx] += 1
        if r["verdict"] == "OK":
            good[hx] += 1

    dropped = set()
    print("per-class precision in this batch (HeavyX detections vs auditor):")
    for c in sorted(tot, key=lambda k: -tot[k]):
        p = good[c] / tot[c]
        flag = ""
        if p < args.drop_precision and tot[c] >= args.drop_min_n and c not in args.keep_class:
            dropped.add(c)
            flag = "  <-- DROP"
        print(f"   {c:16s} {good[c]:3d}/{tot[c]:-3d}  precision {p:5.2f}{flag}")
    if not dropped:
        print("   (nothing meets the drop criteria)")
    print()

    addable = set()
    for a in args.add_class:
        if a not in cid:
            sys.exit(f"--add-class {a!r} is not in {args.labels_file}")
        addable.add(a)

    img_dir = os.path.join(batch, "images")
    src_lbl = os.path.join(batch, "labels")
    out_dir = os.path.join(batch, args.out)
    if not args.dry_run:
        if os.path.isdir(out_dir) and os.listdir(out_dir) and not args.force:
            sys.exit(f"{out_dir} already has labels, which may have been corrected by hand. "
                     "Use --out for another folder, or --force to overwrite them.")
        os.makedirs(out_dir, exist_ok=True)

    try:
        from PIL import Image
    except ImportError:
        sys.exit("needs Pillow: use the env-audit interpreter")

    n_drop = n_add = n_relabel = n_keep = 0
    review = []
    changelog = [("image", "action", "class", "detail")]

    unaudited = 0
    for img in sorted(os.listdir(img_dir)):
        if not img.endswith(".jpg"):
            continue
        # The auditor writes a file for every frame it looked at. Without one,
        # "no rows" means not audited, and an empty label file would teach the
        # model that the machines in this frame are background.
        if not os.path.exists(os.path.join(batch, "audit", "labels_suggested", img[:-4] + ".txt")):
            unaudited += 1
            continue
        with Image.open(os.path.join(img_dir, img)) as im:
            W, H = im.size
        rs = by_img.get(img, [])
        kept = []          # (class_id, box_xyxy)
        unresolved = False

        for r in rs:
            v, hx, au = r["verdict"], r["heavyx_class"], r["auditor_class"]
            conf = float(r["auditor_conf"] or 0)
            box = parse_box(r["box"])

            if v in ("OK", "FALSE", "CLASS") and hx:
                # RELABEL is tested before DROP on purpose: a box the auditor
                # confidently renames is a real object in the right place, so
                # renaming it keeps a positive sample that dropping the whole
                # class would throw away (this is how the mixers mislabelled
                # 'truck' survive the truck class being dropped).
                if v == "CLASS" and conf >= args.relabel_conf and float(r["iou"]) >= args.relabel_iou:
                    kept.append((cid[au], box))
                    n_relabel += 1
                    changelog.append((img, "RELABEL", f"{hx}->{au}",
                                      f"conf {conf:.2f} iou {float(r['iou']):.2f}"))
                    continue
                if hx in dropped:
                    n_drop += 1
                    changelog.append((img, "DROP", hx, f"class precision below {args.drop_precision}"))
                    continue
                if v == "FALSE":
                    # auditor saw nothing, but the class is not hopeless --
                    # keep the model's call and flag the frame
                    unresolved = True
                kept.append((cid[hx], box))
                n_keep += 1

        # ADD pass runs after, so it can test overlap against what survived
        for r in rs:
            if r["verdict"] != "MISS":
                continue
            au = r["auditor_class"]
            conf = float(r["auditor_conf"] or 0)
            if au not in addable or conf < args.add_conf:
                if au in addable:
                    unresolved = True
                continue
            box = parse_box(r["box"])
            if any(iou(box, k[1]) >= 0.45 for k in kept):
                continue
            kept.append((cid[au], box))
            n_add += 1
            changelog.append((img, "ADD", au, f"auditor conf {conf:.2f}"))

        if unresolved:
            review.append(img)

        if not args.dry_run:
            with open(os.path.join(out_dir, img[:-4] + ".txt"), "w") as f:
                for c, (x1, y1, x2, y2) in kept:
                    cx, cy = ((x1 + x2) / 2) / W, ((y1 + y2) / 2) / H
                    w, h = (x2 - x1) / W, (y2 - y1) / H
                    cx, cy = min(max(cx, 0), 1), min(max(cy, 0), 1)
                    w, h = min(max(w, 0), 1), min(max(h, 0), 1)
                    f.write(f"{c} {cx:.6f} {cy:.6f} {w:.6f} {h:.6f}\n")

    print(f"kept    {n_keep}")
    print(f"dropped {n_drop}   ({', '.join(sorted(dropped)) or 'none'})")
    print(f"added   {n_add}    ({', '.join(sorted(addable)) or 'none'})")
    print(f"relabel {n_relabel}")
    print(f"frames still wanting human eyes: {len(review)}")
    if unaudited:
        print(f"SKIPPED {unaudited} frames the auditor has not seen -- run audit_captures.py on them")

    if not args.dry_run:
        with open(os.path.join(batch, "audit", "changelog.csv"), "w", newline="") as f:
            csv.writer(f).writerows(changelog)
        with open(os.path.join(batch, "audit", "needs_review.txt"), "w") as f:
            f.write("\n".join(review) + ("\n" if review else ""))
        print(f"\nwrote {out_dir}")
        print(f"      {os.path.join(batch, 'audit', 'changelog.csv')}")
        print(f"      {os.path.join(batch, 'audit', 'needs_review.txt')}")
    else:
        print("\n(dry run -- nothing written)")

if __name__ == "__main__":
    main()
