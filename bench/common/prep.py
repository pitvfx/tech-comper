"""Laedt die EXR-Sequenz + camera.json und legt sie als Rohwerte ab, die alle Engines teilen.

data/seq.f32   float32 [F][H][W][4]  (R, G, B, depth)  -- Alpha wird verworfen (leer)
data/cams.f64  float64 [F][9]       (focal, sensor_w, sensor_h, pos xyz, rot xyz in Grad)
data/meta.txt  "W H first_frame last_frame"
"""
import json
import os
import sys
import time

import numpy as np
import OpenEXR

D = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "data")


def load_sequence(data_dir=D):
    cams_json = json.load(open(os.path.join(data_dir, "camera.json")))["frames"]
    frames = sorted(int(k) for k in cams_json)
    seq = None
    for i, f in enumerate(frames):
        with OpenEXR.File(os.path.join(data_dir, "exr", f"plate.{f:04d}.exr")) as e:
            ch = e.channels()
            rgba = ch["RGBA"].pixels
            depth = ch["depth.Z"].pixels
        if seq is None:
            H, W = depth.shape
            seq = np.empty((len(frames), H, W, 4), np.float32)
        seq[i, ..., :3] = rgba[..., :3]
        seq[i, ..., 3] = depth
    cams = np.array([[c["focal"], *c["sensor"], *c["pos"], *c["rot"]]
                     for c in (cams_json[str(f)] for f in frames)], np.float64)
    return seq, cams, frames[0], frames[-1]


def main():
    t0 = time.perf_counter()
    seq, cams, first, last = load_sequence()
    t1 = time.perf_counter()
    seq.tofile(os.path.join(D, "seq.f32"))
    cams.tofile(os.path.join(D, "cams.f64"))
    F, H, W, _ = seq.shape
    open(os.path.join(D, "meta.txt"), "w").write(f"{W} {H} {first} {last}\n")
    print(f"EXR geladen: {F} Frames {W}x{H} in {t1 - t0:.2f} s")


if __name__ == "__main__":
    sys.exit(main())
