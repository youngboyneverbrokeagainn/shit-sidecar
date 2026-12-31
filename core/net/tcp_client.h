#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "net/ipv6_stack.h"
#include "usb_ncm/winusb_ncm.h"

namespace sidecar::net {

// Minimal user-space TCP-over-IPv6 client running directly over WinUsbNcmTransport.
// Handles SYN/SYN-ACK/ACK, automatic NDP Neighbor Advertisement replies, MSS chunking, and FIN/RST.
class UserTcpClient {
public:
    UserTcpClient(
        sidecar::usb::WinUsbNcmTransport& ncm,
        const MacAddr& peer_mac,
        const Ipv6Addr& peer_ip,
        uint16_t dst_port);
    ~UserTcpClient();

    bool Connect(uint32_t timeout_ms, std::string& out_error);
    bool Send(const std::vector<uint8_t>& data, std::string& out_error);
    bool Recv(std::vector<uint8_t>& out_data, uint32_t timeout_ms, std::string& out_error);
    void Close();

    bool IsConnected() const { return connected_ && !closed_; }

private:
    bool SendSegment(uint8_t flags, const uint8_t* payload, size_t payload_len, std::string& out_error);
    bool PollOnce(uint32_t timeout_ms, std::string& out_error);

    sidecar::usb::WinUsbNcmTransport& ncm_;
    MacAddr peer_mac_{};
    Ipv6Addr peer_ip_{};
    uint16_t sport_ = 0;
    uint16_t dport_ = 0;
    uint32_t seq_ = 0;
    uint32_t ack_ = 0;
    bool connected_ = false;
    bool closed_ = false;
    std::vector<uint8_t> rx_buf_;
};

}  // namespace sidecar::net
