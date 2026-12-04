# Release-only, static libraries with the dynamic CRT for the Windows wheel.
set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_BUILD_TYPE release)
# LLVM's PDB library links the DIA SDK (DIASDK::Diaguids), which the vcpkg build doesn't provide;
# without this, the project's find_package(LLVM) fails on the exports file (CI, 2026-12-04).
set(VCPKG_CMAKE_CONFIGURE_OPTIONS -DLLVM_ENABLE_DIA_SDK=OFF)
