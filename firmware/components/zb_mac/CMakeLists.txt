# Builds as an ESP-IDF component and, through tests/host, as a plain CMake library.
# Every src/*.c is picked up; no need to edit this file when adding sources.
if(ESP_PLATFORM)
    idf_component_register(SRC_DIRS src INCLUDE_DIRS include REQUIRES zb_phy LDFRAGMENTS linker.lf)
    target_compile_options(${COMPONENT_LIB} PRIVATE -std=gnu11 -Wall -Wextra -O2)
    include(${CMAKE_CURRENT_LIST_DIR}/../../warnings/zb_warnings.cmake)
    zb_warnings(${COMPONENT_LIB} BASELINE)
else()
    file(GLOB srcs CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c)
    add_library(zb_mac STATIC ${srcs})
    target_include_directories(zb_mac PUBLIC include)
    target_link_libraries(zb_mac PUBLIC zb_host_flags zb_phy)
endif()
