# Macros: reusable scripts with hidden code

## Why

Tool authors hand finished scripts (particles, ink splatter) to other artists. The artists should
get a node with knobs and inputs, not a script to read or break. The code is hidden in the app
only; protecting it from someone who opens the file is a non-goal.

Speed is not a goal of its own: macros run as Expression nodes, so they render exactly as fast as
the same script today (compiled kernels, the disk cache, chain fusion). Shipping precompiled
kernels instead of code was ruled out: it would not render faster, it would break fusion and input
arrays (both recompile from the code), and compiled kernels only run on the CPU and LLVM they were
built for.

## Goals

- One script per macro: a `.tcx` file in a macros folder becomes a node type in the create menu.
- A macro node shows its knobs and inputs, no script editor and no code.
- Scenes keep the macro's name and a copy of its code. The file wins when it is found; otherwise the
  copy renders and the app warns that the file is missing.
- Authors make macros from an Expression node and can turn a macro node back into a plain script.

## Non-goals

- Groups of several nodes (Nuke-style gizmos with internal graphs). May come later on top of this.
- Protecting the code from people who read the files.
- Versioning or locking macro files.

## Approaches considered

1. **An Expression node with a macro name (chosen).** `nodes::Expression` gains a macro setting;
   the panel hides the editor when it is set. Rendering, fusion, the disk cache, undo, Python and
   tc-render already handle Expression nodes.
2. A node class per macro: the type would read `Particles`, but every place that creates, saves or
   binds nodes would need a factory by name. More code, same result.
3. A wrapper node around a hidden Expression: two nodes to keep in step. Dropped.

## Design

- **Node** (`nodes::Expression`, Qt-free): `macro()` / `setMacro(name)` (empty = a plain
  script). Hashed? No: the code is what renders, and it is hashed already. Changing it goes through
  `aboutToChange` / `notifyChanged`, so undo records it.
- **Library** (Qt-free, so the app, tc-render and Python share it; module `scene`): finds macros in
  `~/.tech-comper/macros` and every folder of `TC_MACRO_PATH` (the platform's path separator),
  earlier folders first; a macro's name is its file name without `.tcx`; `find(name)` gives the
  file's text; `reload()` rescans.
- **Scenes**: an Expression with a macro saves `"macro": "Particles"` next to `"script"` (the copy).
  Loading: the library's file replaces the saved script when found (knob values kept as for any
  recompile); not found: the saved script is used and a warning names the macro and the folders
  searched. Undo snapshots carry the same fields.
- **App**:
  - The create menu lists the macros after the built-in types (`NodeGraphScene::nodeTypes()` plus
    the library's names); creating one makes an Expression with the macro's code and format
    1920x1080 as Expression nodes get, named after the macro (`Particles1`).
  - Panel of a macro node: header type reads the macro's name; knobs and clamps as usual; no
    Script button, editor or diagnostics list. A script that doesn't compile shows its error
    message in the panel (the artist must be able to report it), not the code.
  - Expression panel: "Save as macro..." asks for a name and writes the script to the first macro
    folder (creating it), asks before overwriting, then rescans.
  - Node right-click (and Edit menu): "Convert to Expression" clears the macro on the selected
    macro nodes, one undo step.
  - Edit > Reload macros rescans and reloads the code of every macro node in the scene from its
    file (one undo step).
  - Node item status line shows the macro's name; a macro whose file wasn't found shows it in
    amber with the warning as tooltip.
- **tc-render**: `--scene` uses the same library and prints the missing-macro warnings.
- **Python**: `Expression.macro` (get / set), `tc.macros()` (names), `tc.reload_macros()`.

## Left to the builder

- Exact placement of the menu entries and dialogs.
- Test layout: engine tests for the library and scene round trips (file wins, fallback, missing
  warning); app tests for the create menu, the hidden editor, save as macro, convert and reload.
