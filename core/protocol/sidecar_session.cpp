#include "protocol/sidecar_session.h"

#include <cstring>

namespace sidecar::protocol {

namespace {

void PushFloatLe(std::vector<uint8_t>& out, float f) {
    uint8_t b[4];
    std::memcpy(b, &f, 4);
    out.insert(out.end(), b, b + 4);
}

float ReadFloatLe(const uint8_t* p) {
    float f = 0.0f;
    std::memcpy(&f, p, 4);
    return f;
}

}  // namespace

std::vector<uint8_t> SidecarSessionProtocol::BuildRelayOpenOpack(
    const std::string& service_id,
    int64_t xid) {
    OpackDict content;
    content.emplace_back("service", OpackValue(service_id));
    content.emplace_back("transport", OpackValue("usb-ncm"));

    OpackDict root;
    root.emplace_back("_t", OpackValue(2));  // Request
    root.emplace_back("_i", OpackValue("com.apple.sidecar.relay.open"));
    root.emplace_back("_x", OpackValue(xid));
    root.emplace_back("_c", OpackValue(std::move(content)));
    return OpackEncode(OpackValue(std::move(root)));
}

std::vector<uint8_t> SidecarSessionProtocol::BuildDinitBplist(const SidecarDisplayNegotiation& cfg) {
    BplistDict d;
    d.emplace_back("width", BplistValue(static_cast<int64_t>(cfg.width)));
    d.emplace_back("height", BplistValue(static_cast<int64_t>(cfg.height)));
    d.emplace_back("scale", BplistValue(cfg.scale));
    d.emplace_back("vcMediaStreamFramerate", BplistValue(static_cast<int64_t>(cfg.fps)));
    d.emplace_back("codec", BplistValue(cfg.prefer_hevc ? "hevc" : "h264"));
    d.emplace_back("enable10BitP3", BplistValue(cfg.enable_10bit_p3));
    d.emplace_back("showSidebar", BplistValue(cfg.show_sidebar));
    d.emplace_back("showTouchBar", BplistValue(cfg.show_touchbar));
    return BplistEncode(BplistValue(std::move(d)));
}

std::vector<uint8_t> SidecarSessionProtocol::BuildDisplayRequestOpack(
    const SidecarDisplayNegotiation& cfg,
    int64_t xid) {
    auto dinit_blob = BuildDinitBplist(cfg);

    OpackDict content;
    content.emplace_back("serviceName", OpackValue("SidecarServiceNameDisplay"));
    content.emplace_back("dinit", OpackValue(std::move(dinit_blob)));

    OpackDict root;
    root.emplace_back("_t", OpackValue(2));  // Request
    root.emplace_back("_i", OpackValue("com.apple.sidecar.display"));
    root.emplace_back("_x", OpackValue(xid));
    root.emplace_back("_c", OpackValue(std::move(content)));
    return OpackEncode(OpackValue(std::move(root)));
}

std::vector<uint8_t> EncodePencilHidReport(const sidecar::input::PencilSample& p) {
    // [kind=1][flags(1B)][norm_x(4B)][norm_y(4B)][pressure(4B)][tilt_x(2B)][tilt_y(2B)][rot(2B)] = 20B
    std::vector<uint8_t> out;
    out.reserve(20);
    out.push_back(static_cast<uint8_t>(HidReportKind::ApplePencil));
    uint8_t flags = 0;
    if (p.in_range) flags |= 0x01;
    if (p.in_contact) flags |= 0x02;
    if (p.barrel_pressed) flags |= 0x04;
    if (p.eraser) flags |= 0x08;
    out.push_back(flags);
    PushFloatLe(out, p.norm_x);
    PushFloatLe(out, p.norm_y);
    PushFloatLe(out, p.pressure);
    int16_t tx = static_cast<int16_t>(p.tilt_x_deg);
    int16_t ty = static_cast<int16_t>(p.tilt_y_deg);
    uint16_t rot = static_cast<uint16_t>(p.rotation_deg % 360);
    out.push_back(static_cast<uint8_t>(tx & 0xFF));
    out.push_back(static_cast<uint8_t>((tx >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(ty & 0xFF));
    out.push_back(static_cast<uint8_t>((ty >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(rot & 0xFF));
    out.push_back(static_cast<uint8_t>((rot >> 8) & 0xFF));
    return out;
}

std::vector<uint8_t> EncodeTouchHidReport(const std::vector<sidecar::input::TouchContact>& touches) {
    std::vector<uint8_t> out;
    out.reserve(2 + touches.size() * 14);
    out.push_back(static_cast<uint8_t>(HidReportKind::MultiTouch));
    out.push_back(static_cast<uint8_t>(touches.size() & 0xFF));
    for (const auto& t : touches) {
        out.push_back(static_cast<uint8_t>(t.pointer_id & 0xFF));
        uint8_t fl = 0;
        if (t.down) fl |= 0x01;
        if (t.active) fl |= 0x02;
        if (t.up) fl |= 0x04;
        out.push_back(fl);
        PushFloatLe(out, t.norm_x);
        PushFloatLe(out, t.norm_y);
        PushFloatLe(out, t.radius_px);
    }
    return out;
}

bool DecodeHidReport(const std::vector<uint8_t>& raw, DecodedHidReport& out) {
    if (raw.size() < 2) return false;
    const auto kind = static_cast<HidReportKind>(raw[0]);
    if (kind == HidReportKind::ApplePencil) {
        if (raw.size() < 20) return false;
        out.kind = kind;
        const uint8_t flags = raw[1];
        out.pencil.in_range = (flags & 0x01) != 0;
        out.pencil.in_contact = (flags & 0x02) != 0;
        out.pencil.barrel_pressed = (flags & 0x04) != 0;
        out.pencil.eraser = (flags & 0x08) != 0;
        out.pencil.norm_x = ReadFloatLe(raw.data() + 2);
        out.pencil.norm_y = ReadFloatLe(raw.data() + 6);
        out.pencil.pressure = ReadFloatLe(raw.data() + 10);
        int16_t tx = static_cast<int16_t>(raw[14] | (static_cast<uint16_t>(raw[15]) << 8));
        int16_t ty = static_cast<int16_t>(raw[16] | (static_cast<uint16_t>(raw[17]) << 8));
        uint16_t rot = static_cast<uint16_t>(raw[18] | (static_cast<uint16_t>(raw[19]) << 8));
        out.pencil.tilt_x_deg = tx;
        out.pencil.tilt_y_deg = ty;
        out.pencil.rotation_deg = rot;
        return true;
    }
    if (kind == HidReportKind::MultiTouch) {
        const size_t cnt = raw[1];
        if (raw.size() < 2 + cnt * 14) return false;
        out.kind = kind;
        out.touches.clear();
        out.touches.reserve(cnt);
        size_t pos = 2;
        for (size_t i = 0; i < cnt; ++i) {
            sidecar::input::TouchContact c{};
            c.pointer_id = raw[pos];
            uint8_t fl = raw[pos + 1];
            c.down = (fl & 0x01) != 0;
            c.active = (fl & 0x02) != 0;
            c.up = (fl & 0x04) != 0;
            c.norm_x = ReadFloatLe(raw.data() + pos + 2);
            c.norm_y = ReadFloatLe(raw.data() + pos + 6);
            c.radius_px = ReadFloatLe(raw.data() + pos + 10);
            pos += 14;
            out.touches.push_back(c);
        }
        return true;
    }
    return false;
}

}  // namespace sidecar::protocol
