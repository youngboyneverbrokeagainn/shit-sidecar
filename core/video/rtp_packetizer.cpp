#include "video/rtp_packetizer.h"

#include <algorithm>
#include <cstring>

namespace sidecar::video {

RtpPacketizer::RtpPacketizer(RtpPacketizerConfig cfg) : cfg_(cfg) {
    if (cfg_.max_payload_bytes < 64) {
        cfg_.max_payload_bytes = 64;
    }
}

std::vector<std::vector<uint8_t>> RtpPacketizer::SplitAnnexBNalUnits(
    const std::vector<uint8_t>& annexb) {
    std::vector<std::vector<uint8_t>> nals;
    const size_t n = annexb.size();
    size_t i = 0;

    auto find_start_code = [&](size_t pos, size_t& sc_len) -> size_t {
        while (pos + 3 <= n) {
            if (annexb[pos] == 0x00 && annexb[pos + 1] == 0x00) {
                if (annexb[pos + 2] == 0x01) {
                    sc_len = 3;
                    return pos;
                }
                if (pos + 4 <= n && annexb[pos + 2] == 0x00 && annexb[pos + 3] == 0x01) {
                    sc_len = 4;
                    return pos;
                }
            }
            ++pos;
        }
        sc_len = 0;
        return n;
    };

    size_t sc_len = 0;
    size_t start = find_start_code(i, sc_len);
    while (start < n) {
        size_t nal_begin = start + sc_len;
        size_t next_sc_len = 0;
        size_t next_start = find_start_code(nal_begin, next_sc_len);
        size_t nal_end = next_start;

        // Trim any trailing zero padding immediately preceding a 3-byte start code
        while (nal_end > nal_begin && annexb[nal_end - 1] == 0x00 && next_start < n) {
            --nal_end;
        }
        if (nal_end > nal_begin) {
            nals.emplace_back(annexb.begin() + static_cast<ptrdiff_t>(nal_begin),
                              annexb.begin() + static_cast<ptrdiff_t>(nal_end));
        }
        start = next_start;
        sc_len = next_sc_len;
    }
    return nals;
}

RtpPacket RtpPacketizer::BuildPacket(
    const uint8_t* payload,
    size_t len,
    uint32_t ts_90khz,
    bool marker) {
    RtpPacket pkt;
    pkt.sequence_number = seq_++;
    pkt.timestamp_90khz = ts_90khz;
    pkt.marker = marker;
    pkt.bytes.resize(12 + len);

    uint8_t* h = pkt.bytes.data();
    h[0] = 0x80;  // V=2, P=0, X=0, CC=0
    h[1] = static_cast<uint8_t>((marker ? 0x80u : 0x00u) | (cfg_.payload_type & 0x7Fu));
    h[2] = static_cast<uint8_t>((pkt.sequence_number >> 8) & 0xFF);
    h[3] = static_cast<uint8_t>(pkt.sequence_number & 0xFF);
    h[4] = static_cast<uint8_t>((ts_90khz >> 24) & 0xFF);
    h[5] = static_cast<uint8_t>((ts_90khz >> 16) & 0xFF);
    h[6] = static_cast<uint8_t>((ts_90khz >> 8) & 0xFF);
    h[7] = static_cast<uint8_t>(ts_90khz & 0xFF);
    h[8] = static_cast<uint8_t>((cfg_.ssrc >> 24) & 0xFF);
    h[9] = static_cast<uint8_t>((cfg_.ssrc >> 16) & 0xFF);
    h[10] = static_cast<uint8_t>((cfg_.ssrc >> 8) & 0xFF);
    h[11] = static_cast<uint8_t>(cfg_.ssrc & 0xFF);

    if (len > 0) {
        std::memcpy(h + 12, payload, len);
    }
    return pkt;
}

void RtpPacketizer::PacketizeH264Nal(
    const std::vector<uint8_t>& nal,
    uint32_t ts_90khz,
    bool is_last_nal,
    std::vector<RtpPacket>& out) {
    if (nal.empty()) return;

    // Single NAL unit mode (RFC 6184 Section 5.6)
    if (nal.size() <= cfg_.max_payload_bytes) {
        out.push_back(BuildPacket(nal.data(), nal.size(), ts_90khz, is_last_nal));
        return;
    }

    // FU-A fragmentation (RFC 6184 Section 5.8)
    const uint8_t nal_hdr = nal[0];
    const uint8_t fu_indicator = static_cast<uint8_t>((nal_hdr & 0xE0u) | 28u);  // Type 28 = FU-A
    const uint8_t nal_type = static_cast<uint8_t>(nal_hdr & 0x1Fu);

    const size_t max_frag = cfg_.max_payload_bytes - 2;
    size_t offset = 1;
    std::vector<uint8_t> buf;
    buf.reserve(cfg_.max_payload_bytes);

    while (offset < nal.size()) {
        const size_t chunk = std::min(max_frag, nal.size() - offset);
        const bool is_start = (offset == 1);
        const bool is_end = (offset + chunk >= nal.size());

        uint8_t fu_hdr = nal_type;
        if (is_start) fu_hdr |= 0x80u;
        if (is_end) fu_hdr |= 0x40u;

        buf.resize(2 + chunk);
        buf[0] = fu_indicator;
        buf[1] = fu_hdr;
        std::memcpy(buf.data() + 2, nal.data() + offset, chunk);

        out.push_back(BuildPacket(buf.data(), buf.size(), ts_90khz, is_last_nal && is_end));
        offset += chunk;
    }
}

void RtpPacketizer::PacketizeHevcNal(
    const std::vector<uint8_t>& nal,
    uint32_t ts_90khz,
    bool is_last_nal,
    std::vector<RtpPacket>& out) {
    if (nal.size() < 2) return;

    // Single NAL unit mode (RFC 7798 Section 4.4.1)
    if (nal.size() <= cfg_.max_payload_bytes) {
        out.push_back(BuildPacket(nal.data(), nal.size(), ts_90khz, is_last_nal));
        return;
    }

    // Fragmentation Unit FU (RFC 7798 Section 4.4.3 — Type 49)
    // HEVC 2-byte NAL header: F(1) | Type(6) | LayerId(6) | TID(3)
    const uint8_t b0 = nal[0];
    const uint8_t b1 = nal[1];
    const uint8_t nal_type = static_cast<uint8_t>((b0 >> 1) & 0x3Fu);

    // PayloadHdr sets Type = 49 (0x31), preserving F, LayerId, TID
    const uint8_t payload_hdr0 = static_cast<uint8_t>((b0 & 0x81u) | (49u << 1));
    const uint8_t payload_hdr1 = b1;

    const size_t max_frag = cfg_.max_payload_bytes - 3;
    size_t offset = 2;
    std::vector<uint8_t> buf;
    buf.reserve(cfg_.max_payload_bytes);

    while (offset < nal.size()) {
        const size_t chunk = std::min(max_frag, nal.size() - offset);
        const bool is_start = (offset == 2);
        const bool is_end = (offset + chunk >= nal.size());

        uint8_t fu_hdr = nal_type;
        if (is_start) fu_hdr |= 0x80u;
        if (is_end) fu_hdr |= 0x40u;

        buf.resize(3 + chunk);
        buf[0] = payload_hdr0;
        buf[1] = payload_hdr1;
        buf[2] = fu_hdr;
        std::memcpy(buf.data() + 3, nal.data() + offset, chunk);

        out.push_back(BuildPacket(buf.data(), buf.size(), ts_90khz, is_last_nal && is_end));
        offset += chunk;
    }
}

std::vector<RtpPacket> RtpPacketizer::PacketizeFrame(
    const std::vector<uint8_t>& annexb_frame,
    uint32_t timestamp_90khz) {
    auto nals = SplitAnnexBNalUnits(annexb_frame);
    std::vector<RtpPacket> packets;
    packets.reserve(nals.size() * 4);

    for (size_t i = 0; i < nals.size(); ++i) {
        const bool is_last = (i + 1 == nals.size());
        if (cfg_.codec == Codec::H264) {
            PacketizeH264Nal(nals[i], timestamp_90khz, is_last, packets);
        } else {
            PacketizeHevcNal(nals[i], timestamp_90khz, is_last, packets);
        }
    }
    return packets;
}

}  // namespace sidecar::video
