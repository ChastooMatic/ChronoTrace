# ChronoTrace unit tests (Catch2 v3, fetched by the top-level CMakeLists.txt).
#
#   cmake -S . -B build -DCHRONOTRACE_BUILD_TESTS=ON
#   cmake --build build --config Release
#   ctest --test-dir build -C Release --output-on-failure

include(Catch)  # catch_discover_tests(); CMAKE_MODULE_PATH is extended by the parent

find_package(Threads REQUIRED)

# One executable per area so a failing suite is obvious in the ctest output and
# the suites build in parallel.
function(chronotrace_add_test target)
  add_executable(${target} ${ARGN})
  target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  target_link_libraries(${target} PRIVATE chronotrace::core Catch2::Catch2WithMain Threads::Threads)
  set_target_properties(${target} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
  catch_discover_tests(${target} DISCOVERY_MODE PRE_TEST PROPERTIES TIMEOUT 120)
endfunction()

chronotrace_add_test(test_spsc_ring test_spsc_ring.cpp)
chronotrace_add_test(test_protocol  test_protocol.cpp)
chronotrace_add_test(test_anomaly   test_anomaly.cpp)

# trace_file.cpp is part of the application library, which only exists when the
# platform providers and all application sources are present.
if(TARGET chronotrace_app)
  chronotrace_add_test(test_trace_file test_trace_file.cpp)
  target_link_libraries(test_trace_file PRIVATE chronotrace_app)
else()
  message(STATUS "ChronoTrace tests: chronotrace_app not built - skipping test_trace_file")
endif()
