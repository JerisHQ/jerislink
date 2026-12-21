cmake_minimum_required(VERSION 3.20)
project(Jerislink LANGUAGES C CXX RC)

# Every Windows build (zip, Inno Setup installer, MSIX) links the C runtime
# statically (/MT), so the exe and JerisLinkSendTo.dll start on a PC without
# the Visual C++ Redistributable and the MSIX needs no VCLibs framework
# dependency (#95). CI checks the imports with dumpbin
# (.github/scripts/check-no-dynamic-crt.ps1). -DJERISLINK_STATIC_CRT=OFF gives
# the dynamic runtime (/MD) for local experiments only.
option(JERISLINK_STATIC_CRT "Link the MSVC runtime statically (/MT)" ON)
if(JERISLINK_STATIC_CRT)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Single source of the version: VERSION at the repository root.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../../VERSION" JERISLINK_VERSION LIMIT_COUNT 1)
string(STRIP "${JERISLINK_VERSION}" JERISLINK_VERSION)
if(NOT JERISLINK_VERSION MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)$")
    message(FATAL_ERROR "VERSION must be MAJOR.MINOR.PATCH, got '${JERISLINK_VERSION}'")
endif()
set(JERISLINK_VERSION_MAJOR ${CMAKE_MATCH_1})
set(JERISLINK_VERSION_MINOR ${CMAKE_MATCH_2})
set(JERISLINK_VERSION_PATCH ${CMAKE_MATCH_3})
# Build id shown in the viewer: "<version> · <short sha>", "dev" without git.
set(JERISLINK_GIT_SHA "dev")
find_package(Git QUIET)
if(GIT_FOUND)
    execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --short=7 HEAD
                    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                    OUTPUT_VARIABLE JERISLINK_GIT_SHA_OUT
                    RESULT_VARIABLE JERISLINK_GIT_SHA_RC
                    OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(JERISLINK_GIT_SHA_RC EQUAL 0 AND JERISLINK_GIT_SHA_OUT MATCHES "^[0-9a-f]+$")
        set(JERISLINK_GIT_SHA "${JERISLINK_GIT_SHA_OUT}")
    endif()
endif()
configure_file(version.h.in ${CMAKE_CURRENT_BINARY_DIR}/version.h @ONLY)
configure_file(jerislink.manifest.in ${CMAKE_CURRENT_BINARY_DIR}/jerislink.manifest @ONLY)
configure_file(setup.manifest.in ${CMAKE_CURRENT_BINARY_DIR}/setup.manifest @ONLY)
message(STATUS "JerisLink version ${JERISLINK_VERSION} build ${JERISLINK_GIT_SHA}")

# libopus (BSD-3-Clause), vendored at a pinned release by
# ../third_party/update-opus.sh: the portable float C sources only.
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

set(JERISLINK_LIBS ws2_32 ole32 mfplat mf mfuuid wmcodecdspuuid user32 gdi32 iphlpapi dwmapi d3d11 dxgi advapi32 avrt bcrypt crypt32 normaliz shell32 oleaut32 shlwapi uuid)

add_executable(Jerislink WIN32 viewer.cpp clipboard_channel.cpp clipboard_win.cpp file_session.cpp file_pull.cpp file_push_win.cpp send_to_win.cpp hardware_video_pipeline.cpp video_decoder_factory.cpp jerislink.rc)
target_compile_definitions(Jerislink PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(Jerislink PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(Jerislink PRIVATE ${JERISLINK_LIBS} opus comctl32)
if(MSVC)
    target_link_options(Jerislink PRIVATE "/MANIFEST:EMBED" "/MANIFESTINPUT:${CMAKE_CURRENT_BINARY_DIR}/jerislink.manifest")
endif()

# CI-only: the real settings / volume dialogs rendered to BMP for review.
# Not installed or packaged.
add_executable(JerislinkUiSnapshot WIN32 EXCLUDE_FROM_ALL viewer.cpp clipboard_channel.cpp clipboard_win.cpp file_session.cpp file_pull.cpp file_push_win.cpp send_to_win.cpp hardware_video_pipeline.cpp video_decoder_factory.cpp jerislink.rc)
target_compile_definitions(JerislinkUiSnapshot PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX JERISLINK_UI_SNAPSHOT)
target_include_directories(JerislinkUiSnapshot PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(JerislinkUiSnapshot PRIVATE ${JERISLINK_LIBS} opus comctl32)
if(MSVC)
    target_link_options(JerislinkUiSnapshot PRIVATE "/MANIFEST:EMBED" "/MANIFESTINPUT:${CMAKE_CURRENT_BINARY_DIR}/jerislink.manifest")
endif()

configure_file(setup.rc.in ${CMAKE_CURRENT_BINARY_DIR}/setup.generated.rc @ONLY)
add_executable(JerislinkSetup WIN32 setup_gui.cpp ${CMAKE_CURRENT_BINARY_DIR}/setup.generated.rc)
target_compile_definitions(JerislinkSetup PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(JerislinkSetup PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(JerislinkSetup PRIVATE ole32 shell32 advapi32 user32 gdi32 dwmapi)
if(MSVC)
    target_link_options(JerislinkSetup PRIVATE "/MANIFEST:EMBED" "/MANIFESTINPUT:${CMAKE_CURRENT_BINARY_DIR}/setup.manifest")
endif()

# Microsoft Store (MSIX) build only: Explorer's "Send to JerisLink" command
# (IExplorerCommand), loaded by the package's COM surrogate. See send_to_shell.cpp
# and msix/AppxManifest.xml.in. The installer build uses a SendTo shortcut instead.
add_library(JerisLinkSendTo SHARED send_to_shell.cpp send_to_shell.def)
target_compile_definitions(JerisLinkSendTo PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(JerisLinkSendTo PRIVATE ole32 shell32 shlwapi user32 uuid)

option(JERISLINK_BUILD_DIAGNOSTICS "Build decoder/control diagnostic probes" OFF)
if(JERISLINK_BUILD_DIAGNOSTICS)
    add_executable(JerislinkDecodeProbe decoder_probe.cpp)
    target_compile_definitions(JerislinkDecodeProbe PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(JerislinkDecodeProbe PRIVATE ${JERISLINK_LIBS})

    add_executable(JerislinkControlProbe control_client.cpp)
    target_compile_definitions(JerislinkControlProbe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(JerislinkControlProbe PRIVATE ws2_32)
endif()

# Console unit test for the launch-config rules (viewer_options.hpp).
add_executable(JerislinkOptionsTest viewer_options_test.cpp)

# Console unit test for the MR02 receive / NACK logic (video_receiver.hpp).
add_executable(JerislinkReceiverTest video_receiver_test.cpp)

# Console test for the receive-loop wait set and timer period (loop_wait.hpp).
add_executable(JerislinkLoopWaitTest loop_wait_test.cpp)
target_compile_definitions(JerislinkLoopWaitTest PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
# Console test for the async, size-capped viewer logger (viewer_log.hpp).
add_executable(JerislinkLogTest viewer_log_test.cpp)
target_compile_definitions(JerislinkLogTest PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)

# Console test: every mouse button down sent to the host gets one up (mouse_buttons.hpp).
add_executable(JerislinkMouseButtonsTest mouse_buttons_test.cpp)

# Console unit test for the MRA1 audio jitter buffer (audio_jitter.hpp).
add_executable(JerislinkAudioTest audio_jitter_test.cpp)
target_link_libraries(JerislinkAudioTest PRIVATE opus)

# Console unit test for the A/V sync controller (av_sync.hpp).
add_executable(JerislinkAvSyncTest av_sync_test.cpp)

# Console unit test for the in-session overlay maths (ui_overlay.hpp).
add_executable(JerislinkOverlayTest ui_overlay_test.cpp)

# Console unit test for the H.264 slice / NAL summary and its log budget (h264_nal_summary.hpp).
add_executable(JerislinkNalSummaryTest h264_nal_summary_test.cpp)

# Console unit test for the CPU (GDI) presenter frame: layout and NV12 -> BGRA (cpu_frame.hpp).
add_executable(JerislinkCpuFrameTest cpu_frame_test.cpp)

# Console unit test for how the CPU (GDI) presenter scales the picture (picture_fit.hpp).
add_executable(JerislinkPictureFitTest picture_fit_test.cpp)

# Console unit test for the CPU presenter's area-average scaler (picture_scale.hpp): weights, accuracy, SSE2 = scalar, 1-pixel strokes.
add_executable(JerislinkPictureScaleTest picture_scale_test.cpp)

# Console test for the --fullscreen-proto window rules on real windows (fullscreen_proto.hpp): a fit never raises or activates the viewer, a display or DPI change while minimized is fitted on restore, a failed fit puts the window back, tearing and the log follow the mode really in use.
add_executable(JerislinkFullscreenProtoTest fullscreen_proto_test.cpp)
target_compile_definitions(JerislinkFullscreenProtoTest PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(JerislinkFullscreenProtoTest PRIVATE user32)

# Console unit test for which presented frame DXGI frame statistics confirm, for FRAME_SHOWN (present_confirm.hpp).
add_executable(JerislinkPresentConfirmTest present_confirm_test.cpp)

# Console golden test for the Windows -> Mac key mapping (keymap.hpp).
add_executable(JerislinkKeymapTest keymap_test.cpp)

# Console tests for the file transfer wire and received-path rules (file_proto.hpp, file_path_safety.hpp).
add_executable(JerislinkFileProtoTest file_proto_test.cpp)
add_executable(JerislinkFilePathTest file_path_safety_test.cpp)
target_compile_definitions(JerislinkFilePathTest PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(JerislinkFilePathTest PRIVATE normaliz)

# Console test for the Windows -> Mac paste hold, pacer, chip and disconnect confirm (file_upload.hpp).
add_executable(JerislinkFileUploadTest file_upload_test.cpp)

# Console test for the F4 Files panel: texts, buttons, layout, keys (file_panel.hpp).
add_executable(JerislinkFilePanelTest file_panel_test.cpp)

# Console test for the Mac -> Windows paste manifest checks and pull buffer (file_pull.hpp).
add_executable(JerislinkFilePullTest file_pull_test.cpp)
target_compile_definitions(JerislinkFilePullTest PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(JerislinkFilePullTest PRIVATE normaliz user32)

# Windows test for Mark of the Web on Mac -> Windows paste (F3 r2): zone helpers and an end-to-end shell paste.
add_executable(JerislinkFileZoneTest file_zone_test.cpp file_pull.cpp)
target_compile_definitions(JerislinkFileZoneTest PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(JerislinkFileZoneTest PRIVATE ole32 oleaut32 shell32 shlwapi bcrypt uuid normaliz user32)

# Test for F5b Mac "Send to JerisLink" pushes: checks, request window, hash, endings (file_push.hpp),
# and on Windows the real Downloads\JerisLink writer in a temp folder (file_push_win.cpp).
add_executable(JerislinkFilePushTest file_push_test.cpp file_push_win.cpp file_pull.cpp)
target_compile_definitions(JerislinkFilePushTest PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(JerislinkFilePushTest PRIVATE ole32 oleaut32 shell32 shlwapi bcrypt uuid normaliz user32)

# Console test for F5a Send to JerisLink: arguments, decision, texts and pipe bytes (send_to.hpp).
add_executable(JerislinkSendToTest send_to_test.cpp)

# Windows test for the F5a Send to named pipe: real server and client (send_to_win.cpp).
add_executable(JerislinkSendToPipeTest send_to_pipe_test.cpp send_to_win.cpp)
target_compile_definitions(JerislinkSendToPipeTest PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(JerislinkSendToPipeTest PRIVATE advapi32 user32 shell32)

# Windows test for the Store build's Explorer command (JerisLinkSendTo.dll): COM
# factory, title, icon, state, and Invoke starting Jerislink.exe --send-to.
add_executable(JerislinkSendToShellTest send_to_shell_test.cpp)
target_compile_definitions(JerislinkSendToShellTest PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(JerislinkSendToShellTest PRIVATE ole32 shell32 user32 uuid)
add_dependencies(JerislinkSendToShellTest JerisLinkSendTo)

# Console test for the connection password: shared vectors, DPAPI copy and the
# AUTH exchange against a loopback fake host (conn_auth.hpp).
add_executable(JerislinkConnAuthTest conn_auth_test.cpp)
target_compile_definitions(JerislinkConnAuthTest PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(JerislinkConnAuthTest PRIVATE ws2_32 bcrypt crypt32 normaliz)

# Console test for the launch screen password answers (auth_ui.hpp).
add_executable(JerislinkAuthUiTest auth_ui_test.cpp)
target_compile_definitions(JerislinkAuthUiTest PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(JerislinkAuthUiTest PRIVATE ws2_32 bcrypt crypt32 normaliz)

# Console test: control channel reconnect and AUTH off the UI thread, events
# queued in order, Locked from a background reconnect (control_channel.hpp).
add_executable(JerislinkControlReconnectTest control_reconnect_test.cpp)
target_compile_definitions(JerislinkControlReconnectTest PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(JerislinkControlReconnectTest PRIVATE ws2_32 bcrypt crypt32 normaliz)

# Windows loopback test for #99 (review of #100 r2, item 2): the real viewer
# (Jerislink.exe, CPU decode) against a fake host on 127.0.0.1 that sends real
# H.264 (the host's Media Foundation encoder and MR02 packetizer) turning from
# 1280x720 to 720x1280 on one connection: the picture drawn, where a click
# lands, and no reconnect. CI passes it the Jerislink.exe it built.
add_executable(JerislinkRotationLoopbackTest rotation_loopback_test.cpp ../windows-host/encoder_mf.cpp)
# The host defines (no WIN32_LEAN_AND_MEAN): encoder_mf.cpp is built as the host builds it.
target_compile_definitions(JerislinkRotationLoopbackTest PRIVATE UNICODE _UNICODE NOMINMAX
    _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0A00 WINVER=0x0A00)
target_link_libraries(JerislinkRotationLoopbackTest PRIVATE ${JERISLINK_LIBS})

# Windows bench for the CPU presenter drawing the picture smaller (review of
# #106 r5, item 3): each --cpu-scale mode of the real viewer against the
# loopback fake host sending real H.264 1920x1080 at 60 fps; painted fps,
# input latency, paint and scale times, and the 1-pixel '+' kept. Timings
# are printed, not checked. CI passes it the Jerislink.exe it built.
add_executable(JerislinkCpuScaleBench cpu_scale_bench.cpp ../windows-host/encoder_mf.cpp)
target_compile_definitions(JerislinkCpuScaleBench PRIVATE UNICODE _UNICODE NOMINMAX
    _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0A00 WINVER=0x0A00)
target_link_libraries(JerislinkCpuScaleBench PRIVATE ${JERISLINK_LIBS})
