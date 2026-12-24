cmake_minimum_required(VERSION 3.20)
# The shared core: the viewer code that has no UI and no OS-specific video or
# input, built and tested on its own so the same sources serve the Windows
# viewer (../windows-client), the Windows host (../windows-host) and the Mac
# viewer (Package.swift here: the CJerisLinkCore C facade for Swift). CI
# (.github/workflows/core.yml) runs it on Windows and macOS and compares the
# auth transcript of both.
project(JerislinkCore LANGUAGES C CXX)

if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

find_package(Threads REQUIRED)
enable_testing()

set(JERISLINK_PROTOCOL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../protocol")

# Platform libraries of the core: Winsock, CNG, DPAPI and NormalizeString on
# Windows; CoreFoundation (CFStringNormalize) on macOS, where sockets and
# CommonCrypto are in libSystem.
function(jerislink_core_target target)
    target_link_libraries(${target} PRIVATE Threads::Threads)
    if(WIN32)
        target_compile_definitions(${target} PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
        target_link_libraries(${target} PRIVATE ws2_32 bcrypt crypt32 normaliz)
    elseif(APPLE)
        target_link_libraries(${target} PRIVATE "-framework CoreFoundation")
    endif()
endfunction()

# Connection password: the shared vectors, NFC, the AUTH exchange against a
# loopback fake host and the UDP tags (conn_auth.hpp, udp_tag.hpp). The second
# argument is the transcript CI compares across platforms.
add_executable(JerislinkConnAuthTest conn_auth_test.cpp)
jerislink_core_target(JerislinkConnAuthTest)
add_test(NAME conn_auth
         COMMAND JerislinkConnAuthTest "${JERISLINK_PROTOCOL_DIR}/auth_vectors.json" "${CMAKE_BINARY_DIR}/auth-transcript.txt")

# Platform calls the behaviour tests cannot see: compat_calls_test.cpp swaps
# one OS call for a recording stand-in (CNG random bytes on Windows; close()
# and SIGPIPE on macOS).
add_executable(JerislinkCompatCallsTest compat_calls_test.cpp)
jerislink_core_target(JerislinkCompatCallsTest)
add_test(NAME compat_calls COMMAND JerislinkCompatCallsTest)

# The session transport (session_socket.hpp: bound connect, MRC1 framing),
# the socket calls the control channel makes through net_compat.hpp, and the
# SHA-256 a file upload is hashed with.
add_executable(JerislinkSessionSocketTest session_socket_test.cpp)
jerislink_core_target(JerislinkSessionSocketTest)
add_test(NAME session_socket COMMAND JerislinkSessionSocketTest)

# Control channel (control_channel.hpp): reconnect and AUTH off the UI
# thread, queued input, the read-only view, HOST_INFO, liveness and frame
# shown, against loopback fake hosts. About three minutes.
add_executable(JerislinkControlReconnectTest control_reconnect_test.cpp)
jerislink_core_target(JerislinkControlReconnectTest)
add_test(NAME control_reconnect COMMAND JerislinkControlReconnectTest)
set_tests_properties(control_reconnect PROPERTIES TIMEOUT 600)

# Clipboard text sync (clipboard_channel.cpp) with an in-memory clipboard in
# place of the OS one.
add_executable(JerislinkClipboardChannelTest
    clipboard_channel_test.cpp
    clipboard_channel.cpp)
jerislink_core_target(JerislinkClipboardChannelTest)
add_test(NAME clipboard_channel COMMAND JerislinkClipboardChannelTest)

# File transfer wire format and the upload rules (file_proto.hpp,
# file_upload.hpp). The file system side of file sessions stays per platform.
add_executable(JerislinkFileProtoTest file_proto_test.cpp)
jerislink_core_target(JerislinkFileProtoTest)
add_test(NAME file_proto COMMAND JerislinkFileProtoTest)
add_executable(JerislinkFileUploadTest file_upload_test.cpp)
jerislink_core_target(JerislinkFileUploadTest)
add_test(NAME file_upload COMMAND JerislinkFileUploadTest)

# Video receive and present logic (video_receiver.hpp: frame assembly, NACK,
# keyframe requests, ABR reports; present_scheduler.hpp, present_confirm.hpp;
# av_sync.hpp; h264_nal_summary.hpp), input (keymap.hpp, key_holdback.hpp,
# mouse_buttons.hpp, picture_fit.hpp) and UI state (ui_overlay.hpp,
# auth_ui.hpp). Pure logic, so it runs the same on both platforms.
foreach(name IN ITEMS video_receiver av_sync present_confirm h264_nal_summary
                      keymap mouse_buttons picture_fit ui_overlay auth_ui)
    add_executable(JerislinkCore_${name}_test ${name}_test.cpp)
    jerislink_core_target(JerislinkCore_${name}_test)
    add_test(NAME ${name} COMMAND JerislinkCore_${name}_test)
endforeach()

# The plain C facade the Mac viewer imports from Swift (Package.swift,
# Sources/CJerisLinkCore). facade_test.c is C, so building it proves the
# header has no C++ in it; it checks the facade against the shared vectors
# on both platforms. The Swift side (swift test) runs in core.yml on macOS.
add_executable(JerislinkCoreFacadeTest facade_test.c Sources/CJerisLinkCore/jerislink_core.cpp)
target_include_directories(JerislinkCoreFacadeTest PRIVATE Sources/CJerisLinkCore/include)
jerislink_core_target(JerislinkCoreFacadeTest)
add_test(NAME facade COMMAND JerislinkCoreFacadeTest "${JERISLINK_PROTOCOL_DIR}/auth_vectors.json")

# The facade's password copies are wiped on every path out, std::bad_alloc
# included. The test replaces operator new and delete in its own binary to
# fail each allocation of a facade call in turn and to look for the password
# in every block freed on the way out.
add_executable(JerislinkCoreFacadeWipeTest facade_wipe_test.cpp Sources/CJerisLinkCore/jerislink_core.cpp)
target_include_directories(JerislinkCoreFacadeWipeTest PRIVATE Sources/CJerisLinkCore/include)
jerislink_core_target(JerislinkCoreFacadeWipeTest)
add_test(NAME facade_wipe COMMAND JerislinkCoreFacadeWipeTest)
