#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace sidecar::net {

using MacAddr = std::array<uint8_t, 6>;
using Ipv6Addr = std::array<uint8_t, 16>;

// Default host identity on the point-to-point USB CDC-NCM link
constexpr MacAddr kHostMac = {0x02, 0x53, 0x49, 0x44, 0x45, 0x01};
// fe80::53:49ff:fe44:4501
constexpr Ipv6Addr kHostIpv6 = {
    0xFE, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x53, 0x49, 0xFF, 0xFE, 0x44, 0x45, 0x01};
constexpr Ipv6Addr kMcastAllNodes = {
    0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01};
constexpr Ipv6Addr kMcastAllRouters = {
    0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x02};
constexpr Ipv6Addr kMcastMdns = {
    0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFB};

std::string FormatMac(const MacAddr& mac);
std::string FormatIpv6(const Ipv6Addr& ip);
MacAddr Ipv6MulticastMac(const Ipv6Addr& ip);

// ---------------- Packet Builders ----------------

std::vector<uint8_t> BuildEthernetIpv6(
    const MacAddr& dst_mac,
    const MacAddr& src_mac,
    const Ipv6Addr& src_ip,
    const Ipv6Addr& dst_ip,
    uint8_t next_hdr,
    uint8_t hop_limit,
    const uint8_t* payload,
    size_t payload_len);

std::vector<uint8_t> BuildRouterSolicitation();
std::vector<uint8_t> BuildEchoRequest(
    const Ipv6Addr& dst_ip,
    const MacAddr& dst_mac,
    uint16_t id,
    uint16_t seq);
std::vector<uint8_t> BuildNeighborAdvertisement(
    const Ipv6Addr& dst_ip,
    const MacAddr& dst_mac,
    const Ipv6Addr& target_ip);

std::vector<uint8_t> BuildUdpIpv6Frame(
    const MacAddr& dst_mac,
    const Ipv6Addr& dst_ip,
    uint16_t sport,
    uint16_t dport,
    const uint8_t* payload,
    size_t payload_len);

std::vector<uint8_t> BuildTcpIpv6Frame(
    const MacAddr& dst_mac,
    const Ipv6Addr& dst_ip,
    uint16_t sport,
    uint16_t dport,
    uint32_t seq,
    uint32_t ack,
    uint8_t flags,
    uint16_t window,
    const uint8_t* payload,
    size_t payload_len);

std::vector<uint8_t> BuildMdnsPtrQueryFrame(
    const std::vector<std::string>& service_names,
    bool unicast_response = false);

// ---------------- Parsers ----------------

struct ParsedIpv6Frame {
    MacAddr src_mac{};
    MacAddr dst_mac{};
    Ipv6Addr src_ip{};
    Ipv6Addr dst_ip{};
    uint8_t next_hdr = 0;
    const uint8_t* payload = nullptr;
    size_t payload_len = 0;
};

bool ParseEthernetIpv6(const std::vector<uint8_t>& eth, ParsedIpv6Frame& out);

struct MdnsDiscoveryResult {
    std::optional<Ipv6Addr> peer_ipv6;
    std::optional<MacAddr> peer_mac;
    std::string hostname;
    std::string device_model;
    uint16_t companion_link_port = 0;
    uint16_t remoted_port = 0;
    uint16_t rdlink_port = 0;
    std::map<std::string, std::string> companion_txt;
};

// Parses an mDNS UDP payload and merges any discovered SRV/TXT/AAAA records into `out`.
void ParseMdnsPayload(
    const uint8_t* dns,
    size_t dns_len,
    const MacAddr& src_mac,
    MdnsDiscoveryResult& out);

}  // namespace sidecar::net
