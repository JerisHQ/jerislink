cmake_minimum_required(VERSION 3.20)
project(JerisLinkHostBoot LANGUAGES CXX RC)

# The host setup bootstrapper and the uninstall helper (review of #107,
# round 5, item 3); see jlboot.cpp. installer/build-setup.ps1 builds them:
#   cmake -S installer/bootstrap -B <dir> -A x64
#   cmake --build <dir> --config Release --target JerisLinkHostUninstall
# then, with the Inno Setup setup built (it carries the helper):
#   cmake -S installer/bootstrap -B <dir2> -A x64 -DJL_PAYLOAD=<inno setup.exe>
#   cmake --build <dir2> --config Release --target JerisLinkHostSetup
# JL_PAYLOAD_SHA256 (64 lowercase hex digits) replaces the payload's own
# SHA-256 as the one the setup checks (CI builds one that expects another).
#
# Static C runtime and no import but KERNEL32 and ADVAPI32; the manifest
# (administrator, no side-by-side DLL) comes from the .rc file, not the
# linker; DLLs the imports need come from System32 only
# (/DEPENDENTLOADFLAG:0x800, LOAD_LIBRARY_SEARCH_SYSTEM32).

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD_LIBRARIES "kernel32.lib advapi32.lib")

file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../../../../VERSION" JL_VERSION LIMIT_COUNT 1)
string(STRIP "${JL_VERSION}" JL_VERSION)
if(DEFINED JL_VERSION_OVERRIDE AND NOT JL_VERSION_OVERRIDE STREQUAL "")
    set(JL_VERSION "${JL_VERSION_OVERRIDE}")
endif()
if(NOT JL_VERSION MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)$")
    message(FATAL_ERROR "VERSION must be MAJOR.MINOR.PATCH, got '${JL_VERSION}'")
endif()
set(JL_VERSION_MAJOR "${CMAKE_MATCH_1}")
set(JL_VERSION_MINOR "${CMAKE_MATCH_2}")
set(JL_VERSION_PATCH "${CMAKE_MATCH_3}")

set(JL_MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/jlboot.manifest")
string(REPLACE "\\" "/" JL_MANIFEST "${JL_MANIFEST}")
set(JL_ICON "${CMAKE_CURRENT_SOURCE_DIR}/../../../windows-client/jerislink.ico")
if(EXISTS "${JL_ICON}")
    get_filename_component(JL_ICON "${JL_ICON}" ABSOLUTE)
    string(REPLACE "\\" "/" JL_ICON "${JL_ICON}")
    set(JL_ICON_LINE "1 ICON \"${JL_ICON}\"")
else()
    set(JL_ICON_LINE "")
endif()

# CI only: the run-folder hook in jlboot.cpp (TestHandoff), which hands the
# folder's path to a test before it is opened. Off unless asked for;
# build-setup.ps1 never turns it on.
option(JL_BOOT_TEST_HOOKS "CI only: build the run-folder test hook" OFF)

function(jl_boot target mode description)
    set(JL_DESCRIPTION "${description}")
    set(JL_ORIGINAL "${target}.exe")
    set(JL_PAYLOAD_LINE "")
    if(mode STREQUAL "SETUP")
        string(REPLACE "\\" "/" payload "${JL_PAYLOAD}")
        set(JL_PAYLOAD_LINE "101 RCDATA \"${payload}\"")
    endif()
    configure_file("${CMAKE_CURRENT_SOURCE_DIR}/jlboot.rc.in" "${CMAKE_CURRENT_BINARY_DIR}/${target}.rc" @ONLY)
    add_executable(${target} WIN32 jlboot.cpp "${CMAKE_CURRENT_BINARY_DIR}/${target}.rc")
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00
        WINVER=0x0A00 JL_BOOT_${mode}=1)
    target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:/W4;/sdl;/guard:cf>")
    target_link_options(${target} PRIVATE /MANIFEST:NO /DEPENDENTLOADFLAG:0x800 /GUARD:CF)
    if(JL_BOOT_TEST_HOOKS)
        target_compile_definitions(${target} PRIVATE JL_BOOT_TEST_HOOKS=1)
    endif()
endfunction()

jl_boot(JerisLinkHostUninstall UNINSTALL "JerisLink Host Uninstall")

if(DEFINED JL_PAYLOAD AND NOT JL_PAYLOAD STREQUAL "")
    if(NOT EXISTS "${JL_PAYLOAD}")
        message(FATAL_ERROR "JL_PAYLOAD: ${JL_PAYLOAD} is not there")
    endif()
    file(SHA256 "${JL_PAYLOAD}" JL_PAYLOAD_HASH)
    if(DEFINED JL_PAYLOAD_SHA256 AND NOT JL_PAYLOAD_SHA256 STREQUAL "")
        if(NOT JL_PAYLOAD_SHA256 MATCHES "^[0-9a-f]+$")
            message(FATAL_ERROR "JL_PAYLOAD_SHA256 must be 64 lowercase hex digits, got '${JL_PAYLOAD_SHA256}'")
        endif()
        string(LENGTH "${JL_PAYLOAD_SHA256}" n)
        if(NOT n EQUAL 64)
            message(FATAL_ERROR "JL_PAYLOAD_SHA256 must be 64 lowercase hex digits, got '${JL_PAYLOAD_SHA256}'")
        endif()
        message(STATUS "JerisLinkHostSetup: payload ${JL_PAYLOAD} (SHA-256 ${JL_PAYLOAD_HASH}), built to expect ${JL_PAYLOAD_SHA256}")
        set(JL_PAYLOAD_HASH "${JL_PAYLOAD_SHA256}")
    else()
        message(STATUS "JerisLinkHostSetup: payload ${JL_PAYLOAD} (SHA-256 ${JL_PAYLOAD_HASH})")
    endif()
    set(gen "${CMAKE_CURRENT_BINARY_DIR}/JerisLinkHostSetup")
    file(WRITE "${gen}/jlboot_payload.h.tmp"
        "// Written by CMakeLists.txt: the SHA-256 the setup it carries has to have.\n#pragma once\n#define JL_PAYLOAD_SHA256 L\"${JL_PAYLOAD_HASH}\"\n")
    configure_file("${gen}/jlboot_payload.h.tmp" "${gen}/jlboot_payload.h" COPYONLY)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${JL_PAYLOAD}")
    jl_boot(JerisLinkHostSetup SETUP "JerisLink Host Setup")
    target_include_directories(JerisLinkHostSetup PRIVATE "${gen}")
endif()
