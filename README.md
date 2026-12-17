# tech-comper

A node-based VFX compositor for very technical artists. Its core is the **Expression** node:
a short script in a C-like language, compiled to machine code (LLVM), that reads any input at any
pixel, frame or filter and writes new pixels. Constant, Multiply and similar operations are
one-line scripts rather than built-in nodes.

This page is the Python module, `tech_comper`: build graphs, set knobs, render frames, read and
write scene files, and manage colour through OCIO.

## Install

```
pip install tech-comper
```

Wheels are built for CPython 3.12 and newer (one stable-ABI wheel per platform):
Linux x86_64 and arm64, Windows x86_64, macOS arm64 and x86_64 (macOS 14 and newer).

## Example

```python
import tech_comper as tc

g = tc.Graph()
grade = g.expression(
    'param float gain = 1.0 [0, 4] "Gain";\n'
    "out = vec4(0.5) * gain;",
    name="grade",
)
grade.format = (0, 0, 1920, 1080)   # a script with no inputs needs a format
grade.set("gain", 2.0)

img = tc.Renderer().render(grade, frame=1)
print(img.width, img.height, img.pixel(10, 10)["rgba.red"])   # 1920 1080 1.0
```

Images are zero-copy: `img["rgba.red"]` is a float32 array (row 0 at the bottom, y up) that
NumPy, `memoryview` and DLPack consumers can read directly.

Scene files written by the desktop app (`.tcs`) load with `tc.load_scene(path)`, and
`tc.color` gives access to the OpenColorIO configuration in use. A graph has a scene format
(`g.format`: the size of scripts without inputs) and an OCIO config setting (`g.ocio`), both
saved in scenes.

## Documentation

- [The Expression node](docs/expression-node.md): the scripting language and every built-in.
- [The app](docs/app.md): the desktop application.
- [Starter macros](docs/macros.md): Merge, Grade, Blur, Transform and other everyday tools,
  shipped as scripts.
- [Examples](docs/examples.md): keyers, despill, edge blur, particles, ink and a noise loop, as
  scripts (`examples/scripts/`) and ready-to-open scenes (`examples/scenes/`).

## Status

Version 0.2.0 beta 2, not yet on PyPI. The API may change before 1.0.

## License

[Apache License 2.0](LICENSE). Contributions are accepted under the same license (its section 5):
by submitting a change you license it under Apache-2.0, including the patent grant. See also
[NOTICE](NOTICE).
