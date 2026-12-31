#include "net/tcp_client.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstring>

#include "crypto/pair_verify.h"

namespace sidecar::net {

namespace {

constexpr uint8_t kTcpFin = 0x01;
constexpr uint8_t kTcpSyn = 0x02;
constexpr uint8_t kTcpRst = 0x04;
constexpr uint8_t kTcpPsh = 0x08;
constexpr uint8_t kTcpAck = 0x10;

uint16_t ReadBe16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t ReadBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

}  // namespace

UserTcpClient::UserTcpClient(
    sidecar::usb::WinUsbNcmTransport& ncm,
    const MacAddr& peer_mac,
    const Ipv6Addr& peer_ip,
    uint16_t dst_port)
    : ncm_(ncm), peer_mac_(peer_mac), peer_ip_(peer_ip), dport_(dst_port) {
    uint8_t rnd[6] = {};
    sidecar::crypto::FillRandomBytes(rnd, sizeof(rnd));
    sport_ = static_cast<uint16_t>(40000 + (ReadBe16(rnd) % 20000));
    seq_ = ReadBe32(rnd + 2);
}

UserTcpClient::~UserTcpClient() {
    Close();
}

bool UserTcpClient::SendSegment(
    uint8_t flags,
    const uint8_t* payload,
    size_t payload_len,
    std::string& out_error) {
    auto eth = BuildTcpIpv6Frame(
        peer_mac_, peer_ip_, sport_, dport_, seq_, ack_, flags, 65535, payload, payload_len);
    if (!ncm_.SendEthernetFrame(eth, out_error)) return false;
    if (flags & kTcpSyn) ++seq_;
    if (flags & kTcpFin) ++seq_;
    seq_ += static_cast<uint32_t>(payload_len);
    return true;
}

bool UserTcpClient::PollOnce(uint32_t timeout_ms, std::string& out_error) {
    std::vector<std::vector<uint8_t>> frames;
    if (!ncm_.RecvEthernetFrames(frames, timeout_ms, out_error)) return false;

    for (const auto& eth : frames) {
        ParsedIpv6Frame ip6;
        if (!ParseEthernetIpv6(eth, ip6)) continue;

        // Always reply to ICMPv6 Neighbor Solicitation so iPad keeps our MAC entry fresh
        if (ip6.next_hdr == 58 && ip6.payload_len >= 24 && ip6.payload[0] == 135) {
            Ipv6Addr target{};
            std::memcpy(target.data(), ip6.payload + 8, 16);
            if (target == kHostIpv6) {
                std::string ndp_err;
                ncm_.SendEthernetFrame(
                    BuildNeighborAdvertisement(ip6.src_ip, ip6.src_mac, kHostIpv6), ndp_err);
            }
            continue;
        }

        if (ip6.next_hdr != 6 || ip6.payload_len < 20) continue;
        const uint8_t* tcp = ip6.payload;
        const uint16_t sp = ReadBe16(tcp);
        const uint16_t dp = ReadBe16(tcp + 2);
        if (sp != dport_ || dp != sport_) continue;

        const uint32_t rseq = ReadBe32(tcp + 4);
        const uint8_t hdr_len = static_cast<uint8_t>((tcp[12] >> 4) * 4);
        const uint8_t flags = tcp[13];
        if (hdr_len < 20 || hdr_len > ip6.payload_len) continue;
        const uint8_t* data = tcp + hdr_len;
        const size_t data_len = ip6.payload_len - hdr_len;

        if (flags & kTcpRst) {
            closed_ = true;
            return true;
        }

        if (!connected_ && (flags & (kTcpSyn | kTcpAck)) == (kTcpSyn | kTcpAck)) {
            ack_ = rseq + 1;
            connected_ = true;
            if (!SendSegment(kTcpAck, nullptr, 0, out_error)) return false;
            continue;
        }

        if (connected_) {
            if (data_len > 0) {
                if (rseq == ack_) {
                    rx_buf_.insert(rx_buf_.end(), data, data + data_len);
                    ack_ += static_cast<uint32_t>(data_len);
                }
                if (!SendSegment(kTcpAck, nullptr, 0, out_error)) return false;
            }
            if (flags & kTcpFin) {
                ++ack_;
                SendSegment(kTcpAck, nullptr, 0, out_error);
                closed_ = true;
            }
        }
    }
    return true;
}

bool UserTcpClient::Connect(uint32_t timeout_ms, std::string& out_error) {
    if (!SendSegment(kTcpSyn, nullptr, 0, out_error)) return false;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!connected_ && !closed_ && std::chrono::steady_clock::now() < deadline) {
        if (!PollOnce(100, out_error)) return false;
    }
    if (!connected_) {
        out_error = "UserTcpClient::Connect timed out or reset by peer.";
        return false;
    }
    return true;
}

bool UserTcpClient::Send(const std::vector<uint8_t>& data, std::string& out_error) {
    if (!IsConnected()) {
        out_error = "TCP socket not connected.";
        return false;
    }
    constexpr size_t kMss = 1400;
    for (size_t off = 0; off < data.size(); off += kMss) {
        const size_t chunk = std::min(kMss, data.size() - off);
        if (!SendSegment(kTcpPsh | kTcpAck, data.data() + off, chunk, out_error)) return false;
    }
    return true;
}

bool UserTcpClient::Recv(std::vector<uint8_t>& out_data, uint32_t timeout_ms, std::string& out_error) {
    out_data.clear();
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (rx_buf_.empty() && !closed_ && std::chrono::steady_clock::now() < deadline) {
        if (!PollOnce(100, out_error)) return false;
    }
    if (!rx_buf_.empty()) {
        out_data.swap(rx_buf_);
    }
    return true;
}

void UserTcpClient::Close() {
    if (connected_ && !closed_) {
        std::string ignored;
        SendSegment(kTcpFin | kTcpAck, nullptr, 0, ignored);
        closed_ = true;
    }
}

}  // namespace sidecar::net
