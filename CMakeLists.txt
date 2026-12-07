cmake_minimum_required(VERSION 3.16)
project(hexudon_solver CXX)

# ============================================================
# Windows notes (2026-12-07):
#   - Core simulator/solver (hexudon_solver, bench5, tests) build
#     natively with MSVC or MinGW with ZERO source changes.
#   - hexudon_rest additionally shells out to `curl` for HTTPS
#     (curl.exe ships with Windows 10 1803+) — no curl LIBRARY is
#     linked; the client binary is invoked via popen/system. On
#     MinGW popen maps to _popen automatically.
#   - -march=native is GCC/Clang-only; MSVC uses /O2 (+/arch:AVX2
#     when the BUILD machine supports it). -fno-exceptions/-fno-rtti
#     removed on WIN32 (source uses exceptions on REST paths).
#   - pthread: MSVC ships it via STL (std::thread); MinGW winpthreads.
# ============================================================

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

if(WIN32)
  if(MSVC)
    add_compile_options(/O2 /W3 /EHsc /permissive-)
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag("/arch:AVX2" HAVE_AVX2)
    if(HAVE_AVX2)
      add_compile_options(/arch:AVX2)
    endif()
  else()
    add_compile_options(-O3 -march=native -funroll-loops -Wall -Wextra)
  endif()
else()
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
endif()

add_executable(hexudon_solver
  src/main.cpp
  src/core/simulator_impl.cpp
)
target_include_directories(hexudon_solver PRIVATE src)

add_executable(hexudon_rest
  src/rest_main.cpp
  src/core/simulator_impl.cpp
)
target_include_directories(hexudon_rest PRIVATE src)
if(WIN32)
  # winsock for any socket paths + linker brings in std::thread runtime
  target_link_libraries(hexudon_rest ws2_32)
else()
  target_link_libraries(hexudon_rest INTERFACE pthread)
endif()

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
add_executable(qoi_verify src/tools/qoi_verify.cpp)
target_include_directories(qoi_verify PRIVATE src)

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
