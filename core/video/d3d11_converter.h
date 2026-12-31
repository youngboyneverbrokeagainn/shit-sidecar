#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>

namespace sidecar::video {

using Microsoft::WRL::ComPtr;

// Manages a dedicated D3D11 device pinned to the NVIDIA RTX GPU (VendorId 0x10DE)
// and provides a zero-copy GPU Compute Shader pipeline: BGRA8 -> NV12 (BT.709).
class D3D11Converter {
public:
    D3D11Converter() = default;
    ~D3D11Converter() = default;

    // Initializes D3D11 on the NVIDIA adapter (falls back to default adapter if unavailable)
    // and compiles the BGRA -> NV12 compute shaders + test pattern generator.
    bool Initialize(uint32_t width, uint32_t height, std::string& out_error);

    // Converts an input BGRA8 texture (e.g. from IddCx swap chain) directly into our
    // NV12 texture in VRAM with zero CPU copies.
    bool ConvertBgraToNv12(ID3D11ShaderResourceView* bgra_srv, std::string& out_error);

    // Renders a moving synthetic UI/checker/gradient frame into the internal BGRA texture
    // for deterministic encoder benchmarking without needing an active display capture.
    bool RenderBenchmarkFrame(uint32_t frame_index, std::string& out_error);

    ID3D11Device* Device() const { return device_.Get(); }
    ID3D11DeviceContext* Context() const { return context_.Get(); }
    ID3D11Texture2D* Nv12Texture() const { return nv12_tex_.Get(); }
    ID3D11ShaderResourceView* BenchBgraSrv() const { return bench_bgra_srv_.Get(); }

    const std::string& AdapterName() const { return adapter_name_; }
    uint32_t Width() const { return width_; }
    uint32_t Height() const { return height_; }

private:
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    std::string adapter_name_;

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;

    // Output NV12 texture registered directly with NVENC (zero-copy)
    ComPtr<ID3D11Texture2D> nv12_tex_;
    ComPtr<ID3D11UnorderedAccessView> nv12_y_uav_;
    ComPtr<ID3D11UnorderedAccessView> nv12_uv_uav_;

    // Benchmark input BGRA texture
    ComPtr<ID3D11Texture2D> bench_bgra_tex_;
    ComPtr<ID3D11UnorderedAccessView> bench_bgra_uav_;
    ComPtr<ID3D11ShaderResourceView> bench_bgra_srv_;

    // Compute shaders + sampler + constant buffer
    ComPtr<ID3D11ComputeShader> cs_bgra_to_nv12_;
    ComPtr<ID3D11ComputeShader> cs_bench_pattern_;
    ComPtr<ID3D11SamplerState> linear_sampler_;
    ComPtr<ID3D11Buffer> cb_params_;
};

}  // namespace sidecar::video
