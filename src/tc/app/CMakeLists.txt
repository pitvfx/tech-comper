find_package(Qt6 REQUIRED COMPONENTS Widgets)

add_executable(tech-comper main.cpp)
set_target_properties(tech-comper PROPERTIES AUTOMOC ON)
target_link_libraries(tech-comper PRIVATE Qt6::Widgets tc::nodes tc::render)
tc_target_warnings(tech-comper)
