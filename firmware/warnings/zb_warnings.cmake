# SPDX-License-Identifier: AGPL-3.0-or-later
# The compiler warnings of the project's own code, for every build: ESP-IDF components and projects,
# tests/host and the simulator. The rule and its exceptions: README.md in this directory.
#
#   include(<repo>/firmware/warnings/zb_warnings.cmake)
#   zb_warnings(<target> [BASELINE])
#
# zb_warnings() gives a target the flag lists of this directory that fit its compiler, and makes the
# headers of everything the target uses that is not ours (ESP-IDF, the radio driver) system headers
# for this target alone, so that the compiler reports nothing from inside them. The command lines of
# the foreign code itself do not change.
#
# BASELINE marks a target that has not been made clean yet. It keeps the flags it had, unless the
# environment variable ZB_WARNINGS_REPORT is 1: then it gets the lists too, and never -Werror. That is
# how docs/measurements/M13-compiler-warnings.md was counted. The keyword goes away target by target.
#
# ZB_WERROR (cache variable, default from the environment variable of the same name, else "auto"):
#   auto  warnings are errors if the compiler is in ZB_CHECKED_COMPILERS, else they stay warnings and
#         the configuration says so once
#   on    warnings are errors; a compiler that is not in the list stops the configuration
#   off   warnings stay warnings
include_guard(GLOBAL)

set(ZB_WARNINGS_DIR ${CMAKE_CURRENT_LIST_DIR} CACHE INTERNAL "")

# "<CMake compiler id> <major version>" of every compiler the code has been made clean with.
set(ZB_CHECKED_COMPILERS "GNU 13" "GNU 15" "AppleClang 21" CACHE INTERNAL "")

if(DEFINED ENV{ZB_WERROR} AND NOT "$ENV{ZB_WERROR}" STREQUAL "")
    set(_zb_werror_default "$ENV{ZB_WERROR}")
else()
    set(_zb_werror_default auto)
endif()
set(ZB_WERROR "${_zb_werror_default}" CACHE STRING "Warnings as errors: auto, on or off")
if(NOT ZB_WERROR MATCHES "^(auto|on|off)$")
    message(FATAL_ERROR "ZB_WERROR is '${ZB_WERROR}': auto, on or off")
endif()

function(_zb_read_flags out)
    set(flags)
    foreach(name ${ARGN})
        file(STRINGS ${ZB_WARNINGS_DIR}/${name}.flags lines REGEX "^-")
        list(APPEND flags ${lines})
    endforeach()
    set(${out} "${flags}" PARENT_SCOPE)
endfunction()

# The flag lists for one language (C or CXX) with the compiler in use. Empty for a compiler without lists.
function(zb_warning_flags out lang)
    set(id "${CMAKE_${lang}_COMPILER_ID}")
    set(version "${CMAKE_${lang}_COMPILER_VERSION}")
    set(flags)
    if(lang STREQUAL "C")
        if(id STREQUAL "GNU")
            _zb_read_flags(flags c-common c-gcc)
            if(NOT version VERSION_LESS 14)
                _zb_read_flags(more c-gcc14)
                list(APPEND flags ${more})
            endif()
            if(NOT version VERSION_LESS 15)
                _zb_read_flags(more c-gcc15)
                list(APPEND flags ${more})
            endif()
        elseif(id MATCHES "Clang$")
            _zb_read_flags(flags c-common c-clang)
        endif()
    elseif(lang STREQUAL "CXX")
        if(id STREQUAL "GNU")
            _zb_read_flags(flags cxx-gcc)
        endif()
    endif()
    set(${out} "${flags}" PARENT_SCOPE)
endfunction()

# TRUE in ${out} if warnings are errors for this language's compiler.
function(_zb_werror out lang)
    set(key "${CMAKE_${lang}_COMPILER_ID} ${CMAKE_${lang}_COMPILER_VERSION}")
    string(REGEX REPLACE "^([^ ]+ [0-9]+).*" "\\1" key "${key}")
    if(ZB_WERROR STREQUAL "off")
        set(${out} FALSE PARENT_SCOPE)
    elseif("${key}" IN_LIST ZB_CHECKED_COMPILERS)
        set(${out} TRUE PARENT_SCOPE)
    elseif(ZB_WERROR STREQUAL "on")
        message(FATAL_ERROR
                "ZB_WERROR=on, and the ${lang} compiler '${key}' is not one the code has been made clean with "
                "(${ZB_CHECKED_COMPILERS}). A new compiler version brings new warnings: build with "
                "ZB_WERROR=off, fix what it reports, and add the version to ZB_CHECKED_COMPILERS in "
                "firmware/warnings/zb_warnings.cmake in a change of its own.")
    else()
        get_property(said GLOBAL PROPERTY ZB_WERROR_SAID_${lang})
        if(NOT said)
            set_property(GLOBAL PROPERTY ZB_WERROR_SAID_${lang} TRUE)
            message(WARNING
                    "The ${lang} compiler '${key}' is not one the code has been made clean with "
                    "(${ZB_CHECKED_COMPILERS}): its warnings are shown and are not errors. "
                    "See firmware/warnings/README.md.")
        endif()
        set(${out} FALSE PARENT_SCOPE)
    endif()
endfunction()

# Every target that ${target} links, directly or through others, that zb_warnings() was not called for:
# its interface include directories become system directories for ${target}. Runs at the end of the
# configuration, when all ESP-IDF components exist.
#
# The directories are not added to the target a second time, which would move them to the front of its
# search path. They are only named as system directories, through an interface library that carries
# nothing else, so that the order in which headers are searched stays the order ESP-IDF set up (its
# wrappers for C library headers must stay in front of the C library).
function(_zb_foreign_headers_are_system target)
    get_target_property(queue ${target} LINK_LIBRARIES)
    set(seen)
    set(system_dirs)
    while(queue)
        list(POP_FRONT queue item)
        if(NOT TARGET "${item}")
            continue()
        endif()
        get_target_property(real ${item} ALIASED_TARGET)
        if(NOT real)
            set(real ${item})
        endif()
        if(real IN_LIST seen OR real STREQUAL target)
            continue()
        endif()
        list(APPEND seen ${real})
        get_target_property(more ${real} INTERFACE_LINK_LIBRARIES)
        if(more)
            list(APPEND queue ${more})
        endif()
        get_target_property(ours ${real} ZB_OURS)
        # Not the directory of ESP-IDF's C library component: it holds wrappers (assert.h, stdio.h,
        # sys/lock.h) that must be found before the C library's own headers, and the toolchain names those
        # with -isystem already. As a system directory the wrappers would come after them and never be read.
        if(NOT ours)
            list(APPEND system_dirs
                 "$<FILTER:$<TARGET_PROPERTY:${real},INTERFACE_INCLUDE_DIRECTORIES>,EXCLUDE,/(esp_libc|newlib)/platform_include$>")
        endif()
    endwhile()
    if(system_dirs)
        add_library(zb_system_headers_of_${target} INTERFACE)
        set_target_properties(zb_system_headers_of_${target} PROPERTIES
                              ZB_OURS TRUE
                              INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${system_dirs}")
        target_link_libraries(${target} PRIVATE zb_system_headers_of_${target})
    endif()
endfunction()

function(zb_warnings target)
    cmake_parse_arguments(PARSE_ARGV 1 arg "BASELINE" "" "")
    if(arg_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "zb_warnings(${target}): unknown arguments ${arg_UNPARSED_ARGUMENTS}")
    endif()
    # Ours whatever its state: a clean target must not take the headers of one that is not clean yet for foreign.
    set_target_properties(${target} PROPERTIES ZB_OURS TRUE)
    set(report FALSE)
    if(arg_BASELINE)
        if(NOT "$ENV{ZB_WARNINGS_REPORT}" STREQUAL "1")
            return()
        endif()
        set(report TRUE)
    endif()
    get_property(languages GLOBAL PROPERTY ENABLED_LANGUAGES)
    foreach(lang C CXX)
        if(NOT lang IN_LIST languages)
            continue()
        endif()
        zb_warning_flags(flags ${lang})
        if(report)
            list(APPEND flags -Wno-error)
        else()
            _zb_werror(werror ${lang})
            if(werror)
                list(APPEND flags -Werror)
                if(ESP_PLATFORM)
                    # ESP-IDF builds with -Werror and then takes these out again for every component.
                    list(APPEND flags -Werror=extra -Werror=unused-function -Werror=unused-variable
                         -Werror=unused-but-set-variable -Werror=deprecated-declarations)
                endif()
            elseif(ESP_PLATFORM)
                list(APPEND flags -Wno-error) # ESP-IDF builds every component with -Werror
            endif()
        endif()
        if(ESP_PLATFORM)
            # ESP-IDF v6.1.1 puts a directory on the include path that does not exist
            # (esp_hw_support/mspi/mspi_timing_tuning/port/esp32s3/include). The report has no location.
            list(APPEND flags -Wno-missing-include-dirs)
        endif()
        # For trying flags that are not in the lists: ZB_WARNINGS_EXTRA="-Wpadded -Winline" with ZB_WERROR=off.
        separate_arguments(extra UNIX_COMMAND "$ENV{ZB_WARNINGS_EXTRA}")
        list(APPEND flags ${extra})
        target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:${lang}>:${flags}>")
    endforeach()
    if(ESP_PLATFORM)
        # In front of ESP-IDF's C library wrappers, which cannot be system headers: idf_libc/README.md.
        target_include_directories(${target} BEFORE PRIVATE ${ZB_WARNINGS_DIR}/idf_libc)
    endif()
    cmake_language(EVAL CODE
                   "cmake_language(DEFER DIRECTORY [[${CMAKE_SOURCE_DIR}]] CALL _zb_foreign_headers_are_system [[${target}]])")
endfunction()
