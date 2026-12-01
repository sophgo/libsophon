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

# --- optional-API guard ------------------------------------------------------
# bm_tpu_kernel_task_wait_done() (bmlib) was added for mars3/cv84x6 and is not
# used on the ubuntu22.04 / a2_release_hk_v18_1027 branches. These two branches
# are prepared for the Hikvision Research Institute and must keep version
# compatibility: even if libsophon later grows the API, a customer device may
# still ship an older libbmlib without it, so presence detection is unreliable.
# Guard purely on the enclosing libsophon branch name: on these branches the
# call sites are compiled out via BMRT_NO_TPU_KERNEL_WAIT_DONE (conditional
# compilation, not commented out).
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
install(TARGETS bmrt bmrt_test bmrt_static model_runner dual_ctx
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
