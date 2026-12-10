cmake_minimum_required(VERSION 3.20)
project(outbound_gateway CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(-Wall -Wextra -Wpedantic)
set(CMAKE_CXX_FLAGS_RELEASE "-O3 -march=native -DNDEBUG")

add_library(og INTERFACE)
target_include_directories(og INTERFACE include)

add_executable(mock_venue src/mock_venue.cpp)
target_link_libraries(mock_venue og)

add_executable(demo src/demo.cpp)
target_link_libraries(demo og)

add_executable(bench_e2e bench/bench_e2e.cpp)
target_link_libraries(bench_e2e og)

add_executable(bench_micro bench/bench_micro.cpp)
target_link_libraries(bench_micro og)

# QuickFIX is optional: it is the baseline in bench_micro and a second
# opinion on our encoder output in the tests. Its distro headers need C++14,
# so it lives behind a small shim library.
find_library(QUICKFIX_LIB quickfix)
find_path(QUICKFIX_INC quickfix/Message.h)

enable_testing()
add_executable(tests tests/test_main.cpp)
target_link_libraries(tests og)
add_test(NAME unit COMMAND tests)

if(QUICKFIX_LIB AND QUICKFIX_INC)
  message(STATUS "QuickFIX found: ${QUICKFIX_LIB}")
  add_library(quickfix_shim STATIC bench/quickfix_shim.cpp)
  set_target_properties(quickfix_shim PROPERTIES CXX_STANDARD 14)
  target_compile_options(quickfix_shim PRIVATE -w)
  target_link_libraries(quickfix_shim ${QUICKFIX_LIB})
  foreach(t bench_micro tests)
    target_compile_definitions(${t} PRIVATE OG_HAVE_QUICKFIX=1)
    target_include_directories(${t} PRIVATE bench)
    target_link_libraries(${t} quickfix_shim)
  endforeach()
endif()
