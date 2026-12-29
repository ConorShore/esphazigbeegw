# Fuzz targets for the C code that reads data from outside. Included from tests/host.
#   ZB_FUZZ=OFF (default): fuzz_<name> is a plain program that replays files. Each corpus is a ctest, everywhere.
#   ZB_FUZZ=ON:  the same sources linked with libFuzzer. Needs LLVM's clang; Apple's has no libFuzzer.
# scripts/ci/fuzz.sh builds and runs both.
set(SIM ${CMAKE_CURRENT_SOURCE_DIR}/../rcp_sim)

function(zb_fuzz_target name) # <sources and libraries, separated by LIBS>
    cmake_parse_arguments(A "" "" "SOURCES;INCLUDES;LIBS" ${ARGN})
    set(t fuzz_${name})
    add_executable(${t} ${t}.c ${A_SOURCES})
    target_include_directories(${t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${A_INCLUDES})
    target_link_libraries(${t} PRIVATE ${A_LIBS})
    zb_warnings(${t})
    if(ZB_FUZZ)
        target_link_options(${t} PRIVATE -fsanitize=fuzzer)
        return()
    endif()
    target_sources(${t} PRIVATE replay.c)
    set_target_properties(${t} PROPERTIES C_EXTENSIONS ON) # POSIX: directories
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_compile_definitions(${t} PRIVATE _GNU_SOURCE)
    endif()
    add_test(NAME ${t} COMMAND ${t} ${CMAKE_CURRENT_SOURCE_DIR}/corpus/${name})
    set_tests_properties(${t} PROPERTIES TIMEOUT 120)
endfunction()

zb_fuzz_target(mac_rx SOURCES ../zb_mac/mac_model.c INCLUDES ../zb_mac LIBS zb_mac zb_phy)
zb_fuzz_target(hdlc LIBS spinel)
zb_fuzz_target(spinel LIBS spinel zb_mac zb_phy)
zb_fuzz_target(demod SOURCES ../zb_phy/refmod.c INCLUDES ../zb_phy LIBS zb_mac zb_phy m)
zb_fuzz_target(rcp_sim SOURCES ${SIM}/core.c ${SIM}/air.c ${SIM}/radio.c ${SIM}/peer.c
               INCLUDES ${SIM} LIBS spinel zb_mac zb_phy m)

# The real-time radio layer on simulated hardware, with the stand-ins for ESP-IDF of its own host test. As in run.sh there,
# the computations are renamed in the firmware's sources, so that the simulation can charge their time.
# Not with the thread sanitizer: GCC's does not know the fence in sdr_rt.c, and only one of the threads ever runs.
set(SDR ${ZB_COMPONENT_DIR}/sdr_radio)
if(NOT ZB_SANITIZE MATCHES "thread")
    find_package(Threads REQUIRED)
    zb_fuzz_target(sdr_radio SOURCES sdr_rt_open.c ${SDR}/src/sdr_render.c ${SDR}/src/sdr_ops.c ../zb_mac/mac_model.c
                   INCLUDES ../zb_mac ${SDR}/host_test/mock ${SDR}/include ${SDR}/src LIBS zb_mac zb_phy Threads::Threads)
    target_compile_options(fuzz_sdr_radio PRIVATE -include ${SDR}/host_test/mock/mock.h)
    set_target_properties(fuzz_sdr_radio PROPERTIES C_EXTENSIONS ON)
    set_source_files_properties(sdr_rt_open.c ${SDR}/src/sdr_render.c PROPERTIES COMPILE_DEFINITIONS
        "zb_demod_feed=cost_demod_feed;zb_mod_patch=cost_mod_patch;zb_mod_render=cost_mod_render")
endif()

# board and firmware/rcp: every header of ESP-IDF that they include is idf_sim.h.
set(IDF_SIM ${CMAKE_CURRENT_BINARY_DIR}/idf_sim)
foreach(h driver/uart.h esp_app_desc.h esp_attr.h esp_heap_caps.h esp_intr_alloc.h esp_log.h esp_rom_crc.h
          esp_rom_serial_output.h esp_rom_sys.h esp_system.h esp_timer.h freertos/FreeRTOS.h freertos/task.h
          hal/uart_ll.h sdkconfig.h soc/interrupts.h soc/soc_caps.h)
    file(CONFIGURE OUTPUT ${IDF_SIM}/${h} CONTENT "#include \"idf_sim.h\"\n")
endforeach()
zb_fuzz_target(board SOURCES board_parts.c idf_sim.c INCLUDES ${IDF_SIM} ${ZB_COMPONENT_DIR}/board/include
               LIBS zb_host_flags)
zb_fuzz_target(rcp_main SOURCES board_parts.c idf_sim.c
               INCLUDES ${IDF_SIM} ${ZB_COMPONENT_DIR}/board/include ${SDR}/include LIBS spinel zb_mac zb_phy)

if(Python3_FOUND AND NOT ZB_FUZZ)
    add_test(NAME fuzz_seeds COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/make_seeds.py --check)
endif()
