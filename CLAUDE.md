# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project
tech-comper is a node-based VFX compositor (in the style of Nuke) for technical artists. Two priorities drive every design choice:
1. **Speed**: interactive response on large multi-channel plates.
2. **Pixel access**: any pixel of any node's output, at any frame, can be read on demand and processed with user-written math.

Status: early stage. The sections below record the decisions already made. Follow them unless the user says otherwise. If the code and this file disagree, ask, then update this file.

## Stack
- C++20, CMake (≥3.22, presets v3), vcpkg manifest mode (`vcpkg.json`). vcpkg is used automatically when `VCPKG_ROOT` is set. Without it, tests fetch Catch2 v3.7.1 via FetchContent, so the core builds with only a compiler and CMake.
- Heavy dependencies are opt-in vcpkg features (`io`, `color`, `threads`, `jit`, `app`) behind CMake options. Wired up so far: `io` (`TC_ENABLE_IO`, default ON), `jit` (`TC_ENABLE_JIT`, default ON), `threads` (`TC_ENABLE_THREADS`, default ON) and `app` (`TC_BUILD_APP`). Without vcpkg on Ubuntu, `io` needs `libopenimageio-dev` and `libopenexr-dev`, `jit` needs `llvm-14-dev` (any LLVM >= 14 works; the shared libLLVM is linked when available), and `threads` needs `libtbb-dev` (oneTBB >= 2021.5). Without them, configure with `-DTC_ENABLE_IO=OFF` / `-DTC_ENABLE_JIT=OFF` (expressions then run on the interpreter) / `-DTC_ENABLE_THREADS=OFF` (the evaluator renders serially). LLVM is private to `tc_expr` (`jit.cpp` only) and TBB to `tc_render` (`parallel.cpp` only); `TC_HAS_JIT` / `TC_HAS_THREADS` tell code whether they are there. On Ubuntu 22.04 the linker warns that `libtbb.so.2` (TBB 2020, pulled in by OIIO's OpenCV) may conflict with `libtbb.so.12`: the two use different symbol namespaces and coexist; the warning is expected. Wire the others the same way (option → `VCPKG_MANIFEST_FEATURES` in the root `CMakeLists.txt`) when the code needs them.
- GCC 11 must keep working (the current dev machine). That means no `std::format`, `std::expected` or other C++23 library features.
- Platforms: Linux (GCC/Clang), macOS Apple Silicon (Clang, NEON), Windows (MSVC). Keep code portable: no compiler-specific intrinsics outside the SIMD abstraction.
- Libraries: OpenImageIO (I/O), OpenEXR/Imath, OpenColorIO (color), oneTBB (task scheduling), LLVM (ORC JIT for the DSL), Qt 6 (UI), Catch2 v3 (tests and benchmarks). SIMD goes through one abstraction layer (e.g. Highway or xsimd, to be chosen in the first core PR). Kernels never call raw intrinsics directly.
- Later: nanobind Python bindings for pipeline scripting, batch rendering and graph building. Keep the graph API free of Qt so it can be bound.

## Commands
- Configure + build: `cmake --preset dev && cmake --build --preset dev -j` (Debug + ASan/UBSan on GCC/Clang)
- Release build: `cmake --preset release && cmake --build --preset release -j`
- CPU-tuned Release for local benchmarks: preset `release-native` (`TC_NATIVE_ARCH=ON` adds `-march=native`, or `-mcpu=native` where needed; ignored on MSVC). Its binaries only run on the build CPU, so it stays off by default. Benchmarks use this preset (see below). Before/after numbers must come from the same preset. Reprojection benchmark, hoisted, 1 / 12 threads: 0.94 / 0.142 s in `release`, 0.76 / 0.121 s in `release-native`.
- With the Qt app: preset `dev-app` (needs Qt 6 via vcpkg or the system)
- All tests: `ctest --preset dev`
- One test case: `./build/dev/tests/tc_tests "<test name>"`, or by tag, e.g. `"[cache]"`
- Poke the engine by hand: `./build/dev/bin/tc-sample --gain 2 --translate 300,40 400 100`, or `--read plate.####.exr --frame 1001 960 540` (see `--help`). It builds Constant-or-Read → Multiply → Translate from flags and prints pixel values or region stats, with cold vs cached timings. Use `build/release-native/bin/` for meaningful timings. Its smoke tests run under ctest.
- Benchmarks (hidden from ctest): `./build/release-native/tests/tc_tests "[!benchmark]"`. Benchmarks run in `release-native` (build it first: `cmake --preset release-native && cmake --build --preset release-native -j`), never in Debug. Numbers recorded before 2026-11-22's `a3600fd` (earlier commits, `bench/README.md` port section) are plain `release`. A tag filter such as `"[view]"` also selects hidden benchmarks, so exclude them with `"[view]~[!benchmark]"` in Debug.
- `bench/` reprojection cleanup, ported into the engine: `tc_tests "Reprojection cleanup 1280*"` (scene node + native kernel reading through `TileView`, in `tests/reproject_scene.h`). Its output is bit-identical to `bench/out/cpp_native_hoisted.f32` with the rows flipped. This is the target the Expression node must reach. The same kernel in the DSL (`tests/data/reproject.tcx`, run by `nodes::Expression`) is checked bit-identical to it: `tc_tests "Reprojection cleanup written in the DSL*"`. Both backends are checked. `tests/data/reproject_sample.tcx` is the same kernel with the built-in bilinear read (`A(px + 0.5, py + 0.5, f).rgb`), also bit-identical. Interpreter vs JIT vs native: `tc_tests "Reprojection cleanup in the DSL*" --benchmark-samples 10` (release-native). JIT compile time: `tc_tests "Compile time of the reprojection kernel"`.
- DSL tests only: `tc_tests "[expr]"`. Threading tests: `tc_tests "[threads]"`.
- A comma in a Catch2 filter separates test names: match test names that contain commas with a wildcard (`"Reprojection cleanup 1280x720*"`).
- No generator is pinned, so Linux uses Makefiles. On Windows/MSVC the default generator is multi-config, so binaries land under `build/<preset>/tests/<Config>/`.

## Architecture
Modules are layered. Lower layers must never depend on higher ones.

```
core      Types, math, SIMD abstraction, memory pools, hashing, logging
image     Planar float32 image buffers, channel sets, tiles, ROI/bbox, format conversion (OIIO)
graph     Node / Knob (param) model, DAG, serialisation, undo
render    Pull evaluator, tile scheduler (TBB), tile cache
expr      Expression DSL: lexer → parser → AST → typed IR → LLVM ORC JIT kernels
nodes     Built-in dependency-free nodes (Merge, Grade, Transform, Expression, …)
io        Nodes that touch files: Read (OIIO), later Write. OIIO stays private to this module
app       Qt 6 UI: node graph, viewer, property panels, pixel inspector
python    (later) nanobind bindings over graph/render
```

Code lives in `src/tc/<module>/`. Each directory becomes the static library `tc_<module>` (alias `tc::<module>`), created with `tc_add_module()` from `cmake/TcCompileOptions.cmake`. The include root is `src/`, so headers are included as `"tc/<module>/file.h"`. A module with no sources becomes an INTERFACE library. Tests are a single Catch2 binary, `tests/tc_tests`.

Current state: `core`, `image`, `graph`, `render`, `nodes` (Constant, Multiply, Translate, Expression, Splat) and `io` (Read) work end to end. The DSL front end is complete (lexer, parser, sema, SSA IR, analyses). Kernels run as LLVM ORC JIT machine code (scalar, one pixel per iteration), with the reference interpreter as fallback and as the definition of the semantics. The evaluator renders in parallel on oneTBB (tiles, and 16-row strips for ViewNodes) and is synchronous: calls block until the pixels are there; there are no priorities or cancellation yet. There is no knob/param system yet (nodes use plain setters), no Write node, and the app is an empty window.

### Coordinates (Nuke convention, project-wide)
- The origin is the **bottom-left of the format** (the display window), and **y points up**. `(x, y)` means the same thing in `sample`, the DSL and the viewer.
- Files are y-down (EXR/OIIO). Only `io::Read` (and later Write) converts: `file x = x + full_x` and `file y = (full_y + full_height) - 1 - y`. The RoD is the data window converted the same way, and `Read::Header::format` is the display window. Values match `oiiotool` with the rows flipped.
- File channel names are renamed Nuke style in `io::tcChannelName`: `R/G/B/A` → `rgba.red…`, `Z` → `depth.Z`, `layer.R` → `layer.red`, and unlayered unknowns → `other.<name>`.

### io::Read
- Reads pixels through a process-wide OIIO `ImageCache` (thread-safe, autotile 256) from `renderTile`. Headers come from `ImageInput` and are memoised per resolved path.
- The path can contain `####` or `%04d`, which is replaced by the rounded frame number.
- The cache key includes the resolved path plus the file's mtime and size, so a re-rendered file invalidates both our tile cache and the OIIO cache.
- Pixels are currently cached twice (OIIO cache + `TileCache`). Accepted for now.
- Only subimage 0 and mip 0 are read. Multi-part EXR and deep data aren't supported yet.

Adding a node: subclass `tc::graph::Node`, then implement `typeName`, `getRegionOfDefinition`, `hashParams` and `renderTile`. Override `getChannels`, `getRegionsOfInterest`, `getFramesNeeded` and `isIdentity` when the defaults don't fit. A node that reads inputs at data-dependent coordinates (Expression, warps, reprojection) subclasses `tc::graph::ViewNode` instead and implements `renderTileViews(ctx, span<const image::TileView>, out, region)`: it fills only `region` (a strip of rows inside `out`), and the evaluator calls it for several strips of the same tile at once. Example: `ReprojectCleanup` in `tests/reproject_scene.h`. `hashParams` must include **every** parameter, or the cache will serve stale pixels. Add the source file to `src/tc/nodes/CMakeLists.txt`, and add a test that samples pixels across a tile boundary. Render code runs on worker threads: it must not mutate node state (use atomics for test counters), and tests must not use Catch2 assertions inside it (not thread-safe in Catch2 3.7): throw instead.

### Evaluation model: pull, ROI-driven, tiled (as in Natron and Nuke)
- The viewer, a Write node or an API call asks a node for `(frame, ROI, channels, mip level)`.
- Each node implements `getRegionOfDefinition`, `getRegionsOfInterest(outputROI) → per-input ROI`, `isIdentity` (pass the request straight through), and `renderTile`.
- The evaluator walks upstream, works out the tiles needed on each input, schedules missing tiles as TBB tasks, and renders only those.
- Threading (`src/tc/render/evaluator.cpp`, `parallel.{h,cpp}`): the pull is the task graph. `readRegion`/`view` fetch missing tiles with a parallel loop, a render fetches all its (input, frame) reads in parallel (a reprojection's 21 frames x 15 tiles = 315 tasks), and a ViewNode tile renders as `kStripRows` = 16-row strips in parallel into one output buffer, sharing the tile's views. Buffer nodes (cheap per pixel) render whole tiles. Whole-image nodes (Splat) render serially.
  - Each tile renders once: renders in progress sit in a map (tile key, or node key for whole-image nodes); a thread needing one joins it through `tbb::collaborative_call_once` (a preview feature in 2021.5) and helps with its inner loops instead of blocking. Its body runs isolated, so a waiting thread can't steal outer work that waits for the same tile. The cache is re-checked under the map's lock; a render inserts its tiles before leaving the map.
  - Every `parallelFor` runs in an isolated `task_group_context`. With TBB's default, a throw in one loop cancels loops nested inside other items' renders, and a cancelled loop returns normally with items skipped: a tile with holes would be cached. A failed render rethrows to its caller; the next request renders again.
  - `EvaluatorOptions{threads}`: 0 = all logical CPUs (default; 12 beats 6 on heavy kernels), 1 = serial. Results are identical for any thread count (tested bit for bit on the reprojection DSL kernel). Evaluators may share one `TileCache`; public calls may come from several threads. A view of already-cached tiles looks them up on the calling thread (handing cache hits to workers cost ~40 us per 2K view).
- Tiles are a fixed size (`image::kTileSize` = 256), on a grid anchored at pixel (0, 0). Negative coordinates are valid. `renderTile` gets `out` with bounds = tile ∩ RoD, plus one assembled input buffer per input and needed frame that covers exactly that input's ROI. A `ViewNode` gets one zero-copy `TileView` per input and frame instead, over ROI ∩ input RoD.
- Whole-image nodes (`Node::rendersWholeImage()`, e.g. Splat): tiles can't be rendered on their own, so a miss renders the whole RoD in one call (ROIs from `getRegionsOfInterest(ctx, RoD)`) and caches every tile. An evicted tile re-renders the whole image.
- `getFramesNeeded(ctx)` lists the frames each input is read at (default: `ctx.frame`). Inputs arrive flattened in that order. `nodeHash` hashes the upstream at **every** listed frame, so a change at a frame the node reads (e.g. a re-rendered file at frame-1) changes its key.
- Work items for threads are finer than cache tiles. Whole 256² tiles are too coarse for heavy kernels: 720p is only 15 tiles, so 12 threads idle at the end. The reprojection benchmark hands out 16-row strips within each tile (171 → 142 ms on 12 threads). The scheduler does the same: cache and key by tile, schedule by strip.
- Scheduler numbers (release-native, 1280x720 reprojection, scene cached, output re-rendered; 1 / 6 / 12 threads): ReprojectCleanup node 737 / 149 / 124 ms; Expression JIT built-in bilinear read 763 / 150 / 125 ms (6.1x); Expression JIT hand-written bilinear 1043 / 202 / 173 ms. The bench's hand-threaded strips (std::thread, one buffer, no tiles) take 112 ms at 12 threads, so the scheduler costs ~11% there.
- Cheap nodes are memory-bound, not scheduler-bound: a cold full 2K Constant -> Multiply takes 24 / 22 / 27 ms at 1 / 6 / 12 threads. Constant tiles alone don't scale (4 ms, alloc + zero + fill at ~10 GB/s); Multiply tiles go 19.5 -> 8.9 ms at 6 threads and back to 12 ms at 12 (SMT threads share the bandwidth); the result buffer is allocated and zeroed serially. Next steps when it matters: a tile buffer pool, not zeroing buffers that tiles fully overwrite, fusing cheap per-pixel nodes.
- Known costs to fix as the engine matures: `readRegion` allocates, zeroes and copies tiles into a new buffer (a warm full 2K RGBA read takes about 9 ms in release-native with threads, 11.5 ms on one; this blocks multi-frame DSL kernels, see Pixel access). `nodeHash` is recomputed recursively on every request.

### Tile cache
- Key = hash(node type + knob values at frame + input keys, recursively + frame + channel + mip + tile coords). A key changes whenever anything upstream changes, so invalidation happens automatically.
- An in-memory LRU with a configurable byte budget. A disk tier comes later. Entries are refcounted so a tile being read is never evicted.
- Look-ahead and playback caching (OpenRV/xStudio style): a background prefetch fills the frames around the playhead, at lower priority than interactive requests.

### Pixel access
- `sample(node, frame, x, y, channel)`, `readRegion(...)` and `view(...)` go through the same pull path, so a lookup is always valid and cached. There is no separate "debug" code path.
- The DSL can read any input at any coordinate and any frame (e.g. `A(x+1, y, frame-1).r`). The DSL compiler must work out a conservative ROI for each input from the expression, and fall back to the full RoD when it can't prove a bound.
- The full-RoD fallback is the common case for data-dependent lookups (reprojection, warps through motion or depth). One frame reprojected from ±10 neighbours needs ~300 MB at 720p RGBA+Z, and GBs at 4K multichannel. The cache budget and prefetch must handle that.
- Copying input tiles is too slow for these kernels: a warm 2K `readRegion` takes ~15 ms, so 20 frames take ~285 ms, more than the kernel itself (~90 ms). `Evaluator::view(node, ctx, roi)` returns an `image::TileView` instead: it pins the cached tiles (no eviction while alive) and reads them in place. Getting 20 2K frames takes ~0.1 ms. Reads cost ~1.4× a flat `ImageBuffer::at` (finding the tile on every read; `pixel(x, y)` finds it once for all channels). Net, it beats copy-then-read even for coherent full-frame gathers. Numbers: `tc_tests "Multi-frame gather*"`. `ViewNode`s get their inputs this way.
- Out-of-range reads (coordinates or frames) are safe by construction, with a defined edge mode (black or clamp). Check bounds per tile where possible, not per sample.

### Expression DSL (JIT)
- Pipeline: source → AST → typed SSA IR (owned by the project) → LLVM IR → ORC JIT → native function `void kernel(TileCtx*)`.
- Keep the IR independent of LLVM so an interpreter backend (for debugging and fallback) stays possible.
- Vectorise across pixels (SPMD style, as OSL/ISPC do). Planar float32 layout makes loads contiguous.
- Cache compiled kernels by the exact source + host interface (uniform declarations, input count): a string key, not a hash, since a collision would run the wrong kernel. The channel layout is not part of the key: channel names resolve to indices per call (`KernelCall`), so one kernel serves any layout.
- Error messages report source line and column. Artists will read them.

#### Language and implementation (v0, `src/tc/expr/`)
- C/GLSL-like syntax (chosen 2026-11-23). Types: `bool int float double`, `vec2-4`/`dvec2-4`, `mat3`/`dmat3` (row-major: `mat3(r0, r1, r2)` takes rows, `M * v` is the math product). No user functions, local arrays or structs yet.
- Implicit conversions only widen (int -> float -> double, vecN -> dvecN). Narrowing needs a constructor (`float(d)`, `int(px)`, `vec4(dv, a)`). Real literals are untyped until they meet a typed operand: `d > 0.0` compares doubles; alone or next to an int they're float.
- Statements: `let` and typed declarations (initialiser required), `= += -= *= /=`, `++/--`, `if/else`, `for`, `while`, `break`, `continue`, `return`. Every path must return the rgba `vec4`. Conditions must be bool.
- Built-ins: `x y frame width height` (ints; `frame` = rounded render frame, `width/height` = input A's RoD size). Functions: `sin cos tan sqrt exp log floor ceil abs atan2 pow min max clamp dot cross length normalize transpose`.
- Inputs `A, B, …`: `A(ix, iy[, f]).rgb` with int positions/frames reads the exact pixel; channels are 1-4 of `r g b a` in any order, or `.layer.chan` (`.depth.Z`).
- Filtered reads (chosen 2026-11-23): real positions mean `A(px, py[, f][, filter])`, default `bilinear`. Pixel centres at `i + 0.5` (Nuke), so `A(float(x) + 0.5, float(y) + 0.5)` is the pixel for interpolating filters. Double if either position is double, else float. Filters (Nuke names): `impulse`, `bilinear`, cubics `cubic keys simon rifman mitchell parzen notch` (B, C as in Nuke; 4x4 taps), windowed sincs `lanczos4 lanczos6 sinc4` (Lanczos a = 2, 3, 4; normalised; `sinc4` = Lanczos a=4, unverified against Nuke). Every tap clamps to the edge. The weights and the separable accumulation order are spelled out in `filters.h` and are part of the language. Host uniforms (scalars or fixed arrays `camR[i]`) come from the node (`declareUniform`/`setUniform`).
- Defined behaviour everywhere (the JIT must match): positions clamp to the input's edge; frames the node didn't load and missing channels read 0; array indices clamp; int division/modulo by 0 give 0, int overflow wraps, real -> int saturates (NaN -> 0).
- Pipeline: `compile()` = `parse` -> `check` (sema inserts every conversion as an explicit node) -> `lower` (Braun et al. SSA, constants pooled in the entry block, DCE, blocks in RPO) -> `analyzeUniformity` + `analyzeAccess` -> `prepareInterpreter`. Evaluation order follows the source exactly ((a + b) + c, `t += v` is `t = t + v`, matrix rows sum left to right), which is why the reprojection kernel matches C++ bit for bit. Keep that in the JIT (no reassociation, no fast-math).
- Uniform/varying: loop-header phis stay uniform under varying `continue`/`break`; values leaving a loop with a varying exit become varying. Uniform entry-block code runs once per call (the prologue, in both backends). Hoisting loop-dependent uniforms (per-frame camera math) into per-call tables is not done yet.
- Access analysis: reads at `x + c`, `y + c`, `frame + c` give exact ROIs/frames; anything else falls back to the input's RoD and the node's frame window (`setFrameWindow`), with a compile warning if no window is set.
- Interpreter speed (release-native, reprojection 320x180, 20 samples/pixel, 1 thread): 1.01 s vs 48 ms native, ~21x. At 1280x720 that is ~16 s, about ExprTk's level: fine as a reference, not for artists.

#### Splat kernels (`nodes::Splat`, scatter)
- Some jobs have no inverse mapping (forward warps by motion or depth, point renders): a Splat kernel runs per **source** pixel (input A's RoD) and writes with the statement `splat(px, py, value[, weight][, filter])`: real positions (centres at i + 0.5), a `vec4`/`dvec4` value, weight default 1, footprint `impulse | bilinear` (default) `| parzen` (negative-lobe filters rejected). `return;` stops early; no return value. Kernels that have a closed-form inverse (lens/projection conversions) are gathers: use the Expression node with filtered reads instead.
- Output: input A's RoD, channels rgba + `splat.weight` (summed weight; 0 = hole). Mode Normalized (default): Σ(w·v)/Σw where Σw != 0, else 0; Additive: Σ(w·v). Hashed with the source and uniforms.
- Semantics (both backends, bit for bit): per tap `w = wx_i * wy_j` in the positions' type, `wd = double(w) * weight`, `acc[c] += wd * value[c]`, `acc[w] += wd`; taps j-major then i; source pixels row-major; splats in program order; double accumulators; taps outside the output dropped; NaN/inf positions dropped. A threaded version must replay this order (tile-binned records reduced in source order) so results never depend on thread count.
- `splat` is the language's first side effect: DCE keeps `Op::Splat` as a root and uniformity marks it varying, so it never moves into the once-per-call prologue.
- Depth test (soft z-buffer, chosen 2026-11-23): `splat(px, py, z, value[, weight][, filter])`, a number in the third position is depth, smaller = nearer; NaN/inf z drops the splat. A kernel with any depth splat runs twice: pass 0 sets `zNear = min(zNear, z)` on every footprint tap with w > 0 (whole footprint, so background can't leak through a stretched foreground); pass 1 accumulates a depth splat's tap only if `z <= zNear + tol * |zNear|` (relative, node knob `setDepthTolerance`, default 2%). Splats without depth skip pass 0 and always accumulate. Output channel `splat.depth` = zNear (+inf where none).
- Measured on the reprojection scene (320x180, forward warp 1 / 5 frames ahead): clearly wrong pixels (mean rgb error > 0.1) 6.9% -> 6.0% / 6.7% -> 5.4% with the default 2% (1%: 5.5% / 5.5%); coverage unchanged. Mean error over covered pixels: no test 0.0175 / 0.0181; tol 1% 0.0188 / 0.0193; 2% 0.0163 / 0.0170; 3-10% ~0.0176 / ~0.0164. Tight tolerances reject same-surface splats on grazing surfaces (the floor), so fewer samples blend and edges alias; 2% was the best balance here, so it is the default (changed from 1% on 2026-11-23). Most remaining error is texture-edge resampling, which no depth test fixes. A slope-aware tolerance would be the next refinement.
- Numbers (release-native, 1 thread): forward warp of the 1280x720 reprojection scene into the next frame (`tests/data/forward_warp.tcx`, bilinear): JIT 84-88 ms, interpreter 528-538 ms, whole-image render included. Depth-tested (`forward_warp_depth.tcx`, 2 passes): JIT 117 ms (+34%), interpreter 1.01 s (+91%). Coverage of the next frame 97%, mean error 0.017 (320x180 test; errors mostly where surfaces overlap).

#### JIT (`src/tc/expr/jit.cpp`, the only file that sees LLVM)
- Calling convention: `void kernel(const KernelArgs*)` (`kernel_args.h`, fixed layout, `static_assert`ed). `KernelCall` builds the args once per call: typed uniforms, per input a frame -> view table and `TileView::Desc` per view, per sample site the channel indices, the output planes. The interpreter runs on the same `KernelArgs` and the same lookup (`sampleInput`), so its tests check the generated algorithm.
- Codegen: prologue (uniform entry code) then y/x pixel loops around the IR blocks. One LLVM scalar per component. Samples are inline: a branch-free frame -> view -> descriptor prefix (absent things select a zero block), so reads at the same frame share it through GVN, then the pixel fetch. All loads are `!invariant.load`; the args pointer is `noalias`.
- Bit-identical to the interpreter, by construction: same operation order, no fast-math, `FPOpFusion::Strict`, C++ comparison rules, `llvm.fptosi.sat` for `int()`, guarded int division, GLSL-order min/max/clamp selects, libm math. `interpreter.cpp` is compiled with `-ffp-contract=off` so GCC can't fuse its arithmetic either. Every interpreter test also runs the JIT and compares bits; do the same for any new operation.
- One `LLJIT` per process for the host CPU; pass pipeline O1, backend default: O2/O3 measured no faster on the reprojection kernel and compiled slower (68 / 75 ms vs 49 ms). Supports LLVM 14 to current through small `#if LLVM_VERSION_MAJOR` shims.
- `compile()` JIT-compiles by default (`CompileOptions::jit`); a JIT failure becomes a warning and the interpreter runs. `execute(program, ctx, box, out, Backend)` picks the backend; `nodes::Expression::setBackend` for tests and benchmarks.
- Filtered reads: weights inline (`filterWeightsIR`, mirroring `filterWeights`); when the footprint lies inside the view and one tile, taps are direct loads at `base + j * stride + i`; otherwise (seams, edges) the JIT calls the reference `sampleFiltered` through a `KernelArgs` function pointer. Calls out of JIT code are expensive (all XMM registers are caller-saved): the call-only version ran the reprojection in 100 ms vs 47 ms inline.
- Code that defines the DSL's arithmetic (`filterWeights`, the interpreter) must not be an inline function in a header: every including file compiles its own copy with its own flags, and the linker keeps one arbitrary copy (in release-native that was a test's FMA-contracted one, which broke bit identity). Define it in a `tc_expr` source file (`-ffp-contract=off`).
- Numbers (release-native, Ryzen 5 5500U, LLVM 14, 1 thread): reprojection 320x180: hand-written C++ 47 ms; JIT with the built-in bilinear read 47 ms (1.0x); JIT with hand-written DSL bilinear 63-65 ms (~1.37x); interpreter 1.0 s. 1280x720: C++ 0.74 s, JIT built-in 0.76 s (1.04x), JIT hand-written 1.04 s. Per 1M filtered `.rgb` reads: exact 9.8 ms, impulse 11.2, bilinear 16.8, cubic/mitchell 38, lanczos4 94, lanczos6 171, sinc4 248 (the sincs are dominated by libm `sin`, 2 per tap per axis: a candidate for the next optimisation). Compile: 49 ms for a new kernel (front end 0.23 ms), 0.24 ms from the cache. The saturating `int()` costs ~2%; where the rest of the hand-written kernel's gap goes is unmeasured (no profiler access on the dev machine yet: needs `perf` and `kernel.perf_event_paranoid` <= 2); per-tap lookups are the likely part, which the built-in read removes.
- The findings below come from `bench/` (reprojection cleanup, 1280×720, 20 samples/pixel, Ryzen 5 5500U; see `bench/README.md`):
  - **JIT is mandatory.** An AST interpreter (ExprTk) was ~30× slower than native code, and CPython ~500×. The interpreter backend is for debugging and as a reference only, never the path artists rely on. Python never runs per-pixel code.
  - **Compile latency is a first-class budget.** Target tens of ms per kernel. Numba ran fast but took ~9 s to compile, which no interactive tool can accept. LuaJIT compiled in <1 ms and ran within 1.3× of native. Use a lean pass pipeline, the kernel cache, and optionally run the interpreter while the JIT compiles in the background.
  - **Uniform/varying analysis (OSL style).** Compute values that depend only on frame, knobs, camera or constants once per tile/frame, outside the pixel loop. This gave 1.9–2.6×. Ship `mat3`/`mat4`, camera access and `project`/`unproject` builtins so artists don't hand-write trig.
  - LLVM output can beat our hand-written C++ (Numba 0.50 s vs GCC 11 native 0.65 s). An Expression node can match built-in nodes.
  - Scaling was ~6× on 6 cores / 12 threads. Plan for physical cores, not SMT.
  - Storage stays float32. Math defaults to float, but the DSL must allow `double` (at least for uniforms such as camera matrices): world-space positions in cm combined with tight depth tests may need it.
  - SPMD gains for branchy, gather-heavy kernels are unmeasured (the bench ran scalar code). Measure them before relying on them.

### Images
- Internal format: float32, planar, one buffer per named channel (`rgba.red`, `depth.Z`, `motion.u`, AOVs …), following EXR layer naming.
- Convert to and from file formats only in Read/Write (OIIO). Color management goes through OCIO in Read, Write and the viewer.

## Conventions
- Performance is a feature. Any change to the hot paths (kernels, evaluator, cache) needs a Catch2 `BENCHMARK` and a before/after Release number in the PR.
- No heap allocation and no virtual calls inside per-pixel loops. Use per-tile dispatch.
- Nodes are deterministic and side-effect free given (knobs, inputs, frame). The cache depends on this.
- The graph, render and expr modules must not include Qt headers.
- Namespace `tc::<module>`. Files `snake_case.{h,cpp}`. Types `PascalCase`, functions `camelCase`.
- Image comparison tests use per-channel tolerances. Store small reference EXRs under `tests/data/`.

## Reference projects (study, don't copy code; check licences)
- **Natron** (GPL): OpenFX-style node API, RoD/RoI/isIdentity, tiled rendering, hash-keyed image cache with memory + disk tiers.
- **OpenRV** (Apache-2.0): IPCore node graph that evaluates into an image tree, look-ahead frame caching for playback, OCIO in the viewer.
- **xStudio** (Apache-2.0): actor-based (CAF) concurrency, separate reader/cache/playhead actors, background media prefetch.
