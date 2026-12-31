#include "protocol/identity_store.h"

#include <windows.h>
#include <wincrypt.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace sidecar::protocol {

namespace {

constexpr uint32_t kMagic = 0x53494431u;  // "SID1"

}  // namespace

bool DpapiIdentityStore::ProtectBytes(
    const std::vector<uint8_t>& plaintext,
    std::vector<uint8_t>& out_dpapi_blob,
    std::string& out_error) {
    DATA_BLOB in_blob{};
    in_blob.cbData = static_cast<DWORD>(plaintext.size());
    in_blob.pbData = const_cast<BYTE*>(plaintext.data());

    DATA_BLOB out_blob{};
    if (!CryptProtectData(
            &in_blob,
            L"shit-sidecar local Rapport identity",
            nullptr,
            nullptr,
            nullptr,
            CRYPTPROTECT_UI_FORBIDDEN,
            &out_blob)) {
        std::ostringstream oss;
        oss << "CryptProtectData failed (Win32 err=" << GetLastError() << ")";
        out_error = oss.str();
        return false;
    }

    out_dpapi_blob.assign(out_blob.pbData, out_blob.pbData + out_blob.cbData);
    LocalFree(out_blob.pbData);
    return true;
}

bool DpapiIdentityStore::UnprotectBytes(
    const std::vector<uint8_t>& dpapi_blob,
    std::vector<uint8_t>& out_plaintext,
    std::string& out_error) {
    DATA_BLOB in_blob{};
    in_blob.cbData = static_cast<DWORD>(dpapi_blob.size());
    in_blob.pbData = const_cast<BYTE*>(dpapi_blob.data());

    DATA_BLOB out_blob{};
    if (!CryptUnprotectData(
            &in_blob,
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            CRYPTPROTECT_UI_FORBIDDEN,
            &out_blob)) {
        std::ostringstream oss;
        oss << "CryptUnprotectData failed (Win32 err=" << GetLastError() << ")";
        out_error = oss.str();
        return false;
    }

    out_plaintext.assign(out_blob.pbData, out_blob.pbData + out_blob.cbData);
    SecureZeroMemory(out_blob.pbData, out_blob.cbData);
    LocalFree(out_blob.pbData);
    return true;
}

bool DpapiIdentityStore::SaveIdentity(
    const std::wstring& path,
    const sidecar::crypto::Ed25519Identity& id,
    std::string& out_error) {
    std::vector<uint8_t> pt;
    pt.reserve(4 + 2 + id.identifier.size() + 32 + 32);
    auto push_u32 = [&](uint32_t v) {
        for (int i = 0; i < 4; ++i) pt.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
    };
    push_u32(kMagic);
    uint16_t id_len = static_cast<uint16_t>(id.identifier.size());
    pt.push_back(static_cast<uint8_t>(id_len & 0xFF));
    pt.push_back(static_cast<uint8_t>((id_len >> 8) & 0xFF));
    pt.insert(pt.end(), id.identifier.begin(), id.identifier.end());
    pt.insert(pt.end(), id.seed.begin(), id.seed.end());
    pt.insert(pt.end(), id.public_key.begin(), id.public_key.end());

    std::vector<uint8_t> blob;
    bool ok = ProtectBytes(pt, blob, out_error);
    SecureZeroMemory(pt.data(), pt.size());
    if (!ok) return false;

    std::ofstream ofs(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
    if (!ofs) {
        out_error = "Failed to open DPAPI identity file for writing.";
        return false;
    }
    ofs.write(reinterpret_cast<const char*>(blob.data()), static_cast<std::streamsize>(blob.size()));
    return static_cast<bool>(ofs);
}

bool DpapiIdentityStore::LoadIdentity(
    const std::wstring& path,
    sidecar::crypto::Ed25519Identity& out_id,
    std::string& out_error) {
    std::ifstream ifs(std::filesystem::path(path), std::ios::binary);
    if (!ifs) {
        out_error = "Failed to open DPAPI identity file for reading.";
        return false;
    }
    std::vector<uint8_t> blob((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    std::vector<uint8_t> pt;
    if (!UnprotectBytes(blob, pt, out_error)) return false;

    if (pt.size() < 4 + 2 + 64) {
        SecureZeroMemory(pt.data(), pt.size());
        out_error = "Corrupt DPAPI identity payload.";
        return false;
    }
    uint32_t magic = static_cast<uint32_t>(pt[0]) | (static_cast<uint32_t>(pt[1]) << 8) |
                     (static_cast<uint32_t>(pt[2]) << 16) | (static_cast<uint32_t>(pt[3]) << 24);
    uint16_t id_len = static_cast<uint16_t>(pt[4] | (static_cast<uint16_t>(pt[5]) << 8));
    if (magic != kMagic || pt.size() != static_cast<size_t>(6 + id_len + 64)) {
        SecureZeroMemory(pt.data(), pt.size());
        out_error = "Invalid DPAPI identity header/size.";
        return false;
    }

    out_id.identifier.assign(reinterpret_cast<const char*>(pt.data() + 6), id_len);
    std::memcpy(out_id.seed.data(), pt.data() + 6 + id_len, 32);
    std::memcpy(out_id.public_key.data(), pt.data() + 6 + id_len + 32, 32);
    SecureZeroMemory(pt.data(), pt.size());
    return true;
}

}  // namespace sidecar::protocol
