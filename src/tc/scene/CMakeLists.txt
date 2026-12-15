# Scene files: saving and loading graphs (Qt-free, so tools and bindings can use it).
tc_add_module(scene
  SOURCES scene_file.cpp history.cpp macros.cpp
  DEPS tc::graph tc::nodes tc::core tc::color)
if(TC_ENABLE_IO)
  target_link_libraries(tc_scene PUBLIC tc::io)
  target_compile_definitions(tc_scene PUBLIC TC_HAVE_IO=1)
endif()
# The starter macros of the source tree (macros/), for development builds; installed builds find
# share/tech-comper/macros next to the binary (MacroLibrary::bundledFolder).
target_compile_definitions(tc_scene PRIVATE TC_SOURCE_MACRO_DIR="${PROJECT_SOURCE_DIR}/macros")
target_link_libraries(tc_scene PRIVATE ${CMAKE_DL_LIBS})
