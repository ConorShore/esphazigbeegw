cmake_minimum_required(VERSION 3.22)
# RCP firmware for the original ESP32 (ESP32-DevKitC-V4). Bench state: docs/measurements/M16-esp32-rcp.md.
# The program is firmware/rcp/main/main.c; the radio driver and the board are this chip's own.
set(ROOT ${CMAKE_CURRENT_LIST_DIR}/../..)
set(EXTRA_COMPONENT_DIRS ${ROOT}/firmware/components_esp32 ${ROOT}/firmware/components/spinel
                         ${ROOT}/firmware/components/zb_mac ${ROOT}/firmware/components/zb_phy)
if(NOT DEFINED PROJECT_VER)
    set(PROJECT_VER "0.2.0-dev")
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
project(rcp_esp32)
