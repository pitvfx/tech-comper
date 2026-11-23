tc_add_module(nodes
  SOURCES constant.cpp multiply.cpp translate.cpp expression.cpp
  DEPS tc::graph tc::expr)
