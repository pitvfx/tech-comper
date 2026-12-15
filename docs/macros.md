# Starter macros

tech-comper has no built-in Merge, Blur or Grade nodes: they are short scripts. The starter
macros in `macros/` are those everyday tools, ready to use: press **Tab** in the node graph and
type a name. Each is an Expression node with its knobs and no code on show
([macros in the app guide](app.md#37-macros)); **Edit > Convert to Expression** shows the code,
and every script is a readable example of the language.

They ship with the app (`share/tech-comper/macros`) and are searched **last**: a macro of the same
name in `~/.tech-comper/macros` or `TC_MACRO_PATH` wins, so you can replace any of them.

Chains of the cheap ones (Grade, Exposure, Saturation, Merge, ...) run as one kernel: a Grade
into a Saturation into a Merge costs about one node.

## Merging

| Macro | Inputs | Knobs |
|---|---|---|
| **Merge** | B (first: the result has its size and other layers), A, Mask | Operation (over, under, plus, minus, from, multiply, screen, max, min, difference, in, out, atop, mask, stencil, divide, average, copy, as Nuke's, on premultiplied rgba), Mix, Mask channel |
| **KeyMix** | B, A, Mask | Mask channel, Mix, Invert mask. A where the mask is 1, B where 0; A without a mask |
| **Dissolve** | B, A | Which (0: B, 1: A) |
| **Switch** | Input[] (any number) | Which (from 0; past the last shows the last) |
| **Copy** | B, A | From (A's channel), To (B's red, green, blue or alpha) |

## Transforming

| Macro | Knobs |
|---|---|
| **Transform** | Translate, Rotate (degrees), Scale, Center, Filter (impulse, bilinear, cubic, mitchell, lanczos4, lanczos6). The result keeps the input's size; outside the moved image is black |
| **FrameOffset** | Offset (frames), Hold, Hold frame. Only the frame shown is read |

## Filtering

| Macro | Knobs |
|---|---|
| **Blur** | Size (radius, up to 64), Quality (samples: raise it if a large blur looks grainy) |
| **Sharpen** | Amount, Size (an unsharp mask of rgb) |
| **Glow** | Threshold, Size, Gain, Tint, Quality, Glow only |

## Colour

| Macro | Knobs |
|---|---|
| **Grade** | Blackpoint, Whitepoint, Lift, Gain, Multiply, Offset, Gamma, Black / White clamp, Mix (Nuke's formula, on rgb) |
| **Exposure** | Stops |
| **Saturation** | Saturation, Hue shift (degrees, keeping the luminance) |
| **Invert** | Channels (RGB, RGBA, Alpha) |
| **Clamp** | Minimum, Maximum, Channels, which ends to clamp |
| **Premult**, **Unpremult** | (rgb times / divided by alpha) |

## Channels and shapes

| Macro | Knobs |
|---|---|
| **Shuffle** | For red, green, blue and alpha: a channel of the input, black or white |
| **Crop** | Lower left, Upper right, Softness (outside is rgba 0) |
| **Vignette** | Area (an ellipse with handles in the viewer), Softness, Amount. Without an input: the vignette itself |

## Generators

Over the scene format (or the node's own, **Own format** in its panel).

| Macro | Knobs |
|---|---|
| **Constant** | Colour |
| **Ramp** | Point 0, Point 1, Colour 0, Colour 1, Type (linear, smooth, radial) |
| **Noise** | Size, Octaves, Evolution (per frame), Contrast, Offset, Translate, Seed (simplex fbm) |

## Speed

1080p after a knob edit, release-native build, 12 threads (Ryzen 5 5500U), full size / zoomed
out 1:2 / 1:4, copying the result out included (`tc_tests "Starter macros 1080p"`):

| Macro | 1:1 | 1:2 | 1:4 |
|---|---|---|---|
| Grade | 18 ms | 3.7 ms | 1.2 ms |
| Merge | 24 ms | 4.6 ms | 1.7 ms |
| Transform (rotated, cubic) | 26 ms | 7.7 ms | 3.3 ms |
| Noise (4 octaves) | 35 ms | 8.8 ms | 2.7 ms |
| Blur (32 samples) | 157 ms | 41 ms | 16 ms |
| Glow (32 samples) | 185 ms | 49 ms | 18 ms |

Blur and Glow read every sample through a filter at every pixel, so they cost the most; lower
Quality while working.

## Not here

Reformat (a script can't set its own output size), lens distortion and a real defocus.
