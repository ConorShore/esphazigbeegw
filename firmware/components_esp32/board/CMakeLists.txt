# ESP32-DevKitC-V4: the UART and log code of the S3 board, compiled from where it is, with this board's pins.
set(S3 ${CMAKE_CURRENT_LIST_DIR}/../../components/board)
idf_component_register(SRCS ${S3}/src/board_uart.c ${S3}/src/board_log.c
                       INCLUDE_DIRS include
                       REQUIRES freertos
                       PRIV_REQUIRES esp_driver_uart esp_hal_uart esp_hw_support esp_rom esp_system log soc
                       KCONFIG ${S3}/Kconfig)
include(${CMAKE_CURRENT_LIST_DIR}/../../warnings/zb_warnings.cmake)
zb_warnings(${COMPONENT_LIB})
