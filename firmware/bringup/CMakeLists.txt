cmake_minimum_required(VERSION 3.22)
set(NOMODEM ${CMAKE_CURRENT_LIST_DIR}/../../third_party/_fetched/NoModem)
if(NOT EXISTS ${NOMODEM}/components/esp_sdr/CMakeLists.txt)
    message(FATAL_ERROR "Radio driver missing: run scripts/fetch-deps.sh")
endif()
# sdr_os (AGPL-3.0-or-later) is used as is for bring-up only; the product gets its own shim.
set(EXTRA_COMPONENT_DIRS ${NOMODEM}/components/esp_sdr ${NOMODEM}/components/sdr_os
                         ${CMAKE_CURRENT_LIST_DIR}/../components/zb_phy)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
# Demodulator variants: idf.py -DDEMOD_DEFS="ZB_DEMOD_TAPS=6;ZB_DEMOD_SEARCH_PHASES=1" build
foreach(def ${DEMOD_DEFS})
    idf_build_set_property(COMPILE_DEFINITIONS ${def} APPEND)
endforeach()
project(bringup)
