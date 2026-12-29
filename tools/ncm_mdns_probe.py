#!/usr/bin/env python3
"""
shit-sidecar — Phase 1 User-Mode CDC-NCM (NTB-16) + IPv6 Link-Local + mDNS Probe

Talks directly to Apple's Config 5 private CDC-NCM interfaces over Windows WinUSB
(zero kernel drivers, zero external Python packages):
  - Pair 2 (default, Sidecar / RDLink / RemoteXPC): MI_04 (NCM Control) + MI_05 (NCM Data)
  - Pair 1 (Tethering / Hotspot):                   MI_02 (NCM Control + Int-IN 0x86) + MI_03 (NCM Data)

What it does:
  1. Opens Control & Data WinUSB handles (auto-discovers Zadig/Registry GUIDs).
  2. Queries GET_NTB_PARAMETERS (0x80), sends SET_NTB_INPUT_SIZE (0x86) & SET_ETHERNET_PACKET_FILTER (0x43).
  3. Activates Data interface Alternate Setting 1 (Bulk-IN 0x88 / Bulk-OUT 0x06 on Pair 2).
  4. If Control has an Interrupt-IN endpoint (Pair 1), drains it continuously in a background thread.
  5. Sends IPv6 All-Nodes Ping (ff02::1), Router Solicitation, and mDNS PTR queries for:
       - _services._dns-sd._udp.local
       - _rdlink._tcp.local
       - _companion-link._tcp.local
  6. Replies to ICMPv6 Neighbor Solicitations automatically and decodes all incoming
     IPv6 / ICMPv6 / mDNS (PTR, SRV, TXT, AAAA) packets live!

Usage:
  python tools/ncm_mdns_probe.py              # Pair 2 (MI_04 + MI_05) for 15 seconds
  python tools/ncm_mdns_probe.py --pair 1     # Pair 1 (MI_02 + MI_03)
  python tools/ncm_mdns_probe.py --seconds 30 --dump captures/ncm_dump.jsonl
"""

from __future__ import annotations

import argparse
import ctypes
from ctypes import wintypes
import ipaddress
import json
import re
import socket
import struct
import sys
import threading
import time
from pathlib import Path
from typing import Any
import winreg

DIGCF_PRESENT = 0x00000002
DIGCF_DEVICEINTERFACE = 0x00000010
GENERIC_READ = 0x80000000
GENERIC_WRITE = 0x40000000
FILE_SHARE_READ = 0x00000001
FILE_SHARE_WRITE = 0x00000002
OPEN_EXISTING = 3
FILE_FLAG_OVERLAPPED = 0x40000000
INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value

# WinUSB pipe policy constants
PIPE_TRANSFER_TIMEOUT = 0x03

# CDC-NCM class requests
CDC_GET_NTB_PARAMETERS = 0x80
CDC_SET_ETHERNET_PACKET_FILTER = 0x43
CDC_SET_NTB_INPUT_SIZE = 0x86
CDC_GET_NTB_FORMAT = 0x83
CDC_SET_NTB_FORMAT = 0x84

NTH16_SIG = b"NCMH"
NDP16_SIG_NO_CRC = b"NCM0"
NDP16_SIG_CRC = b"NCM1"

HOST_MAC = bytes([0x02, 0x53, 0x49, 0x44, 0x45, 0x01])
HOST_IPV6 = ipaddress.IPv6Address("fe80::53:49ff:fe44:4501").packed
MCAST_ALL_NODES_IPV6 = ipaddress.IPv6Address("ff02::1").packed
MCAST_ALL_ROUTERS_IPV6 = ipaddress.IPv6Address("ff02::2").packed
MCAST_MDNS_IPV6 = ipaddress.IPv6Address("ff02::fb").packed


class GUID(ctypes.Structure):
    _fields_ = [
        ("Data1", wintypes.DWORD),
        ("Data2", wintypes.WORD),
        ("Data3", wintypes.WORD),
        ("Data4", ctypes.c_ubyte * 8),
    ]


class SP_DEVICE_INTERFACE_DATA(ctypes.Structure):
    _fields_ = [
        ("cbSize", wintypes.DWORD),
        ("InterfaceClassGuid", GUID),
        ("Flags", wintypes.DWORD),
        ("Reserved", ctypes.c_size_t),
    ]


class WINUSB_SETUP_PACKET(ctypes.Structure):
    _pack_ = 1
    _fields_ = [
        ("RequestType", ctypes.c_uint8),
        ("Request", ctypes.c_uint8),
        ("Value", ctypes.c_uint16),
        ("Index", ctypes.c_uint16),
        ("Length", ctypes.c_uint16),
    ]


class USB_INTERFACE_DESCRIPTOR(ctypes.Structure):
    _pack_ = 1
    _fields_ = [
        ("bLength", ctypes.c_uint8),
        ("bDescriptorType", ctypes.c_uint8),
        ("bInterfaceNumber", ctypes.c_uint8),
        ("bAlternateSetting", ctypes.c_uint8),
        ("bNumEndpoints", ctypes.c_uint8),
        ("bInterfaceClass", ctypes.c_uint8),
        ("bInterfaceSubClass", ctypes.c_uint8),
        ("bInterfaceProtocol", ctypes.c_uint8),
        ("iInterface", ctypes.c_uint8),
    ]


class WINUSB_PIPE_INFORMATION(ctypes.Structure):
    _fields_ = [
        ("PipeType", ctypes.c_int),
        ("PipeId", ctypes.c_uint8),
        ("MaximumPacketSize", ctypes.c_uint16),
        ("Interval", ctypes.c_uint8),
    ]


def _setup_apis() -> tuple[Any, Any, Any]:
    setupapi = ctypes.WinDLL("setupapi", use_last_error=True)
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    winusb = ctypes.WinDLL("winusb", use_last_error=True)

    setupapi.SetupDiGetClassDevsW.argtypes = [
        ctypes.POINTER(GUID), wintypes.LPCWSTR, wintypes.HWND, wintypes.DWORD,
    ]
    setupapi.SetupDiGetClassDevsW.restype = ctypes.c_void_p

    setupapi.SetupDiEnumDeviceInterfaces.argtypes = [
        ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(GUID),
        wintypes.DWORD, ctypes.POINTER(SP_DEVICE_INTERFACE_DATA),
    ]
    setupapi.SetupDiEnumDeviceInterfaces.restype = wintypes.BOOL

    setupapi.SetupDiGetDeviceInterfaceDetailW.argtypes = [
        ctypes.c_void_p, ctypes.POINTER(SP_DEVICE_INTERFACE_DATA),
        ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD), ctypes.c_void_p,
    ]
    setupapi.SetupDiGetDeviceInterfaceDetailW.restype = wintypes.BOOL

    setupapi.SetupDiDestroyDeviceInfoList.argtypes = [ctypes.c_void_p]
    setupapi.SetupDiDestroyDeviceInfoList.restype = wintypes.BOOL

    kernel32.CreateFileW.argtypes = [
        wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
        wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE,
    ]
    kernel32.CreateFileW.restype = ctypes.c_void_p

    kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
    kernel32.CloseHandle.restype = wintypes.BOOL

    winusb.WinUsb_Initialize.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)]
    winusb.WinUsb_Initialize.restype = wintypes.BOOL

    winusb.WinUsb_Free.argtypes = [ctypes.c_void_p]
    winusb.WinUsb_Free.restype = wintypes.BOOL

    winusb.WinUsb_ControlTransfer.argtypes = [
        ctypes.c_void_p, WINUSB_SETUP_PACKET, ctypes.c_void_p,
        wintypes.ULONG, ctypes.POINTER(wintypes.ULONG), ctypes.c_void_p,
    ]
    winusb.WinUsb_ControlTransfer.restype = wintypes.BOOL

    winusb.WinUsb_SetCurrentAlternateSetting.argtypes = [ctypes.c_void_p, ctypes.c_uint8]
    winusb.WinUsb_SetCurrentAlternateSetting.restype = wintypes.BOOL

    winusb.WinUsb_QueryInterfaceSettings.argtypes = [
        ctypes.c_void_p, ctypes.c_uint8, ctypes.POINTER(USB_INTERFACE_DESCRIPTOR),
    ]
    winusb.WinUsb_QueryInterfaceSettings.restype = wintypes.BOOL

    winusb.WinUsb_QueryPipe.argtypes = [
        ctypes.c_void_p, ctypes.c_uint8, ctypes.c_uint8, ctypes.POINTER(WINUSB_PIPE_INFORMATION),
    ]
    winusb.WinUsb_QueryPipe.restype = wintypes.BOOL

    winusb.WinUsb_SetPipePolicy.argtypes = [
        ctypes.c_void_p, ctypes.c_uint8, wintypes.ULONG, wintypes.ULONG, ctypes.c_void_p,
    ]
    winusb.WinUsb_SetPipePolicy.restype = wintypes.BOOL

    winusb.WinUsb_ReadPipe.argtypes = [
        ctypes.c_void_p, ctypes.c_uint8, ctypes.c_void_p,
        wintypes.ULONG, ctypes.POINTER(wintypes.ULONG), ctypes.c_void_p,
    ]
    winusb.WinUsb_ReadPipe.restype = wintypes.BOOL

    winusb.WinUsb_WritePipe.argtypes = [
        ctypes.c_void_p, ctypes.c_uint8, ctypes.c_void_p,
        wintypes.ULONG, ctypes.POINTER(wintypes.ULONG), ctypes.c_void_p,
    ]
    winusb.WinUsb_WritePipe.restype = wintypes.BOOL

    winusb.WinUsb_ResetPipe.argtypes = [ctypes.c_void_p, ctypes.c_uint8]
    winusb.WinUsb_ResetPipe.restype = wintypes.BOOL

    return setupapi, kernel32, winusb


def _parse_guid_str(text: str) -> GUID | None:
    m = re.match(
        r"^\{?([0-9a-fA-F]{8})-([0-9a-fA-F]{4})-([0-9a-fA-F]{4})-([0-9a-fA-F]{4})-([0-9a-fA-F]{12})\}?$",
        text.strip(),
    )
    if not m:
        return None
    d1, d2, d3 = int(m.group(1), 16), int(m.group(2), 16), int(m.group(3), 16)
    tail = bytes.fromhex(m.group(4) + m.group(5))
    return GUID(d1, d2, d3, (ctypes.c_ubyte * 8)(*tail))


def find_winusb_path_for_mi(setupapi: Any, mi_tag: str) -> str | None:
    """Locate present WinUSB device path matching VID_05AC and MI_XX (e.g. 'mi_04')."""
    mi_lower = mi_tag.lower()
    guids: list[GUID] = []
    seen: set[str] = set()

    usb_root = r"SYSTEM\CurrentControlSet\Enum\USB"
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, usb_root) as root:
            i = 0
            while True:
                try:
                    dev_id = winreg.EnumKey(root, i)
                except OSError:
                    break
                i += 1
                if "vid_05ac" not in dev_id.lower() or mi_lower not in dev_id.lower():
                    continue
                with winreg.OpenKey(root, dev_id) as dk:
                    j = 0
                    while True:
                        try:
                            inst = winreg.EnumKey(dk, j)
                        except OSError:
                            break
                        j += 1
                        dp_path = f"{usb_root}\\{dev_id}\\{inst}\\Device Parameters"
                        try:
                            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, dp_path) as dp:
                                for vn in ("DeviceInterfaceGUIDs", "DeviceInterfaceGUID"):
                                    try:
                                        val, _ = winreg.QueryValueEx(dp, vn)
                                    except OSError:
                                        continue
                                    for s in (val if isinstance(val, list) else [val]):
                                        if isinstance(s, str) and s.strip().lower() not in seen:
                                            g = _parse_guid_str(s)
                                            if g:
                                                seen.add(s.strip().lower())
                                                guids.append(g)
                        except OSError:
                            pass
    except OSError:
        pass

    # Fallback: GUID_DEVINTERFACE_WINUSB
    guids.append(
        GUID(0xDEE824EF, 0x729B, 0x4A0E, (ctypes.c_ubyte * 8)(0x9C, 0x14, 0xB7, 0x11, 0x7D, 0x33, 0xA8, 0x17))
    )

    for g in guids:
        hdev = setupapi.SetupDiGetClassDevsW(
            ctypes.byref(g), None, None, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE
        )
        if hdev == INVALID_HANDLE_VALUE:
            continue
        try:
            idx = 0
            while True:
                iface = SP_DEVICE_INTERFACE_DATA()
                iface.cbSize = ctypes.sizeof(SP_DEVICE_INTERFACE_DATA)
                if not setupapi.SetupDiEnumDeviceInterfaces(
                    hdev, None, ctypes.byref(g), idx, ctypes.byref(iface)
                ):
                    break
                idx += 1
                req = wintypes.DWORD(0)
                setupapi.SetupDiGetDeviceInterfaceDetailW(
                    hdev, ctypes.byref(iface), None, 0, ctypes.byref(req), None
                )
                if req.value == 0:
                    continue
                buf = ctypes.create_string_buffer(req.value)
                cb_size = 8 if ctypes.sizeof(ctypes.c_void_p) == 8 else 6
                struct.pack_into("<I", buf, 0, cb_size)
                if setupapi.SetupDiGetDeviceInterfaceDetailW(
                    hdev, ctypes.byref(iface), buf, req.value, None, None
                ):
                    path = buf.raw[4 : req.value].decode("utf-16-le", errors="ignore").rstrip("\x00")
                    if "vid_05ac" in path.lower() and mi_lower in path.lower():
                        return path
        finally:
            setupapi.SetupDiDestroyDeviceInfoList(hdev)
    return None


def open_winusb(kernel32: Any, winusb: Any, path: str) -> tuple[int, int]:
    dh = kernel32.CreateFileW(
        path,
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        None,
        OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED,
        None,
    )
    if dh == INVALID_HANDLE_VALUE:
        raise OSError(f"CreateFileW failed for {path} (err={ctypes.get_last_error()})")
    wh = ctypes.c_void_p(0)
    if not winusb.WinUsb_Initialize(dh, ctypes.byref(wh)):
        err = ctypes.get_last_error()
        kernel32.CloseHandle(dh)
        raise OSError(f"WinUsb_Initialize failed for {path} (err={err})")
    return dh, wh.value


def ctrl_xfer(
    winusb: Any,
    wh: int,
    req_type: int,
    req: int,
    val: int,
    idx: int,
    data: bytes = b"",
    read_len: int = 0,
) -> bytes:
    is_in = bool(req_type & 0x80)
    length = read_len if is_in else len(data)
    pkt = WINUSB_SETUP_PACKET(req_type, req, val, idx, length)
    buf = ctypes.create_string_buffer(max(length, 1))
    if not is_in and data:
        ctypes.memmove(buf, data, len(data))
    xfer = wintypes.ULONG(0)
    ok = winusb.WinUsb_ControlTransfer(wh, pkt, buf if length else None, length, ctypes.byref(xfer), None)
    if not ok:
        raise OSError(f"ControlTransfer req=0x{req:02X} failed (err={ctypes.get_last_error()})")
    return buf.raw[: xfer.value] if is_in else b""


# ---------------- NTB-16 Framing ----------------

def pack_ntb16(
    eth_frame: bytes,
    seq: int,
    ndp_align: int = 4,
    out_div: int = 4,
    out_rem: int = 0,
) -> bytes:
    """Wrap a single Ethernet frame in a CDC-NCM NTB-16 block."""
    ndp_align = max(4, ndp_align)
    out_div = max(1, out_div)

    # NTH16 is 12 bytes
    ndp_offset = ((12 + ndp_align - 1) // ndp_align) * ndp_align
    # NDP16 with 1 datagram entry + 1 null terminator = 8 + 4 + 4 = 16 bytes
    ndp_len = 16
    after_ndp = ndp_offset + ndp_len

    # Align payload offset so (offset % out_div) == out_rem
    rem = after_ndp % out_div
    pad = (out_rem - rem) % out_div
    dg_offset = after_ndp + pad
    total_len = dg_offset + len(eth_frame)

    nth16 = struct.pack("<4sHHHH", NTH16_SIG, 12, seq & 0xFFFF, total_len, ndp_offset)
    ndp16 = struct.pack(
        "<4sHHHHHH",
        NDP16_SIG_NO_CRC,
        ndp_len,
        0,  # wNextNdpIndex
        dg_offset,
        len(eth_frame),
        0,  # terminator index
        0,  # terminator length
    )
    out = bytearray(total_len)
    out[0:12] = nth16
    out[ndp_offset : ndp_offset + ndp_len] = ndp16
    out[dg_offset : dg_offset + len(eth_frame)] = eth_frame
    return bytes(out)


def unpack_ntb16(raw: bytes) -> list[bytes]:
    """Extract all Ethernet frames from an incoming CDC-NCM NTB-16 block."""
    if len(raw) < 12 or raw[:4] != NTH16_SIG:
        return []
    _, hdr_len, _seq, block_len, ndp_idx = struct.unpack_from("<4sHHHH", raw, 0)
    limit = min(len(raw), block_len) if block_len else len(raw)
    frames: list[bytes] = []
    visited: set[int] = set()

    while ndp_idx and ndp_idx + 8 <= limit and ndp_idx not in visited:
        visited.add(ndp_idx)
        sig, ndp_len, next_ndp = struct.unpack_from("<4sHH", raw, ndp_idx)
        if sig not in (NDP16_SIG_NO_CRC, NDP16_SIG_CRC) or ndp_len < 12:
            break
        pos = ndp_idx + 8
        end = min(limit, ndp_idx + ndp_len)
        while pos + 4 <= end:
            dg_idx, dg_len = struct.unpack_from("<HH", raw, pos)
            pos += 4
            if dg_idx == 0 and dg_len == 0:
                break
            if dg_idx + dg_len <= limit and dg_len >= 14:
                frames.append(raw[dg_idx : dg_idx + dg_len])
        ndp_idx = next_ndp
    return frames


# ---------------- IPv6 / ICMPv6 / UDP / mDNS Helpers ----------------

def _inet_checksum(data: bytes) -> int:
    if len(data) % 2:
        data += b"\x00"
    total = sum(struct.unpack(f"!{len(data)//2}H", data))
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return (~total) & 0xFFFF


def ipv6_multicast_mac(ipv6_bytes: bytes) -> bytes:
    return b"\x33\x33" + ipv6_bytes[12:16]


def build_ipv6_packet(src_ip: bytes, dst_ip: bytes, next_hdr: int, payload: bytes, hop_limit: int = 255) -> bytes:
    hdr = struct.pack("!IHBB16s16s", 0x60000000, len(payload), next_hdr, hop_limit, src_ip, dst_ip)
    return hdr + payload


def build_icmpv6(src_ip: bytes, dst_ip: bytes, icmp_type: int, code: int, body: bytes) -> bytes:
    icmp_no_csum = struct.pack("!BBH", icmp_type, code, 0) + body
    pseudo = src_ip + dst_ip + struct.pack("!II", len(icmp_no_csum), 58)
    csum = _inet_checksum(pseudo + icmp_no_csum)
    return struct.pack("!BBH", icmp_type, code, csum) + body


def build_udp_ipv6(src_ip: bytes, dst_ip: bytes, sport: int, dport: int, payload: bytes) -> bytes:
    udp_len = 8 + len(payload)
    udp_no_csum = struct.pack("!HHHH", sport, dport, udp_len, 0) + payload
    pseudo = src_ip + dst_ip + struct.pack("!II", udp_len, 17)
    csum = _inet_checksum(pseudo + udp_no_csum) or 0xFFFF
    return struct.pack("!HHHH", sport, dport, udp_len, csum) + payload


def wrap_eth_ipv6(dst_mac: bytes, src_mac: bytes, ipv6_pkt: bytes) -> bytes:
    return dst_mac + src_mac + b"\x86\xDD" + ipv6_pkt


def build_router_solicitation() -> bytes:
    # ICMPv6 Type 133 + Source Link-Layer Address option (type=1, len=1, 6-byte MAC)
    body = b"\x00\x00\x00\x00" + bytes([1, 1]) + HOST_MAC
    icmp = build_icmpv6(HOST_IPV6, MCAST_ALL_ROUTERS_IPV6, 133, 0, body)
    return wrap_eth_ipv6(
        ipv6_multicast_mac(MCAST_ALL_ROUTERS_IPV6),
        HOST_MAC,
        build_ipv6_packet(HOST_IPV6, MCAST_ALL_ROUTERS_IPV6, 58, icmp),
    )


def build_echo_request(dst_ip: bytes = MCAST_ALL_NODES_IPV6, dst_mac: bytes | None = None, seq: int = 1) -> bytes:
    body = struct.pack("!HH", 0x51DE, seq) + b"shit-sidecar"
    icmp = build_icmpv6(HOST_IPV6, dst_ip, 128, 0, body)
    mac = dst_mac or ipv6_multicast_mac(dst_ip)
    return wrap_eth_ipv6(mac, HOST_MAC, build_ipv6_packet(HOST_IPV6, dst_ip, 58, icmp))


def build_neighbor_advertisement(dst_ip: bytes, dst_mac: bytes, target_ip: bytes) -> bytes:
    # Solicited + Override flags = 0x60000000 + Target Link-Layer Address option (type=2, len=1)
    body = struct.pack("!I16s", 0x60000000, target_ip) + bytes([2, 1]) + HOST_MAC
    icmp = build_icmpv6(HOST_IPV6, dst_ip, 136, 0, body)
    return wrap_eth_ipv6(dst_mac, HOST_MAC, build_ipv6_packet(HOST_IPV6, dst_ip, 58, icmp))


def _encode_dns_name(name: str) -> bytes:
    out = bytearray()
    for label in name.strip(".").split("."):
        b = label.encode("utf-8")
        out.append(len(b))
        out.extend(b)
    out.append(0)
    return bytes(out)


def build_mdns_ptr_query(names: list[str], unicast_response: bool = True) -> bytes:
    # DNS header: id=0, flags=0, qdcount=len(names)
    dns = bytearray(struct.pack("!HHHHHH", 0, 0, len(names), 0, 0, 0))
    qclass = 0x8001 if unicast_response else 0x0001  # QU bit requests unicast reply too
    for n in names:
        dns.extend(_encode_dns_name(n))
        dns.extend(struct.pack("!HH", 12, qclass))  # TYPE=PTR (12)
    udp = build_udp_ipv6(HOST_IPV6, MCAST_MDNS_IPV6, 5353, 5353, bytes(dns))
    return wrap_eth_ipv6(
        ipv6_multicast_mac(MCAST_MDNS_IPV6),
        HOST_MAC,
        build_ipv6_packet(HOST_IPV6, MCAST_MDNS_IPV6, 17, udp),
    )


def _read_dns_name(msg: bytes, offset: int) -> tuple[str, int]:
    labels: list[str] = []
    jumped = False
    orig_next = offset
    seen: set[int] = set()
    while offset < len(msg):
        if offset in seen:
            break
        seen.add(offset)
        ln = msg[offset]
        if ln == 0:
            offset += 1
            if not jumped:
                orig_next = offset
            break
        if (ln & 0xC0) == 0xC0 and offset + 1 < len(msg):
            ptr = ((ln & 0x3F) << 8) | msg[offset + 1]
            if not jumped:
                orig_next = offset + 2
                jumped = True
            offset = ptr
            continue
        offset += 1
        labels.append(msg[offset : offset + ln].decode("utf-8", errors="replace"))
        offset += ln
        if not jumped:
            orig_next = offset
    return ".".join(labels), orig_next


def parse_dns_packet(msg: bytes) -> dict[str, Any]:
    if len(msg) < 12:
        return {}
    txid, flags, qd, an, ns, ar = struct.unpack_from("!HHHHHH", msg, 0)
    off = 12
    questions: list[str] = []
    for _ in range(qd):
        name, off = _read_dns_name(msg, off)
        if off + 4 > len(msg):
            break
        qtype, qcls = struct.unpack_from("!HH", msg, off)
        off += 4
        questions.append(f"{name} (type={qtype})")

    records: list[dict[str, Any]] = []
    for _ in range(an + ns + ar):
        if off >= len(msg):
            break
        name, off = _read_dns_name(msg, off)
        if off + 10 > len(msg):
            break
        rtype, rcls, ttl, rdlen = struct.unpack_from("!HHIH", msg, off)
        off += 10
        rdata_start = off
        rdata = msg[off : off + rdlen]
        off += rdlen

        rec: dict[str, Any] = {"name": name, "type": rtype, "ttl": ttl}
        if rtype == 12:  # PTR
            target, _ = _read_dns_name(msg, rdata_start)
            rec["kind"] = "PTR"
            rec["target"] = target
        elif rtype == 33 and len(rdata) >= 6:  # SRV
            prio, weight, port = struct.unpack_from("!HHH", rdata, 0)
            target, _ = _read_dns_name(msg, rdata_start + 6)
            rec["kind"] = "SRV"
            rec["port"] = port
            rec["target"] = target
        elif rtype == 16:  # TXT
            txts: list[str] = []
            p = 0
            while p < len(rdata):
                tl = rdata[p]
                p += 1
                txts.append(rdata[p : p + tl].decode("utf-8", errors="replace"))
                p += tl
            rec["kind"] = "TXT"
            rec["txt"] = txts
        elif rtype == 28 and len(rdata) == 16:  # AAAA
            rec["kind"] = "AAAA"
            rec["ipv6"] = str(ipaddress.IPv6Address(rdata))
        elif rtype == 1 and len(rdata) == 4:  # A
            rec["kind"] = "A"
            rec["ipv4"] = socket.inet_ntoa(rdata)
        else:
            rec["kind"] = f"TYPE{rtype}"
            rec["hex"] = rdata.hex()
        records.append(rec)

    return {"is_response": bool(flags & 0x8000), "questions": questions, "records": records}


def main() -> int:
    parser = argparse.ArgumentParser(description="shit-sidecar Phase 1 CDC-NCM IPv6 + mDNS Probe")
    parser.add_argument("--pair", type=int, choices=[1, 2], default=2, help="NCM pair: 2=MI_04/05 (Sidecar), 1=MI_02/03")
    parser.add_argument("--seconds", type=float, default=12.0, help="Listen duration in seconds")
    parser.add_argument("--dump", type=Path, help="Optional JSONL dump of captured events")
    args = parser.parse_args()

    ctl_mi, data_mi, ctl_if_num = ("mi_04", "mi_05", 4) if args.pair == 2 else ("mi_02", "mi_03", 2)
    setupapi, kernel32, winusb = _setup_apis()

    ctl_path = find_winusb_path_for_mi(setupapi, ctl_mi)
    data_path = find_winusb_path_for_mi(setupapi, data_mi)
    print(f"[*] Target NCM Pair #{args.pair}: {ctl_mi.upper()} (Control) + {data_mi.upper()} (Data)")
    if not ctl_path:
        print(f"[!] {ctl_mi.upper()} için WinUSB arayüzü bulunamadı (Zadig ile {ctl_mi.upper()} -> WinUSB bağlanmalı).")
        return 1
    if not data_path:
        print(f"[!] {data_mi.upper()} için WinUSB arayüzü bulunamadı (Zadig ile {data_mi.upper()} -> WinUSB bağlanmalı).")
        return 1

    ctl_dh, ctl_wh = open_winusb(kernel32, winusb, ctl_path)
    data_dh, data_wh = open_winusb(kernel32, winusb, data_path)
    stop_evt = threading.Event()
    dump_records: list[dict[str, Any]] = []

    try:
        # 1. Query CDC-NCM NTB parameters (USB CDC-NCM 1.0 Table 6-3: 28 bytes)
        ntb_raw = ctrl_xfer(winusb, ctl_wh, 0xA1, CDC_GET_NTB_PARAMETERS, 0, ctl_if_num, read_len=28)
        (
            w_len, bm_formats, dw_in_max, w_in_div, w_in_rem, w_in_align,
            _res, dw_out_max, w_out_div, w_out_rem, w_out_align, w_out_max_dg,
        ) = struct.unpack_from("<HHIHHHHIHHHH", ntb_raw, 0)
        print(
            f"[+] GET_NTB_PARAMETERS: formats=0x{bm_formats:04X} "
            f"inMax={dw_in_max} outMax={dw_out_max} "
            f"outDiv={w_out_div} outRem={w_out_rem} outAlign={w_out_align}"
        )

        # Configure NTB input size & Ethernet packet filter
        in_size = min(dw_in_max, 16384)
        try:
            ctrl_xfer(winusb, ctl_wh, 0x21, CDC_SET_NTB_INPUT_SIZE, 0, ctl_if_num, data=struct.pack("<I", in_size))
            print(f"[+] SET_NTB_INPUT_SIZE -> {in_size}")
        except OSError as exc:
            print(f"[!] SET_NTB_INPUT_SIZE uyarı: {exc}")

        try:
            # 0x000F = PROMISCUOUS | ALL_MULTICAST | DIRECTED | BROADCAST
            ctrl_xfer(winusb, ctl_wh, 0x21, CDC_SET_ETHERNET_PACKET_FILTER, 0x000F, ctl_if_num)
            print("[+] SET_ETHERNET_PACKET_FILTER -> 0x000F")
        except OSError as exc:
            print(f"[!] SET_ETHERNET_PACKET_FILTER uyarı: {exc}")

        # Check for optional Interrupt-IN pipe on Control interface and drain it if present
        ctl_desc = USB_INTERFACE_DESCRIPTOR()
        if winusb.WinUsb_QueryInterfaceSettings(ctl_wh, 0, ctypes.byref(ctl_desc)):
            for i in range(ctl_desc.bNumEndpoints):
                pi = WINUSB_PIPE_INFORMATION()
                if winusb.WinUsb_QueryPipe(ctl_wh, 0, i, ctypes.byref(pi)) and (pi.PipeId & 0x80):
                    int_pipe = pi.PipeId
                    tmo = wintypes.ULONG(250)
                    winusb.WinUsb_SetPipePolicy(ctl_wh, int_pipe, PIPE_TRANSFER_TIMEOUT, 4, ctypes.byref(tmo))
                    print(f"[+] Control Interrupt-IN pipe 0x{int_pipe:02X} bulundu — arka planda tahliye ediliyor.")

                    def _drain_interrupt(pid: int = int_pipe) -> None:
                        ibuf = ctypes.create_string_buffer(64)
                        got = wintypes.ULONG(0)
                        while not stop_evt.is_set():
                            if winusb.WinUsb_ReadPipe(ctl_wh, pid, ibuf, 64, ctypes.byref(got), None):
                                if got.value > 0:
                                    print(f"    [INT-IN] {ibuf.raw[:got.value].hex()}")

                    threading.Thread(target=_drain_interrupt, daemon=True).start()

        # 2. Reset Data interface alt=0 -> alt=1 to activate Bulk IN/OUT
        winusb.WinUsb_SetCurrentAlternateSetting(data_wh, 0)
        if not winusb.WinUsb_SetCurrentAlternateSetting(data_wh, 1):
            raise OSError(f"SetCurrentAlternateSetting(1) failed (err={ctypes.get_last_error()})")

        data_desc = USB_INTERFACE_DESCRIPTOR()
        winusb.WinUsb_QueryInterfaceSettings(data_wh, 1, ctypes.byref(data_desc))
        bulk_in = bulk_out = 0
        for i in range(data_desc.bNumEndpoints):
            pi = WINUSB_PIPE_INFORMATION()
            if winusb.WinUsb_QueryPipe(data_wh, 1, i, ctypes.byref(pi)):
                if pi.PipeId & 0x80:
                    bulk_in = pi.PipeId
                else:
                    bulk_out = pi.PipeId
        print(f"[+] Data Alt=1 aktif: Bulk-IN=0x{bulk_in:02X}, Bulk-OUT=0x{bulk_out:02X}")

        tmo = wintypes.ULONG(250)
        winusb.WinUsb_SetPipePolicy(data_wh, bulk_in, PIPE_TRANSFER_TIMEOUT, 4, ctypes.byref(tmo))
        winusb.WinUsb_SetPipePolicy(data_wh, bulk_out, PIPE_TRANSFER_TIMEOUT, 4, ctypes.byref(tmo))

        tx_seq = 0

        def send_eth(frame: bytes) -> None:
            nonlocal tx_seq
            ntb = pack_ntb16(frame, tx_seq, ndp_align=w_out_align, out_div=w_out_div, out_rem=w_out_rem)
            tx_seq += 1
            sent = wintypes.ULONG(0)
            buf = ctypes.create_string_buffer(ntb, len(ntb))
            if not winusb.WinUsb_WritePipe(data_wh, bulk_out, buf, len(ntb), ctypes.byref(sent), None):
                err = ctypes.get_last_error()
                print(f"[!] WritePipe hatası (err={err})")

        # 3. Kick off IPv6 discovery + mDNS queries
        mdns_targets = [
            "_services._dns-sd._udp.local",
            "_rdlink._tcp.local",
            "_companion-link._tcp.local",
            "_remotepairing._tcp.local",
        ]
        print(f"[*] Host IPv6: {ipaddress.IPv6Address(HOST_IPV6)} | MAC: {HOST_MAC.hex(':')}")
        send_eth(build_router_solicitation())
        send_eth(build_echo_request(seq=1))
        send_eth(build_mdns_ptr_query(mdns_targets, unicast_response=True))
        send_eth(build_mdns_ptr_query(mdns_targets, unicast_response=False))
        print(f"[*] {args.seconds:.0f} saniye boyunca iPad trafiği dinleniyor...\n")

        rx_buf = ctypes.create_string_buffer(max(in_size, 16384))
        got = wintypes.ULONG(0)
        t_end = time.monotonic() + args.seconds
        last_query = time.monotonic()
        frame_count = 0

        while time.monotonic() < t_end:
            if time.monotonic() - last_query >= 3.0:
                send_eth(build_echo_request(seq=tx_seq))
                send_eth(build_mdns_ptr_query(mdns_targets, unicast_response=False))
                last_query = time.monotonic()

            ok = winusb.WinUsb_ReadPipe(data_wh, bulk_in, rx_buf, len(rx_buf), ctypes.byref(got), None)
            if not ok:
                err = ctypes.get_last_error()
                if err in (121, 995):  # ERROR_SEM_TIMEOUT / aborted
                    continue
                print(f"[!] ReadPipe hatası (err={err})")
                winusb.WinUsb_ResetPipe(data_wh, bulk_in)
                time.sleep(0.1)
                continue

            if got.value == 0:
                continue

            for eth in unpack_ntb16(rx_buf.raw[: got.value]):
                frame_count += 1
                dst_mac, src_mac, eth_type = eth[0:6], eth[6:12], struct.unpack_from("!H", eth, 12)[0]
                if eth_type != 0x86DD or len(eth) < 54:
                    print(f"[ETH #{frame_count}] type=0x{eth_type:04X} src={src_mac.hex(':')} len={len(eth)}")
                    continue

                ip6 = eth[14:]
                pay_len, next_hdr = struct.unpack_from("!HB", ip6, 4)
                src_ip = ip6[8:24]
                dst_ip = ip6[24:40]
                src_ip_s = str(ipaddress.IPv6Address(src_ip))
                dst_ip_s = str(ipaddress.IPv6Address(dst_ip))
                payload = ip6[40 : 40 + pay_len]

                if next_hdr == 58 and len(payload) >= 4:  # ICMPv6
                    itype, icode = payload[0], payload[1]
                    print(f"[ICMPv6] type={itype} code={icode} {src_ip_s} -> {dst_ip_s} (srcMAC={src_mac.hex(':')})")
                    if itype == 135 and len(payload) >= 24:  # Neighbor Solicitation
                        target = payload[8:24]
                        if target == HOST_IPV6:
                            send_eth(build_neighbor_advertisement(src_ip, src_mac, HOST_IPV6))
                            print("    -> Neighbor Advertisement yanıtı gönderildi.")
                    elif itype == 129:  # Echo Reply!
                        print(f"    [+] iPad IPv6 PING YANITI ALINDI! iPad IPv6 = {src_ip_s}")
                    dump_records.append({"kind": "icmpv6", "type": itype, "src": src_ip_s, "dst": dst_ip_s, "mac": src_mac.hex(":")})

                elif next_hdr == 17 and len(payload) >= 8:  # UDP
                    sport, dport, ulen, _ = struct.unpack_from("!HHHH", payload, 0)
                    upay = payload[8 : ulen]
                    if sport == 5353 or dport == 5353:
                        parsed = parse_dns_packet(upay)
                        tag = "RESP" if parsed.get("is_response") else "QUERY"
                        print(f"[mDNS {tag}] {src_ip_s}:{sport} -> {dst_ip_s}:{dport}")
                        for rec in parsed.get("records", []):
                            print(f"    {rec}")
                        dump_records.append({"kind": "mdns", "src": src_ip_s, "parsed": parsed})
                    else:
                        print(f"[UDP] {src_ip_s}:{sport} -> {dst_ip_s}:{dport} len={len(upay)}")
                        dump_records.append({"kind": "udp", "src": src_ip_s, "sport": sport, "dport": dport, "len": len(upay)})
                else:
                    print(f"[IPv6 next={next_hdr}] {src_ip_s} -> {dst_ip_s} len={len(payload)}")

        print(f"\n[*] Tamamlandı. Toplam alınan Ethernet çerçevesi: {frame_count}")
        if args.dump:
            args.dump.parent.mkdir(parents=True, exist_ok=True)
            args.dump.write_text(
                "\n".join(json.dumps(r, ensure_ascii=False) for r in dump_records) + "\n",
                encoding="utf-8",
            )
            print(f"[+] Kayıt yazıldı: {args.dump}")
    finally:
        stop_evt.set()
        winusb.WinUsb_Free(data_wh)
        winusb.WinUsb_Free(ctl_wh)
        kernel32.CloseHandle(data_dh)
        kernel32.CloseHandle(ctl_dh)

    return 0


if __name__ == "__main__":
    sys.exit(main())
