"""Tests of the tech_comper Python module (run by ctest: python -m unittest, PYTHONPATH=<build>/python).

Plain unittest and memoryview: no numpy needed.
"""
import os
import tempfile
import threading
import time
import unittest

import tech_comper as tc

HAVE_IO = "Read" in tc.node_types()


def rows(array):
    """A 2D array as a list of rows (row 0 = the bottom, y up)."""
    return memoryview(array).tolist()


class GraphTest(unittest.TestCase):
    def test_nodes_names_ids_and_removed_handles(self):
        g = tc.Graph()
        a = g.create("Script")
        b = g.create("Script", name="grade")
        self.assertIsInstance(a, tc.Script)
        self.assertEqual((a.name, b.name), ("Script1", "grade"))
        self.assertEqual(len(g), 2)
        self.assertNotEqual(a.id, b.id)
        self.assertEqual(g.find("grade"), b)
        self.assertEqual(g.find_id(b.id), b)
        self.assertIsNone(g.find("nope"))
        b.name = "comp"
        self.assertEqual(g.find_id(b.id).name, "comp")
        with self.assertRaises(ValueError):
            a.name = "comp"  # taken
        a.position = (10.0, 20.5)
        self.assertEqual(a.position, (10.0, 20.5))
        with self.assertRaises(ValueError):
            g.create("Blur")
        g.remove(a)
        self.assertFalse(a.alive)
        with self.assertRaises(ValueError):
            a.name  # the node is gone: an error, not a crash
        self.assertEqual(repr(a), "<removed node>")
        self.assertEqual(repr(b), "<Script 'comp'>")
        self.assertIs(b.graph, g)

    def test_connections_by_name_and_index_cycles_and_input_arrays(self):
        g = tc.Graph()
        src = g.expression("out = vec4(1.0);")
        comp = g.expression("input plate;\noptional input matte;\nout = plate(x, y);")
        self.assertEqual(comp.inputs, ["plate", "matte"])
        self.assertEqual(comp.missing_inputs, ["plate"])
        g.connect(comp, "plate", src)
        self.assertEqual(comp.input("plate"), src)
        self.assertEqual(comp.input(0), src)
        self.assertIsNone(comp.input("matte"))
        self.assertEqual(comp.missing_inputs, [])
        with self.assertRaises(KeyError):
            g.connect(comp, "plates", src)
        with self.assertRaises(IndexError):
            g.connect(src, 0, comp)  # a generator has no inputs
        loop = g.expression("input a;\nout = a(x, y);")
        g.connect(loop, "a", comp)
        with self.assertRaises(ValueError):
            g.connect(comp, "matte", loop)  # comp -> loop -> comp
        g.connect(comp, "plate", None)
        self.assertIsNone(comp.input("plate"))
        merge = g.expression("input plates[];\nvec4 s = vec4(0.0);\nfor (int i = 0; i < plates.length; i++) s += plates[i](x, y);\nout = s;")
        self.assertEqual(merge.inputs, ["plates[0]"])
        g.connect(merge, "plates[0]", src)
        g.connect(merge, "plates[1]", src)
        self.assertEqual(merge.inputs, ["plates[0]", "plates[1]", "plates[2]"])


class ScriptTest(unittest.TestCase):
    def test_scripts_diagnostics_params_and_keys(self):
        g = tc.Graph()
        e = g.expression("out = gian;")
        self.assertFalse(e.ok)
        sev, line, col, msg = e.diagnostics[0]
        self.assertEqual((sev, line, col), ("error", 1, 7))
        self.assertIn("gian", msg)
        with self.assertRaises(RuntimeError) as cm:
            e.check()
        self.assertIn("1:7", str(cm.exception))
        e.script = "param float gain = 1.0 [0, 4];\nparam vec3 tint = vec3(1.0, 0.5, 0.25);\nout.rgb = tint * gain;"
        e.check()
        self.assertEqual(e.params, ["gain", "tint"])
        self.assertEqual(e.get("gain"), 1.0)
        self.assertEqual(e.get("tint"), [1.0, 0.5, 0.25])
        e.set("gain", 2)
        e.set("tint", (0.1, 0.2, 0.3))
        self.assertAlmostEqual(e.get("tint")[2], 0.3)
        with self.assertRaises(ValueError):
            e.set("tint", [1.0])  # wrong count
        with self.assertRaises(KeyError):
            e.get("nope")
        e.set_key("gain", 1, 0.0, "linear")
        e.set_key("gain", 11, 10.0, "linear")
        self.assertAlmostEqual(e.get("gain", frame=6), 5.0)
        self.assertEqual(e.keys("gain"), [[(1.0, 0.0, "linear"), (11.0, 10.0, "linear")]])
        with self.assertRaises(ValueError):
            e.set_key("gain", 1, 0.0, "bezier")
        # Tangents: automatic until set; tied, then broken; back to automatic.
        self.assertEqual([s[3] for s in e.slopes("gain")[0]], [False, False])
        e.set_key("gain", 1, 0.0, "smooth")
        e.set_slopes("gain", 1, 2.0)
        self.assertEqual(e.slopes("gain")[0][0], (1.0, 2.0, 2.0, True))
        e.set_slopes("gain", 1, -1.0, 3.0)
        self.assertEqual(e.slopes("gain")[0][0], (1.0, -1.0, 3.0, True))
        self.assertGreater(e.get("gain", frame=1.01), 0.0)  # leaves at slope 3
        with self.assertRaises(ValueError):
            e.set_slopes("gain", 5, 1.0)  # no key there
        e.auto_slopes("gain", 1)
        self.assertFalse(e.slopes("gain")[0][0][3])
        # Knob expressions: from another node's knob, per frame; errors raise.
        other = g.expression("param float gain = 2.0;\nout = vec4(gain);", name="other")
        e.set_expression("gain", "other.gain * 3 + frame")
        self.assertEqual(e.expressions("gain"), ["other.gain * 3 + frame"])
        self.assertAlmostEqual(e.get("gain", frame=5), 11.0)
        with self.assertRaises(ValueError):
            e.set_expression("gain", "nope.gain")
        e.set_expression("gain", "")
        self.assertEqual(e.expressions("gain"), [""])
        e.set("gain", 3.0)  # a constant again
        self.assertEqual(e.keys("gain"), [[]])
        # A colorspace param links to another node's: get gives the linked value.
        c1 = g.expression("param colorspace src;\nout = vec4(1.0);", name="c1")
        c2 = g.expression("param colorspace src;\nout = vec4(1.0);", name="c2")
        c1.set("src", "sRGB")
        c2.set_expression("src", "c1.src")
        self.assertEqual(c2.expressions("src"), ["c1.src"])
        self.assertEqual(c2.get("src"), "sRGB")
        with self.assertRaises(ValueError):
            c2.set_expression("src", "other.gain")
        c2.set_expression("src", "")
        self.assertEqual(c2.expressions("src"), [""])
        e.format = (0, 0, 64, 32)
        self.assertEqual(e.format, (0, 0, 64, 32))
        self.assertIsNone(e.frame_window)
        e.frame_window = (-2, 2)
        self.assertEqual(e.frame_window, (-2, 2))
        e.frame_window = None
        self.assertFalse(e.clamp_white)
        e.clamp_white = True
        self.assertTrue(e.clamp_white)
        self.assertFalse(e.is_scatter)


class MacroTest(unittest.TestCase):
    def test_macros(self):
        # ctest sets TC_MACRO_PATH to a folder of the build; the library's folders are fixed when
        # the module first uses them, so the variable comes from the environment.
        folders = tc.macro_folders()
        self.assertTrue(folders)
        folder = os.environ.get("TC_MACRO_PATH")
        if folder:
            self.assertIn(folder, folders)
            # The starter macros come last.
            self.assertIn("Merge", tc.macros())
            os.makedirs(folder, exist_ok=True)
            with open(os.path.join(folder, "PyGlow.tcx"), "w") as f:
                f.write("param float gain = 1.0;\nout = vec4(gain);\n")
            tc.reload_macros()
            self.assertIn("PyGlow", tc.macros())
        g = tc.Graph()
        e = g.expression("out = 1.0;", name="glow")
        self.assertEqual(e.macro, "")
        e.macro = "PyGlow"
        self.assertEqual(e.macro, "PyGlow")
        g2, ui, warnings = tc.scene_from_string(g.to_string())
        self.assertEqual(g2.find("glow").macro, "PyGlow")


class ColorFunctionsTest(unittest.TestCase):
    def test_choice_params(self):
        g = tc.Graph()
        e = g.expression('param choice mode {"Min", "Max", "Average"} = "Max";\nout = vec4(float(mode));')
        e.check()
        self.assertEqual(e.choices("mode"), ["Min", "Max", "Average"])
        self.assertEqual(e.get("mode"), 1.0)
        e.set("mode", "Average")
        self.assertEqual(e.get("mode"), 2.0)
        e.set("mode", 0)
        self.assertEqual(e.get("mode"), 0.0)
        e.set("mode", 9)  # clamped to the last option
        self.assertEqual(e.get("mode"), 2.0)
        with self.assertRaises(ValueError):
            e.set("mode", "Median")
        self.assertEqual(e.choices("mode"), ["Min", "Max", "Average"])
        loaded, _, warnings = tc.scene_from_string(g.to_string())
        self.assertEqual(warnings, [])
        self.assertEqual(loaded.nodes[0].get("mode"), 2.0)

    def test_colorspace_params_and_colour_functions(self):
        tc.color.set_current(tc.color.builtin_srgb())
        try:
            g = tc.Graph()
            e = g.expression('param colorspace src = "sRGB";\nout.rgb = color_transform(vec3(0.5), src, "linear");\nout.a = rgb_to_hsv(vec3(1.0, 0.0, 0.0)).y;')
            e.check()
            e.format = (0, 0, 4, 4)
            self.assertEqual(e.get("src"), "sRGB")
            r = tc.Renderer()
            self.assertAlmostEqual(r.sample(e, 1, 1, 1), 0.2140411, places=6)
            self.assertEqual(r.sample(e, 1, 1, 1, "rgba.alpha"), 1.0)
            e.set("src", "linear")
            self.assertEqual(e.get("src"), "linear")
            self.assertAlmostEqual(r.sample(e, 1, 1, 1), 0.5, places=6)
            with self.assertRaises(ValueError):
                e.set("src", 1.0)  # a colorspace takes a name
        finally:
            tc.color.set_current(None)


class RenderTest(unittest.TestCase):
    def setUp(self):
        self.g = tc.Graph()
        self.ramp = self.g.expression("param float k = 1.0;\nout = vec4(float(x) * k, float(y), 0.5, 1.0);", name="ramp")
        self.ramp.format = (0, 0, 300, 260)  # across tiles
        self.r = tc.Renderer()

    def test_measure(self):
        plate = self.g.expression("param float gain = 2.0; out = vec4(x < 4 && y < 3 ? gain : 0.0);", name="plate")
        plate.format = (0, 0, 300, 260)
        stats = self.g.expression(
            "input p; output int whites; output float peak; output vec2 far;\n"
            "measure { if (in.r >= 1.0) whites++; peak = max(peak, in.r); if (in.r >= 1.0) far = max(far, vec2(x, y)); }\n"
            "out = in;", name="stats")
        stats.check()
        self.g.connect(stats, "p", plate)
        values = self.r.measure(stats, 1)
        self.assertEqual(values, {"whites": 12, "peak": 2.0, "far": (3.0, 2.0)})
        self.assertIsInstance(values["whites"], int)
        self.assertEqual(self.r.measure(plate), {})  # no outputs
        with self.assertRaisesRegex(ValueError, "Renderer.measure"):
            stats.get("whites")
        with self.assertRaisesRegex(ValueError, "read-only"):
            stats.set("whites", 3)
        # An edit above it: a new value; another node's knob reads it.
        plate.set("gain", 0.5)
        self.assertEqual(self.r.measure(stats)["whites"], 0)
        plate.set("gain", 2.0)
        self.ramp.set_expression("k", "stats.whites / 4", 0)
        self.assertEqual(self.r.render(self.ramp, 1).pixel(7, 3)["rgba.red"], 21.0)

    def test_pixels_as_arrays_row_zero_at_the_bottom(self):
        img = self.r.render(self.ramp, 1)
        self.assertEqual(img.bounds, (0, 0, 300, 260))
        self.assertEqual((img.width, img.height), (300, 260))
        self.assertEqual(img.channels, ["rgba.red", "rgba.green", "rgba.blue", "rgba.alpha"])
        self.assertIn("rgba.red", img)
        red, green = rows(img["rgba.red"]), rows(img["rgba.green"])
        self.assertEqual(len(red), 260)
        self.assertEqual(len(red[0]), 300)
        self.assertEqual(red[5][299], 299.0)
        self.assertEqual(green[259][0], 259.0)  # the last row is the top (y = 259)
        m = memoryview(img["rgba.blue"])
        self.assertEqual((m.format, m.shape, m.strides), ("f", (260, 300), (1200, 4)))
        self.assertEqual(img.pixel(7, 3), {"rgba.red": 7.0, "rgba.green": 3.0, "rgba.blue": 0.5, "rgba.alpha": 1.0})
        with self.assertRaises(KeyError):
            img["depth.Z"]
        # An array keeps the pixels alive after the image is gone.
        alpha = img["rgba.alpha"]
        del img
        self.assertEqual(rows(alpha)[100][100], 1.0)

    def test_regions_samples_frames_and_knobs(self):
        part = self.r.render(self.ramp, 1, region=(250, 10, 270, 12))
        self.assertEqual(part.bounds, (250, 10, 270, 12))
        self.assertEqual(rows(part["rgba.red"])[1][3], 253.0)
        self.assertEqual(self.r.sample(self.ramp, 1, 42, 9), 42.0)
        self.assertEqual(self.r.sample(self.ramp, 1, 42, 9, "rgba.green"), 9.0)
        self.ramp.set("k", 2.0)
        self.assertEqual(self.r.sample(self.ramp, 1, 42, 9), 84.0)
        self.assertGreater(self.r.threads, 0)

    def test_render_only_some_channels(self):
        img = self.r.render(self.ramp, 1, channels=["rgba.green", "nope"])
        self.assertEqual(img.channels, ["rgba.green"])
        self.assertEqual(rows(img["rgba.green"])[7][3], 7.0)

    def test_editing_while_another_thread_renders_raises(self):
        slow = self.g.expression("param float k = 1.0;\nfloat s = 0.0;\nfor (int i = 0; i < 400; i++) s += sin(float(i + x));\nout = vec4(s * k);")
        slow.format = (0, 0, 1920, 1080)
        done = threading.Event()

        def render():
            self.r.render(slow, 1)
            done.set()

        t = threading.Thread(target=render)
        t.start()
        time.sleep(0.05)
        if done.is_set():
            t.join()
            self.skipTest("the render finished before the edit")
        with self.assertRaises(RuntimeError) as cm:
            slow.set("k", 2.0)
        self.assertIn("being rendered", str(cm.exception))
        t.join()
        slow.set("k", 2.0)  # fine afterwards

    def test_path_params(self):
        e = self.g.expression("param path p;\nout = vec4(draw(p, 4.0), fill(p), 0.0, 1.0);")
        e.format = (0, 0, 100, 100)
        self.assertEqual(e.get("p"), {"closed": False, "points": [], "shapes": []})
        e.set("p", {"points": [(10, 10), (90, 10), (50, 90, -20, 0, 20, 0)], "closed": True})
        got = e.get("p")
        self.assertTrue(got["closed"])
        self.assertEqual(got["points"][2], (50.0, 90.0, -20.0, 0.0, 20.0, 0.0, 1.0, 0.0))
        self.assertEqual(self.r.sample(e, 1, 50, 40, "rgba.green"), 1.0)  # inside the triangle
        self.assertEqual(self.r.sample(e, 1, 50, 10, "rgba.red"), 1.0)  # on its bottom edge
        # Keys: every component at a frame (the same number of points).
        e.set_key("p", 1, [(10, 10), (90, 10), (50, 90)])
        e.set_key("p", 11, [(10, 30), (90, 30), (50, 90)])
        self.assertAlmostEqual(e.get("p", 6)["points"][0][1], 20.0, places=4)
        with self.assertRaises(ValueError):
            e.set("p", [(1, 2, 3)])

    def test_path_shapes(self):
        P = tc.path
        e = self.g.expression("param path p;\nout = vec4(fill(p, 0.0), fill(p, 0.0, evenodd), float(p.shapes), 1.0);")
        e.format = (0, 0, 100, 100)
        # A square with a reversed circle inside: a hole for nonzero fill too.
        e.set("p", P.shapes(P.rect(10, 10, 80, 80), P.reverse(P.circle(50, 50, 20))))
        got = e.get("p")
        self.assertEqual(got["shapes"], [(4, True), (4, True)])
        self.assertEqual(len(got["points"]), 8)
        self.assertEqual(self.r.sample(e, 1, 50, 50, "rgba.red"), 0.0)
        self.assertEqual(self.r.sample(e, 1, 15, 50, "rgba.red"), 1.0)
        self.assertEqual(self.r.sample(e, 1, 15, 50, "rgba.blue"), 2.0)
        # The same direction: nonzero fills the circle, even-odd doesn't.
        e.set("p", P.shapes(P.rect(10, 10, 80, 80), P.circle(50, 50, 20)))
        self.assertEqual(self.r.sample(e, 1, 50, 50, "rgba.red"), 1.0)
        self.assertEqual(self.r.sample(e, 1, 50, 50, "rgba.green"), 0.0)
        # Points with (count, closed) pairs.
        e.set("p", {"points": [(0, 0), (10, 0), (0, 5), (10, 5), (5, 9)], "shapes": [(2, False), (3, True)]})
        self.assertEqual(e.get("p")["shapes"], [(2, False), (3, True)])
        with self.assertRaises(ValueError):
            e.set("p", {"points": [(0, 0), (10, 0)], "shapes": [(3, False)]})
        # One shape dict works as a value; keys take shapes too (the same point count).
        e.set("p", P.star(50, 50, 40, 15))
        self.assertEqual(len(e.get("p")["points"]), 10)
        self.assertEqual(e.get("p")["points"][0][:2], (50.0, 90.0))
        e.set_key("p", 1, P.star(50, 50, 40, 15))
        e.set_key("p", 11, P.star(50, 50, 40, 15, rotation=36))
        self.assertGreater(abs(e.get("p", 6)["points"][0][0] - 50.0), 1.0)
        # Rounded rectangles, ellipses, polygons, transforms.
        self.assertEqual(len(P.rect(0, 0, 10, 10, radius=2)["points"]), 8)
        r = P.rect(0, 0, 10, 20)
        self.assertEqual([p[:2] for p in r["points"]], [(0, 0), (10, 0), (10, 20), (0, 20)])
        t = P.transform(r, translate=(5, 0), scale=2, center=(0, 0))
        self.assertEqual(t["points"][2][:2], (25.0, 40.0))
        q = P.transform(P.ellipse(0, 0, 10, 5), rotate=90)
        self.assertAlmostEqual(q["points"][0][0], 0.0, places=9)
        self.assertAlmostEqual(q["points"][0][1], 10.0, places=9)
        self.assertAlmostEqual(q["points"][0][4], -5 * 0.5522847498307936, places=9)  # the handle turned too
        self.assertFalse(P.polygon([(0, 0), (1, 1)], closed=False)["closed"])
        # SVG path data: subpaths become shapes, curves keep their controls, y flips with height.
        s = P.svg("M10 10 L 90 10 C 90 50 50 90 10 90 Z m 20 20 h 10 v 10 h-10 z", height=100)
        self.assertEqual([len(x["points"]) for x in s["shapes"]], [3, 4])
        self.assertTrue(all(x["closed"] for x in s["shapes"]))
        first = s["shapes"][0]["points"]
        self.assertEqual(first[0][:2], (10.0, 90.0))
        self.assertEqual(first[1][4:6], (0.0, -40.0))  # (90, 10) -> control (90, 50): up in SVG, down here
        self.assertEqual(s["shapes"][1]["points"][0][:2], (30.0, 70.0))
        q = P.svg("M0 0 Q 10 10 20 0")["shapes"][0]["points"]
        self.assertAlmostEqual(q[0][4], 20 / 3)
        self.assertAlmostEqual(q[1][2], -20 / 3)
        # Arcs become cubics: a half circle of radius 5 from (0, 0) to (10, 0), sweep 1 (through
        # (5, -5) in SVG's y-down coordinates), in two quarter turns.
        arc = P.svg("M0 0 A 5 5 0 0 1 10 0")["shapes"][0]
        self.assertEqual(len(arc["points"]), 3)
        self.assertAlmostEqual(arc["points"][1][0], 5.0, places=9)
        self.assertAlmostEqual(arc["points"][1][1], -5.0, places=9)
        self.assertAlmostEqual(arc["points"][2][0], 10.0, places=9)
        self.assertAlmostEqual(arc["points"][2][1], 0.0, places=9)
        # The flags are single digits, even run together: "a5 5 0 01 10 0" is the same arc.
        self.assertEqual(P.svg("M0 0 a5 5 0 01 10 0")["shapes"][0]["points"], P.svg("M0 0 A 5 5 0 0 1 10 0")["shapes"][0]["points"])
        # A flag other than 0 or 1 is an error.
        with self.assertRaises(ValueError):
            P.svg("M0 0 A 5 5 0 2 1 10 0")
        with self.assertRaises(ValueError):
            P.svg("M0 0 A 5 5 0 0 1")
        with self.assertRaises(ValueError):
            P.svg("10 10")
        e.set("p", s)
        self.assertEqual(len(e.get("p")["shapes"]), 2)

    def test_ctrl_c_stops_a_render_mid_frame(self):
        # SIGINT while a heavy frame renders (on a worker; this thread checks every 20 ms): the
        # render is cancelled and KeyboardInterrupt raised well before the frame would finish.
        import signal
        slow = self.g.expression("param float k = 1.0;\nfloat s = 0.0;\nfor (int i = 0; i < 20000; i++) s += sin(float(i + x));\nout = vec4(s * k);")
        slow.format = (0, 0, 1920, 1080)  # ~15 s on 12 threads: only a mid-frame cancel returns in time
        if not hasattr(signal, "SIGINT") or threading.current_thread() is not threading.main_thread():
            self.skipTest("needs signals on the main thread")
        # Not os.kill: on Windows that ends the process (exit code 2) instead of raising the signal.
        timer = threading.Timer(0.1, lambda: signal.raise_signal(signal.SIGINT))
        t0 = time.time()
        timer.start()
        with self.assertRaises(KeyboardInterrupt):
            self.r.render(slow, 1)
        stopped = time.time() - t0
        timer.join()
        # Usable afterwards, and a measure of this machine: one 256x256 tile (16 strips run in
        # parallel), of the frame's 40 tiles.
        slow.set("k", 2.0)
        t0 = time.time()
        self.r.render(slow, 1, region=(0, 0, 256, 256))
        tile = time.time() - t0
        # A cancel lands between strips (a JIT strip isn't interrupted): about 1.5 s here, against
        # ~15-18 s for the whole frame (~28 tiles' time on 12 threads). Slow runners scale both
        # (macOS x86_64 CI took 26 s to stop), so the bound is 8 tiles' time, a third of the frame
        # or less: a render that ran to the end still fails.
        self.assertLess(stopped, max(3.0, 8.0 * tile), "tile %.2f s" % tile)


class SceneAndHistoryTest(unittest.TestCase):
    def test_scene_round_trip_keeps_ids_and_settings(self):
        g = tc.Graph()
        a = g.expression("param float gain = 1.0;\nout = vec4(gain);", name="a")
        a.set("gain", 4.0)
        b = g.expression("input src;\nout = src(x, y) * 2.0;", name="b")
        g.connect(b, "src", a)
        text = g.to_string()
        h, ui, warnings = tc.scene_from_string(text)
        self.assertEqual(warnings, [])
        self.assertEqual(h.to_string(), text)
        self.assertEqual(h.find("a").id, a.id)
        self.assertEqual(h.find("b").input("src"), h.find("a"))
        self.assertEqual(h.find("a").get("gain"), 4.0)
        self.assertEqual(ui["range"], (1, 100))
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "s.tcs")
            g.save(path)
            k, _, _ = tc.load_scene(path)
            self.assertEqual(k.to_string(), text)
            with self.assertRaises(RuntimeError):
                tc.load_scene(os.path.join(d, "missing.tcs"))

    def test_each_edit_is_one_step_and_with_step_groups(self):
        g = tc.Graph()
        h = tc.History(g)
        with self.assertRaises(RuntimeError):
            tc.History(g)  # one per graph
        e = g.expression("param float k = 0.0;\nout = vec4(k);", name="e")
        self.assertEqual(h.undo_label, "Create e")
        e.set("k", 1.0)
        e.set("k", 2.0)
        self.assertEqual(h.undo_count, 3)
        with h.step("Many"):
            for i in range(10):
                e.set("k", 10.0 + i)
            e.position = (5.0, 5.0)
        self.assertEqual(h.undo_label, "Many")
        self.assertEqual(h.undo_count, 4)
        self.assertTrue(h.undo())
        self.assertEqual(e.get("k"), 2.0)
        self.assertEqual(e.position, (0.0, 0.0))
        self.assertTrue(h.undo())
        self.assertEqual(e.get("k"), 1.0)
        self.assertTrue(h.redo())
        self.assertEqual(e.get("k"), 2.0)
        while h.can_undo:
            h.undo()
        self.assertEqual(len(g), 0)
        while h.can_redo:
            h.redo()
        self.assertEqual(g.find("e").get("k"), 19.0)  # everything redone, the group's last value
        self.assertEqual(g.find("e").position, (5.0, 5.0))


class SceneFormatTest(unittest.TestCase):
    def test_generators_follow_the_graph_format(self):
        g = tc.Graph()
        self.assertEqual(g.format, (0, 0, 0, 0))
        e = g.expression("out = vec4(float(width));")
        g.format = (0, 0, 64, 32)
        r = tc.Renderer(threads=1)
        self.assertEqual(r.sample(e, 1, 3, 3, "rgba.red"), 64.0)
        g.format = (0, 0, 80, 32)
        self.assertEqual(r.sample(e, 1, 3, 3, "rgba.red"), 80.0)
        e.format = (0, 0, 10, 10)
        self.assertEqual(r.sample(e, 1, 3, 3, "rgba.red"), 10.0)
        g2, ui, warnings = tc.scene_from_string(g.to_string())
        self.assertEqual(g2.format, (0, 0, 80, 32))
        h = tc.History(g)
        g.format = (0, 0, 5, 5)
        self.assertEqual(h.undo_label, "Scene format")
        h.undo()
        self.assertEqual(g.format, (0, 0, 80, 32))

    def test_ocio_setting_is_saved(self):
        g = tc.Graph()
        self.assertEqual(g.ocio, "")
        g.ocio = "../config/show.ocio"
        g2, ui, warnings = tc.scene_from_string(g.to_string())
        self.assertEqual(g2.ocio, "../config/show.ocio")


class ColorTest(unittest.TestCase):
    def test_configs(self):
        b = tc.color.builtin_srgb()
        self.assertTrue(b.is_builtin)
        self.assertEqual(b.working_space, "linear")
        self.assertEqual(b.auto_space(False), "sRGB")
        self.assertEqual(b.displays, ["sRGB"])
        self.assertEqual(b.views("sRGB"), ["Standard"])
        current = tc.color.current()
        self.assertTrue(current.source)
        if tc.color.ocio_available:
            cg = tc.color.load("ocio://default")
            self.assertEqual(cg.working_space, "ACEScg")
            self.assertEqual(cg.role("texture_paint"), "sRGB Encoded Rec.709 (sRGB)")
            self.assertIn("ACES 1.0 - SDR Video", cg.views(cg.default_display))
        with self.assertRaises(RuntimeError):
            tc.color.load("/nonexistent.ocio")
        tc.color.set_current(b)
        self.assertTrue(tc.color.current().is_builtin)
        tc.color.set_current(None)


@unittest.skipUnless(HAVE_IO, "built without file I/O")
class FilesTest(unittest.TestCase):
    def test_write_nodes_frames_and_reading_back(self):
        tc.color.set_current(tc.color.builtin_srgb())
        try:
            with tempfile.TemporaryDirectory() as d:
                g = tc.Graph()
                e = g.expression("param float gain = 1.0;\nout = vec4(0.25 * gain, float(frame), 0.0, 1.0);")
                e.format = (0, 0, 32, 16)
                e.set_key("gain", 1, 1.0, "linear")
                e.set_key("gain", 3, 3.0, "linear")
                w = g.create("Write")
                self.assertIsInstance(w, tc.Write)
                g.connect(w, "in", e)
                w.path = os.path.join(d, "out.####.exr")
                w.frames = (1, 3)
                w.channels = ["rgba.red", "rgba.green"]
                r = tc.Renderer()
                files = r.write(w)
                self.assertEqual([os.path.basename(f) for f in files], ["out.0001.exr", "out.0002.exr", "out.0003.exr"])
                rd = g.create("Read")
                rd.path = os.path.join(d, "out.####.exr")
                info = rd.file_info(2)
                self.assertEqual(info["channels"], ["rgba.red", "rgba.green"])
                self.assertTrue(info["float"])
                self.assertEqual(r.sample(rd, 2, 3, 3), 0.5)
                self.assertEqual(r.sample(rd, 3, 3, 3, "rgba.green"), 3.0)
                # Any node to a PNG: sRGB on the way out, linear again when read.
                png = r.write_frame(e, 2, os.path.join(d, "e.####.png"))
                p = g.create("Read")
                p.path = png
                self.assertEqual(p.resolved_colorspace(), "sRGB")
                self.assertAlmostEqual(r.sample(p, 1, 0, 0), 0.5, delta=0.004)
                # Premultiplied: off by default, saved when on.
                self.assertFalse(w.premultiplied)
                self.assertFalse(p.premultiplied)
                w.premultiplied = True
                p.premultiplied = True
                self.assertTrue(w.premultiplied and p.premultiplied)
                self.assertEqual(g.to_string().count('"premultiplied": true'), 2)
                # Input hints: (title, tooltip) per input.
                h = g.expression('input plate "Background" tooltip "Under it all";\ninput raw;\nout = plate(x, y);')
                self.assertEqual(h.input_hints, [("Background", "Under it all"), ("raw", "")])
                with self.assertRaises(RuntimeError):
                    w.path = ""
                    r.write(w)
        finally:
            tc.color.set_current(None)


class ParamCallbackTest(unittest.TestCase):
    """Script.on_param: a callback when one param's settings change, not the others'."""

    def test_only_the_changed_param_calls_back(self):
        g = tc.Graph()
        e = g.expression('param float gain = 1.0; param float bias = 0.0;\nout = vec4(gain + bias);', name="grade")
        calls = []
        sub = e.on_param("gain", lambda node, name: calls.append((node.name, name, node.get("gain"))))
        e.set("gain", 2.5)
        self.assertEqual(calls, [("grade", "gain", 2.5)])
        e.set("bias", 1.0)  # another param: no call
        self.assertEqual(len(calls), 1)
        e.set_key("gain", 10, 4.0)  # keys are settings too
        self.assertEqual(len(calls), 2)
        e.set("gain", 2.5)
        self.assertEqual(len(calls), 3)  # 2.5 on a key-less constant again differs from the keyed one
        sub.cancel()
        e.set("gain", 7.0)
        self.assertEqual(len(calls), 3)

    def test_undo_and_unknown_params(self):
        g = tc.Graph()
        e = g.expression('param float gain = 1.0;\nout = vec4(gain);', name="grade")
        h = tc.History(g)
        calls = []
        sub = e.on_param("gain", lambda node, name: calls.append(name))
        e.set("gain", 3.0)
        h.undo()
        self.assertEqual(calls, ["gain", "gain"])
        with self.assertRaises(KeyError):
            e.on_param("nope", lambda node, name: None)
        sub.cancel()


class GraphEventsTest(unittest.TestCase):
    """Graph.on_event: callbacks for added, removed, changed, connection and moved nodes."""

    def test_events_follow_edits_and_cancel_stops_them(self):
        g = tc.Graph()
        seen = []
        sub = g.on_event(lambda event, node: seen.append((event, node.name if node is not None else None)))
        self.assertTrue(sub.active)
        e = g.expression("out = vec4(1.0);", name="a")
        # The node is added under its generated name, then renamed (a 'changed' event).
        self.assertIn(("added", "Script1"), seen)
        self.assertIn(("changed", "a"), seen)
        before = len(seen)
        g.expression("out = vec4(0.5);", name="b")
        self.assertIn(("added", "Script1"), seen[before:])  # "a" took the name
        g.remove(e)
        self.assertIn(("removed", "a"), seen)
        sub.cancel()  # a graph with an active subscription lives until it is cancelled
        self.assertFalse(sub.active)
        n = len(seen)
        g.expression("out = vec4(0.25);", name="c")
        self.assertEqual(len(seen), n)

    def test_changes_connections_and_moves_are_reported(self):
        g = tc.Graph()
        a = g.expression("input src;\nout = in;", name="a")
        b = g.expression("out = vec4(1.0);", name="b")
        events = []
        sub = g.on_event(lambda event, node: events.append(event))
        g.connect(a, "src", b)
        self.assertIn("connection", events)
        del events[:]
        a.script = "input src;\nout = in * 2.0;"
        self.assertIn("changed", events)
        sub.cancel()

    def test_about_to_change_comes_before_the_change(self):
        g = tc.Graph()
        e = g.expression("param float gain = 1.0;\nout = vec4(gain);", name="a")
        events = []
        sub = g.on_event(lambda event, node: events.append((event, node.name if node is not None else None)))
        del events[:]
        e.set("gain", 2.0)
        names = [ev for ev, _ in events]
        self.assertIn("about_to_change", names)
        self.assertIn("changed", names)
        self.assertLess(names.index("about_to_change"), names.index("changed"))
        sub.cancel()

    def test_a_raising_callback_is_reported_and_the_edit_still_happens(self):
        g = tc.Graph()

        def bad(event, node):
            raise RuntimeError("boom")

        sub = g.on_event(bad)
        g.expression("out = vec4(1.0);", name="ok")
        self.assertIsNotNone(g.find("ok"))
        sub.cancel()

    def test_a_subscriber_can_cancel_itself_during_a_callback(self):
        g = tc.Graph()
        box = {}
        calls = []

        def once(event, node):
            calls.append(event)
            box["sub"].cancel()

        box["sub"] = g.on_event(once)
        g.expression("out = vec4(1.0);", name="x")
        g.expression("out = vec4(1.0);", name="y")
        self.assertEqual(calls, ["added"])
        box["sub"] = None


class StubsTest(unittest.TestCase):
    """The type stubs (tech_comper/*.pyi, written next to the module by the build) name what the module has."""

    def stub_text(self, name):
        path = os.path.join(os.path.dirname(tc.__file__), "tech_comper", name)
        if not os.path.exists(path):
            self.skipTest("stubs not generated (the build's tech_comper_stub target)")
        with open(path, encoding="utf-8") as f:
            return f.read()

    def test_every_public_name_has_a_stub(self):
        top = self.stub_text("__init__.pyi")
        for name in dir(tc):
            # "Expression" is the node's old name, an attribute alias (stubgen emits no stub for those).
            if name.startswith("_") or name in ("app", "color", "path", "Expression"):
                continue
            self.assertTrue(f"class {name}" in top or f"def {name}" in top, name)

    def test_submodules_have_stubs(self):
        for sub, names in (("color", ["Config", "current", "load"]), ("path", ["rect", "ellipse"]),
                           ("app", ["add_menu"])):
            text = self.stub_text(sub + ".pyi")
            for name in names:
                self.assertIn(name, text, sub + "." + name)


if __name__ == "__main__":
    unittest.main()
