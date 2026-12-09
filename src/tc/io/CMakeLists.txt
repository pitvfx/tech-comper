# File I/O through OpenImageIO (found in the root CMakeLists). OIIO is a private dependency:
# no OIIO types in tc/io headers.

tc_add_module(io
  SOURCES chan.cpp channel_names.cpp exr_fast.cpp read.cpp write.cpp
  DEPS tc::graph tc::render tc::color)
target_link_libraries(tc_io PRIVATE OpenImageIO::OpenImageIO)
find_package(ZLIB REQUIRED)  # exr_fast.cpp (OIIO needs it too)
target_link_libraries(tc_io PRIVATE ZLIB::ZLIB)
if(TARGET libdeflate::libdeflate_static)
  target_link_libraries(tc_io PRIVATE libdeflate::libdeflate_static)
else()
  target_link_libraries(tc_io PRIVATE libdeflate::libdeflate_shared)
endif()
