# The tech_comper Python module (nanobind): graphs, scripts, scene files, rendering, undo, OCIO.
# Built into <build>/python; import it with PYTHONPATH=<build>/python.
nanobind_add_module(tech_comper NB_STATIC module.cpp)
target_link_libraries(tech_comper PRIVATE tc::nodes tc::render tc::scene tc::color tc::expr)
if(TC_ENABLE_IO)
  target_link_libraries(tech_comper PRIVATE tc::io)
endif()
set_target_properties(tech_comper PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${PROJECT_BINARY_DIR}/python)

if(TC_BUILD_TESTS)
  add_test(NAME python.tech_comper
           COMMAND ${Python_EXECUTABLE} -m unittest discover -v -s ${PROJECT_SOURCE_DIR}/tests/python -p "test_*.py")
  set_tests_properties(python.tech_comper PROPERTIES ENVIRONMENT "PYTHONPATH=${PROJECT_BINARY_DIR}/python")
endif()
