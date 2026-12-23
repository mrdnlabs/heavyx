#!/usr/bin/env python3
"""Pull HeavyX SD captures off the camera in batches.

Uses the streamed-tar sd_download of HeavyX >= 1.5.1. Older builds zip the
whole card into camera RAM and then buffer a second copy, which runs a 2 GB
device out of memory at a few thousand captures -- so this refuses to call
sd_download until list.cgi reports a version that streams.

Resumable: by default it continues after the newest image already in --out,
so re-running after an interruption (or days later) fetches only what is new.
Only images/<digits>.jpg and labels/<digits>.txt are written; anything else
in the archive is ignored.

  HEAVYX_PASS=... python -I scripts/fetch_captures.py --camera <camera-ip> \\
      --out captures/2026-10-21_site [--after 1792506330419] [--batch 300]
"""
import argparse, getpass, http.client, os, re, sys, tarfile, time, urllib.request

MEMBER = re.compile(r"^(images/[0-9]+\.jpg|labels/[0-9]+\.txt)$")


def opener(camera, user, password):
    mgr = urllib.request.HTTPPasswordMgrWithDefaultRealm()
    mgr.add_password(None, f"http://{camera}/", user, password)
    return urllib.request.build_opener(urllib.request.HTTPDigestAuthHandler(mgr),
                                       urllib.request.HTTPBasicAuthHandler(mgr))


def heavyx_version(op, camera):
    xml = op.open(f"http://{camera}/axis-cgi/applications/list.cgi", timeout=30).read().decode()
    m = re.search(r'Name="heavyx"[^>]*Version="([0-9.]+)"', xml, re.I) or \
        re.search(r'Version="([0-9.]+)"[^>]*Name="heavyx"', xml, re.I)
    return tuple(int(p) for p in m.group(1).split(".")) if m else None


def newest_local(out):
    d = os.path.join(out, "images")
    stems = sorted(f[:-4] for f in os.listdir(d) if f.endswith(".jpg")) if os.path.isdir(d) else []
    # One back from the newest: an interrupted run may have written that image
    # but not its label yet, and a frame without a label trains as "nothing here".
    if not stems:
        return ""
    return stems[-2] if len(stems) > 1 else str(int(stems[-1]) - 1)


def fetch_batch(op, camera, after, count, out):
    url = f"http://{camera}/local/heavyx/sd_download?count={count}"
    if after:
        url += f"&after={after}"
    t0, written, images = time.time(), 0, 0
    with op.open(url, timeout=120) as resp:
        h = resp.headers
        if h.get("X-HeavyX-Last") is None:
            raise SystemExit("camera did not answer with a streamed export; stopping")
        with tarfile.open(fileobj=resp, mode="r|") as tar:
            for m in tar:
                if not m.isfile() or not MEMBER.match(m.name):
                    continue
                dst = os.path.join(out, *m.name.split("/"))
                src = tar.extractfile(m)
                with open(dst + ".part", "wb") as f:
                    while chunk := src.read(1 << 16):
                        f.write(chunk)
                os.replace(dst + ".part", dst)
                written += m.size
                images += m.name.startswith("images/")
        # tarfile stops at the end marker or, silently, at a cut between two
        # files. Reading on raises IncompleteRead if bytes are missing.
        while resp.read(1 << 16):
            pass
    # A connection cut between two files looks like a normal end of archive
    if images != int(h["X-HeavyX-Images"]):
        raise OSError(f"{images} of {h['X-HeavyX-Images']} images arrived")
    return (int(h["X-HeavyX-Images"]), int(h["X-HeavyX-Remaining"]),
            h["X-HeavyX-Last"], int(h["X-HeavyX-Total"]), written, time.time() - t0)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--camera", required=True)
    ap.add_argument("--user", default="root")
    ap.add_argument("--out", required=True)
    ap.add_argument("--after", help="start after this image stem (default: newest in --out)")
    ap.add_argument("--batch", type=int, default=300, help="images per request")
    ap.add_argument("--max-batches", type=int, default=0, help="stop after N batches (0 = all)")
    args = ap.parse_args()

    password = os.environ.get("HEAVYX_PASS") or getpass.getpass(f"{args.user}@{args.camera}: ")
    op = opener(args.camera, args.user, password)
    ver = heavyx_version(op, args.camera)
    if not ver or ver < (1, 5, 1):
        raise SystemExit(f"HeavyX {ver} on camera: sd_download there buffers the whole card "
                         "in RAM; deploy >= 1.5.1 first")
    for sub in ("images", "labels"):
        os.makedirs(os.path.join(args.out, sub), exist_ok=True)

    after = args.after if args.after is not None else newest_local(args.out)
    got_imgs = got_bytes = batches = 0
    while True:
        for attempt in range(1, 7):
            try:
                n, remaining, last, total, nbytes, dt = fetch_batch(op, args.camera, after, args.batch, args.out)
                break
            except (OSError, http.client.HTTPException, tarfile.TarError) as e:
                # Also how the camera reports a file its card can no longer
                # read; it leaves that one out of the next answer.
                if attempt == 6:
                    raise SystemExit(f"giving up: {e!r}. Run the same command again to resume.")
                print(f"  batch cut short ({e!r}), trying again", file=sys.stderr)
                time.sleep(2 * attempt)
        batches += 1
        got_imgs += n
        got_bytes += nbytes
        print(f"  batch {batches}: {n} images, {nbytes / 1e6:.0f} MB in {dt:.0f}s "
              f"({nbytes / 1e6 / max(dt, 1e-3):.1f} MB/s), {remaining} left of {total}",
              file=sys.stderr)
        if n == 0 or remaining == 0 or (args.max_batches and batches >= args.max_batches):
            break
        after = last
    print(f"fetched {got_imgs} images ({got_bytes / 1e6:.0f} MB) into {args.out}; "
          f"newest {last or after}", file=sys.stderr)


if __name__ == "__main__":
    main()
