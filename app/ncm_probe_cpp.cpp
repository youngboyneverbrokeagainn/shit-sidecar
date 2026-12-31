#include "net/ipv6_stack.h"
#include "usb_ncm/winusb_ncm.h"

#include <windows.h>

#include <chrono>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

// Pure C++20 live USB-C CDC-NCM discovery + IPv6 Ping RTT benchmark against connected iPad Pro.
int main() {
    std::cout << "====================================================================\n";
    std::cout << " shit-sidecar | C++20 Live USB-C CDC-NCM Discovery & IPv6 RTT Probe\n";
    std::cout << "====================================================================\n";

    std::string err;
    std::vector<uint8_t> mode;
    if (sidecar::usb::WinUsbNcmTransport::QueryAppleMode(mode, err)) {
        std::cout << "[+] GET_MODE (0x45): ";
        for (uint8_t b : mode) std::cout << std::hex << std::setw(2) << std::setfill('0') << int(b);
        std::cout << std::dec << "\n";
        if (mode.size() >= 1 && mode[0] != 0x05) {
            uint8_t resp = 0;
            std::cout << "[*] Switching iPad to Mode 3 (Config 5 / CDC-NCM)...\n";
            if (sidecar::usb::WinUsbNcmTransport::SetAppleMode(3, resp, err)) {
                std::cout << "[+] SET_MODE resp=0x" << std::hex << int(resp) << std::dec
                          << " — waiting 2.5s for re-enumeration...\n";
                Sleep(2500);
            }
        }
    } else {
        std::cout << "[!] GET_MODE info: " << err << "\n";
    }

    sidecar::usb::WinUsbNcmTransport ncm;
    if (!ncm.OpenNcmPair(2, err)) {
        std::cout << "[!] OpenNcmPair(2) skipped/unavailable: " << err << "\n";
        return 0;
    }
    std::cout << "[+] CDC-NCM Pair #2 open: formats=0x" << std::hex << ncm.Params().formats_supported
              << std::dec << " inMax=" << ncm.Params().in_max_size
              << " outMax=" << ncm.Params().out_max_size
              << " BulkIN=0x" << std::hex << int(ncm.BulkInPipe())
              << " BulkOUT=0x" << int(ncm.BulkOutPipe()) << std::dec << "\n";

    // Discover IPv6 + mDNS services
    ncm.SendEthernetFrame(sidecar::net::BuildRouterSolicitation(), err);
    ncm.SendEthernetFrame(
        sidecar::net::BuildEchoRequest(
            sidecar::net::kMcastAllNodes,
            sidecar::net::Ipv6MulticastMac(sidecar::net::kMcastAllNodes),
            0x51DE,
            1),
        err);
    ncm.SendEthernetFrame(
        sidecar::net::BuildMdnsPtrQueryFrame(
            {"_services._dns-sd._udp.local", "_companion-link._tcp.local", "_remoted._tcp.local", "_rdlink._tcp.local"}),
        err);

    sidecar::net::MdnsDiscoveryResult disc;
    auto t_start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - t_start < std::chrono::seconds(4)) {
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
        if (disc.peer_ipv6 && disc.companion_link_port && disc.remoted_port) break;
    }

    if (!disc.peer_ipv6 || !disc.peer_mac) {
        std::cout << "[!] No iPad IPv6 response received within timeout.\n";
        return 0;
    }

    std::cout << "[+] iPad Discovered : model=" << disc.device_model
              << " IPv6=" << sidecar::net::FormatIpv6(*disc.peer_ipv6)
              << " MAC=" << sidecar::net::FormatMac(*disc.peer_mac) << "\n";
    std::cout << "[+] Services        : _companion-link=" << disc.companion_link_port
              << " | _remoted=" << disc.remoted_port
              << " | _rdlink=" << disc.rdlink_port << "\n";

    // Measure 10-packet live unicast ICMPv6 Echo RTT over C++20 Overlapped WinUSB CDC-NCM!
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    double sum_ms = 0.0;
    double min_ms = 1e9;
    double max_ms = 0.0;
    int replies = 0;

    for (uint16_t seq = 10; seq < 20; ++seq) {
        LARGE_INTEGER t0{}, t1{};
        QueryPerformanceCounter(&t0);
        ncm.SendEthernetFrame(
            sidecar::net::BuildEchoRequest(*disc.peer_ipv6, *disc.peer_mac, 0x51DE, seq), err);

        bool got_reply = false;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (!got_reply && std::chrono::steady_clock::now() < deadline) {
            std::vector<std::vector<uint8_t>> frames;
            ncm.RecvEthernetFrames(frames, 100, err);
            for (const auto& eth : frames) {
                sidecar::net::ParsedIpv6Frame ip6;
                if (!sidecar::net::ParseEthernetIpv6(eth, ip6)) continue;
                if (ip6.next_hdr == 58 && ip6.payload_len >= 8 && ip6.payload[0] == 129) {
                    uint16_t rseq = static_cast<uint16_t>((ip6.payload[6] << 8) | ip6.payload[7]);
                    if (rseq == seq) {
                        QueryPerformanceCounter(&t1);
                        double ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / freq.QuadPart;
                        sum_ms += ms;
                        min_ms = (ms < min_ms) ? ms : min_ms;
                        max_ms = (ms > max_ms) ? ms : max_ms;
                        ++replies;
                        got_reply = true;
                        break;
                    }
                }
            }
        }
    }

    if (replies > 0) {
        std::cout << std::fixed << std::setprecision(3);
        std::cout << "[+] USB CDC-NCM IPv6 Ping RTT (" << replies << "/10): "
                  << "min=" << min_ms << " ms | avg=" << (sum_ms / replies)
                  << " ms | max=" << max_ms << " ms\n";
    }
    return 0;
}
