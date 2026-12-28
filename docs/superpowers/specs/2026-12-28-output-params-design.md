# Output params: values a script measures from an image

Status: approved by the user on 2026-12-28. "(user)" marks what the user decided; everything else is a
proposal.

## Why

A script can compute pixels, but it can't hand a number about the whole image (how many pixels are
white, the brightest value, the average) to anything else. Today that takes a workaround: count in a
loop at pixel (0, 0), store the count in that pixel, and wire the node into every reader.

The user asked for a special parameter: read-only for the user, writable by its own Script node,
readable by any other Script node. (user) The example given was counting white pixels and storing the
amount. What the numbers will drive wasn't said; the design assumes counts, averages and
minimum / maximum feeding other nodes' knobs.

## What it looks like

```
input plate;
param float threshold = 1.0;
output int whites "White pixels";
output float peak "Brightest";

measure {
    float v = min(in.r, min(in.g, in.b));
    if (v >= threshold) whites += 1;
    peak = max(peak, v);
}

out.rgb = in.rgb / max(peak, 0.001);
```

The panel, below the knobs:

```
Threshold     [====|-----]  1.000
-- Measured ----------------------
White pixels  5000                    (greyed, can be copied, not edited)
Brightest     3.217
```

On another node, right-click a knob, Set expression...: `stats.whites / 1000`.

Reading other frames, for example to remove flicker by matching a reference frame, or a rolling
average over 5 frames:

```
input plate;
param int ref = 1001 "Reference frame";
output float level frames 2;

measure { level += dot(in.rgb, vec3(0.2126, 0.7152, 0.0722)); }

out.rgb = in.rgb * (level@(ref) / max(level, 0.001));

// or the average of 5 frames:
// float sum = 0.0;
// for (int i = -2; i <= 2; ++i) sum += level@(frame + i);
```

## Goals

- `output` declares the value and a `measure` block computes it. (user: the measure block)
- The final value can be read by the script's own pixel code and by any other Script node's knobs.
- Values are per frame and always match the image: an upstream edit, a knob the block reads, or a
  changed file gives a new value with nothing to press.
- A value can be read at another frame, in the script and in knob expressions. (user)
- The same value for any thread count, on the JIT and the interpreter, at any zoom or region.
- Scripts without outputs render as fast as before.

## Non-goals (this version)

- Overwriting an ordinary param from a script.
- Medians, percentiles, histograms (array outputs), or a free-form block that runs once.
- Reading another node's value by name inside script code. Readers use a param with an expression.

## Anti-goals

- A value that depends on zoom, thread count or render order.
- The app freezing while something is measured.
- A stale number shown as if it were current.

## Approaches

- **A. Accumulate in the normal pixel code.** Shortest to write, but the total isn't known until
  every pixel has run, so `out` can't use it, and measuring means running the whole script.
- **B. A `measure` block that runs first (chosen by the user).** Both `out` and other nodes see the
  final value; runs on all cores; writes are limited to operations that combine safely.
- **C. A block that runs once with hand-written loops.** Most flexible, single core. A similar loop
  took about 42 ms at 1080p (release-app, one run). Can be added later for medians.

## Language

- `output <type> name [frames N] ["Label"] [tooltip "text"] [hidden];` at the top, with the params.
  Types: int, float, double and their vectors. No default, range or array.
- `output` and `measure` are recognised only by position (`output` followed by a type and a name;
  `measure {` at the top level), not reserved: `diamond_keyer.tcx` and `additive_despill.tcx` already
  have a param called `output`.
- One `measure { ... }` block per script. An output without a block, or never written in it, is an
  error.
- The block runs once per pixel of the node's image (the first input's bounds, or the format of a
  script without inputs). It sees `in`, inputs, params, built-ins, its own locals and the script's
  functions. `return;` skips the pixel.
- Not in the block: `out`, `write`, feedback inputs.
- Writes, and nothing else, on an output or one component of it:
  - sum: `n += v;`, `n++;`
  - minimum: `lo = min(lo, v);`
  - maximum: `hi = max(hi, v);`
  An output uses one kind only. Any other read or write of it in the block is an error that shows
  the three forms.
- Outside the block an output is a read-only number, the same for every pixel.
- Exact rules:
  - Sums of floats are kept in double and rounded once at the end. Int sums are kept in 64 bits and
    limited to the int range at the end.
  - Minimum and maximum skip NaN. A NaN added to a sum gives NaN.
  - If no pixel contributes, the value is 0.

### Other frames

- `level@(f)` reads the output at int frame `f`, the spelling params already use (`gain@(f)`).
- The frames needed must be known before anything renders. A frame made only from `frame`, int
  constants and int params with `+ - min max clamp` is worked out exactly: `frame - 1`, `1001`, `ref`,
  `max(frame - 1, first)`. Only those frames are measured (a reference frame 200 frames away costs one
  measurement, not 200).
- Any other frame (a loop counter, a value from a pixel) needs `frames N` in the declaration, a
  constant 0-256 or an int param, as inputs have. It is limited to N frames either side, and all of
  those are measured. Without `frames` it is an error that names the fix.
- In knob expressions: `stats.level@(1001)`, `stats.level@(frame - 1)`. The `@` works on any
  reference, not only outputs. The frame may be any expression, rounded, that doesn't itself reach an
  output.
- Another script can also read its own param at another frame, as today: with `gain` set to
  `stats.level`, `gain@(frame - 1)` gives the level one frame earlier. A param read at computed
  frames measures every frame of the node's frame window, so the direct forms are better there.
- Not inside the `measure` block: a value that depends on its own earlier value would need every frame
  back to the start.
- A frame whose image can't be read (before the first file of a sequence) fails the render with that
  file's message, as reading the input there does. `level@(max(frame - 1, first))` avoids it.
  `frames N` can't: it measures the whole range, so near the start of a sequence a rolling average
  has to be written as separate reads (`level@(max(frame - 2, first)) + ...`) instead of a loop.

## Engine

**Compiling.** The block becomes a second kernel next to the pixel kernel, with its own analysis of
the inputs, frames, channels and params it uses. The reference interpreter defines the result. The
JIT version runs one pixel at a time at first: the 8-wide body would change the order of float sums.

**Running.** `Evaluator::measure(node, ctx)` always covers the whole image at full resolution. Work is
split into fixed pieces (16-row strips of each tile, whatever the thread count), each with its own
partial result, combined in a fixed order. Inputs are pulled through the tile cache piece by piece, so
a 4K image isn't held in memory at once. It can be cancelled like any render, and threads that need a
measurement already running join it, as they do for tiles.

**Caching.** Values are kept in a small table by *measure key*: a hash of the source, the knobs the
block reads, and the inputs it reads at its frames. Dragging a knob used only by `out` doesn't measure
again.

**Cache keys never measure.** The viewer computes keys on the UI thread, for every frame of the
timeline, so a key must not wait for a render. A knob that reads an output is hashed by the output's
measure key instead of its value; the value is fetched only when the reader renders. The cost: an
upstream edit re-renders readers even if the number comes out the same.

**Other frames.** The key of a node that reads an output at other frames includes the measure key at
each of those frames, so an edit or a changed file at frame 1001 re-renders every frame that uses it,
and nothing else. There is no chain from frame to frame, because the block can't read outputs. All the
frames a render needs are measured before its pixels start, one frame after another, each on all
cores.

**Reading the value.** `Knob::value` has no access to an evaluator today. Rendering code passes the
request's context down, which carries a source of measured values. Without one (the UI) a knob gives
the last value known for the current key, or "unknown"; it never renders.

**Frames can't come from a measurement.** A knob that chooses which frames are read (a frame offset,
`frames r`, a feedback start, the `f` in `level@(f)`) is needed while computing the key. An expression
on it that reaches an output, directly or through other knobs, is refused with a message. If a script edit creates that
situation later, the knob falls back to its own value and the node shows the error.

**Loops.** A node whose knob reads `stats.whites` now depends on `stats` and everything above it.
- Setting an expression, and connecting nodes, both refuse a loop through such a reference, also when
  it reads another frame.
- A param can't read an output of its own node; the script reads it directly.
- Loops that appear another way (a script edit, a loaded scene) are caught when evaluating: the
  reference counts as not resolving and the node shows an error. Never a hang.

**Other places that follow dependencies** must follow these references too: the check for files
changing upstream that guards feedback nodes' kept keys (`Evaluator::feedbackKeys`), and
`Graph::dependsOn`.

**Edge cases.** A disabled node, or one with a required input missing, measures 0. An output that no
longer exists (script edited or broken) behaves as any unresolved reference: the reader uses its own
value. A failed measurement (a missing file) fails the reader's render with that message.

## App

- Properties panel: a "Measured" section with one read-only row per output, value selectable for
  copying. `hidden` outputs have no row.
- While the node's panel is open the app measures the current frame in the background, after the
  viewer's own image, and cancels it on an edit. A value not known yet shows a dash, never an old one.
- During playback rows show only values already known, so an open panel doesn't slow it.
- A knob driven by an output shows its value the same way, or a dash.
- The script editor colours and completes `output`, `measure` and the outputs' names.
- Macro nodes show their outputs too: that is part of using the tool.

## Python, command line, scenes

- `Renderer.measure(node, frame)` returns a dict: `{"whites": 5000, "peak": 3.217}`.
- `node.get("whites")` raises an error naming `Renderer.measure`; `set` says the output is read-only.
- `tc-sample` prints outputs. `tc-render` needs no option: readers get values as they render.
- Scenes save nothing new. Outputs are declared in the script, and values are never saved.

## Cost to expect

- Measuring needs the whole input at full resolution, even zoomed out, where the viewer otherwise
  renders a fraction of the pixels. The first image after an upstream edit will be slower on heavy
  comps. Then it's cached.
- Each new frame in playback is measured once.
- `frames N` measures 2N + 1 frames for the first image, rendering the input at each. After that,
  playing forward adds one new frame at a time, and values stay in the table.

## Checks

- The value is identical for 1 and 12 threads, JIT and interpreter, zoom steps 1 / 2 / 4, and a small
  region against the full frame.
- An int count equals a plain C++ loop. NaN, empty image, no contribution, int overflow, off-origin
  bounds, images smaller than a tile.
- A knob used only by `out` doesn't measure again; one used by the block does; so does a changed file.
- Other frames: each allowed form, against measuring that frame directly; a reference frame measures
  one frame only; playing forward with `frames 2` measures one new frame per step; an edit at one frame
  changes the keys of exactly the frames that read it.
- Every way to make a loop, and a frame-choosing knob, gives the stated error.
- The three example scripts mentioning `output` still compile.
- Computing keys for a whole timeline measures nothing.
- Benchmarks in release-native at 1080p and 4K, 1 and 12 threads: count, average, min / max, against
  the pixel (0, 0) loop. Knob edits on scripts without outputs before / after, at steps 1, 2 and 4.

## Order of work

1. Language: declarations, the block, checks, the interpreter.
2. Engine: measuring, caching, the script's own `out` reading its outputs.
3. JIT for the block, benchmarks.
4. Knob expressions reading outputs: keys, loops, frame-choosing knobs.
5. Other frames: `level@(f)` in the script, `frames N`, `@` in knob expressions.
6. App rows and background measuring.
7. Python, tc-sample, docs, one example script (deflicker).

## Left to the builder

File layout, names of internal types, the size of the value table, how errors reach the panel, and
whether nodes with outputs join fused chains (they may simply not at first; results must be equal).
