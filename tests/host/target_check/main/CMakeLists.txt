idf_component_register(SRCS main.c REQUIRES zb_phy zb_mac spinel)
include(${CMAKE_CURRENT_LIST_DIR}/../../../../firmware/warnings/zb_warnings.cmake)
zb_warnings(${COMPONENT_LIB} BASELINE)
