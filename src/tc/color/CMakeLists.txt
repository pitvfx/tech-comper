# Colour management. OpenColorIO is private to color.cpp (no OCIO types in tc/color headers);
# without it (TC_ENABLE_COLOR=OFF) the built-in sRGB config is the only one.
tc_add_module(color
  SOURCES color.cpp
  DEPS tc::core)
if(TC_ENABLE_COLOR)
  target_link_libraries(tc_color PRIVATE OpenColorIO::OpenColorIO)
  target_compile_definitions(tc_color PUBLIC TC_HAS_COLOR=1)
endif()
