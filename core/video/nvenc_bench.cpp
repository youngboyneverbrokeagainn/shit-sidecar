#include "video/d3d11_converter.h"
#include "video/nvenc_encoder.h"

#include <windows.h>

#include <algorithm>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <string>
#include <vector>

namespace {

double Percentile(std::vector<double> vals, double p) {
    if (vals.empty()) return 0.0;
    std::sort(vals.begin(), vals.end());
    size_t idx = static_cast<size_t>((p / 100.0) * static_cast<double>(vals.size() - 1));
    return vals[idx];
}

bool RunProfile(
    sidecar::video::D3D11Converter& conv,
    const std::string& label,
    const sidecar::video::EncoderConfig& cfg,
    uint32_t frames) {
    std::string err;
    sidecar::video::NvencEncoder enc;
    if (!enc.Initialize(conv.Device(), conv.Nv12Texture(), cfg, err)) {
        std::cerr << "[FAIL] " << label << ": " << err << "\n";
        return false;
    }

    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);

    std::vector<double> shader_ms;
    std::vector<double> encode_ms;
    std::vector<double> total_ms;
    shader_ms.reserve(frames);
    encode_ms.reserve(frames);
    total_ms.reserve(frames);
    uint64_t total_bytes = 0;

    // 10 warm-up frames
    for (uint32_t i = 0; i < 10; ++i) {
        sidecar::video::EncodedFrame f;
        conv.RenderBenchmarkFrame(i, err);
        conv.ConvertBgraToNv12(conv.BenchBgraSrv(), err);
        enc.EncodeCurrentTexture(i, i == 0, f, err);
    }

    for (uint32_t i = 0; i < frames; ++i) {
        if (!conv.RenderBenchmarkFrame(i + 10, err)) {
            std::cerr << "[FAIL] RenderBenchmarkFrame: " << err << "\n";
            return false;
        }

        LARGE_INTEGER t0{}, t1{}, t2{};
        QueryPerformanceCounter(&t0);
        if (!conv.ConvertBgraToNv12(conv.BenchBgraSrv(), err)) {
            std::cerr << "[FAIL] ConvertBgraToNv12: " << err << "\n";
            return false;
        }
        QueryPerformanceCounter(&t1);

        sidecar::video::EncodedFrame out;
        if (!enc.EncodeCurrentTexture(i + 10, i == 0, out, err)) {
            std::cerr << "[FAIL] EncodeCurrentTexture: " << err << "\n";
            return false;
        }
        QueryPerformanceCounter(&t2);

        double s_ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / freq.QuadPart;
        double e_ms = out.encode_ms;
        double tot_ms = static_cast<double>(t2.QuadPart - t0.QuadPart) * 1000.0 / freq.QuadPart;
        shader_ms.push_back(s_ms);
        encode_ms.push_back(e_ms);
        total_ms.push_back(tot_ms);
        total_bytes += out.annexb_bytes.size();
    }

    double avg_tot = std::accumulate(total_ms.begin(), total_ms.end(), 0.0) / total_ms.size();
    double avg_enc = std::accumulate(encode_ms.begin(), encode_ms.end(), 0.0) / encode_ms.size();
    double avg_shd = std::accumulate(shader_ms.begin(), shader_ms.end(), 0.0) / shader_ms.size();
    double p95_tot = Percentile(total_ms, 95.0);
    double p99_tot = Percentile(total_ms, 99.0);
    double max_tot = *std::max_element(total_ms.begin(), total_ms.end());
    double mbps = (static_cast<double>(total_bytes) * 8.0 / 1e6) /
                  (static_cast<double>(frames) / static_cast<double>(cfg.fps));
    double budget_ms = 1000.0 / static_cast<double>(cfg.fps);

    std::cout << std::fixed << std::setprecision(2);
    std::cout << "\n[" << label << "] (" << frames << " frames, budget=" << budget_ms << " ms)\n"
              << "  Shader BGRA->NV12 avg : " << avg_shd << " ms\n"
              << "  NVENC Encode avg      : " << avg_enc << " ms\n"
              << "  Total (Shader+Encode) : avg=" << avg_tot
              << " ms | p95=" << p95_tot
              << " ms | p99=" << p99_tot
              << " ms | max=" << max_tot << " ms\n"
              << "  Actual Bitrate        : " << mbps << " Mbps (avg "
              << (total_bytes / frames / 1024) << " KB/frame)\n"
              << "  Verdict               : "
              << (p99_tot < budget_ms ? "PASS (comfortably inside frame budget)" : "TIGHT") << "\n";
    return true;
}

}  // namespace

int main() {
    constexpr uint32_t kWidth = 2388;   // iPad Pro 11" (A12Z) native width
    constexpr uint32_t kHeight = 1668;  // iPad Pro 11" (A12Z) native height

    std::cout << "====================================================================\n";
    std::cout << " shit-sidecar | Phase 3 Zero-Copy D3D11 + RTX 4060 NVENC Benchmark\n";
    std::cout << " Target: iPad Pro 11\" A12Z (" << kWidth << "x" << kHeight << ")\n";
    std::cout << "====================================================================\n";

    sidecar::video::D3D11Converter conv;
    std::string err;
    if (!conv.Initialize(kWidth, kHeight, err)) {
        std::cerr << "[FATAL] D3D11Converter::Initialize failed: " << err << "\n";
        return 1;
    }
    std::cout << "[+] D3D11 GPU Adapter: " << conv.AdapterName() << "\n";

    bool ok = true;
    ok &= RunProfile(
        conv,
        "H.264 60Hz 35Mbps (Native Sidecar Baseline)",
        {kWidth, kHeight, 60, 35'000'000, sidecar::video::Codec::H264, true},
        180);
    ok &= RunProfile(
        conv,
        "HEVC 60Hz 35Mbps (Native Sidecar High-Quality)",
        {kWidth, kHeight, 60, 35'000'000, sidecar::video::Codec::HEVC, true},
        180);
    ok &= RunProfile(
        conv,
        "HEVC 120Hz 65Mbps (ProMotion 120Hz Target)",
        {kWidth, kHeight, 120, 65'000'000, sidecar::video::Codec::HEVC, true},
        240);

    return ok ? 0 : 1;
}
