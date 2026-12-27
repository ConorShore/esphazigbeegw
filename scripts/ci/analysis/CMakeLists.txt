# SPDX-License-Identifier: AGPL-3.0-or-later
# What the C analysers read (scripts/ci/analyze.sh c): the host build of tests/host with every optional part, and
# the real-time layer sdr_radio against the simulated hardware of its host test, which run.sh there builds without
# CMake. Only compiled, never run. firmware/rcp and board need ESP-IDF and are not here.
cmake_minimum_required(VERSION 3.22)
project(esphazigbeegw_analysis C)
get_filename_component(ZB_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../../.. ABSOLUTE)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(RCP_SIM_WAVEFORM ON CACHE BOOL "" FORCE)
set(ZB_SANITIZE "" CACHE STRING "" FORCE) # sanitizer checks in the code would be analysed too
# The analysers judge for themselves: no -Werror from firmware/warnings in the command lines they read.
# clang-tidy reads GCC's, and a GCC warning flag that it does not know must not be an error there.
set(ZB_WERROR off CACHE STRING "" FORCE)
add_subdirectory(${ZB_ROOT}/tests/host host)

# The flags and include paths of firmware/components/sdr_radio/host_test/run.sh, copied by hand: a new source, path or
# define there belongs here too.
set(SDR ${ZB_ROOT}/firmware/components/sdr_radio)
function(sdr_objects name)
    add_library(${name} OBJECT ${SDR}/src/sdr_rt.c ${SDR}/src/sdr_render.c ${SDR}/src/sdr_ops.c ${SDR}/host_test/sdr_test.c)
    set_target_properties(${name} PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
    target_include_directories(${name} PRIVATE ${SDR}/host_test/mock ${SDR}/include ${SDR}/src
                               ${SDR}/../zb_mac/include ${SDR}/../zb_phy/include)
    target_compile_options(${name} PRIVATE -include ${SDR}/host_test/mock/mock.h)
    zb_warnings(${name}) # the lists that run.sh reads (firmware/warnings)
    target_compile_definitions(${name} PRIVATE ${ARGN})
endfunction()
sdr_objects(sdr_product)
sdr_objects(sdr_link_experiment CONFIG_SDR_RADIO_LINK_EXP=1 CONFIG_SDR_RADIO_LINK_EXP_MODE=1 ZB_DEMOD_CARRIER=1)
target_sources(sdr_link_experiment PRIVATE ${SDR}/src/sdr_exp.c)
add_library(sdr_carrier_test OBJECT ${SDR}/host_test/carrier_test.c)
set_target_properties(sdr_carrier_test PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
target_include_directories(sdr_carrier_test PRIVATE ${ZB_ROOT}/tests/host/zb_phy ${ZB_ROOT}/tests/host ${SDR}/../zb_phy/include)
zb_warnings(sdr_carrier_test)
target_compile_definitions(sdr_carrier_test PRIVATE CONFIG_SDR_RADIO_LINK_EXP=1 CONFIG_SDR_RADIO_LINK_EXP_MODE=1 ZB_DEMOD_CARRIER=1)

# GCC's analyser sees no second thread: a loop that waits for the other end of the queue looks endless to it.
if(CMAKE_C_FLAGS MATCHES "-fanalyzer")
    set_property(SOURCE ${ZB_ROOT}/tests/host/zb_mac/test_mac_basics.c TARGET_DIRECTORY zb_mac_test_mac_basics
                 APPEND PROPERTY COMPILE_OPTIONS -Wno-analyzer-infinite-loop)
endif()
