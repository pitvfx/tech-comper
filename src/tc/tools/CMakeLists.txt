add_executable(tc-sample tc_sample.cpp)
target_link_libraries(tc-sample PRIVATE tc::nodes tc::render)
set_target_properties(tc-sample PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin)
tc_target_warnings(tc-sample)
if(TC_ENABLE_IO)
  target_link_libraries(tc-sample PRIVATE tc::io)
  target_compile_definitions(tc-sample PRIVATE TC_HAVE_IO=1)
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
endif()
