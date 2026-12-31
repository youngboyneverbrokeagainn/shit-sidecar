cmake_minimum_required(VERSION 3.24)
project(shit_sidecar LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
    message(FATAL_ERROR "shit-sidecar host core currently targets Windows 11 x64.")
endif()

include(FetchContent)

# Official MIT-licensed FFmpeg NVIDIA Video Codec SDK headers (no CUDA Toolkit required;
# loads C:\Windows\System32\nvEncodeAPI64.dll dynamically at runtime).
FetchContent_Declare(
    nv_codec_headers
    GIT_REPOSITORY https://github.com/FFmpeg/nv-codec-headers.git
    GIT_TAG        n12.2.72.0
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(nv_codec_headers)

add_library(nvenc_headers INTERFACE)
target_include_directories(nvenc_headers INTERFACE
    "${nv_codec_headers_SOURCE_DIR}/include/ffnvcodec"
)

# ---------------- core/video: Zero-Copy D3D11 + RTX 4060 Direct NVENC + RTP ----------------
add_library(shit_sidecar_video STATIC
    core/video/d3d11_converter.h
    core/video/d3d11_converter.cpp
    core/video/nvenc_encoder.h
    core/video/nvenc_encoder.cpp
    core/video/rtp_packetizer.h
    core/video/rtp_packetizer.cpp
)

target_include_directories(shit_sidecar_video PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/core"
)

target_link_libraries(shit_sidecar_video PUBLIC
    nvenc_headers
    d3d11
    dxgi
    d3dcompiler
)

target_compile_definitions(shit_sidecar_video PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

if(MSVC)
    target_compile_options(shit_sidecar_video PRIVATE /W4 /permissive- /Zc:__cplusplus)
endif()

# ---------------- nvenc_bench: Microsecond Latency Profiler (60Hz & 120Hz) ----------------
add_executable(nvenc_bench
    core/video/nvenc_bench.cpp
)

target_link_libraries(nvenc_bench PRIVATE
    shit_sidecar_video
)

target_compile_definitions(nvenc_bench PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

if(MSVC)
    target_compile_options(nvenc_bench PRIVATE /W4 /permissive- /Zc:__cplusplus)
endif()

# ---------------- core/input: Native Windows Ink (Apple Pencil 2 + Multi-Touch) ----------------
add_library(shit_sidecar_input STATIC
    core/input/windows_ink_injector.h
    core/input/windows_ink_injector.cpp
)

target_include_directories(shit_sidecar_input PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/core"
)

target_link_libraries(shit_sidecar_input PUBLIC
    user32
)

target_compile_definitions(shit_sidecar_input PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

if(MSVC)
    target_compile_options(shit_sidecar_input PRIVATE /W4 /permissive- /Zc:__cplusplus)
endif()

# ---------------- core/protocol: OPACK, TLV8, Rapport Framing ----------------
add_library(shit_sidecar_protocol STATIC
    core/protocol/opack_tlv.h
    core/protocol/opack_tlv.cpp
)

target_include_directories(shit_sidecar_protocol PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/core"
)

if(MSVC)
    target_compile_options(shit_sidecar_protocol PRIVATE /W4 /permissive- /Zc:__cplusplus)
endif()

# ---------------- core_tests: Protocol + End-to-End NVENC -> RTP Tests ----------------
add_executable(core_tests
    core/tests/core_tests.cpp
)

target_link_libraries(core_tests PRIVATE
    shit_sidecar_video
    shit_sidecar_protocol
    shit_sidecar_input
)

target_compile_definitions(core_tests PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

if(MSVC)
    target_compile_options(core_tests PRIVATE /W4 /permissive- /Zc:__cplusplus)
endif()
