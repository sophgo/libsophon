cmake_minimum_required(VERSION 2.8)
cmake_policy(SET CMP0046 NEW)
cmake_policy(SET CMP0048 NEW)
set(CMAKE_PROJECT_VERSION ${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}.${PROJECT_VERSION_PATCH})

set(TARGET_NAME "bmlib")

project(${TARGET_NAME} C CXX)

if(WIN32)

include(windows.cmake)

else()

include_directories(${CMAKE_CURRENT_SOURCE_DIR}/src)
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/src/linux)

set(SRCS
  src/bmkernel_runtime.cpp
  src/bmlib_mmpool.cpp
  src/bmcpu_runtime.cpp
  src/bmlib_runtime.cpp
  src/bmlib_util.cpp
  src/bmlib_log.cpp
  src/bmlib_device.cpp
  src/bmlib_memory.cpp
  src/a53lite_api.cpp
  src/bmlib_profile.cpp
  src/linux/bmlib_ioctl.cpp
  src/bmlib_md5.cpp
  src/rbtree.c
)

file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/debian-lib")
set(DEB_SCRIPT_DIR "${CMAKE_CURRENT_BINARY_DIR}/debian-lib")
set(DEB_SCRIPT_TARGET "${DEB_SCRIPT_DIR}/postinst")
add_custom_command(OUTPUT ${DEB_SCRIPT_TARGET}
    COMMAND echo "#!/bin/sh" > postinst
    COMMAND echo "rm -f /opt/sophon/libsophon-current" >> postinst
    COMMAND echo "ln -s ${CPACK_PACKAGING_INSTALL_PREFIX} /opt/sophon/libsophon-current" >> postinst
    COMMAND echo >> postinst
    COMMAND echo "cp /opt/sophon/libsophon-current/data/libsophon.conf /etc/ld.so.conf.d/" >> postinst
    COMMAND echo "ldconfig" >> postinst
    COMMAND echo "cp /opt/sophon/libsophon-current/data/libsophon-bin-path.sh /etc/profile.d/" >> postinst
    COMMAND echo "mkdir -p /etc/sophon" >> postinst
    COMMAND echo "ln -sfn /opt/sophon/libsophon-current/data/c2c /etc/sophon/c2c" >> postinst
    COMMAND echo "#!/bin/sh" > prerm
    COMMAND echo "rm -f /etc/sophon/c2c" >> prerm
    COMMAND echo "rm -f /etc/ld.so.conf.d/libsophon.conf" >> prerm
    COMMAND echo "ldconfig" >> prerm
    COMMAND echo "rm -f /etc/profile.d/libsophon-bin-path.sh" >> prerm
    COMMAND echo "#!/bin/sh" > postrm
    COMMAND echo "rm -f /opt/sophon/libsophon-current" >> postrm
    COMMAND echo "rm -rf /opt/sophon/libsophon-0.4.11" >> postrm
    WORKING_DIRECTORY ${DEB_SCRIPT_DIR}
    BYPRODUCTS
        ${DEB_SCRIPT_DIR}/prerm
        ${DEB_SCRIPT_DIR}/postrm
    VERBATIM
)
add_custom_target(libsophon_deb_script ALL DEPENDS ${DEB_SCRIPT_TARGET})

add_library(${TARGET_NAME} SHARED ${SRCS})
if(NOT GIT_VER_STRING)
    execute_process(
        COMMAND git rev-parse --short=8 HEAD
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE GIT_VER_STRING
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
endif()
if(NOT GIT_VER_STRING)
    set(GIT_VER_STRING "unknown")
endif()
target_compile_definitions(${TARGET_NAME} PRIVATE "BMLIB_GIT_VERSION=\"${GIT_VER_STRING}\"")
add_definitions(-DUSING_INT_CDMA=1)
if("${PLATFORM}" STREQUAL "soc")
    add_definitions(-DSOC_MODE=1)
endif()
target_include_directories(${TARGET_NAME} PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
string(REGEX MATCH "[0-9]+" sover "${CMAKE_PROJECT_VERSION}")

set_target_properties(${TARGET_NAME} PROPERTIES SOVERSION ${sover})

# security hardening flags required by company security build check
target_compile_options(${TARGET_NAME} PRIVATE -fstack-protector-strong)
set_target_properties(${TARGET_NAME} PROPERTIES
    LINK_FLAGS "-Wl,-z,relro,-z,now -Wl,-z,noexecstack -s")

if("${PLATFORM}" STREQUAL "cmodel")
    message(STATUS "USING_CMODEL")
    target_compile_definitions(${TARGET_NAME} PUBLIC -DUSING_CMODEL=1)
    target_link_libraries(${TARGET_NAME} dl pthread)
endif()

target_link_libraries(${TARGET_NAME} PUBLIC dl)

if(${CMAKE_SYSTEM_PROCESSOR} STREQUAL "riscv64")
    add_definitions(-DSMMU_MODE=1)
endif()

install(TARGETS ${TARGET_NAME}
        LIBRARY DESTINATION lib
        COMPONENT libsophon)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/debian-lib/libsophon.conf
        DESTINATION ./data
        COMPONENT libsophon)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/debian-lib/libsophon-bin-path.sh
        DESTINATION ./data
        COMPONENT libsophon)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/debian-dev/libsophon-config.cmake
        DESTINATION ./data
        COMPONENT libsophon-dev)
install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/include/
        DESTINATION "include"
        COMPONENT libsophon-dev
        FILES_MATCHING
            PATTERN "*.hpp"
            PATTERN "*.h")
# libbm1688_kernel_module.so is installed by libsophav/bmcv — bmlib must not ship a competing copy.
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/../driver/libfirmware_core.so
        DESTINATION lib/tpu_module/
        PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE
        COMPONENT libsophon)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/example/c2c_topology/chip0.ini
        DESTINATION data/c2c
        COMPONENT libsophon
        RENAME chip0.ini)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/example/c2c_topology/chip1.ini
        DESTINATION data/c2c
        COMPONENT libsophon
        RENAME chip1.ini)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/example/c2c_topology/chip2.ini
        DESTINATION data/c2c
        COMPONENT libsophon
        RENAME chip2.ini)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/example/c2c_topology/chip3.ini
        DESTINATION data/c2c
        COMPONENT libsophon
        RENAME chip3.ini)

if(BUILD_STATIC_LIB)
    set(STATIC_LIB_NAME ${TARGET_NAME}-static)
    add_library(${STATIC_LIB_NAME} STATIC $<TARGET_OBJECTS:${PROJECT_NAME}>)
    target_compile_options(${STATIC_LIB_NAME} PRIVATE -fPIC)
    target_include_directories(${STATIC_LIB_NAME} PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
    set_target_properties(${STATIC_LIB_NAME} PROPERTIES SOVERSION ${sover})
    set_target_properties(${STATIC_LIB_NAME} PROPERTIES OUTPUT_NAME ${TARGET_NAME})
    install(TARGETS ${STATIC_LIB_NAME}
        LIBRARY DESTINATION lib
        COMPONENT libsophon)
endif()

if(NOT "${PLATFORM}" STREQUAL "cmodel")
    add_subdirectory(tools)
endif()

endif()
