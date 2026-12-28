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

if(Python3_FOUND AND NOT ZB_FUZZ)
    add_test(NAME fuzz_seeds COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/make_seeds.py --check)
endif()
