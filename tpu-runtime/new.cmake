cmake_minimum_required(VERSION 3.6)
cmake_policy(SET CMP0048 NEW)
cmake_policy(SET CMP0046 NEW)

set(CMAKE_INSTALL_PREFIX ${CMAKE_BINARY_DIR}/install CACHE PATH "Install prefix")
set(common_dir ${CMAKE_CURRENT_SOURCE_DIR}/../tpu-common)
if (NOT EXISTS ${common_dir})
    message(FATAL_ERROR "${common_dir} does not exist")
endif()
list(APPEND CMAKE_MODULE_PATH ${common_dir}/cmake)

project(bmrt LANGUAGES CXX)

find_package(bmlib REQUIRED)
find_package(bmodel REQUIRED)
find_package(Threads REQUIRED)

# --- branch detection: explicit first, git branch-name fallback --------------
# 1) Preferred: the enclosing libsophon CMakeLists declares its branch in
#    LIBSOPHON_BRANCH_NAME (a branch-specific literal -> detached HEAD / CI is
#    fine, the value comes from the checked-out file, not from git).
# 2) Fallback (standalone ONLY_TEST=1 build that bypasses the libsophon root):
#    read the current git branch name. A commit-based reverse lookup is NOT
#    used on purpose — the same commit id can exist on several branches, so it
#    is ambiguous/unreliable.
#
# Policy on the Hikvision branches: the customer device may ship an older
# libbmlib, so compile out bm_tpu_kernel_task_wait_done() even if this build's
# libsophon has it. a2_release_hk_v18_1027 additionally uses LOAD_BMODEL (bit7)
# instead of PRE_ALLOC (bit5) for neuron allocation.
set(BMRT_LIBSOPHON_BRANCH "")
set(BMRT_BRANCH_SOURCE "none")
if(DEFINED LIBSOPHON_BRANCH_NAME AND NOT "${LIBSOPHON_BRANCH_NAME}" STREQUAL "")
    set(BMRT_LIBSOPHON_BRANCH "${LIBSOPHON_BRANCH_NAME}")
    set(BMRT_BRANCH_SOURCE "libsophon CMakeLists")
endif()

if("${BMRT_LIBSOPHON_BRANCH}" STREQUAL "")
    # git fallback: current branch name only.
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

set(CMAKE_CXX_STANDARD 17)
file(GLOB srcs CONFIGURE_DEPENDS
          src/*.cpp
          src/*.c
          src/backend/*.cpp
          src/cpp/*.cpp
          src/bmfunc/*.cpp)

add_library(bmrt SHARED ${srcs})
add_library(bmrt_static STATIC ${srcs})
target_compile_options(bmrt_static PRIVATE -fPIC)
# Security hardening flags for Linux (skipped in Debug builds to keep symbols for debugging)
if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug" AND NOT WIN32)
	target_compile_options(bmrt PRIVATE -fstack-protector-strong)
	set_target_properties(bmrt PROPERTIES LINK_FLAGS "-Wl,-z,relro,-z,now -s -Wl,-z,noexecstack")
endif()

if(LITE_BUILD)
    target_compile_options(bmrt PRIVATE -Os -fno-omit-frame-pointer -ffunction-sections -fdata-sections -fno-exceptions -fmerge-all-constants -fexceptions)
    target_compile_options(bmrt_static PRIVATE -Os -fno-omit-frame-pointer -ffunction-sections -fdata-sections -fno-exceptions -fmerge-all-constants -fexceptions)
    add_definitions(-DLITE_BUILD)
    set(KERNEL_HEADER_FILE "${CMAKE_CURRENT_SOURCE_DIR}/../tpu-kernel/include/$ENV{SDK_VER}/kernel_module.h")
else()
    include(gen_kernel_header.cmake)
endif()

add_custom_target(kernel_header DEPENDS ${KERNEL_HEADER_FILE})
add_dependencies(bmrt kernel_header)
add_dependencies(bmrt_static kernel_header)

if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
if(CMAKE_STRIP)
    add_custom_command(TARGET bmrt
        POST_BUILD
        COMMAND ${CMAKE_STRIP} --strip-unneeded $<TARGET_FILE:bmrt>
        COMMENT "Stripping symbols for target architecture"
        VERBATIM
    )
    message(STATUS "Using cross-compile strip tool: ${CMAKE_STRIP}")
else()
    message(WARNING "Cross-compile strip tool not found, skipping symbol stripping")
endif()
endif()

if("${PLATFORM}" STREQUAL "soc")
    add_definitions(-DSOC_MODE=1)
endif()

target_link_libraries(bmrt PUBLIC
    bmodel::bmodel bmlib::bmlib
    ${CMAKE_DL_LIBS}
    Threads::Threads -lrt)

target_include_directories(bmrt PUBLIC
    ${common_dir}/base/
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/include/bmfunc
    ${CMAKE_BINARY_DIR})

if(LITE_BUILD)
    target_link_libraries(bmrt_static PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/../build/lib/libbmlib.a
        ${CMAKE_CURRENT_SOURCE_DIR}/../build/tpu-bmodel/libbmodel.a
        ${CMAKE_DL_LIBS}
        Threads::Threads
        rt
    )
else()
    target_link_libraries(bmrt_static PUBLIC
        bmodel::bmodel bmlib::bmlib
        ${CMAKE_DL_LIBS}
        Threads::Threads -lrt)
endif()

target_include_directories(bmrt_static PUBLIC
    ${common_dir}/base/
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_BINARY_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../bmlib/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../tpu-bmodel/include
)

if(LITE_BUILD)
    target_include_directories(bmrt PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/../tpu-kernel/include/$ENV{SDK_VER}
    )
    target_include_directories(bmrt_static PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/../tpu-kernel/include/$ENV{SDK_VER}
    )
endif()

#include(git-utils)
#get_version_from_tag(version soversion revision)
#set_target_properties(bmrt PROPERTIES SOVERSION ${soversion})
#set_target_properties(bmrt_static PROPERTIES SOVERSION ${soversion})

# fix the soversion to be compatible with old application
set_target_properties(bmrt PROPERTIES SOVERSION "1.0")
set_target_properties(bmrt_static PROPERTIES SOVERSION "1.0")
set(app_srcs
    app/bmrt_test.cpp
    app/bmrt_test_case.cpp
    )
add_executable(bmrt_test ${app_srcs})
target_link_libraries(bmrt_test  bmrt_static -lrt)
target_compile_definitions(bmrt_test PRIVATE
    VER="${revision}")

# two independent contexts (two bm_handle_t) on the same device, run concurrently
add_executable(dual_ctx app/dual_ctx.cpp)
target_link_libraries(dual_ctx bmrt -lrt)

# BM1688 双 context 动态 shape 回填问题（MLIR-982）复现 demo，
# 用法见源文件头注释：repro_lm_first <lm.bmodel> <vm.bmodel> <inputs_312> <inputs_1008>
add_executable(repro_lm_first app/repro_lm_first.cpp)
target_link_libraries(repro_lm_first bmrt -lrt)

set(runner_srcs
    app/model_runner/cnpy.cpp
    app/model_runner/model_runner.cpp)
add_executable(model_runner ${runner_srcs})

if("${ARCH}" STREQUAL "arm64" OR "${ARCH}" STREQUAL "arm")
    find_library(ZLIB_LIBRARY NAMES z PATHS ${LIB_DIR}/lib/)
    target_include_directories(model_runner PRIVATE ${LIB_DIR}/include/)
    message(STATUS "SDK_VER: $ENV{SDK_VER}")
    if("$ENV{SDK_VER}" STREQUAL "musl_arm")
        target_link_libraries(model_runner bmrt bmrt_static  ${LIB_DIR}/lib/libzmusl_arm.so -lrt)
    else()
        target_link_libraries(model_runner  bmrt_static  ${LIB_DIR}/lib/libz.so -lrt)
    endif()
elseif("${ARCH}" STREQUAL "loongarch64")
    find_library(ZLIB_LIBRARY NAMES z PATHS ${LIB_DIR}/lib/)
    target_include_directories(model_runner PRIVATE ${LIB_DIR}/include/)
    target_link_libraries(model_runner bmrt bmrt_static ${LIB_DIR}/lib/libz.so -lrt)
else()
    target_link_libraries(model_runner bmrt bmrt_static z -lrt)
endif()

target_compile_definitions(model_runner PRIVATE
    VER="${revision}")
set_target_properties(bmrt_static PROPERTIES OUTPUT_NAME bmrt)
install(TARGETS bmrt bmrt_test bmrt_static model_runner dual_ctx repro_lm_first
    LIBRARY DESTINATION lib
    COMPONENT libsophon
    RUNTIME DESTINATION bin
    COMPONENT libsophon)
install(
    DIRECTORY
    ${CMAKE_CURRENT_SOURCE_DIR}/include/
    ${common_dir}/base/
    DESTINATION "include"
    COMPONENT libsophon-dev
    FILES_MATCHING
    PATTERN "*.hpp"
    PATTERN "*.h")

set(BUILD_DOCS ON CACHE BOOL "Build documents")
if (BUILD_DOCS)
    add_subdirectory(docs)
endif()
