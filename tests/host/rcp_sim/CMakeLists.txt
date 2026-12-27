# rcp_sim: the RCP minus the radio hardware, on TCP or a PTY. Included from tests/host.
option(RCP_SIM_WAVEFORM "Build rcp_sim's waveform-level PHY (--wave) on zb_mod and zb_demod" OFF)

add_executable(rcp_sim main.c core.c air.c radio.c peer.c script.c transport.c)
set_target_properties(rcp_sim PROPERTIES C_EXTENSIONS ON) # POSIX: sockets, pty, getopt_long
target_link_libraries(rcp_sim PRIVATE spinel zb_mac zb_phy m)
zb_warnings(rcp_sim)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(rcp_sim PRIVATE _GNU_SOURCE)
endif()
if(RCP_SIM_WAVEFORM)
    target_sources(rcp_sim PRIVATE air_wave.c)
    target_compile_definitions(rcp_sim PRIVATE RCP_SIM_WAVEFORM)
endif()

# Every script is a test: exit code 1 if an expectation fails.
file(GLOB scripts CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/scripts/*.sim)
foreach(script ${scripts})
    get_filename_component(name ${script} NAME_WE)
    add_test(NAME rcp_sim_${name} COMMAND rcp_sim --fast --script ${script})
    set_tests_properties(rcp_sim_${name} PROPERTIES TIMEOUT 120)
    if(RCP_SIM_WAVEFORM)
        add_test(NAME rcp_sim_wave_${name} COMMAND rcp_sim --fast --wave --script ${script})
        set_tests_properties(rcp_sim_wave_${name} PROPERTIES TIMEOUT 300)
    endif()
endforeach()

# host/tools/spinel_probe.py and byte-level conversations, over TCP and a PTY.
set(ZB_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../../..)
set(ZB_VENV_PYTHON ${ZB_ROOT}/.venv/bin/python)
if(EXISTS ${ZB_VENV_PYTHON})
    add_test(NAME rcp_sim_probe
             COMMAND ${ZB_VENV_PYTHON} -W error -m pytest -W error -q -p no:cacheprovider
                     ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(rcp_sim_probe PROPERTIES TIMEOUT 300
                         ENVIRONMENT "RCP_SIM=$<TARGET_FILE:rcp_sim>;PYTHONDONTWRITEBYTECODE=1")
else()
    message(STATUS "No .venv: rcp_sim_probe is not tested. See host/tools/requirements.txt")
endif()

# The real zigbee-on-host driver, if host/z2m has been installed and Node 24 is there.
find_program(ZB_NODE node PATHS /opt/homebrew/opt/node@24/bin /usr/local/opt/node@24/bin NO_DEFAULT_PATH)
set(ZB_ZOH ${ZB_ROOT}/host/z2m/node_modules/zigbee-on-host)
if(ZB_NODE AND EXISTS ${ZB_ZOH}/package.json)
    add_test(NAME rcp_sim_zoh COMMAND ${ZB_NODE} ${CMAKE_CURRENT_SOURCE_DIR}/zoh_driver.mjs
                                      $<TARGET_FILE:rcp_sim> ${ZB_ZOH})
    set_tests_properties(rcp_sim_zoh PROPERTIES TIMEOUT 60)
endif()
