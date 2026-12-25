# phy_bench: packet error rates and host speed of the demodulator variants. Not a test; build it
# without sanitizers for real runs:
#   cmake -S tests/host -B build/host-zb_phy-bench -G Ninja -DZB_SANITIZE= -DCMAKE_BUILD_TYPE=Release
#   cmake --build build/host-zb_phy-bench --target phy_bench
#   build/host-zb_phy-bench/zb_phy_bench/phy_bench            (all tables, Markdown)
add_executable(phy_bench phy_bench.c demod_reference.c ../refmod.c)
target_include_directories(phy_bench PRIVATE ..)
target_link_libraries(phy_bench PRIVATE zb_phy)
find_library(ZB_LIBM m)
if(ZB_LIBM)
    target_link_libraries(phy_bench PRIVATE ${ZB_LIBM})
endif()
add_test(NAME zb_phy_bench_smoke COMMAND phy_bench --smoke)
set_tests_properties(zb_phy_bench_smoke PROPERTIES TIMEOUT 120)

# Recorded on the board (docs/measurements/M1-bringup.md).
set(capture ${CMAKE_CURRENT_SOURCE_DIR}/../../../../firmware/bringup/captures/ch13-sfd-gain64-16msps.log.gz)
if(EXISTS ${capture} AND UNIX)
    add_test(NAME zb_phy_replay COMMAND sh -c "gunzip -c '${capture}' | '$<TARGET_FILE:phy_bench>' --replay")
    set_tests_properties(zb_phy_replay PROPERTIES TIMEOUT 60)
endif()
