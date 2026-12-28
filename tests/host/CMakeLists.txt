# Host build of the pure C components and their tests.
#   cmake -S tests/host -B build/host -G Ninja && cmake --build build/host
#   ctest --test-dir build/host --output-on-failure
#
# Adding tests needs no edit here: every <component>/test_*.c becomes one executable and one
# ctest entry; other .c files in that directory are helpers linked into all of its tests.
# integration/ may use all components. rcp_sim/ is added once it has a CMakeLists.txt.
cmake_minimum_required(VERSION 3.22)
project(esphazigbeegw_host C)
enable_testing()

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# "address,undefined" (default), "thread" (for the lock-free code) or empty (for speed).
set(ZB_SANITIZE "address,undefined" CACHE STRING "Sanitizers for -fsanitize=")

# The warnings come from firmware/warnings alone. This target has only what is not a warning flag.
include(${CMAKE_CURRENT_SOURCE_DIR}/../../firmware/warnings/zb_warnings.cmake)

# fuzz/: link the targets with libFuzzer instead of the replay program. Clang of LLVM only, not Apple's.
option(ZB_FUZZ "Build the fuzz targets with libFuzzer" OFF)

add_library(zb_host_flags INTERFACE)
target_compile_options(zb_host_flags INTERFACE -UNDEBUG)
if(ZB_SANITIZE)
    target_compile_options(zb_host_flags INTERFACE -fsanitize=${ZB_SANITIZE}
                           -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(zb_host_flags INTERFACE -fsanitize=${ZB_SANITIZE})
endif()
if(ZB_FUZZ)
    target_compile_options(zb_host_flags INTERFACE -fsanitize=fuzzer-no-link)
    target_link_options(zb_host_flags INTERFACE -fsanitize=fuzzer-no-link)
endif()

set(ZB_COMPONENT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../firmware/components)
foreach(c zb_phy zb_mac spinel)
    add_subdirectory(${ZB_COMPONENT_DIR}/${c} ${CMAKE_BINARY_DIR}/components/${c})
    zb_warnings(${c})
endforeach()

# Every public header must compile on its own.
foreach(c zb_phy zb_mac spinel)
    file(GLOB headers CONFIGURE_DEPENDS ${ZB_COMPONENT_DIR}/${c}/include/*.h)
    set(tus)
    foreach(h ${headers})
        get_filename_component(n ${h} NAME)
        set(tu ${CMAKE_BINARY_DIR}/header_check/${c}/${n}.c)
        file(CONFIGURE OUTPUT ${tu} CONTENT "#include \"${n}\"\n#include \"${n}\"\ntypedef int zb_not_empty;\n")
        list(APPEND tus ${tu})
    endforeach()
    add_library(header_check_${c} OBJECT ${tus})
    target_link_libraries(header_check_${c} PRIVATE ${c})
    zb_warnings(header_check_${c})
endforeach()

function(zb_add_tests dir)
    file(GLOB all CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/${dir}/*.c)
    set(helpers ${all})
    list(FILTER helpers EXCLUDE REGEX "/test_[^/]*\\.c$")
    list(FILTER all INCLUDE REGEX "/test_[^/]*\\.c$")
    foreach(src ${all})
        get_filename_component(name ${src} NAME_WE)
        set(t ${dir}_${name})
        add_executable(${t} ${src} ${helpers})
        target_include_directories(${t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
                                   ${CMAKE_CURRENT_SOURCE_DIR}/${dir})
        target_link_libraries(${t} PRIVATE ${ARGN})
        zb_warnings(${t})
        find_library(ZB_LIBM m)
        if(ZB_LIBM)
            target_link_libraries(${t} PRIVATE ${ZB_LIBM}) # tests may use libm, components not
        endif()
        add_test(NAME ${t} COMMAND ${t})
        set_tests_properties(${t} PROPERTIES TIMEOUT 120)
    endforeach()
endfunction()

zb_add_tests(zb_phy zb_phy)

# The portable part of the original ESP32's radio driver; its tests use the reference modulator of zb_phy.
set(ZB_ESP32_RADIO_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../firmware/components_esp32/sdr_radio)
add_library(zb_msk STATIC ${ZB_ESP32_RADIO_DIR}/src/zb_msk.c)
target_include_directories(zb_msk PUBLIC ${ZB_ESP32_RADIO_DIR}/include)
target_link_libraries(zb_msk PUBLIC zb_host_flags zb_phy)
zb_warnings(zb_msk)
add_library(zb_msk_refmod STATIC ${CMAKE_CURRENT_SOURCE_DIR}/zb_phy/refmod.c)
target_include_directories(zb_msk_refmod PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/zb_phy)
target_link_libraries(zb_msk_refmod PUBLIC zb_host_flags zb_phy)
zb_warnings(zb_msk_refmod)
zb_add_tests(zb_msk zb_msk zb_msk_refmod zb_phy)
zb_add_tests(zb_mac zb_mac zb_phy)
zb_add_tests(spinel spinel zb_mac zb_phy)
zb_add_tests(integration spinel zb_mac zb_phy)

find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
    add_test(NAME source_rules COMMAND ${Python3_EXECUTABLE}
             ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_sources.py ${ZB_COMPONENT_DIR})
endif()

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/rcp_sim/CMakeLists.txt)
    add_subdirectory(rcp_sim)
endif()

add_subdirectory(fuzz)

# phy_bench: demodulator error rates and speed (zb_phy only).
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/zb_phy/bench/CMakeLists.txt)
    add_subdirectory(zb_phy/bench ${CMAKE_BINARY_DIR}/zb_phy_bench)
endif()
