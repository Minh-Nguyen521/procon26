cmake_minimum_required(VERSION 3.16)
project(hexudon_solver CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(
  -O3
  -march=native
  -flto
  -fno-exceptions
  -fno-rtti
  -funroll-loops
  -Wall
  -Wextra
)

add_executable(hexudon_solver
  src/main.cpp
  src/core/simulator_impl.cpp
)

add_executable(hexudon_rest
  src/rest_main.cpp
  src/core/simulator_impl.cpp
)

target_include_directories(hexudon_solver PRIVATE src)
target_link_libraries(hexudon_rest INTERFACE pthread)

# Tests
add_executable(test_stage1 src/tests/test_stage1.cpp src/core/simulator_impl.cpp)
target_include_directories(test_stage1 PRIVATE src)
add_executable(test_stage2 src/tests/test_stage2.cpp src/core/simulator_impl.cpp)
target_include_directories(test_stage2 PRIVATE src)
add_executable(test_edgecases src/tests/test_edgecases.cpp src/core/simulator_impl.cpp)
target_include_directories(test_edgecases PRIVATE src)

add_executable(bench_ab src/tools/bench_ab.cpp src/core/simulator_impl.cpp)
add_executable(bench5 src/tools/bench5.cpp src/core/simulator_impl.cpp)
add_executable(bench_traffic src/tools/bench_traffic.cpp src/core/simulator_impl.cpp)
add_executable(cover_bound src/tools/cover_bound.cpp src/core/simulator_impl.cpp)
add_executable(score_replay src/tools/score_replay.cpp src/core/simulator_impl.cpp)
target_include_directories(bench5 PRIVATE src)
target_include_directories(bench_ab PRIVATE src)
target_include_directories(bench_traffic PRIVATE src)
target_include_directories(cover_bound PRIVATE src)
target_include_directories(score_replay PRIVATE src)

enable_testing()
add_test(NAME stage1 COMMAND test_stage1)
add_test(NAME stage2 COMMAND test_stage2)
add_test(NAME edgecases COMMAND test_edgecases)
add_executable(test_rest_utils src/tests/test_rest_utils.cpp src/core/simulator_impl.cpp)
target_include_directories(test_rest_utils PRIVATE src)
add_test(NAME rest_utils COMMAND test_rest_utils)

# Imported techniques (imports/) — see imports/README.md
add_executable(test_official_example imports/02_official_example_test/test_official_example.cpp src/core/simulator_impl.cpp)
target_include_directories(test_official_example PRIVATE src)
add_test(NAME official_example COMMAND test_official_example)
add_executable(replay_foreign src/tools/replay_foreign.cpp src/core/simulator_impl.cpp)
target_include_directories(replay_foreign PRIVATE src)
