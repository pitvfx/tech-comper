add_executable(tc-sample tc_sample.cpp)
target_link_libraries(tc-sample PRIVATE tc::nodes tc::render)
set_target_properties(tc-sample PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin)
tc_target_warnings(tc-sample)
if(TC_ENABLE_IO)
  target_link_libraries(tc-sample PRIVATE tc::io)
  target_compile_definitions(tc-sample PRIVATE TC_HAVE_IO=1)
endif()

if(TC_ENABLE_IO)
  add_executable(tc-render tc_render.cpp)
  target_link_libraries(tc-render PRIVATE tc::nodes tc::render tc::io tc::scene)
  set_target_properties(tc-render PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin)
  tc_target_warnings(tc-render)
endif()

if(TC_BUILD_TESTS)
  # 0.18 * 2 = 0.36 from a script param.
  add_test(NAME tc-sample.point COMMAND tc-sample --expr "param float gain = 1.0; out = vec4(0.18, 0.18, 0.18, 1.0) * gain;"
           --param gain=2 400 100 rgba.red)
  set_tests_properties(tc-sample.point PROPERTIES PASS_REGULAR_EXPRESSION "rgba\\.red +0\\.36\n")
  # What the script measures over its whole image, for one pixel asked for.
  add_test(NAME tc-sample.measure COMMAND tc-sample --format 64,32
           --expr "output int whites$<SEMICOLON> output vec2 far$<SEMICOLON> measure { if (x < 4 && y < 3) { whites++$<SEMICOLON> far = max(far, vec2(x, y))$<SEMICOLON> } } out = vec4(whites)$<SEMICOLON>" 9 9 rgba.red)
  set_tests_properties(tc-sample.measure PROPERTIES PASS_REGULAR_EXPRESSION "output  whites = 12\noutput  far = 3 2\n.*rgba\\.red +12\n")
  # An animated param halfway between linear keys 1 and 3: gain 2.
  add_test(NAME tc-sample.keys COMMAND tc-sample --expr "param float gain = 1.0; out = vec4(0.18) * gain;"
           --key gain@1=1 --key gain@11=3 --interp linear --frame 6 100 100 rgba.red)
  set_tests_properties(tc-sample.keys PROPERTIES PASS_REGULAR_EXPRESSION "gain = 2   \\(animated\\).*rgba\\.red +0\\.36\n")
  add_test(NAME tc-sample.one-thread COMMAND tc-sample --threads 1 --expr "out = vec4(0.36);" --region 0,0,1920,1080)
  set_tests_properties(tc-sample.one-thread PROPERTIES PASS_REGULAR_EXPRESSION "threads 1\n.*rgba\\.red +0\\.36 +0\\.36 +0\\.36")
  add_test(NAME tc-sample.compile-error COMMAND tc-sample --expr "out = gian;" 1 1)
  set_tests_properties(tc-sample.compile-error PROPERTIES WILL_FAIL TRUE)
  add_test(NAME tc-sample.bad-args COMMAND tc-sample 1)
  set_tests_properties(tc-sample.bad-args PROPERTIES WILL_FAIL TRUE)
  if(TC_ENABLE_IO)
    # Render 2 frames of a generator with an animated param, then read one back through tc-sample.
    set(_out "${CMAKE_CURRENT_BINARY_DIR}/tc_render_smoke.####.exr")
    add_test(NAME tc-render.generate COMMAND tc-render --expr "param float gain = 1.0; out = vec4(0.25) * gain;"
             --format 320,180 --key gain@1=1 --key gain@2=3 --interp linear --frames 1-2 --out ${_out})
    set_tests_properties(tc-render.generate PROPERTIES FIXTURES_SETUP tc_render_out
                         PASS_REGULAR_EXPRESSION "frame 2 .*tc_render_smoke\\.0002\\.exr")
    # The file feeds a script input: frame 2 has gain 3, so 0.75 everywhere.
    add_test(NAME tc-render.readback COMMAND tc-sample --read ${_out} --frame 2 --expr "input plate; out = plate(x, y);" 100 50 rgba.red)
    set_tests_properties(tc-render.readback PROPERTIES FIXTURES_REQUIRED tc_render_out PASS_REGULAR_EXPRESSION "rgba\\.red +0\\.75\n")
    # A measurement that needs frame 0's file, which isn't there: the message, not a crash.
    add_test(NAME tc-sample.measure-missing COMMAND tc-sample --read ${_out} --frame 1
             --expr "input p$<SEMICOLON> output float l$<SEMICOLON> measure { l += in.r$<SEMICOLON> } out = vec4(l@(frame - 1))$<SEMICOLON>" 1 1)
    set_tests_properties(tc-sample.measure-missing PROPERTIES FIXTURES_REQUIRED tc_render_out
                         PASS_REGULAR_EXPRESSION "tc-sample: file not found: .*tc_render_smoke\\.0000\\.exr")
    add_test(NAME tc-render.no-format COMMAND tc-render --expr "out = 1.0;" --out ${_out})
    set_tests_properties(tc-render.no-format PROPERTIES WILL_FAIL TRUE)
    # Keys from a column file: gain 0.5 at frame 1, 0.75 at frame 2.
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/tc_render_keys.chan" "# frame gain\n1 0.5\n2 0.75\n")
    set(_keys_out "${CMAKE_CURRENT_BINARY_DIR}/tc_render_keys.####.exr")
    add_test(NAME tc-render.keys-file COMMAND tc-render --expr "param float gain; out = vec4(gain);" --format 64,32
             --keys-file "gain=${CMAKE_CURRENT_BINARY_DIR}/tc_render_keys.chan" --frames 1-2 --out ${_keys_out})
    set_tests_properties(tc-render.keys-file PROPERTIES FIXTURES_SETUP tc_render_keys PASS_REGULAR_EXPRESSION "keys +2 rows")
    add_test(NAME tc-render.keys-readback COMMAND tc-sample --read ${_keys_out} --frame 2 --expr "input k; out = k(x, y);" 10 10 rgba.red)
    set_tests_properties(tc-render.keys-readback PROPERTIES FIXTURES_REQUIRED tc_render_keys PASS_REGULAR_EXPRESSION "rgba\\.red +0\\.75\n")
    # Required inputs must be given; an input array takes one --input per element.
    add_test(NAME tc-render.missing-input COMMAND tc-render --expr "input a; out = a(x, y);" --format 8,8 --out ${_out})
    set_tests_properties(tc-render.missing-input PROPERTIES WILL_FAIL TRUE)
    set(_arr_out "${CMAKE_CURRENT_BINARY_DIR}/tc_render_array.####.exr")
    add_test(NAME tc-render.input-array COMMAND tc-render --expr "input plates[]; vec4 s = vec4(0.0); for (int i = 0; i < plates.length; i++) s += plates[i](x, y); out = s;"
             --input plates=${_out} --input plates=${_out} --frames 2 --out ${_arr_out})
    set_tests_properties(tc-render.input-array PROPERTIES FIXTURES_REQUIRED tc_render_out FIXTURES_SETUP tc_render_array)
    add_test(NAME tc-render.input-array-readback COMMAND tc-sample --read ${_arr_out} --frame 2 --expr "input k; out = k(x, y);" 100 50 rgba.red)
    set_tests_properties(tc-render.input-array-readback PROPERTIES FIXTURES_REQUIRED tc_render_array PASS_REGULAR_EXPRESSION "rgba\\.red +1\\.5\n")
    # A camera from a Nuke-style .chan (frame tx ty tz rx ry rz focal).
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/tc_render_cam.chan" "1 0.5 0 0 0 0 0 30\n2 0.75 0 0 0 0 0 40\n")
    set(_cam_out "${CMAKE_CURRENT_BINARY_DIR}/tc_render_cam.####.exr")
    add_test(NAME tc-render.keys-camera COMMAND tc-render --expr "param camera cam; out = vec4(float(cam.position.x + cam.focal * 0.01));"
             --format 64,32 --keys-file "cam=${CMAKE_CURRENT_BINARY_DIR}/tc_render_cam.chan" --frames 1-2 --out ${_cam_out})
    set_tests_properties(tc-render.keys-camera PROPERTIES FIXTURES_SETUP tc_render_cam PASS_REGULAR_EXPRESSION "keys +2 rows")
    add_test(NAME tc-render.keys-camera-readback COMMAND tc-sample --read ${_cam_out} --frame 2 --expr "input k; out = k(x, y);" 10 10 rgba.red)
    set_tests_properties(tc-render.keys-camera-readback PROPERTIES FIXTURES_REQUIRED tc_render_cam PASS_REGULAR_EXPRESSION "rgba\\.red +1\\.15\n")
    # A saved scene: its node, knob values and format come from the file.
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/tc_render_scene.tcs" [=[{"tech-comper": 1, "ui": {"viewed": "gen"}, "nodes": [
      {"type": "Script", "name": "gen", "format": [0, 0, 64, 32],
       "script": "param float gain = 1.0;\nout = vec4(0.25) * gain;", "params": {"gain": {"value": [2]}}}]}]=])
    set(_scene_out "${CMAKE_CURRENT_BINARY_DIR}/tc_render_scene.####.exr")
    add_test(NAME tc-render.scene COMMAND tc-render --scene "${CMAKE_CURRENT_BINARY_DIR}/tc_render_scene.tcs" --frames 3 --out ${_scene_out})
    set_tests_properties(tc-render.scene PROPERTIES FIXTURES_SETUP tc_render_scene PASS_REGULAR_EXPRESSION "format +64x32")
    add_test(NAME tc-render.scene-readback COMMAND tc-sample --read ${_scene_out} --frame 3 --expr "input s; out = s(x, y);" 5 5 rgba.red)
    set_tests_properties(tc-render.scene-readback PROPERTIES FIXTURES_REQUIRED tc_render_scene PASS_REGULAR_EXPRESSION "rgba\\.red +0\\.5\n")
    # A macro whose file isn't found renders from the copy saved in the scene, with a warning.
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/tc_render_macro.tcs" [=[{"tech-comper": 1, "nodes": [
      {"type": "Script", "name": "gen", "format": [0, 0, 16, 16], "macro": "Nowhere",
       "script": "out = vec4(0.5);"}]}]=])
    add_test(NAME tc-render.macro-missing COMMAND tc-render --scene "${CMAKE_CURRENT_BINARY_DIR}/tc_render_macro.tcs" --node gen
             --frames 1 --out "${CMAKE_CURRENT_BINARY_DIR}/tc_render_macro.####.exr")
    set_tests_properties(tc-render.macro-missing PROPERTIES PASS_REGULAR_EXPRESSION "macro 'Nowhere' wasn't found")
    # A scene with a Write node: its path and frames come from the scene; frame 2 has gain 2.
    set(_write_out "${CMAKE_CURRENT_BINARY_DIR}/tc_render_write.####.exr")
    string(REPLACE "@OUT@" "${_write_out}" _write_scene [=[{"tech-comper": 1, "nodes": [
      {"type": "Script", "name": "gen", "format": [0, 0, 48, 24],
       "script": "param float gain = 1.0;\nout = vec4(0.25) * gain;",
       "params": {"gain": {"value": [1], "keys": [[[1, 1, "linear"], [3, 3, "linear"]]]}}},
      {"type": "Write", "name": "out", "id": "00000000000000aa", "path": "@OUT@", "frames": [1, 3], "inputs": [{"input": "in", "from": "gen"}]}]}]=])
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/tc_render_write.tcs" "${_write_scene}")
    add_test(NAME tc-render.scene-writes COMMAND tc-render --scene "${CMAKE_CURRENT_BINARY_DIR}/tc_render_write.tcs")
    set_tests_properties(tc-render.scene-writes PROPERTIES FIXTURES_SETUP tc_render_write
                         PASS_REGULAR_EXPRESSION "format 48x24.*frame 3 .*tc_render_write\\.0003\\.exr.*done +3 frame")
    add_test(NAME tc-render.scene-writes-readback COMMAND tc-sample --read ${_write_out} --frame 2 --expr "input s; out = s(x, y);" 5 5 rgba.red)
    set_tests_properties(tc-render.scene-writes-readback PROPERTIES FIXTURES_REQUIRED tc_render_write PASS_REGULAR_EXPRESSION "rgba\\.red +0\\.5\n")
    # --node picks the Write; --frames overrides its range.
    add_test(NAME tc-render.scene-write-frames COMMAND tc-render --scene "${CMAKE_CURRENT_BINARY_DIR}/tc_render_write.tcs" --node out --frames 2)
    set_tests_properties(tc-render.scene-write-frames PROPERTIES FIXTURES_REQUIRED tc_render_write PASS_REGULAR_EXPRESSION "frames 2-2.*done +1 frame")
    # Colour: an 8-bit output is written in sRGB (0.5 linear -> 188), and read back as linear.
    set(_png_out "${CMAKE_CURRENT_BINARY_DIR}/tc_render_color.####.png")
    add_test(NAME tc-render.color-png COMMAND tc-render --expr "out = vec4(0.5, 0.5, 0.5, 1.0);" --format 8,8 --out ${_png_out})
    set_tests_properties(tc-render.color-png PROPERTIES FIXTURES_SETUP tc_render_png PASS_REGULAR_EXPRESSION "colour ")
    add_test(NAME tc-render.color-png-readback COMMAND tc-sample --read ${_png_out} --expr "input s; out = s(x, y);" 2 2 rgba.red)
    set_tests_properties(tc-render.color-png-readback PROPERTIES FIXTURES_REQUIRED tc_render_png PASS_REGULAR_EXPRESSION "rgba\\.red +0\\.50")
    add_test(NAME tc-render.bad-ocio COMMAND tc-render --ocio /nonexistent.ocio --expr "out = 1.0;" --format 8,8 --out ${_png_out})
    set_tests_properties(tc-render.bad-ocio PROPERTIES WILL_FAIL TRUE)
    # --node by id (the scene file's "id": kept through renames).
    add_test(NAME tc-render.scene-write-id COMMAND tc-render --scene "${CMAKE_CURRENT_BINARY_DIR}/tc_render_write.tcs" --node 00000000000000aa --frames 1)
    set_tests_properties(tc-render.scene-write-id PROPERTIES FIXTURES_REQUIRED tc_render_write PASS_REGULAR_EXPRESSION "frames 1-1.*done +1 frame")
    add_test(NAME tc-render.scene-write-param COMMAND tc-render --scene "${CMAKE_CURRENT_BINARY_DIR}/tc_render_write.tcs" --param gain=2)
    set_tests_properties(tc-render.scene-write-param PROPERTIES WILL_FAIL TRUE)
    add_test(NAME tc-render.scene-bad-node COMMAND tc-render --scene "${CMAKE_CURRENT_BINARY_DIR}/tc_render_scene.tcs" --node nope --out ${_scene_out})
    set_tests_properties(tc-render.scene-bad-node PROPERTIES WILL_FAIL TRUE)
  endif()
endif()
