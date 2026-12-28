find_package(Catch2 3 QUIET)
if(NOT Catch2_FOUND)
  message(STATUS "Catch2 not found (no vcpkg?); fetching v3.7.1")
  include(FetchContent)
  FetchContent_Declare(Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG v3.7.1
    GIT_SHALLOW TRUE)
  FetchContent_MakeAvailable(Catch2)
  list(APPEND CMAKE_MODULE_PATH ${catch2_SOURCE_DIR}/extras)
endif()
include(Catch)

add_executable(tc_tests
  main.cpp
  test_box.cpp
  test_graph.cpp
  test_scene.cpp
  test_macros.cpp
  bench_knob_edit.cpp
  bench_spmd.cpp
  bench_fusion.cpp
  test_image_buffer.cpp
  test_tile_cache.cpp
  test_parallel.cpp
  test_parse_double.cpp
  test_evaluator.cpp
  test_evaluator_threads.cpp
  test_expr_parse.cpp
  test_expr_sema.cpp
  test_expr_ir.cpp
  test_expr_interp.cpp
  test_script_node.cpp
  test_params.cpp
  test_inout.cpp
  test_channels.cpp
  test_expr_jit.cpp
  test_own_math.cpp
  test_interleave.cpp
  test_fused_kernels.cpp
  test_measure.cpp
  test_measure_refs.cpp
  test_measure_frames.cpp
  bench_measure.cpp
  test_expr_filters.cpp
  test_scatter.cpp
  test_feedback.cpp
  test_keyer.cpp
  test_edge_blur.cpp
  test_disable.cpp
  test_channel_param.cpp
  test_diamond_keyer.cpp
  test_additive_despill.cpp
  test_noise_loop.cpp
  test_starter_macros.cpp
  test_example_scenes.cpp
  test_sampled.cpp
  test_expr_ranges.cpp
  test_expr_camera.cpp
  test_expr_inputs.cpp
  test_expr_random.cpp
  test_cancel.cpp
  test_path.cpp
  test_history.cpp
  test_knob_expr.cpp
  test_color.cpp
  test_expr_color.cpp
  bench_render.cpp
  bench_reproject.cpp
  # Small built-in nodes the engine tests need (cheap, known pixels). Artists write these as
  # scripts (`out = in * gain`); they aren't part of the product.
  fixtures/constant.cpp
  fixtures/multiply.cpp
  fixtures/translate.cpp)
target_include_directories(tc_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
find_package(Threads REQUIRED)  # bench_reproject runs tiles on std::thread
target_link_libraries(tc_tests PRIVATE Catch2::Catch2 tc::nodes tc::render tc::expr tc::scene tc::color Threads::Threads)
tc_target_warnings(tc_tests)
target_compile_definitions(tc_tests PRIVATE TC_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
# These tests compare DSL results with C++ formulas bit for bit. The DSL never fuses a*b + c into
# an FMA, so the C++ side mustn't either (-march=native enables FMA), as in tc_expr.
if(NOT MSVC)
  set_source_files_properties(test_expr_interp.cpp PROPERTIES COMPILE_OPTIONS -ffp-contract=off)
endif()

if(TC_ENABLE_IO)
  target_sources(tc_tests PRIVATE test_read.cpp test_write.cpp test_color_io.cpp bench_io.cpp)
  # Tests write their own fixture images with OIIO.
  target_link_libraries(tc_tests PRIVATE tc::io OpenImageIO::OpenImageIO)
  target_compile_definitions(tc_tests PRIVATE TC_HAVE_IO=1)
endif()

catch_discover_tests(tc_tests)

if(TC_BUILD_APP)
  add_subdirectory(app)
endif()
