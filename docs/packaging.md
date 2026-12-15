# Packaging the Python module (wheels)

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

## CI

`.github/workflows/wheels.yml` builds the five wheels with cibuildwheel (v4.3.5) on a manual run
(`workflow_dispatch`; push and pull request triggers come after its first success), and runs the
Python tests in each. Linux builds run in the manylinux container with vcpkg cloned to
`/opt/vcpkg`.

Status (2026-12-06): the workflow is blocked by GitHub billing on the account (every job fails at
start with "recent account payments have failed or your spending limit needs to be increased").
Until it runs green, only the Linux x86_64 wheel has been built and tested, locally (installed
in a clean venv, the 17 Python tests pass).

License: Apache-2.0 (`LICENSE` and `NOTICE`, `license` in `pyproject.toml`; MIT from 2026-12-06, Apache-2.0 since 2026-12-15). The wheel's page is
`README.md`.

Open: caching the vcpkg binaries between CI runs (not set up: the first runs build everything from
source).
