set(srcs src/sdr_rt.c src/sdr_render.c src/sdr_ops.c)
if(CONFIG_SDR_RADIO_LINK_EXP)
    list(APPEND srcs src/sdr_exp.c)
endif()
idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS include
                       PRIV_INCLUDE_DIRS src
                       REQUIRES zb_mac zb_phy freertos
                       PRIV_REQUIRES esp_sdr sdr_os esp_timer esp_hw_support esp_system esp_rom soc
                       LDFRAGMENTS linker.lf)
target_compile_options(${COMPONENT_LIB} PRIVATE -O2 -Wall -Wextra)
include(${CMAKE_CURRENT_LIST_DIR}/../../warnings/zb_warnings.cmake)
zb_warnings(${COMPONENT_LIB} BASELINE)
