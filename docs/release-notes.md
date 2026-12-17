# tech-comper 0.2.0 beta 2

The second public beta of tech-comper, a node-based compositor for technical artists built around
one node: the Expression node, whose scripts are compiled to native code as you type. Merge,
Grade, Blur and the rest are short scripts you can read and change.

**This is a beta.** Scene files may change before 1.0, and there will be bugs: the app autosaves
every minute and writes a crash report if it crashes; attaching that report to an issue helps.

## Changes since beta 1

- **Windows:** the download now includes Microsoft's C++ runtime (`msvcp140.dll`,
  `vcruntime140.dll`, `vcruntime140_1.dll`). Beta 1's zip refused to start on machines without the
  Visual C++ Redistributable ("MSVCP140.dll was not found").
- Linux and macOS: no changes to the apps.

## Downloads

| System | File | Notes |
|---|---|---|
| Linux x86_64 | `tech-comper-v0.2.0-beta.2-x86_64.AppImage` | Ubuntu 22.04 or newer (glibc 2.35). `chmod +x`, then run it. `--appimage-extract` gives `tc-render` and `tc-sample` too |
| Windows x86_64 | `tech-comper-v0.2.0-beta.2-windows-x86_64.zip` | Unzip and run `bin/tech-comper.exe`. Not signed: Windows may ask before running it |
| macOS arm64 (Apple silicon), macOS 14+ | `tech-comper-v0.2.0-beta.2-macos-arm64.zip` | Not notarised: right-click `tech-comper.app` > Open the first time |

The Python module (`tech_comper`) is built from source for now (see the README).

## What's in it

- **The Expression node:** a C/GLSL-like language compiled by LLVM: read any input at any pixel and
  frame, filtered reads, scatter writes, feedback (a node's own earlier frames), cameras,
  paths, colour functions through OpenColorIO, noise, structs, local arrays, functions.
  [The Expression node](expression-node.md).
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

- **No Script Editor in the downloads:** the packaged apps are built without embedded Python.
  The Python module works from source builds.
- **Few built-in nodes on purpose:** Read, Write and Expression; everything else is a script or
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
