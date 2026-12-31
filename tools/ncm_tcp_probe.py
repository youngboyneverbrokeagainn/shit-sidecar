#!/usr/bin/env python3
"""
shit-sidecar — Phase 1 User-Mode TCP/IPv6 Probe for Apple RSD (_remoted._tcp) & Rapport (_companion-link._tcp)

Builds a minimal user-space TCP-over-IPv6 stack on top of our WinUSB CDC-NCM (NTB-16)
transport (tools/ncm_mdns_probe.py), with zero external dependencies and zero kernel drivers.

Live experiments executed against the connected iPad Pro (Config 5, MI_04 + MI_05):
  1. Discovers the iPad's IPv6 address, MAC, _remoted._tcp port, and _companion-link._tcp port via mDNS.
  2. Connects via TCP to _remoted._tcp (RSD), sends HTTP/2 preface + RemoteXPC handshake,
     and dumps the iPad's full Remote Service Discovery manifest (all services & ports!).
  3. Connects via TCP to _companion-link._tcp (Rapport), sends:
       (a) Frame 0x03 (PS_Start / Pair-Setup M1) to observe exact USB Pair-Setup policy/response
       (b) Frame 0x05 (PV_Start / Pair-Verify M1) to observe exact Rapport M2 / error response

Usage:
  python tools/ncm_tcp_probe.py
  python tools/ncm_tcp_probe.py --dump captures/exp4_tcp_probe.json
"""

from __future__ import annotations

import argparse
import ctypes
from ctypes import wintypes
import ipaddress
import json
import os
import random
import struct
import sys
import time
from pathlib import Path
from typing import Any

# Import our Phase 1 WinUSB/NTB-16/IPv6/mDNS primitives
sys.path.insert(0, str(Path(__file__).resolve().parent))
import ncm_mdns_probe as ncm  # noqa: E402

# TCP flags
TCP_FIN = 0x01
TCP_SYN = 0x02
TCP_RST = 0x04
TCP_PSH = 0x08
TCP_ACK = 0x10

# RemoteXPC constants
XPC_WRAPPER_MAGIC = 0x29B00B92
XPC_PAYLOAD_MAGIC = 0x42133742
HTTP2_PREFACE = b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"


def build_tcp_ipv6(
    src_ip: bytes,
    dst_ip: bytes,
    sport: int,
    dport: int,
    seq: int,
    ack: int,
    flags: int,
    window: int = 65535,
    payload: bytes = b"",
) -> bytes:
    data_offset = (5 << 4)
    hdr_no_csum = struct.pack(
        "!HHIIBBHHH",
        sport,
        dport,
        seq & 0xFFFFFFFF,
        ack & 0xFFFFFFFF,
        data_offset,
        flags,
        window,
        0,
        0,
    )
    tcp_len = len(hdr_no_csum) + len(payload)
    pseudo = src_ip + dst_ip + struct.pack("!II", tcp_len, 6)
    csum = ncm._inet_checksum(pseudo + hdr_no_csum + payload)
    hdr = struct.pack(
        "!HHIIBBHHH",
        sport,
        dport,
        seq & 0xFFFFFFFF,
        ack & 0xFFFFFFFF,
        data_offset,
        flags,
        window,
        csum,
        0,
    )
    return hdr + payload


class NcmLink:
    """Thin user-mode CDC-NCM Ethernet/IPv6 link wrapper over WinUSB."""

    def __init__(self, pair: int = 2) -> None:
        self.ctl_mi, self.data_mi, self.ctl_if_num = (
            ("mi_04", "mi_05", 4) if pair == 2 else ("mi_02", "mi_03", 2)
        )
        self.setupapi, self.kernel32, self.winusb = ncm._setup_apis()
        ctl_path = ncm.find_winusb_path_for_mi(self.setupapi, self.ctl_mi)
        data_path = ncm.find_winusb_path_for_mi(self.setupapi, self.data_mi)
        if not ctl_path or not data_path:
            raise RuntimeError(f"WinUSB interface missing for {self.ctl_mi}/{self.data_mi}")

        self.ctl_dh, self.ctl_wh = ncm.open_winusb(self.kernel32, self.winusb, ctl_path)
        self.data_dh, self.data_wh = ncm.open_winusb(self.kernel32, self.winusb, data_path)

        ntb_raw = ncm.ctrl_xfer(
            self.winusb, self.ctl_wh, 0xA1, ncm.CDC_GET_NTB_PARAMETERS, 0, self.ctl_if_num, read_len=28
        )
        (
            _, _, dw_in_max, _, _, _, _,
            _dw_out_max, self.out_div, self.out_rem, self.out_align, _,
        ) = struct.unpack_from("<HHIHHHHIHHHH", ntb_raw, 0)
        self.in_size = min(dw_in_max, 16384)
        try:
            ncm.ctrl_xfer(
                self.winusb, self.ctl_wh, 0x21, ncm.CDC_SET_NTB_INPUT_SIZE,
                0, self.ctl_if_num, data=struct.pack("<I", self.in_size)
            )
            ncm.ctrl_xfer(
                self.winusb, self.ctl_wh, 0x21, ncm.CDC_SET_ETHERNET_PACKET_FILTER,
                0x000F, self.ctl_if_num
            )
        except OSError:
            pass

        self.winusb.WinUsb_SetCurrentAlternateSetting(self.data_wh, 0)
        if not self.winusb.WinUsb_SetCurrentAlternateSetting(self.data_wh, 1):
            raise OSError("SetCurrentAlternateSetting(1) failed")

        desc = ncm.USB_INTERFACE_DESCRIPTOR()
        self.winusb.WinUsb_QueryInterfaceSettings(self.data_wh, 1, ctypes.byref(desc))
        self.bulk_in = self.bulk_out = 0
        for i in range(desc.bNumEndpoints):
            pi = ncm.WINUSB_PIPE_INFORMATION()
            if self.winusb.WinUsb_QueryPipe(self.data_wh, 1, i, ctypes.byref(pi)):
                if pi.PipeId & 0x80:
                    self.bulk_in = pi.PipeId
                else:
                    self.bulk_out = pi.PipeId

        tmo = wintypes.ULONG(150)
        self.winusb.WinUsb_SetPipePolicy(self.data_wh, self.bulk_in, ncm.PIPE_TRANSFER_TIMEOUT, 4, ctypes.byref(tmo))
        self.winusb.WinUsb_SetPipePolicy(self.data_wh, self.bulk_out, ncm.PIPE_TRANSFER_TIMEOUT, 4, ctypes.byref(tmo))

        self.rx_buf = ctypes.create_string_buffer(max(self.in_size, 16384))
        self.tx_seq = 0
        self.peer_mac: bytes | None = None
        self.peer_ip: bytes | None = None

    def close(self) -> None:
        self.winusb.WinUsb_Free(self.data_wh)
        self.winusb.WinUsb_Free(self.ctl_wh)
        self.kernel32.CloseHandle(self.data_dh)
        self.kernel32.CloseHandle(self.ctl_dh)

    def send_eth(self, frame: bytes) -> None:
        ntb = ncm.pack_ntb16(
            frame, self.tx_seq,
            ndp_align=self.out_align, out_div=self.out_div, out_rem=self.out_rem,
        )
        self.tx_seq += 1
        sent = wintypes.ULONG(0)
        buf = ctypes.create_string_buffer(ntb, len(ntb))
        if not self.winusb.WinUsb_WritePipe(self.data_wh, self.bulk_out, buf, len(ntb), ctypes.byref(sent), None):
            raise OSError(f"WritePipe failed (err={ctypes.get_last_error()})")

    def recv_eth_batch(self) -> list[bytes]:
        got = wintypes.ULONG(0)
        ok = self.winusb.WinUsb_ReadPipe(self.data_wh, self.bulk_in, self.rx_buf, len(self.rx_buf), ctypes.byref(got), None)
        if not ok:
            err = ctypes.get_last_error()
            if err in (121, 995):
                return []
            self.winusb.WinUsb_ResetPipe(self.data_wh, self.bulk_in)
            return []
        return ncm.unpack_ntb16(self.rx_buf.raw[: got.value]) if got.value else []

    def handle_ndp_if_needed(self, eth: bytes) -> None:
        if len(eth) < 54 or struct.unpack_from("!H", eth, 12)[0] != 0x86DD:
            return
        src_mac = eth[6:12]
        ip6 = eth[14:]
        pay_len, next_hdr = struct.unpack_from("!HB", ip6, 4)
        src_ip = ip6[8:24]
        payload = ip6[40 : 40 + pay_len]
        if next_hdr == 58 and len(payload) >= 24 and payload[0] == 135:
            target = payload[8:24]
            if target == ncm.HOST_IPV6:
                self.send_eth(ncm.build_neighbor_advertisement(src_ip, src_mac, ncm.HOST_IPV6))

    def discover_services(self, timeout: float = 5.0) -> dict[str, Any]:
        info: dict[str, Any] = {"ipv6": None, "mac": None, "remoted_port": None, "companion_port": None, "txt": {}}
        targets = ["_services._dns-sd._udp.local", "_remoted._tcp.local", "_companion-link._tcp.local", "_rdlink._tcp.local"]
        self.send_eth(ncm.build_router_solicitation())
        self.send_eth(ncm.build_echo_request(seq=1))
        self.send_eth(ncm.build_mdns_ptr_query(targets, unicast_response=False))

        t_end = time.monotonic() + timeout
        last_q = time.monotonic()
        while time.monotonic() < t_end:
            if time.monotonic() - last_q >= 1.5:
                self.send_eth(ncm.build_mdns_ptr_query(targets, unicast_response=False))
                last_q = time.monotonic()

            for eth in self.recv_eth_batch():
                self.handle_ndp_if_needed(eth)
                if len(eth) < 54 or struct.unpack_from("!H", eth, 12)[0] != 0x86DD:
                    continue
                src_mac = eth[6:12]
                ip6 = eth[14:]
                pay_len, next_hdr = struct.unpack_from("!HB", ip6, 4)
                src_ip = ip6[8:24]
                payload = ip6[40 : 40 + pay_len]
                if next_hdr == 17 and len(payload) >= 8:
                    sport, dport, ulen, _ = struct.unpack_from("!HHHH", payload, 0)
                    if sport == 5353 or dport == 5353:
                        parsed = ncm.parse_dns_packet(payload[8:ulen])
                        for rec in parsed.get("records", []):
                            if rec.get("kind") == "AAAA":
                                self.peer_ip = ipaddress.IPv6Address(rec["ipv6"]).packed
                                self.peer_mac = src_mac
                                info["ipv6"] = rec["ipv6"]
                                info["mac"] = src_mac.hex(":")
                            elif rec.get("kind") == "SRV":
                                name = rec["name"].lower()
                                if "_remoted._tcp" in name:
                                    info["remoted_port"] = rec["port"]
                                elif "_companion-link._tcp" in name:
                                    info["companion_port"] = rec["port"]
                                elif "_rdlink._tcp" in name:
                                    info["rdlink_port"] = rec["port"]
                            elif rec.get("kind") == "TXT":
                                info["txt"][rec["name"]] = rec["txt"]
            if self.peer_ip and info["remoted_port"] and info["companion_port"]:
                break
        return info


class UserTcpSocket:
    """Minimal user-space TCP over IPv6 on top of NcmLink."""

    def __init__(self, link: NcmLink, dport: int) -> None:
        assert link.peer_ip and link.peer_mac
        self.link = link
        self.sport = random.randint(40000, 60000)
        self.dport = dport
        self.seq = random.randint(100000, 0x7FFFFFFF)
        self.ack = 0
        self.connected = False
        self.closed = False
        self.rx_stream = bytearray()

    def _send_seg(self, flags: int, payload: bytes = b"") -> None:
        assert self.link.peer_ip and self.link.peer_mac
        tcp = build_tcp_ipv6(
            ncm.HOST_IPV6, self.link.peer_ip, self.sport, self.dport, self.seq, self.ack, flags, payload=payload
        )
        ip6 = ncm.build_ipv6_packet(ncm.HOST_IPV6, self.link.peer_ip, 6, tcp, hop_limit=64)
        self.link.send_eth(ncm.wrap_eth_ipv6(self.link.peer_mac, ncm.HOST_MAC, ip6))
        if flags & TCP_SYN:
            self.seq = (self.seq + 1) & 0xFFFFFFFF
        if flags & TCP_FIN:
            self.seq = (self.seq + 1) & 0xFFFFFFFF
        if payload:
            self.seq = (self.seq + len(payload)) & 0xFFFFFFFF

    def _poll_once(self) -> bool:
        got_data = False
        for eth in self.link.recv_eth_batch():
            self.link.handle_ndp_if_needed(eth)
            if len(eth) < 54 or struct.unpack_from("!H", eth, 12)[0] != 0x86DD:
                continue
            ip6 = eth[14:]
            pay_len, next_hdr = struct.unpack_from("!HB", ip6, 4)
            if next_hdr != 6 or pay_len < 20:
                continue
            tcp = ip6[40 : 40 + pay_len]
            sp, dp, seq, ack, doff_b, flags = struct.unpack_from("!HHIIBB", tcp, 0)
            if sp != self.dport or dp != self.sport:
                continue
            hdr_len = (doff_b >> 4) * 4
            data = tcp[hdr_len:]

            if flags & TCP_RST:
                self.closed = True
                return got_data

            if not self.connected and (flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK):
                self.ack = (seq + 1) & 0xFFFFFFFF
                self.connected = True
                self._send_seg(TCP_ACK)
                continue

            if self.connected:
                if data:
                    if seq == self.ack:
                        self.rx_stream.extend(data)
                        self.ack = (self.ack + len(data)) & 0xFFFFFFFF
                        got_data = True
                    elif seq < self.ack and seq + len(data) > self.ack:
                        overlap = self.ack - seq
                        self.rx_stream.extend(data[overlap:])
                        self.ack = (self.ack + len(data) - overlap) & 0xFFFFFFFF
                        got_data = True
                    self._send_seg(TCP_ACK)
                if flags & TCP_FIN:
                    self.ack = (self.ack + 1) & 0xFFFFFFFF
                    self._send_seg(TCP_ACK)
                    self.closed = True
        return got_data

    def connect(self, timeout: float = 3.0) -> bool:
        self._send_seg(TCP_SYN)
        t_end = time.monotonic() + timeout
        while time.monotonic() < t_end and not self.connected and not self.closed:
            self._poll_once()
        return self.connected

    def send(self, data: bytes) -> None:
        # Chunk safely under standard MTU
        mss = 1400
        for off in range(0, len(data), mss):
            chunk = data[off : off + mss]
            self._send_seg(TCP_PSH | TCP_ACK, chunk)

    def recv_for(self, duration: float = 2.0) -> bytes:
        t_end = time.monotonic() + duration
        while time.monotonic() < t_end and not self.closed:
            self._poll_once()
        out = bytes(self.rx_stream)
        self.rx_stream.clear()
        return out

    def close(self) -> None:
        if self.connected and not self.closed:
            self._send_seg(TCP_FIN | TCP_ACK)
            self.closed = True


# ---------------- RemoteXPC / HTTP/2 Helpers ----------------

def h2_frame(ftype: int, flags: int, stream_id: int, payload: bytes) -> bytes:
    ln = len(payload)
    return struct.pack("!BHBB I", ln >> 8, ln & 0xFF, ftype, flags, stream_id & 0x7FFFFFFF) + payload


def xpc_empty_dict_wrapper(flags: int, msg_id: int = 0, include_dict: bool = True) -> bytes:
    if include_dict:
        # XPC payload: magic(0x42133742), ver(5), type(dict=0x0000F000), body_size(4), count(0)
        body = struct.pack("<IIIII", XPC_PAYLOAD_MAGIC, 5, 0x0000F000, 4, 0)
    else:
        body = b""
    # RemoteXPC wrapper: magic(4), flags(4), body_len(8), msg_id(8)
    hdr = struct.pack("<IIQQ", XPC_WRAPPER_MAGIC, flags, len(body), msg_id)
    return hdr + body


def _align4(n: int) -> int:
    return (n + 3) & ~3


def parse_xpc_object(buf: bytes, off: int) -> tuple[Any, int]:
    if off + 4 > len(buf):
        return None, len(buf)
    xtype = struct.unpack_from("<I", buf, off)[0]
    off += 4
    if xtype == 0x00001000:  # NULL
        return None, off
    if xtype == 0x00002000:  # BOOL
        val = bool(buf[off])
        return val, off + 4
    if xtype == 0x00003000:  # INT64
        val = struct.unpack_from("<q", buf, off)[0]
        return val, off + 8
    if xtype == 0x00004000:  # UINT64
        val = struct.unpack_from("<Q", buf, off)[0]
        return val, off + 8
    if xtype == 0x00005000:  # DOUBLE
        val = struct.unpack_from("<d", buf, off)[0]
        return val, off + 8
    if xtype == 0x00007000:  # DATE
        val = struct.unpack_from("<q", buf, off)[0]
        return f"Date({val})", off + 8
    if xtype == 0x00008000:  # DATA
        ln = struct.unpack_from("<I", buf, off)[0]
        off += 4
        val = buf[off : off + ln].hex()
        return f"bytes({ln}):{val[:32]}", off + _align4(ln)
    if xtype == 0x00009000:  # STRING
        ln = struct.unpack_from("<I", buf, off)[0]
        off += 4
        val = buf[off : off + ln].rstrip(b"\x00").decode("utf-8", errors="replace")
        return val, off + _align4(ln)
    if xtype == 0x0000A000:  # UUID
        val = buf[off : off + 16].hex()
        return f"uuid:{val}", off + 16
    if xtype == 0x0000E000:  # ARRAY
        size, count = struct.unpack_from("<II", buf, off)
        end = off + 4 + size
        off += 8
        arr = []
        for _ in range(count):
            v, off = parse_xpc_object(buf, off)
            arr.append(v)
        return arr, max(off, end)
    if xtype == 0x0000F000:  # DICT
        size, count = struct.unpack_from("<II", buf, off)
        end = off + 4 + size
        off += 8
        d: dict[str, Any] = {}
        for _ in range(count):
            nul = buf.find(b"\x00", off)
            if nul == -1:
                break
            key = buf[off:nul].decode("utf-8", errors="replace")
            off = _align4(nul + 1)
            val, off = parse_xpc_object(buf, off)
            d[key] = val
        return d, max(off, end)
    return f"<XPC type=0x{xtype:08X}>", len(buf)


def parse_h2_and_xpc(raw: bytes) -> list[dict[str, Any]]:
    """Extract HTTP/2 frames and decode any RemoteXPC dicts found inside DATA frames."""
    off = 0
    stream_data: dict[int, bytearray] = {}
    frames: list[dict[str, Any]] = []

    while off + 9 <= len(raw):
        ln = (raw[off] << 16) | (raw[off + 1] << 8) | raw[off + 2]
        ftype = raw[off + 3]
        flags = raw[off + 4]
        sid = struct.unpack_from("!I", raw, off + 5)[0] & 0x7FFFFFFF
        off += 9
        payload = raw[off : off + ln]
        off += ln
        frames.append({"type": ftype, "flags": flags, "stream": sid, "len": len(payload)})
        if ftype == 0x00:  # DATA
            stream_data.setdefault(sid, bytearray()).extend(payload)

    decoded: list[dict[str, Any]] = []
    for sid, data in stream_data.items():
        b = bytes(data)
        search_from = 0
        while True:
            pos = b.find(struct.pack("<I", XPC_PAYLOAD_MAGIC), search_from)
            if pos == -1 or pos + 8 > len(b):
                break
            obj, next_off = parse_xpc_object(b, pos + 8)
            decoded.append({"stream": sid, "offset": pos, "xpc": obj})
            search_from = max(pos + 8, next_off)
    return decoded


def probe_remoted_rsd(link: NcmLink, port: int) -> dict[str, Any]:
    print(f"\n=== [1] _remoted._tcp (RSD) Probe -> port {port} ===")
    sock = UserTcpSocket(link, port)
    if not sock.connect(timeout=3.0):
        print("[!] TCP connect başarısız!")
        return {"connected": False}
    print("[+] TCP bağlantısı açıldı (SYN -> SYN-ACK -> ACK)!")

    # HTTP/2 preface + SETTINGS + SETTINGS ACK + WINDOW_UPDATE + Stream 1 + Stream 3
    settings_payload = struct.pack("!HIHI", 0x03, 100, 0x04, 1048576)
    win_update = struct.pack("!I", 1048576)
    pkt = (
        HTTP2_PREFACE
        + h2_frame(0x04, 0x00, 0, settings_payload)
        + h2_frame(0x08, 0x00, 0, win_update)
        + h2_frame(0x01, 0x04, 1, b"")  # HEADERS stream 1, END_HEADERS
        + h2_frame(0x00, 0x00, 1, xpc_empty_dict_wrapper(flags=0x00000001, msg_id=0, include_dict=True))
        + h2_frame(0x01, 0x04, 3, b"")  # HEADERS stream 3, END_HEADERS
        + h2_frame(0x00, 0x00, 3, xpc_empty_dict_wrapper(flags=0x00000201, msg_id=0, include_dict=False))
    )
    sock.send(pkt)
    raw1 = sock.recv_for(1.0)
    # Acknowledge server SETTINGS and open window on Stream 1 & 3 so RSD manifest streams in
    ack_pkt = (
        h2_frame(0x04, 0x01, 0, b"")  # SETTINGS ACK
        + h2_frame(0x08, 0x00, 1, struct.pack("!I", 1048576))
        + h2_frame(0x08, 0x00, 3, struct.pack("!I", 1048576))
    )
    sock.send(ack_pkt)
    raw2 = sock.recv_for(2.0)
    raw = raw1 + raw2
    sock.close()
    print(f"[+] Alınan toplam byte: {len(raw)} (faz1={len(raw1)}, faz2={len(raw2)})")
    decoded = parse_h2_and_xpc(raw)
    for item in decoded:
        xpc = item.get("xpc")
        if isinstance(xpc, dict):
            svcs = xpc.get("Services", {})
            props = xpc.get("Properties", {})
            print(f"[+] RSD Stream {item['stream']} XPC Dict anahtarları: {list(xpc.keys())}")
            if isinstance(props, dict):
                safe_props = {
                    k: props[k]
                    for k in ("ProductType", "OSVersion", "BuildVersion", "HardwareModel", "DeviceClass")
                    if k in props
                }
                print(f"    Properties (özet): {safe_props}")
            if isinstance(svcs, dict):
                print(f"    [+] Toplam {len(svcs)} RemoteXPC/RSD servisi bulundu:")
                for sname in sorted(svcs.keys()):
                    sinfo = svcs[sname]
                    sport = sinfo.get("Port") if isinstance(sinfo, dict) else "?"
                    marker = "  <-- SIDECAR/RAPPORT!" if any(
                        w in sname.lower() for w in ("sidecar", "rapport", "rdlink", "companion", "display", "hid")
                    ) else ""
                    print(f"      - {sname:<52} port={sport}{marker}")
    return {"connected": True, "rx_bytes": len(raw), "decoded": decoded}


# ---------------- Minimal OPACK & TLV8 for Rapport Probe ----------------

def opack_str(s: str) -> bytes:
    b = s.encode("utf-8")
    if len(b) <= 0x20:
        return bytes([0x40 + len(b)]) + b
    return bytes([0x61, len(b)]) + b


def opack_bytes(b: bytes) -> bytes:
    if len(b) <= 0x20:
        return bytes([0x70 + len(b)]) + b
    return bytes([0x91, len(b)]) + b


def opack_dict_single(key: str, val_encoded: bytes) -> bytes:
    # 0xE1 = dict with 1 key-value pair
    return b"\xE1" + opack_str(key) + val_encoded


def tlv8_encode(items: list[tuple[int, bytes]]) -> bytes:
    out = bytearray()
    for t, v in items:
        out.append(t)
        out.append(len(v))
        out.extend(v)
    return bytes(out)


def rapport_frame(ftype: int, payload: bytes) -> bytes:
    ln = len(payload)
    return bytes([ftype, (ln >> 16) & 0xFF, (ln >> 8) & 0xFF, ln & 0xFF]) + payload


def probe_rapport_once(
    link: NcmLink,
    port: int,
    label: str,
    frame_type: int,
    tlv_items: list[tuple[int, bytes]],
    hold_seconds: float = 0.0,
) -> dict[str, Any]:
    print(f"\n=== [2] _companion-link._tcp (Rapport {label}) -> port {port} ===")
    sock = UserTcpSocket(link, port)
    if not sock.connect(timeout=3.0):
        print("[!] TCP connect başarısız!")
        return {"connected": False}
    print("[+] TCP bağlantısı açıldı!")

    tlv = tlv8_encode(tlv_items)
    payload = opack_dict_single("_pd", opack_bytes(tlv))
    frame = rapport_frame(frame_type, payload)
    print(f"[*] Gönderilen Rapport frame: type=0x{frame_type:02X}, len={len(payload)}, hex={frame.hex()}")
    sock.send(frame)
    raw = sock.recv_for(2.0)

    res: dict[str, Any] = {"connected": True, "rx_len": len(raw), "rx_hex": raw.hex()}
    if len(raw) >= 4:
        rtype = raw[0]
        rlen = (raw[1] << 16) | (raw[2] << 8) | raw[3]
        rbody = raw[4 : 4 + rlen]
        print(f"[+] Rapport yanıtı: type=0x{rtype:02X}, len={rlen}")
        print(f"    Hex (first 64B): {rbody[:64].hex()}")
        res["resp_type"] = f"0x{rtype:02X}"
        res["resp_len"] = rlen
    else:
        print(f"[*] Yanıt yok veya bağlantı kapandı (rx={len(raw)}B, closed={sock.closed}).")

    if hold_seconds > 0 and not sock.closed:
        print(f"[*] TCP bağlantısı {hold_seconds:.0f} saniye açık tutuluyor — iPad ekranını kontrol edin...")
        extra = sock.recv_for(hold_seconds)
        if extra:
            print(f"[+] Bekleme sırasında ek veri geldi ({len(extra)}B): {extra[:64].hex()}")

    sock.close()
    return res


def main() -> int:
    parser = argparse.ArgumentParser(description="shit-sidecar Phase 1 TCP Probe (RSD & Rapport)")
    parser.add_argument("--dump", type=Path, help="Optional JSON output path")
    parser.add_argument("--rsd-only", action="store_true", help="Only probe _remoted._tcp (RSD)")
    parser.add_argument("--rapport-only", action="store_true", help="Only probe _companion-link._tcp (Rapport)")
    parser.add_argument("--hold-ps", type=float, default=0.0, help="Send ONLY PS_Start and hold TCP open N seconds")
    args = parser.parse_args()

    link = NcmLink(pair=2)
    try:
        print("[*] iPad IPv6 ve mDNS servisleri keşfediliyor...")
        info = link.discover_services(timeout=5.0)
        print(
            f"[+] Keşfedildi: iPad={info['ipv6']} | "
            f"_remoted={info['remoted_port']} | _companion-link={info['companion_port']}"
        )
        results: dict[str, Any] = {"discovery": info}

        if args.hold_ps > 0 and info["companion_port"]:
            results["rapport_pair_setup"] = probe_rapport_once(
                link,
                info["companion_port"],
                "PS_Start (Pair-Setup M1 — HOLD)",
                0x03,
                [(0x00, b"\x00"), (0x06, b"\x01")],
                hold_seconds=args.hold_ps,
            )
            return 0

        if info["remoted_port"] and not args.rapport_only:
            results["remoted_rsd"] = probe_remoted_rsd(link, info["remoted_port"])

        if info["companion_port"] and not args.rsd_only:
            # Test A: Pair-Setup M1 (0x03) — Method=0 (PairSetup), State=1 (M1)
            results["rapport_pair_setup"] = probe_rapport_once(
                link,
                info["companion_port"],
                "PS_Start (Pair-Setup M1)",
                0x03,
                [(0x00, b"\x00"), (0x06, b"\x01")],
            )
            # Test B: Pair-Verify M1 (0x05) — State=1 (M1), PublicKey=32 random bytes
            results["rapport_pair_verify"] = probe_rapport_once(
                link,
                info["companion_port"],
                "PV_Start (Pair-Verify M1)",
                0x05,
                [(0x06, b"\x01"), (0x03, os.urandom(32))],
            )

        if args.dump:
            args.dump.parent.mkdir(parents=True, exist_ok=True)
            args.dump.write_text(json.dumps(results, indent=2, ensure_ascii=False), encoding="utf-8")
            print(f"\n[+] Sonuç kaydedildi: {args.dump}")
    finally:
        link.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
