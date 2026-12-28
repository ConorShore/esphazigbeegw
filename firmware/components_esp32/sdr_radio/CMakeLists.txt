# The radio driver of the original ESP32. Same public header and host-side operations as the S3 driver, whose
# files are compiled from where they are; the radio loop and the transmitter are this chip's own.
set(S3 ${CMAKE_CURRENT_LIST_DIR}/../../components/sdr_radio)
idf_component_register(SRCS src/sdr_rt_esp32.c src/zb_msk.c ${S3}/src/sdr_ops.c
                       INCLUDE_DIRS ${S3}/include include
                       PRIV_INCLUDE_DIRS ${S3}/src stub
                       REQUIRES zb_mac zb_phy freertos
                       PRIV_REQUIRES esp_timer esp_hw_support esp_system esp_rom soc esp_wifi esp_event
                                     nvs_flash esp_phy heap log
                       LDFRAGMENTS linker.lf)
target_compile_options(${COMPONENT_LIB} PRIVATE -O2)
# The capture hardware owns 64 KiB of data RAM: nothing of the program may lie there.
target_link_options(${COMPONENT_LIB} INTERFACE -T ${CMAKE_CURRENT_LIST_DIR}/dump_guard.ld)
include(${CMAKE_CURRENT_LIST_DIR}/../../warnings/zb_warnings.cmake)
zb_warnings(${COMPONENT_LIB})
