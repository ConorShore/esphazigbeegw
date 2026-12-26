idf_component_register(SRCS src/board_uart.c src/board_log.c
                       INCLUDE_DIRS include
                       REQUIRES freertos
                       PRIV_REQUIRES esp_driver_uart esp_hal_uart esp_hw_support esp_rom esp_system log soc)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra)
