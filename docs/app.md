# The tech-comper app

This guide covers the application: the node graph, the properties panels, the viewer, the
timeline, the curve editor, drawing paths, rendering, undo and scene files. The scripting
language has its own guide: [The Script node](script-node.md). Ready-made scenes to open
and take apart are listed in [Examples](examples.md).

Contents:

1. [Starting the app](#1-starting-the-app)
2. [The window](#2-the-window)
3. [The node graph](#3-the-node-graph)
4. [Properties panels](#4-properties-panels)
5. [Knobs](#5-knobs)
6. [The viewer](#6-the-viewer)
7. [Comparing two nodes](#7-comparing-two-nodes)
8. [The timeline and playback](#8-the-timeline-and-playback)
9. [The curve editor](#9-the-curve-editor)
10. [Drawing paths](#10-drawing-paths)
11. [Rendering files](#11-rendering-files)
12. [Undo and the history](#12-undo-and-the-history)
13. [Scene files](#13-scene-files)
14. [Python in the app](#14-python-in-the-app)
15. [Keyboard reference](#15-keyboard-reference)

---

## 1. Starting the app

Build and run the optimised app (the debug build is 10-50 times slower and meant for
development):

```
cmake --preset release-app && cmake --build --preset release-app -j
./build/release-app/bin/tech-comper            # a new scene
./build/release-app/bin/tech-comper shot.tcs   # open a scene
```

A new scene starts with something to look at: a test-pattern Script node (a colour ramp
with a moving disc), shown in the viewer with its panel open, and a Read feeding a Script
for your own plate. The example scenes in `examples/scenes/` open the same way
(`tech-comper examples/scenes/particles.tcs`); see [Examples](examples.md).

Colour management uses the scene's OpenColorIO config when it has one
([4.4](#44-scene-settings)), else the config in `$OCIO`, else OCIO's built-in ACES config.
Python scripts can run at startup: see [section 14](#14-python-in-the-app).

---

## 2. The window

- **Top:** the **viewer** and its toolbar, with the **timeline** under it.
- **Bottom:** two tabs, **Node Graph** and **Curve Editor**.
- **Right:** docks, tabbed together: **Properties**, **Undo History** and **Script Editor**.
  The View menu shows and hides them; they can be dragged out or rearranged like any Qt dock.

The status bar shows render times, the viewer's zoom (`1:1`, `1:2`, ...) and messages.

---

## 3. The node graph

Nodes flow **top to bottom**, as in Nuke: inputs are on top of a node, its output at the
bottom.

### 3.1 Creating nodes

Press **Tab** (or right-click) on empty space: a menu of node types opens. Type to filter,
Enter to create. The node appears at the cursor and its panel opens. The types:

| Node | What it does |
|---|---|
| **Script** | runs a script: everything from a gain to a reprojection ([guide](script-node.md)) |
| **Read** | reads image files (EXR, TIFF, PNG, JPEG, DPX and whatever OpenImageIO reads) |
| **Write** | writes its input to files |
| *macros* | your saved scripts, listed by name after the built-in types ([3.7](#37-macros)) |

### 3.2 Connecting

- Drag from an output (bottom) to an input (top), or the other way.
- Pick up a pipe's end near an input and drop it on another input to move it, or on empty
  space to disconnect.
- An Script's inputs are the ones its script declares, labelled with their names. An input
  array shows one free port more than it has connections.
- Connections that would make a loop are refused.

### 3.3 Selecting, moving, deleting

- Click a node to select it; drag a box on empty space to select several; Shift and Ctrl
  add to the selection.
- Drag nodes to move them.
- **Delete** or **Backspace** removes the selected nodes (their readers are disconnected).

### 3.4 Navigating

| Action | How |
|---|---|
| Zoom | mouse wheel |
| Pan | middle-drag, or Alt + left-drag |
| Frame the selection (or everything) | **F** |
| Frame everything | View > Frame all |

### 3.5 Copy and paste

| Key | Action |
|---|---|
| **Ctrl+C** | copy the selected nodes |
| **Ctrl+X** | cut them |
| **Ctrl+V** | paste at the cursor |
| **Ctrl+D** | duplicate (40 px right and down) |

The clipboard holds the nodes as scene-file text, so you can paste them into another session,
into a text editor, or from a text editor back into the app. Connections between copied nodes
come along; connections to nodes outside the copy don't. Pasted nodes get free names
(`grade` becomes `grade1`, `blur2` becomes `blur3`) and are selected.

### 3.6 What a node shows

Each node box shows its name and a status line:

| Node | Status |
|---|---|
| Script | "gather" or "scatter", or its first compile error with a **red** outline |
| Script with an unconnected required input | "needs plate", with an **amber** outline |
| a disabled Script | greyed out and struck through, status "disabled" ([3.8](#38-disabling-nodes)) |
| a macro | the macro's name; **amber** when its file wasn't found ([3.7](#37-macros)) |
| Read | the file name |
| Write | the file name and frame range |

Renaming: type a new name in the name field at the top of the node's panel (names stay unique).

### 3.7 Macros

A macro is a script saved under a name, for handing tools to other artists: it shows up in the
Tab menu like a node type, and its panel shows only its knobs, not its code.

- **Making one:** in a Script panel, **Save as macro...** asks for a name and saves the
  applied script as `~/.tech-comper/macros/<name>.tcx`. Your own folder is searched first, so
  your copy of a macro wins over a shared one with the same name.
- **Shared macros:** list more folders in `TC_MACRO_PATH` (separated by `:`, `;` on Windows),
  for example a studio-wide one.
- **Starter macros:** Merge, Grade, Blur, Transform and about twenty more everyday tools ship
  with the app and are listed too ([Starter macros](macros.md)); a macro of yours with the same
  name replaces one.
- **Using one:** Tab, type its name. New nodes are named after it (`Glow1`, `Glow2`, ...).
- **Updating:** edit the file, then **Edit > Reload macros**: every macro node in the scene
  takes the file's code, keeping its knob values (one undo step).
- **Scenes** save the macro's name and a copy of its code. When the file is there it wins, so
  fixes reach every scene; when it isn't, the scene uses its copy, warns, and the node turns
  amber. `tc-render` does the same.
- **Seeing the code again:** right-click the node, or **Edit > Convert to Script**, makes
  it a plain script.

The code is hidden in the app only: the macro file and the scene are plain text.

### 3.8 Disabling nodes

**D** with nodes selected (or **Edit > Disable / enable nodes**, or the **Disable** checkbox at
the top of a Script panel) disables them, as in Nuke: a disabled node passes its first
input through untouched, every channel at the same size, without rendering anything. Without a
first input it gives black. The script and knob values stay, so enabling it again gives back
what you had. With a mix selected, D disables them all; with all disabled, it enables them.
Each toggle is one undo step. Ctrl+D still duplicates.

---

## 4. Properties panels

**Double-click** a node to open its panel in the Properties dock. Creating a node opens its
panel too. Several panels stack, newest on top; each has a header with a collapse arrow, the
node's name and type, and a close button. Opening a panel that is already open moves it to the
top. At most 10 stay open (the oldest closes); View > Close all properties closes them all.

Selecting a node doesn't open its panel or change the viewer, so you can edit one node while
looking at another.

### 4.1 Script panels

From top to bottom:

- **Disable** ([3.8](#38-disabling-nodes)).
- The knobs ([section 5](#5-knobs)).
- **Measured**: a read-only row per value the script measures
  ([outputs](script-node.md#87-measuring-the-image-output-and-measure)); see [section 5](#5-knobs).
- The clamp checkboxes (black, white, alpha), and **Own format** with a width and height: off,
  a node without a first input renders at the scene format ([4.4](#44-scene-settings)); on, at
  its own size.
- The script editor with its list of errors and warnings. Press **Ctrl+Enter** or Apply to
  apply the script. The editor's tools (completion, signature help, Ctrl+F find, Ctrl+click to
  jump to a knob or a definition) are described in the
  [Script guide](script-node.md#2-the-node-in-the-app).
- **Script** (left of "Ctrl+Enter applies") hides the knobs and clamps and makes the editor as
  tall as the whole script, for reading long scripts; the properties dock scrolls. Click it
  again to get the knobs back.
- **Save as macro...** ([3.7](#37-macros)).

A macro node's panel shows only Disable, the knobs and the measured values (and compile errors without code).

The properties dock can be made as wide as you like: the viewer and timeline wrap their
controls onto more lines.

### 4.2 Read panels

- **File:** the path, with a browse button. A frame pattern reads a sequence:
  `plate.####.exr` or `plate.%04d.exr` (the frame number rounded and padded). Environment
  variables (`$TC_FOOTAGE/shot/plate.####.exr`, `${NAME}`) and a leading `~` are expanded, so
  scenes can point at footage that lives in different places on different machines; a variable
  that isn't set stays in the path, so the error names it. Write paths expand the same way.
- **Colorspace:** "auto" (float files are taken as the working space, 8/16-bit files as sRGB)
  or any colorspace of the config. The panel shows the space in use.
- **File info** at the current frame: size, display and data windows, channels, and the parts
  of a multi-part EXR. Channels are renamed Nuke style (`R` is `rgba.red`, `Z` is `depth.Z`,
  `diffuse.R` is `diffuse.red`; a part's name becomes its layer).

A file rewritten by another program is picked up within half a second.

### 4.3 Write panels

- **File:** the output path, with `####` for the frame number.
- **Frames:** first to last.
- **Channels:** which channels to write (all when empty).
- **16-bit half float**, **Compression** (EXR: none, zip, zips, piz, rle, pxr24, b44, b44a,
  dwaa, dwab) and **Colorspace** ("auto": none for float formats, sRGB for 8/16-bit ones).
- What it will write at the current frame: the path, format, data window and channels, with
  missing channels in red.
- **Render** writes the frame range ([section 11](#11-rendering-files)).

### 4.4 Scene settings

**S** in the node graph (or **Edit > Scene Settings...**) opens the scene's settings at the
top of the properties dock, like Nuke's Project Settings:

- **Format:** a preset (HD 1920x1080, UHD, 2K and 4K DCI, 720p, square 1K and 2K) or a width
  and height. Script nodes without a first input and without their own format (Own format,
  [4.1](#41-expression-panels)) render at this size, so changing it resizes every generator.
  New scenes start at 1920x1080. Each change is one undo step ("Scene format").
- **Frame range** and **frames per second:** the timeline's, kept in step both ways.
- **OCIO config:** **Default** (`$OCIO`, else OCIO's built-in config), one of OCIO's built-in
  configs, or **File...**. The field under it shows the setting and takes a path or an
  `ocio://` name; a relative path is taken from the scene file's folder, so a show can keep its
  config next to its scenes. The line under it says which config is in use and its working
  space. Changing it re-renders everything that converts colour (Read nodes, colour functions,
  the viewer) and refills the viewer's Display and View menus. A config file that can't be
  loaded leaves the default in use, in red, and keeps the setting. One undo step ("OCIO
  config").

All of it is saved in the scene. `tc-render --ocio` overrides the scene's config.

---

## 5. Knobs

Each `param` of a script is a row: a label, a key button (◆) and editors.

| Param | Editor |
|---|---|
| a number | a slider over its range (0..1 without one, widened to fit the value) and a field |
| a vector or matrix | a field per component |
| `bool` | a checkbox |
| an array | a summary (values come from Python or key files) |
| `color` vec3/vec4 | the fields plus a colour swatch |
| `camera` | translate and rotate rows, a rotation-order menu, focal and aperture |
| `colorspace` | a menu of the config's colorspaces |
| `display` | a display menu and a view menu |
| `path` | the point and shape count, Closed, Edit, and W / F fields ([section 10](#10-drawing-paths)) |
| `choice` | a menu of its options |
| `circle` | center, radius and rotation rows, plus handles in the viewer ([6.7](#67-overlays-circles-and-paths)) |
| `channel` | an editable menu of an input's channels |

**Editing.** Drag a slider or type a value. A drag is one undo step.

**Keys.** The ◆ button sets a key at the current frame on every component of the knob; on a key
frame it deletes them. Once a knob is animated, every edit sets a key at the current frame
(auto-key). Fields are tinted **blue** when animated and **cyan** on a key frame. Right-click a
label, key button or field for: Set key, Delete key, Remove animation.

**Expressions.** Right-click a field > Set expression... links it to other knobs
(`grade.gain * 2`, `sin(frame * 0.1)`). Fields with an expression are **purple**, with the
expression as tooltip. Remove expression takes it off. See
[knob expressions](script-node.md#85-knob-expressions).

**Colour swatches.** A `color` param's swatch shows its value as the viewer displays it (through
the viewer's display and view). Click it to pick a colour in display values; it is converted
back to linear values for the knob. The fields always show the linear numbers.

**Hidden params.** Params a script marks `hidden` have no row. When a node has some, a
"Show N hidden" button under the knobs reveals them.

**Measured values.** What a script measures over its image shows under the knobs, greyed; select a
value to copy it. While the panel is open, the current frame is measured in the background, after
the viewer's own image. A value that isn't known yet shows a dash (–), never an old number, and so
does a knob whose expression uses it: it can't be edited or keyed until the value is there. If it couldn't be measured (a missing file, say),
the tooltip over the dash says why. During
playback nothing is measured for the panels. If a knob's expression can't work any more (a loop, say),
the node gets a red outline and its panel says why.

**Tooltips.** Hover a label for the param's tooltip, type and name.

---

## 6. The viewer

### 6.1 What it shows

The viewer shows one node at the current frame. Select a node in the node graph and press
**1** (or View > View selected node). It keeps showing that node until you view another, so
you can edit nodes upstream while watching the result.

When there is nothing to show, it says why: an input isn't connected, or the node has no image
at this frame. A script that doesn't compile shows black.

### 6.2 Toolbar

| Control | Effect |
|---|---|
| **Channel** | RGB, R, G, B, A, or any channel of the node as grey (`depth.Z`, `motion.u`, ...) |
| **Exposure** | multiplies by 2^exposure (stops), before the display transform |
| **Gamma** | applied after the display transform |
| **Display** / **View** | the OCIO display and view (the config's defaults to start with) |
| **Exact** | OCIO's exact display transform instead of the faster baked lookup table |
| **Compare** | off, Wipe, Difference, Side by side ([section 7](#7-comparing-two-nodes)) |

Exposure, gamma and the display only change how pixels look, never the pixels the nodes
compute. Changing them re-displays without rendering. The **Exact** box matters only for heavy
display transforms (ACES views): by default they go through a baked 129^3 lookup table, about
four times faster, whose values are within a few 8-bit steps of the exact ones. The viewer
picks whichever is faster for the chosen view.

### 6.3 Navigating

| Action | How |
|---|---|
| Zoom around the cursor | mouse wheel |
| Zoom in / out by powers of two | **Ctrl+=** / **Ctrl+-** |
| Pan | middle-drag, or Alt + left-drag |
| Fit the image | **F** |
| 1:1, centred | **H** |

The status bar shows the zoom (`1:1`, `2:1`, `1:2.5`). The viewer fits the image until you
zoom or pan.

### 6.4 Pixel inspector

Hover the image: the line under the viewer shows the pixel's x and y (bottom-left origin,
y up, as in scripts) and the exact float values of its channels, in the working space (not
the displayed values).

### 6.5 Region of interest

**Ctrl+drag** a box to render only that region (drawn dashed orange): useful for heavy scripts.
A Ctrl+click, **Alt+R** or View > Clear region of interest clears it.

### 6.6 How it renders

You don't need to know this to use the viewer, but it explains what you see:

- **Only what's visible renders.** At 1:1, only the visible part. Zoomed out, only the pixels
  the screen can show: at 1:4, one pixel in 16. The values are exact pixels, not blurred
  proxies.
- **In the background.** The app stays responsive while it renders. A new edit cancels the
  render in progress; the last image stays up, with "rendering..." in the corner if it takes
  a while.
- **Coarse first.** When renders are slow (over 50 ms), an edit shows a coarse version first,
  then the full one.
- **Only the channels shown** are rendered (plus alpha), so a plate's other layers aren't read
  until you look at them.
- **Cached.** Finished images are kept (up to 512 MB); going back to a frame, zoom and look
  you've seen shows it at once ("cached" in the status). Rendered tiles are kept too (2 GB), so
  edits re-render only what changed.

### 6.7 Overlays: circles and paths

While a node's panel is open, its `circle` params are drawn in the viewer with handles:

- the **cross** in the middle moves the circle;
- the **rings** on its own x and y axes set each radius (Shift keeps their ratio);
- dragging the **outline** scales both radii;
- the ring past the x radius **turns** it (Shift steps 15 degrees).

A handle lights up under the cursor. Each drag is one undo step; an animated circle gets keys
at the current frame. Paths of open panels are drawn faintly ([section 10](#10-drawing-paths)).

**Q** in the viewer (or **View > Show overlays**) hides and shows them all; hidden circles take
no clicks. A path you are editing stays visible. A circle or path driven by a measured value isn't
drawn until that value is known.

---

## 7. Comparing two nodes

With a node viewed (A), select another node and press **2** (View > Compare with selected
node): it becomes B and the viewer shows a **wipe**. The toolbar's Compare menu switches modes;
"B: name" shows which node B is.

| Mode | Shows |
|---|---|
| **Wipe** | A left of a vertical line, B right. Drag the line; **W** turns the wipe on and off |
| **Difference** | the difference of the two displayed images (black where they look the same) |
| **Side by side** | B to the right of A; **F** fits both |

B follows A's frame, zoom, region of interest and look. The pixel inspector shows A's or B's
values under the cursor (both in Difference). View > Clear compare removes B.

---

## 8. The timeline and playback

Under the viewer:

- **First** and **last** frame fields around the scrub bar. Click or drag the bar to change
  frame. A green line marks frames the viewer has cached.
- The **frame** field, and buttons: first, step back, play backwards, play, step forward, last.
- **Loop** (on by default), the target **fps** (24 by default) and the speed reached.
- **Prefetch** (on by default): renders the range's frames ahead in the background.

| Key (in the viewer or node graph) | Action |
|---|---|
| **Space** | play / pause |
| **Left** / **Right** | step a frame |
| **Home** / **End** | first / last frame |

**Playback** shows every frame: each one renders, then the next follows at the target speed,
or as soon as it can when rendering takes longer. The speed shown is what was reached: heavy
scripts play slower rather than dropping frames. Frames are timed against the start of
playback, so light scenes hold the target exactly (24.0, 29.97, 60.0).

**Prefetch** renders the frames of the range you haven't seen, as the view is now, into the
cache: while playing, after a frame change (ahead in the direction you're scrubbing), and
300 ms after an edit. Once the green line covers the range, playback comes from memory. An edit
invalidates what it changes and prefetch starts again. It stops when the 512 MB cache is full.

The range, fps and loop setting are saved in the scene; the range and fps are also in the
scene settings ([4.4](#44-scene-settings)).

---

## 9. The curve editor

The **Curve Editor** tab, beside the Node Graph, shows the animation curves of the nodes whose
panels are open.

**The tree** on the left lists those nodes, their animated params and their animated
components (x, y, z, w; m00 ...; a camera's tx ... order; a path's points, each with x, y,
handles, width and feather). Checkboxes choose which curves show. The node whose panel you
raised last has its curves shown and framed. A knob driven by a measured value shows its own curve
here, not the measured one.

**The view** shows frames across and values up, the curves and their keys, and the current
frame. Click or drag the ruler at the top to change frame.

| Action | How |
|---|---|
| Select keys | click (Shift toggles), or drag a box on empty space |
| Move keys | drag them; frames snap to whole numbers (hold Shift for free movement) |
| Add a key on a curve | Ctrl+click on the curve (the key takes the curve's value there) |
| Delete keys | **Delete** or **Backspace** |
| Interpolation | right-click: Smooth, Linear, Constant |
| Tangents | selected keys show handles: drag one to set the slope (both sides together); Alt when pressing breaks them (only that side); right-click: Auto tangents, Flat tangents |
| Frame all / the selection | **F**, or right-click |
| Zoom | wheel (Ctrl: frames only, Shift: values only) |
| Pan | middle-drag, or Alt + left-drag |

Smooth keys have automatic tangents that never overshoot, until you set a slope yourself
(those handles are yellow). A drag is one undo step.

---

## 10. Drawing paths

A script with `param path p;` gets a path row in its panel: the number of points and shapes,
a **Closed** checkbox, an **Edit** button, **W** (width) and **F** (feather) fields, and the key
button.

Turn on **Edit** (one path at a time) and draw in the viewer:

| Action | How |
|---|---|
| Add a point | click on empty space |
| Add a smooth point | click and drag (pulls out its handles) |
| Insert a point | click on the curve (the shape stays the same) |
| Move points | drag; Shift+click adds to the selection |
| Move a handle | drag it (smooth points keep their handles opposite; Shift when pressing makes a corner) |
| Close a shape | click its first point while its last point is selected |
| Start a new shape | **N**, or right-click > New shape; also the click after closing a shape |
| Box select | Shift+drag on empty space |
| Select all | **Ctrl+A** |
| Nudge | arrow keys (Shift: 10 pixels) |
| Move, scale, rotate several | with two or more points selected, a box: drag inside to move, a corner to scale, an edge's middle to scale one way, the circle above to rotate |
| Feather | drag the diamond on the selected points' outward side (outward positive, inward negative) |
| Delete points | **Delete** or **Backspace** |
| More | right-click: delete, smooth / corner, close / open shape, delete shape |
| Stop | **Escape**, or turn Edit off |

Pan with Alt-drag or the middle button and draw a region of interest with Ctrl as usual.
Feathers show as dashed outlines (orange outward, blue inward). The paths of other nodes with
open panels are drawn faintly.

**W** and **F** set the width factor and feather of the selected points (every point when none
is selected). **Closed** acts on the selected point's shape (every shape without a selection).

**Animated paths.** When a path has keys, every edit keys the whole shape at the current frame,
and a point inserted on an animated path is added at every key frame, so the shape keeps its
form between keys.

Each press-to-release is one undo step.

---

## 11. Rendering files

A **Write** node writes its input:

- its panel's **Render** button, or
- **Render > Render selected Writes** (**F7**), or **Render all Writes** (**Shift+F7**).

A progress dialog shows the frames; the scene can't change while it runs. **Cancel** stops in
the middle of a frame (that frame isn't written). An error (no path, nothing connected, a
missing channel) stops the render with a message. Files are written to a temporary name and
renamed when complete, so a half-written file never has the final name. The status bar reports
the frames and time.

The written file has the input's pixels at the same coordinates: its data window is the
image's region and its display window the format, so reading it back gives exactly what you
rendered.

Scenes render from the command line too:
`tc-render --scene shot.tcs` renders every Write node of a saved scene, with the scene's OCIO
config (`--ocio` overrides it; a scene config that can't be loaded stops the render rather than
writing frames in the wrong colours).

---

## 12. Undo and the history

**Edit > Undo** (**Ctrl+Z**) and **Redo** (**Ctrl+Shift+Z** or **Ctrl+Y**) undo every change to
the scene: creating, deleting, connecting, renaming and moving nodes, knob edits, keys,
expressions, scripts, Read and Write settings, path edits. The menu names the step ("Undo Edit
grade", "Undo Move", "Undo Paste").

- A mouse gesture is one step: a slider drag, moving nodes, dragging keys or path points.
- While a text field has the focus, Ctrl+Z undoes its own typing. In the script editor, your
  typing undoes there until you apply; after that, Edit > Undo undoes the applied script.
- A Python script run is one step.
- 200 steps are kept.

The **Undo History** dock lists the steps, oldest first, with the redo steps after them in
grey. Click a step (or select it and press Enter) to go back or forward to it.

The title bar's `*` (modified) follows the history: undoing back to the state you saved clears
it, and moving away brings it back. Changes to the timeline's range, fps and loop aren't undo
steps, so they keep the `*` until you save.

---

## 13. Scene files

**File > New**, **Open...**, **Save** and **Save As...** (Ctrl+N, Ctrl+O, Ctrl+S,
Ctrl+Shift+S). New, Open and Quit ask before discarding unsaved changes.

A scene (`.tcs`) is a JSON file you can read and edit by hand. It holds:

- the scene format and the OCIO config setting ([4.4](#44-scene-settings));
- every node: its type, name, id, position, and its settings (a Script's script, knobs,
  keys, expressions, clamps, disabled, its macro name; a Read's path and colorspace; a Write's
  settings);
- the connections, by input name;
- the view: the current frame, the viewed node, the frame range, fps, loop, and the display
  and view.

A file with problems loads as much as it can and lists warnings (an unknown node type, a param
the script no longer declares, a missing input). A file that can't be read leaves the current
scene untouched. Saving a loaded scene gives the same text back.

A scene with an OCIO config opens with it (its warnings say so when the file isn't there);
one without uses `$OCIO` or the built-in config. Paths may use environment variables
([4.2](#42-read-panels)), so a scene can travel between machines.

---

### 13.1 Autosave and crash recovery

**Autosave.** Every minute (**File > Autosave**: off, 30 seconds, 1, 2 or 5 minutes, kept between
sessions), when the scene changed since the last autosave, it is written to
`~/.tech-comper/autosave/` as `<scene>.<id>.tcs` (`untitled.<id>.tcs` for an untitled scene).
Your scene file is never touched. Saving, New, Open, a normal quit, and undoing back to the saved
state remove the autosave.

**Opening a scene with a newer autosave** (the last session ended without saving) asks:

- **Recover the autosave:** opens it as unsaved changes to the scene; save to keep them.
- **Open the saved file:** the autosave stays and is offered again next time.
- **Open the saved file, delete the autosave.**

**Crash reports.** If the app crashes (an invalid memory access, an abort, an uncaught error), it
writes a report to `~/.tech-comper/crashes/crash-<date>-<time>-<pid>.txt`: the version and git
commit, the system, what went wrong, the stack, the open scene and the last undo steps. Nothing is
sent anywhere. The next start says the last session didn't close normally and offers **Recover**
(its newest autosave), **Copy report** and **Open folder**; attaching the report to a GitHub
issue helps fix the crash. Stack lines show `program(+offset)`;
`addr2line -f -C -e tech-comper <offset>` turns an offset into a function and line.

`TC_APP_DIR` moves all of this (and `startup.py`) to another folder than `~/.tech-comper`.

## 14. Python in the app

The app embeds Python with the `tech_comper` module.

**The Script Editor dock** (tabbed with the properties): type Python in the lower half and press
**Ctrl+Enter** to run it (or the selected lines). Output and errors appear above; a single
expression prints its value. Names you define stay defined between runs. Tab inserts four
spaces. The text is kept between sessions.

**Script > Run file...** runs a `.py` file; **Run recent** lists the last eight.

**At startup** the app runs `$TC_STARTUP`, or else `~/.tech-comper/startup.py` if it exists:
the place to add your menus.

**The running app** is `tc.app`:

```python
import tech_comper as tc

g = tc.app.graph()                  # the open scene's graph
for n in tc.app.selected():         # the selected nodes
    print(n.name)
tc.app.set_frame(1001)
e = g.expression("input src;\nout = src(x, y) * 2.0;")
tc.app.view(e)                      # show it in the viewer
tc.app.open(e)                      # open its panel

def flip_gain():
    for n in tc.app.selected():
        n.set("gain", -n.get("gain"))

tc.app.add_menu("Tools/Flip gain", flip_gain, shortcut="Ctrl+Alt+G")
```

- Each run is one undo step, even when it raises an error halfway.
- **Long scripts** keep the app responsive: after a moment a "Running ... Cancel" bar appears
  in the status bar. Cancel or Escape stops the script (renders it started stop mid-frame); the
  rest of the window ignores input until it finishes.
- `tc.app.add_menu(path, fn, shortcut=None)` adds a menu entry (menus are created as needed);
  `remove_menu(path)` takes it away.

The full Python API has its own guide.

---

## 15. Keyboard reference

**Node graph**

| Key | Action |
|---|---|
| Tab | create a node |
| 1 | view the selected node |
| 2 | compare the viewed node with the selected one |
| F | frame the selection, or everything |
| Delete, Backspace | delete the selected nodes |
| Ctrl+C / X / V / D | copy, cut, paste, duplicate |
| D | disable / enable the selected nodes |
| S | scene settings |

**Viewer**

| Key | Action |
|---|---|
| F | fit |
| H | 1:1 |
| Ctrl+= / Ctrl+- | zoom in / out |
| W | wipe on / off |
| Q | overlays (circles, paths) on / off |
| Alt+R | clear the region of interest |
| Ctrl+drag | region of interest |

**Playback** (viewer and node graph)

| Key | Action |
|---|---|
| Space | play / pause |
| Left / Right | step a frame |
| Home / End | first / last frame |

**Path editing** (viewer, with Edit on)

| Key | Action |
|---|---|
| N | start a new shape |
| Ctrl+A | select all points |
| Arrows (Shift) | nudge 1 (10) pixels |
| Delete, Backspace | delete the selected points |
| Escape | stop editing |

**Script editor** (Script panel)

| Key | Action |
|---|---|
| Ctrl+Enter | apply |
| Ctrl+Space | completion |
| Ctrl+F / Ctrl+H | find / replace |
| F3 / Shift+F3 | next / previous match |
| Ctrl+click, F12 | go to a knob or a definition |
| Escape | close completion, signature help or the find bar |

**Curve editor**

| Key | Action |
|---|---|
| F | frame all, or the selected keys |
| Delete, Backspace | delete the selected keys |

**Window**

| Key | Action |
|---|---|
| Ctrl+N / O / S, Ctrl+Shift+S | new, open, save, save as |
| Ctrl+Z, Ctrl+Shift+Z or Ctrl+Y | undo, redo |
| F7 / Shift+F7 | render selected / all Writes |
