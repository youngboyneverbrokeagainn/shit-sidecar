#include "protocol/opack_tlv.h"

#include <algorithm>
#include <cstring>

namespace sidecar::protocol {

// ---------------- TLV8 ----------------

std::vector<uint8_t> Tlv8Encode(const std::vector<TlvItem>& items) {
    std::vector<uint8_t> out;
    for (const auto& item : items) {
        if (item.value.empty()) {
            out.push_back(item.type);
            out.push_back(0);
            continue;
        }
        size_t off = 0;
        while (off < item.value.size()) {
            const size_t chunk = std::min<size_t>(255, item.value.size() - off);
            out.push_back(item.type);
            out.push_back(static_cast<uint8_t>(chunk));
            out.insert(
                out.end(),
                item.value.begin() + static_cast<ptrdiff_t>(off),
                item.value.begin() + static_cast<ptrdiff_t>(off + chunk));
            off += chunk;
        }
    }
    return out;
}

bool Tlv8Decode(const std::vector<uint8_t>& raw, std::map<uint8_t, std::vector<uint8_t>>& out_map) {
    out_map.clear();
    size_t pos = 0;
    while (pos < raw.size()) {
        if (pos + 2 > raw.size()) return false;
        const uint8_t t = raw[pos];
        const uint8_t len = raw[pos + 1];
        pos += 2;
        if (pos + len > raw.size()) return false;

        auto& dest = out_map[t];
        dest.insert(
            dest.end(),
            raw.begin() + static_cast<ptrdiff_t>(pos),
            raw.begin() + static_cast<ptrdiff_t>(pos + len));
        pos += len;
    }
    return true;
}

// ---------------- OPACK ----------------

const OpackValue* OpackValue::FindKey(const std::string& key) const {
    const auto* dict = std::get_if<OpackDict>(&data);
    if (!dict) return nullptr;
    for (const auto& [k, v] : *dict) {
        if (k == key) return &v;
    }
    return nullptr;
}

namespace {

void EncodeValue(const OpackValue& val, std::vector<uint8_t>& out) {
    if (std::holds_alternative<std::monostate>(val.data)) {
        out.push_back(0x04);
        return;
    }
    if (const auto* b = std::get_if<bool>(&val.data)) {
        out.push_back(*b ? 0x01 : 0x02);
        return;
    }
    if (const auto* iv = std::get_if<int64_t>(&val.data)) {
        const int64_t v = *iv;
        if (v >= 0 && v <= 0x27) {
            out.push_back(static_cast<uint8_t>(0x08 + v));
        } else if (v >= 0 && v <= 0xFF) {
            out.push_back(0x30);
            out.push_back(static_cast<uint8_t>(v));
        } else if (v >= 0 && v <= 0xFFFF) {
            out.push_back(0x31);
            out.push_back(static_cast<uint8_t>(v & 0xFF));
            out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        } else if (v >= -2147483648LL && v <= 2147483647LL) {
            out.push_back(0x32);
            uint32_t u = static_cast<uint32_t>(static_cast<int32_t>(v));
            for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((u >> (i * 8)) & 0xFF));
        } else {
            out.push_back(0x33);
            uint64_t u = static_cast<uint64_t>(v);
            for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>((u >> (i * 8)) & 0xFF));
        }
        return;
    }
    if (const auto* s = std::get_if<std::string>(&val.data)) {
        const size_t n = s->size();
        if (n <= 0x20) {
            out.push_back(static_cast<uint8_t>(0x40 + n));
        } else if (n <= 0xFF) {
            out.push_back(0x61);
            out.push_back(static_cast<uint8_t>(n));
        } else if (n <= 0xFFFF) {
            out.push_back(0x62);
            out.push_back(static_cast<uint8_t>(n & 0xFF));
            out.push_back(static_cast<uint8_t>((n >> 8) & 0xFF));
        } else {
            out.push_back(0x64);
            for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((n >> (i * 8)) & 0xFF));
        }
        out.insert(out.end(), s->begin(), s->end());
        return;
    }
    if (const auto* bytes = std::get_if<std::vector<uint8_t>>(&val.data)) {
        const size_t n = bytes->size();
        if (n <= 0x20) {
            out.push_back(static_cast<uint8_t>(0x70 + n));
        } else if (n <= 0xFF) {
            out.push_back(0x91);
            out.push_back(static_cast<uint8_t>(n));
        } else if (n <= 0xFFFF) {
            out.push_back(0x92);
            out.push_back(static_cast<uint8_t>(n & 0xFF));
            out.push_back(static_cast<uint8_t>((n >> 8) & 0xFF));
        } else {
            out.push_back(0x93);
            for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((n >> (i * 8)) & 0xFF));
        }
        out.insert(out.end(), bytes->begin(), bytes->end());
        return;
    }
    if (const auto* arr = std::get_if<OpackArray>(&val.data)) {
        if (arr->size() <= 14) {
            out.push_back(static_cast<uint8_t>(0xD0 + arr->size()));
            for (const auto& elem : *arr) EncodeValue(elem, out);
        } else {
            out.push_back(0xDF);
            for (const auto& elem : *arr) EncodeValue(elem, out);
            out.push_back(0x03);  // OPACK terminator
        }
        return;
    }
    if (const auto* dict = std::get_if<OpackDict>(&val.data)) {
        if (dict->size() <= 14) {
            out.push_back(static_cast<uint8_t>(0xE0 + dict->size()));
            for (const auto& [k, v] : *dict) {
                EncodeValue(OpackValue(k), out);
                EncodeValue(v, out);
            }
        } else {
            out.push_back(0xEF);
            for (const auto& [k, v] : *dict) {
                EncodeValue(OpackValue(k), out);
                EncodeValue(v, out);
            }
            out.push_back(0x03);  // OPACK terminator
        }
    }
}

bool DecodeValue(const std::vector<uint8_t>& raw, size_t& pos, OpackValue& out) {
    if (pos >= raw.size()) return false;
    const uint8_t tag = raw[pos++];

    if (tag == 0x01) {
        out = OpackValue(true);
        return true;
    }
    if (tag == 0x02) {
        out = OpackValue(false);
        return true;
    }
    if (tag == 0x04) {
        out = OpackValue();
        return true;
    }
    if (tag >= 0x08 && tag <= 0x2F) {
        out = OpackValue(static_cast<int64_t>(tag - 0x08));
        return true;
    }
    if (tag >= 0x30 && tag <= 0x33) {
        const size_t nbytes = size_t{1} << (tag - 0x30);
        if (pos + nbytes > raw.size()) return false;
        uint64_t u = 0;
        for (size_t i = 0; i < nbytes; ++i) {
            u |= static_cast<uint64_t>(raw[pos++]) << (i * 8);
        }
        out = OpackValue(static_cast<int64_t>(u));
        return true;
    }
    // Strings: 0x40..0x60 inline length, 0x61 u8, 0x62 u16, 0x64 u32
    if (tag >= 0x40 && tag <= 0x60) {
        const size_t n = tag - 0x40;
        if (pos + n > raw.size()) return false;
        out = OpackValue(std::string(reinterpret_cast<const char*>(raw.data() + pos), n));
        pos += n;
        return true;
    }
    if (tag == 0x61 || tag == 0x62 || tag == 0x64) {
        const size_t lbytes = (tag == 0x61) ? 1 : (tag == 0x62 ? 2 : 4);
        if (pos + lbytes > raw.size()) return false;
        size_t n = 0;
        for (size_t i = 0; i < lbytes; ++i) n |= static_cast<size_t>(raw[pos++]) << (i * 8);
        if (pos + n > raw.size()) return false;
        out = OpackValue(std::string(reinterpret_cast<const char*>(raw.data() + pos), n));
        pos += n;
        return true;
    }
    // Byte blobs: 0x70..0x90 inline length, 0x91 u8, 0x92 u16, 0x93 u32
    if (tag >= 0x70 && tag <= 0x90) {
        const size_t n = tag - 0x70;
        if (pos + n > raw.size()) return false;
        out = OpackValue(std::vector<uint8_t>(
            raw.begin() + static_cast<ptrdiff_t>(pos),
            raw.begin() + static_cast<ptrdiff_t>(pos + n)));
        pos += n;
        return true;
    }
    if (tag == 0x91 || tag == 0x92 || tag == 0x93) {
        const size_t lbytes = (tag == 0x91) ? 1 : (tag == 0x92 ? 2 : 4);
        if (pos + lbytes > raw.size()) return false;
        size_t n = 0;
        for (size_t i = 0; i < lbytes; ++i) n |= static_cast<size_t>(raw[pos++]) << (i * 8);
        if (pos + n > raw.size()) return false;
        out = OpackValue(std::vector<uint8_t>(
            raw.begin() + static_cast<ptrdiff_t>(pos),
            raw.begin() + static_cast<ptrdiff_t>(pos + n)));
        pos += n;
        return true;
    }
    // Arrays: 0xD0..0xDE fixed count, 0xDF terminated by 0x03
    if (tag >= 0xD0 && tag <= 0xDF) {
        OpackArray arr;
        if (tag == 0xDF) {
            while (pos < raw.size() && raw[pos] != 0x03) {
                OpackValue elem;
                if (!DecodeValue(raw, pos, elem)) return false;
                arr.push_back(std::move(elem));
            }
            if (pos >= raw.size() || raw[pos] != 0x03) return false;
            ++pos;
        } else {
            const size_t cnt = tag - 0xD0;
            arr.reserve(cnt);
            for (size_t i = 0; i < cnt; ++i) {
                OpackValue elem;
                if (!DecodeValue(raw, pos, elem)) return false;
                arr.push_back(std::move(elem));
            }
        }
        out = OpackValue(std::move(arr));
        return true;
    }
    // Dicts: 0xE0..0xEE fixed count, 0xEF terminated by 0x03
    if (tag >= 0xE0 && tag <= 0xEF) {
        OpackDict dict;
        auto read_pair = [&]() -> bool {
            OpackValue k, v;
            if (!DecodeValue(raw, pos, k) || !DecodeValue(raw, pos, v)) return false;
            const auto* ks = std::get_if<std::string>(&k.data);
            if (!ks) return false;
            dict.emplace_back(*ks, std::move(v));
            return true;
        };
        if (tag == 0xEF) {
            while (pos < raw.size() && raw[pos] != 0x03) {
                if (!read_pair()) return false;
            }
            if (pos >= raw.size() || raw[pos] != 0x03) return false;
            ++pos;
        } else {
            const size_t cnt = tag - 0xE0;
            dict.reserve(cnt);
            for (size_t i = 0; i < cnt; ++i) {
                if (!read_pair()) return false;
            }
        }
        out = OpackValue(std::move(dict));
        return true;
    }
    return false;
}

}  // namespace

std::vector<uint8_t> OpackEncode(const OpackValue& val) {
    std::vector<uint8_t> out;
    EncodeValue(val, out);
    return out;
}

bool OpackDecode(const std::vector<uint8_t>& raw, OpackValue& out_val) {
    size_t pos = 0;
    return DecodeValue(raw, pos, out_val) && pos == raw.size();
}

// ---------------- Rapport 4-Byte Framing ----------------

std::vector<uint8_t> EncodeRapportFrame(RapportFrameType type, const std::vector<uint8_t>& payload) {
    const uint32_t len = static_cast<uint32_t>(payload.size());
    std::vector<uint8_t> out;
    out.reserve(4 + payload.size());
    out.push_back(static_cast<uint8_t>(type));
    out.push_back(static_cast<uint8_t>((len >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(len & 0xFF));
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

std::optional<RapportFrame> DecodeRapportFrame(const std::vector<uint8_t>& wire_bytes) {
    if (wire_bytes.size() < 4) return std::nullopt;
    const uint32_t len = (static_cast<uint32_t>(wire_bytes[1]) << 16) |
                         (static_cast<uint32_t>(wire_bytes[2]) << 8) |
                         static_cast<uint32_t>(wire_bytes[3]);
    if (wire_bytes.size() < 4 + len) return std::nullopt;
    RapportFrame f;
    f.type = static_cast<RapportFrameType>(wire_bytes[0]);
    f.payload.assign(
        wire_bytes.begin() + 4,
        wire_bytes.begin() + static_cast<ptrdiff_t>(4 + len));
    return f;
}

}  // namespace sidecar::protocol
