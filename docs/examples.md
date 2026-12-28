# Examples

Complete scripts in `examples/scripts/` (`.tcx`), each with a scene in `examples/scenes/`
(`.tcs`) that wires it up with knob values that work. Open a scene in the app:

```
./build/release-app/bin/tech-comper examples/scenes/particles.tcs
```

Double-click a node to see its knobs, press **Script** in its panel to read the whole script, and
press Space in the viewer to play. Every script is plain text: copy it into a Script node,
or save it as a macro ([app guide](app.md#37-macros)) to hand it to others as a node with knobs
and no code.

| Scene | Script(s) | Needs footage | 1080p per frame, 12 threads (1:1 / 1:2 / 1:4) |
|---|---|---|---|
| `noise_loop.tcs` | `noise_loop.tcx` | no | 41 / 12.6 / 3.9 ms |
| `particles.tcs` | `particles.tcx` (+ three sprite scripts in the scene) | no | ~63 ms playing forward |
| `ink_splatter.tcs` | `ink_splatter.tcx` | no | 74-180 ms (with an EXR write) |
| `keyer.tcs` | `keyer.tcx`, `edge_blur.tcx` | yes | keyer 16 / 6.1 / 2.0 ms; edge blur 27 / 10 / 6.2 ms |
| `diamond_keyer.tcs` | `diamond_keyer.tcx` | yes | 13.6 / 3.9 / 1.3 ms |
| `additive_despill.tcs` | `additive_despill.tcx` | yes | 10.9 / 3.8 / 1.3 ms |

Times are after a knob edit, from the release-native build on a 6-core laptop (Ryzen 5 5500U).
The viewer zoomed out to fit renders at 1:2 or 1:4, so it is much faster than full size.

---

## The footage

The three keying scenes read 48 frames of shot **07_1b** of *Tears of Steel*, the Blender
Foundation's open movie: an actor with fair hair in front of a green screen, lit warm. The
frames are scene-linear EXRs (16-bit half, PIZ, lossless) at 1920 x 1012, with Rec.709
primaries, so the scenes' Read nodes are set to the colorspace **Linear Rec.709 (sRGB)** and
convert into the working space (ACEScg).

Licence: Creative Commons Attribution 3.0. Credit: (CC) Blender Foundation | mango.blender.org.

The frames aren't in the repository (440 MB). Download them, then tell the scenes where they are
with the `TC_FOOTAGE` environment variable (the Read paths are
`$TC_FOOTAGE/tears_of_steel/07_1b/07_1b_#####.exr`):

```bash
export TC_FOOTAGE=~/tc-footage
mkdir -p "$TC_FOOTAGE/tears_of_steel/07_1b" && cd "$TC_FOOTAGE/tears_of_steel/07_1b"
base=https://anna.lysator.liu.se/pub/xiph/media/tearsofsteel/tearsofsteel-footage-exr/07_1b/linear_hd
for f in $(seq 1276 1323); do curl -fsSO "$base/07_1b_0$f.exr"; done
```

Start the app from a shell where `TC_FOOTAGE` is set (or put the `export` in your shell's
profile). Without it, the Read nodes say they can't open `$TC_FOOTAGE/...`. The scenes start at
frame 1299.

---

## Noise loop

`noise_loop.tcx` - a seamlessly looping animated noise (the technique of The Coding Train's 4D
noise loop). Each pixel samples 4D simplex noise at (x / Size, y / Size, cos a, sin a) x radius,
with the angle a going once round over the loop: a whole loop later is the same frame bit for
bit, so it plays forever without a seam. A generator (no inputs), at the scene format.

Knobs to try: **Size**, **Loop length**, **Loop radius** (how much it changes over the loop),
**Octaves**, **Roughness**, **Lacunarity**, **Contrast**, **Offset**, **Seed**, **Low colour**
and **High colour**.

Shows: `simplex()` in 4D, octaves written out in the script for their knobs.

## Particles

`particles.tcx` - a 2D particle system in one script. Up to 64 particles are born along an
emitter path, launched in random directions and pulled down by gravity; their motion is
computed from their age, so nothing is stored per particle. Trails come from **feedback**: the
script reads its own previous frame, fades it by **Trail** and composites this frame's
particles over it, so nothing ever gets brighter than the brightest sprite.

- **Sprites:** an input array, `sprites[]`. Connect any number of images (the scene has a
  pulsing dot, a turning star and a ring, each a small script); particle i uses sprite
  i % count, each read at its own random frame offset so they don't animate in step. A missing
  sprite draws a soft white dot.
- **Emitter:** a path param. Press Edit on its row and draw or reshape it in the viewer. With
  **Cycle** on, the emitter runs along the path over **Emitter cycle** frames and starts again;
  off, it goes along once and stops emitting. Without a path, particles come from the centre.
- Other knobs: **Particles** (how many), **Life**, **Speed**, **Gravity**, **Particle size**,
  **Sprite pixels**, **Time offset**, **Trail**, **Brightness**, **Seed**, **Tint**.

Shows: `feedback`, input arrays, paths (`path_at`), a per-particle loop.

## Ink splatter

`ink_splatter.tcx` - ink running out from a point to fill an area over a set time, with
fingers, a warped, organic front and a ragged edge. Also feedback: its state (a speed field, each
pixel's arrival time, the front's position) lives in extra channels of its own previous frame,
so each frame only works on the band the ink is entering.

- **Area:** a circle param: drag its centre, radii and rotation in the viewer. The ink reaches
  its edge (an ellipse when the radii differ, turned with the rotation).
- **Duration:** frames to reach the area's edge, from **First frame**; **Time falloff** works
  like a gamma (1 is constant speed, above 1 starts fast and ends slow).
- **Radius reached by:** Min (the slowest parts touch the edge, the rest run past), Max (the
  furthest fingers touch it) or Avg.
- Shape: **Distortion**, **Noise scale**, **Fingers**, **Finger count**, **Finger sharpness**,
  **Warp**, **Ragged edge**, **Start size**, **Softness**, **Seed**, **Colour**.

Shows: feedback with state channels, `circle` and `choice` params.

## Keyer

`keyer.tcx` - a colour-difference keyer in one script, like Keylight, with despill options.

- **Screen colour:** pick it with the swatch's **Pick** button in the viewer (drag a box over
  clean screen to average it). The screen channel is its largest component, so blue screens
  work too.
- **Matte:** **Screen balance**, **Screen gain**, **Clip black**, **Clip white**; optional
  `garbage` (forced to 0) and `core` (forced to 1) mattes.
- **Despill:** None, Screen (Keylight's: removes the screen colour by how much of it the pixel
  shows), Average, Max, Min; **Despill amount**. **Spill replacement:** None, Grey (keeps the
  brightness), Background (the background input's colour, so edges pick up the new scene's
  light), Colour.
- **Output:** Composite (over the background input), Premultiplied, Unpremultiplied, Matte,
  Status (where the matte is partly transparent).

`edge_blur.tcx` - softens only the edges of a matte, like Nuke's EdgeBlur, leaving the solid
inside and the outside untouched. **Size**, **Edge width**, **Edge mult**, **Quality**,
**Channels** (Alpha or RGBA), **Output** (Result or Edge mask). Its optional `edge_mask` input
finds the edges in another image's matte (**Mask channel**, a channel param), so the blur can go
after the merge.

The scene: plate -> keyer (Premultiplied) -> a Merge (the starter macro) over a gradient
backdrop -> edge blur, with the keyer's matte as the edge blur's `edge_mask`. Disable the edge blur (select it, **D**) to
compare.

## Diamond keyer

`diamond_keyer.tcx` - keys a region of colours, like Flame's Diamond Keyer. Each pixel's colour
is placed on a hue / saturation wheel (divided by its brightness, so a darker and a brighter
patch of the same screen land on the same spot). Around the picked **Center** colour sit an
inner and an outer diamond: inside the inner one the key is 1, outside the outer one 0, a smooth
ramp between.

- **Inner / Outer hue width** (degrees) and **Inner / Outer saturation width** (fractions of
  the centre's saturation).
- **Limit luma** with **Luma low**, **Luma high** and **Luma softness**: keeps very dark or bright pixels out (the wheel
  amplifies the noise of dark pixels: the scene's low limit protects the black glove).
- **Mode:** Screen (the selected colours become transparent) or Selection (they become the
  matte, for isolating skin or an object).
- **Output:** Premultiplied, Unpremultiplied, Matte, Status, **Wheel** (the wheel with both
  diamonds and the centre drawn over the frame: set Output to Wheel while tuning).

No despill: chain one (the keyer's, or the additive despill).

## Additive despill

`additive_despill.tcx` - Victor Perez's VKeyer technique: instead of only removing spill, it adds
the new background's light where the spill was. The plate is despilled (Average, Max or Min
limit the screen channel; Screen subtracts the screen colour), the difference between plate and
despilled plate is turned into a brightness (divided by the screen colour's, so pure screen is
1), multiplied by the background input (**Background as**: its colour or its luminance) and
**Gain**, and added back.
With the Screen method, clean screen becomes the background exactly and hair blends into it
naturally, with no matte at all.

**Output:** Result, Despilled, Spill (white where the plate is pure screen), Added. Alpha passes
through from the plate.

---

## Deflicker

`deflicker.tcx` - matches every frame's brightness to a **Reference frame**: the script measures
the image's summed luminance ([outputs](script-node.md#87-measuring-the-image-output-and-measure))
and scales each frame by the reference's value over its own. A script only, without a scene:
paste it into a Script node after your plate. The first frame shown measures two frames (its own and
the reference); each next one measures only itself.

It evens out the whole image's exposure. It can't fix flicker that differs across the frame, and
something bright entering the shot counts as a change of exposure.

---

## Writing your own

The [Script guide](script-node.md) covers the language; its
[section 19](script-node.md#19-examples) has short scripts for single techniques. The
example scripts are tested: `tc_tests "[keyer]"`, `"[edgeblur]"`, `"[diamond]"`, `"[despill]"`,
`"[noiseloop]"`, `"[feedback]"` (particles, ink), `"Deflicker*"`, and `"[examples]"` loads every scene and
renders the ones that don't need footage.
