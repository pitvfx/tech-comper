# Keyer example script (design)

**Why:** an example of a real compositing tool written as one script: a Keylight-style
colour-difference keyer with despill options, for green (or blue) screen plates. The user
chose one script, like Keylight, over separate keyer / despill / merge scripts.

**Footage:** Tears of Steel shot 07_1b, frames 1276-1323 of the 1920x1012 linear EXRs
(CC-BY 3.0, Blender Foundation), in `~/tc-footage/tears_of_steel/07_1b/`, not in the repo.
The files are scene-linear with Rec.709 primaries (not stated in them: worked out from the
pixels; ACES AP0 and S-Gamut read as impossible magentas), so the Read's colourspace is
"Linear Rec.709 (sRGB)". The screen is slightly negative in red (outside Rec.709): the key
works on the values as they are, never clamped first.

## Approaches
1. One script like Keylight (chosen): one node, all knobs, a good macro; despill can use the
   background because the script sees it.
2. Separate keyer, despill and merge scripts: simpler parts, mixable; more nodes to wire, the
   screen colour linked across them. Not chosen.

## The script: `examples/scripts/keyer.tcx`
- Inputs: `plate`; optional `background` (composited under, and a despill replacement);
  optional `garbage` (alpha 1 forces the matte to 0) and `core` (alpha 1 forces it to 1).
- Key: the screen channel p is the largest component of the picked screen colour S (a
  `color` param, so the viewer's eyedropper picks it); the other two a, b. For a colour c,
  d(c) = c_p - (balance * c_a + (1 - balance) * c_b). raw = d(c) / d(S) (1 on the screen);
  matte = 1 - gain * raw, then clip black / clip white rescale it into [0, 1]; garbage and
  core after.
- Despill (menu, with an amount): None; Screen (Keylight: c - k S, k = clamp(1 - unclipped
  matte, 0, 1), and the result is premultiplied); Average / Max / Min (c_p limited to the
  average, larger or smaller of c_a and c_b).
- Spill replacement (menu): None; Grey (the luminance removed added back as grey); Background
  (added back in the background's colour at the pixel, at the same luminance; grey without a
  background); Colour (a picked colour). Luminance with ACEScg's (AP1) weights.
- Output (menu): Composite (over the background, or black); Premultiplied; Unpremultiplied;
  Matte; Status (0 black, 1 white, between grey).

## My calls (the user may correct them)
- The key works in the working space (ACEScg) after the Read's conversion.
- No matte shrink or blur in this script: it would recompute the key at every neighbour,
  costing far more than the key; a separate script later.
- Test: a synthetic green-screen frame: screen -> 0, foreground -> 1, each despill method
  removes the spill from a grey object, Grey keeps its luminance, the outputs relate as they
  should.
- A scene `~/tc-scenes/keyer.tcs` (Read of the 48 frames, the keyer, a plain background), and
  timings at 1080p, steps 1, 2 and 4.
