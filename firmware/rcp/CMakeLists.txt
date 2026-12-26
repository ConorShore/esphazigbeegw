cmake_minimum_required(VERSION 3.22)
set(ROOT ${CMAKE_CURRENT_LIST_DIR}/../..)
set(NOMODEM ${ROOT}/third_party/_fetched/NoModem)
if(NOT EXISTS ${NOMODEM}/components/esp_sdr/CMakeLists.txt)
    message(FATAL_ERROR "Radio driver missing: run scripts/fetch-deps.sh")
endif()
# sdr_os is AGPL-3.0-or-later and linked as is, so this binary is AGPL too. docs/PLAN.md section 3
# wants our own shim before a release.
set(EXTRA_COMPONENT_DIRS ${ROOT}/firmware/components ${NOMODEM}/components/esp_sdr
                         ${NOMODEM}/components/sdr_os)
if(NOT DEFINED PROJECT_VER) # scripts/build-xp.sh names its images
    set(PROJECT_VER "0.1.0")
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
project(rcp)
