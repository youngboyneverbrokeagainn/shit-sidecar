#include "crypto/srtp_cipher.h"
#include "net/ipv6_stack.h"
#include "usb_ncm/winusb_ncm.h"
#include "video/d3d11_converter.h"
#include "video/dxgi_capture.h"
#include "video/nvenc_encoder.h"
#include "video/rtp_packetizer.h"

#include <windows.h>

#include <algorithm>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <string>
#include <vector>

namespace {

double QpcMs(LARGE_INTEGER a, LARGE_INTEGER b, LARGE_INTEGER freq) {
    return static_cast<double>(b.QuadPart - a.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

double Pct(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v[static_cast<size_t>((p / 100.0) * static_cast<double>(v.size() - 1))];
}

}  // namespace

// Full end-to-end host streaming pipeline benchmark:
//   Live DXGI Desktop Capture (or GPU synthetic fallback)
//     -> GPU Bilinear Resize + BT.709 BGRA->NV12 (2388x1668)
//     -> Direct RTX 4060 NVENC (HEVC 120Hz 65 Mbps, B-frame=0, Intra-Refresh)
//     -> RFC 7798 HEVC RTP Packetizer (Jumbo 15000B NCM MTU)
//     -> RFC 3711 SRTP (AES-128-CTR + HMAC-SHA1-80)
//     -> UDP/IPv6 + Ethernet II + CDC-NCM NTB-16 Batch Packer
int main() {
    constexpr uint32_t kW = 2388;
    constexpr uint32_t kH = 1668;
    constexpr uint32_t kFps = 120;
    constexpr uint32_t kFrames = 120;

    std::cout << "========================================================================\n";
    std::cout << " shit-sidecar | Full End-to-End Host Pipeline Benchmark (2388x1668@120Hz)\n";
    std::cout << " DXGI -> Shader NV12 -> RTX 4060 NVENC -> RTP -> SRTP -> UDP/IPv6 -> NTB16\n";
    std::cout << "========================================================================\n";

    std::string err;
    sidecar::video::D3D11Converter conv;
    if (!conv.Initialize(kW, kH, err)) {
        std::cerr << "[FATAL] D3D11Converter: " << err << "\n";
        return 1;
    }
    std::cout << "[+] Encode GPU : " << conv.AdapterName() << "\n";

    sidecar::video::DxgiDesktopCapture cap;
    bool use_dxgi = cap.Initialize(conv.Device(), conv.Context(), err);
    if (use_dxgi) {
        std::cout << "[+] Live DXGI  : " << cap.DesktopWidth() << "x" << cap.DesktopHeight()
                  << " on " << cap.OutputAdapterName()
                  << (cap.IsZeroCopySameAdapter() ? " [ZERO-COPY SAME GPU]" : " [OPTIMUS BRIDGE]") << "\n";
    } else {
        std::cout << "[!] DXGI unavailable (" << err << ") -> using animated GPU VRAM source.\n";
    }

    sidecar::video::NvencEncoder enc;
    sidecar::video::EncoderConfig ecfg{kW, kH, kFps, 65'000'000, sidecar::video::Codec::HEVC, true};
    if (!enc.Initialize(conv.Device(), conv.Nv12Texture(), ecfg, err)) {
        std::cerr << "[FATAL] NvencEncoder: " << err << "\n";
        return 1;
    }

    sidecar::video::RtpPacketizer pktz({sidecar::video::Codec::HEVC, 96, 0x51DEC401, 15000});

    sidecar::crypto::SrtpContext srtp;
    std::array<uint8_t, 16> mk{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    std::array<uint8_t, 14> ms{11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24};
    if (!srtp.Initialize(mk, ms, err)) {
        std::cerr << "[FATAL] SrtpContext: " << err << "\n";
        return 1;
    }

    sidecar::usb::NtbParameters ntb_params{};
    ntb_params.out_max_size = 32764;
    ntb_params.out_alignment = 4;
    ntb_params.out_divisor = 4;

    const sidecar::net::MacAddr peer_mac = {0xFE, 0x11, 0xFC, 0x16, 0x68, 0x3E};
    const sidecar::net::Ipv6Addr peer_ip = {
        0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0xFC, 0x11, 0xFC, 0xFF, 0xFE, 0x16, 0x68, 0x3E};

    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);

    std::vector<double> t_cap, t_nvenc, t_net, t_tot;
    uint64_t total_ntb_bytes = 0;
    uint64_t total_ntb_blocks = 0;
    uint16_t ntb_seq = 0;

    // Warm up
    for (uint32_t i = 0; i < 5; ++i) {
        conv.RenderBenchmarkFrame(i, err);
        conv.ConvertBgraToNv12(conv.BenchBgraSrv(), err);
        sidecar::video::EncodedFrame f;
        enc.EncodeCurrentTexture(i, i == 0, f, err);
    }

    for (uint32_t i = 0; i < kFrames; ++i) {
        LARGE_INTEGER s0{}, s1{}, s2{}, s3{};
        QueryPerformanceCounter(&s0);

        ID3D11ShaderResourceView* src_srv = conv.BenchBgraSrv();
        if (use_dxgi) {
            bool got_new = false;
            if (cap.CaptureFrame(2, got_new, &src_srv, err)) {
                // Even if desktop is static, nvenc_bgra_ holds the latest captured desktop frame
                if (!got_new && i == 0) {
                    conv.RenderBenchmarkFrame(i, err);
                    src_srv = conv.BenchBgraSrv();
                }
            } else {
                use_dxgi = false;
                conv.RenderBenchmarkFrame(i, err);
                src_srv = conv.BenchBgraSrv();
            }
        } else {
            conv.RenderBenchmarkFrame(i, err);
        }
        QueryPerformanceCounter(&s1);

        conv.ConvertBgraToNv12(src_srv, err);
        sidecar::video::EncodedFrame ef;
        if (!enc.EncodeCurrentTexture(i, i == 0, ef, err)) {
            std::cerr << "[FAIL] Encode frame " << i << ": " << err << "\n";
            return 1;
        }
        QueryPerformanceCounter(&s2);

        // RTP -> SRTP -> UDP/IPv6 -> NTB-16 batch (splitting into <= 32764B NTB blocks)
        auto rtp_pkts = pktz.PacketizeFrame(ef.annexb_bytes, i * (90000 / kFps));
        std::vector<std::vector<uint8_t>> batch;
        size_t batch_est = 64;

        auto flush_batch = [&]() {
            if (batch.empty()) return;
            auto ntb = sidecar::usb::PackNtb16Batch(batch, ntb_seq++, ntb_params);
            total_ntb_bytes += ntb.size();
            ++total_ntb_blocks;
            batch.clear();
            batch_est = 64;
        };

        for (const auto& rp : rtp_pkts) {
            std::vector<uint8_t> srtp_pkt;
            if (!srtp.ProtectRtp(rp.bytes, srtp_pkt, 0)) {
                std::cerr << "[FAIL] SRTP ProtectRtp failed\n";
                return 1;
            }
            auto eth = sidecar::net::BuildUdpIpv6Frame(
                peer_mac, peer_ip, 50000, 50002, srtp_pkt.data(), srtp_pkt.size());
            if (batch_est + eth.size() + 8 > ntb_params.out_max_size) {
                flush_batch();
            }
            batch_est += eth.size() + 8;
            batch.push_back(std::move(eth));
        }
        flush_batch();
        QueryPerformanceCounter(&s3);

        t_cap.push_back(QpcMs(s0, s1, freq));
        t_nvenc.push_back(QpcMs(s1, s2, freq));
        t_net.push_back(QpcMs(s2, s3, freq));
        t_tot.push_back(QpcMs(s0, s3, freq));
    }

    auto avg = [](const std::vector<double>& v) {
        return std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size());
    };

    std::cout << std::fixed << std::setprecision(2);
    std::cout << "\n[End-to-End Host Pipeline (" << kFrames << " frames, 120Hz budget = 8.33 ms)]\n"
              << "  1. Capture (DXGI/VRAM)        avg = " << avg(t_cap) << " ms\n"
              << "  2. Shader NV12 + RTX NVENC    avg = " << avg(t_nvenc) << " ms\n"
              << "  3. RTP + SRTP + IPv6 + NTB16  avg = " << avg(t_net) << " ms\n"
              << "  ------------------------------------------------------------\n"
              << "  TOTAL HOST PIPELINE           avg = " << avg(t_tot)
              << " ms | p95 = " << Pct(t_tot, 95.0)
              << " ms | p99 = " << Pct(t_tot, 99.0) << " ms\n"
              << "  USB NTB-16 Output             avg = "
              << (static_cast<double>(total_ntb_blocks) / kFrames) << " NTB blocks/frame, "
              << (total_ntb_bytes / kFrames / 1024) << " KB/frame\n";
    return 0;
}
