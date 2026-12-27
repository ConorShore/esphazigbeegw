# zrx.h (receiver) is shared with ../bringup and used unmodified.
idf_component_register(SRCS "main.cpp"
                       INCLUDE_DIRS "." "../../bringup/main" "../../../third_party/esp32s3-zigbee-sdr/src"
                       REQUIRES esp_sdr sdr_os esp_driver_uart esp_timer esp_phy esp_hw_support esp_event
                                esp_app_format heap soc esp_wifi)
target_compile_options(${COMPONENT_LIB} PRIVATE -O3 -Wno-missing-field-initializers -Wno-unused-function
                       $<$<COMPILE_LANGUAGE:CXX>:-Wno-pmf-conversions>)
include(${CMAKE_CURRENT_LIST_DIR}/../../warnings/zb_warnings.cmake)
zb_warnings(${COMPONENT_LIB} BASELINE)
