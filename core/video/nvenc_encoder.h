#pragma once

#include <d3d11.h>
#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

#include "nvEncodeAPI.h"

namespace sidecar::video {

enum class Codec {
    H264,
    HEVC,
};

struct EncoderConfig {
    uint32_t width = 2388;
    uint32_t height = 1668;
    uint32_t fps = 60;
    uint32_t bitrate_bps = 35'000'000;
    Codec codec = Codec::HEVC;
    bool intra_refresh = true;
};

struct EncodedFrame {
    std::vector<uint8_t> annexb_bytes;
    bool is_idr = false;
    uint32_t frame_idx = 0;
    double encode_ms = 0.0;
};

// Direct NVIDIA NVENC API (Ada Lovelace RTX 4060) ultra-low-latency zero-copy encoder.
// Dynamically loads C:\Windows\System32\nvEncodeAPI64.dll — zero CUDA Toolkit dependency.
class NvencEncoder {
public:
    NvencEncoder() = default;
    ~NvencEncoder();

    NvencEncoder(const NvencEncoder&) = delete;
    NvencEncoder& operator=(const NvencEncoder&) = delete;

    bool Initialize(
        ID3D11Device* d3d_device,
        ID3D11Texture2D* nv12_texture,
        const EncoderConfig& cfg,
        std::string& out_error);

    bool EncodeCurrentTexture(
        uint32_t frame_index,
        bool force_idr,
        EncodedFrame& out_frame,
        std::string& out_error);

    void Shutdown();

private:
    HMODULE nvenc_dll_ = nullptr;
    NV_ENCODE_API_FUNCTION_LIST api_{};
    void* encoder_ = nullptr;
    NV_ENC_REGISTERED_PTR registered_resource_ = nullptr;
    NV_ENC_OUTPUT_PTR bitstream_buffer_ = nullptr;
    EncoderConfig cfg_{};
};

}  // namespace sidecar::video
