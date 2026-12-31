#include "usb_ncm/winusb_ncm.h"

#include <setupapi.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <cwctype>
#include <sstream>

namespace sidecar::usb {

namespace {

constexpr uint8_t kAppleGetMode = 0x45;
constexpr uint8_t kAppleSetMode = 0x52;

constexpr uint8_t kCdcGetNtbParams = 0x80;
constexpr uint8_t kCdcSetEthPacketFilter = 0x43;
constexpr uint8_t kCdcSetNtbInputSize = 0x86;

// {DEE824EF-729B-4A0E-9C14-B7117D33A817}
constexpr GUID kGuidDevInterfaceWinUsb = {
    0xDEE824EF, 0x729B, 0x4A0E, {0x9C, 0x14, 0xB7, 0x11, 0x7D, 0x33, 0xA8, 0x17}};

std::wstring ToLower(std::wstring s) {
    for (wchar_t& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
    return s;
}

bool ParseGuidString(const std::wstring& text, GUID& out_guid) {
    std::wstring clean;
    for (wchar_t ch : text) {
        if (ch != L'{' && ch != L'}' && ch != L' ') clean.push_back(ch);
    }
    unsigned long d1 = 0;
    unsigned int d2 = 0, d3 = 0;
    unsigned int d4[8] = {};
    int parsed = swscanf_s(
        clean.c_str(),
        L"%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        &d1, &d2, &d3,
        &d4[0], &d4[1], &d4[2], &d4[3], &d4[4], &d4[5], &d4[6], &d4[7]);
    if (parsed != 11) return false;
    out_guid.Data1 = d1;
    out_guid.Data2 = static_cast<uint16_t>(d2);
    out_guid.Data3 = static_cast<uint16_t>(d3);
    for (int i = 0; i < 8; ++i) out_guid.Data4[i] = static_cast<uint8_t>(d4[i]);
    return true;
}

std::vector<GUID> DiscoverAppleRegistryGuids(const std::wstring& mi_tag_lower) {
    std::vector<GUID> guids;
    HKEY usb_root = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Enum\\USB", 0, KEY_READ, &usb_root) !=
        ERROR_SUCCESS) {
        return guids;
    }

    wchar_t dev_name[256];
    for (DWORD i = 0;; ++i) {
        DWORD dev_len = static_cast<DWORD>(std::size(dev_name));
        if (RegEnumKeyExW(usb_root, i, dev_name, &dev_len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
            break;
        }
        std::wstring dev_lower = ToLower(dev_name);
        if (dev_lower.find(L"vid_05ac") == std::wstring::npos ||
            dev_lower.find(mi_tag_lower) == std::wstring::npos) {
            continue;
        }

        HKEY dev_key = nullptr;
        if (RegOpenKeyExW(usb_root, dev_name, 0, KEY_READ, &dev_key) != ERROR_SUCCESS) continue;
        wchar_t inst_name[256];
        for (DWORD j = 0;; ++j) {
            DWORD inst_len = static_cast<DWORD>(std::size(inst_name));
            if (RegEnumKeyExW(dev_key, j, inst_name, &inst_len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
                break;
            }
            std::wstring dp_sub = std::wstring(inst_name) + L"\\Device Parameters";
            HKEY dp_key = nullptr;
            if (RegOpenKeyExW(dev_key, dp_sub.c_str(), 0, KEY_READ, &dp_key) != ERROR_SUCCESS) continue;

            for (const wchar_t* val_name : {L"DeviceInterfaceGUIDs", L"DeviceInterfaceGUID"}) {
                DWORD type = 0;
                DWORD bytes = 0;
                if (RegQueryValueExW(dp_key, val_name, nullptr, &type, nullptr, &bytes) != ERROR_SUCCESS ||
                    bytes < 2) {
                    continue;
                }
                std::vector<wchar_t> buf(bytes / sizeof(wchar_t) + 2, L'\0');
                if (RegQueryValueExW(
                        dp_key, val_name, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &bytes) !=
                    ERROR_SUCCESS) {
                    continue;
                }
                const wchar_t* p = buf.data();
                while (*p) {
                    GUID g{};
                    if (ParseGuidString(p, g)) {
                        guids.push_back(g);
                    }
                    if (type != REG_MULTI_SZ) break;
                    p += std::wcslen(p) + 1;
                }
            }
            RegCloseKey(dp_key);
        }
        RegCloseKey(dev_key);
    }
    RegCloseKey(usb_root);
    guids.push_back(kGuidDevInterfaceWinUsb);
    return guids;
}

uint16_t ReadLe16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t ReadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

void WriteLe16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}

bool ControlTransfer(
    WINUSB_INTERFACE_HANDLE wh,
    uint8_t req_type,
    uint8_t req,
    uint16_t val,
    uint16_t idx,
    uint8_t* buf,
    uint16_t len,
    ULONG& out_xfer,
    std::string& out_error) {
    WINUSB_SETUP_PACKET pkt{};
    pkt.RequestType = req_type;
    pkt.Request = req;
    pkt.Value = val;
    pkt.Index = idx;
    pkt.Length = len;

    out_xfer = 0;
    if (!WinUsb_ControlTransfer(wh, pkt, buf, len, &out_xfer, nullptr)) {
        std::ostringstream oss;
        oss << "WinUsb_ControlTransfer(0x" << std::hex << static_cast<int>(req)
            << ") failed (Win32 err=" << std::dec << GetLastError() << ")";
        out_error = oss.str();
        return false;
    }
    return true;
}

}  // namespace

// ---------------- Pure NTB-16 Framing ----------------

std::vector<uint8_t> PackNtb16Single(
    const uint8_t* eth_frame,
    size_t eth_len,
    uint16_t seq,
    const NtbParameters& params) {
    const size_t ndp_align = std::max<size_t>(4, params.out_alignment);
    const size_t out_div = std::max<size_t>(1, params.out_divisor);
    const size_t out_rem = params.out_remainder % out_div;

    const size_t ndp_offset = ((12 + ndp_align - 1) / ndp_align) * ndp_align;
    const size_t ndp_len = 16;  // 8-byte NDP16 header + 1 entry (4B) + terminator (4B)
    const size_t after_ndp = ndp_offset + ndp_len;
    const size_t pad = (out_rem + out_div - (after_ndp % out_div)) % out_div;
    const size_t dg_offset = after_ndp + pad;
    const size_t total_len = dg_offset + eth_len;

    std::vector<uint8_t> out(total_len, 0);
    // NTH16
    std::memcpy(out.data(), "NCMH", 4);
    WriteLe16(out.data() + 4, 12);
    WriteLe16(out.data() + 6, seq);
    WriteLe16(out.data() + 8, static_cast<uint16_t>(total_len));
    WriteLe16(out.data() + 10, static_cast<uint16_t>(ndp_offset));

    // NDP16
    uint8_t* ndp = out.data() + ndp_offset;
    std::memcpy(ndp, "NCM0", 4);
    WriteLe16(ndp + 4, static_cast<uint16_t>(ndp_len));
    WriteLe16(ndp + 6, 0);
    WriteLe16(ndp + 8, static_cast<uint16_t>(dg_offset));
    WriteLe16(ndp + 10, static_cast<uint16_t>(eth_len));
    // Terminator (0, 0) already zero-initialized

    if (eth_len > 0) {
        std::memcpy(out.data() + dg_offset, eth_frame, eth_len);
    }
    return out;
}

std::vector<uint8_t> PackNtb16Batch(
    const std::vector<std::vector<uint8_t>>& eth_frames,
    uint16_t seq,
    const NtbParameters& params) {
    if (eth_frames.empty()) return {};
    if (eth_frames.size() == 1) {
        return PackNtb16Single(eth_frames[0].data(), eth_frames[0].size(), seq, params);
    }

    const size_t ndp_align = std::max<size_t>(4, params.out_alignment);
    const size_t out_div = std::max<size_t>(1, params.out_divisor);
    const size_t out_rem = params.out_remainder % out_div;

    const size_t ndp_offset = ((12 + ndp_align - 1) / ndp_align) * ndp_align;
    const size_t ndp_len = 8 + (eth_frames.size() + 1) * 4;

    std::vector<size_t> offsets;
    offsets.reserve(eth_frames.size());
    size_t cursor = ndp_offset + ndp_len;
    for (const auto& frame : eth_frames) {
        const size_t pad = (out_rem + out_div - (cursor % out_div)) % out_div;
        cursor += pad;
        offsets.push_back(cursor);
        cursor += frame.size();
    }

    std::vector<uint8_t> out(cursor, 0);
    std::memcpy(out.data(), "NCMH", 4);
    WriteLe16(out.data() + 4, 12);
    WriteLe16(out.data() + 6, seq);
    WriteLe16(out.data() + 8, static_cast<uint16_t>(cursor));
    WriteLe16(out.data() + 10, static_cast<uint16_t>(ndp_offset));

    uint8_t* ndp = out.data() + ndp_offset;
    std::memcpy(ndp, "NCM0", 4);
    WriteLe16(ndp + 4, static_cast<uint16_t>(ndp_len));
    WriteLe16(ndp + 6, 0);

    for (size_t i = 0; i < eth_frames.size(); ++i) {
        WriteLe16(ndp + 8 + i * 4, static_cast<uint16_t>(offsets[i]));
        WriteLe16(ndp + 10 + i * 4, static_cast<uint16_t>(eth_frames[i].size()));
        if (!eth_frames[i].empty()) {
            std::memcpy(out.data() + offsets[i], eth_frames[i].data(), eth_frames[i].size());
        }
    }
    return out;
}

std::vector<std::vector<uint8_t>> UnpackNtb16(const uint8_t* raw, size_t raw_len) {
    std::vector<std::vector<uint8_t>> frames;
    if (raw_len < 12 || std::memcmp(raw, "NCMH", 4) != 0) return frames;

    const uint16_t block_len = ReadLe16(raw + 8);
    uint16_t ndp_idx = ReadLe16(raw + 10);
    const size_t limit = block_len ? std::min<size_t>(raw_len, block_len) : raw_len;

    int guard = 0;
    while (ndp_idx != 0 && ndp_idx + 8 <= limit && guard++ < 64) {
        if (std::memcmp(raw + ndp_idx, "NCM0", 4) != 0 &&
            std::memcmp(raw + ndp_idx, "NCM1", 4) != 0) {
            break;
        }
        const uint16_t ndp_len = ReadLe16(raw + ndp_idx + 4);
        const uint16_t next_ndp = ReadLe16(raw + ndp_idx + 6);
        if (ndp_len < 12) break;

        size_t pos = ndp_idx + 8;
        const size_t end = std::min<size_t>(limit, static_cast<size_t>(ndp_idx) + ndp_len);
        while (pos + 4 <= end) {
            const uint16_t dg_idx = ReadLe16(raw + pos);
            const uint16_t dg_len = ReadLe16(raw + pos + 2);
            pos += 4;
            if (dg_idx == 0 && dg_len == 0) break;
            if (static_cast<size_t>(dg_idx) + dg_len <= limit && dg_len >= 14) {
                frames.emplace_back(raw + dg_idx, raw + dg_idx + dg_len);
            }
        }
        ndp_idx = next_ndp;
    }
    return frames;
}

// ---------------- WinUsbNcmTransport ----------------

WinUsbNcmTransport::~WinUsbNcmTransport() {
    Close();
}

void WinUsbNcmTransport::Close() {
    stop_int_.store(true);
    if (int_drain_thread_.joinable()) {
        int_drain_thread_.join();
    }
    if (data_wh_) {
        WinUsb_Free(data_wh_);
        data_wh_ = nullptr;
    }
    if (ctl_wh_) {
        WinUsb_Free(ctl_wh_);
        ctl_wh_ = nullptr;
    }
    if (data_dev_ != INVALID_HANDLE_VALUE) {
        CloseHandle(data_dev_);
        data_dev_ = INVALID_HANDLE_VALUE;
    }
    if (ctl_dev_ != INVALID_HANDLE_VALUE) {
        CloseHandle(ctl_dev_);
        ctl_dev_ = INVALID_HANDLE_VALUE;
    }
    if (rx_event_) {
        CloseHandle(rx_event_);
        rx_event_ = nullptr;
    }
    if (tx_event_) {
        CloseHandle(tx_event_);
        tx_event_ = nullptr;
    }
}

bool WinUsbNcmTransport::FindAppleWinUsbPath(const std::wstring& mi_tag, std::wstring& out_path) {
    const std::wstring mi_lower = ToLower(mi_tag);
    const auto guids = DiscoverAppleRegistryGuids(mi_lower);

    for (const GUID& g : guids) {
        HDEVINFO hdev = SetupDiGetClassDevsW(&g, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        if (hdev == INVALID_HANDLE_VALUE) continue;

        SP_DEVICE_INTERFACE_DATA iface{};
        iface.cbSize = sizeof(iface);
        for (DWORD idx = 0; SetupDiEnumDeviceInterfaces(hdev, nullptr, &g, idx, &iface); ++idx) {
            DWORD req = 0;
            SetupDiGetDeviceInterfaceDetailW(hdev, &iface, nullptr, 0, &req, nullptr);
            if (req == 0) continue;

            std::vector<uint8_t> buf(req);
            auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
            detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
            if (SetupDiGetDeviceInterfaceDetailW(hdev, &iface, detail, req, nullptr, nullptr)) {
                std::wstring path(detail->DevicePath);
                std::wstring pl = ToLower(path);
                if (pl.find(L"vid_05ac") != std::wstring::npos &&
                    pl.find(mi_lower) != std::wstring::npos) {
                    out_path = std::move(path);
                    SetupDiDestroyDeviceInfoList(hdev);
                    return true;
                }
            }
        }
        SetupDiDestroyDeviceInfoList(hdev);
    }
    return false;
}

bool WinUsbNcmTransport::OpenWinUsbHandle(
    const std::wstring& path,
    HANDLE& out_dev,
    WINUSB_INTERFACE_HANDLE& out_wh,
    std::string& out_error) {
    out_dev = CreateFileW(
        path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED,
        nullptr);
    if (out_dev == INVALID_HANDLE_VALUE) {
        std::ostringstream oss;
        oss << "CreateFileW failed (Win32 err=" << GetLastError() << ")";
        out_error = oss.str();
        return false;
    }
    if (!WinUsb_Initialize(out_dev, &out_wh)) {
        std::ostringstream oss;
        oss << "WinUsb_Initialize failed (Win32 err=" << GetLastError() << ")";
        out_error = oss.str();
        CloseHandle(out_dev);
        out_dev = INVALID_HANDLE_VALUE;
        return false;
    }
    return true;
}

bool WinUsbNcmTransport::QueryAppleMode(std::vector<uint8_t>& out_mode, std::string& out_error) {
    std::wstring path;
    if (!FindAppleWinUsbPath(L"mi_01", path)) {
        out_error = "No Apple MI_01 WinUSB device found.";
        return false;
    }
    HANDLE dh = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE wh = nullptr;
    if (!OpenWinUsbHandle(path, dh, wh, out_error)) return false;

    uint8_t buf[4] = {};
    ULONG xfer = 0;
    bool ok = ControlTransfer(wh, 0xC0, kAppleGetMode, 0, 0, buf, 4, xfer, out_error);
    if (ok) out_mode.assign(buf, buf + xfer);
    WinUsb_Free(wh);
    CloseHandle(dh);
    return ok;
}

bool WinUsbNcmTransport::SetAppleMode(uint16_t mode, uint8_t& out_resp, std::string& out_error) {
    std::wstring path;
    if (!FindAppleWinUsbPath(L"mi_01", path)) {
        out_error = "No Apple MI_01 WinUSB device found.";
        return false;
    }
    HANDLE dh = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE wh = nullptr;
    if (!OpenWinUsbHandle(path, dh, wh, out_error)) return false;

    uint8_t buf[1] = {};
    ULONG xfer = 0;
    bool ok = ControlTransfer(wh, 0xC0, kAppleSetMode, 0, mode, buf, 1, xfer, out_error);
    if (ok && xfer >= 1) out_resp = buf[0];
    WinUsb_Free(wh);
    CloseHandle(dh);
    return ok;
}

bool WinUsbNcmTransport::OpenNcmPair(int pair, std::string& out_error) {
    Close();
    const std::wstring ctl_mi = (pair == 2) ? L"mi_04" : L"mi_02";
    const std::wstring data_mi = (pair == 2) ? L"mi_05" : L"mi_03";
    const uint16_t ctl_if_num = (pair == 2) ? 4 : 2;

    std::wstring ctl_path, data_path;
    if (!FindAppleWinUsbPath(ctl_mi, ctl_path)) {
        out_error = "Control WinUSB interface not found (bind MI_04 to WinUSB).";
        return false;
    }
    if (!FindAppleWinUsbPath(data_mi, data_path)) {
        out_error = "Data WinUSB interface not found (bind MI_05 to WinUSB).";
        return false;
    }

    if (!OpenWinUsbHandle(ctl_path, ctl_dev_, ctl_wh_, out_error)) return false;
    if (!OpenWinUsbHandle(data_path, data_dev_, data_wh_, out_error)) {
        Close();
        return false;
    }

    // 1. Query CDC-NCM NTB parameters (28 bytes)
    uint8_t ntb_raw[28] = {};
    ULONG xfer = 0;
    if (!ControlTransfer(ctl_wh_, 0xA1, kCdcGetNtbParams, 0, ctl_if_num, ntb_raw, 28, xfer, out_error) ||
        xfer < 28) {
        Close();
        return false;
    }
    ntb_params_.formats_supported = ReadLe16(ntb_raw + 2);
    ntb_params_.in_max_size = ReadLe32(ntb_raw + 4);
    ntb_params_.in_divisor = ReadLe16(ntb_raw + 8);
    ntb_params_.in_remainder = ReadLe16(ntb_raw + 10);
    ntb_params_.in_alignment = ReadLe16(ntb_raw + 12);
    ntb_params_.out_max_size = ReadLe32(ntb_raw + 16);
    ntb_params_.out_divisor = ReadLe16(ntb_raw + 20);
    ntb_params_.out_remainder = ReadLe16(ntb_raw + 22);
    ntb_params_.out_alignment = ReadLe16(ntb_raw + 24);
    ntb_params_.out_max_datagrams = ReadLe16(ntb_raw + 26);

    const uint32_t in_size = std::min<uint32_t>(ntb_params_.in_max_size, 32764);
    std::string ignored_err;
    uint8_t in_size_le[4] = {
        static_cast<uint8_t>(in_size & 0xFF),
        static_cast<uint8_t>((in_size >> 8) & 0xFF),
        static_cast<uint8_t>((in_size >> 16) & 0xFF),
        static_cast<uint8_t>((in_size >> 24) & 0xFF),
    };
    ControlTransfer(ctl_wh_, 0x21, kCdcSetNtbInputSize, 0, ctl_if_num, in_size_le, 4, xfer, ignored_err);
    ControlTransfer(ctl_wh_, 0x21, kCdcSetEthPacketFilter, 0x000F, ctl_if_num, nullptr, 0, xfer, ignored_err);

    // 2. Start optional Interrupt-IN drainer thread if control interface exposes an Interrupt pipe
    USB_INTERFACE_DESCRIPTOR ctl_desc{};
    if (WinUsb_QueryInterfaceSettings(ctl_wh_, 0, &ctl_desc)) {
        for (UCHAR i = 0; i < ctl_desc.bNumEndpoints; ++i) {
            WINUSB_PIPE_INFORMATION pi{};
            if (WinUsb_QueryPipe(ctl_wh_, 0, i, &pi) && (pi.PipeId & 0x80)) {
                ULONG int_tmo = 200;
                WinUsb_SetPipePolicy(ctl_wh_, pi.PipeId, PIPE_TRANSFER_TIMEOUT, sizeof(int_tmo), &int_tmo);
                stop_int_.store(false);
                uint8_t int_pipe = pi.PipeId;
                int_drain_thread_ = std::thread([this, int_pipe]() {
                    uint8_t ibuf[64];
                    ULONG got = 0;
                    while (!stop_int_.load()) {
                        WinUsb_ReadPipe(ctl_wh_, int_pipe, ibuf, sizeof(ibuf), &got, nullptr);
                    }
                });
                break;
            }
        }
    }

    // 3. Activate Data Interface Alternate Setting 1 (Bulk IN/OUT)
    WinUsb_SetCurrentAlternateSetting(data_wh_, 0);
    if (!WinUsb_SetCurrentAlternateSetting(data_wh_, 1)) {
        std::ostringstream oss;
        oss << "WinUsb_SetCurrentAlternateSetting(1) failed (err=" << GetLastError() << ")";
        out_error = oss.str();
        Close();
        return false;
    }

    USB_INTERFACE_DESCRIPTOR data_desc{};
    if (!WinUsb_QueryInterfaceSettings(data_wh_, 1, &data_desc)) {
        out_error = "WinUsb_QueryInterfaceSettings(alt=1) failed.";
        Close();
        return false;
    }
    bulk_in_pipe_ = 0;
    bulk_out_pipe_ = 0;
    for (UCHAR i = 0; i < data_desc.bNumEndpoints; ++i) {
        WINUSB_PIPE_INFORMATION pi{};
        if (WinUsb_QueryPipe(data_wh_, 1, i, &pi)) {
            if (pi.PipeId & 0x80) {
                bulk_in_pipe_ = pi.PipeId;
            } else {
                bulk_out_pipe_ = pi.PipeId;
            }
        }
    }
    if (!bulk_in_pipe_ || !bulk_out_pipe_) {
        out_error = "Bulk IN/OUT endpoints not found on Data Alt=1.";
        Close();
        return false;
    }

    rx_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    tx_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    rx_buf_.resize(std::max<size_t>(in_size, 32764));
    return true;
}

bool WinUsbNcmTransport::SendEthernetFrame(const std::vector<uint8_t>& eth_frame, std::string& out_error) {
    auto ntb = PackNtb16Single(eth_frame.data(), eth_frame.size(), tx_seq_++, ntb_params_);
    ResetEvent(tx_event_);
    OVERLAPPED ov{};
    ov.hEvent = tx_event_;

    ULONG sent = 0;
    BOOL ok = WinUsb_WritePipe(
        data_wh_, bulk_out_pipe_, ntb.data(), static_cast<ULONG>(ntb.size()), &sent, &ov);
    if (!ok) {
        DWORD err = GetLastError();
        if (err != ERROR_IO_PENDING) {
            std::ostringstream oss;
            oss << "WinUsb_WritePipe failed (err=" << err << ")";
            out_error = oss.str();
            return false;
        }
        DWORD wait = WaitForSingleObject(tx_event_, 500);
        if (wait != WAIT_OBJECT_0) {
            WinUsb_AbortPipe(data_wh_, bulk_out_pipe_);
            out_error = "WinUsb_WritePipe timed out.";
            return false;
        }
        if (!WinUsb_GetOverlappedResult(data_wh_, &ov, &sent, FALSE)) {
            std::ostringstream oss;
            oss << "WinUsb_GetOverlappedResult(TX) failed (err=" << GetLastError() << ")";
            out_error = oss.str();
            return false;
        }
    }
    return true;
}

bool WinUsbNcmTransport::SendEthernetBatch(
    const std::vector<std::vector<uint8_t>>& eth_frames,
    std::string& out_error) {
    if (eth_frames.empty()) return true;
    auto ntb = PackNtb16Batch(eth_frames, tx_seq_++, ntb_params_);
    ResetEvent(tx_event_);
    OVERLAPPED ov{};
    ov.hEvent = tx_event_;

    ULONG sent = 0;
    BOOL ok = WinUsb_WritePipe(
        data_wh_, bulk_out_pipe_, ntb.data(), static_cast<ULONG>(ntb.size()), &sent, &ov);
    if (!ok) {
        DWORD err = GetLastError();
        if (err != ERROR_IO_PENDING) {
            std::ostringstream oss;
            oss << "WinUsb_WritePipe(batch) failed (err=" << err << ")";
            out_error = oss.str();
            return false;
        }
        if (WaitForSingleObject(tx_event_, 500) != WAIT_OBJECT_0 ||
            !WinUsb_GetOverlappedResult(data_wh_, &ov, &sent, FALSE)) {
            WinUsb_AbortPipe(data_wh_, bulk_out_pipe_);
            out_error = "WinUsb_WritePipe(batch) timed out.";
            return false;
        }
    }
    return true;
}

bool WinUsbNcmTransport::RecvEthernetFrames(
    std::vector<std::vector<uint8_t>>& out_frames,
    uint32_t timeout_ms,
    std::string& out_error) {
    out_frames.clear();
    ResetEvent(rx_event_);
    OVERLAPPED ov{};
    ov.hEvent = rx_event_;

    ULONG got = 0;
    BOOL ok = WinUsb_ReadPipe(
        data_wh_, bulk_in_pipe_, rx_buf_.data(), static_cast<ULONG>(rx_buf_.size()), &got, &ov);
    if (!ok) {
        DWORD err = GetLastError();
        if (err == ERROR_IO_PENDING) {
            DWORD wait = WaitForSingleObject(rx_event_, timeout_ms);
            if (wait == WAIT_TIMEOUT) {
                WinUsb_AbortPipe(data_wh_, bulk_in_pipe_);
                WaitForSingleObject(rx_event_, 50);
                return true;  // Clean timeout, zero frames
            }
            if (!WinUsb_GetOverlappedResult(data_wh_, &ov, &got, FALSE)) {
                DWORD rerr = GetLastError();
                if (rerr == ERROR_OPERATION_ABORTED || rerr == ERROR_SEM_TIMEOUT) return true;
                std::ostringstream oss;
                oss << "WinUsb_GetOverlappedResult(RX) failed (err=" << rerr << ")";
                out_error = oss.str();
                return false;
            }
        } else if (err == ERROR_SEM_TIMEOUT || err == ERROR_OPERATION_ABORTED) {
            return true;
        } else {
            std::ostringstream oss;
            oss << "WinUsb_ReadPipe failed (err=" << err << ")";
            out_error = oss.str();
            return false;
        }
    }

    if (got > 0) {
        out_frames = UnpackNtb16(rx_buf_.data(), got);
    }
    return true;
}

}  // namespace sidecar::usb
