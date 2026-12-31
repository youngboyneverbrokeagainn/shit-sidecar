#include "protocol/bplist.h"

#include <cstring>

namespace sidecar::protocol {

const BplistValue* BplistValue::FindKey(const std::string& key) const {
    const auto* d = std::get_if<BplistDict>(&data);
    if (!d) return nullptr;
    for (const auto& [k, v] : *d) {
        if (k == key) return &v;
    }
    return nullptr;
}

namespace {

void PushBe(std::vector<uint8_t>& out, uint64_t val, size_t nbytes) {
    for (size_t i = 0; i < nbytes; ++i) {
        out.push_back(static_cast<uint8_t>((val >> ((nbytes - 1 - i) * 8)) & 0xFF));
    }
}

uint64_t ReadBe(const uint8_t* p, size_t nbytes) {
    uint64_t v = 0;
    for (size_t i = 0; i < nbytes; ++i) {
        v = (v << 8) | p[i];
    }
    return v;
}

void PushMarkerAndCount(std::vector<uint8_t>& out, uint8_t high_nibble, size_t count) {
    if (count < 15) {
        out.push_back(static_cast<uint8_t>((high_nibble << 4) | count));
    } else {
        out.push_back(static_cast<uint8_t>((high_nibble << 4) | 0x0Fu));
        if (count <= 0xFF) {
            out.push_back(0x10);
            out.push_back(static_cast<uint8_t>(count));
        } else if (count <= 0xFFFF) {
            out.push_back(0x11);
            PushBe(out, count, 2);
        } else {
            out.push_back(0x12);
            PushBe(out, count, 4);
        }
    }
}

struct FlatNode {
    const BplistValue* val = nullptr;
    std::string inline_key;
    bool is_key = false;
    std::vector<uint32_t> child_refs;
};

uint32_t FlattenTree(const BplistValue& v, std::vector<FlatNode>& nodes) {
    const uint32_t my_id = static_cast<uint32_t>(nodes.size());
    nodes.push_back({&v, {}, false, {}});

    if (const auto* arr = std::get_if<BplistArray>(&v.data)) {
        std::vector<uint32_t> refs;
        refs.reserve(arr->size());
        for (const auto& elem : *arr) {
            refs.push_back(FlattenTree(elem, nodes));
        }
        nodes[my_id].child_refs = std::move(refs);
    } else if (const auto* dict = std::get_if<BplistDict>(&v.data)) {
        std::vector<uint32_t> key_refs;
        std::vector<uint32_t> val_refs;
        key_refs.reserve(dict->size());
        val_refs.reserve(dict->size());
        for (const auto& [k, dv] : *dict) {
            const uint32_t kid = static_cast<uint32_t>(nodes.size());
            nodes.push_back({nullptr, k, true, {}});
            key_refs.push_back(kid);
            val_refs.push_back(FlattenTree(dv, nodes));
        }
        nodes[my_id].child_refs.reserve(dict->size() * 2);
        nodes[my_id].child_refs.insert(nodes[my_id].child_refs.end(), key_refs.begin(), key_refs.end());
        nodes[my_id].child_refs.insert(nodes[my_id].child_refs.end(), val_refs.begin(), val_refs.end());
    }
    return my_id;
}

bool DecodeObject(
    const std::vector<uint8_t>& raw,
    const std::vector<uint64_t>& offsets,
    size_t ref_size,
    uint64_t obj_idx,
    BplistValue& out,
    int depth) {
    if (depth > 32 || obj_idx >= offsets.size()) return false;
    size_t pos = static_cast<size_t>(offsets[static_cast<size_t>(obj_idx)]);
    if (pos >= raw.size()) return false;

    const uint8_t marker = raw[pos++];
    const uint8_t hi = (marker >> 4) & 0x0Fu;
    const uint8_t lo = marker & 0x0Fu;

    auto read_count = [&]() -> std::pair<bool, size_t> {
        if (lo != 0x0F) return {true, lo};
        if (pos >= raw.size()) return {false, 0};
        uint8_t im = raw[pos++];
        if ((im >> 4) != 1) return {false, 0};
        size_t nbytes = size_t{1} << (im & 0x0Fu);
        if (nbytes > 8 || pos + nbytes > raw.size()) return {false, 0};
        uint64_t c = ReadBe(raw.data() + pos, nbytes);
        pos += nbytes;
        return {true, static_cast<size_t>(c)};
    };

    if (hi == 0x00) {
        if (lo == 0x00) {
            out = BplistValue();
            return true;
        }
        if (lo == 0x08) {
            out = BplistValue(false);
            return true;
        }
        if (lo == 0x09) {
            out = BplistValue(true);
            return true;
        }
        return false;
    }
    if (hi == 0x01) {  // Int
        size_t nbytes = size_t{1} << lo;
        if (nbytes > 8 || pos + nbytes > raw.size()) return false;
        uint64_t u = ReadBe(raw.data() + pos, nbytes);
        out = BplistValue(static_cast<int64_t>(u));
        return true;
    }
    if (hi == 0x02) {  // Real
        size_t nbytes = size_t{1} << lo;
        if (pos + nbytes > raw.size()) return false;
        if (nbytes == 4) {
            uint32_t u = static_cast<uint32_t>(ReadBe(raw.data() + pos, 4));
            float f = 0.0f;
            std::memcpy(&f, &u, 4);
            out = BplistValue(static_cast<double>(f));
            return true;
        }
        if (nbytes == 8) {
            uint64_t u = ReadBe(raw.data() + pos, 8);
            double d = 0.0;
            std::memcpy(&d, &u, 8);
            out = BplistValue(d);
            return true;
        }
        return false;
    }
    if (hi == 0x04) {  // Data
        auto [ok, count] = read_count();
        if (!ok || pos + count > raw.size()) return false;
        out = BplistValue(std::vector<uint8_t>(
            raw.begin() + static_cast<ptrdiff_t>(pos),
            raw.begin() + static_cast<ptrdiff_t>(pos + count)));
        return true;
    }
    if (hi == 0x05) {  // ASCII / UTF-8 string
        auto [ok, count] = read_count();
        if (!ok || pos + count > raw.size()) return false;
        out = BplistValue(std::string(reinterpret_cast<const char*>(raw.data() + pos), count));
        return true;
    }
    if (hi == 0x0A) {  // Array
        auto [ok, count] = read_count();
        if (!ok || pos + count * ref_size > raw.size()) return false;
        BplistArray arr;
        arr.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            uint64_t ref = ReadBe(raw.data() + pos + i * ref_size, ref_size);
            BplistValue elem;
            if (!DecodeObject(raw, offsets, ref_size, ref, elem, depth + 1)) return false;
            arr.push_back(std::move(elem));
        }
        out = BplistValue(std::move(arr));
        return true;
    }
    if (hi == 0x0D) {  // Dict
        auto [ok, count] = read_count();
        if (!ok || pos + count * 2 * ref_size > raw.size()) return false;
        BplistDict dict;
        dict.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            uint64_t kref = ReadBe(raw.data() + pos + i * ref_size, ref_size);
            uint64_t vref = ReadBe(raw.data() + pos + (count + i) * ref_size, ref_size);
            BplistValue kv, vv;
            if (!DecodeObject(raw, offsets, ref_size, kref, kv, depth + 1)) return false;
            if (!DecodeObject(raw, offsets, ref_size, vref, vv, depth + 1)) return false;
            const auto* ks = std::get_if<std::string>(&kv.data);
            if (!ks) return false;
            dict.emplace_back(*ks, std::move(vv));
        }
        out = BplistValue(std::move(dict));
        return true;
    }
    return false;
}

}  // namespace

std::vector<uint8_t> BplistEncode(const BplistValue& root) {
    std::vector<FlatNode> nodes;
    FlattenTree(root, nodes);

    const size_t num_objects = nodes.size();
    const size_t ref_size = (num_objects <= 0xFF) ? 1 : (num_objects <= 0xFFFF ? 2 : 4);

    std::vector<uint8_t> out;
    const char magic[8] = {'b', 'p', 'l', 'i', 's', 't', '0', '0'};
    out.insert(out.end(), magic, magic + 8);

    std::vector<uint64_t> offsets;
    offsets.reserve(num_objects);

    for (const auto& node : nodes) {
        offsets.push_back(out.size());
        if (node.is_key) {
            PushMarkerAndCount(out, 0x05, node.inline_key.size());
            out.insert(out.end(), node.inline_key.begin(), node.inline_key.end());
            continue;
        }
        const auto& v = *node.val;
        if (std::holds_alternative<std::monostate>(v.data)) {
            out.push_back(0x00);
        } else if (const auto* b = std::get_if<bool>(&v.data)) {
            out.push_back(*b ? 0x09 : 0x08);
        } else if (const auto* iv = std::get_if<int64_t>(&v.data)) {
            const int64_t n = *iv;
            if (n >= 0 && n <= 0xFF) {
                out.push_back(0x10);
                PushBe(out, static_cast<uint64_t>(n), 1);
            } else if (n >= 0 && n <= 0xFFFF) {
                out.push_back(0x11);
                PushBe(out, static_cast<uint64_t>(n), 2);
            } else if (n >= 0 && n <= 0xFFFFFFFFLL) {
                out.push_back(0x12);
                PushBe(out, static_cast<uint64_t>(n), 4);
            } else {
                out.push_back(0x13);
                PushBe(out, static_cast<uint64_t>(n), 8);
            }
        } else if (const auto* dv = std::get_if<double>(&v.data)) {
            uint64_t bits = 0;
            std::memcpy(&bits, dv, 8);
            out.push_back(0x23);  // 8-byte real
            PushBe(out, bits, 8);
        } else if (const auto* s = std::get_if<std::string>(&v.data)) {
            PushMarkerAndCount(out, 0x05, s->size());
            out.insert(out.end(), s->begin(), s->end());
        } else if (const auto* bytes = std::get_if<std::vector<uint8_t>>(&v.data)) {
            PushMarkerAndCount(out, 0x04, bytes->size());
            out.insert(out.end(), bytes->begin(), bytes->end());
        } else if (std::holds_alternative<BplistArray>(v.data)) {
            PushMarkerAndCount(out, 0x0A, node.child_refs.size());
            for (uint32_t r : node.child_refs) PushBe(out, r, ref_size);
        } else if (std::holds_alternative<BplistDict>(v.data)) {
            PushMarkerAndCount(out, 0x0D, node.child_refs.size() / 2);
            for (uint32_t r : node.child_refs) PushBe(out, r, ref_size);
        }
    }

    const uint64_t offset_table_pos = out.size();
    const size_t offset_size = (offset_table_pos <= 0xFF) ? 1 : (offset_table_pos <= 0xFFFF ? 2 : 4);
    for (uint64_t off : offsets) {
        PushBe(out, off, offset_size);
    }

    // 32-byte bplist00 trailer
    for (int i = 0; i < 6; ++i) out.push_back(0);
    out.push_back(static_cast<uint8_t>(offset_size));
    out.push_back(static_cast<uint8_t>(ref_size));
    PushBe(out, num_objects, 8);
    PushBe(out, 0, 8);  // topObject = 0
    PushBe(out, offset_table_pos, 8);
    return out;
}

bool BplistDecode(const std::vector<uint8_t>& raw, BplistValue& out_root) {
    if (raw.size() < 40 || std::memcmp(raw.data(), "bplist00", 8) != 0) return false;
    const uint8_t* tr = raw.data() + raw.size() - 32;
    const size_t offset_size = tr[6];
    const size_t ref_size = tr[7];
    const uint64_t num_objects = ReadBe(tr + 8, 8);
    const uint64_t top_object = ReadBe(tr + 16, 8);
    const uint64_t offset_table_off = ReadBe(tr + 24, 8);

    if (offset_size == 0 || offset_size > 8 || ref_size == 0 || ref_size > 8) return false;
    if (num_objects == 0 || num_objects > 100000) return false;
    if (offset_table_off + num_objects * offset_size > raw.size() - 32) return false;

    std::vector<uint64_t> offsets(static_cast<size_t>(num_objects));
    for (size_t i = 0; i < offsets.size(); ++i) {
        offsets[i] = ReadBe(raw.data() + static_cast<size_t>(offset_table_off) + i * offset_size, offset_size);
    }
    return DecodeObject(raw, offsets, ref_size, top_object, out_root, 0);
}

}  // namespace sidecar::protocol
