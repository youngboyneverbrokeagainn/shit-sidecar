#pragma once

#include <windows.h>
#include <winusb.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace sidecar::usb {

struct NtbParameters {
    uint16_t formats_supported = 0;
    uint32_t in_max_size = 16384;
    uint16_t in_divisor = 4;
    uint16_t in_remainder = 0;
    uint16_t in_alignment = 4;
    uint32_t out_max_size = 16384;
    uint16_t out_divisor = 4;
    uint16_t out_remainder = 0;
    uint16_t out_alignment = 4;
    uint16_t out_max_datagrams = 0;
};

// Pure NTB-16 framing helpers (independent of hardware for zero-cost unit testing & batching)
std::vector<uint8_t> PackNtb16Single(
    const uint8_t* eth_frame,
    size_t eth_len,
    uint16_t seq,
    const NtbParameters& params);

std::vector<uint8_t> PackNtb16Batch(
    const std::vector<std::vector<uint8_t>>& eth_frames,
    uint16_t seq,
    const NtbParameters& params);

std::vector<std::vector<uint8_t>> UnpackNtb16(const uint8_t* raw, size_t raw_len);

// User-mode Windows WinUSB CDC-NCM transport with Overlapped Async I/O.
// Zero kernel drivers required; talks directly to Apple Config 5 MI_01 / MI_04 / MI_05.
class WinUsbNcmTransport {
public:
    WinUsbNcmTransport() = default;
    ~WinUsbNcmTransport();

    WinUsbNcmTransport(const WinUsbNcmTransport&) = delete;
    WinUsbNcmTransport& operator=(const WinUsbNcmTransport&) = delete;

    // Sends APPLE_VEND_SPECIFIC_GET_MODE (0x45) over MI_01 (e.g. 03030300 vs 05030300)
    static bool QueryAppleMode(std::vector<uint8_t>& out_mode, std::string& out_error);

    // Sends APPLE_VEND_SPECIFIC_SET_MODE (0x52) over MI_01 (mode=3 -> Config 5 / CDC-NCM)
    static bool SetAppleMode(uint16_t mode, uint8_t& out_resp, std::string& out_error);

    // Opens NCM pair: pair=2 -> MI_04 (Control) + MI_05 (Data) [Sidecar/RDLink private link]
    //                 pair=1 -> MI_02 (Control) + MI_03 (Data) [Tethering link]
    bool OpenNcmPair(int pair, std::string& out_error);

    // Sends one or more Ethernet frames wrapped in a single NTB-16 block via Overlapped WinUSB
    bool SendEthernetFrame(const std::vector<uint8_t>& eth_frame, std::string& out_error);
    bool SendEthernetBatch(const std::vector<std::vector<uint8_t>>& eth_frames, std::string& out_error);

    // Receives next NTB-16 transfer (up to timeout_ms) and unpacks all Ethernet frames.
    // Returns true on success or timeout (out_frames empty on timeout); false on hard USB error.
    bool RecvEthernetFrames(
        std::vector<std::vector<uint8_t>>& out_frames,
        uint32_t timeout_ms,
        std::string& out_error);

    const NtbParameters& Params() const { return ntb_params_; }
    uint8_t BulkInPipe() const { return bulk_in_pipe_; }
    uint8_t BulkOutPipe() const { return bulk_out_pipe_; }
    bool IsOpen() const { return data_wh_ != nullptr; }

    void Close();

private:
    static bool FindAppleWinUsbPath(const std::wstring& mi_tag, std::wstring& out_path);
    static bool OpenWinUsbHandle(
        const std::wstring& path,
        HANDLE& out_dev,
        WINUSB_INTERFACE_HANDLE& out_wh,
        std::string& out_error);

    HANDLE ctl_dev_ = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE ctl_wh_ = nullptr;
    HANDLE data_dev_ = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE data_wh_ = nullptr;

    HANDLE rx_event_ = nullptr;
    HANDLE tx_event_ = nullptr;
    std::vector<uint8_t> rx_buf_;

    uint8_t bulk_in_pipe_ = 0;
    uint8_t bulk_out_pipe_ = 0;
    uint16_t tx_seq_ = 0;
    NtbParameters ntb_params_{};

    std::atomic<bool> stop_int_{false};
    std::thread int_drain_thread_;
};

}  // namespace sidecar::usb
