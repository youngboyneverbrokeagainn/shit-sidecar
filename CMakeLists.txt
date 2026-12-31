cmake_minimum_required(VERSION 3.24)
project(shit_sidecar LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
    message(FATAL_ERROR "shit-sidecar host core currently targets Windows 11 x64.")
endif()

include(FetchContent)

# Official MIT-licensed FFmpeg NVIDIA Video Codec SDK headers (loads nvEncodeAPI64.dll at runtime)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/build/nv-codec-headers/include/ffnvcodec/nvEncodeAPI.h")
    set(NVENC_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/nv-codec-headers/include/ffnvcodec")
else()
    FetchContent_Declare(
        nv_codec_headers
        GIT_REPOSITORY https://github.com/FFmpeg/nv-codec-headers.git
        GIT_TAG        n12.2.72.0
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(nv_codec_headers)
    set(NVENC_INCLUDE_DIR "${nv_codec_headers_SOURCE_DIR}/include/ffnvcodec")
endif()

add_library(nvenc_headers INTERFACE)
target_include_directories(nvenc_headers INTERFACE "${NVENC_INCLUDE_DIR}")

# ---------------- third_party/monocypher (CC0 / BSD-2-Clause audited crypto) ----------------
add_library(shit_sidecar_monocypher STATIC
    third_party/monocypher/monocypher.c
    third_party/monocypher/monocypher-ed25519.c
)
target_include_directories(shit_sidecar_monocypher PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/monocypher"
)

# ---------------- core/video: Zero-Copy D3D11 + DXGI Capture + Direct NVENC + RTP ----------------
add_library(shit_sidecar_video STATIC
    core/video/d3d11_converter.h
    core/video/d3d11_converter.cpp
    core/video/dxgi_capture.h
    core/video/dxgi_capture.cpp
    core/video/nvenc_encoder.h
    core/video/nvenc_encoder.cpp
    core/video/rtp_packetizer.h
    core/video/rtp_packetizer.cpp
)
target_include_directories(shit_sidecar_video PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/core")
target_link_libraries(shit_sidecar_video PUBLIC nvenc_headers d3d11 dxgi d3dcompiler)
target_compile_definitions(shit_sidecar_video PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)

# ---------------- core/input: Native Windows Ink (Apple Pencil 2 + Multi-Touch) ----------------
add_library(shit_sidecar_input STATIC
    core/input/windows_ink_injector.h
    core/input/windows_ink_injector.cpp
)
target_include_directories(shit_sidecar_input PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/core")
target_link_libraries(shit_sidecar_input PUBLIC user32)
target_compile_definitions(shit_sidecar_input PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)

# ---------------- core/usb_ncm: User-Mode WinUSB Async CDC-NCM (NTB-16) ----------------
add_library(shit_sidecar_usb_ncm STATIC
    core/usb_ncm/winusb_ncm.h
    core/usb_ncm/winusb_ncm.cpp
)
target_include_directories(shit_sidecar_usb_ncm PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/core")
target_link_libraries(shit_sidecar_usb_ncm PUBLIC winusb setupapi advapi32)
target_compile_definitions(shit_sidecar_usb_ncm PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)

# ---------------- core/net: User-Space IPv6 Link-Local, NDP, mDNS, UDP & TCP ----------------
add_library(shit_sidecar_net STATIC
    core/net/ipv6_stack.h
    core/net/ipv6_stack.cpp
    core/net/tcp_client.h
    core/net/tcp_client.cpp
)
target_include_directories(shit_sidecar_net PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/core")
target_link_libraries(shit_sidecar_net PUBLIC shit_sidecar_usb_ncm)
target_compile_definitions(shit_sidecar_net PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)

# ---------------- core/protocol & core/crypto ----------------
add_library(shit_sidecar_protocol STATIC
    core/protocol/opack_tlv.h
    core/protocol/opack_tlv.cpp
    core/protocol/bplist.h
    core/protocol/bplist.cpp
    core/protocol/sidecar_session.h
    core/protocol/sidecar_session.cpp
    core/protocol/identity_store.h
    core/protocol/identity_store.cpp
    core/crypto/pair_verify.h
    core/crypto/pair_verify.cpp
    core/crypto/srtp_cipher.h
    core/crypto/srtp_cipher.cpp
)
target_include_directories(shit_sidecar_protocol PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/core")
target_link_libraries(shit_sidecar_protocol PUBLIC
    shit_sidecar_monocypher
    shit_sidecar_input
    bcrypt
    crypt32
)
target_compile_definitions(shit_sidecar_protocol PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)

# ---------------- Executables ----------------
add_executable(nvenc_bench core/video/nvenc_bench.cpp)
target_link_libraries(nvenc_bench PRIVATE shit_sidecar_video)
target_compile_definitions(nvenc_bench PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)

add_executable(core_tests core/tests/core_tests.cpp)
target_link_libraries(core_tests PRIVATE
    shit_sidecar_video
    shit_sidecar_protocol
    shit_sidecar_usb_ncm
    shit_sidecar_net
    shit_sidecar_input
)
target_compile_definitions(core_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)

add_executable(live_pipeline_bench app/live_pipeline_bench.cpp)
target_link_libraries(live_pipeline_bench PRIVATE
    shit_sidecar_video
    shit_sidecar_protocol
    shit_sidecar_usb_ncm
    shit_sidecar_net
)
target_compile_definitions(live_pipeline_bench PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)

add_executable(ncm_probe_cpp app/ncm_probe_cpp.cpp)
target_link_libraries(ncm_probe_cpp PRIVATE
    shit_sidecar_usb_ncm
    shit_sidecar_net
    shit_sidecar_protocol
)
target_compile_definitions(ncm_probe_cpp PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)

add_executable(sidecar_host app/sidecar_host.cpp)
target_link_libraries(sidecar_host PRIVATE
    shit_sidecar_video
    shit_sidecar_protocol
    shit_sidecar_usb_ncm
    shit_sidecar_net
    shit_sidecar_input
)
target_compile_definitions(sidecar_host PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)

if(MSVC)
    foreach(tgt shit_sidecar_video shit_sidecar_input shit_sidecar_usb_ncm shit_sidecar_net
                shit_sidecar_protocol nvenc_bench core_tests live_pipeline_bench ncm_probe_cpp sidecar_host)
        target_compile_options(${tgt} PRIVATE /W4 /permissive- /Zc:__cplusplus)
    endforeach()
endif()
