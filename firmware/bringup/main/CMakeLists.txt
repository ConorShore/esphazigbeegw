idf_component_register(SRCS "main.cpp" "zdem.c"
                       INCLUDE_DIRS "."
                       REQUIRES zb_phy esp_sdr sdr_os esp_driver_uart esp_timer esp_phy esp_hw_support
                                esp_app_format esp_partition spi_flash heap soc esp_wifi)
# Unmodified reference headers, not our code, therefore a system directory: no warnings from inside them.
target_include_directories(${COMPONENT_LIB} SYSTEM PRIVATE "../../../third_party/esp32s3-zigbee-sdr/src")
# The reference decoder was built with -O3.
target_compile_options(${COMPONENT_LIB} PRIVATE -O3)
# idf.py -DHOT_IN_FLASH=1: comparison build with the decoder in flash, as in the reference.
if(HOT_IN_FLASH)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE HOT_IN_FLASH)
endif()
include(${CMAKE_CURRENT_LIST_DIR}/../../warnings/zb_warnings.cmake)
zb_warnings(${COMPONENT_LIB})
