#!/usr/bin/env python3
"""Report how much a capture batch is actually worth for training.

Frame count is a misleading number for this pipeline. Captures come from a
fixed viewpoint every N seconds watching slow machinery, so consecutive
frames are near-copies: 2,000 images can carry a few hundred images' worth of
information. Training on the raw pile mostly teaches the model one patch of
one site.

So this reports two things that do decide whether to train:

  distinct frames  - after near-duplicate collapse (perceptual dHash), the
                     number of genuinely different views.
  per-class instances in distinct frames - the count that matters for a class
                     the model is failing on. A class with 17 instances will
                     not be fixed by a fine-tune no matter how many frames
                     surround it.

Output is JSON on stdout (plus a human summary on stderr), so it composes:

  python scripts/dataset_stats.py captures/2026-10-20_site
  python scripts/dataset_stats.py captures/x --json stats.json --keep-list keep.txt

--keep-list writes the deduplicated filenames, which is what you feed to a
training run instead of the whole directory.
"""
import argparse, collections, json, os, sys

def dhash(path, size=8):
    """64-bit difference hash: resize to (size+1)xsize grey, compare adjacent
    pixels. Robust to JPEG noise and small exposure drift, sensitive to actual
    scene change -- which is exactly the distinction we need here."""
    from PIL import Image
    with Image.open(path) as im:
        im = im.convert("L").resize((size + 1, size), Image.LANCZOS)
        px = im.tobytes()   # mode "L" is one byte per pixel, row-major
    bits = 0
    for row in range(size):
        base = row * (size + 1)
        for col in range(size):
            bits = (bits << 1) | (1 if px[base + col] > px[base + col + 1] else 0)
    return bits

def hamming(a, b):
    return bin(a ^ b).count("1")

def load_labels(path, names):
    """YOLO label file -> list of class names. Missing file = no objects."""
    out = []
    if not os.path.exists(path):
        return out
    with open(path) as f:
        for line in f:
            parts = line.split()
            if len(parts) >= 5:
                try:
                    cid = int(parts[0])
                except ValueError:
                    continue
                out.append(names[cid] if 0 <= cid < len(names) else f"class_{cid}")
    return out

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("batch", help="capture batch dir containing images/ and labels/")
    ap.add_argument("--labels-dir", default="labels",
                    help="subdir of labels to count (e.g. labels_corrected)")
    ap.add_argument("--labels-file", default="acap/heavyx/app/model/labels.txt")
    ap.add_argument("--hamming", type=int, default=6,
                    help="dHash distance below which two frames are near-duplicates "
                         "(lower = stricter; 6 of 64 bits is a good default here)")
    ap.add_argument("--json", help="also write the JSON report to this path")
    ap.add_argument("--keep-list", help="write deduplicated image filenames here")
    args = ap.parse_args()

    repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    batch = args.batch if os.path.isabs(args.batch) else os.path.join(repo, args.batch)
    img_dir = os.path.join(batch, "images")
    lbl_dir = os.path.join(batch, args.labels_dir)
    if not os.path.isdir(img_dir):
        sys.exit(f"no images/ in {batch}")

    lf = args.labels_file if os.path.isabs(args.labels_file) else os.path.join(repo, args.labels_file)
    names = [l.strip() for l in open(lf) if l.strip()] if os.path.exists(lf) else []

    imgs = sorted(f for f in os.listdir(img_dir) if f.lower().endswith((".jpg", ".jpeg", ".png")))
    if not imgs:
        sys.exit(f"no images found in {img_dir}")

    # Captures are named by timestamp, so sorted order is time order and a
    # sequential walk collapses the runs of near-identical frames that a fixed
    # camera produces. Comparing against the last KEPT frame (not the previous
    # frame) stops slow drift from silently passing everything through.
    kept, kept_hash = [], None
    dup_of = {}
    for name in imgs:
        try:
            h = dhash(os.path.join(img_dir, name))
        except Exception as e:
            print(f"  skip {name}: {e}", file=sys.stderr)
            continue
        if kept_hash is None or hamming(h, kept_hash) > args.hamming:
            kept.append(name)
            kept_hash = h
        else:
            dup_of[name] = kept[-1]

    per_class_all = collections.Counter()
    per_class_kept = collections.Counter()
    frames_with_kept = collections.Counter()
    empty_all = empty_kept = 0
    keptset = set(kept)
    for name in imgs:
        labs = load_labels(os.path.join(lbl_dir, os.path.splitext(name)[0] + ".txt"), names)
        per_class_all.update(labs)
        if not labs:
            empty_all += 1
        if name in keptset:
            per_class_kept.update(labs)
            for c in set(labs):
                frames_with_kept[c] += 1
            if not labs:
                empty_kept += 1

    total, distinct = len(imgs), len(kept)
    report = {
        "batch": os.path.relpath(batch, repo).replace("\\", "/"),
        "labels_dir": args.labels_dir,
        "hamming_threshold": args.hamming,
        "frames_total": total,
        "frames_distinct": distinct,
        "redundancy_pct": round(100.0 * (1 - distinct / total), 1) if total else 0.0,
        "empty_frames_total": empty_all,
        "empty_frames_distinct": empty_kept,
        "per_class": {
            c: {
                "instances_total": per_class_all[c],
                "instances_distinct": per_class_kept.get(c, 0),
                "distinct_frames": frames_with_kept.get(c, 0),
            }
            for c in sorted(set(per_class_all) | set(per_class_kept))
        },
    }

    print(f"\n{report['batch']}  ({args.labels_dir})", file=sys.stderr)
    print(f"  frames        {total}", file=sys.stderr)
    print(f"  distinct      {distinct}   ({report['redundancy_pct']}% redundant)", file=sys.stderr)
    print(f"  empty (neg)   {empty_kept} of {distinct} distinct", file=sys.stderr)
    if report["per_class"]:
        print(f"\n  {'class':18}{'inst(all)':>10}{'inst(distinct)':>16}{'frames':>8}", file=sys.stderr)
        for c, v in sorted(report["per_class"].items(), key=lambda kv: -kv[1]["instances_distinct"]):
            print(f"  {c:18}{v['instances_total']:>10}{v['instances_distinct']:>16}"
                  f"{v['distinct_frames']:>8}", file=sys.stderr)
    print("\n  'inst(distinct)' is the number that should gate a training run.\n",
          file=sys.stderr)

    if args.keep_list:
        with open(args.keep_list, "w") as f:
            f.write("\n".join(kept) + "\n")
        print(f"  wrote {args.keep_list} ({distinct} files)", file=sys.stderr)
    if args.json:
        with open(args.json, "w") as f:
            json.dump(report, f, indent=2)
        print(f"  wrote {args.json}", file=sys.stderr)

    json.dump(report, sys.stdout, indent=2)
    sys.stdout.write("\n")

if __name__ == "__main__":
    main()
