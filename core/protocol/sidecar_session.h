#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "input/windows_ink_injector.h"
#include "protocol/bplist.h"
#include "protocol/opack_tlv.h"

namespace sidecar::protocol {

// Builds Rapport OPACK event messages and Sidecar bplist00 negotiation payloads
class SidecarSessionProtocol {
public:
    static std::vector<uint8_t> BuildRelayOpenOpack(
        const std::string& service_id = "com.apple.sidecar.display",
        int64_t xid = 1);

    static std::vector<uint8_t> BuildDisplayRequestOpack(
        const SidecarDisplayNegotiation& cfg,
        int64_t xid = 2);

    // Builds the binary plist ("bplist00") Display Initialization ("Dinit") payload
    // including vcMediaStreamFramerate (60 baseline or 120 experimental) & codec flags.
    static std::vector<uint8_t> BuildDinitBplist(const SidecarDisplayNegotiation& cfg);
};

// Compact wire-level HIDRelay report decoder for Apple Pencil 2 and Multi-Touch events
enum class HidReportKind : uint8_t {
    Unknown = 0,
    ApplePencil = 1,
    MultiTouch = 2,
};

struct DecodedHidReport {
    HidReportKind kind = HidReportKind::Unknown;
    sidecar::input::PencilSample pencil{};
    std::vector<sidecar::input::TouchContact> touches;
};

// Encodes/decodes normalized HIDRelay packets used by our internal input pipeline & tests
std::vector<uint8_t> EncodePencilHidReport(const sidecar::input::PencilSample& p);
std::vector<uint8_t> EncodeTouchHidReport(const std::vector<sidecar::input::TouchContact>& touches);
bool DecodeHidReport(const std::vector<uint8_t>& raw, DecodedHidReport& out);

}  // namespace sidecar::protocol
