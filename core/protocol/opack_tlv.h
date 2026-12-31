#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace sidecar::protocol {

// ---------------- TLV8 (HAP / Apple Rapport Pair-Setup & Pair-Verify) ----------------

enum class TlvType : uint8_t {
    Method = 0x00,
    Identifier = 0x01,
    Salt = 0x02,
    PublicKey = 0x03,
    Proof = 0x04,
    EncryptedData = 0x05,
    State = 0x06,
    Error = 0x07,
    RetryDelay = 0x08,
    Certificate = 0x09,
    Signature = 0x0A,
    Permissions = 0x0B,
    FragmentData = 0x0C,
    FragmentLast = 0x0D,
    Flags = 0x13,
};

struct TlvItem {
    uint8_t type = 0;
    std::vector<uint8_t> value;
};

// Encodes TLV8 items, automatically splitting values > 255 bytes into consecutive
// same-type chunks per Apple HAP / Rapport TLV8 rules.
std::vector<uint8_t> Tlv8Encode(const std::vector<TlvItem>& items);

// Decodes TLV8 stream, automatically coalescing consecutive same-type chunks
// (e.g. 384-byte SRP-6a PublicKey B in M2).
bool Tlv8Decode(const std::vector<uint8_t>& raw, std::map<uint8_t, std::vector<uint8_t>>& out_map);

// ---------------- OPACK (Apple Compact Binary Serialization) ----------------

struct OpackValue;
using OpackDict = std::vector<std::pair<std::string, OpackValue>>;
using OpackArray = std::vector<OpackValue>;

struct OpackValue {
    using Storage = std::variant<
        std::monostate,        // null
        bool,                  // true / false
        int64_t,               // signed integer
        std::string,           // UTF-8 string
        std::vector<uint8_t>,  // raw byte blob
        OpackArray,            // array
        OpackDict              // ordered dictionary
        >;

    Storage data;

    OpackValue() : data(std::monostate{}) {}
    OpackValue(bool b) : data(b) {}
    OpackValue(int64_t v) : data(v) {}
    OpackValue(int v) : data(static_cast<int64_t>(v)) {}
    OpackValue(std::string s) : data(std::move(s)) {}
    OpackValue(const char* s) : data(std::string(s)) {}
    OpackValue(std::vector<uint8_t> bytes) : data(std::move(bytes)) {}
    OpackValue(OpackArray arr) : data(std::move(arr)) {}
    OpackValue(OpackDict dict) : data(std::move(dict)) {}

    const OpackValue* FindKey(const std::string& key) const;
};

std::vector<uint8_t> OpackEncode(const OpackValue& val);
bool OpackDecode(const std::vector<uint8_t>& raw, OpackValue& out_val);

// ---------------- Rapport TCP 4-Byte Frame Wrapper ----------------

enum class RapportFrameType : uint8_t {
    NoAuth = 0x01,
    PairSetupStart = 0x03,
    PairSetupNext = 0x04,
    PairVerifyStart = 0x05,
    PairVerifyNext = 0x06,
    UnencryptedOpack = 0x07,
    EncryptedOpack = 0x08,
};

struct RapportFrame {
    RapportFrameType type = RapportFrameType::UnencryptedOpack;
    std::vector<uint8_t> payload;
};

std::vector<uint8_t> EncodeRapportFrame(RapportFrameType type, const std::vector<uint8_t>& payload);
std::optional<RapportFrame> DecodeRapportFrame(const std::vector<uint8_t>& wire_bytes);

// ---------------- Sidecar Display Negotiation Configuration ----------------

struct SidecarDisplayNegotiation {
    uint32_t width = 2388;
    uint32_t height = 1668;
    double scale = 2.0;          // 2x Retina
    uint32_t fps = 60;           // 60 baseline; 90/120 experimental ProMotion
    bool prefer_hevc = true;
    bool enable_10bit_p3 = false;
    bool show_sidebar = false;
    bool show_touchbar = false;
};

}  // namespace sidecar::protocol
