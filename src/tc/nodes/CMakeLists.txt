tc_add_module(nodes
  SOURCES constant.cpp multiply.cpp translate.cpp kernel_node.cpp expression.cpp splat.cpp
  DEPS tc::graph tc::expr)
