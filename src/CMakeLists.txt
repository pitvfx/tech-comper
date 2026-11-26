add_subdirectory(tc/core)
add_subdirectory(tc/image)
add_subdirectory(tc/graph)
add_subdirectory(tc/render)
add_subdirectory(tc/expr)
add_subdirectory(tc/nodes)
add_subdirectory(tc/color)

if(TC_ENABLE_IO)
  add_subdirectory(tc/io)
endif()
add_subdirectory(tc/scene)

if(TC_BUILD_TOOLS)
  add_subdirectory(tc/tools)
endif()

if(TC_BUILD_APP)
  add_subdirectory(tc/app)
endif()

if(TC_BUILD_PYTHON)
  add_subdirectory(tc/python)
endif()
