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
  measure_runner.cpp
  node_graph_scene.cpp
  node_graph_view.cpp
  node_item.cpp
  path_editor.cpp
  circle_editor.cpp
  crash_handler.cpp
  recovery.cpp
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
# tc_build_info.h: the version and git commit for crash reports, rewritten when the commit changes.
set(TC_BUILD_INFO_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
set(TC_BUILD_INFO_ARGS -DSOURCE_DIR=${PROJECT_SOURCE_DIR} -DOUT=${TC_BUILD_INFO_DIR}/tc_build_info.h -DVERSION=${TC_VERSION_LABEL}
    -P ${PROJECT_SOURCE_DIR}/cmake/GitVersion.cmake)
execute_process(COMMAND ${CMAKE_COMMAND} ${TC_BUILD_INFO_ARGS})
add_custom_target(tc_build_info COMMAND ${CMAKE_COMMAND} ${TC_BUILD_INFO_ARGS} BYPRODUCTS ${TC_BUILD_INFO_DIR}/tc_build_info.h)
add_dependencies(tc_app_ui tc_build_info)
target_include_directories(tc_app_ui PRIVATE ${TC_BUILD_INFO_DIR})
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

# The icons: the exe's (a resource, Windows), the bundle's (Resources, macOS). Built by
# packaging/icons.py from packaging/linux/icon.tcx.
set(TC_APP_ICON_SOURCES "")
if(WIN32)
  list(APPEND TC_APP_ICON_SOURCES ${PROJECT_SOURCE_DIR}/packaging/windows/tech-comper.rc)
endif()
if(APPLE)
  list(APPEND TC_APP_ICON_SOURCES ${PROJECT_SOURCE_DIR}/packaging/macos/tech-comper.icns)
  set_source_files_properties(${PROJECT_SOURCE_DIR}/packaging/macos/tech-comper.icns PROPERTIES
                              MACOSX_PACKAGE_LOCATION Resources)
endif()
add_executable(tech-comper main.cpp ${TC_APP_ICON_SOURCES})
target_link_libraries(tech-comper PRIVATE tc::app_ui)
# The window's icon at run time (title bars, taskbars, Alt+Tab; on Linux nothing else gives it).
qt_add_resources(tech-comper app_icon PREFIX /icons BASE ${PROJECT_SOURCE_DIR}/packaging/linux
                 FILES ${PROJECT_SOURCE_DIR}/packaging/linux/tech-comper.png)
set_target_properties(tech-comper PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/bin)
if(APPLE)
  set_target_properties(tech-comper PROPERTIES MACOSX_BUNDLE ON MACOSX_BUNDLE_BUNDLE_NAME tech-comper
                        MACOSX_BUNDLE_GUI_IDENTIFIER org.tech-comper.app MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION}
                        MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION} MACOSX_BUNDLE_ICON_FILE tech-comper.icns)
endif()
if(WIN32)
  set_target_properties(tech-comper PROPERTIES WIN32_EXECUTABLE ON)  # no console window
endif()
if(NOT WIN32)
  # Function names in crash reports' stack traces (backtrace_symbols needs them in the dynamic
  # symbol table).
  set_target_properties(tech-comper PROPERTIES ENABLE_EXPORTS ON)
endif()
tc_target_warnings(tech-comper)
