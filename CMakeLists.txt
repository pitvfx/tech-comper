cmake_minimum_required(VERSION 3.22)

# --- Options (declared before project() so they can select vcpkg manifest features) ---
option(TC_BUILD_TESTS "Build Catch2 tests and benchmarks" ON)
option(TC_BUILD_TOOLS "Build command-line tools (tc-sample)" ON)
option(TC_ENABLE_IO "Build the io module (OpenImageIO Read node; vcpkg feature: io)" ON)
option(TC_ENABLE_JIT "Build the LLVM ORC JIT for the expression DSL (vcpkg feature: jit)" ON)
option(TC_ENABLE_THREADS "Render tiles in parallel with oneTBB (vcpkg feature: threads)" ON)
option(TC_ENABLE_COLOR "Colour management with OpenColorIO >= 2.1 (vcpkg feature: color; or scripts/build-ocio.sh)" ON)
option(TC_BUILD_APP "Build the Qt 6 application (vcpkg feature: app)" OFF)
option(TC_BUILD_PYTHON "Build the tech_comper Python module (nanobind, fetched)" OFF)
option(TC_APP_PYTHON "Embed Python in the app (Script Editor, Run file, startup script; needs libpython)" ON)
option(TC_BUNDLE_PYTHON "Install the Python the app embeds (its library and standard library) with the app: release packages, docs/packaging.md" OFF)
option(TC_SANITIZE "Enable ASan + UBSan (GCC/Clang only)" OFF)
option(TC_VCPKG_QT "With vcpkg and TC_BUILD_APP: Qt from vcpkg (off: Qt found elsewhere, e.g. an installed Qt in CMAKE_PREFIX_PATH)" ON)
option(TC_NATIVE_ARCH "Optimise for the build machine's CPU (-march=native); binaries may not run on other CPUs" OFF)

# Use vcpkg automatically when VCPKG_ROOT is set and no toolchain was given.
if(NOT DEFINED CMAKE_TOOLCHAIN_FILE AND DEFINED ENV{VCPKG_ROOT})
  set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake" CACHE FILEPATH "")
endif()
if(TC_ENABLE_IO)
  list(APPEND VCPKG_MANIFEST_FEATURES io)
endif()
if(TC_ENABLE_JIT)
  list(APPEND VCPKG_MANIFEST_FEATURES jit)
endif()
if(TC_ENABLE_THREADS)
  list(APPEND VCPKG_MANIFEST_FEATURES threads)
endif()
if(TC_ENABLE_COLOR)
  list(APPEND VCPKG_MANIFEST_FEATURES color)
endif()
if(TC_BUILD_APP AND TC_VCPKG_QT)
  list(APPEND VCPKG_MANIFEST_FEATURES app)
endif()

project(tech-comper VERSION 0.2.0 LANGUAGES CXX)
# The release's name (crash reports, About): the version plus a pre-release label.
set(TC_VERSION_LABEL "0.2.0-beta.3")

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

if(TC_ENABLE_IO)
  # libdeflate inflates EXR zip chunks (~2x zlib) and deflates them for our EXR writer. An installed one (vcpkg, a system package with
  # its CMake config), else fetched and built static.
  find_package(libdeflate 1.15 CONFIG QUIET)
  if(NOT libdeflate_FOUND)
    enable_language(C)
    include(FetchContent)
    FetchContent_Declare(libdeflate
      GIT_REPOSITORY https://github.com/ebiggers/libdeflate.git
      GIT_TAG v1.27
      GIT_SHALLOW TRUE)
    FetchContent_GetProperties(libdeflate)
    if(NOT libdeflate_POPULATED)
      FetchContent_Populate(libdeflate)
      set(LIBDEFLATE_BUILD_SHARED_LIB OFF CACHE BOOL "" FORCE)
      set(LIBDEFLATE_BUILD_STATIC_LIB ON CACHE BOOL "" FORCE)
      set(LIBDEFLATE_COMPRESSION_SUPPORT ON CACHE BOOL "" FORCE)
      set(LIBDEFLATE_GZIP_SUPPORT OFF CACHE BOOL "" FORCE)
      set(LIBDEFLATE_BUILD_GZIP OFF CACHE BOOL "" FORCE)
      set(LIBDEFLATE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
      add_subdirectory(${libdeflate_SOURCE_DIR} ${libdeflate_BINARY_DIR} EXCLUDE_FROM_ALL)
      # Linked into the Python module (a shared library) too.
      set_target_properties(libdeflate_static PROPERTIES POSITION_INDEPENDENT_CODE ON)
    endif()
    message(STATUS "EXR inflate: libdeflate v1.27 (fetched)")
  else()
    message(STATUS "EXR inflate: libdeflate ${libdeflate_VERSION} (${libdeflate_DIR})")
  endif()
endif()

if(TC_ENABLE_COLOR)
  # OCIO >= 2.1 (2.2+ for its built-in configs). Ubuntu 22.04's apt has only 1.1:
  # scripts/build-ocio.sh builds 2.4 into build/deps/ocio, searched here. Found after OIIO, so a
  # static OCIO reuses the Imath target OIIO brought (one Imath in the process).
  list(APPEND CMAKE_PREFIX_PATH "${CMAKE_CURRENT_SOURCE_DIR}/build/deps/ocio")
  enable_language(C)  # OCIO's find modules for its static dependencies
  find_package(OpenColorIO 2.1 CONFIG)
  if(NOT OpenColorIO_FOUND)
    message(FATAL_ERROR "TC_ENABLE_COLOR needs OpenColorIO >= 2.1: run scripts/build-ocio.sh (builds 2.4 into "
                        "build/deps/ocio), or vcpkg feature 'color'. Build without colour management with -DTC_ENABLE_COLOR=OFF.")
  endif()
  message(STATUS "Colour management: OpenColorIO ${OpenColorIO_VERSION} (${OpenColorIO_DIR})")
endif()

if(TC_ENABLE_JIT)
  # LLVMConfig's dependency checks (zlib, terminfo) compile C snippets.
  enable_language(C)
  # No version in find_package: LLVM's config only accepts an exact major-version match, and any
  # LLVM >= 14 works (14 is Ubuntu 22.04's; vcpkg ships newer).
  find_package(LLVM CONFIG)
  if(NOT LLVM_FOUND OR LLVM_VERSION_MAJOR LESS 14)
    message(FATAL_ERROR "TC_ENABLE_JIT needs LLVM >= 14 (found: '${LLVM_PACKAGE_VERSION}' in '${LLVM_DIR}'; "
                        "Ubuntu: llvm-14-dev with -DLLVM_DIR=/usr/lib/llvm-14/lib/cmake/llvm; vcpkg: feature 'jit'). "
                        "Build without the JIT (expressions run interpreted) with -DTC_ENABLE_JIT=OFF.")
  endif()
  message(STATUS "Expression JIT: LLVM ${LLVM_PACKAGE_VERSION} (${LLVM_DIR})")
endif()

if(TC_ENABLE_THREADS)
  # Ubuntu: needs libtbb-dev (oneTBB >= 2021.5). Without it the evaluator renders serially:
  # -DTC_ENABLE_THREADS=OFF.
  find_package(TBB 2021.5 CONFIG)
  if(NOT TBB_FOUND)
    message(FATAL_ERROR "TC_ENABLE_THREADS needs oneTBB >= 2021.5 (Ubuntu: libtbb-dev; vcpkg: feature 'threads'). "
                        "Build a serial evaluator with -DTC_ENABLE_THREADS=OFF.")
  endif()
  message(STATUS "Tile scheduler: oneTBB ${TBB_VERSION}")
endif()

if(TC_BUILD_PYTHON)
  # The module is a shared library linking every static tc_* library: all code is PIC.
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
  if(TC_SANITIZE)
    message(FATAL_ERROR "TC_BUILD_PYTHON with TC_SANITIZE: an ASan module can't be imported into a plain Python; "
                        "build the module in release / release-native (it is on there)")
  endif()
endif()
set(_tc_embed_python OFF)
if(TC_BUILD_APP AND TC_APP_PYTHON)
  set(_tc_embed_python ON)
endif()
if(TC_BUILD_PYTHON OR _tc_embed_python)
  set(_py_components Interpreter Development.Module)
  # The stable-ABI module (one abi3 binary for CPython >= 3.12) needs this component, CMake >= 3.26.
  if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.26)
    list(APPEND _py_components Development.SABIModule)
  endif()
  if(_tc_embed_python)
    list(APPEND _py_components Development.Embed)
  endif()
  find_package(Python 3.9 COMPONENTS ${_py_components})
  if(NOT Python_FOUND)
    message(FATAL_ERROR "Python >= 3.9 with its development files is needed for TC_BUILD_PYTHON / the app's TC_APP_PYTHON "
                        "(Ubuntu: python3-dev); build without with -DTC_BUILD_PYTHON=OFF -DTC_APP_PYTHON=OFF")
  endif()
  include(FetchContent)
  FetchContent_Declare(nanobind
    GIT_REPOSITORY https://github.com/wjakob/nanobind.git
    GIT_TAG v2.12.0
    GIT_SHALLOW TRUE
    GIT_SUBMODULES ext/robin_map)
  FetchContent_MakeAvailable(nanobind)
  message(STATUS "Python module: ${Python_EXECUTABLE} (${Python_VERSION}), nanobind v2.12.0")
endif()

if(TC_BUILD_TESTS)
  enable_testing()  # before src/ so tools can register smoke tests
endif()

add_subdirectory(src)

if(TC_BUILD_TESTS)
  add_subdirectory(tests)
endif()

# Installing (not for the Python wheel, which installs its module itself): the app and tools in
# bin/ (the app as a bundle at the top on macOS), the starter macros in share/tech-comper/macros,
# where MacroLibrary::bundledFolder looks (<binary's folder>/../share/...); in the macOS bundle
# too (Contents/MacOS/../share/...). docs/packaging.md.
if(NOT SKBUILD)
  foreach(_tool tc-render tc-sample)
    if(TARGET ${_tool})
      install(TARGETS ${_tool} RUNTIME DESTINATION bin)
    endif()
  endforeach()
  if(TARGET tech-comper)
    install(TARGETS tech-comper RUNTIME DESTINATION bin BUNDLE DESTINATION .)
    if(APPLE)
      install(DIRECTORY ${PROJECT_SOURCE_DIR}/macros/ DESTINATION tech-comper.app/Contents/share/tech-comper/macros FILES_MATCHING PATTERN "*.tcx")
    endif()
  endif()
  install(DIRECTORY ${PROJECT_SOURCE_DIR}/macros/ DESTINATION share/tech-comper/macros FILES_MATCHING PATTERN "*.tcx")
  install(FILES LICENSE NOTICE DESTINATION share/doc/tech-comper)
  # Launchers on Linux: the desktop entry and its icon (the AppImage job installs the same files).
  if(NOT APPLE AND NOT WIN32)
    install(FILES ${PROJECT_SOURCE_DIR}/packaging/linux/tech-comper.desktop DESTINATION share/applications)
    install(FILES ${PROJECT_SOURCE_DIR}/packaging/linux/tech-comper.png
            DESTINATION share/icons/hicolor/256x256/apps RENAME tech-comper.png)
  endif()
  # The embedded Python (TC_BUNDLE_PYTHON): the Python found at configure (in CI a
  # python-build-standalone build) installed as a prefix of its own, its library beside the
  # app's binaries, its standard library where that Python looks for it from the home the app
  # gives it (python_console.cpp, bundledHome: found through share/tech-comper/python-bundled).
  # Linux: lib/libpython3.X.so*, lib/python3.X; macOS: the same in the bundle's Contents;
  # Windows: bin/python3*.dll, bin/Lib, bin/DLLs.
  if(TC_BUNDLE_PYTHON AND TARGET tech-comper)
    if(NOT _tc_embed_python)
      message(FATAL_ERROR "TC_BUNDLE_PYTHON needs the app's embedded Python (TC_APP_PYTHON)")
    endif()
    set(_py_exclude PATTERN "__pycache__" EXCLUDE PATTERN "test" EXCLUDE PATTERN "tests" EXCLUDE
        PATTERN "idlelib" EXCLUDE PATTERN "tkinter" EXCLUDE PATTERN "turtledemo" EXCLUDE PATTERN "_tkinter*" EXCLUDE
        PATTERN "config-*" EXCLUDE)
    if(WIN32)
      get_filename_component(_py_prefix "${Python_STDLIB}" DIRECTORY)
      file(GLOB _py_dlls "${_py_prefix}/python3*.dll")
      install(FILES ${_py_dlls} DESTINATION bin)
      install(DIRECTORY "${Python_STDLIB}/" DESTINATION bin/Lib ${_py_exclude})
      install(DIRECTORY "${_py_prefix}/DLLs/" DESTINATION bin/DLLs PATTERN "_tkinter*" EXCLUDE PATTERN "tcl*" EXCLUDE PATTERN "tk*" EXCLUDE)
      set(_py_share share)
    else()
      get_filename_component(_py_libdir "${Python_STDLIB}" DIRECTORY)
      get_filename_component(_py_stdname "${Python_STDLIB}" NAME)
      set(_py_dest .)
      if(APPLE)
        set(_py_dest tech-comper.app/Contents)
      endif()
      file(GLOB _py_libs "${_py_libdir}/libpython3*${CMAKE_SHARED_LIBRARY_SUFFIX}*")
      install(FILES ${_py_libs} DESTINATION ${_py_dest}/lib)
      install(DIRECTORY "${Python_STDLIB}/" DESTINATION ${_py_dest}/lib/${_py_stdname} ${_py_exclude})
      set(_py_share ${_py_dest}/share)
      if(APPLE)
        set_target_properties(tech-comper PROPERTIES INSTALL_RPATH "@executable_path/../Frameworks;@executable_path/../lib")
      else()
        set_target_properties(tech-comper PROPERTIES INSTALL_RPATH "$ORIGIN/../lib")
      endif()
    endif()
    file(WRITE ${PROJECT_BINARY_DIR}/python-bundled "Python ${Python_VERSION}, the app's own (TC_BUNDLE_PYTHON)\n")
    install(FILES ${PROJECT_BINARY_DIR}/python-bundled DESTINATION ${_py_share}/tech-comper)
  endif()
  # The MSVC runtime (msvcp140, vcruntime140, vcruntime140_1, ...) next to the executables: Windows
  # machines without the Visual C++ Redistributable refused to start the 0.2.0-beta.1 zip. The UCRT
  # is part of Windows 10 and later.
  if(MSVC)
    set(CMAKE_INSTALL_SYSTEM_RUNTIME_DESTINATION bin)
    set(CMAKE_INSTALL_UCRT_LIBRARIES FALSE)
    include(InstallRequiredSystemLibraries)
  endif()
endif()
