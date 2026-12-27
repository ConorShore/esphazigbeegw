# phy_bench: packet error rates and host speed of the demodulator variants. Not a test; build it
# without sanitizers for real runs:
#   cmake -S tests/host -B build/host-zb_phy-bench -G Ninja -DZB_SANITIZE= -DCMAKE_BUILD_TYPE=Release
#   cmake --build build/host-zb_phy-bench --target phy_bench
#   build/host-zb_phy-bench/zb_phy_bench/phy_bench            (all tables, Markdown)
add_executable(phy_bench phy_bench.c demod_reference.c ../refmod.c)
target_include_directories(phy_bench PRIVATE ..)
target_link_libraries(phy_bench PRIVATE zb_phy)
zb_warnings(phy_bench BASELINE)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(phy_bench PRIVATE _POSIX_C_SOURCE=200809L) # clock_gettime under -std=c11
endif()
find_library(ZB_LIBM m)
if(ZB_LIBM)
    target_link_libraries(phy_bench PRIVATE ${ZB_LIBM})
endif()
add_test(NAME zb_phy_bench_smoke COMMAND phy_bench --smoke)
set_tests_properties(zb_phy_bench_smoke PROPERTIES TIMEOUT 120)

# Weak synthetic bursts in the bring-up "sdump" format. The committed fixture is what counts for the
# test; to make it again:
#   build/host/zb_phy_bench/gen_synthetic_bursts | gzip -9n > synthetic-weak-bursts.log.gz
add_executable(gen_synthetic_bursts gen_synthetic_bursts.c ../refmod.c)
target_include_directories(gen_synthetic_bursts PRIVATE ..)
target_link_libraries(gen_synthetic_bursts PRIVATE zb_phy)
zb_warnings(gen_synthetic_bursts BASELINE)
if(ZB_LIBM)
    target_link_libraries(gen_synthetic_bursts PRIVATE ${ZB_LIBM})
endif()
if(UNIX)
    set(fixture ${CMAKE_CURRENT_SOURCE_DIR}/synthetic-weak-bursts.log.gz)
    add_test(NAME zb_phy_replay COMMAND sh -c "gunzip -c '${fixture}' | '$<TARGET_FILE:phy_bench>' --replay")
    set_tests_properties(zb_phy_replay PROPERTIES TIMEOUT 60)
endif()
