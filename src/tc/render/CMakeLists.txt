tc_add_module(render
  SOURCES tile_cache.cpp parallel.cpp evaluator.cpp
  DEPS tc::graph)

if(TC_ENABLE_THREADS)
  # oneTBB is private to tc_render: no TBB types in tc/render headers (parallel.h wraps it).
  target_link_libraries(tc_render PRIVATE TBB::tbb)
  target_compile_definitions(tc_render PUBLIC TC_HAS_THREADS=1)
endif()
