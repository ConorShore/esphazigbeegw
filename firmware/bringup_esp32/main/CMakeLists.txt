idf_component_register(SRCS "main.c"
                       REQUIRES zb_phy esp_driver_uart esp_timer esp_phy esp_hw_support esp_wifi esp_event
                                nvs_flash heap soc esp_rom spi_flash)
target_compile_options(${COMPONENT_LIB} PRIVATE -O2)
# The static image must stay below the capture area (as upstream esp-sdr's sram_guard.ld).
target_link_options(${COMPONENT_LIB} INTERFACE "-T${CMAKE_CURRENT_LIST_DIR}/dump_guard.ld")
include(${CMAKE_CURRENT_LIST_DIR}/../../warnings/zb_warnings.cmake)
zb_warnings(${COMPONENT_LIB})
