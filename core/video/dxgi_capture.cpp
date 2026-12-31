#include "video/dxgi_capture.h"

#include <cstring>
#include <sstream>

namespace sidecar::video {

namespace {

std::string WideToUtf8Cap(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), needed, nullptr, nullptr);
    return out;
}

}  // namespace

bool DxgiDesktopCapture::Initialize(
    ID3D11Device* nvenc_device,
    ID3D11DeviceContext* nvenc_ctx,
    std::string& out_error) {
    nvenc_device_ = nvenc_device;
    nvenc_ctx_ = nvenc_ctx;

    ComPtr<IDXGIDevice> nv_dxgi;
    ComPtr<IDXGIAdapter> nv_adapter;
    DXGI_ADAPTER_DESC nv_desc{};
    if (SUCCEEDED(nvenc_device->QueryInterface(IID_PPV_ARGS(&nv_dxgi))) &&
        SUCCEEDED(nv_dxgi->GetAdapter(&nv_adapter))) {
        nv_adapter->GetDesc(&nv_desc);
    }

    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        out_error = "CreateDXGIFactory1 failed.";
        return false;
    }

    ComPtr<IDXGIAdapter1> chosen_adapter;
    ComPtr<IDXGIOutput1> chosen_output;
    DXGI_OUTPUT_DESC out_desc{};

    // Prefer an active output attached directly to the NVENC adapter (true zero-copy)
    for (int pass = 0; pass < 2 && !chosen_output; ++pass) {
        for (UINT ai = 0;; ++ai) {
            ComPtr<IDXGIAdapter1> ad;
            if (factory->EnumAdapters1(ai, &ad) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 adesc{};
            ad->GetDesc1(&adesc);
            if (adesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
            bool is_nv = (adesc.AdapterLuid.LowPart == nv_desc.AdapterLuid.LowPart &&
                          adesc.AdapterLuid.HighPart == nv_desc.AdapterLuid.HighPart);
            if (pass == 0 && !is_nv) continue;

            for (UINT oi = 0;; ++oi) {
                ComPtr<IDXGIOutput> out0;
                if (ad->EnumOutputs(oi, &out0) == DXGI_ERROR_NOT_FOUND) break;
                DXGI_OUTPUT_DESC d{};
                out0->GetDesc(&d);
                if (!d.AttachedToDesktop) continue;
                ComPtr<IDXGIOutput1> out1;
                if (SUCCEEDED(out0.As(&out1))) {
                    chosen_adapter = ad;
                    chosen_output = out1;
                    out_desc = d;
                    same_adapter_ = is_nv;
                    output_adapter_name_ = WideToUtf8Cap(adesc.Description);
                    break;
                }
            }
            if (chosen_output) break;
        }
    }

    if (!chosen_output) {
        out_error = "No desktop-attached DXGI output found.";
        return false;
    }

    desktop_w_ = static_cast<uint32_t>(out_desc.DesktopCoordinates.right - out_desc.DesktopCoordinates.left);
    desktop_h_ = static_cast<uint32_t>(out_desc.DesktopCoordinates.bottom - out_desc.DesktopCoordinates.top);

    if (same_adapter_) {
        cap_device_ = nvenc_device_;
        cap_ctx_ = nvenc_ctx_;
    } else {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        D3D_FEATURE_LEVEL fl{};
        HRESULT hr = D3D11CreateDevice(
            chosen_adapter.Get(),
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            0,
            levels,
            static_cast<UINT>(std::size(levels)),
            D3D11_SDK_VERSION,
            &cap_device_,
            &fl,
            &cap_ctx_);
        if (FAILED(hr)) {
            out_error = "Failed to create capture D3D11 device on display adapter.";
            return false;
        }
    }

    HRESULT hr = chosen_output->DuplicateOutput(cap_device_.Get(), &duplication_);
    if (FAILED(hr)) {
        std::ostringstream oss;
        oss << "IDXGIOutput1::DuplicateOutput failed (hr=0x" << std::hex << hr << ")";
        out_error = oss.str();
        return false;
    }

    D3D11_TEXTURE2D_DESC bgra_desc{};
    bgra_desc.Width = desktop_w_;
    bgra_desc.Height = desktop_h_;
    bgra_desc.MipLevels = 1;
    bgra_desc.ArraySize = 1;
    bgra_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    bgra_desc.SampleDesc.Count = 1;
    bgra_desc.Usage = D3D11_USAGE_DEFAULT;
    bgra_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(nvenc_device_->CreateTexture2D(&bgra_desc, nullptr, &nvenc_bgra_))) {
        out_error = "CreateTexture2D(nvenc_bgra) failed.";
        return false;
    }
    if (FAILED(nvenc_device_->CreateShaderResourceView(nvenc_bgra_.Get(), nullptr, &nvenc_bgra_srv_))) {
        out_error = "CreateShaderResourceView(nvenc_bgra) failed.";
        return false;
    }

    if (!same_adapter_) {
        D3D11_TEXTURE2D_DESC stg = bgra_desc;
        stg.Usage = D3D11_USAGE_STAGING;
        stg.BindFlags = 0;
        stg.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(cap_device_->CreateTexture2D(&stg, nullptr, &cap_staging_))) {
            out_error = "CreateTexture2D(cap_staging) failed.";
            return false;
        }
    }

    return true;
}

bool DxgiDesktopCapture::CaptureFrame(
    uint32_t timeout_ms,
    bool& got_new_frame,
    ID3D11ShaderResourceView** out_srv,
    std::string& out_error) {
    got_new_frame = false;
    *out_srv = nvenc_bgra_srv_.Get();

    DXGI_OUTDUPL_FRAME_INFO finfo{};
    ComPtr<IDXGIResource> res;
    HRESULT hr = duplication_->AcquireNextFrame(timeout_ms, &finfo, &res);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        return true;  // Desktop static; caller may re-use previous frame or skip
    }
    if (FAILED(hr)) {
        std::ostringstream oss;
        oss << "AcquireNextFrame failed (hr=0x" << std::hex << hr << ")";
        out_error = oss.str();
        return false;
    }

    ComPtr<ID3D11Texture2D> desktop_tex;
    hr = res.As(&desktop_tex);
    if (SUCCEEDED(hr)) {
        if (same_adapter_) {
            nvenc_ctx_->CopyResource(nvenc_bgra_.Get(), desktop_tex.Get());
        } else {
            cap_ctx_->CopyResource(cap_staging_.Get(), desktop_tex.Get());
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(cap_ctx_->Map(cap_staging_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
                nvenc_ctx_->UpdateSubresource(nvenc_bgra_.Get(), 0, nullptr, mapped.pData, mapped.RowPitch, 0);
                cap_ctx_->Unmap(cap_staging_.Get(), 0);
            }
        }
        got_new_frame = true;
    }
    duplication_->ReleaseFrame();
    return SUCCEEDED(hr);
}

}  // namespace sidecar::video
