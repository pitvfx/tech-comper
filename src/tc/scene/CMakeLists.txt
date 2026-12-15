# Scene files: saving and loading graphs (Qt-free, so tools and bindings can use it).
tc_add_module(scene
  SOURCES scene_file.cpp history.cpp macros.cpp
  DEPS tc::graph tc::nodes tc::core tc::color)
if(TC_ENABLE_IO)
  target_link_libraries(tc_scene PUBLIC tc::io)
  target_compile_definitions(tc_scene PUBLIC TC_HAVE_IO=1)
endif()
