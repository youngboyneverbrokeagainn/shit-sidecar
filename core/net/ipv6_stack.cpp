#include "net/ipv6_stack.h"

#include <cstring>
#include <iomanip>
#include <set>
#include <sstream>

namespace sidecar::net {

namespace {

uint16_t ReadBe16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

void WriteBe16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[1] = static_cast<uint8_t>(v & 0xFF);
}

void WriteBe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
}

uint16_t InetChecksum(const uint8_t* data, size_t len, uint32_t initial_sum = 0) {
    uint32_t sum = initial_sum;
    size_t i = 0;
    while (i + 1 < len) {
        sum += static_cast<uint32_t>((static_cast<uint16_t>(data[i]) << 8) | data[i + 1]);
        i += 2;
    }
    if (i < len) {
        sum += static_cast<uint32_t>(data[i]) << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return static_cast<uint16_t>(~sum & 0xFFFFu);
}

uint32_t Ipv6PseudoSum(const Ipv6Addr& src, const Ipv6Addr& dst, uint32_t upper_len, uint8_t next_hdr) {
    uint8_t pseudo[40] = {};
    std::memcpy(pseudo, src.data(), 16);
    std::memcpy(pseudo + 16, dst.data(), 16);
    WriteBe32(pseudo + 32, upper_len);
    pseudo[39] = next_hdr;
    uint32_t sum = 0;
    for (size_t i = 0; i < 40; i += 2) {
        sum += static_cast<uint32_t>((static_cast<uint16_t>(pseudo[i]) << 8) | pseudo[i + 1]);
    }
    return sum;
}

std::string ReadDnsName(const uint8_t* msg, size_t msg_len, size_t& offset) {
    std::string out;
    bool jumped = false;
    size_t orig_next = offset;
    std::set<size_t> visited;

    while (offset < msg_len) {
        if (!visited.insert(offset).second) break;
        const uint8_t ln = msg[offset];
        if (ln == 0) {
            ++offset;
            if (!jumped) orig_next = offset;
            break;
        }
        if ((ln & 0xC0u) == 0xC0u && offset + 1 < msg_len) {
            const size_t ptr = (static_cast<size_t>(ln & 0x3Fu) << 8) | msg[offset + 1];
            if (!jumped) {
                orig_next = offset + 2;
                jumped = true;
            }
            offset = ptr;
            continue;
        }
        ++offset;
        if (offset + ln > msg_len) break;
        if (!out.empty()) out.push_back('.');
        out.append(reinterpret_cast<const char*>(msg + offset), ln);
        offset += ln;
        if (!jumped) orig_next = offset;
    }
    offset = orig_next;
    return out;
}

std::string ToLowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

}  // namespace

std::string FormatMac(const MacAddr& mac) {
    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (size_t i = 0; i < 6; ++i) {
        if (i) oss << ':';
        oss << std::setw(2) << static_cast<int>(mac[i]);
    }
    return oss.str();
}

std::string FormatIpv6(const Ipv6Addr& ip) {
    std::ostringstream oss;
    oss << std::hex;
    for (size_t i = 0; i < 16; i += 2) {
        if (i) oss << ':';
        oss << ReadBe16(ip.data() + i);
    }
    return oss.str();
}

MacAddr Ipv6MulticastMac(const Ipv6Addr& ip) {
    return {0x33, 0x33, ip[12], ip[13], ip[14], ip[15]};
}

std::vector<uint8_t> BuildEthernetIpv6(
    const MacAddr& dst_mac,
    const MacAddr& src_mac,
    const Ipv6Addr& src_ip,
    const Ipv6Addr& dst_ip,
    uint8_t next_hdr,
    uint8_t hop_limit,
    const uint8_t* payload,
    size_t payload_len) {
    std::vector<uint8_t> frame(14 + 40 + payload_len, 0);
    std::memcpy(frame.data(), dst_mac.data(), 6);
    std::memcpy(frame.data() + 6, src_mac.data(), 6);
    frame[12] = 0x86;
    frame[13] = 0xDD;

    uint8_t* ip6 = frame.data() + 14;
    WriteBe32(ip6, 0x60000000u);
    WriteBe16(ip6 + 4, static_cast<uint16_t>(payload_len));
    ip6[6] = next_hdr;
    ip6[7] = hop_limit;
    std::memcpy(ip6 + 8, src_ip.data(), 16);
    std::memcpy(ip6 + 24, dst_ip.data(), 16);

    if (payload_len > 0) {
        std::memcpy(ip6 + 40, payload, payload_len);
    }
    return frame;
}

std::vector<uint8_t> BuildRouterSolicitation() {
    uint8_t icmp[16] = {};
    icmp[0] = 133;  // Router Solicitation
    icmp[1] = 0;
    // Option: Source Link-Layer Address (type=1, len=1 -> 8 bytes)
    icmp[8] = 1;
    icmp[9] = 1;
    std::memcpy(icmp + 10, kHostMac.data(), 6);

    uint16_t csum = InetChecksum(icmp, sizeof(icmp), Ipv6PseudoSum(kHostIpv6, kMcastAllRouters, sizeof(icmp), 58));
    WriteBe16(icmp + 2, csum);
    return BuildEthernetIpv6(
        Ipv6MulticastMac(kMcastAllRouters), kHostMac, kHostIpv6, kMcastAllRouters, 58, 255, icmp, sizeof(icmp));
}

std::vector<uint8_t> BuildEchoRequest(
    const Ipv6Addr& dst_ip,
    const MacAddr& dst_mac,
    uint16_t id,
    uint16_t seq) {
    static constexpr char kTag[] = "shit-sidecar";
    uint8_t icmp[8 + 12] = {};
    icmp[0] = 128;  // Echo Request
    WriteBe16(icmp + 4, id);
    WriteBe16(icmp + 6, seq);
    std::memcpy(icmp + 8, kTag, 12);

    uint16_t csum = InetChecksum(icmp, sizeof(icmp), Ipv6PseudoSum(kHostIpv6, dst_ip, sizeof(icmp), 58));
    WriteBe16(icmp + 2, csum);
    return BuildEthernetIpv6(dst_mac, kHostMac, kHostIpv6, dst_ip, 58, 255, icmp, sizeof(icmp));
}

std::vector<uint8_t> BuildNeighborAdvertisement(
    const Ipv6Addr& dst_ip,
    const MacAddr& dst_mac,
    const Ipv6Addr& target_ip) {
    uint8_t icmp[32] = {};
    icmp[0] = 136;  // Neighbor Advertisement
    WriteBe32(icmp + 4, 0x60000000u);  // Solicited | Override
    std::memcpy(icmp + 8, target_ip.data(), 16);
    icmp[24] = 2;  // Target Link-Layer Address option
    icmp[25] = 1;
    std::memcpy(icmp + 26, kHostMac.data(), 6);

    uint16_t csum = InetChecksum(icmp, sizeof(icmp), Ipv6PseudoSum(kHostIpv6, dst_ip, sizeof(icmp), 58));
    WriteBe16(icmp + 2, csum);
    return BuildEthernetIpv6(dst_mac, kHostMac, kHostIpv6, dst_ip, 58, 255, icmp, sizeof(icmp));
}

std::vector<uint8_t> BuildUdpIpv6Frame(
    const MacAddr& dst_mac,
    const Ipv6Addr& dst_ip,
    uint16_t sport,
    uint16_t dport,
    const uint8_t* payload,
    size_t payload_len) {
    std::vector<uint8_t> udp(8 + payload_len, 0);
    WriteBe16(udp.data(), sport);
    WriteBe16(udp.data() + 2, dport);
    WriteBe16(udp.data() + 4, static_cast<uint16_t>(udp.size()));
    if (payload_len > 0) std::memcpy(udp.data() + 8, payload, payload_len);

    uint16_t csum = InetChecksum(
        udp.data(), udp.size(), Ipv6PseudoSum(kHostIpv6, dst_ip, static_cast<uint32_t>(udp.size()), 17));
    if (csum == 0) csum = 0xFFFF;
    WriteBe16(udp.data() + 6, csum);
    return BuildEthernetIpv6(dst_mac, kHostMac, kHostIpv6, dst_ip, 17, 255, udp.data(), udp.size());
}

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
    size_t payload_len) {
    std::vector<uint8_t> tcp(20 + payload_len, 0);
    WriteBe16(tcp.data(), sport);
    WriteBe16(tcp.data() + 2, dport);
    WriteBe32(tcp.data() + 4, seq);
    WriteBe32(tcp.data() + 8, ack);
    tcp[12] = 0x50;  // data offset = 5 (20 bytes)
    tcp[13] = flags;
    WriteBe16(tcp.data() + 14, window);
    if (payload_len > 0) std::memcpy(tcp.data() + 20, payload, payload_len);

    uint16_t csum = InetChecksum(
        tcp.data(), tcp.size(), Ipv6PseudoSum(kHostIpv6, dst_ip, static_cast<uint32_t>(tcp.size()), 6));
    WriteBe16(tcp.data() + 16, csum);
    return BuildEthernetIpv6(dst_mac, kHostMac, kHostIpv6, dst_ip, 6, 64, tcp.data(), tcp.size());
}

std::vector<uint8_t> BuildMdnsPtrQueryFrame(
    const std::vector<std::string>& service_names,
    bool unicast_response) {
    std::vector<uint8_t> dns(12, 0);
    WriteBe16(dns.data() + 4, static_cast<uint16_t>(service_names.size()));
    const uint16_t qclass = unicast_response ? 0x8001u : 0x0001u;

    for (const auto& name : service_names) {
        size_t pos = 0;
        while (pos < name.size()) {
            size_t dot = name.find('.', pos);
            if (dot == std::string::npos) dot = name.size();
            size_t ln = dot - pos;
            if (ln > 0 && ln < 64) {
                dns.push_back(static_cast<uint8_t>(ln));
                dns.insert(dns.end(), name.begin() + static_cast<ptrdiff_t>(pos), name.begin() + static_cast<ptrdiff_t>(dot));
            }
            pos = dot + 1;
        }
        dns.push_back(0);
        dns.push_back(0x00);
        dns.push_back(0x0C);  // PTR (12)
        dns.push_back(static_cast<uint8_t>((qclass >> 8) & 0xFF));
        dns.push_back(static_cast<uint8_t>(qclass & 0xFF));
    }
    return BuildUdpIpv6Frame(Ipv6MulticastMac(kMcastMdns), kMcastMdns, 5353, 5353, dns.data(), dns.size());
}

bool ParseEthernetIpv6(const std::vector<uint8_t>& eth, ParsedIpv6Frame& out) {
    if (eth.size() < 54) return false;
    if (eth[12] != 0x86 || eth[13] != 0xDD) return false;
    std::memcpy(out.dst_mac.data(), eth.data(), 6);
    std::memcpy(out.src_mac.data(), eth.data() + 6, 6);

    const uint8_t* ip6 = eth.data() + 14;
    if ((ip6[0] >> 4) != 6) return false;
    const uint16_t pay_len = ReadBe16(ip6 + 4);
    out.next_hdr = ip6[6];
    std::memcpy(out.src_ip.data(), ip6 + 8, 16);
    std::memcpy(out.dst_ip.data(), ip6 + 24, 16);
    if (54 + pay_len > eth.size()) return false;
    out.payload = ip6 + 40;
    out.payload_len = pay_len;
    return true;
}

void ParseMdnsPayload(
    const uint8_t* dns,
    size_t dns_len,
    const MacAddr& src_mac,
    MdnsDiscoveryResult& out) {
    if (dns_len < 12) return;
    const uint16_t qd = ReadBe16(dns + 4);
    const uint16_t an = ReadBe16(dns + 6);
    const uint16_t ns = ReadBe16(dns + 8);
    const uint16_t ar = ReadBe16(dns + 10);

    size_t off = 12;
    for (uint16_t i = 0; i < qd && off < dns_len; ++i) {
        ReadDnsName(dns, dns_len, off);
        off += 4;
    }

    const uint32_t total_rr = static_cast<uint32_t>(an) + ns + ar;
    for (uint32_t i = 0; i < total_rr && off < dns_len; ++i) {
        std::string rname = ReadDnsName(dns, dns_len, off);
        if (off + 10 > dns_len) break;
        const uint16_t rtype = ReadBe16(dns + off);
        const uint16_t rdlen = ReadBe16(dns + off + 8);
        off += 10;
        if (off + rdlen > dns_len) break;

        const size_t rdata_start = off;
        const std::string lname = ToLowerAscii(rname);

        if (rtype == 28 && rdlen == 16) {  // AAAA
            Ipv6Addr ip{};
            std::memcpy(ip.data(), dns + rdata_start, 16);
            out.peer_ipv6 = ip;
            out.peer_mac = src_mac;
            out.hostname = rname;
        } else if (rtype == 33 && rdlen >= 6) {  // SRV
            const uint16_t port = ReadBe16(dns + rdata_start + 4);
            if (lname.find("_companion-link._tcp") != std::string::npos) {
                out.companion_link_port = port;
            } else if (lname.find("_remoted._tcp") != std::string::npos) {
                out.remoted_port = port;
            } else if (lname.find("_rdlink._tcp") != std::string::npos) {
                out.rdlink_port = port;
            }
        } else if (rtype == 16) {  // TXT
            size_t p = rdata_start;
            const size_t end = rdata_start + rdlen;
            while (p < end) {
                uint8_t tl = dns[p++];
                if (p + tl > end) break;
                std::string entry(reinterpret_cast<const char*>(dns + p), tl);
                p += tl;
                size_t eq = entry.find('=');
                if (eq != std::string::npos) {
                    std::string k = entry.substr(0, eq);
                    std::string v = entry.substr(eq + 1);
                    if (lname.find("_device-info._tcp") != std::string::npos && k == "model") {
                        out.device_model = v;
                    } else if (lname.find("_companion-link._tcp") != std::string::npos) {
                        out.companion_txt[k] = v;
                    }
                }
            }
        }
        off = rdata_start + rdlen;
    }
}

}  // namespace sidecar::net
