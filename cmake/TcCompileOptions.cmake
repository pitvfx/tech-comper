# Shared compile settings for all tech-comper targets.

if(TC_SANITIZE AND NOT MSVC)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

# Opt-in: tune for the build machine's CPU. Off by default because the binaries then need that CPU
# (or a newer one). Meant for local benchmarking; distributed builds keep the portable baseline.
if(TC_NATIVE_ARCH)
  if(MSVC)
    message(WARNING "TC_NATIVE_ARCH: MSVC has no -march=native equivalent; ignored. "
                    "Set e.g. /arch:AVX2 in CMAKE_CXX_FLAGS instead.")
  else()
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag(-march=native TC_HAS_MARCH_NATIVE)
    if(TC_HAS_MARCH_NATIVE)
      add_compile_options(-march=native)
    else()
      check_cxx_compiler_flag(-mcpu=native TC_HAS_MCPU_NATIVE)  # some AArch64 Clangs
      if(TC_HAS_MCPU_NATIVE)
        add_compile_options(-mcpu=native)
      else()
        message(WARNING "TC_NATIVE_ARCH: compiler accepts neither -march=native nor -mcpu=native; ignored.")
      endif()
    endif()
  endif()
endif()

# Apply project warning flags to a target.
function(tc_target_warnings target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
  endif()
endfunction()

# tc_add_module(<name> SOURCES ... DEPS ...)
# Creates library tc_<name> with include root src/ (headers included as "tc/<name>/x.h").
function(tc_add_module name)
  cmake_parse_arguments(ARG "" "" "SOURCES;DEPS" ${ARGN})
  set(target tc_${name})
  if(ARG_SOURCES)
    add_library(${target} STATIC ${ARG_SOURCES})
    target_include_directories(${target} PUBLIC ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(${target} PUBLIC ${ARG_DEPS})
    tc_target_warnings(${target})
  else()
    add_library(${target} INTERFACE)
    target_include_directories(${target} INTERFACE ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(${target} INTERFACE ${ARG_DEPS})
  endif()
  add_library(tc::${name} ALIAS ${target})
endfunction()
