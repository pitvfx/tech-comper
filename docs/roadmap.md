# Roadmap

Open work. Measurements and decisions so far are in CLAUDE.md. Saved 2026-11-24, when the UI
work started.

## Next, in this order (the user's choice, 2026-11-25)
1. Done 2026-11-25: the viewer renders only what's visible, zoomed out every step-th pixel
   (exact samples). Knob edit, 1080p fitted: blur9 76 -> 24 ms; 4K fitted: 595 -> 56 ms.
2. Done 2026-11-25: neighbourhood reads. Range analysis (loops over constants and knobs) gives
   exact ROIs, and the JIT reads proven sites from padded per-call windows: 9x9 blur at 1080p
   80 -> 20 ms on 12 threads (360 -> 137 on 1).
3. Done 2026-11-25: script editor help: syntax highlighting, live checks with underlined
   errors (messages as tooltips), completion with function signatures.
4. Language: done 2026-11-25 (user functions, camera helpers, optional inputs, input arrays).
5. Background rendering with cancellation (needs evaluator support).
6. Pipeline: undo with stable node IDs, OCIO, Python bindings.

The sections below hold everything open, in no fixed order.

## Language
- Done 2026-11-25: `lerp`/`mix`, `smoothstep`, `step`, `fract`, `sign`, `mod`; Expression output
  clamps (black, white, alpha on by default).
- Done 2026-11-25: camera helpers (`param camera cam;`, `project`, `unproject`, `rotation` in
  Nuke's rotation orders, `cam@(f)`, .chan keys). Later for cameras: `mat4` / `dmat4` (matrices
  pasted from Nuke), project onto the format rather than the RoD (overscan), window
  translate/scale, vertical or fill film fit, lens distortion.
- `write()` into any channel (scatter motion vectors, AOVs); needs a syntax decision.
- Param UI hints beyond range and label (done): tooltip, hidden, colour pickers for vec3/vec4.
- Done 2026-11-25: `random(...)`, `noise(p[, seed])`, `fbm(p, octaves[, seed])` (deterministic
  everywhere). Later: cellular/Worley noise, curl noise, noise inlined in the JIT.
- Done 2026-11-25: optional inputs (`optional input matte;`, `connected(matte)`; plain inputs are
  required) and input arrays (`input plates[];`, `plates[i](x, y)`, `plates.length`; a port per
  connection). Later: several input arrays, or one not declared last; an array element's own
  default when unconnected.
- User functions, later: `out` / `inout` parameters, array parameters.
- Knob expressions and links (`gain = other.gain * 2`).

## Speed
- Done 2026-11-24: release app build, parallel viewer display, plane memory pool (huge pages,
  reuse), no clearing of fully written outputs, superseded tiles dropped, Read rechecks files at
  most every 500 ms, JIT at O3. Knob edit -> image at 1080p: 45 -> 8.5 ms (gain script).
- Maximum read range for variable-radius gathers (depth defocus, blur by a matte or along
  motion vectors; discussed 2026-11-25): a radius from the image leaves reads unproven, so the
  node requests its whole input and reads take the slow path (float-knob 9x9 blur: 348 ms vs
  127 proven, 1 thread). Plan A (preferred, no new syntax): the range analysis learns that
  `min(v, K)` is at most K whatever v is (and max, clamp), and that inside a loop body
  `j <= r` holds, so `int r = min(int(coc), maxSize)` bounds the reads; windows and exact ROIs
  then apply. Plan B, for shapes the analysis can't follow: a declared maximum on the input
  (`input plate max 20;`, reads beyond it clamp). Measure first with a depth defocus at 1:1
  and fitted. Filtered (real-position) reads would get only the ROI until they get windows.
- Neighbourhood reads, next: SIMD across x for windowed reads (the strict addition order makes
  scalar code latency-bound: 9x9 blur 137 ms on 1 thread vs a 120 ms scalar bound); windows for
  filtered reads with bounded footprints; ranges for loops whose counter changes in the body.
- Background rendering with cancellation (also in UI): heavy scripts shouldn't block knob drags.
- Per-frame hoisting: compute values that depend only on the frame loop counter and uniforms
  (camera math inside `for (f ...)`) once per call, not per pixel.
- Flat-frame caching for read-heavy scripts: measured target 1.55x on the reprojection
  (tiled reads 729 ms vs flat frames 469 ms, scalar, 1 thread); costs memory.
- Prefetch the next frames (playback, renders) at lower priority than interactive requests.
- Scatter: overlap one chunk's replay with the next chunk's recording; record from JIT code
  without the call.
- SIMD (8-wide SPMD JIT): deferred; ~1.1x on read-heavy kernels. Revisit for math-heavy float
  kernels together with own vectorised math (own sin 8-wide 0.86 ns vs libm sinf 3.0 ns).
- Reads: a request for a few tiles reads the whole frame (fine for renders, revisit for an
  interactive viewer on large plates); `--threads 1` reads decompress on that one thread.

## Pipeline
- Undo (scene save/load done: `.tcs` JSON). Comes with stable node IDs (decided 2026-11-24):
  a random 64-bit ID per node, written as hex, made once and kept through renames and
  save/load. Undo steps, later knob links and node references use the ID; the name stays a free
  label. The `.tcs` keeps connections by name (readable, editable by hand) and saves `"id"` next
  to each node; `tc-render --node` takes a name or an ID. Until then a rename breaks only
  references from outside the file (`--node`).
- Python bindings (nanobind) over graph/render.
- OCIO in Read, Write and the viewer.
- Multi-part EXR, deep data.

## UI (started 2026-11-24)
- Done: node graph editor, properties panel (script editor with diagnostics), viewer (UI-thread
  rendering, channels, exposure/gamma, pixel inspector).
- Done: knob widgets (sliders, fields, keys with auto-key).
- Done: Write node in the graph (format propagation via `Node::getFormat`), rendered from the app
  (modal progress, cancel between frames) and `tc-render --scene`.
- Done: timeline under the viewer (scrub, play/pause both ways, step, loop, fps, range in the
  scene) with a display cache, so a second pass plays without rendering. Next with background
  rendering: prefetch frames ahead of the playhead.
- Done: properties bin (several panels, double-click opens, at most 10) and a viewer that
  changes only with key 1, so upstream knobs can be edited while viewing downstream.
- Done: script editor with highlighting, live checks and completion. Next there: signature
  help while typing a call's arguments, go to a param's knob, find/replace.
- Next: a curve editor for keys; rendering in the background
  with cancellation (needs evaluator support) so the UI never waits; OCIO display transforms;
  viewer: a zoom readout, wipes/compare.
