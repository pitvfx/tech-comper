# The Script node

The Script node is the heart of tech-comper. There is no Grade node, no Blur node and no
Transform node: each of those is a few lines of script in a Script node. A script reads
any pixel of any input at any frame, does whatever math you write, and outputs a pixel. Scripts
are compiled to machine code, so they run as fast as built-in C++ nodes.

This page covers the node, the scripting language and every built-in function. It assumes you
are comfortable with code. If you know GLSL, BlinkScript or Nuke's Script node, most of it
will look familiar.

Contents:

1. [A first look](#1-a-first-look)
2. [The node in the app](#2-the-node-in-the-app)
3. [Coordinates and pixels](#3-coordinates-and-pixels)
4. [The shape of a script](#4-the-shape-of-a-script)
5. [The language](#5-the-language)
6. [Inputs: reading pixels](#6-inputs-reading-pixels)
7. [Output: writing pixels](#7-output-writing-pixels)
8. [Params: the node's knobs](#8-params-the-nodes-knobs)
9. [Built-in variables and functions](#9-built-in-variables-and-functions)
10. [Filters](#10-filters)
11. [Random numbers and noise](#11-random-numbers-and-noise)
12. [Colour](#12-colour)
13. [Cameras](#13-cameras)
14. [Paths: drawing shapes](#14-paths-drawing-shapes)
15. [Scatter scripts: `write`](#15-scatter-scripts-write)
16. [Writing fast scripts](#16-writing-fast-scripts)
17. [Rules for edge cases](#17-rules-for-edge-cases)
18. [Outside the app: Python and tc-render](#18-outside-the-app-python-and-tc-render)
19. [Examples](#19-examples)

---

## 1. A first look

A gain, with a knob:

```tcx
input plate;
param float gain = 1.0 [0, 4] "Gain";

out = plate(x, y) * gain;
```

- `input plate;` gives the node one input, named `plate`.
- `param float gain = ...` gives the node a knob: a slider from 0 to 4, labelled "Gain".
- The last line runs once per pixel. `x` and `y` are the pixel's coordinates, `plate(x, y)` is
  that pixel of the input (red, green, blue and alpha), and `out` is what the node outputs there.

A 9 x 9 box blur:

```tcx
input plate;
param int radius = 4 [0, 16];

vec4 sum = vec4(0.0);
for (int j = -radius; j <= radius; ++j)
    for (int i = -radius; i <= radius; ++i)
        sum += plate(x + i, y + j);
float n = float((2 * radius + 1) * (2 * radius + 1));
out = sum / n;
```

A generator, with no input:

```tcx
param vec3 colour = vec3(1.0, 0.5, 0.2) color;
param float scale = 0.01;

float n = fbm(vec2(float(x), float(y)) * scale, 5);
out = vec4(colour * (0.5 + 0.5 * n), 1.0);
```

There are two kinds of script, and the node works out which one you wrote:

- **Gather** scripts (almost all of them) compute each output pixel from whatever they read.
  They write `out`.
- **Scatter** scripts run once per *source* pixel and push values to output positions with
  `write(...)`, for jobs that have no inverse mapping, such as a forward warp along motion
  vectors. See [section 15](#15-scatter-scripts-write).

---

## 2. The node in the app

**Creating one.** Press Tab (or right-click) in the node graph, type "Script" and press
Enter. A new node starts as a pass-through of an input named `src`:

```tcx
input src;
out = src(x, y);
```

Without an input it renders at the scene format (S in the node graph: the scene settings;
1920 x 1080 in a new scene), unless its panel's **Own format** gives it a size of its own.

**Connecting.** Each `input` the script declares is a port on top of the node, labelled with its
name. Drag a pipe from another node's output to it. Connections are kept by name: reordering the
`input` lines keeps them; renaming an input drops its connection.

**The properties panel.** Double-click the node to open its panel. From top to bottom:

- **Disable.** Passes the first input through untouched (black without one), keeping the
  script and knobs; **D** in the node graph does the same.
- **Clamp black / white / alpha.** Checkboxes that clamp what the script writes: black clamps
  red, green and blue at 0 from below, white at 1 from above (both off by default); alpha
  clamps alpha to 0..1 (on by default). They never touch channels the script doesn't write,
  nor other layers such as depth or motion. Turn alpha off if you store data above 1 there.
- **Knobs.** One row per `param` (see [section 8](#8-params-the-nodes-knobs)).
- **Own format.** Off: without a first input the node renders at the scene format. On: at
  its own width and height.
- **The script editor.** Edit the script, then press **Ctrl+Enter** (or the Apply button) to
  compile and apply it. Until you apply it, the node keeps running the previous version. The
  **Script** button hides the knobs and shows the whole script at full height.
- **Save as macro...** saves the script as a named node type whose panel hides the code
  (see the [app guide](app.md#37-macros)).

**The script editor** checks your script 250 ms after you stop typing, without applying it:

- Errors are underlined in red and warnings in yellow. Hover for the message; the list under
  the editor shows them all, and clicking one moves the cursor there.
- **Completion** pops up after two letters, or with Ctrl+Space: functions with their
  signatures, your inputs and params, keywords, types and filters.
- **Signature help.** Inside a call's parentheses a label above the line shows the function's
  signature, with the argument you are typing in bold. Escape hides it.
- **Go to.** Ctrl+click (or F12) on a param name scrolls the panel to its knob and flashes it.
  On a function, input or variable, it jumps to its declaration.
- **Find and replace.** Ctrl+F and Ctrl+H.
- Ctrl+Z undoes your typing until you apply; after that, Edit > Undo undoes the applied change.

**When the script doesn't compile,** the node outputs black and its box in the node graph gets a
red outline with the first error. A required input that isn't connected gives an amber outline
and "needs plate".

**Viewing.** Select the node and press **1** to view it. Press **2** with another node selected
to compare the two (wipe, difference, side by side).

**Settings that aren't in the panel yet.** The frame window (see
[6.4](#64-reading-other-frames)) and the scatter settings (mode, depth tolerance) are set from
Python, scene files or `tc-render`; see [section 18](#18-outside-the-app-python-and-tc-render).

---

## 3. Coordinates and pixels

The conventions are Nuke's:

- The origin (0, 0) is the **bottom-left** corner of the format, and **y points up**.
- `x` and `y` in a script are whole numbers, the pixel's column and row.
- A pixel is a 1 x 1 square: pixel (3, 5) covers 3..4 horizontally and 5..6 vertically, so its
  **centre is at (3.5, 5.5)**. Reads with whole numbers read exact pixels; reads with real numbers
  interpolate, and `plate(float(x) + 0.5, float(y) + 0.5)` is exactly pixel (x, y).
- `width` and `height` are the size of the first input (or of the node's format when it has no
  input: its own, or the scene format). `format_width` and `format_height` are the format's (the display window): different
  from `width` and `height` when a plate has overscan or a tight data window.
- Files on disk are stored top row first; the Read node flips them, so you never have to.

The pixel inspector under the viewer shows the same coordinates you use in scripts.

---

## 4. The shape of a script

A script has declarations at the top, then the code that runs per pixel:

```tcx
// Declarations first (any order among themselves):
input plate;                          // inputs: the node's ports
optional input matte;
param float gain = 1.0 [0, 4] "Gain"; // params: the node's knobs

// Functions (call them only below their definition):
float luma(vec3 c) {
    return dot(c, vec3(0.2126, 0.7152, 0.0722));
}

// The per-pixel code:
vec4 p = plate(x, y);
float m = connected(matte) ? matte(x, y).a : 1.0;
out.rgb = mix(vec3(luma(p.rgb)), p.rgb, gain * m);
```

Everything that isn't a declaration or a function runs once for every output pixel. Code that
depends only on knobs and the frame (not on `x`, `y` or pixels) is computed once per tile, not
per pixel, so you don't need to move it out of the per-pixel code yourself.

Comments are `// to the end of the line` and `/* across lines */`.

---

## 5. The language

The syntax is C-like, close to GLSL.

### 5.1 Types

| Type | What it is |
|---|---|
| `bool` | `true` or `false` |
| `int` | 32-bit signed integer |
| `float` | 32-bit floating point (the default for pixel math) |
| `double` | 64-bit floating point (world positions, cameras, tight depth tests) |
| `vec2`, `vec3`, `vec4` | 2 to 4 floats |
| `dvec2`, `dvec3`, `dvec4` | 2 to 4 doubles |
| `mat3`, `mat4` | 3 x 3 and 4 x 4 float matrices |
| `dmat3`, `dmat4` | 3 x 3 and 4 x 4 double matrices |

Params also have the types `camera`, `colorspace`, `display` and `path`
([section 8](#8-params-the-nodes-knobs)). Local arrays and structs:
[5.8](#58-local-arrays) and [5.9](#59-structs).

### 5.2 Variables

```tcx
float a = 1.5;          // a type and a value: the value is required
vec3 c = vec3(0.5);     // one number fills every component
let k = a * 2.0;        // let: the type comes from the value (float here)
a += 1.0;               // = += -= *= /=
int i = 0;
i++;                    // ++ and -- (before or after)
out = vec4(c * k, 1.0);
```

### 5.3 Numbers and conversions

- `1`, `-3`, `42` are ints. `1.0`, `.5`, `2e-3` are real numbers.
- A real literal takes the type of whatever it meets: in `d > 0.0` with `d` a double it is a
  double; alone, or next to an int, it is a float. Suffixes force it: `1.0f` or `1.f` (float),
  `1.0d` (double).
- Conversions happen automatically only when they can't lose anything: int to float to double,
  and vecN to dvecN. Narrowing needs a constructor: `int(px)`, `float(d)`, `vec3(dv)`.
- `int(v)` truncates towards zero and saturates (huge values give the int range's ends, NaN
  gives 0).
- Text in quotes exists only where a colorspace, display, view or look is named
  ([section 12](#12-colour)) and in param labels and tooltips. Inside a label or tooltip, `\"`
  is a quote and `\\` a backslash.

### 5.4 Vectors and matrices

```tcx
vec4 p = vec4(1.0, 0.5, 0.25, 1.0);
vec3 c = p.rgb;            // swizzles: x y z w, or r g b a
vec2 v = p.xy;
float r = p.r;
vec4 q = vec4(c * 2.0, p.a);   // constructors combine pieces
mat3 m = mat3(1.0, 0.0, 0.0,   // row by row: three rows of three numbers,
              0.0, 1.0, 0.0,   // or mat3(row0, row1, row2) with vec3 rows
              0.0, 0.0, 1.0);
vec3 t = m * c;            // matrix times vector
out = vec4(t + transpose(m) * c, q.a);
```

- Constructors take exactly enough: `vec3(1.0)` fills every component, `vec4(c, 1.0)` combines
  pieces, but a matrix needs all its numbers (9 or 16) or all its rows: `mat4(1.0)` is an error.
- `M * v`, `v * M` and `M * M` work for matching sizes. `transpose(M)`; `inverse(M)` inverts a
  3 x 3 or 4 x 4 matrix (a singular one gives infinities or NaN).
- Matrix elements can't be read one by one yet: multiply by a unit vector
  (`(m * vec3(1.0, 0.0, 0.0)).y`) to get a column.

### 5.5 Operators

From the tightest to the loosest:

| Operators | Notes |
|---|---|
| `a.b`, `f(...)`, `a[i]` | members, calls, array elements |
| `**` | power, right to left: `2 ** 3 ** 2` is `2 ** 9`; `-x ** 2` is `-(x ** 2)`; `2 ** -1` works; the result is a float even for ints |
| `-a`, `!a`, `++a`, `--a` | |
| `*`, `/`, `%` | `%` takes two ints and truncates (C's rule); for reals, or a floored remainder, use `mod()` |
| `+`, `-` | |
| `<`, `<=`, `>`, `>=` | |
| `==`, `!=` | single numbers only; compare vectors component by component (`a.x == b.x`) |
| `&&` | stops early |
| `\|\|` | stops early |
| `c ? a : b` | `a` and `b` may be vectors |

Arithmetic runs exactly in the order you write it: `a + b + c` is `(a + b) + c`, and nothing is
reordered or fused. That is why a script gives the same bits on every machine and in every mode.

### 5.6 Statements

```tcx
input plate;
vec3 p = plate(x, y).rgb;
float total = 0.0;
for (int i = 0; i < 3; ++i) {
    float v = i == 0 ? p.r : i == 1 ? p.g : p.b;
    if (v < 0.0) continue;
    total += v;
}
int n = 0;
while (total > 1.0 && n < 8) {
    total *= 0.5;
    n++;
}
if (n == 8) return vec4(1.0, 0.0, 1.0, 1.0);  // magenta: never converged
else out = vec4(total);
```

`if`/`else`, `for`, `while`, `break`, `continue` and `return`. Conditions must be `bool`
(`if (n)` is an error; write `if (n != 0)`). Vectors and matrices are read by component
(`p.r`, `v.y`), not by index: `[i]` is only for array params.

### 5.7 Functions

```tcx
input plate;

float luma(vec3 c) {
    return dot(c, vec3(0.2126, 0.7152, 0.0722));
}

// out and inout parameters (GLSL rules): results come back through them.
void polar(vec2 p, out float r, out float angle) {
    r = length(p);
    angle = atan2(p.y, p.x);
}

vec4 tap(int i, int j) {          // functions may read inputs
    return plate(x + i, y + j);
}

float r = 0.0;
float a = 0.0;
polar(vec2(float(x) - 960.0, float(y) - 540.0), r, a);
out = vec4(vec3(luma(tap(1, 0).rgb)), 1.0) * (0.5 + 0.5 * sin(a * 6.0 + r * 0.05));
```

- Define a function before calling it (so there's no recursion). Declarations (`input`,
  `param`) may still come after functions.
- Arguments are copies, converted like assignments (widening only).
- `out` parameters start at 0, `inout` ones at the argument's value; both are copied back
  after the call, left to right. Their argument must be a variable, one component of a vector
  variable, or output channels (`setColour(out.rgb);`), of exactly the parameter's type.
- A function sees its own parameters and locals, the built-ins, params, inputs and `in`; not the
  script's variables or `out` (except through an `out` argument).
- A function that returns a value must return on every path, and its result must be used: a
  call on its own line is an error, unless the function also has `out` parameters. `void`
  functions are called only on their own line.
- A function may call `write(...)` (it then needs a vec4 value), and the script becomes a
  scatter.
- Calls cost nothing: they are inlined, and reads inside them are analysed like reads anywhere
  else.
- Input parameters: `input src` takes an input, `input p[]` an input array, so one helper reads
  whichever input the call passes. Inside, read them like inputs (`src(x + 1, y).rgb`,
  `p[i](x, y)`, `p.length`, `connected(src)`, `connected(p[i])`). The argument for `input src` is
  an input, `in`, an element of an input array (`plates[i]`, any index, picked when the call
  starts), or the caller's own input parameter; `input p[]` takes a whole input array. Each input
  still gets exactly the region its reads need.

```tcx
input fg;
input bg;
input plates[];

vec4 blur3(input src) {           // a 3x3 box of whichever input is passed
    vec4 s = vec4(0.0);
    for (int j = -1; j <= 1; j++)
        for (int i = -1; i <= 1; i++) s += src(x + i, y + j);
    return s / 9.0;
}
float coverage(input p[]) {       // how many of the array's inputs are connected
    int n = 0;
    for (int i = 0; i < p.length; i++) if (connected(p[i])) n++;
    return float(n);
}
out = mix(blur3(bg), blur3(fg), fg(x, y).a) * coverage(plates);
```

### 5.8 Local arrays

```tcx
input src;
float v[9];                              // nine zeros
int dx[] = {-1, 0, 1};                   // the list's length
for (int j = 0; j < 3; j++)
    for (int i = 0; i < 3; i++) v[j * 3 + i] = src(x + dx[i], y + dx[j]).g;
for (int i = 1; i < v.length; i++)       // an insertion sort: the median is v[4]
    for (int k = i; k > 0 && v[k - 1] > v[k]; k--) { float t = v[k]; v[k] = v[k - 1]; v[k - 1] = t; }
out = vec4(vec3(v[4]), 1.0);
```

- 1 to 65536 elements of any type, per pixel, and at most 256 KB of arrays per pixel in all
  (`vec4 v[16384]`; a function's arrays count once per call). `v.length` is the count; a bare
  `v` is an error.
- Indices computed at run time clamp to the array, as everywhere in the language.
- An element can be an `out` argument (`polar(p, r[i], a[i])`), and a local array can be passed
  to an array parameter (`float sum(float v[9])`).
- Reads at offsets kept in an array (`src(x + dx[i], y)`) still get exact regions.

### 5.9 Structs

```tcx
struct Hit {
    vec3 p;
    float d;
    int id;
};

Hit closer(Hit a, Hit b) { return a.d <= b.d ? a : b; }

Hit h = Hit(vec3(1.0), 2.5, 3);          // every field, in order
Hit g = h;                               // a copy
g.d = 1.0;                               // fields are assigned like variables
g.p.x += 0.5;
out = vec4(closer(h, g).p, 1.0);
```

- Declare a struct at the top level, before its uses. Fields are values (scalars, vectors,
  matrices), earlier structs (`struct Seg { Hit a; Hit b; };`, then `s.a.p.x`), or fixed arrays
  of either (`struct Poly { vec2 pts[8]; int n; };`, then `p.pts[i].x`, `p.pts.length`,
  `bag.polys[k].pts[i]`). A struct holds at most 65536 values.
- `Hit(...)` takes every field in order, converted like assignments (a struct field takes a
  struct: `Seg(Hit(...), h)`; an array field an array of its type and length: a local array,
  another struct's array field or a uniform array, `Poly(corners, 4)`).
- `Hit h;` without a value starts with every field at 0 (only structs: other variables need a
  value).
- An array field is read and written an element at a time (`p.pts[i] = v;`, as out arguments) and
  can be passed to array parameters (`float sum(vec2 v[8])`, `sum(p.pts)`); a bare `p.pts` is an
  error. Copies of long array fields (over 64 elements) run as loops, so they compile quickly.
- Struct values are copies: assigning, passing (`in`) and returning copy every field. `out` and
  `inout` struct parameters work as for other types.
- `?:` picks between two values of the same struct. There is no arithmetic or comparison on
  whole structs.
- Arrays of structs work like other local arrays: `Hit hits[4];` (every field 0),
  `Hit hits[] = {Hit(...), Hit(...)};`, `hits[i].d += 1.0;`, `hits[i] = h;`, elements as `out`
  arguments, and `float nearest(Hit hs[4])` parameters.
- They cost nothing at run time: each field is its own variable (an array of structs is an
  array per field).

---

## 6. Inputs: reading pixels

### 6.1 Declaring inputs

```tcx
input plate;               // one input
input fg, bg;              // two at once
optional input matte;      // may stay unconnected (reads 0 everywhere)
input layers[];            // an input array: a port per connection

float m = connected(matte) ? matte(x, y).a : 1.0;
vec4 sum = vec4(0.0);
for (int i = 0; i < layers.length; ++i) sum += layers[i](x, y);
out = mix(bg(x, y), fg(x, y), m) + sum;
```

- The order of `input` lines is the order of the ports.
- The **first** input sets the output's size (its region), `width` and `height`, and the
  channels that pass through ([7.2](#72-channels-and-pass-through)).
- A plain `input` is **required**: until it is connected the node is empty and says what it
  needs. `optional input` may stay unconnected, and then reads 0. `connected(matte)` tells you
  whether it is.
- **Input arrays** (`input layers[];`, any number of them, anywhere among the inputs) grow as
  you connect them, like Nuke's Merge: the node always shows one free port per array (after
  the other inputs). `layers.length` is how many there are
  (a constant), `layers[i](x, y)` reads element i (an index out of range reads 0), and
  `connected(layers[i])` tells you whether one is connected.
- Elements of an array are optional: a hole between connected ones reads 0. A required array
  with no connection at all makes the node wait for one. Connecting the free port, or
  disconnecting the last element, recompiles the script with the new length (a fraction of a
  second).
- A script without inputs is a generator: it renders over the node's format (the scene format
  unless the panel's Own format is on).
- **Labels and tooltips:** `input plate "Plate" tooltip "The background";` shows "Plate" on
  the port and the note on hover (in any order with `max` and `frames`); connections, scenes
  and messages keep the name `plate`.
- Input names follow the same rules as variable names, and can't clash with params, built-ins
  or functions.

`in` is the first input at the current pixel: `in` is `plate(x, y)` when `plate` is declared
first. It can also be read elsewhere like an input (`in(px, py)`), and `connected(in)` asks
about the first input.

### 6.2 Exact reads

With whole-number positions you get exactly that pixel:

```tcx
input plate;
vec4 p   = plate(x, y);          // rgba of this pixel
vec4 l   = plate(x - 1, y);      // the pixel to the left
vec3 c   = plate(x, y).rgb;      // only red, green, blue
float a  = plate(x, y).a;
vec2 gb  = plate(x, y).gb;       // any 1 to 4 of r g b a, in any order
out = vec4(c, a) + vec4(l.rgb, 0.0) * 0.0 + vec4(gb, 0.0, 0.0) * 0.0 + p * 0.0;
```

Positions outside the input clamp to its edge (the edge pixel repeats).

### 6.3 Other layers and channels

Channels follow Nuke's naming: `rgba.red`, `depth.Z`, `motion.u`, `diffuse.red` and so on. Read
a layer's channel with `.layer.channel`:

```tcx
input plate;
double z  = plate(x, y).depth.Z;
float  mu = plate(x, y).motion.u;
float  dr = plate(x, y).diffuse.red;
out = vec4(float(z) * 0.001, mu, dr, 1.0);
```

A channel the input doesn't have reads 0. Channel names from files are converted when read:
`R G B A` become `rgba.red` ... `rgba.alpha`, `Z` becomes `depth.Z`, `diffuse.R` becomes
`diffuse.red`, and in multi-part EXRs a part's name becomes its layer.

### 6.4 Reading other frames

Add a frame as the third argument:

```tcx
input plate;
vec4 prev = plate(x, y, frame - 1);
vec4 next = plate(x, y, frame + 1);
out = (prev + plate(x, y) + next) / 3.0;
```

`frame` is the frame being rendered. When the frame is `frame` plus or minus a constant, the
node knows exactly which frames to load. So it does when the frame comes from an `int` param:
`frame + offset`, `frame - offset`, or `hold_frame` alone, also either side of a `?:`
(`hold ? hold_frame : frame + offset`, the FrameOffset macro): it loads the frames the knobs give
at each frame. When it is computed some other way (a loop, arithmetic on the knob, a pixel
value), the node needs to know how far it may reach. Either:

- declare a **frame radius** on the input: `input plate frames 2;` clamps every read of `plate`
  to frame - 2 .. frame + 2 and loads those frames (a constant or an `int` param); or
- set the node's **frame window** (from Python or `tc-render --frame-window`): the frames around
  the current one it loads for computed reads.

Without either, a computed frame gives a warning and reads only the frames the node loaded. A
frame that isn't loaded reads 0.

### 6.5 Filtered reads: real positions

With real-number positions the read interpolates. The default filter is bilinear; name another
as the last argument:

```tcx
input plate;
param vec2 offset = vec2(10.3, -4.7);

vec2 p = vec2(float(x), float(y)) + 0.5 - offset;   // pixel centres are at i + 0.5
vec4 a = plate(p.x, p.y);                  // bilinear
vec4 b = plate(p.x, p.y, cubic);           // a filter
vec4 c = plate(p.x, p.y, frame - 1, lanczos4); // a frame and a filter
out = (a + b + c) / 3.0;
```

Real positions are floats, or doubles if either position is a double. See
[section 10](#10-filters) for every filter.

### 6.6 Read radius: `max`

`input plate max 16;` promises that every read of `plate` stays within 16 pixels of the pixel
being computed (the node clamps reads to that box if your math goes further). That lets the
node prove where you read, which makes data-dependent reads, such as a warp along motion
vectors, much faster: it loads only what's needed and reads it from a fast local copy. The
radius can be a constant (0 to 65536) or an `int` param. Combine it with a frame radius in
either order: `input plate max 16 frames 2;`. It works on optional inputs and input arrays too
(`input layers[] max 2;` applies to every element). Exact positions clamp to x - r .. x + r;
filtered ones to the pixel centre plus or minus r (a NaN position reads at the low edge).

```tcx
input plate max 16;
vec2 mv = vec2(plate(x, y).motion.u, plate(x, y).motion.v);
out = plate(float(x) + 0.5 - mv.x, float(y) + 0.5 - mv.y, cubic);
```

### 6.7 Feedback: the node's own earlier frames

```tcx
input src;
feedback prev start 1;              // the node's own output, read at earlier frames
param float decay = 0.9 [0, 1];
out = src(x, y) + prev(x, y, frame - 1) * decay;   // a trail that fades
```

`feedback prev start 1;` gives the script its own output as an input named `prev`, readable
only at earlier frames (`frame - 1`, `frame - 3`: a constant offset of at least 1). Frames
before `start` (a constant or an `int` param) read 0. It is no port on the node and nothing to
connect. With it, simulations (particles, trails, growth, ink spreading) are a script: frame
N is computed from frame N - 1.

- Rendering frame 100 the first time computes frames 1 to 99 first, forward; their images stay
  in memory, so playing forward costs one frame at a time. Going back to a frame you've seen is
  instant; past what fits in memory, checkpoints are kept and the frames between are computed
  again from the nearest one.
- An edit at a frame changes that frame and every later one, not the earlier ones.
- `prev` reads any channel the script writes, so extra channels can carry state from frame to
  frame (`out.state.speed = ...;` and `prev(x, y, frame - 1).state.speed`).
- It takes `max N`, a label and `tooltip` like an input; not in scatter scripts.

The particles and ink splatter examples ([Examples](examples.md)) are built on it.

---

## 7. Output: writing pixels

### 7.1 `out` and `return`

`out` is the output pixel. Assign all of it, or parts:

```tcx
input plate;
out = plate(x, y);          // a vec4 (or one number for all four)
out.rgb *= 2.0;             // some channels
out.a = 1.0;
out.depth.Z = 100.0;        // another layer's channel
float g = out.g;            // reading out gives its current value
```

`return v;` is `out = v;` followed by stopping; `return;` stops and outputs `out` as it is.

### 7.2 Channels and pass-through

- Every channel you write **starts as the first input's value** at (x, y) (or 0 without one),
  so `out.r = 0.0;` changes only red.
- The node outputs the first input's channels, plus any new ones you write (`out.motion.u`
  adds a `motion` layer).
- Channels you don't write pass through from the first input untouched (depth, motion and any
  AOVs), at no cost to your script.

### 7.3 Clamps

The panel's Clamp checkboxes ([section 2](#2-the-node-in-the-app)) apply to what the script
writes, after it runs: black and white to red, green and blue; alpha to alpha. Other layers
(depth, motion, AOVs) and passed-through channels are never clamped. NaN stays NaN. Toggling a
clamp re-renders without recompiling.

---

## 8. Params: the node's knobs

### 8.1 Declaring params

```tcx
param float gain = 1.0;                     // a float knob
param vec3 tint = vec3(1.0, 0.9, 0.8);      // three fields
param int steps = 8;
param bool invert;                          // no default: false (0)
param mat3 m;                               // nine fields
param float weights[16];                    // an array (fixed size; values from Python or key files)

vec3 c = tint * gain * float(steps);
out = vec4(invert ? 1.0 - c : c, weights[0] + (m * vec3(1.0)).x);
```

- Any language type works, and fixed arrays of them (1 to 65536 elements). An array has no
  default: it starts at 0, and its values come from Python or key files; the panel shows only a
  summary. `weights[i]` with an index out of range reads the nearest element.
- The default must be a constant: numbers, `true`/`false`, `-` and constructors of them.
  Without a default it is 0.
- Params are read-only in the script.
- Recompiling keeps a knob you set or animated as long as a param with that name and shape is
  still declared. An untouched knob follows a changed default. A script that fails to compile
  keeps every knob as it was.
- Names follow the variable rules and can't clash with inputs, built-ins or functions.

### 8.2 Hints: range, label, colour, hidden, tooltip

After the default (or the name):

```tcx
param float gain = 1.0 [0, 4] "Gain";                 // a slider from 0 to 4, a label
param int samples [1, 64];                            // a range without a default
param vec3 tint = vec3(1.0) "Tint" color tooltip "Multiplies the plate";
param int seed = 7 hidden;                            // not shown in the panel

out = vec4(tint * gain, float(samples + seed));
```

| Hint | Effect |
|---|---|
| `[lo, hi]` | the slider's range (typing a value outside it is fine); not for bools; low below high |
| `"Label"` | the knob's label instead of its name |
| `color` (or `colour`) | vec3/vec4 only: a colour swatch beside the fields |
| `hidden` | no row in the panel ("Show N hidden" brings it back); Python, scenes and expressions still use it |
| `tooltip "text"` | shown on hover |

`color`, `hidden`, `tooltip` and the label may come in any order. A colour swatch shows the
value as the viewer displays it (through the viewer's OCIO display and view); clicking it opens
a colour picker in display values, and the choice is converted back to linear values. The
fields always show the linear numbers.

### 8.3 Animation

Every knob component can be animated. In the panel, the ◆ button sets a key at the current
frame on every component (on a key frame it deletes it); right-click for more. Once a knob is
animated, editing it sets a key at the current frame (auto-key). Fields are tinted blue when
animated and cyan on a key frame. Keys are edited in the Curve Editor tab, beside the node
graph.

Interpolations are constant, linear and smooth (a cubic that never overshoots, unless you
set the tangents yourself in the curve editor). Before the first key and after the last, the
value holds. `int` and `bool` knobs round when read.

### 8.4 Knob values at other frames: `name@(f)`

`gain@(frame - 1)` is the knob's value one frame earlier; any `int` frame works. Not for
arrays. Frames at a constant offset from `frame` are known to the node; for a computed frame
(`cam@(f)` in a loop over `f`), set the node's frame window to cover them, or it warns and
reads the nearest frame it evaluated.

```tcx
input plate;
param float gain = 1.0;
float smoothGain = (gain@(frame - 1) + gain + gain@(frame + 1)) / 3.0;
out = plate(x, y) * smoothGain;
```

### 8.5 Knob expressions

Right-click a field > Set expression... links a knob component to other knobs:
`grade.gain * 2 + frame`, `blur.size.x`, `sin(frame * 0.1)`. Remove expression takes it off.

- **Syntax:** numbers, `frame`, `pi`, parentheses, `+ - * /`, `%` (floored, like `mod`) and `**`
  (as in scripts), and the functions `sin cos tan asin acos atan atan2 sqrt exp log pow abs
  floor ceil round fract sign min max clamp lerp mix mod`. Evaluated in double precision.
- **References:** `Node.param` (the same component as the one being computed) or
  `Node.param.x` (a component: `x y z w`, `r g b a`, or a number). Only numeric params.
  Another node's measured outputs too: `stats.whites` ([8.7](#87-measuring-the-image-output-and-measure)).
- **Other frames:** `grade.gain@(frame - 1)`, `stats.level@(1001)`: any expression in the
  parentheses, rounded to a frame.
- Evaluated at each frame, so renders and the cache see the result; an edit of a referenced
  knob re-renders the nodes that use it.
- Renaming a node rewrites the expressions that name it. A reference to a removed node falls
  back to the knob's own value. Scripts that would form a cycle are refused when you set
  them.
- A field with an expression is purple, with the expression as its tooltip. Scenes and undo
  keep them.

### 8.6 Special param types

| Declaration | Knob | Used with |
|---|---|---|
| `param camera cam;` | translate, rotate, order, focal, haperture | `project`, `unproject`, `cam.rotation`, ... ([13](#13-cameras)) |
| `param colorspace src = "ACEScg";` | a menu of the OCIO config's colorspaces | `color_transform` ([12](#12-colour)) |
| `param display dv;` | a display menu and a view menu | `color_display` ([12](#12-colour)) |
| `param path p;` | shapes drawn in the viewer | `draw`, `fill`, `path_at`, ... ([14](#14-paths-drawing-shapes)) |
| `param circle c;` | center, radius, rotation, and handles in the viewer | `c.center`, `c.radius`, `c.rotation` |
| `param channel ch from matte;` | a menu of an input's channels | `matte(x, y).ch` |

These take an optional `"Label"` but no range or array length, and they aren't values: `cam`,
`src`, `dv`, `p`, `c` or `ch` alone is an error, and they can't be passed to your own
functions. Colorspace, display and channel knobs can't be animated; cameras, paths and circles
can (`cam@(f)` and `c@(f)` read them at another frame; paths have no `@`).

**Choice** knobs are a menu that is an `int` in the script:

```tcx
param choice mode {"Add", "Screen", "Max"} = "Screen" "Blend";
input a, b;
vec4 p = a(x, y);
vec4 q = b(x, y);
out = mode == 0 ? p + q : mode == 1 ? p + q - p * q : max(p, q);
```

The options are texts in braces right after the name; the default is an option's text or its
index (0 without one). The script compares the index; out-of-range values (from Python or a
scene) are clamped to an option. Python takes `set("mode", "Max")` or an index.

**Circle** knobs are an ellipse you can drag in the viewer (handles: the
[app guide](app.md#67-overlays-circles-and-paths)):

```tcx
param circle area = circle(vec2(960, 540), vec2(300, 150), 0.0) "Area";
vec2 d = vec2(float(x), float(y)) + 0.5 - area.center;
float a = -area.rotation * 6.2831853;              // rotation in turns: 1 = 360 degrees
vec2 q = vec2(d.x * cos(a) - d.y * sin(a), d.x * sin(a) + d.y * cos(a)) / area.radius;
out.a = length(q) <= 1.0 ? 1.0 : 0.0;
```

`area.center` (vec2, pixels), `area.radius` (vec2: the half-axes before rotating) and
`area.rotation` (turns, counter-clockwise). The default is optional (center (960, 540), radius
200, rotation 0); one number fills a vec2.

**Channel** knobs pick a channel at render time, without recompiling:

```tcx
optional input matte;
param channel mask = "rgba.alpha" from matte "Mask channel";
out.a = connected(matte) ? matte(x, y).mask : 1.0;
```

`matte(x, y).mask` reads the picked channel as one number (exact or filtered, any frame). The
menu lists the `from` input's channels (the first input's without `from`); a name the input
doesn't have reads 0. Only the picked channel is requested upstream.

### 8.7 Measuring the image: `output` and `measure`

A script can measure something about its whole image, use the result, and publish it for other
nodes' knobs:

```tcx
input plate;
output int whites "White pixels";
output float peak "Brightest";

measure {
    float v = min(in.r, min(in.g, in.b));
    if (v >= 1.0) whites += 1;
    peak = max(peak, v);
}

out.rgb = in.rgb / max(peak, 0.001);
```

`output <type> name ["Label"] [tooltip "text"] [hidden];` declares the value, next to the params:
`int`, `float`, `double` or one of their vectors, without a default. The `measure` block (one per
script) runs once per pixel of the node's image, before `out`. The panel shows each value,
read-only, under **Measured** (not the `hidden` ones).

**In the block** you have `in`, inputs, params, built-ins, your own functions and local variables;
`return;` skips the pixel. An output can only be written, in one of three ways:

| Write | Result |
|---|---|
| `n += v;` or `n++;` | the sum |
| `lo = min(lo, v);` | the smallest |
| `hi = max(hi, v);` | the largest |

One way per output; a component works too (`far.x = max(far.x, v)`). Pixels run in parallel, which
is why nothing else is allowed. For an average, divide: `level / float(width * height)`. If no
pixel contributes, the value is 0. Min and max skip NaN; a NaN in a sum makes the sum NaN. An int
sum stops at the int range's end.

**Outside the block** an output is a number like a param, the same for every pixel. In another
node, right-click a knob > Set expression... and write `stats.whites / 1000` (`stats` is the
measuring node; no pipe is needed). A single value can drive any component of a vector.
Loops are refused: a node can't use a value that depends on its
own result. Nor can a measured value choose which frames are read (a frame offset, `frames r`),
as those must be known before anything renders.

**Other frames.** `level@(f)` is the value at frame `f`. This matches every frame's brightness to
a reference frame (`examples/scripts/deflicker.tcx`):

```tcx
input plate;
param int ref = 1001 "Reference frame";
output float level;
measure { level += dot(in.rgb, vec3(0.2126, 0.7152, 0.0722)); }
out.rgb = in.rgb * (level@(ref) / max(level, 0.001));
```

- A frame made of `frame`, whole numbers and `int` params with `+ - min max clamp` is worked out
  exactly, and only those frames are measured.
- Any other frame, such as one from a loop, needs a range in the declaration:
  `output float level frames 2;` measures 2 frames either side (0 to 256, or an `int` param).
- Before a sequence's first file there is nothing to measure, and the render fails with "file not
  found". `level@(max(frame - 1, first))` avoids it. `frames N` always measures its whole range, so
  write a rolling average near the start as separate reads.
- A file that isn't there fails the measurement wherever it is upstream, also when it is merged
  with images that are there or is an input a script doesn't pick at the moment: a total without
  it would look like an answer. Disabled nodes don't count.
- In knob expressions: `stats.level@(1001)`, `stats.level@(frame - 1)`. The `@` works on ordinary
  knobs there too.
- The block itself can't read outputs.

**What it costs.** The whole image is measured at full resolution, even when the viewer is zoomed
out, so the value never depends on the zoom. A count over a cached 1080p plate takes about 1.2 ms
(12 threads), but everything above it has to render in full once. The value is then kept until
something it depends on changes. After an upstream edit, nodes that use the value render again even
if the number stays the same.

---

## 9. Built-in variables and functions

### 9.1 Variables

| Name | Type | Value |
|---|---|---|
| `x`, `y` | int | the pixel being computed |
| `frame` | int | the frame being rendered (rounded) |
| `width`, `height` | int | the first input's size, or the format's |
| `format_width`, `format_height` | int | the format's size (the display window), what cameras project onto |
| `in` | vec4 | the first input at (x, y) |
| `out` | pixel | the output ([section 7](#7-output-writing-pixels)) |
| `pi` | - | in knob expressions only; in scripts write `3.14159265358979` |

### 9.2 Maths

Functions work on scalars and, component by component, on vectors. Where an argument is a single
number and the others are vectors, it applies to every component (`mix(a3, b3, 0.5)`). Int
arguments are converted to float, except in `abs`, `min`, `max`, `clamp`, `sign` and `mod`,
which keep ints as ints. `float` arguments give a float result and `double` ones a double.

| Function | Result |
|---|---|
| `sin(v)`, `cos(v)`, `tan(v)` | radians |
| `atan2(y, x)` | the angle of (x, y), -pi..pi |
| `sqrt(v)`, `exp(v)`, `log(v)` | as in C (`log` is the natural logarithm) |
| `pow(a, b)`, `a ** b` | a to the power b (always real) |
| `floor(v)`, `ceil(v)` | round down, round up (results stay real) |
| `fract(v)` | `v - floor(v)` |
| `abs(v)` | absolute value |
| `sign(v)` | -1, 0 or 1 (NaN gives 0) |
| `min(a, b)` | GLSL's `b < a ? b : a`: with a NaN, the result depends on the order (`min(NaN, 1)` is NaN, `min(1, NaN)` is 1) |
| `max(a, b)` | GLSL's `a < b ? b : a`, the same NaN rule |
| `clamp(v, lo, hi)` | `min(max(v, lo), hi)`; a NaN `v` stays NaN |
| `mod(a, b)` | the remainder with `b`'s sign, `a - b * floor(a / b)`: `mod(-7, 3)` is 2; ints by 0 give 0 |
| `step(edge, v)` | 0 when `v < edge`, else 1 |
| `smoothstep(e0, e1, v)` | 0 at e0, 1 at e1, smooth (`t * t * (3 - 2 * t)`) between; with `e0 == e1` it is `step(e0, v)` |
| `mix(a, b, t)` | `a + (b - a) * t` (not clamped) |
| `lerp(a, b, t)` | the same as `mix` |
| `lerp(a, b, c, d, t)` | Nuke's five-argument form: the line through (a, b) and (c, d) at t, `b + (t - a) * (d - b) / (c - a)`; not clamped; `a == c` gives b |
| `fit(v, lo, hi, nlo, nhi)` | Houdini's: `v` clamped between lo and hi (either order), mapped so lo goes to nlo and hi to nhi; `lo == hi` gives nlo |
| `dot(a, b)` | dot product |
| `cross(a, b)` | cross product (vec3) |
| `length(v)` | length of a vector |
| `hypot(v)` | `length` for a vec2 or vec3: `sqrt(x*x + y*y)`, `sqrt(x*x + y*y + z*z)` (the same bits) |
| `normalize(v)` | `v / length(v)` |
| `transpose(M)` | transposed matrix |
| `inverse(M)` | inverse of a 3 x 3 or 4 x 4 matrix (singular: infinities or NaN) |

Camera, colour, path and noise functions have their own sections:
[11](#11-random-numbers-and-noise), [12](#12-colour), [13](#13-cameras),
[14](#14-paths-drawing-shapes). `connected(input)` is in [6.1](#61-declaring-inputs).

Division and remainder of ints by 0 give 0. Int overflow wraps around.

### 9.3 Reserved names

Built-in function names, filter names, rotation orders (`xyz` ... `zyx`), colour keywords
(`forward`, `inverse`, `rec601`, `rec709`, `rec2020`) and type words (`camera`, `colorspace`,
`display`, `path`, `choice`, `circle`, `channel`) can't be used as variable names. The editor tells you when you try.

---

## 10. Filters

Pass a filter's name as the last argument of a read with real positions (or of `write`). The
names are Nuke's.

| Filter | Footprint | Character |
|---|---|---|
| `impulse` | 1 x 1 | nearest pixel, no interpolation |
| `bilinear` | 2 x 2 | the default; soft |
| `cubic` | 4 x 4 | B-spline-like, smooth |
| `keys` | 4 x 4 | sharper cubic |
| `simon` | 4 x 4 | sharp cubic |
| `rifman` | 4 x 4 | sharpest cubic, rings |
| `mitchell` | 4 x 4 | Mitchell-Netravali, balanced |
| `parzen` | 4 x 4 | very soft |
| `notch` | 4 x 4 | soft, suppresses aliasing |
| `lanczos4` | 4 x 4 | windowed sinc, sharp |
| `lanczos6` | 6 x 6 | sharper |
| `sinc4` | 8 x 8 | sharpest, rings most |

Every tap clamps to the input's edge. A read at a NaN or infinite position gives NaN with every
filter.

---

## 11. Random numbers and noise

All of these give the same values on every machine, in every mode, at every zoom level.

| Function | Result |
|---|---|
| `random(a[, b, c, d])` | a number from 0 up to (not including) 1, a hash of one to four arguments (ints, floats or doubles, by their bits: `random(1)` and `random(1.0)` differ) |
| `noise(p[, seed])` | gradient (Perlin-style) noise for a float, vec2 or vec3 position (double versions computed in double), about -1..1, 0 at whole numbers |
| `fbm(p, octaves[, seed])` | layered noise: each octave twice the frequency at half the amplitude (octaves clamped to 1..16), each with its own seed, normalised to about -1..1 |
| `worley(p[, seed])` | cellular noise (F1): the distance from a 2D position to the nearest feature point, one per cell (3 x 3 cells searched); 0 at a feature point, about 0.5 on average for unit cells |
| `curl(p[, seed])` | the 2D curl of `noise`: (dN/dy, -dN/dx) by central differences, so its flow has no divergence (a 2D position, a vec2 result) |
| `simplex(p[, seed])` | Stefan Gustavson's simplex noise for a vec2, vec3 or **vec4** position (double versions in double), about -1..1 |
| `simplex_fbm(p, octaves[, seed])` | layered simplex noise, `fbm`'s rule (octaves 1..16, twice the frequency at half the amplitude, seed + octave), normalised |

The seed is an int, 0 when left out. Int positions are converted to float.

4D noise makes seamless loops: move the last two coordinates round a circle, and a whole loop
later is the same frame bit for bit (the noise loop example, [Examples](examples.md)):

```tcx
param int period = 96;
float a = 6.2831853 * float(frame % period) / float(period);
out = vec4(simplex_fbm(vec4(float(x) / 400.0, float(y) / 400.0, cos(a), sin(a)), 4) * 0.5 + 0.5);
```

```tcx
input plate;
param float amount = 0.05;
param float scale = 0.02;

float grain = random(x, y, frame) - 0.5;            // per pixel, per frame
float clouds = fbm(vec3(float(x) * scale, float(y) * scale, float(frame) * 0.05), 4, 7);
out.rgb = plate(x, y).rgb * (1.0 + amount * (grain + clouds));
```

---

## 12. Colour

tech-comper uses OpenColorIO. The config is the scene's (its scene settings), else `$OCIO`,
else OCIO's built-in ACES config (working space ACEScg). Pixels in scripts are in the working
space: Read nodes convert files into it.

### 12.1 Colour transforms

```tcx
input plate;
param colorspace src = "sRGB Encoded Rec.709 (sRGB)";
param display dv;

vec3 a = color_transform(plate(x, y).rgb, "ACEScg", "ACEScct");     // between colorspaces
vec3 b = color_transform(a, "ACEScct", "ACEScg");
vec3 c = color_transform(b, src, "ACEScg");                         // a colorspace param
vec3 d = color_display(c, dv, forward);                             // to a display, via a display param
vec3 e = color_display(c, "sRGB - Display", "ACES 1.0 - SDR Video", forward);
vec3 f = color_display(e, "sRGB - Display", "ACES 1.0 - SDR Video", inverse); // and back
out.rgb = mix(d, f, 0.5);
```

| Function | Result |
|---|---|
| `color_transform(c, from, to)` | an OCIO conversion between colorspaces |
| `color_display(c, display, view, forward \| inverse[, space])` | to a display's view (or back); `space` is the scene side, default the working space |
| `color_display(c, dv, forward \| inverse[, space])` | the same with a `param display` |
| `color_look(c, "Look", forward \| inverse[, space])` | an OCIO look |
| `color_cdl(c, slope, offset, power, saturation)` | an ASC CDL: per channel `c * slope + offset`, then to the power (negative values pass unchanged), then saturation around Rec.709 luma; slope, offset and power are a vec3 or one number |

- `c` is a vec3 or vec4 (alpha passes through), float or double.
- Colorspaces, displays, views and looks are names in quotes or the matching params. They are
  checked against the current config while you type, with suggestions for typos. A
  `param colorspace` left empty means its default, or the working space without one; a
  `param display` left empty means the config's default display and view.
- The config is the same everywhere in the session; scripts that use colour re-render when it
  changes.

### 12.2 Colour models

`rgb_to_X(c)` and `X_to_rgb(c)` for:

| X | Notes |
|---|---|
| `hsv`, `hsl`, `hsi` | hue, saturation, value / lightness / intensity; hue 0..1 |
| `cmy` | 1 - rgb |
| `xyz`, `yxy` | CIE XYZ and xyY, D65, from the working space's primaries (ACEScg white is D65 white) |
| `lab`, `lch` | CIE Lab / LCh relative to D65, L 0..100, LCh hue in degrees |
| `luv`, `lchuv` | CIE Luv / LCh(uv), the same conventions |
| `oklab`, `oklch` | Oklab and its LCh (hue in degrees) |
| `ypbpr` | Y 0..1, Pb and Pr -0.5..0.5; a second argument picks the standard: `rec601`, `rec709` (default) or `rec2020` |
| `ycbcr` | video range as 0..1 numbers (Y 16..235 / 255, Cb and Cr 16..240 / 255); the same choice of standard |
| `yiq`, `yuv` | NTSC YIQ, PAL YUV |
| `ictcp` | BT.2100 ICtCp: I, Ct, Cp from the working space's linear RGB, through BT.2020 and PQ with 1.0 = 100 nits (white is I 0.508) |
| `uvprime` | (Y, u', v') CIE 1976 chromaticity, the same triple layout as `yxy` (D65 for black) |

The CIE models (`xyz`, `yxy`, `lab`, `lch`, `luv`, `lchuv`, and Oklab, which starts from XYZ)
use the working space's primaries; the others work on the numbers as they are. Alpha passes
through.

```tcx
input plate;
param float hueShift = 0.1;
vec3 hsv = rgb_to_hsv(plate(x, y).rgb);
hsv.x = fract(hsv.x + hueShift);
out.rgb = hsv_to_rgb(hsv);
```

---

## 13. Cameras

`param camera cam;` is a camera knob with Nuke's conventions: translate, rotate (degrees),
rotation order (default ZXY), focal length (default 50 mm) and horizontal aperture (default
24.576 mm). It is keyed like any knob, or from a Nuke `.chan` export with
`tc-render --keys-file cam=shot.chan` (columns: frame, tx ty tz rx ry rz, and focal when there's
one more).

| Script | Result |
|---|---|
| `cam.rotation` | dmat3, camera to world |
| `cam.position` | dvec3 |
| `cam.focal`, `cam.haperture` | double |
| `cam@(f)` | the camera at frame f: `cam@(f).rotation`, `project(cam@(f), P)` |
| `project(cam, P)` | dvec3(pixel x, pixel y, depth) of world point P; in front when depth > 0 |
| `unproject(cam, px, py, depth)` | the world point at that pixel and depth |
| `rotation(angles[, order])` | a rotation matrix from Euler angles (degrees), order `xyz` ... `zyx` |

- The camera looks down -Z with y up. Rotation order `zxy` rotates about z first, then x,
  then y.
- The aperture spans the format's width (`format_width`: the display window, not the
  overscan), with square pixels, and the camera's centre is the format's; there's no vertical
  aperture or film-fit choice yet. Plates with overscan or a tight data window project like the
  full frame.
- Depth is the distance along the view axis (not Nuke's 1/z).
- `project` returns pixel positions with centres at i + 0.5, so `plate(p.x, p.y)` reads exactly
  where the point lands.
- The derived values (`cam.rotation` and the others) are computed once per frame, not per
  pixel. `rotation(angles, order)` on doubles gives exactly `cam.rotation`'s numbers.
- The order names `xyz xzy yxz yzx zxy zyx` are reserved; `.xyz` swizzles still work.

```tcx
// Reprojection cleanup: average this pixel's world point as seen in nearby frames.
// Set the node's frame window to -10..10 (Python: e.frame_window = (-10, 10)): cam@(f) is
// evaluated at computed frames.
input plate frames 10;
param int offset = 10 [1, 10];
param camera cam;

double d = plate(x, y).depth.Z;
if (!(d > 0.0 && d < 1e30)) return vec4(0.0);
dvec3 w = unproject(cam, x + 0.5, y + 0.5, d);
dvec3 sum = dvec3(0.0);
int n = 0;
for (int f = frame - offset; f <= frame + offset; f++) {
    if (f == frame) continue;
    dvec3 p = project(cam@(f), w);
    if (p.z <= 0.0 || p.x < 0.5 || p.y < 0.5 || p.x > width - 0.5 || p.y > height - 0.5) continue;
    double dn = plate(int(floor(p.x)), int(floor(p.y)), f).depth.Z;
    if (abs(dn - p.z) > 0.01 * p.z) continue;     // occluded in that frame
    sum += plate(p.x, p.y, f).rgb;
    n++;
}
if (n > 0) return vec4(sum / double(n), 1.0);
out = vec4(0.0);
```

---

## 14. Paths: drawing shapes

`param path p;` holds Bezier shapes that you draw in the viewer. Scripts draw them, fill them,
measure distances to them and move things along them.

### 14.1 Drawing in the viewer

In the node's panel, the path's row has an **Edit** button. With it on, the viewer is a pen:

- Click on empty space to add a point; click and drag to pull out its handles.
- Click on the curve to insert a point (the shape stays the same).
- Drag points and handles. Shift adds to the selection; Shift on a handle makes a corner.
- Click a shape's first point to close it. The next click starts a new shape (so does **N**).
- Shift+drag on empty space selects in a box; Ctrl+A selects all; the arrow keys nudge (Shift:
  10 pixels).
- With two or more points selected, a box appears: drag inside to move, a corner to scale, an
  edge's middle to scale one way, the circle above to rotate.
- Selected points show a diamond on their outward side: drag it to set the feather.
- Delete removes points; right-click for corner / smooth, close / open, delete shape; Escape
  stops editing.

The row also has a Closed checkbox and **W** (width) and **F** (feather) fields for the selected
points. An animated path is keyed as a whole shape at the current frame.

### 14.2 Functions

| Function | Result |
|---|---|
| `draw(p, width[, softness[, t0, t1]])` | stroke coverage 0..1 at the pixel; t0..t1: only that part of the length (write-on) |
| `draw(p, taper(w0, w1), ...)` | a width from w0 at the start to w1 at the end |
| `draw(..., butt \| square \| round, miter \| bevel \| round)` | caps and joins, after the numbers |
| `fill(p[, softness][, nonzero \| evenodd])` | fill coverage; even-odd makes inner shapes holes |
| `path_distance(p[, pos])` | distance to the path (negative inside, when every shape is closed) |
| `path_at(p, t[, shape])` | vec2 position at fraction t of the length |
| `path_tangent(p, t[, shape])` | unit vec2 direction there |
| `path_length(p[, shape])` | the length in pixels |
| `p.shapes` | how many shapes the path holds (int) |

- **Softness** is the width of the anti-aliased edge in pixels (default 1; 0 is hard). Coverage
  is measured at the pixel's centre.
- **Per point:** a **width** factor (multiplies the stroke width there; it changes smoothly
  along the curve) and a **feather**: `fill` fades out over that many pixels outside the shape,
  or inside it when negative. A feather smaller than the softness has no effect beyond it.
- **Caps** end every open shape, and the ends of a write-on: `round` (default), `butt` (cut at
  the end) or `square` (cut half a width beyond it). **Joins** at corners: `round` (default),
  `miter` (pointed, falling back to bevel beyond 4 half widths) or `bevel` (cut flat). Give
  them after the numbers, cap before join, either alone.
- **Fill** closes open shapes with a straight line. `nonzero` (default) fills inner shapes that
  run the same way round; `evenodd` makes every inner shape a hole.
- **Several shapes:** without a shape index, lengths and `t` run through the shapes end to end
  (the gaps don't count), and `t` wraps only when every shape is closed. With an index (an int;
  out of range clamps), `t` is along that shape: wrapped when it is closed, clamped when open.
- An empty path draws and fills nothing, and `path_at` gives (0, 0).

```tcx
input plate;
param path p;
param float strokeWidth = 4.0 [0, 40];
param float progress = 1.0 [0, 1];
param vec3 colour = vec3(1.0, 0.6, 0.1) color;

float stroke = draw(p, taper(strokeWidth, 0.5), 1.0, 0.0, progress, round, round);
float inside = fill(p, 1.0) * 0.25;
vec2 head = path_at(p, progress);
float dot_ = length(vec2(float(x), float(y)) + 0.5 - head) < strokeWidth ? 1.0 : 0.0;
float k = max(max(stroke, inside), dot_);
out.rgb = mix(plate(x, y).rgb, colour, k);
```

From Python, `tc.path.rect`, `circle`, `star`, `polygon` and `svg` build shapes for
`Script.set`.

---

## 15. Scatter scripts: `write`

A gather can't move a pixel forward to where something says it goes when there's no inverse
(splatting points, a forward warp by motion vectors or depth). A script that calls `write`
becomes a **scatter**: it runs once per pixel of its first input, and each `write` adds a
contribution to the output at a position you compute.

```tcx
// Forward warp along motion vectors.
input A;
vec2 mv = vec2(A(x, y).motion.u, A(x, y).motion.v);
write(float(x) + 0.5 + mv.x, float(y) + 0.5 + mv.y);   // moves out (the source pixel, every channel)
```

The forms:

| Call | Adds |
|---|---|
| `write(px, py)` | `out` (starts as the source pixel, every channel) |
| `write(px, py, z)` | the same, depth-tested (smaller z is nearer) |
| `write(px, py, out, weight)` | `out`, with a weight (default 1) |
| `write(px, py, value[, weight])` | `value` (a vec4) replaces rgba in what this write adds (`out` is unchanged) |
| `write(px, py, z, value[, weight])` | the same, depth-tested |
| `write(..., filter)` | spread over the filter's footprint (default bilinear; any filter, including the ones with negative lobes) |
| `write(x + 3, y - 1, ...)` | int positions: exactly that pixel (a filter is an error there) |

- Real positions are pixel coordinates with centres at i + 0.5, like reads.
- `out` in a scatter starts as the source pixel and can be changed before writing
  (`out.motion.u = ...;`). Each `write` adds `out` as it is at that moment, so one source pixel
  can write several times with different values.
- **Which channels move.** When the script uses `out`, every channel of the source moves.
  When every `write` passes a vec4 value instead and `out` is never used, only rgba moves
  (cheaper: the script doesn't pay for channels it doesn't carry).
- **Output channels:** the first input's channels (apart from its own `write.*`), any new ones
  the script writes to `out`, then `write.weight` (the summed weight per pixel; 0 is a hole
  nothing landed in) and `write.depth` (the nearest depth; infinite where none).
- **Normalized** mode (the default) divides each output pixel by the summed weights (pixels
  whose weights sum to almost nothing, below 1e-6, are 0: negative filter lobes can cancel);
  **Additive** keeps the sums, which matches a gather translate with the same filter.
- **Depth test.** Writes with a depth run in two passes: the first finds the nearest depth per
  pixel (over each write's whole footprint), the second keeps only writes within the depth
  tolerance (2% by default, relative to that depth) of it, so near surfaces hide far ones.
  Writes without a depth always count. A NaN or infinite depth drops the write.
- `return;` stops a source pixel early; a scatter can't `return` a value.
- Writes happen in the order of source pixels (row by row) and, within a pixel, in program
  order; sums are in double precision.

Results are identical for any number of threads. Scatters are slower than gathers (they can't
render one tile at a time): use a gather whenever you can invert the mapping.

---

## 16. Writing fast scripts

Scripts compile to machine code (LLVM), typically 20-80 ms per apply, cached by source (applying
a script you applied before is instant). If machine code can't be made, the node says so in a
warning and runs the script on its interpreter, which gives exactly the same pixels, only far
slower. Most of the speed comes for free; these habits help:

- **Read at offsets the node can see.** Reads at `x + i`, `y + j` with `i`, `j` from loops over
  constants or knobs are *proven*: the node requests exactly the pixels needed and reads them
  from a fast local copy. A radius from a pixel value isn't provable, but
  `int r = min(int(v), 8);` is. For data-dependent positions (warps), declare `input plate max N;`.
- **Prefer gathers to scatters.**
- **Use float unless you need double.** Doubles are for world positions and cameras.
- **Don't fear helpers.** Functions are inlined; work that depends only on knobs and the frame
  runs once per tile, and per-frame work in a loop over frames is computed once per render.
- **Built-in reads beat hand-written ones.** `plate(px, py, cubic)` is faster than four
  hand-written taps.
- **Colour transforms at the top level are batched.** A `color_transform`, `color_display` or
  `color_look` that every pixel runs once (not inside an `if` or a loop) converts rows of 64
  pixels at a time, about a third faster than inside a branch.
- **Zoomed out, the viewer renders only the pixels it shows** (1 in 4 at 1:2), all the way up
  the chain for scripts that read only their own pixel.

---

## 17. Rules for edge cases

Every case has a defined result, the same in compiled code and in the reference interpreter:

| Case | Result |
|---|---|
| Read outside the input | clamped to the edge |
| Read at a frame that isn't loaded | 0 |
| A channel the input doesn't have | 0 |
| An unconnected optional input | 0 |
| A filtered read at NaN or infinity | NaN |
| An array index out of range | clamped (input arrays: 0) |
| Int division or remainder by 0 | 0 |
| Int overflow | wraps |
| `int()` of a huge value or NaN | the int range's end, or 0 |
| A `write` at NaN or infinity, or with a NaN or infinite depth | dropped |
| A `write` landing outside the output | the taps outside are dropped |
| A path shape index out of range | clamped to the shapes there are |
| `min`, `max` with a NaN | GLSL's order rule ([9.2](#92-maths)) |
| `clamp` of NaN, output clamps of NaN | NaN |
| `sign(NaN)` | 0 |
| An output no pixel contributed to, or of a disabled node | 0 |

---

## 18. Outside the app: Python and tc-render

Every setting, including those not in the panel, is available from Python:

```python
import tech_comper as tc

g = tc.Graph()
read = g.create("Read")
read.path = "/shots/plate.####.exr"
e = g.expression("input plate;\nparam float gain = 1.0;\nout = plate(x, y) * gain;")
g.connect(e, "plate", read)
e.set("gain", 1.5)
e.set_key("gain", 1001, 1.0)
g.format = (0, 0, 1920, 1080)      # the scene format: scripts without inputs render at it
e.format = (0, 0, 640, 360)        # ... unless they have their own
g.ocio = "ocio://default"          # the scene's OCIO config, saved with it (only stored: tc.color.load switches)
e.frame_window = (-2, 2)           # frames loaded for computed frame reads
e.mode = "additive"                # scatters: "normalized" (default) or "additive"
e.depth_tolerance = 0.02
img = tc.Renderer().render(e, 1001)
red = memoryview(img["rgba.red"])  # or numpy.asarray(...), torch.from_dlpack(...): no copy
print(red[540, 960])               # [row, column]; row 0 is the bottom
```

Measured outputs ([8.7](#87-measuring-the-image-output-and-measure)) come from a renderer:
`tc.Renderer().measure(stats, 1001)` returns `{"whites": 5000, "peak": 3.217}`. `get` on a knob
whose expression reads an output returns the knob's own value, as nothing is measured there.

From the command line, `tc-render` renders a script file over inputs:

```
tc-render --script grade.tcx --input plate=/shots/plate.####.exr \
          --param gain=1.5 --frames 1001-1010 --out /tmp/out.####.exr
```

It also takes `--key NAME@F=V`, `--keys-file cam=shot.chan`, `--format W,H`,
`--frame-window A,B` and `--scene shot.tcs` (render a scene's Write nodes, with the scene's
OCIO config unless `--ocio` gives one). Paths may use environment variables
(`$TC_FOOTAGE/plate.####.exr`) and `~`. `tc-sample` prints
pixel values and measured outputs of a script for quick checks. Run either with `--help` for everything.

---

## 19. Examples

Bigger, complete scripts are in `examples/scripts/`, each with a scene in `examples/scenes/`:
keyers and despill, an edge blur, particles, ink spreading and a noise loop. They are described
in [Examples](examples.md). The short ones below show single techniques.

**Saturation with a luminance mask**

```tcx
input plate;
param float saturation = 1.0 [0, 2];
param float lo = 0.0 [0, 1];
param float hi = 1.0 [0, 1];

vec3 c = plate(x, y).rgb;
float l = dot(c, vec3(0.2126, 0.7152, 0.0722));
float m = smoothstep(lo, hi, l);
out.rgb = mix(vec3(l), c, mix(1.0, saturation, m));
```

**Unpremultiply, grade, premultiply**

```tcx
input plate;
param vec3 gain = vec3(1.0) color;
param float gamma = 1.0 [0.2, 5];

vec4 p = plate(x, y);
vec3 c = p.a > 0.0 ? p.rgb / p.a : p.rgb;
c = pow(max(c * gain, vec3(0.0)), vec3(1.0 / gamma));
out.rgb = c * p.a;
```

**Edge detect (Sobel)**

```tcx
input plate;
float l(int i, int j) { return dot(plate(x + i, y + j).rgb, vec3(0.333)); }

float gx = (l(1, -1) + 2.0 * l(1, 0) + l(1, 1)) - (l(-1, -1) + 2.0 * l(-1, 0) + l(-1, 1));
float gy = (l(-1, 1) + 2.0 * l(0, 1) + l(1, 1)) - (l(-1, -1) + 2.0 * l(0, -1) + l(1, -1));
out = vec4(vec3(sqrt(gx * gx + gy * gy)), 1.0);
```

**Variable blur from a mask, capped**

```tcx
input plate;
optional input mask;
param int maxRadius = 8 [0, 16];

float m = connected(mask) ? mask(x, y).a : 1.0;
int r = min(int(m * float(maxRadius)), maxRadius);
vec4 sum = vec4(0.0);
for (int j = -r; j <= r; ++j)
    for (int i = -r; i <= r; ++i)
        sum += plate(x + i, y + j);
out = sum / float((2 * r + 1) * (2 * r + 1));
```

**Temporal median of three frames**

```tcx
input plate;
vec3 a = plate(x, y, frame - 1).rgb;
vec3 b = plate(x, y).rgb;
vec3 c = plate(x, y, frame + 1).rgb;
out.rgb = max(min(a, b), min(max(a, b), c));
```

**Lens-style radial distortion**

```tcx
input plate;
param float k = 0.05 [-0.5, 0.5];

vec2 c = vec2(float(width), float(height)) * 0.5;
vec2 p = (vec2(float(x), float(y)) + 0.5 - c) / c.x;
float r2 = dot(p, p);
vec2 q = p * (1.0 + k * r2) * c.x + c;
out = plate(q.x, q.y, cubic);
```

**Merge over an input array**

```tcx
input layers[];

vec4 acc = vec4(0.0);
for (int i = 0; i < layers.length; ++i) {
    vec4 l = layers[i](x, y);
    acc = l + acc * (1.0 - l.a);   // each layer over the ones before it
}
out = acc;
```
