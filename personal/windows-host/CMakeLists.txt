cmake_minimum_required(VERSION 3.20)
project(JerisLinkHost LANGUAGES C CXX)

# JerisLink Windows host, phases H1 (screen capture, MF software H.264, MR02),
# H2 (SendInput keyboard and mouse, cursor shape, HOST_INFO), H3 (the
# connection password, UDP tags, the connection settings window), H4
# (WASAPI loopback audio, Opus, MRA1 v2) and H5 (clipboard text and files,
# Send to).
# Dev builds are unsigned (design doc D14, 2026-11-27).

# Static C runtime (/MT), like the viewer: JerisLinkHost.exe starts on a PC
# without the Visual C++ Redistributable (#95). CI checks the imports with
# dumpbin (.github/scripts/check-no-dynamic-crt.ps1). Set before any target so
# the vendored opus library uses the same runtime.
option(JERISLINK_STATIC_CRT "Link the MSVC runtime statically (/MT)" ON)
if(JERISLINK_STATIC_CRT)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../../VERSION" JERISLINK_VERSION LIMIT_COUNT 1)
string(STRIP "${JERISLINK_VERSION}" JERISLINK_VERSION)
if(NOT JERISLINK_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    message(FATAL_ERROR "VERSION must be MAJOR.MINOR.PATCH, got '${JERISLINK_VERSION}'")
endif()
message(STATUS "JerisLink host version ${JERISLINK_VERSION}-h5dev")

set(JERISLINK_HOST_DEFS UNICODE _UNICODE NOMINMAX _CRT_SECURE_NO_WARNINGS
    _WIN32_WINNT=0x0A00 WINVER=0x0A00 JERISLINK_VERSION_STRING="${JERISLINK_VERSION}-h5dev")
set(JERISLINK_HOST_LIBS ws2_32 ole32 oleaut32 mfplat mfuuid wmcodecdspuuid d3d11 dxgi user32 gdi32 uuid
    bcrypt crypt32 normaliz advapi32 iphlpapi shell32 dwmapi avrt shlwapi wtsapi32 userenv)

# H4: libopus (BSD-3-Clause), the same vendored copy and build as the
# viewer's (../windows-client/CMakeLists.txt): the portable float C sources.
set(OPUS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/opus")
file(GLOB OPUS_SOURCES CONFIGURE_DEPENDS
    "${OPUS_DIR}/celt/*.c" "${OPUS_DIR}/silk/*.c" "${OPUS_DIR}/silk/float/*.c" "${OPUS_DIR}/src/*.c")
add_library(opus STATIC ${OPUS_SOURCES})
target_compile_definitions(opus PRIVATE OPUS_BUILD USE_ALLOCA HAVE_LRINTF HAVE_LRINT)
target_include_directories(opus PRIVATE "${OPUS_DIR}" "${OPUS_DIR}/celt" "${OPUS_DIR}/silk" "${OPUS_DIR}/silk/float"
                                        "${OPUS_DIR}/src"
                                PUBLIC "${OPUS_DIR}/include")
if(MSVC)
    target_compile_options(opus PRIVATE /w)
endif()

# H5: clipboard files and Send to, every file action through one user
# context and the no-follow primitives (host_fs_win.cpp).
set(JERISLINK_HOST_H5_SOURCES host_files_win.cpp host_fs_win.cpp host_user_context.cpp ../windows-client/send_to_win.cpp)

add_executable(JerisLinkHost host_main.cpp capture.cpp encoder_mf.cpp input_win.cpp settings_window.cpp
    audio_wasapi.cpp host_service_win.cpp ${JERISLINK_HOST_H5_SOURCES})
target_compile_definitions(JerisLinkHost PRIVATE ${JERISLINK_HOST_DEFS})
target_link_libraries(JerisLinkHost PRIVATE ${JERISLINK_HOST_LIBS} opus)

# Wire formats against the viewer's own parsers (video, HOST_INFO, keymap,
# H4: MRA1 and its jitter buffer, which decodes the Opus), input decoding
# and pointer mapping, colour values, and an encoder loopback through the
# real MF software encoder. Nothing here injects input or opens a device.
add_executable(JerisLinkHostTest host_test.cpp encoder_mf.cpp)
target_compile_definitions(JerisLinkHostTest PRIVATE ${JERISLINK_HOST_DEFS})
target_link_libraries(JerisLinkHostTest PRIVATE ${JERISLINK_HOST_LIBS} opus)

# H3: the password exchange, lockout, blacklist, session takeover and UDP
# tags against personal/protocol/auth_vectors.json and the viewer's own
# client code over loopback, CNG against the portable HMAC, and the
# registry store under HKCU (nothing under HKLM is touched).
add_executable(JerisLinkHostAuthTest auth_test.cpp)
target_compile_definitions(JerisLinkHostAuthTest PRIVATE ${JERISLINK_HOST_DEFS})
target_link_libraries(JerisLinkHostAuthTest PRIVATE ${JERISLINK_HOST_LIBS})

# H5: uploads (paste, send), the Explorer copy announce and Send to pushes
# against an in-memory disk, then the real disk in a fresh folder under
# %TEMP%: junctions refused or skipped, never walked through; nothing
# written over an existing name; "name (2).ext" on a clash; a swapped file
# not served; Mark of the Web on landed files. With the host's own user
# context (never the process token): a folder only administrators may
# write into is refused, staging is removed only through its own handle
# and a ledger line the host signed, a hard-linked ledger is refused, a
# send folder swapped before it is shown is not shown, a junction anywhere
# on a copied path is refused, the Send to pipe checks both ends. Elevated,
# it makes the host's ledger key under HKLM\SOFTWARE\JerisLinkHost\Ledger
# when there is none. The clipboard and Explorer are injected: the real
# clipboard is touched only by "--clipboard" and a window opened only by
# "--reveal", run by hand.
add_executable(JerisLinkHostFileTest host_file_test.cpp ${JERISLINK_HOST_H5_SOURCES})
target_compile_definitions(JerisLinkHostFileTest PRIVATE ${JERISLINK_HOST_DEFS})
target_link_libraries(JerisLinkHostFileTest PRIVATE ${JERISLINK_HOST_LIBS})

# #99: DDA on a rotated output. The rotation read from DXGI, the turned
# picture in all four orientations against a fake scan-out, the pointer on
# it, and a rotation mid-session (ACCESS_LOST, reopen, the new size
# followed, same session). Portable: no screen is captured.
add_executable(JerisLinkHostRotationTest capture_rotation_test.cpp)
target_compile_definitions(JerisLinkHostRotationTest PRIVATE ${JERISLINK_HOST_DEFS})

# H7b: DDA on a thread moved to the input desktop. Prints, per desktop
# access mask, whether DuplicateOutput works on a thread set to the input
# desktop opened with it, then checks the capture thread's own follow path
# (desktop_gate_win.hpp). The runner's own desktop: one duplication opened
# and released per mask, nothing captured, no input sent.
add_executable(JerisLinkHostDesktopTest desktop_access_test.cpp)
target_compile_definitions(JerisLinkHostDesktopTest PRIVATE ${JERISLINK_HOST_DEFS})
target_link_libraries(JerisLinkHostDesktopTest PRIVATE ${JERISLINK_HOST_LIBS})

# CI only (#107 hand test of 2026-12-14): the viewer's own AUTH and
# VIDEO_CONFIG (../windows-client/control_channel.hpp) against the service's
# agent on the lock screen, then FRAME_SHOWN and a key, or the same as a
# viewer from before H7b. Built as the viewer's own tests build that header.
add_executable(JerisLinkHostViewerProbe viewer_probe_ci.cpp)
target_compile_definitions(JerisLinkHostViewerProbe PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
target_link_libraries(JerisLinkHostViewerProbe PRIVATE ws2_32 bcrypt crypt32 normaliz)

if(MSVC)
    target_compile_options(JerisLinkHost PRIVATE /W3 /utf-8)
    target_compile_options(JerisLinkHostRotationTest PRIVATE /W3 /utf-8)
    target_compile_options(JerisLinkHostTest PRIVATE /W3 /utf-8)
    target_compile_options(JerisLinkHostAuthTest PRIVATE /W3 /utf-8)
    target_compile_options(JerisLinkHostFileTest PRIVATE /W3 /utf-8)
    target_compile_options(JerisLinkHostDesktopTest PRIVATE /W3 /utf-8)
    target_compile_options(JerisLinkHostViewerProbe PRIVATE /W3 /utf-8)
endif()
