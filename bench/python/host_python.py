"""Host fuer die Python-Expression.

  numba   : Expression-Text wird zur Laufzeit in eine Funktion eingebettet und von Numba
            (LLVM) zu Maschinencode kompiliert, parallel ueber Zeilen (prange).
  cpython : derselbe Text, reiner CPython-Interpreter (nur auf einem Ausschnitt gemessen,
            dann auf das ganze Bild hochgerechnet).

Aufruf: host_python.py numba|cpython <frame> <offset> <expr.py> <repeats> <out.f32> [threads] [rows]
"""
import json
import math
import os
import sys
import textwrap
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "..", "data")

TEMPLATE = '''
def kernel(seq, cams, f0, frame, offset, out, y_start, y_end):
    height = seq.shape[1]
    width = seq.shape[2]

    def pix(f, c, ix, iy):
        ix = int(ix)
        iy = int(iy)
        if ix < 0:
            ix = 0
        elif ix > width - 1:
            ix = width - 1
        if iy < 0:
            iy = 0
        elif iy > height - 1:
            iy = height - 1
        return float(seq[f - f0, iy, ix, c])

    def cam(f, k):
        return cams[f - f0, k]

    def shade(x, y):
{body}

    for y in prange(y_start, y_end):
        for x in range(width):
            r, g, b, a = shade(x, y)
            out[y, x, 0] = r
            out[y, x, 1] = g
            out[y, x, 2] = b
            out[y, x, 3] = a
'''


def extend_cams(cams):
    """Haengt pro Frame die Rotationsmatrix Kamera->Welt (R = Ry*Rz*Rx, row-major) an: cam(f, 9..17)."""
    ext = np.zeros((len(cams), 18))
    ext[:, :9] = cams
    for i, c in enumerate(cams):
        cx, sx = np.cos(np.radians(c[6])), np.sin(np.radians(c[6]))
        cy, sy = np.cos(np.radians(c[7])), np.sin(np.radians(c[7]))
        cz, sz = np.cos(np.radians(c[8])), np.sin(np.radians(c[8]))
        Rx = np.array([[1, 0, 0], [0, cx, -sx], [0, sx, cx]])
        Ry = np.array([[cy, 0, sy], [0, 1, 0], [-sy, 0, cy]])
        Rz = np.array([[cz, -sz, 0], [sz, cz, 0], [0, 0, 1]])
        ext[i, 9:] = (Ry @ Rz @ Rx).ravel()
    return np.ascontiguousarray(ext)


def load():
    W, H, first, last = map(int, open(os.path.join(DATA, "meta.txt")).read().split())
    F = last - first + 1
    seq = np.fromfile(os.path.join(DATA, "seq.f32"), np.float32).reshape(F, H, W, 4)
    cams = np.fromfile(os.path.join(DATA, "cams.f64"), np.float64).reshape(F, 9)
    return seq, extend_cams(cams), first


def build(src, mode):
    code = TEMPLATE.format(body=textwrap.indent(src, " " * 8))
    ns = {"cos": math.cos, "sin": math.sin, "radians": math.radians, "floor": math.floor,
          "abs": abs, "min": min}
    if mode == "numba":
        import numba
        ns["prange"] = numba.prange
        exec(compile(code, "<user-expression>", "exec"), ns)
        return numba.njit(parallel=True, cache=False)(ns["kernel"])
    ns["prange"] = range
    exec(compile(code, "<user-expression>", "exec"), ns)
    return ns["kernel"]


def require_range(frame, offset, f0, n_frames):
    """pix()/cam() pruefen f nicht (Tempo). Deshalb vorab: [frame-offset, frame+offset] muss in den Daten liegen."""
    if offset < 1 or frame - offset < f0 or frame + offset > f0 + n_frames - 1:
        sys.exit(f"Frames {frame - offset}..{frame + offset} liegen nicht in den Daten "
                 f"({f0}..{f0 + n_frames - 1}). Daten mit gen/generate.py neu erzeugen.")


def main():
    mode, frame, offset, expr, reps, outp = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), \
        sys.argv[4], int(sys.argv[5]), sys.argv[6]
    threads = int(sys.argv[7]) if len(sys.argv) > 7 else os.cpu_count()
    seq, cams, f0 = load()
    require_range(frame, offset, f0, len(seq))
    _, H, W, _ = seq.shape
    out = np.zeros((H, W, 4), np.float32)
    src = open(expr).read()
    kernel = build(src, mode)

    if mode == "numba":
        import numba
        numba.set_num_threads(threads)
        t0 = time.perf_counter()
        kernel(seq, cams, f0, frame, offset, out, 0, 1)  # erzwingt JIT-Kompilierung
        compile_ms = (time.perf_counter() - t0) * 1000
        best = 1e30
        for _ in range(reps):
            t0 = time.perf_counter()
            kernel(seq, cams, f0, frame, offset, out, 0, H)
            best = min(best, (time.perf_counter() - t0) * 1000)
        extrapolated = False
    else:
        threads = 1
        rows = int(sys.argv[8]) if len(sys.argv) > 8 else 8
        y0 = H // 2 - rows // 2  # Ausschnitt aus der Bildmitte
        t0 = time.perf_counter()
        kernel(seq, cams, f0, frame, offset, out, y0, y0 + rows)
        best = (time.perf_counter() - t0) * 1000 * H / rows
        compile_ms = 0.0
        extrapolated = True

    out.tofile(outp)
    print(json.dumps({"engine": f"python_{mode}", "threads": threads, "compile_ms": round(compile_ms, 2),
                      "run_ms": round(best, 2), "extrapolated": extrapolated}))


if __name__ == "__main__":
    main()
