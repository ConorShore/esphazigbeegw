idf_component_register(SRCS main.c INCLUDE_DIRS .
                       REQUIRES board sdr_radio spinel esp_app_format esp_system esp_timer esp_rom log
                       KCONFIG_PROJBUILD ${CMAKE_CURRENT_LIST_DIR}/../../rcp/main/Kconfig.projbuild)
include(${CMAKE_CURRENT_LIST_DIR}/../../warnings/zb_warnings.cmake)
zb_warnings(${COMPONENT_LIB})
