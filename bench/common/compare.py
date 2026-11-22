"""Vergleicht alle Engine-Ausgaben mit der C++-Referenz und mit der Ground Truth.

Ground Truth: Die Szene ist statisch und view-unabhaengig beleuchtet, also muss der
reprojizierte Mittelwert dem Original-Frame entsprechen (bis auf Interpolation an Kanten).
Schreibt ausserdem die Referenz-Ausgabe als EXR (RGBA, ACEScg).
"""
import json
import os
import sys

import numpy as np
import OpenEXR

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, "..")
DATA = os.path.join(ROOT, "data")
OUT = os.path.join(ROOT, "out")


def main(frame=210, crop_rows=8):
    W, H, first, last = map(int, open(os.path.join(DATA, "meta.txt")).read().split())
    seq = np.fromfile(os.path.join(DATA, "seq.f32"), np.float32).reshape(-1, H, W, 4)
    src = seq[frame - first, ..., :3]
    ref = np.fromfile(os.path.join(OUT, "cpp_native_literal.f32"), np.float32).reshape(H, W, 4)
    rows = slice(H // 2 - crop_rows // 2, H // 2 - crop_rows // 2 + crop_rows)

    res = {}
    for fn in sorted(os.listdir(OUT)):
        if not fn.endswith(".f32"):
            continue
        name = fn[:-4]
        o = np.fromfile(os.path.join(OUT, fn), np.float32).reshape(H, W, 4)
        sl = rows if name == "python_cpython" else slice(None)
        d = np.abs(o[sl] - ref[sl])
        valid = o[sl][..., 3] > 0
        gt = np.abs(o[sl][..., :3] - src[sl])[valid]
        res[name] = {
            "max_diff_vs_ref": float(d.max()),
            "coverage_pct": round(100 * float(valid.mean()), 2),
            "mean_err_vs_gt": float(gt.mean()),
            "p99_err_vs_gt": float(np.percentile(gt, 99)),
        }
    print(json.dumps(res, indent=1))

    hdr = {"compression": OpenEXR.ZIP_COMPRESSION, "type": OpenEXR.scanlineimage}
    with OpenEXR.File(hdr, {"RGBA": ref.copy()}) as f:
        f.write(os.path.join(OUT, f"cleanup.{frame:04d}.exr"))
    return res


if __name__ == "__main__":
    main(*(int(a) for a in sys.argv[1:]))
