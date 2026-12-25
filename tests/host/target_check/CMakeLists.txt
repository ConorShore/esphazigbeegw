# Compile check only: builds the three pure C components for the ESP32-S3. Not for flashing.
#   . scripts/env.sh && idf.py -C tests/host/target_check build
cmake_minimum_required(VERSION 3.22)
set(EXTRA_COMPONENT_DIRS ../../../firmware/components/zb_phy ../../../firmware/components/zb_mac
                         ../../../firmware/components/spinel)
set(COMPONENTS main)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(zb_target_check)
