#pragma once

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>

namespace sidecar::video {

using Microsoft::WRL::ComPtr;

// Live Windows desktop frame capture via DXGI Desktop Duplication (IDXGIOutputDuplication).
// Handles both single-GPU zero-copy (same adapter as NVENC) and dual-GPU Optimus laptops
// (where the laptop display output is wired to the iGPU while encoding runs on RTX 4060).
class DxgiDesktopCapture {
public:
    DxgiDesktopCapture() = default;
    ~DxgiDesktopCapture() = default;

    bool Initialize(ID3D11Device* nvenc_device, ID3D11DeviceContext* nvenc_ctx, std::string& out_error);

    // Captures the next desktop frame (or returns `got_new_frame=false` on timeout if desktop is static)
    // and makes it available as an SRV on `nvenc_device`.
    bool CaptureFrame(
        uint32_t timeout_ms,
        bool& got_new_frame,
        ID3D11ShaderResourceView** out_srv,
        std::string& out_error);

    uint32_t DesktopWidth() const { return desktop_w_; }
    uint32_t DesktopHeight() const { return desktop_h_; }
    bool IsZeroCopySameAdapter() const { return same_adapter_; }
    const std::string& OutputAdapterName() const { return output_adapter_name_; }

private:
    ID3D11Device* nvenc_device_ = nullptr;
    ID3D11DeviceContext* nvenc_ctx_ = nullptr;

    bool same_adapter_ = false;
    uint32_t desktop_w_ = 0;
    uint32_t desktop_h_ = 0;
    std::string output_adapter_name_;

    // Capture device (same as nvenc_device_ when on NVIDIA output; iGPU device on Optimus)
    ComPtr<ID3D11Device> cap_device_;
    ComPtr<ID3D11DeviceContext> cap_ctx_;
    ComPtr<IDXGIOutputDuplication> duplication_;

    // Staging bridge used only on Optimus cross-adapter laptops
    ComPtr<ID3D11Texture2D> cap_staging_;
    // Destination BGRA texture on nvenc_device_
    ComPtr<ID3D11Texture2D> nvenc_bgra_;
    ComPtr<ID3D11ShaderResourceView> nvenc_bgra_srv_;
};

}  // namespace sidecar::video
