cmake_minimum_required(VERSION 3.22)

# --- Options (declared before project() so they can select vcpkg manifest features) ---
option(TC_BUILD_TESTS "Build Catch2 tests and benchmarks" ON)
option(TC_BUILD_TOOLS "Build command-line tools (tc-sample)" ON)
option(TC_ENABLE_IO "Build the io module (OpenImageIO Read node; vcpkg feature: io)" ON)
option(TC_BUILD_APP "Build the Qt 6 application (vcpkg feature: app)" OFF)
option(TC_SANITIZE "Enable ASan + UBSan (GCC/Clang only)" OFF)
option(TC_NATIVE_ARCH "Optimise for the build machine's CPU (-march=native); binaries may not run on other CPUs" OFF)

# Use vcpkg automatically when VCPKG_ROOT is set and no toolchain was given.
if(NOT DEFINED CMAKE_TOOLCHAIN_FILE AND DEFINED ENV{VCPKG_ROOT})
  set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake" CACHE FILEPATH "")
endif()
if(TC_ENABLE_IO)
  list(APPEND VCPKG_MANIFEST_FEATURES io)
endif()
if(TC_BUILD_APP)
  list(APPEND VCPKG_MANIFEST_FEATURES app)
endif()

project(tech-comper VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(TcCompileOptions)

if(TC_ENABLE_IO)
  # Ubuntu: needs libopenimageio-dev and libopenexr-dev. Turn off with -DTC_ENABLE_IO=OFF.
  find_package(OpenImageIO CONFIG REQUIRED)
  # Ubuntu 22.04's OIIO config lists /usr/include/opencv4 even without libopencv-dev installed.
  # Drop include dirs that don't exist so CMake doesn't reject the imported target.
  foreach(_tgt OpenImageIO::OpenImageIO OpenImageIO::OpenImageIO_Util)
    if(TARGET ${_tgt})
      get_target_property(_dirs ${_tgt} INTERFACE_INCLUDE_DIRECTORIES)
      if(_dirs)
        set(_kept "")
        foreach(_d IN LISTS _dirs)
          if(_d MATCHES "^\\$<" OR EXISTS "${_d}")
            list(APPEND _kept "${_d}")
          endif()
        endforeach()
        set_target_properties(${_tgt} PROPERTIES INTERFACE_INCLUDE_DIRECTORIES "${_kept}")
      endif()
    endif()
  endforeach()
endif()

if(TC_BUILD_TESTS)
  enable_testing()  # before src/ so tools can register smoke tests
endif()

add_subdirectory(src)

if(TC_BUILD_TESTS)
  add_subdirectory(tests)
endif()
