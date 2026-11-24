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
  target_link_libraries(tc-render PRIVATE tc::nodes tc::render tc::io)
  set_target_properties(tc-render PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin)
  tc_target_warnings(tc-render)
endif()

if(TC_BUILD_TESTS)
  # 0.18 * 2 = 0.36 from a script param.
  add_test(NAME tc-sample.point COMMAND tc-sample --expr "param float gain = 1.0; out = vec4(0.18, 0.18, 0.18, 1.0) * gain;"
           --param gain=2 400 100 rgba.red)
  set_tests_properties(tc-sample.point PROPERTIES PASS_REGULAR_EXPRESSION "rgba\\.red +0\\.36\n")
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
  endif()
endif()
