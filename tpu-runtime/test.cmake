cmake_minimum_required(VERSION 3.6)

project(bmrt LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)

message(STATUS "third party: " $ENV{THIRDPARTY_DIR})
find_package(Threads REQUIRED)
link_directories($ENV{THIRDPARTY_DIR}/lib)

# --- optional-API guard (kept in sync with new.cmake) ------------------------
# See new.cmake for rationale. Guard purely on the enclosing libsophon branch
# name: on the Hikvision branches (ubuntu22.04 / a2_release_hk_v18_1027) the
# bm_tpu_kernel_task_wait_done() call sites are compiled out via
# BMRT_NO_TPU_KERNEL_WAIT_DONE (conditional compilation).
execute_process(
    COMMAND git -C ${CMAKE_CURRENT_SOURCE_DIR}/.. rev-parse --abbrev-ref HEAD
    OUTPUT_VARIABLE LIBSOPHON_BRANCH
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
    RESULT_VARIABLE LIBSOPHON_BRANCH_RC)

message(STATUS "libsophon branch: ${LIBSOPHON_BRANCH}")

if(LIBSOPHON_BRANCH_RC EQUAL 0 AND
   (LIBSOPHON_BRANCH STREQUAL "ubuntu22.04" OR
    LIBSOPHON_BRANCH STREQUAL "a2_release_hk_v18_1027"))
    add_definitions(-DBMRT_NO_TPU_KERNEL_WAIT_DONE=1)
    message(STATUS "bm_tpu_kernel_task_wait_done: disabled (Hikvision branch: ${LIBSOPHON_BRANCH}, version compatibility)")
else()
    message(STATUS "bm_tpu_kernel_task_wait_done: enabled")
endif()

# a2_release_hk_v18_1027 branch (Hikvision Research Institute BM1688) switches
# the load_bmodel neuron-alloc decision from bit5 (PRE_ALLOC) to bit7
# (LOAD_BMODEL). Guarded by BMRT_A2_RELEASE_HK_v18_1027_BRANCH so every other
# branch keeps the original bit5-driven behavior.
if(LIBSOPHON_BRANCH_RC EQUAL 0 AND LIBSOPHON_BRANCH STREQUAL "a2_release_hk_v18_1027")
    add_definitions(-DBMRT_A2_RELEASE_HK_v18_1027_BRANCH=1)
    message(STATUS "neuron-alloc: a2_release_hk_v18_1027 branch mode (bit7 LOAD_BMODEL)")
endif()

include(gen_kernel_header.cmake)
add_custom_target(kernel_header DEPENDS ${KERNEL_HEADER_FILE})

file(GLOB_RECURSE srcs src/*.cpp src/*.c)
add_library(bmrt SHARED ${srcs})
target_link_libraries(bmrt PUBLIC bmodel bmlib ${CMAKE_DL_LIBS} Threads::Threads)
# Security hardening flags for Linux (skipped in Debug builds to keep symbols for debugging)
if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug" AND NOT WIN32)
	target_compile_options(bmrt PRIVATE -fstack-protector-strong)
	set_target_properties(bmrt PROPERTIES LINK_FLAGS "-Wl,-z,relro,-z,now -s -Wl,-z,noexecstack")
endif()
target_include_directories(bmrt PUBLIC
    $ENV{THIRDPARTY_DIR}
    $ENV{THIRDPARTY_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_BINARY_DIR}
    )
add_dependencies(bmrt kernel_header)
if(SOC_MODE)
    add_definitions(-DSOC_MODE)
endif()

set(app_srcs
    app/bmrt_test.cpp
    app/bmrt_test_case.cpp)
add_executable(bmrt_test ${app_srcs})
target_link_libraries(bmrt_test bmrt)
target_compile_definitions(bmrt_test PRIVATE VER="test")
target_compile_definitions(bmrt_test PUBLIC -DUSING_CMODEL=1)

# dual_ctx：两个独立的 bmruntime::Context（同一设备上的两个 bm_handle_t）并发跑
# 同一个 bmodel，用于检查 runtime 的 per-context 隔离性。
# host 和 SoC 上都会随 bmrt_test 一起构建。
add_executable(dual_ctx app/dual_ctx.cpp)
target_link_libraries(dual_ctx bmrt)

# multi_ctx：一个 bmruntime::Context（一个 Bmruntime 实例）里创建 N 个同一 net 的
# Network 对象，由 N 个 host 线程并发 launch —— 即 cv84x6 每线程 neuron 租约
# 所面向的“一线程一次推理”用法。
add_executable(multi_ctx app/multi_ctx.cpp)
target_link_libraries(multi_ctx bmrt)

# bmrt_bench：统一的多芯片吞吐/并行度压测工具（slot=core_list/core_mask 资源分区，
# 线程映射到 slot；默认 perf 模式只 launch+sync，--check N 才回读比对）。
# 与 multi_ctx 一样随 bmrt_test 在 host 和 SoC 交叉构建中产出。
add_executable(bmrt_bench app/bmrt_bench.cpp)
target_link_libraries(bmrt_bench bmrt)
