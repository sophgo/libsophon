# Demo applications for tpu-runtime (bm1686 / tpulv6 port of the MARS3 demo).
#
# Pulled in via add_subdirectory(demo/src) from tpu-runtime/test.cmake, which
# sets DEMO_MODE:
#   - cmodel: ONLY_TEST=1 (x86 host)        -> x86 build, links shared bmrt
#   - soc:    ONLY_TEST=1 -DSOC_MODE=ON     -> aarch64 cross build of the same
#             with the aarch64 host toolchain   targets, links shared bmrt
#
# Add a new demo: drop demo_xxx.cpp next to this file and register it below
#   add_tpu_runtime_demo(demo_xxx)
#
# bm1688 (tpulv6) instruction-cache modes b/c require tpudnn. The SDK copy under
# <SDK>/tpudnn is assembled from the TPU1686 tree (CacheEngineNum +
# sg_api_batch_kernel_entry + libtpulv6_cache). It is a hard dependency here.

# TPU-KERNEL SDK (kernel module headers + samples). The stable SDK directory is
# demo/SDKs/tpu-kernel-tpulv6_v3.1.7; TPU_KERNEL_SDK overrides it.
# Source file is selected by build_demo_mixed.sh through DEMO_SOURCE_FILE.
if(DEFINED ENV{DEMO_SOURCE_FILE})
    set(DEMO_SOURCE_FILE $ENV{DEMO_SOURCE_FILE})
else()
    set(DEMO_SOURCE_FILE demo_mixed_inference_bm1688.cpp)
endif()
set(TPU_KERNEL_SDK_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../SDKs/tpu-kernel-tpulv6_v3.1.7-6ce8482e)
if(DEFINED ENV{TPU_KERNEL_SDK})
    set(TPU_KERNEL_SDK_ROOT $ENV{TPU_KERNEL_SDK})
endif()

# tpudnn (bm1688 instruction-cache path, binary modes b/c).
set(TPUDNN_SDK_ROOT ${TPU_KERNEL_SDK_ROOT}/tpudnn)
if(DEFINED ENV{TPUDNN_SDK_ROOT})
    set(TPUDNN_SDK_ROOT $ENV{TPUDNN_SDK_ROOT})
endif()
# per-mode library: lib/ holds the x86 cmodel build, lib_soc/ the aarch64 one
if("${DEMO_MODE}" STREQUAL "soc")
    set(TPUDNN_LIB ${TPUDNN_SDK_ROOT}/lib_soc/libtpudnn.so)
else()
    set(TPUDNN_LIB ${TPUDNN_SDK_ROOT}/lib/libtpudnn.so)
endif()
if(NOT EXISTS ${TPUDNN_SDK_ROOT}/include/tpuDNNInterface.h
   OR NOT EXISTS ${TPUDNN_LIB})
    message(FATAL_ERROR
        "bm1688 demo requires tpudnn: ${TPUDNN_SDK_ROOT}/include/tpuDNNInterface.h "
        "and ${TPUDNN_LIB} (binary modes b/c)")
endif()
message(STATUS "demo tpudnn: ${TPUDNN_LIB} (binary modes b/c enabled)")

# Embedded kernel module data (const unsigned int kernel_module_data[]):
#   - soc:    hexdump of the samples-built libtpulv6_kernel_module.so
#             (built by demo/scripts/build_demo_mixed.sh before this cmake run)
#   - cmodel: {0} placeholder; cmodel resolves tpu-kernel functions through
#             TPUKERNEL_FIRMWARE_PATH (samples-built libcmodel.so), the samples
#             host programs use the same placeholder scheme
set(KERNEL_MODULE_DATA_H ${CMAKE_CURRENT_BINARY_DIR}/kernel_module_data.h)
if("${DEMO_MODE}" STREQUAL "soc")
    set(SAMPLES_KERNEL_MODULE "" CACHE PATH
        "samples-built libtpulv6_kernel_module.so to embed")
    if(NOT SAMPLES_KERNEL_MODULE)
        message(FATAL_ERROR
            "set -DSAMPLES_KERNEL_MODULE=<samples-build>/libtpulv6_kernel_module.so "
            "(built by demo/scripts/build_demo_mixed.sh soc)")
    endif()
    add_custom_command(
        OUTPUT ${KERNEL_MODULE_DATA_H}
        COMMAND echo "const unsigned int kernel_module_data[] = {" > ${KERNEL_MODULE_DATA_H}
        COMMAND hexdump -v -e '1/4 \"0x%08x,\\n\"' ${SAMPLES_KERNEL_MODULE} >> ${KERNEL_MODULE_DATA_H}
        COMMAND echo "}\\;" >> ${KERNEL_MODULE_DATA_H}
        DEPENDS ${SAMPLES_KERNEL_MODULE})
    add_custom_target(demo_kernel_module_data DEPENDS ${KERNEL_MODULE_DATA_H})
else()
    file(WRITE ${KERNEL_MODULE_DATA_H} "const unsigned int kernel_module_data[] = {0};\n")
endif()

function(add_tpu_runtime_demo name)
    add_executable(${name} ${CMAKE_CURRENT_SOURCE_DIR}/${DEMO_SOURCE_FILE})
    # keep executables in the tpu-runtime build root (not demo/src/) so
    # demo/scripts/build_demo_mixed.sh and the deploy notes keep their paths
    set_target_properties(${name} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/../..)
    # tpu_defs.h lives in the SDK include root
    target_include_directories(${name} PRIVATE ${TPU_KERNEL_SDK_ROOT}/include)
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
    if(TARGET demo_kernel_module_data)
        add_dependencies(${name} demo_kernel_module_data)
    endif()
    target_link_libraries(${name} bmrt -lrt pthread)
    if("${DEMO_MODE}" STREQUAL "cmodel")
        target_compile_definitions(${name} PRIVATE DEMO_CMODEL_BUILD=1)
    endif()
    target_include_directories(${name} PRIVATE ${TPUDNN_SDK_ROOT}/include)
    target_link_libraries(${name} ${TPUDNN_LIB})
endfunction()

add_tpu_runtime_demo(demo_mixed_inference)
