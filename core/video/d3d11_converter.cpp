#include "video/d3d11_converter.h"

#include <d3dcompiler.h>
#include <dxgi1_4.h>

#include <cstring>
#include <sstream>

namespace sidecar::video {

namespace {

constexpr UINT kNvidiaVendorId = 0x10DE;

struct alignas(16) ShaderParams {
    uint32_t width;
    uint32_t height;
    uint32_t frame_index;
    uint32_t pad;
};

// BT.709 limited-range BGRA8 -> NV12 compute shader with built-in bilinear scaling.
// Supports arbitrary input desktop dimensions (e.g. 1920x1080 -> 2388x1668) in VRAM with zero CPU copies.
const char* kBgraToNv12Hlsl = R"(
cbuffer Params : register(b0) {
    uint width;
    uint height;
    uint frame_index;
    uint pad;
};

Texture2D<float4> srcBgra : register(t0);
SamplerState linearSamp : register(s0);
RWTexture2D<unorm float> dstY : register(u0);
RWTexture2D<unorm float2> dstUV : register(u1);

float ComputeY(float3 rgb) {
    return saturate((16.0 / 255.0) + dot(rgb, float3(0.182586, 0.614231, 0.062007)));
}

float2 ComputeUV(float3 rgb) {
    float u = (128.0 / 255.0) + dot(rgb, float3(-0.100644, -0.338572, 0.439216));
    float v = (128.0 / 255.0) + dot(rgb, float3(0.439216, -0.398942, -0.040274));
    return saturate(float2(u, v));
}

[numthreads(16, 16, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint x = tid.x * 2;
    uint y = tid.y * 2;
    if (x + 1 >= width || y + 1 >= height) return;

    float2 inv = float2(1.0 / float(width), 1.0 / float(height));
    float3 p00 = srcBgra.SampleLevel(linearSamp, (float2(x,     y    ) + 0.5) * inv, 0).rgb;
    float3 p10 = srcBgra.SampleLevel(linearSamp, (float2(x + 1, y    ) + 0.5) * inv, 0).rgb;
    float3 p01 = srcBgra.SampleLevel(linearSamp, (float2(x,     y + 1) + 0.5) * inv, 0).rgb;
    float3 p11 = srcBgra.SampleLevel(linearSamp, (float2(x + 1, y + 1) + 0.5) * inv, 0).rgb;

    dstY[uint2(x,     y    )] = ComputeY(p00);
    dstY[uint2(x + 1, y    )] = ComputeY(p10);
    dstY[uint2(x,     y + 1)] = ComputeY(p01);
    dstY[uint2(x + 1, y + 1)] = ComputeY(p11);

    float3 avg = 0.25 * (p00 + p10 + p01 + p11);
    dstUV[uint2(tid.x, tid.y)] = ComputeUV(avg);
}
)";

// Animated high-frequency desktop-like pattern for realistic encoder stress testing
const char* kBenchPatternHlsl = R"(
cbuffer Params : register(b0) {
    uint width;
    uint height;
    uint frame_index;
    uint pad;
};

RWTexture2D<unorm float4> dstBgra : register(u0);

[numthreads(16, 16, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= width || tid.y >= height) return;

    float2 uv = float2(tid.x, tid.y) / float2(width, height);
    uint shift = frame_index * 7;
    uint gx = (tid.x + shift) / 32;
    uint gy = (tid.y + frame_index * 3) / 32;
    float checker = ((gx + gy) & 1) ? 0.14 : 0.08;

    // Moving bright cursor/window bar to force real motion vectors every frame
    uint barX = (frame_index * 19) % width;
    float inBar = (abs(int(tid.x) - int(barX)) < 60) ? 1.0 : 0.0;

    float r = saturate(checker + uv.x * 0.65 + inBar * 0.35);
    float g = saturate(checker + uv.y * 0.55 + inBar * 0.20);
    float b = saturate(checker + 0.40 * sin(uv.x * 12.0 + float(frame_index) * 0.1));
    dstBgra[tid.xy] = float4(r, g, b, 1.0);
}
)";

std::string WideToUtf8(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), needed, nullptr, nullptr);
    return out;
}

bool CompileComputeShader(
    ID3D11Device* device,
    const char* src,
    ComPtr<ID3D11ComputeShader>& out_cs,
    std::string& out_error) {
    ComPtr<ID3DBlob> bytecode;
    ComPtr<ID3DBlob> errors;
    HRESULT hr = D3DCompile(
        src,
        std::strlen(src),
        nullptr,
        nullptr,
        nullptr,
        "main",
        "cs_5_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        &bytecode,
        &errors);
    if (FAILED(hr)) {
        std::ostringstream oss;
        oss << "D3DCompile failed (hr=0x" << std::hex << hr << ")";
        if (errors) {
            oss << ": " << static_cast<const char*>(errors->GetBufferPointer());
        }
        out_error = oss.str();
        return false;
    }

    hr = device->CreateComputeShader(
        bytecode->GetBufferPointer(),
        bytecode->GetBufferSize(),
        nullptr,
        &out_cs);
    if (FAILED(hr)) {
        std::ostringstream oss;
        oss << "CreateComputeShader failed (hr=0x" << std::hex << hr << ")";
        out_error = oss.str();
        return false;
    }
    return true;
}

}  // namespace

bool D3D11Converter::Initialize(uint32_t width, uint32_t height, std::string& out_error) {
    if ((width & 1u) != 0 || (height & 1u) != 0) {
        out_error = "NV12 requires even width and height.";
        return false;
    }
    width_ = width;
    height_ = height;

    // 1. Explicitly select NVIDIA adapter (crucial on dual-GPU laptops with iGPU + RTX 4060)
    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        out_error = "CreateDXGIFactory1 failed.";
        return false;
    }

    ComPtr<IDXGIAdapter1> chosen_adapter;
    ComPtr<IDXGIAdapter1> fallback_adapter;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        if (!fallback_adapter) fallback_adapter = adapter;
        if (desc.VendorId == kNvidiaVendorId) {
            chosen_adapter = adapter;
            adapter_name_ = WideToUtf8(desc.Description);
            break;
        }
    }
    if (!chosen_adapter) {
        chosen_adapter = fallback_adapter;
        if (chosen_adapter) {
            DXGI_ADAPTER_DESC1 desc{};
            chosen_adapter->GetDesc1(&desc);
            adapter_name_ = WideToUtf8(desc.Description);
        }
    }
    if (!chosen_adapter) {
        out_error = "No hardware DXGI adapter found.";
        return false;
    }

    D3D_FEATURE_LEVEL fl_out{};
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    hr = D3D11CreateDevice(
        chosen_adapter.Get(),
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
        levels,
        static_cast<UINT>(std::size(levels)),
        D3D11_SDK_VERSION,
        &device_,
        &fl_out,
        &context_);
    if (FAILED(hr)) {
        std::ostringstream oss;
        oss << "D3D11CreateDevice failed on " << adapter_name_ << " (hr=0x" << std::hex << hr << ")";
        out_error = oss.str();
        return false;
    }

    // 2. Create NV12 texture in VRAM for zero-copy NVENC input
    D3D11_TEXTURE2D_DESC nv12_desc{};
    nv12_desc.Width = width_;
    nv12_desc.Height = height_;
    nv12_desc.MipLevels = 1;
    nv12_desc.ArraySize = 1;
    nv12_desc.Format = DXGI_FORMAT_NV12;
    nv12_desc.SampleDesc.Count = 1;
    nv12_desc.Usage = D3D11_USAGE_DEFAULT;
    nv12_desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    hr = device_->CreateTexture2D(&nv12_desc, nullptr, &nv12_tex_);
    if (FAILED(hr)) {
        std::ostringstream oss;
        oss << "CreateTexture2D(NV12) failed (hr=0x" << std::hex << hr << ")";
        out_error = oss.str();
        return false;
    }

    D3D11_UNORDERED_ACCESS_VIEW_DESC y_uav_desc{};
    y_uav_desc.Format = DXGI_FORMAT_R8_UNORM;
    y_uav_desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    hr = device_->CreateUnorderedAccessView(nv12_tex_.Get(), &y_uav_desc, &nv12_y_uav_);
    if (FAILED(hr)) {
        out_error = "CreateUnorderedAccessView(NV12 Y) failed.";
        return false;
    }

    D3D11_UNORDERED_ACCESS_VIEW_DESC uv_uav_desc{};
    uv_uav_desc.Format = DXGI_FORMAT_R8G8_UNORM;
    uv_uav_desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    hr = device_->CreateUnorderedAccessView(nv12_tex_.Get(), &uv_uav_desc, &nv12_uv_uav_);
    if (FAILED(hr)) {
        out_error = "CreateUnorderedAccessView(NV12 UV) failed.";
        return false;
    }

    // 3. Create benchmark BGRA8 texture
    D3D11_TEXTURE2D_DESC bgra_desc{};
    bgra_desc.Width = width_;
    bgra_desc.Height = height_;
    bgra_desc.MipLevels = 1;
    bgra_desc.ArraySize = 1;
    bgra_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    bgra_desc.SampleDesc.Count = 1;
    bgra_desc.Usage = D3D11_USAGE_DEFAULT;
    bgra_desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    hr = device_->CreateTexture2D(&bgra_desc, nullptr, &bench_bgra_tex_);
    if (FAILED(hr)) {
        out_error = "CreateTexture2D(BGRA) failed.";
        return false;
    }
    hr = device_->CreateUnorderedAccessView(bench_bgra_tex_.Get(), nullptr, &bench_bgra_uav_);
    if (FAILED(hr)) {
        out_error = "CreateUnorderedAccessView(BGRA) failed.";
        return false;
    }
    hr = device_->CreateShaderResourceView(bench_bgra_tex_.Get(), nullptr, &bench_bgra_srv_);
    if (FAILED(hr)) {
        out_error = "CreateShaderResourceView(BGRA) failed.";
        return false;
    }

    // 4. Constant buffer + linear sampler + compute shaders
    D3D11_SAMPLER_DESC samp_desc{};
    samp_desc.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    samp_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    if (FAILED(device_->CreateSamplerState(&samp_desc, &linear_sampler_))) {
        out_error = "CreateSamplerState failed.";
        return false;
    }

    D3D11_BUFFER_DESC cb_desc{};
    cb_desc.ByteWidth = sizeof(ShaderParams);
    cb_desc.Usage = D3D11_USAGE_DYNAMIC;
    cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = device_->CreateBuffer(&cb_desc, nullptr, &cb_params_);
    if (FAILED(hr)) {
        out_error = "CreateBuffer(cb_params) failed.";
        return false;
    }

    if (!CompileComputeShader(device_.Get(), kBgraToNv12Hlsl, cs_bgra_to_nv12_, out_error)) {
        return false;
    }
    if (!CompileComputeShader(device_.Get(), kBenchPatternHlsl, cs_bench_pattern_, out_error)) {
        return false;
    }

    return true;
}

bool D3D11Converter::RenderBenchmarkFrame(uint32_t frame_index, std::string& out_error) {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(cb_params_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        out_error = "Map(cb_params) failed.";
        return false;
    }
    ShaderParams p{width_, height_, frame_index, 0};
    std::memcpy(mapped.pData, &p, sizeof(p));
    context_->Unmap(cb_params_.Get(), 0);

    ID3D11Buffer* cbs[] = {cb_params_.Get()};
    ID3D11UnorderedAccessView* uavs[] = {bench_bgra_uav_.Get()};
    context_->CSSetShader(cs_bench_pattern_.Get(), nullptr, 0);
    context_->CSSetConstantBuffers(0, 1, cbs);
    context_->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
    context_->Dispatch((width_ + 15) / 16, (height_ + 15) / 16, 1);

    ID3D11UnorderedAccessView* null_uavs[] = {nullptr};
    context_->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
    return true;
}

bool D3D11Converter::ConvertBgraToNv12(ID3D11ShaderResourceView* bgra_srv, std::string& out_error) {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(cb_params_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        out_error = "Map(cb_params) failed.";
        return false;
    }
    ShaderParams p{width_, height_, 0, 0};
    std::memcpy(mapped.pData, &p, sizeof(p));
    context_->Unmap(cb_params_.Get(), 0);

    ID3D11Buffer* cbs[] = {cb_params_.Get()};
    ID3D11ShaderResourceView* srvs[] = {bgra_srv};
    ID3D11SamplerState* samps[] = {linear_sampler_.Get()};
    ID3D11UnorderedAccessView* uavs[] = {nv12_y_uav_.Get(), nv12_uv_uav_.Get()};

    context_->CSSetShader(cs_bgra_to_nv12_.Get(), nullptr, 0);
    context_->CSSetConstantBuffers(0, 1, cbs);
    context_->CSSetShaderResources(0, 1, srvs);
    context_->CSSetSamplers(0, 1, samps);
    context_->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
    context_->Dispatch(((width_ / 2) + 15) / 16, ((height_ / 2) + 15) / 16, 1);

    ID3D11ShaderResourceView* null_srvs[] = {nullptr};
    ID3D11UnorderedAccessView* null_uavs[] = {nullptr, nullptr};
    context_->CSSetShaderResources(0, 1, null_srvs);
    context_->CSSetUnorderedAccessViews(0, 2, null_uavs, nullptr);
    return true;
}

}  // namespace sidecar::video
