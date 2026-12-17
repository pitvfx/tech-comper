# Release packages' smoke test of the bundled Python (CI): run as the app's startup script,
#   TC_STARTUP=packaging/python_check.py TC_PY_PACKAGE=<package folder> TC_PY_CHECK=<result file> <app>
# It checks that the standard library comes from inside the package (an AppImage's $APPDIR, else
# TC_PY_PACKAGE), that compiled standard modules load, and that tech_comper works, writes "ok"
# (or the traceback) to TC_PY_CHECK and ends the app.
import os
import sys
import traceback

out = os.environ["TC_PY_CHECK"]
try:
    import ctypes, json, sqlite3, ssl, zlib  # noqa: F401  (compiled modules of the stdlib)
    import tech_comper as tc

    root = os.path.realpath(os.environ.get("APPDIR") or os.environ["TC_PY_PACKAGE"])
    stdlib = os.path.realpath(os.path.dirname(os.__file__))
    if not stdlib.startswith(root + os.sep):
        raise RuntimeError(f"the standard library {stdlib} is not inside the package {root}")
    g = tc.Graph()
    n = g.expression("out = vec4(0.25);")
    n.format = (0, 0, 8, 8)
    v = tc.Renderer(threads=1).sample(n, 1, 3, 3, "rgba.red")
    if v != 0.25:
        raise RuntimeError(f"rendered {v}, expected 0.25")
    with open(out, "w") as f:
        f.write(f"ok\nPython {sys.version.split()[0]}\nprefix {sys.prefix}\nstdlib {stdlib}\n")
    code = 0
except BaseException:
    with open(out, "w") as f:
        f.write(traceback.format_exc())
    code = 1
os._exit(code)
