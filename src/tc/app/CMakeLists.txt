# The Qt 6 application. The UI lives in a library (tc_app_ui) so tests can drive it offscreen;
# Qt stays out of every other module.
find_package(Qt6 REQUIRED COMPONENTS Widgets OpenGL)

add_library(tc_app_ui STATIC
  curve_editor.cpp
  edge_item.cpp
  gpu_display.cpp
  history_panel.cpp
  knobs_widget.cpp
  main_window.cpp
  node_graph_scene.cpp
  node_graph_view.cpp
  node_item.cpp
  path_editor.cpp
  circle_editor.cpp
  properties_bin.cpp
  scene_settings.cpp
  properties_panel.cpp
  python_console.cpp
  script_editor.cpp
  theme.cpp
  timeline.cpp
  flow_layout.cpp
  viewer_panel.cpp
  viewer_widget.cpp)
add_library(tc::app_ui ALIAS tc_app_ui)
set_target_properties(tc_app_ui PROPERTIES AUTOMOC ON)
# Qt's `slots`/`signals`/`emit` macros would clash with engine names (TileView::Desc::slots).
target_compile_definitions(tc_app_ui PUBLIC QT_NO_KEYWORDS)
target_include_directories(tc_app_ui PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(tc_app_ui PUBLIC Qt6::Widgets Qt6::OpenGL tc::nodes tc::render tc::scene tc::color)
if(TC_ENABLE_IO)
  target_link_libraries(tc_app_ui PUBLIC tc::io)
  target_compile_definitions(tc_app_ui PUBLIC TC_HAVE_IO=1)
endif()
tc_target_warnings(tc_app_ui)
if(TC_APP_PYTHON)
  # Embedded Python: the tech_comper module compiled into the app (registered before Python
  # starts), nanobind built as a static library, libpython linked.
  if(NOT TARGET nanobind-static)
    nanobind_build_library(nanobind-static)
  endif()
  add_library(tc_python_embedded STATIC ${PROJECT_SOURCE_DIR}/src/tc/python/module.cpp)
  target_link_libraries(tc_python_embedded PUBLIC nanobind-static Python::Python tc::nodes tc::render tc::scene tc::color tc::expr)
  if(TC_ENABLE_IO)
    target_link_libraries(tc_python_embedded PUBLIC tc::io)
    target_compile_definitions(tc_python_embedded PRIVATE TC_HAVE_IO=1)
  endif()
  target_link_libraries(tc_app_ui PUBLIC tc_python_embedded)
  target_compile_definitions(tc_app_ui PUBLIC TC_HAVE_PYTHON=1)
endif()

add_executable(tech-comper main.cpp)
target_link_libraries(tech-comper PRIVATE tc::app_ui)
set_target_properties(tech-comper PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin)
tc_target_warnings(tech-comper)
