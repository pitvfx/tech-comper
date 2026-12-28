# Packaging

## The app (2026-12-15)

`.github/workflows/ci.yml` builds and tests on every push to main and every pull request, on
Linux x86_64 (Ubuntu 22.04's packages plus `scripts/build-ocio.sh`), Windows x86_64 and macOS
arm64 (vcpkg dependencies with the triplets below, static; Qt 6.8 from Qt's binaries through
`install-qt-action`, `-DTC_VCPKG_QT=OFF`). The vcpkg binaries are cached between runs
(`VCPKG_BINARY_SOURCES` files cache, saved right after a configure that succeeded, so a failing
build still keeps them; never after a cancelled or failed configure, whose partial cache would stay
under the final key: GitHub never replaces a cache entry).

On a tag `v*` (and manual runs) it also packages the app:

| Package | Built on | Contents |
|---|---|---|
| `tech-comper-<tag>-x86_64.AppImage` | Ubuntu 22.04 (glibc 2.35: runs on 22.04 and newer) | `linuxdeploy` with its Qt plugin; the app, `tc-render`, `tc-sample`, the starter macros |
| `tech-comper-<tag>-windows-x86_64.zip` | Windows Server 2022 | `bin/` with the app (`windeployqt`, the MSVC runtime), `tc-render`, `tc-sample`; `share/tech-comper/macros` |
| `tech-comper-<tag>-macos-arm64.zip` | macOS 15, deployment target 14.0 | `tech-comper.app` (`macdeployqt`, ad-hoc signed, not notarised), `bin/` with the tools |

and for tags publishes them as a GitHub pre-release with `docs/release-notes.md` as its notes.
`cmake --install` lays them out (root CMakeLists: `bin/`, `share/tech-comper/macros`, the macOS
bundle with the macros in `Contents/share/...`, `share/doc/tech-comper` with the licence).

The packaged apps embed their own Python (the Script Editor, Run file, the startup script),
CPython 3.13 (the VFX Reference Platform's for CY2027) from
[python-build-standalone](https://github.com/astral-sh/python-build-standalone)'s `install_only`
builds, pinned in `ci.yml` (`PBS_TAG`, `PBS_PYTHON` and a SHA-256 per platform). CI downloads it,
builds the app against it (`-DPython_EXECUTABLE=...`) and installs it into the package with
`-DTC_BUNDLE_PYTHON=ON`:

| Platform | Library | Standard library |
|---|---|---|
| Linux (AppImage, prefix `/usr`) | `lib/libpython3.13.so*` | `lib/python3.13` |
| macOS | `tech-comper.app/Contents/lib/libpython3.13.dylib` (install name `@rpath/...`, set in CI) | `Contents/lib/python3.13` |
| Windows | `bin/python313.dll`, `bin/python3.dll` | `bin/Lib`, `bin/DLLs` |

The stdlib's tests, tkinter, idlelib, turtledemo, `__pycache__` and `config-*` (the static
library) are left out. The marker file `share/tech-comper/python-bundled` tells the app
(`python_console.cpp`, `bundledHome`) to give Python that home explicitly, so it wins over a
`$PYTHONHOME` naming another Python; `PYTHONPATH` and the user's site-packages
(`~/.local/lib/python3.13/site-packages`) still apply, so packages built for CPython 3.13 can be
added. Without the marker (builds run in place) Python finds its own home as before. Each package
job runs `packaging/python_check.py` as the startup script: the standard library must come from
inside the package, compiled stdlib modules (ssl, sqlite3, ctypes) must load and `tech_comper`
must render a pixel. A new Python: change `PBS_TAG` / `PBS_PYTHON` and the three checksums
(the release's `SHA256SUMS`).

A release: bump `project(VERSION)` and `TC_VERSION_LABEL` in CMakeLists.txt, `vcpkg.json`,
`pyproject.toml` (PEP 440: `0.2.0b1`), update `docs/release-notes.md`, then tag
`v<label>` (`v0.2.0-beta.1`) and push the tag.

# The Python module (wheels)

The `tech_comper` module ships as wheels built with scikit-build-core (`pyproject.toml`). Each
wheel is one stable-ABI (abi3) binary, so it works on CPython 3.12 and every newer Python.

## Platforms (decided 2026-12-04)

| Platform | Runner | Triplet (`vcpkg-triplets/`) |
|---|---|---|
| Linux x86_64 | ubuntu-latest (manylinux_2_28) | tc-x64-linux-release |
| Linux arm64 | ubuntu-24.04-arm (manylinux_2_28) | tc-arm64-linux-release |
| Windows x86_64 | windows-latest | tc-x64-windows-release |
| macOS arm64 (macOS 14+) | macos-15 | tc-arm64-osx-release |
| macOS x86_64 (macOS 14+) | macos-15-intel | tc-x64-osx-release |

macOS 14 is the floor for both macOS wheels. Apple's libc++ had no floating-point `std::from_chars` below macOS 15 (the build failed at 14.0 in CI, 2026-12-06); the code now parses doubles with `strtod` (`tc::core::parseDouble`), so the floor may be lower. It stays 14.0 until a CI run proves another floor works.

Python: CPython 3.12 and newer. Older versions are not in the wheels (an abi3 binary fails to
load on 3.9 with `undefined symbol: Py_Version`, tested). Building from source with CMake still
supports Python 3.9+.

## Dependencies

All dependencies come from vcpkg (manifest mode, `vcpkg.json`), built static and release-only.
The root CMake turns on the `io`, `jit`, `threads` and `color` features. The module's only
shared libraries are the C++ runtime and glibc on Linux (checked with `ldd`).

- `builtin-baseline` pins the vcpkg ports; OpenColorIO is pinned to 2.4.2 (the ACES 1.3 config).
- LLVM is built with the x86 backend (AArch64 on arm64 and macOS) and nothing else.
- Dependency builds are slow (LLVM and OpenImageIO take most of the time) and large: a build
  tree can take 20 GB. vcpkg removes each package's build tree after its build
  (`VCPKG_INSTALL_OPTIONS=--clean-buildtrees-after-build`).

## Build a wheel locally (Linux)

```
git clone https://github.com/microsoft/vcpkg ~/vcpkg && ~/vcpkg/bootstrap-vcpkg.sh -disableMetrics
cd ~/vcpkg && git checkout <builtin-baseline from vcpkg.json>   # full clone, not --depth 1
cd <repo>
export VCPKG_ROOT=~/vcpkg
export CMAKE_ARGS="-DVCPKG_OVERLAY_TRIPLETS=$PWD/vcpkg-triplets -DVCPKG_TARGET_TRIPLET=tc-x64-linux-release"
python -m build --wheel --outdir dist .     # the venv needs scikit-build-core and build
```

The wheel is `dist/tech_comper-*-cp312-abi3-linux_x86_64.whl`. Install it into a venv and run
`python -m unittest discover -s tests/python -p "test_*.py"` from the repository.

## Icons (2026-12-18)

The app icon is drawn by `packaging/linux/icon.tcx` (a tech-comper script) at any size. `packaging/icons.py`
renders it at 16 to 1024 pixels and writes `packaging/windows/tech-comper.ico` (the exe's icon, through
`packaging/windows/tech-comper.rc`), `packaging/macos/tech-comper.icns` (the bundle's, `MACOSX_BUNDLE_ICON_FILE`)
and `packaging/linux/tech-comper.png` (256 pixels). On Linux the desktop entry and the 256-pixel PNG are
installed to `share/applications` and `share/icons/hicolor/256x256/apps`. Rerun the script after changing
the icon script and commit the results.

## CI

`.github/workflows/wheels.yml` builds the five wheels with cibuildwheel (v4.3.5) on a manual run
(`workflow_dispatch`; push and pull request triggers come after its first success), and runs the
Python tests in each. Linux builds run in the manylinux container with vcpkg cloned to
`/opt/vcpkg`.

Status (2026-12-28): the first CI run (2026-12-17, after the repository went public) built and
tested the Linux x86_64, Linux arm64 and macOS arm64 wheels; Windows failed to compile (the
`PyInit_tech_comper` linkage, fixed since) and macOS x86_64 failed the Ctrl+C test's fixed 3 s
bound (that runner took 26 s to stop: the bound now scales with the time of one tile).

License: Apache-2.0 (`LICENSE` and `NOTICE`, `license` in `pyproject.toml`; MIT from 2026-12-06, Apache-2.0 since 2026-12-15). The wheel's page is
`README.md`.

vcpkg's binary packages are cached per triplet (`wheels-vcpkg-<triplet>-<run id>`, the newest
restored). Linux builds run in the manylinux container, which sees the runner's `vcpkg-cache`
folder as `/vcpkg-cache` (`CIBW_CONTAINER_ENGINE`). A run saves the cache when it built new
packages, also when it failed later (each package's archive is written whole), never when
cancelled.
