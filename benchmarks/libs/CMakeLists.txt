# Code shared by the sidecar and the agent. Built only through a host project
# (add_subdirectory), which provides glog, GTest and LIBURING_LIBRARIES.

add_library(metrics STATIC metrics.cc)
target_include_directories(metrics PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(metrics PRIVATE glog::glog) # metrics.h itself is std-only

add_library(spsc_ring INTERFACE)
target_include_directories(spsc_ring INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(spsc_ring INTERFACE ${LIBURING_LIBRARIES})

add_executable(metrics_test tests/metrics_test.cc)
target_link_libraries(metrics_test GTest::gtest_main metrics)
gtest_discover_tests(metrics_test)

# microbenchmark, run by hand: taskset -c 2 sidecar/build/libs/metrics_bench
add_executable(metrics_bench tests/metrics_bench.cc)
target_link_libraries(metrics_bench metrics)

# cross-process futex-ring signalling delay, run by hand:
#   sidecar/build/libs/futex_ring_bench [prod_cpu cons_cpu]
add_executable(futex_ring_bench tests/futex_ring_bench.cc)
target_link_libraries(futex_ring_bench glog::glog spsc_ring)

# SPSC ring + futex doorbell, plain and under TSAN (needs kernel 6.7+)
add_executable(spsc_ring_test tests/spsc_ring_test.cc)
target_link_libraries(spsc_ring_test GTest::gtest_main spsc_ring pthread)
gtest_discover_tests(spsc_ring_test PROPERTIES TIMEOUT 120)

add_executable(spsc_ring_tsan_test tests/spsc_ring_test.cc)
target_compile_options(spsc_ring_tsan_test PRIVATE -fsanitize=thread)
target_link_options(spsc_ring_tsan_test PRIVATE -fsanitize=thread)
target_link_libraries(spsc_ring_tsan_test GTest::gtest_main spsc_ring pthread)
gtest_discover_tests(spsc_ring_tsan_test TEST_PREFIX tsan. PROPERTIES TIMEOUT 300)
