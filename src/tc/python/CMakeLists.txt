# The tech_comper Python module (nanobind): graphs, scripts, scene files, rendering, undo, OCIO.
# Built into <build>/python; import it with PYTHONPATH=<build>/python.
# STABLE_ABI: one binary per platform for every Python from 3.9 (the wheel's abi3 tag).
nanobind_add_module(tech_comper STABLE_ABI NB_STATIC module.cpp)
target_link_libraries(tech_comper PRIVATE tc::nodes tc::render tc::scene tc::color tc::expr)
if(TC_ENABLE_IO)
  target_link_libraries(tech_comper PRIVATE tc::io)
endif()
# The generator expression keeps Visual Studio from adding a per-configuration folder (python/Release),
# where the stub step below and PYTHONPATH wouldn't find the module.
set_target_properties(tech_comper PROPERTIES LIBRARY_OUTPUT_DIRECTORY $<1:${PROJECT_BINARY_DIR}/python>)

if(TC_BUILD_TESTS)
  add_test(NAME python.tech_comper
           COMMAND ${Python_EXECUTABLE} -m unittest discover -v -s ${PROJECT_SOURCE_DIR}/tests/python -p "test_*.py")
  set_tests_properties(python.tech_comper PROPERTIES ENVIRONMENT "PYTHONPATH=${PROJECT_BINARY_DIR}/python;TC_MACRO_PATH=${PROJECT_BINARY_DIR}/test-macros")
endif()

# Install the module at the top of a wheel (scikit-build-core, see pyproject.toml). The stubs are
# installed with it once built (below).
install(TARGETS tech_comper LIBRARY DESTINATION . RUNTIME DESTINATION .)
install(DIRECTORY ${PROJECT_BINARY_DIR}/python/tech_comper DESTINATION . FILES_MATCHING PATTERN "*.pyi")

# Type stubs for editors: tech_comper/ (__init__.pyi, color.pyi, path.pyi, app.pyi) next to the module,
# generated from the built module (recursive: one stub per submodule). The marker file records the run.
nanobind_add_stub(tech_comper_stub
  MODULE tech_comper
  RECURSIVE
  PYTHON_PATH ${PROJECT_BINARY_DIR}/python
  OUTPUT_PATH ${PROJECT_BINARY_DIR}/python
  MARKER_FILE ${PROJECT_BINARY_DIR}/python/tech_comper.stubs.stamp
  DEPENDS tech_comper)
# The starter macros, beside the module's stubs (MacroLibrary::bundledFolder finds them there).
install(DIRECTORY ${PROJECT_SOURCE_DIR}/macros/ DESTINATION tech_comper/macros FILES_MATCHING PATTERN "*.tcx")
