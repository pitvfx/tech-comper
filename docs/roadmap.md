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
5. Done 2026-11-26: background rendering with cancellation. The viewer renders on its own
   thread; edits cancel and wait (a strip at most, ~4 ms); slow scripts show a coarse preview
   first; Write renders run on a worker behind the modal dialog and cancel mid-frame.
   Done 2026-11-26 on top: prefetch of the timeline range into the display cache, while idle and
   playing, preempted by interactive renders.
6. Pipeline: undo with stable node IDs, OCIO, Python bindings (all done 2026-11-26).

## Next, in this order (the user's choice, 2026-11-28)
1. Done 2026-11-28 (the recommended keys and look: a tooltip above the line, a bar under the
   editor, Ctrl+click and F12). Script editor help:
   - Signature help: while typing inside a call, show that function's signature with the current
     argument highlighted (built-ins such as `lerp`, `fit` and `color_display`, user functions,
     and input reads with their optional frame and filter).
   - Find/replace: Ctrl+F / Ctrl+H in the editor, with next/previous, match case and whole word.
   - Param to knob: Ctrl+click (or F12) on a param name scrolls to its knob row and flashes it;
     on a user function or variable, jump to its definition.
   - Confirm the keys and the look with the user first; app tests for each.
2. Done 2026-11-28 (clamp beyond the radius; a constant or an int param). Declared read radius
   (`input plate max 20;`): reads clamped to r of the pixel, so the analysis proves them (ROIs of
   ±r, windows), plus ranges through `%`, `/` and `mod` by constants. A 512x512 region of a
   motion-vector warp after a plate edit: 23.5 -> 16.2 ms on 12 threads.
   (Its later items: done 2026-11-29, step 5 below.)
3. Done 2026-11-28. Sinc warps: one division per tap instead of three (sin(pi f) cancels in the
   normalisation), and the JIT reads footprints across tile seams and at the view's edges inline
   (before, they called the reference, ~1.2 us per sinc4 read). 1080p warp, 1 / 12 threads:
   sinc4 365 -> 233 / 74 -> 50 ms, lanczos4 144 -> 103 / 29 -> 23 ms.
   Later: the remaining cost is the taps (sinc4: 64 per channel); sites with a window keep the
   reference call outside it.
4. Done 2026-11-29 (measured first): priorities had nothing to win (cancelling a prefetch costs
   ~0.3 ms; heavy playback is render-bound either way), so no low-priority arena. Built instead:
   prefetch at once after frame changes (scrubbing: 0 -> 92 frames prefetched in a 2 s scrub, its
   frames from the cache), in the scrub's direction. Found on the way: huge-page advice on the
   plane pool stalled in direct compaction (frames 26-280 ms instead of 12-17 until the cache was
   full): removed.

## Next, in this order (suggested and saved 2026-11-29: speed first)
1. Done 2026-11-29 (JIT only: OCIO's row apply gives its per-pixel bits). Colour calls batched
   per row: top-level OCIO calls split the JIT kernel, chunks of 64 pixels converted at once.
   1080p, 12 threads: color_display ACES 87-96 -> 60-63 ms, color_transform 17 -> 14 ms.
   Done 2026-12-08: calls inside branches and after early returns (the takers packed per chunk,
   the others carried round; ACES display in a branch over half the pixels 39.1 -> 28.4 ms).
   Later: calls in loops; scatters.
2. Done 2026-11-29 (3 per job for light comps). Several prefetch frames in flight: a job renders
   3 frames in parallel while the last full render took under 25 ms; prefetch after an edit
   9.8 -> 8.1 ms per frame (1080p fitted, 3x3 blur and grade). Interactive playback of uncached frames
   rendering ahead in parallel: measured 2026-12-08, the prefetch already does it while playing
   (first pass with the prefetch ahead 9.2 -> 8.0 ms per frame, 124 fps; heavy frames fill the
   threads on their own); nothing more to build.
3. Done 2026-11-29. Scatter speed: accumulator planes no longer 4K-aliased (padded apart),
   record buffers reused, chunk k + 1 recording while chunk k replays, replay compiled per tap
   count. 2K translate scatter: 1 thread bilinear 249 -> 138 ms, cubic 1213 -> 178 ms; 12 threads
   118-129 -> 111 / 152 -> 133 ms. Done 2026-12-10: writes recorded from JIT code without the call
   (float and double records, depth included), the replay unclipped inside the target; 12 threads
   2K bilinear 80.6 -> 76.1 ms, cubic 95.8 -> 85.8, forward warp 46.8 -> 33.6, depth-tested
   68.9 -> 48.9. Weights while recording not done: replay's cost is the accumulators' memory
   traffic, not the weights. Done 2026-12-10: local replay (the whole source recorded, each 64-square
   block replayed from zero into a buffer that stays in L2 and resolved from it; record buffers
   pooled up to 256 MB): 12 threads 2K bilinear 79 -> 48.6 ms, cubic 85.6 -> 60.8, forward warp
   34 -> 24.5, depth-tested 48.7 -> 29.8; threads now beat one thread 2.7x (bilinear 134 ms).
4. Done 2026-11-29 (the user's choice: inline noise only, no own sin/cos, no SPMD yet). noise
   and fbm inline in the JIT, the same bits: noise(vec2) 1 thread 40.6 -> 32 ms, fbm(vec3, 5)
   371 -> 339 ms (12 threads -5 to -8%), compile +8 / +27 ms. Measured and left: own sin/cos
   (libm ~3.4-5.5 ns per call; would change every script's last bits), an SPMD JIT for math-heavy
   kernels (fbm: the only one here not memory-bound on 12 threads). SPMD done 2026-12-08 (see
   the SIMD item below).
5. Done 2026-11-29 (the user's choices: `input plate frames 2;`, NaN for every filter). Range
   analysis: counters changed in loop bodies (`if (c) i += 2;`, `j -= c ? 2 : 4`) are proven;
   `input plate frames r;` clamps frames to frame +- r and loads those for computed frames (no
   frame window needed); filtered reads at NaN or infinite positions read NaN with every filter
   (impulse read a view-edge pixel); with many threads, few-tap reads outside loops skip windows
   that copy much more than they read (warps with `max 16`, 12 threads: bilinear 37.1 -> 33.6 ms).
6. Done 2026-11-29. Responsiveness: the one-thread scatter path stops between 256-row bands
   (the same bits, no measurable cost); renders from Python run on a worker while the caller
   checks for Ctrl+C and the app's Cancel every 20 ms, so they stop mid-frame, and the app stays
   live during them.
7. Closed 2026-11-29 (the user's choice: keep exact). Zoomed-out neighbourhood reads: a blur under
   a zoomed-out viewer still renders its input at full resolution (4K, 9x9 blur, fitted 1:4:
   ~42 ms per edit). A proxy (inputs on the coarse grid, offsets in sample units) would be fast
   but change the pixels and the look (a blur 4x wider without per-script scaling); exact sparse
   inputs (only the footprints' pixels) gain only when a footprint is smaller than the step
   (3x3 at 1:8: ~14% of the input; a 9x9 at 1:4 needs nearly all). Revisit if zoomed-out
   neighbourhood work becomes the bottleneck.
8. Then the rest, in no fixed order (the sections below): undo marking the scene unmodified
   (done 2026-11-30, with param hints),
   Python completion and callbacks, viewer tools, curve editor, language additions.

Done 2026-11-29 (the user's request): path params (`param path p;`, Bezier, animatable points,
draw / fill / path_distance / path_at / path_tangent / path_length, write-on, drawn and edited
in the viewer). Done 2026-11-30: per-point width and feather (8 numbers per point), caps and
joins, taper, feathered fills, box selection, Ctrl+A, arrow nudges, a transform box (move,
scale, rotate), Width / Feather fields; then several shapes per param (fill rules, shape
indices, p.shapes, N in the viewer), Python shape helpers (tc.path, SVG path data), the curve
editor's tree by point, feathers drawn as offset curves and dragged in the viewer. Done 2026-12-07: SVG arcs (A, converted to cubics; the flags may run together). Later
there: per-shape transforms as knobs. Done 2026-12-08: a feather falloff choice (`fill(p, 1.0, linear)`;
smooth, the smoothstep, stays the default; smoother is the quintic). Done 2026-12-07: importing SVG files in
the app (the path row's SVG... button, `KnobsWidget::importSvg`: path, rect, circle, ellipse, polygon,
polyline and line elements, y flipped by the viewBox; through their transforms (matrix, translate,
scale, rotate, skewX, skewY), elements under an unreadable one skipped and counted).

The sections below hold everything open, in no fixed order.

## Language
- Done 2026-11-25: `lerp`/`mix`, `smoothstep`, `step`, `fract`, `sign`, `mod`; Script output
  clamps (black, white, alpha on by default).
- Done 2026-11-25: camera helpers (`param camera cam;`, `project`, `unproject`, `rotation` in
  Nuke's rotation orders, `cam@(f)`, .chan keys); `mat4` / `dmat4` and `inverse` done
  2026-11-27. Done 2026-12-07: cameras project onto the format, not the RoD (overscan
  and tight data windows; built-ins `format_width`, `format_height`). Later for cameras: window
  translate/scale, vertical or fill film fit, lens distortion.
- Done 2026-12-10: feedback (`feedback prev start 1001;`, reads at earlier frames only, state pinned in
  memory up to half the cache, then thinned to checkpoints; example `examples/scripts/ink_splatter.tcx`).
  Done 2026-12-15: the key chain kept across requests while nothing changed (core::editEpoch; not
  with a Read upstream): a cached frame 1000 deep 1.4 ms -> 9.3 us. Later: checkpoints on disk,
  Python releasing a removed node's state, feedback in scatters.
- Done 2026-11-27: `write()` of every channel (`out` is the pixel a write adds, starting as the
  source pixel; `out.motion.u = ...; write(px, py);`). Later: a weight per layer (today one
  write.weight normalises every channel).
- Done 2026-11-30: param hints `color` (a swatch and a display-referred picker), `hidden` and
  `tooltip "..."`. Done 2026-12-07: an eyedropper from the viewer (a click picks a pixel, a drag a
  box's average). Done 2026-12-08: hints on input declarations (`input plate "Plate" tooltip
  "...";`: the port shows the label, its tooltip the name and the note). Later: colour wheels for grades.
- Done 2026-11-25: `random(...)`, `noise(p[, seed])`, `fbm(p, octaves[, seed])` (deterministic
  everywhere); 2026-11-29 noise and fbm inline in the JIT. Done 2026-12-04: `worley(p[, seed])`
  (F1 cellular noise) and `curl(p[, seed])` (2D, from noise), both expanded by lowering. Done
  2026-12-07: 3D. `worley(vec3 p[, seed])` searches 27 cells (its feature points hash
  `(x, y, z, seed * 3 + axis)`); `curl(vec3 p[, seed])` is the curl of the vector potential
  (noise at seeds seed, seed + 1, seed + 2), so it has zero divergence. 2D results unchanged.
  Done 2026-12-15: `simplex(p[, seed])` (vec2-vec4) and `simplex_fbm(p, octaves[, seed])`, expanded
  by lowering, branch-free; the noise loop example 63 -> 41 ms per 1080p frame (12 threads).
  Later: a JIT-native simplex like noise() (shared out of line, integer gradient selects) if it
  needs to be faster still.
- Done 2026-11-25: optional inputs (`optional input matte;`, `connected(matte)`; plain inputs are
  required) and input arrays (`input plates[];`, `plates[i](x, y)`, `plates.length`; a port per
  connection). Done 2026-12-07: several input arrays, anywhere among the inputs (`input fg[]; input
  bg; optional input mattes[];`), each growing on its own; their free slots come after the
  program's inputs. Later: an array element's own default when unconnected.
- Done 2026-11-26: colour functions (color_transform, color_display, `param colorspace`, the
  rgb_to_* / *_to_rgb shorthands for HSV, HSL, HSI, CMY, XYZ, Yxy, Lab, LCh, Luv, LChuv, Oklab,
  OkLCh, YCbCr, YPbPr, YIQ, YUV); 2026-11-27 `param display`, `color_look`, `color_cdl`;
  2026-11-29 top-level OCIO calls batched per row in the JIT. Done 2026-12-04: ICtCp
  (BT.2100: 1.0 = 100 nits) and u'v' (as (Y, u', v'), like Yxy) shorthands.
- User functions: `out` / `inout` parameters done 2026-11-27. Done 2026-12-07: array parameters
  (`float sum(float v[4])`): the argument is a uniform array (a param or host uniform array) or the
  caller's array parameter, same length and element type, read-only and `in` only; `v[i]` reads
  the argument's uniform (lowering's alias frames), so nested calls work. Done 2026-12-07: input parameters
  (`input src`, `input p[]`: a helper reads whichever input or input array the call passes). Done 2026-12-07: `v.length` (also of a param or uniform array). Done 2026-12-07: local
  arrays (`float v[9];`, `float v[] = {...};`, up to 256 elements, computed indices clamp, elements as
  out arguments, passed to array parameters; per pixel stack memory in the JIT, Load / Store ops in
  the IR; a 3x3 median at 1080p 15.7 ms on 12 threads). Done 2026-12-07: structs (`struct Hit { vec3 p; float d; };`,
  constructors, copies, struct parameters and returns, `?:`; one variable per field, nothing in
  the IR). Done 2026-12-07: struct fields that are structs, and arrays of structs
  (an array per field). Done 2026-12-07: local arrays up to 65536 elements (256 KB per pixel in all; long ones zero-filled by a
  loop, so compile time stays flat). Done 2026-12-07: struct fields that are arrays (`struct Poly { vec2 pts[8]; int n; };`,
  nested `bag.polys[k].pts[i]`, an IR array per field path, long copies as loops; `Poly p;` starts at zeros).
- Done 2026-12-28: output params (`output int whites;`, a `measure` block of sums, minimums and
  maximums over the whole image, `stats.whites` in knob expressions, `level@(f)`, read-only Measured
  rows; example `deflicker.tcx`). Later: medians, percentiles and histograms (array outputs);
  reading another node's `stats.whites` by name in script code; 8-wide measuring in the JIT; merging
  nodes with measured knobs into fused kernels.
- Done 2026-11-27: knob expressions (`other.gain * 2 + frame`, per component, cycles refused,
  renames followed). Done 2026-12-04: a bare `gain` in a knob expression is the node's own param
  (no node name, so renames leave it alone; a component goes with a node: `size.x`, not the
  node's own `size.x`). Done 2026-12-07: completion in the Set expression dialog (the functions,
  `pi`, `frame` and every numeric param of the graph's Scripts as `Node.param`, vectors also
  `.x` to `.w`; `KnobsWidget::expressionCompletions`). Done 2026-12-08: links on text knobs (a
  colorspace or display param shows another of its kind: `grade.src`; renames followed, cycles
  refused; right-click > Set link... in the panel, choosing a value replaces the link).

## Speed
- Done 2026-11-24: release app build, parallel viewer display, plane memory pool (huge pages,
  reuse), no clearing of fully written outputs, superseded tiles dropped, Read rechecks files at
  most every 500 ms, JIT at O3. Knob edit -> image at 1080p: 45 -> 8.5 ms (gain script).
- Done 2026-11-27: variable-radius gathers, plan A (min/max/clamp bound unknown values; loop
  counters inside their body are within the test): `int r = min(int(coc), K)` blurs go from
  the unproven path to windows (1080p: 412 -> 170 ms on 1 thread, 88 -> 29 on 12). Plan B
  (`input plate max 20;`) and ranges through `%` and `/`: done 2026-11-28 (windows for filtered
  reads: done 2026-11-27).
- Neighbourhood reads, next: SIMD across x for windowed reads (tried 2026-11-27, see below:
  faster on 1 thread only). Tried 2026-11-30, not kept: windows shared by a tile's strips
  (planned once per tile, filled in parallel bands, read by every strip): slower, as the tile's
  window (~1.3 MB for 4 channels at radius 16) doesn't stay in L2 while a strip's own (16 + 2r
  rows) does, right after its copy. 1080p, A/B: 12 threads capped blur 31-34 -> 35 ms, r4 blur
  27 -> 29, cubic translate 17 -> 19.5; 1 thread exact picks with `max 16` 48 -> 56 ms; only 1-thread
  blurs gained (r4 152 -> 140, within the baseline's spread). If copies matter again: a sliding
  window per tile (each strip copies only its new rows, strips of a tile in order), which trades
  load balance within tiles.
- Done 2026-12-08 (the user's choice): fused pointwise chains. Inputs read only at their reader's
  pixels render strip by strip inside the reader's strips: cheap ones fused (not cached) unless the
  reader is being edited, others interleaved into their cached tiles. 1080p, five grades, 12
  threads: the chain re-rendered 20 -> 8.3 ms, every node 22.7 -> 10.6, the last node's edit
  unchanged. Sampled (zoomed-out) renders fuse too (same day): edit the first at step 2 14.5 ->
  5.2 ms, step 4 5.0 -> 2.6. Then exact reads borrow the cached tile as their window (no copy,
  one load per channel): 1:1 8.3 -> 6.3 ms (1 thread 35 -> 24), 1:2 5.2 -> 3.7 (24 -> 13). Done
  2026-12-09: one kernel for a fused chain (the fused scripts' IR spliced into their reader's,
  compiled in the background, ~45 ms per chain of scripts; knob edits reuse it): edit the first
  of five grades, 12 threads, 1:1 6.1 -> 4.1 ms, 1:2 3.6 -> 1.8, 1:4 2.4 -> 0.7 (one script doing
  the five: 4.0 / 1.7 / 0.65); 1 thread 1:1 21.7 -> 7.9 (planned once per tile). Done 2026-12-10: fused inputs under
  interleaved ones (an interleaved node merges its fused inputs into its own kernel; plate -> two
  grades -> a loop script -> two grades, the first edited, 1080p: 12 threads 7.9 -> 6.8 ms, 1 thread
  18.5 -> 12.6). Done 2026-12-10: readers of several frames (a
  copy of the fused upstream per frame offset in the merged kernel, run at frame + offset): a
  three-frame blend over two grades, the first edited, 1080p, 12 threads 10.2 -> 5.9 ms, step 2
  7.9 -> 4.1, step 4 5.6 -> 1.8 (1 thread 30.4 -> 10.2).
  Done 2026-12-08: SPMD vector loads from windows (borrowed or copied) for exact reads, chosen for
  neighbourhoods: 1080p 9x9 blur 129 -> 86 ms on 1 thread (17.8 -> 16 on 12), three taps 16.3 ->
  11.0, the five grades in one script 15.7 -> 7.4; lone pointwise reads stay scalar (zoomed out
  their lanes would be gathered). Done 2026-12-09: strided loads at steps 2 and 4; zoomed out the
  vector body still lost to scalar (9x9 blur at step 2: 34 ms scalar, 42 strided, 80 gathered),
  which the first version did (a regression of 23c04fd), so kernels that gain only at step 1 get a
  vector and a scalar version chosen per call (compile 9x9 blur 47 -> 80 ms). Done 2026-12-09:
  calls that would get no window split into a borrowing interior and edge bands through the views
  (12 threads: three taps 11 -> 5.4 ms, picks with `max 16` 24.3 -> 20.2). Measured 2026-12-09,
  not built: one block for neighbouring tiles (a tile row as one allocation, so neighbourhoods
  borrow instead of copying). The copies are 1080p, 1 thread: 9x9 blur ~4 of 82 ms, 3x3 ~3.6 of
  18, three taps ~3.2 of 9.8; 12 threads: ~0.6 of 15 and ~1.2 of 5.7. Borrowing would keep the
  copy's read of the input from memory (the kernel would do it), so it saves less than that:
  5-15% on 1 thread, nearly nothing on 12, for a new cache layout.
- Done 2026-12-09: node hashes memoised per request (each level had hashed its whole upstream:
  ~N^2 / 2 per tile). 96 grades, 1080p, 12 threads: a 64x64 region after an edit 9.6 -> 3.5 ms
  (interleaved), the whole frame 71 -> 32 ms. Done 2026-12-10: the request's memo also keeps
  each node's RoD, format and channels (Script's followed the first input down the whole chain
  at every query). 96 grades: a cached view 0.25 -> 0.10 ms, the 64x64 region after an edit
  3.7 -> 2.3-2.6 ms interleaved, 14.7 -> 12.8 node by node; whole frames unchanged. Node by node
  the region still costs 0.11 -> 0.13 ms per node from 8 to 96 nodes (one 256x256 tile per node).
- Done 2026-12-09: a disk cache of compiled kernels (object files keyed by the generated IR and the
  target, in the user's cache directory, 512 MB; `TC_KERNEL_CACHE`): a script compiled once, by any
  process, loads in ~1.5-2.5 ms instead of 50-90 ms (reprojection 61 -> 2.3 ms, 9x9 blur 91 -> 1.4,
  fbm 50 -> 1.5): scene opens, tc-render runs, merged chain kernels.
- Done 2026-11-26: background rendering with cancellation (priorities measured 2026-11-29: not
  needed; single-thread scatters cancellable 2026-11-29).
- Done 2026-11-28: sampled chains (zoomed out and coarse previews): inputs a gather reads only at
  its own pixel render sampled too (4K fitted, a grade edited under a look: 121 -> 23 ms).
  Neighbourhood reads through a sampled input: kept exact (step 7, 2026-11-29). Done 2026-11-28: cached
  tiles of samples (a node edited under a pointwise chain: 4K 22 -> 13 ms).
- Done 2026-11-27: per-frame hoisting (uniform work in loops over a uniform counter computed
  once per call into a table: `rotation(rot@(f))` in a 21-frame loop 381 -> 18.8 ms at 1080p).
  Done 2026-12-07: any constant step (|step| <= 2^16; the table row is (counter - init) / step,
  an exact division). Done 2026-12-07: nested loops (work in an inner loop that depends only on
  the outer counter goes into the outer loop's table: a rotation per frame in a 4-sample loop inside
  a 21-frame loop, 1080p, 12 threads, 396 -> 46.6 ms). Done 2026-12-08: no second (general)
  version: a call whose loop outgrows its table computes the values where they are used (a flag per
  call, so LLVM unswitches it); compile 33 -> 28 ms, renders 20.1 -> 18.4 ms (A/B).
- Tried 2026-11-27, not kept: flat-frame caching. The scalar C++ target (1.55x) didn't carry over
  to the JIT: flat copies plus row-table-free reads gave 0-4% on the reprojection for ~380 MB of
  copies at 720p.
- Done 2026-11-26: prefetch of the timeline range (display images as viewed); 2026-11-29 three
  frames per job for light comps. Done 2026-12-07: region prefetch (idle and paused, the rest of the image at the step shown goes
  into the tile cache: a 4K blur's pan at 1:1 9.9 -> 1.0 ms). Done 2026-12-08: the neighbouring
  steps too (the image at twice the step, the part shown at half; 4K blur fitted: zoom in 18.4 ->
  2.2 ms, zoom out 7.7 -> 0.4 ms). Done 2026-12-10: a separate memory budget for prefetched
  tiles (RenderContext::background: TileCache keeps them in an LRU of their own, at most half the
  budget, evicted first, never evicting interactive tiles; an interactive hit promotes them). A grade
  edit at frame 1 after 11 other frames went through a 300 MB cache: 20.1 -> 4.2 ms (the generator
  under it stays cached). The 4K zoom / pan after an edit with region prefetch had gone 2.2 / 0.4 /
  1.0 -> 4.4 / 1.5 / 2.1 ms: bisected to 567d119, where every render job uploaded its image as a
  texture when the GPU display existed, also in viewers without a canvas to draw it (hidden, compare
  B viewers, the benchmarks); fixed 2026-12-10 (`jobTextures`): back to 2.4 / 0.6 / 1.0 ms.
- Scatter: overlap of record and replay done 2026-11-29 (with the 4K-aliasing fix). Measured 2026-11-30 (thread time per 2K render, 12 threads, summed): record 186 ms, the
  sort into bins 76, replay 366, against ~141 ms for the whole serial render. Recording with an
  empty recorder takes 61 of the 186 (the kernel and the call): the rest is writing 88-byte
  records (~194 MB per render), so JIT-inlined recording isn't worth it. Done instead: the sort
  reads a compact bins array (8 bytes per record: 951 -> 218 ms of thread time) and replay runs
  records of one filter, precision and depth flag through one specialised loop (-8%); 12 threads
  bilinear 114-118 -> 110-115 ms, cubic 130-137 -> 126-130, the depth-tested forward warp
  70-72 -> 66-69 (A/B). Done 2026-12-04 (2de32d1): compact records (36 bytes: float positions,
  up to 4 float values, the weight; writes that don't fit, with doubles, depth or more values, go
  to a full record looked up only when needed): 2K translate bilinear, 12 threads, 1.16 -> 1.06 s
  over five interleaved rounds.
- Done 2026-12-08 (the user's choice): an SPMD vector body for math-heavy gathers (8 lanes, one
  x chunk per iteration, uniform values scalar; row ends masked); kernels with varying branches
  run a masked body (blocks linearised under lane masks, skipped when no lane reaches them,
  loops while any lane goes round, values used after a divergent loop captured per lane). A cost
  model picks it; `TC_SPMD=off|always`, `jitSetSpmd`. Bits unchanged (libm per lane). 1080p,
  1 / 12 threads: fbm(vec3, 5) 318 -> 102 / 61 -> 19 ms, curl 711 -> 167 / 169 -> 35, worley
  84 -> 25 / 17 -> 4.6, mandelbrot 134 -> 39 / 18 -> 6.5, sphere tracing 711 -> 220 / 118 -> 43,
  early returns 223 -> 83 / 46 -> 17; reads, grades, paths and colour calls stay scalar. Local
  arrays in it too (elements of 8 lanes; gathers / scatters for varying indices): a noise sum
  weighted from a table 242 -> 56 ms on 1 thread. Own float math (the user's choice, last bits
  changed once): sin cos tan exp log pow atan2 in both backends, within 1 ulp, the same bits on
  every platform, 8 wide in SPMD bodies: 1080p sin/cos pattern 25 -> 18 ms, pow grade 115 -> 78,
  polar warp 88 -> 28 on 1 thread (scalar calls ~2x libm's; the cost model sends such kernels
  to SPMD). Noise out of line when a kernel calls it more than once (compile: curl 300 -> 38 ms,
  a chain of 4 noises 112 -> 28; noises at one position share their cell work in one call: curl
  renders 31.6 -> 37.8 ms on 12 threads, the rest is sharing across positions, which brings back
  the big function). Vector filtered reads done 2026-12-10 (step-1 version: weights 8 wide, one
  vector load per tap and channel when the lanes' footprints step by one pixel on a row): 1080p,
  1 / 12 threads, translate lanczos6 97 -> 36 / 22 -> 14 ms, cubic 67 -> 29 / 18 -> 14, a 5x5
  filtered blur 590 -> 191 / 107 -> 40; warps unchanged; compile ~2x for those kernels (two
  versions). Own double math done 2026-12-10 (sin cos tan exp log pow atan2 within 1 ulp,
  double-double ln / exp, fma; 8 wide in SPMD bodies): 1080p as Auto runs them, 12 / 1 threads,
  double sin/cos pattern 26 -> 9.8 / 95 -> 55 ms, pow/exp/log grade 74 -> 42 / 285 -> 164, polar
  warp 34 -> 16 / 246 -> 47; compile +40-80 ms for such kernels. Own math compiled once per process
  done 2026-12-10 (a module per function and type in the main JITDylib, disk cached, called by
  name): a kernel calling functions already made compiles in 10-12 ms instead of 27-37 ms.
  Noise the same way done 2026-12-10: functions a kernel body calls several times are shared
  (six noise(vec3) calls: compile 35 -> 12 ms); a lone call (and fbm's) keeps an inlined copy,
  as shared calls rendered 25-37% slower on 1 thread.
- Done 2026-11-27: filtered reads with proven footprints (translates by knobs, filtered loops)
  read padded windows and request tight ROIs: cubic translate 75 -> 63 ms on 1 thread, a 5x5
  filtered blur 142 -> 113 ms on 12. The vectorising experiment (a windows-only kernel version
  LLVM widens 8 wide): up to 1.6x on 1 thread, nothing on 12 (memory-bound), compile time
  doubled: kept off (`kWindowsOnlyVersion`). Done 2026-11-28: filter weights computed once per call when
  the fraction is uniform (translates), cheaper sin for the sincs (weights
  reused while the fraction repeats, three sines per axis: translate lanczos4 160 -> 68 ms on one
  thread). Done 2026-11-28: one division per sinc tap and seams/edges read inline (sinc4 warp
  365 -> 233 ms on 1 thread). Done 2026-12-08: a vectorised sin (the JIT's own math, 8 lanes).
- Done 2026-11-28: channel requests and row reads. A request names its channels (viewer: the
  shown ones; Write: its channel list), nodes ask their inputs only for what they read, the cache
  keeps each tile of each channel on its own, and Read decodes only the rows of tiles and the
  parts/channels asked for (4K, 24 AOVs: rgba 312 ms and 126 MB vs all 750 ms and 759 MB; a part
  per layer: 92 ms). Done 2026-12-04: scatters ask their inputs and render only the channels
  asked for (a write's value is the source's out, rgba by default, so those are still read).
  Done 2026-12-09: our own EXR decoder for scanline parts (NONE, RLE, ZIPS, ZIP; half and float),
  straight into the tiles, OIIO for the rest: cold 1080p 5 float channels 77 -> 45 ms, 4K 24 AOVs
  all 732 -> 402, rgba of a part per layer 94 -> 55 (12 threads). Inflate through libdeflate
  (done 2026-12-09): one thread 171 -> 127 ms, 4K one part rgba 236 -> 180, one row 36 -> 25.5. The predictor
  and reorder per scanline into a cached line buffer (done 2026-12-09; whole chunks spilled out of
  cache with 12 threads): 4K 24 AOVs one part rgba 180 -> 146 ms, all 377 -> 321. PIZ (done
  2026-12-09, only the channels asked for decoded): 1080p 74 -> 51 ms, 4K 24 AOVs in one part all
  663 -> 434, rgba 266 -> 86. Measured 2026-12-09, not built: a faster predictor pass without SIMD
  (8 bytes at a time, several chains, word stores: at best ~10% of that pass, under 2% of a read;
  SIMD would need the SIMD layer). DWAA / DWAB (done 2026-12-09: OpenEXR's AVX inverse DCT
  operation by operation, the same bits as OIIO here; bands of at least a chunk, so DWAB's 256-line
  chunks are decoded once): 1080p 5 half channels DWAA 29 -> 22 ms (1 thread 114 -> ~70), DWAB 83 ->
  31.5, 4K 24 AOVs DWAA all 587 -> 334, rgba 174 -> 88. PXR24 (done 2026-12-09): 1080p 5 float channels 38 -> 21 ms (1 thread 145 -> 55). B44 / B44A (done 2026-12-10): 1080p 5 half 27 -> 16 ms, 4K 24 AOVs all 584 -> 313, rgba 179 -> 73; pLinear B44 channels stay with OIIO (never seen in practice).
  Done 2026-12-09: our own EXR writer (none, rle, zips, zip; chunks filled and deflated by libdeflate in
  parallel, written in order by a thread of its own; OIIO's pixels and files no larger): 1080p 5
  half zip 169 -> 43 ms, 5 float zip 302 -> 152, 4K 24 half AOVs zip 2.58 s -> 0.32 s, zips 1.43 s ->
  0.33 s. PIZ writes (done 2026-12-09): 1080p half 123 -> 44 ms, 4K 24 AOVs 3.15 s -> 0.69 s; zip at
  libdeflate level 7 (level 6 made files up to 37% larger than OpenEXR's on repetitive AOVs). DWAA / DWAB
  writes (done 2026-12-10: OpenEXR's quantisation, tables and SSE2 forward DCT, the same decoded bits
  as OIIO's files; DWAB chunks split across threads): 4K 24 AOVs DWAA 3.6 s -> 0.41-0.51 s, DWAB
  6.5 s -> 0.49-0.57 s, 1080p half DWAA 208 -> 45 ms. PXR24 writes (done 2026-12-10, OpenEXR's 24-bit rounding, the same
  decoded bits as OIIO's files): 1080p 5 float 197 -> 63 ms, 5 half 144 -> 41, 4K 24 AOVs 2.41 s -> 0.35 s. B44 / B44A writes (done 2026-12-10): 1080p 5 half 107 -> 29 ms, 4K 24 AOVs 3.3 s -> 0.5 s. Every EXR compression is now ours, reading and writing (scanline files). writeFrame reads the
  cached tiles in place (done 2026-12-09; was a whole-image copy first): 4K 24 AOVs zip 784 -> 352 ms. Later: mip levels. (`--threads 1` reads
  decompress on that one thread: kept, the user's choice 2026-12-10: `--threads` limits file I/O
  too, so a farm slot stays within its cores.)

## Pipeline
- Done 2026-11-26: undo/redo (`scene::History`, node snapshots, one step per gesture) and
  stable node IDs; 2026-11-27 the undo history panel and copy/paste of nodes; 2026-11-30 undo
  back to the saved state clears the modified mark. The plan as decided:
- Undo (scene save/load done: `.tcs` JSON). Comes with stable node IDs (decided 2026-11-24):
  a random 64-bit ID per node, written as hex, made once and kept through renames and
  save/load. Undo steps, later knob links and node references use the ID; the name stays a free
  label. The `.tcs` keeps connections by name (readable, editable by hand) and saves `"id"` next
  to each node; `tc-render --node` takes a name or an ID. Until then a rename breaks only
  references from outside the file (`--node`).
- Done 2026-11-26: Python bindings (`tech_comper`, nanobind). Done 2026-11-27: Python inside
  the app (Script Editor dock, Script > Run file, startup script, tc.app); long scripts keep
  the app responsive with a Cancel bar, and tc.app.add_menu registers menu entries. Done 2026-12-07:
  completion in the Script Editor (rlcompleter over the scripts' namespace, plus the text's names;
  renders cancel from the bar since 2026-11-29). Done
  2026-12-07: `Graph.on_event(fn)` calls fn(event, node) for added, removed, changed, connection
  and moved nodes (a Subscription with cancel(); the graph stays alive while one is active, so
  cancel what you no longer need). Done 2026-12-07: an 'about_to_change' event before each change.
  Done 2026-12-07: `Script.on_param(name, fn)` calls fn(node, name) when that param's settings
  change (value, keys or expression, from the UI, a script, undo or a load: compared with a snapshot
  of the param's scene JSON, so no change to the graph's events). Done 2026-12-04: type
  stubs (`tech_comper/*.pyi`, from `nanobind_add_stub` in the build: `tech_comper_stub`; tests check
  they name every public name). Done 2026-12-04: wheels (docs/packaging.md). Later: custom nodes
  written in Python (never per pixel).
- Done 2026-11-26: OCIO in Read, Write and the viewer (`color` module, `scripts/build-ocio.sh`).
  Done 2026-11-26: a baked 129^3 LUT for heavy display transforms (ACES 1.0 SDR at 960x540:
  12 -> 3 ms; Exact checkbox). Tried 2026-12-08, not kept: the 129^3 lattice as 16-bit codes
  (12.9 MB instead of 25, the same accuracy): no faster (ACES SDR 960x540 / 1080p 3.2 / 12.3 ->
  3.3 / 12.9 ms, A/B), so the apply isn't bound by the LUT's size; a smaller lattice won't help
  either. Done 2026-12-08 (the user's choice): the display transform on the GPU (OCIO's GLSL
  shader on an OpenGL 4.0 context of its own thread, read back into the viewer's images, so the
  display cache, compare modes and overlays are unchanged): exact within an 8-bit step (0.04% of
  values one step off), 1080p ACES 1.0 SDR 9 ms vs 12 through the LUT and 48 exact on the CPU;
  used per view when timed faster than the CPU's exact processor, the CPU without OpenGL. Done
  2026-12-08 (the user's choice): the viewer draws through OpenGL (a native child window with its
  own context, painting the same scene with a QPainter on OpenGL): repaints of a shown image
  (pans, zooms, wipe/ROI drags, path edits) 1080p 5.5 -> 0.6 ms on the UI thread. The display
  images stay read back (the display cache and prefetch keep CPU images); a new 1080p image costs
  about what it did (~3-4 ms, its texture upload). Done 2026-12-08: that upload off the UI thread
  (the render job uploads its display image as a texture through the GPU display's shared
  context, 1080p ~2 ms there; the canvas draws it natively): a new 1080p image 4.8 -> 1.1 ms on
  the UI thread. Done 2026-12-08: the GPU display's texture shown directly: with the canvas, a
  GPU-converted render goes on screen from the texture it was converted into, and the job reads
  the image back after (display cache, raster paints, rendered()): knob edit -> screen, ACES on
  the GPU, 1080p plate, 1920x1080 viewer 17.2 -> 13.3 ms, 960x540 4.9 -> 4.0 ms. Done 2026-12-15:
  a per-scene config (the Scene Settings panel; saved in scenes; tc-render --ocio > the scene's >
  $OCIO > OCIO's built-in).
  Done 2026-12-08: un-premultiplying before colour conversions of images with alpha (Read's and
  Write's Premultiplied checkbox, off by default: rgb divided by alpha where it isn't 0, converted,
  multiplied back; `premultiplied` in scenes and Python).
- Done 2026-11-27: multi-part EXR reads (every part, part names as layers). Done 2026-12-07:
  multi-part writing (Write's "One EXR part per layer" checkbox, `multipart` in scenes and Python;
  off by default, so files stay as they were). Later: deep data. (Reading only the parts a request needs: done
  2026-11-28 with channel requests.)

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
- Done: script editor with highlighting, live checks and completion; 2026-11-28 signature help,
  go to a param's knob or a definition, find/replace.
- Done 2026-11-26: the viewer renders in the background (cancel on edit, coarse preview first);
  Write renders on a worker thread behind the modal dialog, Cancel mid-frame.
- Done 2026-11-26: prefetch ahead of the playhead (timeline Prefetch checkbox).
- Done 2026-11-26: OCIO display transforms (Display / View in the viewer).
- Done 2026-11-27: the curve editor (a tab beside the node graph), with tangent handles (user
  slopes on smooth keys, tied or broken, auto/flat). Done 2026-12-04: nudging keys with the
  arrow keys (a frame; 1% of the value range; Shift x10) and copy/paste of keys (Ctrl+C, Ctrl+V:
  onto the curves they came from, at the playhead). Done 2026-12-07: the curves of nodes without
  open panels: every Script of the graph with an animated param is listed after the open
  panels' nodes (removed nodes drop out, closing a panel keeps an animated node listed). Later
  there: weighted (bezier-length) handles. Done 2026-12-07: every param of a listed node is in the
  tree (a constant one draws as a flat line; Ctrl+click animates it); arrays and paths stay
  animated-only. Done 2026-12-07: every Script of the graph is listed, unanimated ones too (their
  params are flat lines, so one can be animated from the editor).
- Done 2026-11-27: viewer tools: A/B compare (key 2 sets B; wipe with a draggable line and W,
  difference, side by side), a region of interest (Ctrl+drag, Alt+R), the zoom readout and
  Ctrl+= / Ctrl+- steps. Done 2026-12-06: a horizontal wipe (A above, B below; "Wipe up/down"
  in the compare menu). Done 2026-12-06: B at another frame: an offset from A's frame ("B at
  frame +N" next to the compare menu; -1 is the previous frame). Done 2026-12-06: difference of
  the scene-linear values ("Difference (linear)"): |A - B| per pixel before the display transform,
  so the look is applied once; the job renders B too, prefetch is off in that mode. Later there:
  several ROIs. Done 2026-12-07: B renders nothing of its own in that mode (A's job gives its values). Done 2026-12-07: an absolute frame for B
  ("absolute" next to the B frame field: B shows that frame number whatever A shows).
- Done 2026-11-27: copy/cut/paste/duplicate of nodes (scene text on the system clipboard) and
  the Undo History dock. Done 2026-12-04: Edit > Paste connected (Ctrl+Shift+V) feeds the one selected node into the
  first pasted node with a free first input (one step, "Paste connected"). Later there: none.
