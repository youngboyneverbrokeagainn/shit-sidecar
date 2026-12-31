// shit-sidecar — UMDF 2 Indirect Display Driver (IddCx) Skeleton
// Exposes iPad Pro 11" (A12Z) native 2388x1668 @ 60Hz and 120Hz virtual monitor modes.
// Build with Windows 11 WDK 10.0.26100.0 (UMDF 2 + IddCx 1.9+).

#include <windows.h>
#include <bugcodes.h>
#include <wudfwdm.h>
#include <wdf.h>
#include <iddcx.h>

#include <d3d11_2.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cstdint>

namespace {

struct MonitorModeSpec {
    DWORD width;
    DWORD height;
    DWORD vsync_hz;
};

constexpr MonitorModeSpec kSupportedModes[] = {
    {2388, 1668, 60},   // iPad Pro 11" A12Z native @ 60Hz
    {2388, 1668, 120},  // iPad Pro 11" A12Z ProMotion @ 120Hz
    {1194, 834,  60},   // iPad Pro 11" 1x logical fallback
    {2732, 2048, 60},   // iPad Pro 12.9" native @ 60Hz
};

// Minimal valid 128-byte EDID describing an 11-inch high-DPI panel ("SHS" / Sidecar)
constexpr BYTE kIpadPro11Edid[128] = {
    0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00,  // EDID header
    0x4D, 0x13, 0x11, 0x20, 0x01, 0x00, 0x00, 0x00,  // Manufacturer + Product + Serial
    0x01, 0x24, 0x01, 0x04,                          // Week 1, 2026, EDID 1.4
    0xA5, 0x18, 0x11, 0x78, 0x03,                    // Digital 8-bit, 24cm x 17cm (11"), Gamma 2.2
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00,                                // Established timings
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,  // Standard timings (unused)
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    // Detailed timing descriptor #1..#4 populated dynamically via IddCxMonitorParseMonitorDescription2
    0x00, 0x00, 0x00, 0xFC, 0x00, 's', 'h', 'i', 't', '-', 's', 'i', 'd', 'e', 'c', 'a', 'r', 0x0A,
    0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00  // Extension flag + checksum placeholder
};

void FillTargetMode(IDDCX_TARGET_MODE& mode, const MonitorModeSpec& spec) {
    mode.Size = sizeof(mode);
    mode.TargetVideoSignalInfo.pixelRate = static_cast<UINT64>(spec.width) * spec.height * spec.vsync_hz;
    mode.TargetVideoSignalInfo.hSyncFreq.Numerator = spec.height * spec.vsync_hz;
    mode.TargetVideoSignalInfo.hSyncFreq.Denominator = 1;
    mode.TargetVideoSignalInfo.vSyncFreq.Numerator = spec.vsync_hz;
    mode.TargetVideoSignalInfo.vSyncFreq.Denominator = 1;
    mode.TargetVideoSignalInfo.activeSize.cx = spec.width;
    mode.TargetVideoSignalInfo.activeSize.cy = spec.height;
    mode.TargetVideoSignalInfo.totalSize.cx = spec.width;
    mode.TargetVideoSignalInfo.totalSize.cy = spec.height;
    mode.TargetVideoSignalInfo.AdditionalSignalInfo.vSyncFreqDivider = 0;
    mode.TargetVideoSignalInfo.AdditionalSignalInfo.videoStandard = 255;
    mode.TargetVideoSignalInfo.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
}

NTSTATUS EvtIddCxMonitorQueryTargetModes(
    IDDCX_MONITOR /*MonitorObject*/,
    const IDARG_IN_QUERYTARGETMODES* pInArgs,
    IDARG_OUT_QUERYTARGETMODES* pOutArgs) {
    constexpr UINT kCount = static_cast<UINT>(sizeof(kSupportedModes) / sizeof(kSupportedModes[0]));
    pOutArgs->TargetModeBufferOutputCount = kCount;
    if (pInArgs->TargetModeBufferInputCount >= kCount) {
        for (UINT i = 0; i < kCount; ++i) {
            FillTargetMode(pInArgs->pTargetModes[i], kSupportedModes[i]);
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS EvtIddCxAdapterInitFinished(
    IDDCX_ADAPTER AdapterObject,
    const IDARG_IN_ADAPTER_INIT_FINISHED* pInArgs) {
    if (!NT_SUCCESS(pInArgs->AdapterInitStatus)) {
        return STATUS_SUCCESS;
    }

    IDDCX_MONITOR_INFO mon_info{};
    mon_info.Size = sizeof(mon_info);
    mon_info.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_WIRED;
    mon_info.ConnectorIndex = 0;
    mon_info.MonitorDescription.Size = sizeof(mon_info.MonitorDescription);
    mon_info.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
    mon_info.MonitorDescription.DataSize = sizeof(kIpadPro11Edid);
    mon_info.MonitorDescription.pData = const_cast<BYTE*>(kIpadPro11Edid);
    CoCreateGuid(&mon_info.MonitorContainerId);

    IDARG_IN_MONITORCREATE mon_create{};
    mon_create.ObjectAttributes = nullptr;
    mon_create.pMonitorInfo = &mon_info;

    IDARG_OUT_MONITORCREATE mon_out{};
    NTSTATUS status = IddCxMonitorCreate(AdapterObject, &mon_create, &mon_out);
    if (NT_SUCCESS(status)) {
        IDARG_OUT_MONITORARRIVAL arrival{};
        IddCxMonitorArrival(mon_out.MonitorObject, &arrival);
    }
    return STATUS_SUCCESS;
}

NTSTATUS EvtDriverDeviceAdd(WDFDRIVER /*Driver*/, PWDFDEVICE_INIT pDeviceInit) {
    IDDCX_ADAPTER_CAPS caps{};
    caps.Size = sizeof(caps);
    caps.MaxMonitorsSupported = 1;
    caps.EndPointDiagnostics.Size = sizeof(caps.EndPointDiagnostics);
    caps.EndPointDiagnostics.TransmissionType = IDDCX_TRANSMISSION_TYPE_WIRED_OTHER;
    caps.EndPointDiagnostics.pEndPointFriendlyName = L"shit-sidecar iPad Pro 11";
    caps.EndPointDiagnostics.pEndPointManufacturerName = L"shit-sidecar";
    caps.EndPointDiagnostics.pEndPointModelName = L"A12Z-ProMotion";

    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);

    WDFDEVICE device = nullptr;
    NTSTATUS status = WdfDeviceCreate(&pDeviceInit, &attrs, &device);
    if (!NT_SUCCESS(status)) return status;

    IDD_CX_CLIENT_CONFIG idd_cfg{};
    IDD_CX_CLIENT_CONFIG_INIT(&idd_cfg);
    idd_cfg.EvtIddCxAdapterInitFinished = EvtIddCxAdapterInitFinished;
    idd_cfg.EvtIddCxMonitorQueryTargetModes = EvtIddCxMonitorQueryTargetModes;

    status = IddCxDeviceInitConfig(pDeviceInit, &idd_cfg);
    if (!NT_SUCCESS(status)) return status;

    IDARG_IN_ADAPTER_INIT init_args{};
    init_args.WdfDevice = device;
    init_args.pCaps = &caps;

    IDARG_OUT_ADAPTER_INIT init_out{};
    return IddCxAdapterInitAsync(&init_args, &init_out);
}

}  // namespace

extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT pDriverObject, PUNICODE_STRING pRegistryPath) {
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, EvtDriverDeviceAdd);
    return WdfDriverCreate(pDriverObject, pRegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
