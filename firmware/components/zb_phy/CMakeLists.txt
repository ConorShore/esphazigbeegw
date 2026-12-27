# Builds as an ESP-IDF component and, through tests/host, as a plain CMake library.
# Every src/*.c is picked up; no need to edit this file when adding sources.
if(ESP_PLATFORM)
    idf_component_register(SRC_DIRS src INCLUDE_DIRS include LDFRAGMENTS linker.lf)
    target_compile_options(${COMPONENT_LIB} PRIVATE -std=gnu11 -Wall -Wextra -O2)
    # -O3: on the chip 1 % (search) to 4 % (payload) faster than -O2, 6 KiB more IRAM (docs/measurements/M4a-demod-on-chip.md).
    # Predictive commoning keeps loads in registers across iterations, of which Xtensa has too few:
    # 40 % slower there.
    set_source_files_properties(src/zb_demod.c PROPERTIES COMPILE_OPTIONS "-O3;-fno-predictive-commoning")
    if(CONFIG_SDR_RADIO_LINK_EXP)
        target_compile_definitions(${COMPONENT_LIB} PUBLIC ZB_DEMOD_CARRIER=1)
    endif()
    include(${CMAKE_CURRENT_LIST_DIR}/../../warnings/zb_warnings.cmake)
    zb_warnings(${COMPONENT_LIB} BASELINE)
else()
    file(GLOB srcs CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c)
    add_library(zb_phy STATIC ${srcs})
    target_include_directories(zb_phy PUBLIC include)
    target_link_libraries(zb_phy PUBLIC zb_host_flags)
endif()
