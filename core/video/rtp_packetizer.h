#pragma once

#include <cstdint>
#include <vector>

#include "video/nvenc_encoder.h"

namespace sidecar::video {

struct RtpPacket {
    std::vector<uint8_t> bytes;  // Full 12-byte RTP header + payload
    uint16_t sequence_number = 0;
    uint32_t timestamp_90khz = 0;
    bool marker = false;
};

struct RtpPacketizerConfig {
    Codec codec = Codec::HEVC;
    uint8_t payload_type = 96;
    uint32_t ssrc = 0x51DEC401;
    // Max RTP payload bytes per packet (<= 1400 for standard Ethernet, or up to ~15800 for Apple 16014B NCM jumbo)
    size_t max_payload_bytes = 1400;
};

// Splits Annex-B H.264 (RFC 6184) or HEVC (RFC 7798) bitstreams produced by NVENC into
// wire-ready RTP packets using Single NAL Unit or FU-A (H.264) / FU (HEVC) fragmentation.
class RtpPacketizer {
public:
    explicit RtpPacketizer(RtpPacketizerConfig cfg);

    // Extracts raw NAL units (stripped of 0x000001 / 0x00000001 start codes) from Annex-B bytes.
    static std::vector<std::vector<uint8_t>> SplitAnnexBNalUnits(const std::vector<uint8_t>& annexb);

    // Packetizes one encoded access unit (video frame) into RTP packets.
    std::vector<RtpPacket> PacketizeFrame(
        const std::vector<uint8_t>& annexb_frame,
        uint32_t timestamp_90khz);

    uint16_t CurrentSequenceNumber() const { return seq_; }

private:
    RtpPacket BuildPacket(const uint8_t* payload, size_t len, uint32_t ts_90khz, bool marker);
    void PacketizeH264Nal(
        const std::vector<uint8_t>& nal,
        uint32_t ts_90khz,
        bool is_last_nal,
        std::vector<RtpPacket>& out);
    void PacketizeHevcNal(
        const std::vector<uint8_t>& nal,
        uint32_t ts_90khz,
        bool is_last_nal,
        std::vector<RtpPacket>& out);

    RtpPacketizerConfig cfg_;
    uint16_t seq_ = 1;
};

}  // namespace sidecar::video
