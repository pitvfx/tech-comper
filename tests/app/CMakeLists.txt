add_executable(tc_app_tests main.cpp test_node_graph.cpp test_viewer.cpp test_knobs.cpp test_scene_files.cpp test_write_node.cpp test_script_editor.cpp test_properties_bin.cpp test_timeline.cpp test_undo.cpp test_python.cpp test_curve_editor.cpp test_viewer_tools.cpp test_path_editor.cpp test_circle_editor.cpp test_eyedropper.cpp test_macros.cpp test_disable.cpp test_scene_settings.cpp test_recovery.cpp test_gpu_display.cpp bench_viewer.cpp)
target_link_libraries(tc_app_tests PRIVATE Catch2::Catch2 tc::app_ui)
# The crash tests run the app itself.
add_dependencies(tc_app_tests tech-comper)
target_compile_definitions(tc_app_tests PRIVATE TC_APP_EXE="$<TARGET_FILE:tech-comper>")
tc_target_warnings(tc_app_tests)
catch_discover_tests(tc_app_tests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
