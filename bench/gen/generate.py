"""Erzeugt eine synthetische EXR-Sequenz fuer den Reprojektions-Benchmark.

Statische Szene (Boden, Rueckwand, Kugeln), view-unabhaengige Lambert-Beleuchtung,
damit dieselbe Weltposition in jedem Frame denselben RGB-Wert hat (Ground Truth).

Konventionen (wie im Benchmark vereinbart):
  - Welt: Y oben, rechtshaendig, Einheit cm
  - Kamera schaut entlang -Z, Rotation in Grad, Reihenfolge "xzy" (zuerst X, dann Z, dann Y):
        R_cam_to_world = Ry @ Rz @ Rx
  - depth = Abstand entlang der Kamera-Z-Achse in cm (raw), Himmel = inf
  - RGB linear (ACEScg-Werte), Alpha leer (0)

Ausgabe:
  data/exr/plate.####.exr   Kanaele R,G,B,A,depth.Z (float32)
  data/camera.json          Kamera pro Frame
"""
import argparse
import json
import os

import numpy as np
import OpenEXR


def rot_xzy(rx, ry, rz):
    rx, ry, rz = np.radians([rx, ry, rz])
    cx, sx = np.cos(rx), np.sin(rx)
    cy, sy = np.cos(ry), np.sin(ry)
    cz, sz = np.cos(rz), np.sin(rz)
    Rx = np.array([[1, 0, 0], [0, cx, -sx], [0, sx, cx]])
    Ry = np.array([[cy, 0, sy], [0, 1, 0], [-sy, 0, cy]])
    Rz = np.array([[cz, -sz, 0], [sz, cz, 0], [0, 0, 1]])
    return Ry @ Rz @ Rx


def camera_for_frame(f, center):
    t = (f - center) / 10.0  # -1 .. 1 ueber +-10 Frames
    return {
        "focal": 35.0,
        "sensor": [36.0, 20.25],  # 16:9
        "pos": [80.0 * t, 160.0 + 15.0 * t * t, 600.0 - 40.0 * t],
        "rot": [-8.0 + 2.0 * t, -6.0 * t, 1.5 * t],  # x, y, z in Grad
    }


SPHERES = [  # center (cm), radius, base color (ACEScg-ish linear)
    ((-120.0, 60.0, 50.0), 60.0, (0.70, 0.12, 0.08)),
    ((60.0, 45.0, -120.0), 45.0, (0.10, 0.45, 0.15)),
    ((200.0, 90.0, -350.0), 90.0, (0.12, 0.18, 0.65)),
    ((-30.0, 25.0, 220.0), 25.0, (0.80, 0.65, 0.10)),
]
SUN = np.array([0.4, 0.8, 0.35]) / np.linalg.norm([0.4, 0.8, 0.35])
WALL_Z = -900.0


def shade(albedo, n):
    lam = np.clip(np.einsum("...k,k->...", n, SUN), 0.0, None)
    return albedo * (0.15 + 0.85 * lam)[..., None]


def render(cam, W, H):
    R = rot_xzy(*cam["rot"])
    pos = np.array(cam["pos"])
    f, (sw, sh) = cam["focal"], cam["sensor"]
    xs = ((np.arange(W) + 0.5) / W - 0.5) * sw
    ys = (0.5 - (np.arange(H) + 0.5) / H) * sh
    X, Y = np.meshgrid(xs, ys)
    d_cam = np.stack([X / f, Y / f, -np.ones_like(X)], -1)  # z = -1  -> t entspricht Kamera-Tiefe
    d_w = d_cam @ R.T

    t_best = np.full((H, W), np.inf)
    rgb = np.zeros((H, W, 3))
    rgb[:] = (0.35, 0.5, 0.8)  # Himmel

    # Boden y = 0, Schachbrett 50 cm
    with np.errstate(divide="ignore", invalid="ignore"):
        t = -pos[1] / d_w[..., 1]
    hit = (t > 0) & (t < t_best)
    P = pos + d_w * t[..., None]
    chk = ((np.floor(P[..., 0] / 50) + np.floor(P[..., 2] / 50)) % 2 == 0)
    alb = np.where(chk[..., None], [0.55, 0.55, 0.5], [0.12, 0.12, 0.14])
    c = shade(alb, np.broadcast_to([0.0, 1.0, 0.0], P.shape))
    rgb[hit] = c[hit]
    t_best[hit] = t[hit]

    # Rueckwand z = WALL_Z, Streifenmuster
    with np.errstate(divide="ignore", invalid="ignore"):
        t = (WALL_Z - pos[2]) / d_w[..., 2]
    hit = (t > 0) & (t < t_best)
    P = pos + d_w * t[..., None]
    stripe = (np.floor(P[..., 0] / 40) % 2 == 0) ^ (np.floor(P[..., 1] / 120) % 2 == 0)
    alb = np.where(stripe[..., None], [0.6, 0.35, 0.2], [0.25, 0.2, 0.18])
    c = shade(alb, np.broadcast_to([0.0, 0.0, 1.0], P.shape))
    rgb[hit] = c[hit]
    t_best[hit] = t[hit]

    # Kugeln mit Laengengrad-Streifen
    for (cc, r, base) in SPHERES:
        cc = np.array(cc)
        oc = pos - cc
        a = np.einsum("...k,...k->...", d_w, d_w)
        b = 2 * np.einsum("...k,k->...", d_w, oc)
        cq = oc @ oc - r * r
        disc = b * b - 4 * a * cq
        with np.errstate(invalid="ignore"):
            t = (-b - np.sqrt(disc)) / (2 * a)
        hit = (disc > 0) & (t > 0) & (t < t_best)
        P = pos + d_w * t[..., None]
        n = (P - cc) / r
        lon = np.arctan2(n[..., 2], n[..., 0])
        band = (np.floor(lon / (np.pi / 8)) % 2 == 0)
        alb = np.where(band[..., None], np.array(base), np.array(base) * 0.35)
        c = shade(alb, n)
        rgb[hit] = c[hit]
        t_best[hit] = t[hit]

    # t ist die Kamera-Z-Tiefe, weil d_cam.z = -1
    return rgb.astype(np.float32), t_best.astype(np.float32)


def write_exr(path, rgb, depth, cam):
    H, W = depth.shape
    header = {
        "compression": OpenEXR.ZIP_COMPRESSION,
        "type": OpenEXR.scanlineimage,
        "acesImageContainerFlag": 0,
        "camFocal": float(cam["focal"]),
    }
    ch = {
        "R": rgb[..., 0].copy(), "G": rgb[..., 1].copy(), "B": rgb[..., 2].copy(),
        "A": np.zeros((H, W), np.float32),
        "depth.Z": depth.copy(),
    }
    with OpenEXR.File(header, ch) as f:
        f.write(path)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--width", type=int, default=1280)
    ap.add_argument("--height", type=int, default=720)
    ap.add_argument("--frame", type=int, default=210)
    ap.add_argument("--offset", type=int, default=10)
    ap.add_argument("--out", default=os.path.join(os.path.dirname(__file__), "..", "data"))
    a = ap.parse_args()
    os.makedirs(os.path.join(a.out, "exr"), exist_ok=True)
    cams = {}
    for f in range(a.frame - a.offset, a.frame + a.offset + 1):
        cam = camera_for_frame(f, a.frame)
        cams[f] = cam
        rgb, depth = render(cam, a.width, a.height)
        write_exr(os.path.join(a.out, "exr", f"plate.{f:04d}.exr"), rgb, depth, cam)
        print("frame", f, "written")
    with open(os.path.join(a.out, "camera.json"), "w") as fh:
        json.dump({"rotation_order": "xzy", "rotation_unit": "deg", "units": "cm",
                   "frames": {str(k): v for k, v in cams.items()}}, fh, indent=1)


if __name__ == "__main__":
    main()
