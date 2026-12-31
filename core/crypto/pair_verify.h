#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "protocol/opack_tlv.h"

namespace sidecar::crypto {

using Key32 = std::array<uint8_t, 32>;

// Cryptographically secure random bytes via Windows BCryptGenRandom
bool FillRandomBytes(uint8_t* dst, size_t len);

// HKDF-SHA512 (RFC 5869) built on Monocypher's constant-time SHA-512
std::vector<uint8_t> HkdfSha512(
    const uint8_t* ikm,
    size_t ikm_len,
    const std::string& salt,
    const std::string& info,
    size_t out_len);

// Generates an Ed25519 keypair from a 32-byte seed (RFC 8032)
Key32 Ed25519PublicFromSeed(const Key32& seed);

struct Ed25519Identity {
    std::string identifier;
    Key32 seed{};        // 32-byte Ed25519 private seed
    Key32 public_key{};  // 32-byte Ed25519 public key
};

struct SessionKeys {
    Key32 tx_key{};  // Local -> Remote ChaCha20-Poly1305 key
    Key32 rx_key{};  // Remote -> Local ChaCha20-Poly1305 key
};

// Stateful ChaCha20-Poly1305 cipher for encrypted Rapport E_OPACK (0x08) frames
class RapportCipher {
public:
    explicit RapportCipher(SessionKeys keys);

    // Encrypts OPACK plaintext into a complete 0x08 (E_OPACK) wire frame:
    //   [0x08 | 3-byte BE len(ct+16)] [ciphertext] [16-byte Poly1305 MAC]
    // 4-byte frame header is authenticated as AAD; 64-bit LE nonce increments per frame.
    std::vector<uint8_t> EncryptFrame(const std::vector<uint8_t>& plaintext_opack);

    // Verifies Poly1305 tag and decrypts an incoming 0x08 (E_OPACK) wire frame.
    bool DecryptFrame(
        const std::vector<uint8_t>& wire_frame,
        std::vector<uint8_t>& out_plaintext_opack);

private:
    SessionKeys keys_{};
    uint64_t tx_nonce_ = 0;
    uint64_t rx_nonce_ = 0;
};

// Standard Apple HAP / Rapport Pair-Verify (M1 -> M2 -> M3 -> M4) Client State Machine
class PairVerifyClient {
public:
    PairVerifyClient(Ed25519Identity local_id, std::optional<Key32> expected_peer_pub = std::nullopt);

    // Step 1: Produces PV_Start (0x05) wire frame containing M1 (ephemeral X25519 public key)
    std::vector<uint8_t> BuildM1Frame();

    // Step 2: Processes server's M2 (0x06) wire frame, verifies Ed25519 signature,
    // and produces M3 (0x06) wire frame.
    bool ProcessM2BuildM3(
        const std::vector<uint8_t>& m2_wire,
        std::vector<uint8_t>& out_m3_wire,
        std::string& out_error);

    // Step 3: Processes server's M4 (0x06) wire frame and derives final session keys.
    bool ProcessM4(
        const std::vector<uint8_t>& m4_wire,
        SessionKeys& out_keys,
        std::string& out_error);

    const std::string& VerifiedPeerId() const { return peer_id_; }
    const Key32& VerifiedPeerPub() const { return peer_ed25519_pub_; }

private:
    Ed25519Identity local_;
    std::optional<Key32> expected_peer_pub_;

    Key32 eph_sk_{};
    Key32 eph_pk_{};
    Key32 peer_eph_pk_{};
    Key32 shared_secret_{};
    Key32 verify_enc_key_{};
    std::string peer_id_;
    Key32 peer_ed25519_pub_{};
};

// Reference Pair-Verify Server for 100% real end-to-end cryptographic self-testing
class PairVerifyServer {
public:
    PairVerifyServer(Ed25519Identity server_id, Key32 trusted_client_pub);

    bool ProcessM1BuildM2(
        const std::vector<uint8_t>& m1_wire,
        std::vector<uint8_t>& out_m2_wire,
        std::string& out_error);

    bool ProcessM3BuildM4(
        const std::vector<uint8_t>& m3_wire,
        std::vector<uint8_t>& out_m4_wire,
        SessionKeys& out_keys,
        std::string& out_error);

private:
    Ed25519Identity server_;
    Key32 trusted_client_pub_{};
    Key32 eph_sk_{};
    Key32 eph_pk_{};
    Key32 client_eph_pk_{};
    Key32 shared_secret_{};
    Key32 verify_enc_key_{};
};

}  // namespace sidecar::crypto
