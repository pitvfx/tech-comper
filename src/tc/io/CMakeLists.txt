# File I/O through OpenImageIO (found in the root CMakeLists). OIIO is a private dependency:
# no OIIO types in tc/io headers.

tc_add_module(io
  SOURCES chan.cpp channel_names.cpp exr_fast.cpp exr_write.cpp read.cpp write.cpp
  DEPS tc::graph tc::render tc::color)
target_link_libraries(tc_io PRIVATE OpenImageIO::OpenImageIO)
# exr_fast.cpp's DWA inverse DCT and exr_write.cpp's forward DCT give OpenEXR's bits only with
# a * b + c rounded twice (-march=native enables FMA).
if(NOT MSVC)
  set_source_files_properties(exr_fast.cpp exr_write.cpp PROPERTIES COMPILE_OPTIONS -ffp-contract=off)
endif()
find_package(ZLIB REQUIRED)  # exr_fast.cpp (OIIO needs it too)
target_link_libraries(tc_io PRIVATE ZLIB::ZLIB)
if(TARGET libdeflate::libdeflate_static)
  target_link_libraries(tc_io PRIVATE libdeflate::libdeflate_static)
else()
  target_link_libraries(tc_io PRIVATE libdeflate::libdeflate_shared)
endif()
