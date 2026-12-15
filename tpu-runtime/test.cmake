cmake_minimum_required(VERSION 3.6)

project(bmrt LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)

message(STATUS "third party: " $ENV{THIRDPARTY_DIR})
find_package(Threads REQUIRED)
link_directories($ENV{THIRDPARTY_DIR}/lib)

# --- branch detection: explicit first, git branch-name fallback (kept in sync
# with new.cmake) -------------------------------------------------------------
# 1) Preferred: LIBSOPHON_BRANCH_NAME from the enclosing libsophon CMakeLists.
# 2) Fallback: this standalone ONLY_TEST=1 build (rebuild_tpu_runtime_soc) does
#    not go through the libsophon root, so read the current git branch name.
#    A commit-based reverse lookup is NOT used on purpose — the same commit id
#    can exist on several branches, so it is ambiguous/unreliable.
set(BMRT_LIBSOPHON_BRANCH "")
set(BMRT_BRANCH_SOURCE "none")
if(DEFINED LIBSOPHON_BRANCH_NAME AND NOT "${LIBSOPHON_BRANCH_NAME}" STREQUAL "")
    set(BMRT_LIBSOPHON_BRANCH "${LIBSOPHON_BRANCH_NAME}")
    set(BMRT_BRANCH_SOURCE "libsophon CMakeLists")
endif()

if("${BMRT_LIBSOPHON_BRANCH}" STREQUAL "")
    execute_process(
        COMMAND git -C ${CMAKE_CURRENT_SOURCE_DIR}/.. rev-parse --abbrev-ref HEAD
        OUTPUT_VARIABLE _bmrt_branch
        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(_bmrt_branch STREQUAL "ubuntu22.04" OR _bmrt_branch STREQUAL "a2_release_hk_v18_1027")
        set(BMRT_LIBSOPHON_BRANCH "${_bmrt_branch}")
    endif()
    set(BMRT_BRANCH_SOURCE "git (branch=${_bmrt_branch})")
endif()

message(STATUS "tpu-runtime: BMRT_LIBSOPHON_BRANCH=${BMRT_LIBSOPHON_BRANCH} (source: ${BMRT_BRANCH_SOURCE})")

if(BMRT_LIBSOPHON_BRANCH STREQUAL "ubuntu22.04" OR BMRT_LIBSOPHON_BRANCH STREQUAL "a2_release_hk_v18_1027")
    add_definitions(-DBMRT_NO_TPU_KERNEL_WAIT_DONE=1)
    message(STATUS "bm_tpu_kernel_task_wait_done: disabled (Hikvision branch: ${BMRT_LIBSOPHON_BRANCH})")
else()
    message(STATUS "bm_tpu_kernel_task_wait_done: enabled (branch: ${BMRT_LIBSOPHON_BRANCH})")
endif()

if(BMRT_LIBSOPHON_BRANCH STREQUAL "a2_release_hk_v18_1027")
    add_definitions(-DBMRT_A2_RELEASE_HK_v18_1027_BRANCH=1)
    message(STATUS "neuron-alloc: a2_release_hk_v18_1027 mode (bit7 LOAD_BMODEL)")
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

# repro_lm_first：BM1688 双 context 动态 shape 回填问题（MLIR-982）复现 demo，
# 用法见源文件头注释：repro_lm_first <lm.bmodel> <vm.bmodel> <inputs_312> <inputs_1008>
# 与 new.cmake 里的同名目标保持一致，rebuild_tpu_runtime / rebuild_tpu_runtime_soc
# 走 ONLY_TEST=1 时也会随其它工具一起编出。
add_executable(repro_lm_first app/repro_lm_first.cpp)
target_link_libraries(repro_lm_first bmrt)
