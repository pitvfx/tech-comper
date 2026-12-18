# tech-comper 0.2.0 beta 3

The third public beta of tech-comper, a node-based compositor for technical artists built around
one node: the Script node, whose scripts are compiled to native code as you type. Merge,
Grade, Blur and the rest are short scripts you can read and change.

**This is a beta.** Scene files may change before 1.0, and there will be bugs: the app autosaves
every minute and writes a crash report if it crashes; attaching that report to an issue helps.

## Changes since beta 2

- **The Script Editor is in the downloads:** each app now carries its own Python 3.13 (the VFX
  Reference Platform's CY2027 version) with its standard library, so Python scripting, the
  startup script and Script menus work without installing Python. Packages built for Python
  3.13 can be added through `PYTHONPATH`.
- **The Expression node is now called Script:** in the create menu, panels, scene files and
  Python (`tc.Script`). Scenes saved with "Expression" still load, and `tc.Expression` still
  works.
- **An app icon:** on the Windows exe, the macOS app, the Linux AppImage and the app's windows.

## Downloads

| System | File | Notes |
|---|---|---|
| Linux x86_64 | `tech-comper-v0.2.0-beta.3-x86_64.AppImage` | Ubuntu 22.04 or newer (glibc 2.35). `chmod +x`, then run it. `--appimage-extract` gives `tc-render` and `tc-sample` too |
| Windows x86_64 | `tech-comper-v0.2.0-beta.3-windows-x86_64.zip` | Unzip and run `bin/tech-comper.exe`. Not signed: Windows may ask before running it |
| macOS arm64 (Apple silicon), macOS 14+ | `tech-comper-v0.2.0-beta.3-macos-arm64.zip` | Not notarised: right-click `tech-comper.app` > Open the first time |

The Python module (`tech_comper`) is built from source for now (see the README).

## What's in it

- **The Script node:** a C/GLSL-like language compiled by LLVM: read any input at any pixel and
  frame, filtered reads, scatter writes, feedback (a node's own earlier frames), cameras,
  paths, colour functions through OpenColorIO, noise, structs, local arrays, functions.
  [The Script node](script-node.md).
- **The app:** node graph, viewer (background renders, compare and wipe, OpenGL display, ACES
  views through OCIO), knobs with keys and expressions, a curve editor, path and circle editing
  in the viewer, undo, scene settings, macros, autosave and crash recovery.
  [The app](app.md).
- **Starter macros:** Merge, Grade, Blur, Transform and 19 more. [Starter macros](macros.md).
- **Examples:** keyers and despill, an edge blur, particles, ink spreading, a noise loop, with
  ready-to-open scenes. [Examples](examples.md).
- **Files:** fast EXR reading and writing (every scanline compression), everything else through
  OpenImageIO; `tc-render` renders scenes from the command line.

## Known limitations

- **Few built-in nodes on purpose:** Read, Write and Script; everything else is a script or
  a macro. No Reformat (scripts can't set their own output size), no lens distortion or
  defocus, no deep compositing, no proxy resolutions (the viewer renders every 2nd, 4th... pixel
  instead).
- **Windows and macOS are new:** tested in CI only, on Windows Server 2022 and macOS 15 (Apple
  silicon). No Intel Mac build. The apps aren't signed.
- **No GPU rendering:** scripts run on the CPU (the viewer's display conversion can use the GPU).
- **Scene files** (`.tcs`, JSON) may change before 1.0; old scenes will keep loading where
  possible.

## Licence

Apache-2.0. The example scenes refer to footage from *Tears of Steel*, (CC) Blender Foundation |
mango.blender.org, CC-BY 3.0, which is not in the download.
