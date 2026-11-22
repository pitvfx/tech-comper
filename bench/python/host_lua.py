"""Host fuer die Lua-Expression, ausgefuehrt mit LuaJIT (Tracing-JIT) ueber lupa.

Bilddaten werden ohne Kopie per FFI-Zeiger an Lua uebergeben. Fuer mehrere Threads bekommt
jeder Thread einen eigenen LuaJIT-State und einen Zeilenbereich (lupa gibt den GIL frei).

Aufruf: host_lua.py <frame> <offset> <expr.lua> <repeats> <out.f32> [threads]
"""
import json
import os
import sys
import threading
import time

import numpy as np
from lupa import luajit21

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "..", "data")

TEMPLATE = '''
local ffi = require("ffi")
local floor, min, abs = math.floor, math.min, math.abs
local cos, sin, rad = math.cos, math.sin, math.rad
return function(seq_addr, cams_addr, out_addr, W, H, f0, frame, offset, y_start, y_end)
  local seq  = ffi.cast("float*",  seq_addr)
  local cams = ffi.cast("double*", cams_addr)
  local out  = ffi.cast("float*",  out_addr)
  local width, height = W, H

  local function pix(f, c, ix, iy)
    if ix < 0 then ix = 0 elseif ix > W - 1 then ix = W - 1 end
    if iy < 0 then iy = 0 elseif iy > H - 1 then iy = H - 1 end
    return seq[(((f - f0) * H + iy) * W + ix) * 4 + c]
  end
  local function cam(f, k) return cams[(f - f0) * 18 + k] end

  local function shade(x, y)
{body}
  end

  for y = y_start, y_end - 1 do
    for x = 0, W - 1 do
      local r, g, b, a = shade(x, y)
      local o = (y * W + x) * 4
      out[o] = r; out[o + 1] = g; out[o + 2] = b; out[o + 3] = a
    end
  end
end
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


def require_range(frame, offset, f0, n_frames):
    """pix()/cam() pruefen f nicht (Tempo). Deshalb vorab: [frame-offset, frame+offset] muss in den Daten liegen."""
    if offset < 1 or frame - offset < f0 or frame + offset > f0 + n_frames - 1:
        sys.exit(f"Frames {frame - offset}..{frame + offset} liegen nicht in den Daten "
                 f"({f0}..{f0 + n_frames - 1}). Daten mit gen/generate.py neu erzeugen.")


def main():
    frame, offset, expr, reps, outp = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3], \
        int(sys.argv[4]), sys.argv[5]
    threads = int(sys.argv[6]) if len(sys.argv) > 6 else os.cpu_count()
    seq, cams, f0 = load()
    require_range(frame, offset, f0, len(seq))
    _, H, W, _ = seq.shape
    out = np.zeros((H, W, 4), np.float32)
    src = TEMPLATE.replace("{body}", open(expr).read())

    t0 = time.perf_counter()
    fns = [luajit21.LuaRuntime().execute(src) for _ in range(threads)]
    compile_ms = (time.perf_counter() - t0) * 1000 / threads

    args = (seq.ctypes.data, cams.ctypes.data, out.ctypes.data, W, H, f0, frame, offset)
    bounds = [(H * i // threads, H * (i + 1) // threads) for i in range(threads)]
    best = 1e30
    for _ in range(reps):
        t0 = time.perf_counter()
        ts = [threading.Thread(target=fns[i], args=args + bounds[i]) for i in range(threads)]
        for t in ts:
            t.start()
        for t in ts:
            t.join()
        best = min(best, (time.perf_counter() - t0) * 1000)

    out.tofile(outp)
    print(json.dumps({"engine": "luajit", "threads": threads, "compile_ms": round(compile_ms, 2),
                      "run_ms": round(best, 2)}))


if __name__ == "__main__":
    main()
