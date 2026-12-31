#include "crypto/pair_verify.h"
#include "crypto/srtp_cipher.h"
#include "input/windows_ink_injector.h"
#include "net/ipv6_stack.h"
#include "net/tcp_client.h"
#include "protocol/identity_store.h"
#include "protocol/sidecar_session.h"
#include "usb_ncm/winusb_ncm.h"
#include "video/d3d11_converter.h"
#include "video/dxgi_capture.h"
#include "video/nvenc_encoder.h"
#include "video/rtp_packetizer.h"

#include <windows.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

std::wstring DefaultIdentityPath() {
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    std::filesystem::path dir = (n > 0) ? std::filesystem::path(buf) / L"shit-sidecar" : std::filesystem::path(L".");
    std::filesystem::create_directories(dir);
    return (dir / L"identity.dpapi").wstring();
}

bool ParseHex32(const std::string& hex, sidecar::crypto::Key32& out) {
    if (hex.size() != 64) return false;
    for (size_t i = 0; i < 32; ++i) {
        try {
            out[i] = static_cast<uint8_t>(std::stoul(hex.substr(i * 2, 2), nullptr, 16));
        } catch (...) {
            return false;
        }
    }
    return true;
}

// Simple line-oriented key=value importer for user-supplied authorized local identity file:
//   identifier=<id>
//   seed_hex=<64 hex chars>
bool ImportIdentityFile(const std::string& src_path, const std::wstring& dpapi_dest, std::string& out_error) {
    std::ifstream ifs(src_path);
    if (!ifs) {
        out_error = "Cannot open identity source file: " + src_path;
        return false;
    }
    sidecar::crypto::Ed25519Identity id{};
    std::string seed_hex;
    std::string line;
    while (std::getline(ifs, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        while (!v.empty() && (v.back() == '\r' || v.back() == '\n' || v.back() == ' ')) v.pop_back();
        if (k == "identifier") id.identifier = v;
        else if (k == "seed_hex") seed_hex = v;
    }
    if (id.identifier.empty() || !ParseHex32(seed_hex, id.seed)) {
        out_error = "Identity file must contain 'identifier=...' and 64-char 'seed_hex=...'.";
        return false;
    }
    id.public_key = sidecar::crypto::Ed25519PublicFromSeed(id.seed);
    return sidecar::protocol::DpapiIdentityStore::SaveIdentity(dpapi_dest, id, out_error);
}

int CmdStatus() {
    std::cout << "====================================================================\n";
    std::cout << " shit-sidecar | Host System & Hardware Readiness Status\n";
    std::cout << "====================================================================\n";

    std::string err;
    sidecar::video::D3D11Converter conv;
    if (conv.Initialize(2388, 1668, err)) {
        std::cout << "[OK] GPU / D3D11 : " << conv.AdapterName() << "\n";
        sidecar::video::NvencEncoder enc;
        if (enc.Initialize(conv.Device(), conv.Nv12Texture(),
                           {2388, 1668, 120, 65'000'000, sidecar::video::Codec::HEVC, true}, err)) {
            std::cout << "[OK] Direct NVENC: HEVC 2388x1668 @ 120Hz (65 Mbps, Ultra-Low-Latency)\n";
        } else {
            std::cout << "[!!] Direct NVENC: " << err << "\n";
        }
        sidecar::video::DxgiDesktopCapture cap;
        if (cap.Initialize(conv.Device(), conv.Context(), err)) {
            std::cout << "[OK] DXGI Output : " << cap.DesktopWidth() << "x" << cap.DesktopHeight()
                      << " on " << cap.OutputAdapterName()
                      << (cap.IsZeroCopySameAdapter() ? " (Zero-Copy)" : " (Optimus Bridge)") << "\n";
        } else {
            std::cout << "[!!] DXGI Output : " << err << "\n";
        }
    } else {
        std::cout << "[!!] GPU / D3D11 : " << err << "\n";
    }

    sidecar::input::WindowsInkInjector ink;
    if (ink.Initialize({0, 0, 2388, 1668}, err)) {
        std::cout << "[OK] Windows Ink : Synthetic PT_PEN (Apple Pencil 2) + PT_TOUCH (10-finger) ready\n";
    } else {
        std::cout << "[!!] Windows Ink : " << err << "\n";
    }

    std::vector<uint8_t> mode;
    if (sidecar::usb::WinUsbNcmTransport::QueryAppleMode(mode, err)) {
        std::cout << "[OK] iPad USB    : Connected, GET_MODE(0x45)=";
        for (uint8_t b : mode) std::cout << std::hex << std::setw(2) << std::setfill('0') << int(b);
        std::cout << std::dec << "\n";
    } else {
        std::cout << "[--] iPad USB    : Not connected (" << err << ")\n";
    }

    const auto id_path = DefaultIdentityPath();
    sidecar::crypto::Ed25519Identity id{};
    if (sidecar::protocol::DpapiIdentityStore::LoadIdentity(id_path, id, err)) {
        std::cout << "[OK] Local Auth  : DPAPI identity loaded (id=" << id.identifier << ")\n";
    } else {
        std::cout << "[--] Local Auth  : No DPAPI identity imported yet (use --import-identity <file>)\n";
    }
    return 0;
}

void PrintUsage() {
    std::cout << "shit-sidecar host orchestrator\n\n"
              << "Usage:\n"
              << "  sidecar_host --status                       Inspect GPU, NVENC, DXGI, Ink, USB, DPAPI\n"
              << "  sidecar_host --import-identity <path>       Import authorized local identity into Windows DPAPI\n"
              << "  sidecar_host --connect [--fps 60|120] [--codec hevc|h264]\n"
              << "                                              Auto-switch Config 5, discover iPad & run Pair-Verify\n";
}

int CmdConnect(uint32_t fps, bool prefer_hevc) {
    std::string err;
    sidecar::crypto::Ed25519Identity local_id{};
    if (!sidecar::protocol::DpapiIdentityStore::LoadIdentity(DefaultIdentityPath(), local_id, err)) {
        std::cerr << "[!] No local DPAPI identity found (" << err << ").\n"
                  << "    Import your authorized local identity first with --import-identity <file>.\n";
        return 1;
    }

    std::vector<uint8_t> mode;
    if (sidecar::usb::WinUsbNcmTransport::QueryAppleMode(mode, err) && !mode.empty() && mode[0] != 0x05) {
        uint8_t resp = 0;
        std::cout << "[*] Switching iPad to Config 5 (CDC-NCM)...\n";
        if (sidecar::usb::WinUsbNcmTransport::SetAppleMode(3, resp, err)) {
            Sleep(2500);
        }
    }

    sidecar::usb::WinUsbNcmTransport ncm;
    if (!ncm.OpenNcmPair(2, err)) {
        std::cerr << "[!] OpenNcmPair(2) failed: " << err << "\n";
        return 1;
    }

    ncm.SendEthernetFrame(sidecar::net::BuildRouterSolicitation(), err);
    ncm.SendEthernetFrame(
        sidecar::net::BuildMdnsPtrQueryFrame({"_companion-link._tcp.local", "_rdlink._tcp.local"}), err);

    sidecar::net::MdnsDiscoveryResult disc;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline &&
           (!disc.peer_ipv6 || !disc.companion_link_port)) {
        std::vector<std::vector<uint8_t>> frames;
        if (!ncm.RecvEthernetFrames(frames, 150, err)) break;
        for (const auto& eth : frames) {
            sidecar::net::ParsedIpv6Frame ip6;
            if (!sidecar::net::ParseEthernetIpv6(eth, ip6)) continue;
            if (ip6.next_hdr == 58 && ip6.payload_len >= 24 && ip6.payload[0] == 135) {
                sidecar::net::Ipv6Addr target{};
                std::memcpy(target.data(), ip6.payload + 8, 16);
                if (target == sidecar::net::kHostIpv6) {
                    ncm.SendEthernetFrame(
                        sidecar::net::BuildNeighborAdvertisement(ip6.src_ip, ip6.src_mac, sidecar::net::kHostIpv6),
                        err);
                }
            } else if (ip6.next_hdr == 17 && ip6.payload_len >= 8) {
                uint16_t sp = static_cast<uint16_t>((ip6.payload[0] << 8) | ip6.payload[1]);
                uint16_t dp = static_cast<uint16_t>((ip6.payload[2] << 8) | ip6.payload[3]);
                if (sp == 5353 || dp == 5353) {
                    sidecar::net::ParseMdnsPayload(ip6.payload + 8, ip6.payload_len - 8, ip6.src_mac, disc);
                }
            }
        }
    }

    if (!disc.peer_ipv6 || !disc.peer_mac || !disc.companion_link_port) {
        std::cerr << "[!] Failed to discover iPad _companion-link._tcp over USB CDC-NCM.\n";
        return 1;
    }

    std::cout << "[+] Connecting TCP to Rapport (" << sidecar::net::FormatIpv6(*disc.peer_ipv6)
              << ":" << disc.companion_link_port << ")...\n";
    sidecar::net::UserTcpClient tcp(ncm, *disc.peer_mac, *disc.peer_ipv6, disc.companion_link_port);
    if (!tcp.Connect(3000, err)) {
        std::cerr << "[!] TCP connect failed: " << err << "\n";
        return 1;
    }

    sidecar::crypto::PairVerifyClient pv(local_id);
    auto m1 = pv.BuildM1Frame();
    std::vector<uint8_t> m2, m3, m4;
    if (!tcp.Send(m1, err) || !tcp.Recv(m2, 2000, err) || !pv.ProcessM2BuildM3(m2, m3, err)) {
        std::cerr << "[!] Pair-Verify M1/M2 failed: " << err << "\n";
        return 1;
    }
    sidecar::crypto::SessionKeys keys{};
    if (!tcp.Send(m3, err) || !tcp.Recv(m4, 2000, err) || !pv.ProcessM4(m4, keys, err)) {
        std::cerr << "[!] Pair-Verify M3/M4 failed: " << err << "\n";
        return 1;
    }

    std::cout << "[+] Pair-Verify succeeded with peer: " << pv.VerifiedPeerId() << "\n";
    sidecar::crypto::RapportCipher cipher(keys);
    auto relay_open = cipher.EncryptFrame(sidecar::protocol::SidecarSessionProtocol::BuildRelayOpenOpack());
    sidecar::protocol::SidecarDisplayNegotiation neg{};
    neg.fps = fps;
    neg.prefer_hevc = prefer_hevc;
    auto disp_req = cipher.EncryptFrame(sidecar::protocol::SidecarSessionProtocol::BuildDisplayRequestOpack(neg));

    if (!tcp.Send(relay_open, err) || !tcp.Send(disp_req, err)) {
        std::cerr << "[!] Failed to send encrypted Sidecar session frames: " << err << "\n";
        return 1;
    }
    std::vector<uint8_t> resp;
    if (tcp.Recv(resp, 2000, err) && !resp.empty()) {
        std::cout << "[+] Received " << resp.size() << " encrypted bytes from iPad Sidecar relay!\n";
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        PrintUsage();
        return 0;
    }
    std::string cmd = argv[1];
    if (cmd == "--status") {
        return CmdStatus();
    }
    if (cmd == "--import-identity" && argc >= 3) {
        std::string err;
        if (!ImportIdentityFile(argv[2], DefaultIdentityPath(), err)) {
            std::cerr << "[FAIL] " << err << "\n";
            return 1;
        }
        std::cout << "[+] Identity securely encrypted and saved via Windows DPAPI.\n";
        return 0;
    }
    if (cmd == "--connect") {
        uint32_t fps = 60;
        bool hevc = true;
        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--fps" && i + 1 < argc) fps = static_cast<uint32_t>(std::stoul(argv[++i]));
            else if (a == "--codec" && i + 1 < argc) hevc = (std::string(argv[++i]) != "h264");
        }
        return CmdConnect(fps, hevc);
    }
    PrintUsage();
    return 0;
}
