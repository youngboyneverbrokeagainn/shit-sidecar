#include "crypto/pair_verify.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cstring>

extern "C" {
#include "monocypher.h"
#include "monocypher-ed25519.h"
}

namespace sidecar::crypto {

namespace {

using namespace sidecar::protocol;

// Constant-time HMAC-SHA512 using Monocypher's SHA-512 primitives
void HmacSha512(
    const uint8_t* key,
    size_t key_len,
    const uint8_t* msg,
    size_t msg_len,
    uint8_t out[64]) {
    uint8_t key_block[128] = {};
    if (key_len > 128) {
        crypto_sha512(key_block, key, key_len);
    } else if (key_len > 0) {
        std::memcpy(key_block, key, key_len);
    }

    uint8_t ipad[128];
    uint8_t opad[128];
    for (size_t i = 0; i < 128; ++i) {
        ipad[i] = static_cast<uint8_t>(key_block[i] ^ 0x36u);
        opad[i] = static_cast<uint8_t>(key_block[i] ^ 0x5Cu);
    }

    uint8_t inner_hash[64];
    crypto_sha512_ctx ctx;
    crypto_sha512_init(&ctx);
    crypto_sha512_update(&ctx, ipad, 128);
    if (msg_len > 0) crypto_sha512_update(&ctx, msg, msg_len);
    crypto_sha512_final(&ctx, inner_hash);

    crypto_sha512_init(&ctx);
    crypto_sha512_update(&ctx, opad, 128);
    crypto_sha512_update(&ctx, inner_hash, 64);
    crypto_sha512_final(&ctx, out);

    crypto_wipe(key_block, sizeof(key_block));
    crypto_wipe(ipad, sizeof(ipad));
    crypto_wipe(opad, sizeof(opad));
    crypto_wipe(inner_hash, sizeof(inner_hash));
}

// Apple HAP / Rapport 12-byte IETF ChaCha20-Poly1305 nonce: 4 zero bytes + 8-byte label or LE counter
std::array<uint8_t, 12> MakeLabelNonce(const char label8[8]) {
    std::array<uint8_t, 12> n{};
    std::memcpy(n.data() + 4, label8, 8);
    return n;
}

std::array<uint8_t, 12> MakeCounterNonce(uint64_t counter) {
    std::array<uint8_t, 12> n{};
    for (int i = 0; i < 8; ++i) {
        n[4 + i] = static_cast<uint8_t>((counter >> (i * 8)) & 0xFF);
    }
    return n;
}

std::vector<uint8_t> AeadEncrypt(
    const Key32& key,
    const std::array<uint8_t, 12>& nonce,
    const uint8_t* aad,
    size_t aad_len,
    const std::vector<uint8_t>& pt) {
    std::vector<uint8_t> out(pt.size() + 16);
    uint8_t mac[16] = {};
    crypto_aead_ctx ctx{};
    crypto_aead_init_ietf(&ctx, key.data(), nonce.data());
    crypto_aead_write(
        &ctx,
        out.data(),
        mac,
        aad,
        aad_len,
        pt.empty() ? nullptr : pt.data(),
        pt.size());
    crypto_wipe(&ctx, sizeof(ctx));
    std::memcpy(out.data() + pt.size(), mac, 16);
    return out;
}

bool AeadDecrypt(
    const Key32& key,
    const std::array<uint8_t, 12>& nonce,
    const uint8_t* aad,
    size_t aad_len,
    const uint8_t* ct_and_mac,
    size_t total_len,
    std::vector<uint8_t>& out_pt) {
    if (total_len < 16) return false;
    const size_t ct_len = total_len - 16;
    out_pt.resize(ct_len);
    crypto_aead_ctx ctx{};
    crypto_aead_init_ietf(&ctx, key.data(), nonce.data());
    const int rc = crypto_aead_read(
        &ctx,
        out_pt.empty() ? nullptr : out_pt.data(),
        ct_and_mac + ct_len,
        aad,
        aad_len,
        ct_len ? ct_and_mac : nullptr,
        ct_len);
    crypto_wipe(&ctx, sizeof(ctx));
    if (rc != 0) {
        out_pt.clear();
        return false;
    }
    return true;
}

bool ExtractPdTlv(
    const std::vector<uint8_t>& wire,
    RapportFrameType expected_type,
    std::map<uint8_t, std::vector<uint8_t>>& out_tlvs,
    std::string& out_error) {
    auto f = DecodeRapportFrame(wire);
    if (!f.has_value()) {
        out_error = "Invalid Rapport 4-byte frame header.";
        return false;
    }
    if (f->type != expected_type) {
        out_error = "Unexpected Rapport frame type.";
        return false;
    }
    OpackValue root;
    if (!OpackDecode(f->payload, root)) {
        out_error = "Failed to decode Rapport OPACK payload.";
        return false;
    }
    const OpackValue* pd = root.FindKey("_pd");
    if (!pd) {
        out_error = "Missing '_pd' key in Rapport OPACK payload.";
        return false;
    }
    const auto* pd_bytes = std::get_if<std::vector<uint8_t>>(&pd->data);
    if (!pd_bytes || !Tlv8Decode(*pd_bytes, out_tlvs)) {
        out_error = "Failed to decode '_pd' TLV8 payload.";
        return false;
    }
    if (auto it = out_tlvs.find(static_cast<uint8_t>(TlvType::Error));
        it != out_tlvs.end() && !it->second.empty()) {
        out_error = "Peer returned TLV8 error code " + std::to_string(it->second[0]);
        return false;
    }
    return true;
}

std::vector<uint8_t> WrapPdTlv(RapportFrameType ftype, const std::vector<TlvItem>& items) {
    OpackDict d;
    d.emplace_back("_pd", OpackValue(Tlv8Encode(items)));
    return EncodeRapportFrame(ftype, OpackEncode(OpackValue(d)));
}

Key32 DeriveKey32(const Key32& secret, const std::string& salt, const std::string& info) {
    auto v = HkdfSha512(secret.data(), secret.size(), salt, info, 32);
    Key32 k{};
    std::memcpy(k.data(), v.data(), 32);
    return k;
}

}  // namespace

bool FillRandomBytes(uint8_t* dst, size_t len) {
    return BCryptGenRandom(
               nullptr,
               dst,
               static_cast<ULONG>(len),
               BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}

std::vector<uint8_t> HkdfSha512(
    const uint8_t* ikm,
    size_t ikm_len,
    const std::string& salt,
    const std::string& info,
    size_t out_len) {
    uint8_t prk[64] = {};
    HmacSha512(
        reinterpret_cast<const uint8_t*>(salt.data()),
        salt.size(),
        ikm,
        ikm_len,
        prk);

    std::vector<uint8_t> okm;
    okm.reserve(out_len);
    uint8_t prev[64] = {};
    size_t prev_len = 0;
    uint8_t counter = 1;

    while (okm.size() < out_len) {
        std::vector<uint8_t> input;
        input.reserve(prev_len + info.size() + 1);
        input.insert(input.end(), prev, prev + prev_len);
        input.insert(input.end(), info.begin(), info.end());
        input.push_back(counter++);

        HmacSha512(prk, 64, input.data(), input.size(), prev);
        prev_len = 64;
        const size_t take = std::min<size_t>(64, out_len - okm.size());
        okm.insert(okm.end(), prev, prev + take);
    }

    crypto_wipe(prk, sizeof(prk));
    crypto_wipe(prev, sizeof(prev));
    return okm;
}

Key32 Ed25519PublicFromSeed(const Key32& seed) {
    uint8_t secret_key[64] = {};
    uint8_t seed_copy[32];
    std::memcpy(seed_copy, seed.data(), 32);
    Key32 pub{};
    crypto_ed25519_key_pair(secret_key, pub.data(), seed_copy);
    crypto_wipe(secret_key, sizeof(secret_key));
    return pub;
}

// ---------------- RapportCipher (E_OPACK 0x08) ----------------

RapportCipher::RapportCipher(SessionKeys keys) : keys_(keys) {}

std::vector<uint8_t> RapportCipher::EncryptFrame(const std::vector<uint8_t>& plaintext_opack) {
    const uint32_t body_len = static_cast<uint32_t>(plaintext_opack.size() + 16);
    uint8_t hdr[4] = {
        static_cast<uint8_t>(RapportFrameType::EncryptedOpack),
        static_cast<uint8_t>((body_len >> 16) & 0xFF),
        static_cast<uint8_t>((body_len >> 8) & 0xFF),
        static_cast<uint8_t>(body_len & 0xFF),
    };
    auto ct = AeadEncrypt(keys_.tx_key, MakeCounterNonce(tx_nonce_++), hdr, 4, plaintext_opack);
    std::vector<uint8_t> wire;
    wire.reserve(4 + ct.size());
    wire.insert(wire.end(), hdr, hdr + 4);
    wire.insert(wire.end(), ct.begin(), ct.end());
    return wire;
}

bool RapportCipher::DecryptFrame(
    const std::vector<uint8_t>& wire_frame,
    std::vector<uint8_t>& out_plaintext_opack) {
    auto f = DecodeRapportFrame(wire_frame);
    if (!f.has_value() || f->type != RapportFrameType::EncryptedOpack) return false;
    return AeadDecrypt(
        keys_.rx_key,
        MakeCounterNonce(rx_nonce_++),
        wire_frame.data(),
        4,
        f->payload.data(),
        f->payload.size(),
        out_plaintext_opack);
}

// ---------------- PairVerifyClient ----------------

PairVerifyClient::PairVerifyClient(
    Ed25519Identity local_id,
    std::optional<Key32> expected_peer_pub)
    : local_(std::move(local_id)), expected_peer_pub_(expected_peer_pub) {}

std::vector<uint8_t> PairVerifyClient::BuildM1Frame() {
    FillRandomBytes(eph_sk_.data(), eph_sk_.size());
    crypto_x25519_public_key(eph_pk_.data(), eph_sk_.data());
    return WrapPdTlv(
        RapportFrameType::PairVerifyStart,
        {
            {static_cast<uint8_t>(TlvType::State), {0x01}},
            {static_cast<uint8_t>(TlvType::PublicKey), std::vector<uint8_t>(eph_pk_.begin(), eph_pk_.end())},
        });
}

bool PairVerifyClient::ProcessM2BuildM3(
    const std::vector<uint8_t>& m2_wire,
    std::vector<uint8_t>& out_m3_wire,
    std::string& out_error) {
    std::map<uint8_t, std::vector<uint8_t>> tlvs;
    if (!ExtractPdTlv(m2_wire, RapportFrameType::PairVerifyNext, tlvs, out_error)) return false;
    if (tlvs[static_cast<uint8_t>(TlvType::State)] != std::vector<uint8_t>({0x02})) {
        out_error = "Expected Pair-Verify M2 state.";
        return false;
    }
    const auto& spk = tlvs[static_cast<uint8_t>(TlvType::PublicKey)];
    const auto& enc = tlvs[static_cast<uint8_t>(TlvType::EncryptedData)];
    if (spk.size() != 32 || enc.size() < 16) {
        out_error = "Malformed M2 PublicKey or EncryptedData.";
        return false;
    }
    std::memcpy(peer_eph_pk_.data(), spk.data(), 32);

    // ECDH X25519 + HKDF-SHA512 verification encryption key
    crypto_x25519(shared_secret_.data(), eph_sk_.data(), peer_eph_pk_.data());
    verify_enc_key_ = DeriveKey32(shared_secret_, "Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info");

    // Decrypt M2 sub-TLV with "PV-Msg02"
    std::vector<uint8_t> sub_raw;
    if (!AeadDecrypt(verify_enc_key_, MakeLabelNonce("PV-Msg02"), nullptr, 0, enc.data(), enc.size(), sub_raw)) {
        out_error = "M2 ChaCha20-Poly1305 authentication failed.";
        return false;
    }
    std::map<uint8_t, std::vector<uint8_t>> sub;
    if (!Tlv8Decode(sub_raw, sub)) {
        out_error = "Failed to decode M2 inner TLV8.";
        return false;
    }
    const auto& sid = sub[static_cast<uint8_t>(TlvType::Identifier)];
    const auto& sig = sub[static_cast<uint8_t>(TlvType::Signature)];
    if (sid.empty() || sig.size() != 64) {
        out_error = "Missing server Identifier or 64-byte Ed25519 Signature in M2.";
        return false;
    }
    peer_id_.assign(reinterpret_cast<const char*>(sid.data()), sid.size());

    if (expected_peer_pub_.has_value()) {
        peer_ed25519_pub_ = *expected_peer_pub_;
        std::vector<uint8_t> server_info;
        server_info.reserve(32 + sid.size() + 32);
        server_info.insert(server_info.end(), peer_eph_pk_.begin(), peer_eph_pk_.end());
        server_info.insert(server_info.end(), sid.begin(), sid.end());
        server_info.insert(server_info.end(), eph_pk_.begin(), eph_pk_.end());

        if (crypto_ed25519_check(sig.data(), peer_ed25519_pub_.data(), server_info.data(), server_info.size()) != 0) {
            out_error = "M2 Ed25519 signature verification failed.";
            return false;
        }
    }

    // Build M3: sign client_info = eph_pk || local_id || peer_eph_pk
    std::vector<uint8_t> client_info;
    client_info.reserve(32 + local_.identifier.size() + 32);
    client_info.insert(client_info.end(), eph_pk_.begin(), eph_pk_.end());
    client_info.insert(client_info.end(), local_.identifier.begin(), local_.identifier.end());
    client_info.insert(client_info.end(), peer_eph_pk_.begin(), peer_eph_pk_.end());

    uint8_t ed_sk[64] = {};
    uint8_t ed_pk[32] = {};
    uint8_t seed_copy[32];
    std::memcpy(seed_copy, local_.seed.data(), 32);
    crypto_ed25519_key_pair(ed_sk, ed_pk, seed_copy);

    uint8_t client_sig[64] = {};
    crypto_ed25519_sign(client_sig, ed_sk, client_info.data(), client_info.size());
    crypto_wipe(ed_sk, sizeof(ed_sk));

    auto m3_sub = Tlv8Encode({
        {static_cast<uint8_t>(TlvType::Identifier),
         std::vector<uint8_t>(local_.identifier.begin(), local_.identifier.end())},
        {static_cast<uint8_t>(TlvType::Signature), std::vector<uint8_t>(client_sig, client_sig + 64)},
    });
    auto m3_enc = AeadEncrypt(verify_enc_key_, MakeLabelNonce("PV-Msg03"), nullptr, 0, m3_sub);
    out_m3_wire = WrapPdTlv(
        RapportFrameType::PairVerifyNext,
        {
            {static_cast<uint8_t>(TlvType::State), {0x03}},
            {static_cast<uint8_t>(TlvType::EncryptedData), m3_enc},
        });
    return true;
}

bool PairVerifyClient::ProcessM4(
    const std::vector<uint8_t>& m4_wire,
    SessionKeys& out_keys,
    std::string& out_error) {
    std::map<uint8_t, std::vector<uint8_t>> tlvs;
    if (!ExtractPdTlv(m4_wire, RapportFrameType::PairVerifyNext, tlvs, out_error)) return false;
    if (tlvs[static_cast<uint8_t>(TlvType::State)] != std::vector<uint8_t>({0x04})) {
        out_error = "Expected Pair-Verify M4 state.";
        return false;
    }

    out_keys.tx_key = DeriveKey32(shared_secret_, "Control-Salt", "Control-Write-Encryption-Key");
    out_keys.rx_key = DeriveKey32(shared_secret_, "Control-Salt", "Control-Read-Encryption-Key");
    return true;
}

// ---------------- PairVerifyServer (Reference Self-Test Responder) ----------------

PairVerifyServer::PairVerifyServer(Ed25519Identity server_id, Key32 trusted_client_pub)
    : server_(std::move(server_id)), trusted_client_pub_(trusted_client_pub) {}

bool PairVerifyServer::ProcessM1BuildM2(
    const std::vector<uint8_t>& m1_wire,
    std::vector<uint8_t>& out_m2_wire,
    std::string& out_error) {
    std::map<uint8_t, std::vector<uint8_t>> tlvs;
    if (!ExtractPdTlv(m1_wire, RapportFrameType::PairVerifyStart, tlvs, out_error)) return false;
    const auto& cpk = tlvs[static_cast<uint8_t>(TlvType::PublicKey)];
    if (cpk.size() != 32) {
        out_error = "Missing 32-byte client ephemeral key in M1.";
        return false;
    }
    std::memcpy(client_eph_pk_.data(), cpk.data(), 32);

    FillRandomBytes(eph_sk_.data(), eph_sk_.size());
    crypto_x25519_public_key(eph_pk_.data(), eph_sk_.data());
    crypto_x25519(shared_secret_.data(), eph_sk_.data(), client_eph_pk_.data());
    verify_enc_key_ = DeriveKey32(shared_secret_, "Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info");

    std::vector<uint8_t> server_info;
    server_info.insert(server_info.end(), eph_pk_.begin(), eph_pk_.end());
    server_info.insert(server_info.end(), server_.identifier.begin(), server_.identifier.end());
    server_info.insert(server_info.end(), client_eph_pk_.begin(), client_eph_pk_.end());

    uint8_t ed_sk[64] = {};
    uint8_t ed_pk[32] = {};
    uint8_t seed_copy[32];
    std::memcpy(seed_copy, server_.seed.data(), 32);
    crypto_ed25519_key_pair(ed_sk, ed_pk, seed_copy);

    uint8_t sig[64] = {};
    crypto_ed25519_sign(sig, ed_sk, server_info.data(), server_info.size());
    crypto_wipe(ed_sk, sizeof(ed_sk));

    auto m2_sub = Tlv8Encode({
        {static_cast<uint8_t>(TlvType::Identifier),
         std::vector<uint8_t>(server_.identifier.begin(), server_.identifier.end())},
        {static_cast<uint8_t>(TlvType::Signature), std::vector<uint8_t>(sig, sig + 64)},
    });
    auto m2_enc = AeadEncrypt(verify_enc_key_, MakeLabelNonce("PV-Msg02"), nullptr, 0, m2_sub);
    out_m2_wire = WrapPdTlv(
        RapportFrameType::PairVerifyNext,
        {
            {static_cast<uint8_t>(TlvType::State), {0x02}},
            {static_cast<uint8_t>(TlvType::PublicKey), std::vector<uint8_t>(eph_pk_.begin(), eph_pk_.end())},
            {static_cast<uint8_t>(TlvType::EncryptedData), m2_enc},
        });
    return true;
}

bool PairVerifyServer::ProcessM3BuildM4(
    const std::vector<uint8_t>& m3_wire,
    std::vector<uint8_t>& out_m4_wire,
    SessionKeys& out_keys,
    std::string& out_error) {
    std::map<uint8_t, std::vector<uint8_t>> tlvs;
    if (!ExtractPdTlv(m3_wire, RapportFrameType::PairVerifyNext, tlvs, out_error)) return false;
    const auto& enc = tlvs[static_cast<uint8_t>(TlvType::EncryptedData)];
    std::vector<uint8_t> sub_raw;
    if (!AeadDecrypt(verify_enc_key_, MakeLabelNonce("PV-Msg03"), nullptr, 0, enc.data(), enc.size(), sub_raw)) {
        out_error = "Server failed to decrypt M3.";
        return false;
    }
    std::map<uint8_t, std::vector<uint8_t>> sub;
    if (!Tlv8Decode(sub_raw, sub)) {
        out_error = "Server failed to decode M3 sub-TLV.";
        return false;
    }
    const auto& cid = sub[static_cast<uint8_t>(TlvType::Identifier)];
    const auto& sig = sub[static_cast<uint8_t>(TlvType::Signature)];
    if (cid.empty() || sig.size() != 64) {
        out_error = "Server M3 missing Identifier/Signature.";
        return false;
    }

    std::vector<uint8_t> client_info;
    client_info.insert(client_info.end(), client_eph_pk_.begin(), client_eph_pk_.end());
    client_info.insert(client_info.end(), cid.begin(), cid.end());
    client_info.insert(client_info.end(), eph_pk_.begin(), eph_pk_.end());

    if (crypto_ed25519_check(sig.data(), trusted_client_pub_.data(), client_info.data(), client_info.size()) != 0) {
        out_error = "Server rejected M3 Ed25519 signature.";
        return false;
    }

    out_m4_wire = WrapPdTlv(
        RapportFrameType::PairVerifyNext,
        {{static_cast<uint8_t>(TlvType::State), {0x04}}});

    // Server TX = Control-Read, Server RX = Control-Write (exact mirror of client)
    out_keys.rx_key = DeriveKey32(shared_secret_, "Control-Salt", "Control-Write-Encryption-Key");
    out_keys.tx_key = DeriveKey32(shared_secret_, "Control-Salt", "Control-Read-Encryption-Key");
    return true;
}

}  // namespace sidecar::crypto
