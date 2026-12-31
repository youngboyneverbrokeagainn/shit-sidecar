#pragma once

#include <string>
#include <vector>

#include "crypto/pair_verify.h"

namespace sidecar::protocol {

// Encrypts and decrypts user-supplied local Rapport identity material on Windows
// using the current user's Windows DPAPI key (CryptProtectData / CryptUnprotectData).
class DpapiIdentityStore {
public:
    static bool ProtectBytes(
        const std::vector<uint8_t>& plaintext,
        std::vector<uint8_t>& out_dpapi_blob,
        std::string& out_error);

    static bool UnprotectBytes(
        const std::vector<uint8_t>& dpapi_blob,
        std::vector<uint8_t>& out_plaintext,
        std::string& out_error);

    static bool SaveIdentity(
        const std::wstring& path,
        const sidecar::crypto::Ed25519Identity& id,
        std::string& out_error);

    static bool LoadIdentity(
        const std::wstring& path,
        sidecar::crypto::Ed25519Identity& out_id,
        std::string& out_error);
};

}  // namespace sidecar::protocol
