# RLP-core: credit decisions with no dependency beyond the standard library
# (and libs/metrics.h when metrics are on). Built through a host project
# (add_subdirectory after ../libs), which provides GTest and the `metrics`
# target and sets SIDECAR_ENABLE_METRICS.

set(RLP_CORE_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/rlp_core.cc)

add_library(rlp_core STATIC ${RLP_CORE_SOURCES})
target_include_directories(rlp_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
if(SIDECAR_ENABLE_METRICS)
  # PUBLIC: SIDECAR_METRICS changes the layout of the core's classes, so every
  # includer must agree on it.
  target_compile_definitions(rlp_core PUBLIC SIDECAR_METRICS)
  target_link_libraries(rlp_core PUBLIC metrics) # estimators.h includes metrics.h
endif()

# The test always builds the core with metrics, to check metric timestamps.
add_executable(rlp_core_test tests/rlp_core_test.cc ${RLP_CORE_SOURCES})
target_include_directories(rlp_core_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_definitions(rlp_core_test PRIVATE SIDECAR_METRICS)
target_link_libraries(rlp_core_test GTest::gtest_main metrics)
gtest_discover_tests(rlp_core_test)
