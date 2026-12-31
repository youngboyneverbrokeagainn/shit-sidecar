#include "crypto/srtp_cipher.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cstring>

namespace sidecar::crypto {

namespace {

uint32_t ReadBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint16_t ReadBe16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

void WriteBe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
}

bool ConstantTimeEqual(const uint8_t* a, const uint8_t* b, size_t len) {
    uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i) diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    return diff == 0;
}

}  // namespace

SrtpContext::~SrtpContext() {
    Shutdown();
}

void SrtpContext::Shutdown() {
    if (session_enc_key_) {
        BCryptDestroyKey(reinterpret_cast<BCRYPT_KEY_HANDLE>(session_enc_key_));
        session_enc_key_ = nullptr;
    }
    if (aes_alg_) {
        BCryptCloseAlgorithmProvider(reinterpret_cast<BCRYPT_ALG_HANDLE>(aes_alg_), 0);
        aes_alg_ = nullptr;
    }
    if (hmac_alg_) {
        BCryptCloseAlgorithmProvider(reinterpret_cast<BCRYPT_ALG_HANDLE>(hmac_alg_), 0);
        hmac_alg_ = nullptr;
    }
    SecureZeroMemory(session_salt_.data(), session_salt_.size());
    SecureZeroMemory(session_auth_key_.data(), session_auth_key_.size());
    initialized_ = false;
}

bool SrtpContext::AesEcbEncryptBlock(void* key_handle, const uint8_t in[16], uint8_t out[16]) const {
    ULONG done = 0;
    NTSTATUS st = BCryptEncrypt(
        reinterpret_cast<BCRYPT_KEY_HANDLE>(key_handle),
        const_cast<PUCHAR>(in),
        16,
        nullptr,
        nullptr,
        0,
        out,
        16,
        &done,
        0);
    return st == 0 && done == 16;
}

bool SrtpContext::DeriveSessionKeys(
    const std::array<uint8_t, 16>& master_key,
    const std::array<uint8_t, 14>& master_salt,
    std::string& out_error) {
    BCRYPT_KEY_HANDLE master_handle = nullptr;
    if (BCryptGenerateSymmetricKey(
            reinterpret_cast<BCRYPT_ALG_HANDLE>(aes_alg_),
            &master_handle,
            nullptr,
            0,
            const_cast<PUCHAR>(master_key.data()),
            16,
            0) != 0) {
        out_error = "BCryptGenerateSymmetricKey(master) failed.";
        return false;
    }

    auto prf_derive = [&](uint8_t label, uint8_t* out, size_t out_len) -> bool {
        // RFC 3711 Section 4.3.1: x = (label << 48) XOR master_salt (with r=0)
        uint8_t x[16] = {};
        std::memcpy(x, master_salt.data(), 14);
        x[7] ^= label;

        size_t pos = 0;
        uint16_t ctr = 0;
        while (pos < out_len) {
            uint8_t iv[16];
            std::memcpy(iv, x, 16);
            iv[14] = static_cast<uint8_t>((ctr >> 8) & 0xFF);
            iv[15] = static_cast<uint8_t>(ctr & 0xFF);
            ++ctr;
            uint8_t block[16];
            if (!AesEcbEncryptBlock(master_handle, iv, block)) return false;
            const size_t take = std::min<size_t>(16, out_len - pos);
            std::memcpy(out + pos, block, take);
            pos += take;
        }
        return true;
    };

    std::array<uint8_t, 16> enc_key{};
    bool ok = prf_derive(0x00, enc_key.data(), 16) &&
              prf_derive(0x01, session_auth_key_.data(), 20) &&
              prf_derive(0x02, session_salt_.data(), 14);
    BCryptDestroyKey(master_handle);
    if (!ok) {
        out_error = "RFC 3711 SRTP session key derivation failed.";
        return false;
    }

    BCRYPT_KEY_HANDLE sk = nullptr;
    if (BCryptGenerateSymmetricKey(
            reinterpret_cast<BCRYPT_ALG_HANDLE>(aes_alg_),
            &sk,
            nullptr,
            0,
            enc_key.data(),
            16,
            0) != 0) {
        SecureZeroMemory(enc_key.data(), enc_key.size());
        out_error = "BCryptGenerateSymmetricKey(session) failed.";
        return false;
    }
    SecureZeroMemory(enc_key.data(), enc_key.size());
    session_enc_key_ = sk;
    return true;
}

bool SrtpContext::Initialize(
    const std::array<uint8_t, 16>& master_key,
    const std::array<uint8_t, 14>& master_salt,
    std::string& out_error) {
    Shutdown();

    BCRYPT_ALG_HANDLE aes = nullptr;
    if (BCryptOpenAlgorithmProvider(&aes, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) {
        out_error = "BCryptOpenAlgorithmProvider(AES) failed.";
        return false;
    }
    if (BCryptSetProperty(
            aes,
            BCRYPT_CHAINING_MODE,
            reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_ECB)),
            static_cast<ULONG>(sizeof(BCRYPT_CHAIN_MODE_ECB)),
            0) != 0) {
        BCryptCloseAlgorithmProvider(aes, 0);
        out_error = "BCryptSetProperty(ECB) failed.";
        return false;
    }
    aes_alg_ = aes;

    BCRYPT_ALG_HANDLE hmac = nullptr;
    if (BCryptOpenAlgorithmProvider(&hmac, BCRYPT_SHA1_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0) {
        Shutdown();
        out_error = "BCryptOpenAlgorithmProvider(HMAC-SHA1) failed.";
        return false;
    }
    hmac_alg_ = hmac;

    if (!DeriveSessionKeys(master_key, master_salt, out_error)) {
        Shutdown();
        return false;
    }

    initialized_ = true;
    return true;
}

bool SrtpContext::ComputeHmacSha1Tag80(
    const uint8_t* data,
    size_t len,
    uint32_t roc,
    uint8_t out_tag[10]) const {
    BCRYPT_HASH_HANDLE h = nullptr;
    if (BCryptCreateHash(
            reinterpret_cast<BCRYPT_ALG_HANDLE>(hmac_alg_),
            &h,
            nullptr,
            0,
            const_cast<PUCHAR>(session_auth_key_.data()),
            20,
            0) != 0) {
        return false;
    }
    uint8_t roc_be[4];
    WriteBe32(roc_be, roc);
    uint8_t digest[20] = {};
    bool ok = (BCryptHashData(h, const_cast<PUCHAR>(data), static_cast<ULONG>(len), 0) == 0) &&
              (BCryptHashData(h, roc_be, 4, 0) == 0) &&
              (BCryptFinishHash(h, digest, 20, 0) == 0);
    BCryptDestroyHash(h);
    if (ok) std::memcpy(out_tag, digest, 10);
    return ok;
}

bool SrtpContext::ApplyAesCtr(
    uint8_t* payload,
    size_t payload_len,
    uint32_t ssrc,
    uint64_t pkt_index) const {
    // RFC 3711 Section 4.1.1: IV = (k_s * 2^16) XOR (SSRC * 2^64) XOR (i * 2^16)
    uint8_t iv[16] = {};
    std::memcpy(iv, session_salt_.data(), 14);
    iv[4] ^= static_cast<uint8_t>((ssrc >> 24) & 0xFF);
    iv[5] ^= static_cast<uint8_t>((ssrc >> 16) & 0xFF);
    iv[6] ^= static_cast<uint8_t>((ssrc >> 8) & 0xFF);
    iv[7] ^= static_cast<uint8_t>(ssrc & 0xFF);
    for (int i = 0; i < 6; ++i) {
        iv[8 + i] ^= static_cast<uint8_t>((pkt_index >> ((5 - i) * 8)) & 0xFF);
    }

    size_t pos = 0;
    uint16_t block_ctr = 0;
    while (pos < payload_len) {
        uint8_t ctr_iv[16];
        std::memcpy(ctr_iv, iv, 16);
        ctr_iv[14] = static_cast<uint8_t>((block_ctr >> 8) & 0xFF);
        ctr_iv[15] = static_cast<uint8_t>(block_ctr & 0xFF);
        ++block_ctr;

        uint8_t ks[16];
        if (!AesEcbEncryptBlock(session_enc_key_, ctr_iv, ks)) return false;
        const size_t take = std::min<size_t>(16, payload_len - pos);
        for (size_t i = 0; i < take; ++i) {
            payload[pos + i] ^= ks[i];
        }
        pos += take;
    }
    return true;
}

bool SrtpContext::ProtectRtp(
    const std::vector<uint8_t>& rtp_in,
    std::vector<uint8_t>& srtp_out,
    uint32_t roc) {
    if (!initialized_ || rtp_in.size() < 12) return false;
    const uint16_t seq = ReadBe16(rtp_in.data() + 2);
    const uint32_t ssrc = ReadBe32(rtp_in.data() + 8);
    const uint64_t idx = (static_cast<uint64_t>(roc) << 16) | seq;

    srtp_out.resize(rtp_in.size() + 10);
    std::memcpy(srtp_out.data(), rtp_in.data(), rtp_in.size());

    if (rtp_in.size() > 12) {
        if (!ApplyAesCtr(srtp_out.data() + 12, rtp_in.size() - 12, ssrc, idx)) return false;
    }
    return ComputeHmacSha1Tag80(srtp_out.data(), rtp_in.size(), roc, srtp_out.data() + rtp_in.size());
}

bool SrtpContext::UnprotectRtp(
    const std::vector<uint8_t>& srtp_in,
    std::vector<uint8_t>& rtp_out,
    uint32_t roc) {
    if (!initialized_ || srtp_in.size() < 22) return false;
    const size_t rtp_len = srtp_in.size() - 10;

    uint8_t expected_tag[10];
    if (!ComputeHmacSha1Tag80(srtp_in.data(), rtp_len, roc, expected_tag)) return false;
    if (!ConstantTimeEqual(expected_tag, srtp_in.data() + rtp_len, 10)) return false;

    const uint16_t seq = ReadBe16(srtp_in.data() + 2);
    const uint32_t ssrc = ReadBe32(srtp_in.data() + 8);
    const uint64_t idx = (static_cast<uint64_t>(roc) << 16) | seq;

    rtp_out.assign(srtp_in.begin(), srtp_in.begin() + static_cast<ptrdiff_t>(rtp_len));
    if (rtp_len > 12) {
        if (!ApplyAesCtr(rtp_out.data() + 12, rtp_len - 12, ssrc, idx)) return false;
    }
    return true;
}

}  // namespace sidecar::crypto
