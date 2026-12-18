cmake_minimum_required(VERSION 3.20)
# The shared core: the viewer code that has no UI and no OS-specific video or
# input, built and tested on its own so the same sources can serve the
# Windows viewer and the Mac viewer. CI (.github/workflows/core.yml) runs it
# on Windows and macOS and compares the auth transcript of both.
project(JerislinkCore LANGUAGES CXX)

if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Threads REQUIRED)
enable_testing()

set(JERISLINK_VIEWER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../windows-client")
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
add_executable(JerislinkConnAuthTest "${JERISLINK_VIEWER_DIR}/conn_auth_test.cpp")
jerislink_core_target(JerislinkConnAuthTest)
add_test(NAME conn_auth
         COMMAND JerislinkConnAuthTest "${JERISLINK_PROTOCOL_DIR}/auth_vectors.json" "${CMAKE_BINARY_DIR}/auth-transcript.txt")

# Platform calls the behaviour tests cannot see: compat_calls_test.cpp swaps
# one OS call for a recording stand-in (CNG random bytes on Windows; close()
# and SIGPIPE on macOS).
add_executable(JerislinkCompatCallsTest compat_calls_test.cpp)
jerislink_core_target(JerislinkCompatCallsTest)
add_test(NAME compat_calls COMMAND JerislinkCompatCallsTest)
