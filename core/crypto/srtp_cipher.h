#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace sidecar::crypto {

// Standard RFC 3711 SRTP (AES_CM_128_HMAC_SHA1_80) powered by Windows CNG (bcrypt.lib).
// Zero external dependencies; encrypts RTP payloads in-place and appends/verifies 10-byte auth tags.
class SrtpContext {
public:
    SrtpContext() = default;
    ~SrtpContext();

    SrtpContext(const SrtpContext&) = delete;
    SrtpContext& operator=(const SrtpContext&) = delete;

    // master_key: 16-byte AES-128 key, master_salt: 14-byte SRTP salt
    bool Initialize(
        const std::array<uint8_t, 16>& master_key,
        const std::array<uint8_t, 14>& master_salt,
        std::string& out_error);

    // Encrypts RTP payload (leaves 12-byte RTP header cleartext) and appends 10-byte HMAC-SHA1-80 tag.
    bool ProtectRtp(const std::vector<uint8_t>& rtp_in, std::vector<uint8_t>& srtp_out, uint32_t roc = 0);

    // Verifies 10-byte HMAC-SHA1-80 tag and decrypts SRTP packet back to cleartext RTP.
    bool UnprotectRtp(const std::vector<uint8_t>& srtp_in, std::vector<uint8_t>& rtp_out, uint32_t roc = 0);

    void Shutdown();

private:
    bool AesEcbEncryptBlock(void* key_handle, const uint8_t in[16], uint8_t out[16]) const;
    bool DeriveSessionKeys(
        const std::array<uint8_t, 16>& master_key,
        const std::array<uint8_t, 14>& master_salt,
        std::string& out_error);
    bool ComputeHmacSha1Tag80(
        const uint8_t* data,
        size_t len,
        uint32_t roc,
        uint8_t out_tag[10]) const;
    bool ApplyAesCtr(uint8_t* payload, size_t payload_len, uint32_t ssrc, uint64_t pkt_index) const;

    void* aes_alg_ = nullptr;
    void* hmac_alg_ = nullptr;
    void* session_enc_key_ = nullptr;
    std::array<uint8_t, 14> session_salt_{};
    std::array<uint8_t, 20> session_auth_key_{};
    bool initialized_ = false;
};

}  // namespace sidecar::crypto
