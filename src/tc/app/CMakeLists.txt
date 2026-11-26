# The Qt 6 application. The UI lives in a library (tc_app_ui) so tests can drive it offscreen;
# Qt stays out of every other module.
find_package(Qt6 REQUIRED COMPONENTS Widgets)

add_library(tc_app_ui STATIC
  edge_item.cpp
  knobs_widget.cpp
  main_window.cpp
  node_graph_scene.cpp
  node_graph_view.cpp
  node_item.cpp
  properties_bin.cpp
  properties_panel.cpp
  script_editor.cpp
  theme.cpp
  timeline.cpp
  viewer_panel.cpp
  viewer_widget.cpp)
add_library(tc::app_ui ALIAS tc_app_ui)
set_target_properties(tc_app_ui PROPERTIES AUTOMOC ON)
# Qt's `slots`/`signals`/`emit` macros would clash with engine names (TileView::Desc::slots).
target_compile_definitions(tc_app_ui PUBLIC QT_NO_KEYWORDS)
target_include_directories(tc_app_ui PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(tc_app_ui PUBLIC Qt6::Widgets tc::nodes tc::render tc::scene tc::color)
if(TC_ENABLE_IO)
  target_link_libraries(tc_app_ui PUBLIC tc::io)
  target_compile_definitions(tc_app_ui PUBLIC TC_HAVE_IO=1)
endif()
tc_target_warnings(tc_app_ui)

add_executable(tech-comper main.cpp)
target_link_libraries(tech-comper PRIVATE tc::app_ui)
set_target_properties(tech-comper PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin)
tc_target_warnings(tech-comper)
