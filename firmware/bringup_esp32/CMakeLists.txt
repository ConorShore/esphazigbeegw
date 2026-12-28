cmake_minimum_required(VERSION 3.22)
# Bring-up for the original ESP32 (ESP32-DevKitC-V4, ESP32-WROOM-32E). It does not use the S3 radio
# driver: the capture registers of this chip are driven directly, see docs/research/09-esp32-wroom-32e.md.
set(EXTRA_COMPONENT_DIRS ${CMAKE_CURRENT_LIST_DIR}/../components/zb_phy)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
# Demodulator variants: idf.py -DDEMOD_DEFS="ZB_DEMOD_SEARCH_PHASES=1" build
foreach(def ${DEMOD_DEFS})
    idf_build_set_property(COMPILE_DEFINITIONS ${def} APPEND)
endforeach()
project(bringup_esp32)
