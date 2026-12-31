#include "protocol/opack_tlv.h"
#include "video/d3d11_converter.h"
#include "video/nvenc_encoder.h"
#include "video/rtp_packetizer.h"

#include <cassert>
#include <cstring>
#include <iostream>
#include <map>
#include <string>
#include <vector>

namespace {

std::vector<uint8_t> FromHex(const std::string& hex) {
    std::vector<uint8_t> out;
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        out.push_back(static_cast<uint8_t>(std::stoul(hex.substr(i, 2), nullptr, 16)));
    }
    return out;
}

// Reassembles RFC 6184 H.264 or RFC 7798 HEVC RTP packets back into raw NAL units
std::vector<std::vector<uint8_t>> ReassembleRtp(
    const std::vector<sidecar::video::RtpPacket>& pkts,
    sidecar::video::Codec codec) {
    std::vector<std::vector<uint8_t>> nals;
    std::vector<uint8_t> cur;
    bool in_fu = false;

    for (const auto& pkt : pkts) {
        assert(pkt.bytes.size() > 12);
        const uint8_t* p = pkt.bytes.data() + 12;
        const size_t plen = pkt.bytes.size() - 12;

        if (codec == sidecar::video::Codec::H264) {
            const uint8_t type = p[0] & 0x1Fu;
            if (type == 28) {  // FU-A
                assert(plen >= 2);
                const bool s = (p[1] & 0x80u) != 0;
                const bool e = (p[1] & 0x40u) != 0;
                if (s) {
                    cur.clear();
                    cur.push_back(static_cast<uint8_t>((p[0] & 0xE0u) | (p[1] & 0x1Fu)));
                    in_fu = true;
                }
                assert(in_fu);
                cur.insert(cur.end(), p + 2, p + plen);
                if (e) {
                    nals.push_back(cur);
                    cur.clear();
                    in_fu = false;
                }
            } else {
                nals.emplace_back(p, p + plen);
            }
        } else {
            assert(plen >= 2);
            const uint8_t type = (p[0] >> 1) & 0x3Fu;
            if (type == 49) {  // HEVC FU
                assert(plen >= 3);
                const bool s = (p[2] & 0x80u) != 0;
                const bool e = (p[2] & 0x40u) != 0;
                if (s) {
                    cur.clear();
                    uint8_t orig0 = static_cast<uint8_t>((p[0] & 0x81u) | ((p[2] & 0x3Fu) << 1));
                    cur.push_back(orig0);
                    cur.push_back(p[1]);
                    in_fu = true;
                }
                assert(in_fu);
                cur.insert(cur.end(), p + 3, p + plen);
                if (e) {
                    nals.push_back(cur);
                    cur.clear();
                    in_fu = false;
                }
            } else {
                nals.emplace_back(p, p + plen);
            }
        }
    }
    assert(!in_fu);
    return nals;
}

void TestTlv8AndLargeFragmentation() {
    using namespace sidecar::protocol;
    std::vector<uint8_t> big_srp_key(384);
    for (size_t i = 0; i < big_srp_key.size(); ++i) big_srp_key[i] = static_cast<uint8_t>(i & 0xFF);

    auto wire = Tlv8Encode({
        {static_cast<uint8_t>(TlvType::State), {0x02}},
        {static_cast<uint8_t>(TlvType::Salt), std::vector<uint8_t>(16, 0xAB)},
        {static_cast<uint8_t>(TlvType::PublicKey), big_srp_key},
    });
    // 384 bytes must be split across 255 + 129 chunks (4 extra TLV header bytes)
    assert(wire.size() == (2 + 1) + (2 + 16) + (2 + 255) + (2 + 129));

    std::map<uint8_t, std::vector<uint8_t>> decoded;
    assert(Tlv8Decode(wire, decoded));
    assert(decoded[0x06] == std::vector<uint8_t>({0x02}));
    assert(decoded[0x02].size() == 16);
    assert(decoded[0x03] == big_srp_key);
    std::cout << "[PASS] TLV8 encode/decode + 384-byte SRP fragmentation\n";
}

void TestOpackAgainstLiveIpadCapture() {
    using namespace sidecar::protocol;

    // Exact Rapport PV_Next error frame captured live from iPad Pro 11" (A12Z) in Experiment #4:
    // Frame header: 06 00000c | Payload: e1 43 5f7064 76 07 01 01 06 01 02
    auto live_wire = FromHex("0600000ce1435f706476070101060102");
    auto frame = DecodeRapportFrame(live_wire);
    assert(frame.has_value());
    assert(frame->type == RapportFrameType::PairVerifyNext);

    OpackValue root;
    assert(OpackDecode(frame->payload, root));
    const OpackValue* pd = root.FindKey("_pd");
    assert(pd != nullptr);
    const auto* pd_bytes = std::get_if<std::vector<uint8_t>>(&pd->data);
    assert(pd_bytes != nullptr);

    std::map<uint8_t, std::vector<uint8_t>> tlvs;
    assert(Tlv8Decode(*pd_bytes, tlvs));
    assert(tlvs[static_cast<uint8_t>(TlvType::Error)] == std::vector<uint8_t>({0x01}));
    assert(tlvs[static_cast<uint8_t>(TlvType::State)] == std::vector<uint8_t>({0x02}));

    // Verify exact byte-for-byte re-encoding of our PS_Start M1 frame from Experiment #4
    auto ps_tlv = Tlv8Encode({
        {static_cast<uint8_t>(TlvType::Method), {0x00}},
        {static_cast<uint8_t>(TlvType::State), {0x01}},
    });
    OpackDict dict;
    dict.emplace_back("_pd", OpackValue(ps_tlv));
    auto ps_wire = EncodeRapportFrame(RapportFrameType::PairSetupStart, OpackEncode(OpackValue(dict)));
    assert(ps_wire == FromHex("0300000ce1435f706476000100060101"));
    std::cout << "[PASS] OPACK + Rapport framing matches live iPad Pro A12Z Experiment #4 bytes\n";
}

void TestEndToEndNvencToRtp(sidecar::video::Codec codec, const char* name, size_t mtu) {
    using namespace sidecar::video;
    constexpr uint32_t kW = 2388;
    constexpr uint32_t kH = 1668;

    D3D11Converter conv;
    std::string err;
    assert(conv.Initialize(kW, kH, err));

    NvencEncoder enc;
    EncoderConfig cfg{kW, kH, 120, 60'000'000, codec, true};
    assert(enc.Initialize(conv.Device(), conv.Nv12Texture(), cfg, err));

    RtpPacketizer pktz({codec, 96, 0x51DEC401, mtu});
    size_t total_pkts = 0;

    for (uint32_t i = 0; i < 5; ++i) {
        assert(conv.RenderBenchmarkFrame(i, err));
        assert(conv.ConvertBgraToNv12(conv.BenchBgraSrv(), err));
        EncodedFrame f;
        assert(enc.EncodeCurrentTexture(i, i == 0, f, err));

        auto expected_nals = RtpPacketizer::SplitAnnexBNalUnits(f.annexb_bytes);
        assert(!expected_nals.empty());

        uint32_t ts_90khz = i * (90000 / cfg.fps);
        auto pkts = pktz.PacketizeFrame(f.annexb_bytes, ts_90khz);
        assert(!pkts.empty());
        assert(pkts.back().marker == true);
        total_pkts += pkts.size();

        auto reassembled = ReassembleRtp(pkts, codec);
        assert(reassembled.size() == expected_nals.size());
        for (size_t k = 0; k < expected_nals.size(); ++k) {
            assert(reassembled[k] == expected_nals[k]);
        }
    }
    std::cout << "[PASS] End-to-End RTX 4060 NVENC -> " << name
              << " RTP (MTU=" << mtu << "B) lossless round-trip (" << total_pkts << " pkts)\n";
}

}  // namespace

int main() {
    std::cout << "====================================================================\n";
    std::cout << " shit-sidecar | C++20 Protocol + RTX 4060 NVENC -> RTP Test Suite\n";
    std::cout << "====================================================================\n";
    TestTlv8AndLargeFragmentation();
    TestOpackAgainstLiveIpadCapture();
    TestEndToEndNvencToRtp(sidecar::video::Codec::H264, "H.264 RFC 6184", 1400);
    TestEndToEndNvencToRtp(sidecar::video::Codec::HEVC, "HEVC RFC 7798", 1400);
    TestEndToEndNvencToRtp(sidecar::video::Codec::HEVC, "HEVC RFC 7798 Jumbo NCM", 15000);
    std::cout << "\nALL TESTS PASSED.\n";
    return 0;
}
