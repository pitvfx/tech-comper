"""Build a small comp from Python and render it.

  PYTHONPATH=build/release-native/python python3 examples/python/grade_and_render.py /shots/plate.####.exr /tmp/out
"""
import sys

import tech_comper as tc

plate_path, out_dir = sys.argv[1], sys.argv[2]

g = tc.Graph()
history = tc.History(g)  # optional: undo works from Python too

plate = g.create("Read", name="plate")
plate.path = plate_path

grade = g.expression(
    """input plate;
param float gain = 1.0 [0, 4] "Gain";
param vec3 lift;
out.rgb = plate(x, y).rgb * gain + lift;
""",
    name="grade",
)
grade.check()  # raises with line:col messages if the script doesn't compile
g.connect(grade, "plate", plate)
grade.set_key("gain", 1001, 1.0)
grade.set_key("gain", 1010, 2.0)

write = g.create("Write", name="out")
g.connect(write, "in", grade)
write.path = f"{out_dir}/graded.####.exr"
write.frames = (1001, 1010)

r = tc.Renderer()
img = r.render(grade, 1005)  # pixels of any node at any frame, zero-copy
red = memoryview(img["rgba.red"])  # or numpy.asarray(img["rgba.red"]); row 0 is the bottom
print("frame 1005:", img.bounds, "red at (10, 10):", red[10, 10])

for path in r.write(write):
    print("wrote", path)
g.save(f"{out_dir}/graded.tcs")  # opens in the app, renders with tc-render --scene
