#pragma once

#include <cstdint>
#include <string>
#include <variant>
#include <vector>

namespace sidecar::protocol {

struct BplistValue;
using BplistArray = std::vector<BplistValue>;
using BplistDict = std::vector<std::pair<std::string, BplistValue>>;

struct BplistValue {
    using Storage = std::variant<
        std::monostate,
        bool,
        int64_t,
        double,
        std::string,
        std::vector<uint8_t>,
        BplistArray,
        BplistDict>;

    Storage data;

    BplistValue() : data(std::monostate{}) {}
    BplistValue(bool b) : data(b) {}
    BplistValue(int64_t v) : data(v) {}
    BplistValue(int v) : data(static_cast<int64_t>(v)) {}
    BplistValue(double d) : data(d) {}
    BplistValue(std::string s) : data(std::move(s)) {}
    BplistValue(const char* s) : data(std::string(s)) {}
    BplistValue(std::vector<uint8_t> bytes) : data(std::move(bytes)) {}
    BplistValue(BplistArray arr) : data(std::move(arr)) {}
    BplistValue(BplistDict dict) : data(std::move(dict)) {}

    const BplistValue* FindKey(const std::string& key) const;
};

// Encodes a value tree into standard Apple Binary Property List ("bplist00") bytes
std::vector<uint8_t> BplistEncode(const BplistValue& root);

// Decodes a standard Apple "bplist00" byte buffer into a BplistValue tree
bool BplistDecode(const std::vector<uint8_t>& raw, BplistValue& out_root);

}  // namespace sidecar::protocol
