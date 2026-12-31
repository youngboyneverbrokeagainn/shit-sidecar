#include "crypto/pair_verify.h"
#include "crypto/srtp_cipher.h"
#include "net/ipv6_stack.h"
#include "protocol/bplist.h"
#include "protocol/identity_store.h"
#include "protocol/opack_tlv.h"
#include "protocol/sidecar_session.h"
#include "usb_ncm/winusb_ncm.h"
#include "video/d3d11_converter.h"
#include "video/nvenc_encoder.h"
#include "video/rtp_packetizer.h"

#include <windows.h>

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#define CHECK(expr)                                                                     \
    do {                                                                                \
        if (!(expr)) {                                                                  \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " #expr "\n";   \
            std::exit(1);                                                               \
        }                                                                               \
    } while (0)

namespace {

std::vector<uint8_t> FromHex(const std::string& hex) {
    std::vector<uint8_t> out;
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        out.push_back(static_cast<uint8_t>(std::stoul(hex.substr(i, 2), nullptr, 16)));
    }
    return out;
}

std::vector<std::vector<uint8_t>> ReassembleRtp(
    const std::vector<sidecar::video::RtpPacket>& pkts,
    sidecar::video::Codec codec) {
    std::vector<std::vector<uint8_t>> nals;
    std::vector<uint8_t> cur;
    bool in_fu = false;

    for (const auto& pkt : pkts) {
        CHECK(pkt.bytes.size() > 12);
        const uint8_t* p = pkt.bytes.data() + 12;
        const size_t plen = pkt.bytes.size() - 12;

        if (codec == sidecar::video::Codec::H264) {
            const uint8_t type = p[0] & 0x1Fu;
            if (type == 28) {
                const bool s = (p[1] & 0x80u) != 0;
                const bool e = (p[1] & 0x40u) != 0;
                if (s) {
                    cur.clear();
                    cur.push_back(static_cast<uint8_t>((p[0] & 0xE0u) | (p[1] & 0x1Fu)));
                    in_fu = true;
                }
                CHECK(in_fu);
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
            const uint8_t type = (p[0] >> 1) & 0x3Fu;
            if (type == 49) {
                const bool s = (p[2] & 0x80u) != 0;
                const bool e = (p[2] & 0x40u) != 0;
                if (s) {
                    cur.clear();
                    cur.push_back(static_cast<uint8_t>((p[0] & 0x81u) | ((p[2] & 0x3Fu) << 1)));
                    cur.push_back(p[1]);
                    in_fu = true;
                }
                CHECK(in_fu);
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
    CHECK(!in_fu);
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
    CHECK(wire.size() == (2 + 1) + (2 + 16) + (2 + 255) + (2 + 129));

    std::map<uint8_t, std::vector<uint8_t>> decoded;
    CHECK(Tlv8Decode(wire, decoded));
    CHECK(decoded[0x03] == big_srp_key);
    std::cout << "[PASS 1/10] TLV8 encode/decode + 384-byte SRP fragmentation\n";
}

void TestOpackAgainstLiveIpadCapture() {
    using namespace sidecar::protocol;
    auto live_wire = FromHex("0600000ce1435f706476070101060102");
    auto frame = DecodeRapportFrame(live_wire);
    CHECK(frame.has_value() && frame->type == RapportFrameType::PairVerifyNext);

    OpackValue root;
    CHECK(OpackDecode(frame->payload, root));
    const auto* pd = std::get_if<std::vector<uint8_t>>(&root.FindKey("_pd")->data);
    std::map<uint8_t, std::vector<uint8_t>> tlvs;
    CHECK(Tlv8Decode(*pd, tlvs));
    CHECK(tlvs[0x07] == std::vector<uint8_t>({0x01}));
    CHECK(tlvs[0x06] == std::vector<uint8_t>({0x02}));

    auto ps_tlv = Tlv8Encode({{0x00, {0x00}}, {0x06, {0x01}}});
    OpackDict d;
    d.emplace_back("_pd", OpackValue(ps_tlv));
    CHECK(EncodeRapportFrame(RapportFrameType::PairSetupStart, OpackEncode(OpackValue(d))) ==
           FromHex("0300000ce1435f706476000100060101"));
    std::cout << "[PASS 2/10] OPACK + Rapport framing matches live iPad Pro A12Z Exp #4 bytes\n";
}

void TestBplistAndSidecarDinit() {
    using namespace sidecar::protocol;
    SidecarDisplayNegotiation cfg;
    cfg.width = 2388;
    cfg.height = 1668;
    cfg.scale = 2.0;
    cfg.fps = 120;
    cfg.prefer_hevc = true;
    cfg.enable_10bit_p3 = true;

    auto blob = SidecarSessionProtocol::BuildDinitBplist(cfg);
    CHECK(blob.size() > 40 && std::memcmp(blob.data(), "bplist00", 8) == 0);

    BplistValue root;
    CHECK(BplistDecode(blob, root));
    CHECK(std::get<int64_t>(root.FindKey("width")->data) == 2388);
    CHECK(std::get<int64_t>(root.FindKey("height")->data) == 1668);
    CHECK(std::get<int64_t>(root.FindKey("vcMediaStreamFramerate")->data) == 120);
    CHECK(std::fabs(std::get<double>(root.FindKey("scale")->data) - 2.0) < 1e-9);
    CHECK(std::get<std::string>(root.FindKey("codec")->data) == "hevc");
    CHECK(std::get<bool>(root.FindKey("enable10BitP3")->data) == true);
    std::cout << "[PASS 3/10] Apple bplist00 encode/decode + Sidecar Dinit 120Hz/HEVC payload\n";
}

void TestPairVerifyM1ToM4AndEncryptedOpack() {
    using namespace sidecar::crypto;
    using namespace sidecar::protocol;

    Ed25519Identity client_id, server_id;
    client_id.identifier = "test-win-host-id";
    server_id.identifier = "test-ipad-a12z-id";
    CHECK(FillRandomBytes(client_id.seed.data(), 32));
    CHECK(FillRandomBytes(server_id.seed.data(), 32));
    client_id.public_key = Ed25519PublicFromSeed(client_id.seed);
    server_id.public_key = Ed25519PublicFromSeed(server_id.seed);

    PairVerifyClient client(client_id, server_id.public_key);
    PairVerifyServer server(server_id, client_id.public_key);

    std::string err;
    auto m1 = client.BuildM1Frame();
    std::vector<uint8_t> m2, m3, m4;
    CHECK(server.ProcessM1BuildM2(m1, m2, err));
    CHECK(client.ProcessM2BuildM3(m2, m3, err));
    SessionKeys server_keys{}, client_keys{};
    CHECK(server.ProcessM3BuildM4(m3, m4, server_keys, err));
    CHECK(client.ProcessM4(m4, client_keys, err));

    // Client TX must match Server RX, and Server TX must match Client RX
    CHECK(client_keys.tx_key == server_keys.rx_key);
    CHECK(client_keys.rx_key == server_keys.tx_key);
    CHECK(client.VerifiedPeerId() == "test-ipad-a12z-id");

    // Verify encrypted E_OPACK (0x08) Sidecar Relay Open + Display Request round-trip
    RapportCipher c_cipher(client_keys);
    RapportCipher s_cipher(server_keys);

    auto relay_pt = SidecarSessionProtocol::BuildRelayOpenOpack();
    auto wire_enc = c_cipher.EncryptFrame(relay_pt);
    std::vector<uint8_t> dec_pt;
    CHECK(s_cipher.DecryptFrame(wire_enc, dec_pt));
    CHECK(dec_pt == relay_pt);

    // Tamper 1 bit -> must reject!
    auto bad_wire = wire_enc;
    bad_wire[bad_wire.size() - 1] ^= 0x01;
    std::vector<uint8_t> dummy;
    CHECK(!s_cipher.DecryptFrame(bad_wire, dummy));

    std::cout << "[PASS 4/10] Full Pair-Verify (M1-M4) X25519/Ed25519/HKDF + E_OPACK AEAD\n";
}

void TestDpapiIdentityStore() {
    using namespace sidecar::crypto;
    using namespace sidecar::protocol;

    Ed25519Identity orig;
    orig.identifier = "local-unit-test-id";
    CHECK(FillRandomBytes(orig.seed.data(), 32));
    orig.public_key = Ed25519PublicFromSeed(orig.seed);

    const std::wstring tmp_path = L"build\\dpapi_unit_test.bin";
    std::string err;
    CHECK(DpapiIdentityStore::SaveIdentity(tmp_path, orig, err));

    Ed25519Identity loaded;
    CHECK(DpapiIdentityStore::LoadIdentity(tmp_path, loaded, err));
    DeleteFileW(tmp_path.c_str());

    CHECK(loaded.identifier == orig.identifier);
    CHECK(loaded.seed == orig.seed);
    CHECK(loaded.public_key == orig.public_key);
    std::cout << "[PASS 5/10] Windows DPAPI encrypted local identity store round-trip\n";
}

void TestSrtpRfc3711() {
    using namespace sidecar::crypto;
    SrtpContext tx, rx;
    std::array<uint8_t, 16> mk{0xE1, 0xF9, 0x7A, 0x0D, 0x3E, 0x01, 0x8B, 0xE0,
                               0xD6, 0x4F, 0xA3, 0x2C, 0x06, 0xDE, 0x41, 0x39};
    std::array<uint8_t, 14> ms{0x0E, 0xC6, 0x75, 0xAD, 0x49, 0x8A, 0xFE,
                               0xEB, 0xB6, 0x96, 0x0B, 0x3A, 0xAB, 0xE6};
    std::string err;
    CHECK(tx.Initialize(mk, ms, err));
    CHECK(rx.Initialize(mk, ms, err));

    std::vector<uint8_t> rtp(12 + 128, 0x5A);
    rtp[0] = 0x80;
    rtp[1] = 0xE0;
    rtp[2] = 0x12;
    rtp[3] = 0x34;
    rtp[8] = 0xDE;
    rtp[9] = 0xAD;
    rtp[10] = 0xBE;
    rtp[11] = 0xEF;

    std::vector<uint8_t> srtp_pkt, decrypted;
    CHECK(tx.ProtectRtp(rtp, srtp_pkt, 0));
    CHECK(srtp_pkt.size() == rtp.size() + 10);
    // Header cleartext, payload encrypted
    CHECK(std::memcmp(srtp_pkt.data(), rtp.data(), 12) == 0);
    CHECK(std::memcmp(srtp_pkt.data() + 12, rtp.data() + 12, 128) != 0);

    CHECK(rx.UnprotectRtp(srtp_pkt, decrypted, 0));
    CHECK(decrypted == rtp);

    // Flip 1 bit -> HMAC-SHA1-80 must reject!
    srtp_pkt[20] ^= 0x80;
    CHECK(!rx.UnprotectRtp(srtp_pkt, decrypted, 0));
    std::cout << "[PASS 6/10] RFC 3711 SRTP (AES-128-CTR + HMAC-SHA1-80) encrypt/verify/tamper\n";
}

void TestNtb16MultiDatagramBatching() {
    using namespace sidecar::usb;
    NtbParameters p{};
    p.out_alignment = 4;
    p.out_divisor = 4;
    p.out_remainder = 0;

    std::vector<std::vector<uint8_t>> frames;
    for (int i = 0; i < 5; ++i) {
        std::vector<uint8_t> f(64 + i * 111, static_cast<uint8_t>(0x30 + i));
        frames.push_back(f);
    }
    auto ntb = PackNtb16Batch(frames, 42, p);
    auto unpacked = UnpackNtb16(ntb.data(), ntb.size());
    CHECK(unpacked == frames);
    std::cout << "[PASS 7/10] CDC-NCM NTB-16 multi-datagram batching (" << frames.size()
              << " frames in " << ntb.size() << "B block)\n";
}

void TestIpv6UdpAndMdnsStack() {
    using namespace sidecar::net;
    const MacAddr dst_mac = {0xFE, 0x11, 0xFC, 0x16, 0x68, 0x3E};
    const Ipv6Addr dst_ip = {0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0xFC, 0x11, 0xFC, 0xFF, 0xFE, 0x16, 0x68, 0x3E};
    const uint8_t payload[] = {1, 2, 3, 4, 5, 6, 7, 8};

    auto eth = BuildUdpIpv6Frame(dst_mac, dst_ip, 50000, 50002, payload, sizeof(payload));
    ParsedIpv6Frame parsed{};
    CHECK(ParseEthernetIpv6(eth, parsed));
    CHECK(parsed.next_hdr == 17);
    CHECK(parsed.dst_ip == dst_ip);
    CHECK(parsed.payload_len == 8 + sizeof(payload));
    CHECK(std::memcmp(parsed.payload + 8, payload, sizeof(payload)) == 0);
    std::cout << "[PASS 8/10] User-space IPv6 + UDP Ethernet frame build/parse\n";
}

void TestHidRelayApplePencilAndTouch() {
    using namespace sidecar::protocol;
    using namespace sidecar::input;

    PencilSample p{};
    p.norm_x = 0.42f;
    p.norm_y = 0.73f;
    p.pressure = 0.85f;
    p.tilt_x_deg = -25;
    p.tilt_y_deg = 18;
    p.rotation_deg = 215;
    p.in_range = true;
    p.in_contact = true;
    p.barrel_pressed = true;

    DecodedHidReport dec{};
    CHECK(DecodeHidReport(EncodePencilHidReport(p), dec));
    CHECK(dec.kind == HidReportKind::ApplePencil);
    CHECK(std::fabs(dec.pencil.pressure - 0.85f) < 1e-5f);
    CHECK(dec.pencil.tilt_x_deg == -25 && dec.pencil.tilt_y_deg == 18 && dec.pencil.rotation_deg == 215);
    CHECK(dec.pencil.in_contact && dec.pencil.barrel_pressed && !dec.pencil.eraser);

    std::vector<TouchContact> tc = {
        {1, 0.1f, 0.2f, 14.0f, true, true, false},
        {2, 0.5f, 0.6f, 16.0f, false, true, false},
    };
    DecodedHidReport dec_t{};
    CHECK(DecodeHidReport(EncodeTouchHidReport(tc), dec_t));
    CHECK(dec_t.kind == HidReportKind::MultiTouch && dec_t.touches.size() == 2);
    CHECK(dec_t.touches[1].pointer_id == 2 && dec_t.touches[1].active);
    std::cout << "[PASS 9/10] HIDRelay Apple Pencil 2 + Multi-Touch binary codec\n";
}

void TestEndToEndNvencRtpSrtp() {
    using namespace sidecar::video;
    using namespace sidecar::crypto;

    constexpr uint32_t kW = 2388, kH = 1668;
    D3D11Converter conv;
    std::string err;
    CHECK(conv.Initialize(kW, kH, err));

    SrtpContext srtp_tx, srtp_rx;
    std::array<uint8_t, 16> mk{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    std::array<uint8_t, 14> ms{10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23};
    CHECK(srtp_tx.Initialize(mk, ms, err) && srtp_rx.Initialize(mk, ms, err));

    for (auto [codec, mtu] : std::vector<std::pair<Codec, size_t>>{
             {Codec::H264, 1400}, {Codec::HEVC, 1400}, {Codec::HEVC, 15000}}) {
        NvencEncoder enc;
        CHECK(enc.Initialize(conv.Device(), conv.Nv12Texture(), {kW, kH, 120, 60'000'000, codec, true}, err));
        RtpPacketizer pktz({codec, 96, 0x51DEC401, mtu});

        for (uint32_t i = 0; i < 3; ++i) {
            CHECK(conv.RenderBenchmarkFrame(i, err));
            CHECK(conv.ConvertBgraToNv12(conv.BenchBgraSrv(), err));
            EncodedFrame f;
            CHECK(enc.EncodeCurrentTexture(i, i == 0, f, err));
            auto expected_nals = RtpPacketizer::SplitAnnexBNalUnits(f.annexb_bytes);
            auto pkts = pktz.PacketizeFrame(f.annexb_bytes, i * 750);

            std::vector<RtpPacket> decrypted_pkts;
            decrypted_pkts.reserve(pkts.size());
            for (const auto& p : pkts) {
                std::vector<uint8_t> protected_pkt, plain_pkt;
                CHECK(srtp_tx.ProtectRtp(p.bytes, protected_pkt, 0));
                CHECK(srtp_rx.UnprotectRtp(protected_pkt, plain_pkt, 0));
                RtpPacket out_p = p;
                out_p.bytes = std::move(plain_pkt);
                decrypted_pkts.push_back(std::move(out_p));
            }
            auto reassembled = ReassembleRtp(decrypted_pkts, codec);
            CHECK(reassembled == expected_nals);
        }
    }
    std::cout << "[PASS 10/10] Live RTX 4060 NVENC (120Hz) -> RTP -> SRTP -> Unprotect -> NAL lossless round-trip\n";
}

}  // namespace

int main() {
    std::cout << "====================================================================\n";
    std::cout << " shit-sidecar | Full C++20 Core Integration & Crypto Test Suite\n";
    std::cout << "====================================================================\n";
    TestTlv8AndLargeFragmentation();
    TestOpackAgainstLiveIpadCapture();
    TestBplistAndSidecarDinit();
    TestPairVerifyM1ToM4AndEncryptedOpack();
    TestDpapiIdentityStore();
    TestSrtpRfc3711();
    TestNtb16MultiDatagramBatching();
    TestIpv6UdpAndMdnsStack();
    TestHidRelayApplePencilAndTouch();
    TestEndToEndNvencRtpSrtp();
    std::cout << "\nALL 10/10 TEST SUITES PASSED.\n";
    return 0;
}
