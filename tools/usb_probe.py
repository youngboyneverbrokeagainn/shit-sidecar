#!/usr/bin/env python3
"""
shit-sidecar — Phase 1 Windows USB Discovery & Descriptor Probe

Zero external dependencies (Python 3.10+ standard library + Windows APIs via ctypes).
Inspects connected Apple USB devices (VID 0x05AC) without replacing any Windows drivers:
  - Enumerates PnP devices matching VID_05AC (composite parent + child interfaces MI_00..MI_05)
  - Walks Windows USB Host Controllers & Hubs via IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX
    and IOCTL_USB_GET_DESCRIPTOR_FROM_NODE_CONNECTION to read:
      * Actual link speed (Low / Full / High 480Mbps / SuperSpeed 5-10Gbps)
      * Raw USB Device Descriptor (VID, PID, bcdUSB, bNumConfigurations)
      * ALL Configuration Descriptors (Config 1..N), Interfaces (Class/SubClass/Proto), Endpoints
      * Identifies Apple usbmuxd (FF/FE/02) and CDC NCM (02/0D) interfaces automatically.

Usage:
  python tools/usb_probe.py
  python tools/usb_probe.py --all          # Show all USB devices, not just Apple
  python tools/usb_probe.py --json out.json
  python tools/usb_probe.py --watch        # Poll every 1s for plug/unplug changes
"""

from __future__ import annotations

import argparse
import ctypes
from ctypes import wintypes
import json
import struct
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

APPLE_VID = 0x05AC

# Known Apple iPad / iOS USB Product IDs (non-exhaustive)
KNOWN_APPLE_PIDS: dict[int, str] = {
    0x12A8: "iPhone / iPad (Standard Composite)",
    0x12AB: "iPad (Standard Composite)",
    0x12A2: "iPad 2",
    0x12A9: "iPad 3",
    0x12AA: "iPad Mini",
    0x12AC: "iPad (USB-C / Pro)",
    0x12AE: "iPad Pro (USB-C / A12X-A12Z-M-series)",
}

USB_SPEED_NAMES: dict[int, str] = {
    0: "Low-Speed (1.5 Mbps)",
    1: "Full-Speed (12 Mbps)",
    2: "High-Speed (USB 2.0 — 480 Mbps)",
    3: "SuperSpeed (USB 3.x — 5/10 Gbps)",
}

USB_CLASS_NAMES: dict[tuple[int, int, int], str] = {
    (0x06, 0x01, 0x01): "Still Image / PTP",
    (0x02, 0x0D, 0x00): "CDC NCM (Network Control Model — Sidecar/Tethering)",
    (0x0A, 0x00, 0x01): "CDC Data (NCM Data)",
    (0x0A, 0x00, 0x00): "CDC Data",
    (0x01, 0x01, 0x00): "Audio Control",
    (0x01, 0x02, 0x00): "Audio Streaming",
    (0x03, 0x00, 0x00): "HID",
    (0xFF, 0xFE, 0x02): "Apple usbmuxd",
    (0xFF, 0xFD, 0x01): "Apple Remote/Diagnostic (RDLink/NCM Aux)",
    (0xFF, 0xF0, 0x00): "Apple Vendor Specific",
}

ENDPOINT_TRANSFER_TYPES = {
    0: "Control",
    1: "Isochronous",
    2: "Bulk",
    3: "Interrupt",
}

# Windows SetupAPI / USB IOCTL constants
DIGCF_PRESENT = 0x00000002
DIGCF_DEVICEINTERFACE = 0x00000010

GENERIC_WRITE = 0x40000000
GENERIC_READ = 0x80000000
FILE_SHARE_READ = 0x00000001
FILE_SHARE_WRITE = 0x00000002
OPEN_EXISTING = 3
INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value

# CTL_CODE(FILE_DEVICE_USB=0x22, Function, METHOD_BUFFERED=0, FILE_ANY_ACCESS=0)
def _ctl_code(device_type: int, function: int, method: int = 0, access: int = 0) -> int:
    return (device_type << 16) | (access << 14) | (function << 2) | method

FILE_DEVICE_USB = 0x00000022
IOCTL_USB_GET_ROOT_HUB_NAME = _ctl_code(FILE_DEVICE_USB, 258)
IOCTL_USB_GET_NODE_INFORMATION = _ctl_code(FILE_DEVICE_USB, 258)
IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX = _ctl_code(FILE_DEVICE_USB, 274)
IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX_V2 = _ctl_code(FILE_DEVICE_USB, 279)
IOCTL_USB_GET_DESCRIPTOR_FROM_NODE_CONNECTION = _ctl_code(FILE_DEVICE_USB, 260)
IOCTL_USB_GET_NODE_CONNECTION_NAME = _ctl_code(FILE_DEVICE_USB, 261)

USB_CONFIGURATION_DESCRIPTOR_TYPE = 0x02
USB_STRING_DESCRIPTOR_TYPE = 0x03


class GUID(ctypes.Structure):
    _fields_ = [
        ("Data1", wintypes.DWORD),
        ("Data2", wintypes.WORD),
        ("Data3", wintypes.WORD),
        ("Data4", ctypes.c_ubyte * 8),
    ]


# GUID_DEVINTERFACE_USB_HUB: {F18A0E88-C30C-11D0-8815-00A0C906BED8}
GUID_DEVINTERFACE_USB_HUB = GUID(
    0xF18A0E88,
    0xC30C,
    0x11D0,
    (ctypes.c_ubyte * 8)(0x88, 0x15, 0x00, 0xA0, 0xC9, 0x06, 0xBE, 0xD8),
)


class SP_DEVICE_INTERFACE_DATA(ctypes.Structure):
    _fields_ = [
        ("cbSize", wintypes.DWORD),
        ("InterfaceClassGuid", GUID),
        ("Flags", wintypes.DWORD),
        ("Reserved", ctypes.c_size_t),
    ]


class USB_DEVICE_DESCRIPTOR(ctypes.Structure):
    _pack_ = 1
    _fields_ = [
        ("bLength", ctypes.c_uint8),
        ("bDescriptorType", ctypes.c_uint8),
        ("bcdUSB", ctypes.c_uint16),
        ("bDeviceClass", ctypes.c_uint8),
        ("bDeviceSubClass", ctypes.c_uint8),
        ("bDeviceProtocol", ctypes.c_uint8),
        ("bMaxPacketSize0", ctypes.c_uint8),
        ("idVendor", ctypes.c_uint16),
        ("idProduct", ctypes.c_uint16),
        ("bcdDevice", ctypes.c_uint16),
        ("iManufacturer", ctypes.c_uint8),
        ("iProduct", ctypes.c_uint8),
        ("iSerialNumber", ctypes.c_uint8),
        ("bNumConfigurations", ctypes.c_uint8),
    ]


class USB_NODE_CONNECTION_INFORMATION_EX(ctypes.Structure):
    _pack_ = 1
    _fields_ = [
        ("ConnectionIndex", wintypes.ULONG),
        ("DeviceDescriptor", USB_DEVICE_DESCRIPTOR),
        ("CurrentConfigurationValue", ctypes.c_uint8),
        ("Speed", ctypes.c_uint8),
        ("DeviceIsHub", ctypes.c_uint8),
        ("DeviceAddress", ctypes.c_uint16),
        ("NumberOfOpenPipes", wintypes.ULONG),
        ("ConnectionStatus", wintypes.ULONG),
    ]


class USB_NODE_CONNECTION_INFORMATION_EX_V2(ctypes.Structure):
    _pack_ = 1
    _fields_ = [
        ("ConnectionIndex", wintypes.ULONG),
        ("Length", wintypes.ULONG),
        ("SupportedUsbProtocols", wintypes.ULONG),
        ("Flags", wintypes.ULONG),
    ]


class USB_DESCRIPTOR_REQUEST_HEADER(ctypes.Structure):
    _pack_ = 1
    _fields_ = [
        ("ConnectionIndex", wintypes.ULONG),
        ("bmRequest", ctypes.c_uint8),
        ("bRequest", ctypes.c_uint8),
        ("wValue", ctypes.c_uint16),
        ("wIndex", ctypes.c_uint16),
        ("wLength", ctypes.c_uint16),
    ]


def _setup_win32_apis() -> tuple[Any, Any]:
    setupapi = ctypes.WinDLL("setupapi", use_last_error=True)
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)

    setupapi.SetupDiGetClassDevsW.argtypes = [
        ctypes.POINTER(GUID),
        wintypes.LPCWSTR,
        wintypes.HWND,
        wintypes.DWORD,
    ]
    setupapi.SetupDiGetClassDevsW.restype = ctypes.c_void_p

    setupapi.SetupDiEnumDeviceInterfaces.argtypes = [
        ctypes.c_void_p,
        ctypes.c_void_p,
        ctypes.POINTER(GUID),
        wintypes.DWORD,
        ctypes.POINTER(SP_DEVICE_INTERFACE_DATA),
    ]
    setupapi.SetupDiEnumDeviceInterfaces.restype = wintypes.BOOL

    setupapi.SetupDiGetDeviceInterfaceDetailW.argtypes = [
        ctypes.c_void_p,
        ctypes.POINTER(SP_DEVICE_INTERFACE_DATA),
        ctypes.c_void_p,
        wintypes.DWORD,
        ctypes.POINTER(wintypes.DWORD),
        ctypes.c_void_p,
    ]
    setupapi.SetupDiGetDeviceInterfaceDetailW.restype = wintypes.BOOL

    setupapi.SetupDiDestroyDeviceInfoList.argtypes = [ctypes.c_void_p]
    setupapi.SetupDiDestroyDeviceInfoList.restype = wintypes.BOOL

    kernel32.CreateFileW.argtypes = [
        wintypes.LPCWSTR,
        wintypes.DWORD,
        wintypes.DWORD,
        ctypes.c_void_p,
        wintypes.DWORD,
        wintypes.DWORD,
        wintypes.HANDLE,
    ]
    kernel32.CreateFileW.restype = ctypes.c_void_p

    kernel32.DeviceIoControl.argtypes = [
        ctypes.c_void_p,
        wintypes.DWORD,
        ctypes.c_void_p,
        wintypes.DWORD,
        ctypes.c_void_p,
        wintypes.DWORD,
        ctypes.POINTER(wintypes.DWORD),
        ctypes.c_void_p,
    ]
    kernel32.DeviceIoControl.restype = wintypes.BOOL

    kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
    kernel32.CloseHandle.restype = wintypes.BOOL

    return setupapi, kernel32


def enumerate_usb_hub_paths(setupapi: Any) -> list[str]:
    hdev = setupapi.SetupDiGetClassDevsW(
        ctypes.byref(GUID_DEVINTERFACE_USB_HUB),
        None,
        None,
        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE,
    )
    if hdev == INVALID_HANDLE_VALUE:
        return []

    paths: list[str] = []
    try:
        idx = 0
        while True:
            iface_data = SP_DEVICE_INTERFACE_DATA()
            iface_data.cbSize = ctypes.sizeof(SP_DEVICE_INTERFACE_DATA)
            if not setupapi.SetupDiEnumDeviceInterfaces(
                hdev,
                None,
                ctypes.byref(GUID_DEVINTERFACE_USB_HUB),
                idx,
                ctypes.byref(iface_data),
            ):
                break
            idx += 1

            required = wintypes.DWORD(0)
            setupapi.SetupDiGetDeviceInterfaceDetailW(
                hdev,
                ctypes.byref(iface_data),
                None,
                0,
                ctypes.byref(required),
                None,
            )
            if required.value == 0:
                continue

            buf = ctypes.create_string_buffer(required.value)
            # cbSize for SP_DEVICE_INTERFACE_DETAIL_DATA_W is 8 on 64-bit Windows, 6 on 32-bit
            cb_size = 8 if ctypes.sizeof(ctypes.c_void_p) == 8 else 6
            struct.pack_into("<I", buf, 0, cb_size)

            if setupapi.SetupDiGetDeviceInterfaceDetailW(
                hdev,
                ctypes.byref(iface_data),
                buf,
                required.value,
                None,
                None,
            ):
                raw_path = buf.raw[4 : required.value]
                path = raw_path.decode("utf-16-le", errors="ignore").rstrip("\x00")
                if path:
                    paths.append(path)
    finally:
        setupapi.SetupDiDestroyDeviceInfoList(hdev)

    return paths


def _get_usb_descriptor(
    kernel32: Any,
    hub_handle: int,
    port_index: int,
    desc_type: int,
    desc_index: int,
    lang_id: int = 0,
    max_len: int = 4096,
) -> bytes | None:
    hdr_size = ctypes.sizeof(USB_DESCRIPTOR_REQUEST_HEADER)
    buf = ctypes.create_string_buffer(hdr_size + max_len)

    hdr = USB_DESCRIPTOR_REQUEST_HEADER.from_buffer(buf)
    hdr.ConnectionIndex = port_index
    hdr.bmRequest = 0x80
    hdr.bRequest = 0x06  # GET_DESCRIPTOR
    hdr.wValue = (desc_type << 8) | (desc_index & 0xFF)
    hdr.wIndex = lang_id
    hdr.wLength = max_len

    bytes_returned = wintypes.DWORD(0)
    ok = kernel32.DeviceIoControl(
        hub_handle,
        IOCTL_USB_GET_DESCRIPTOR_FROM_NODE_CONNECTION,
        buf,
        len(buf),
        buf,
        len(buf),
        ctypes.byref(bytes_returned),
        None,
    )
    if not ok or bytes_returned.value <= hdr_size:
        return None
    return buf.raw[hdr_size : bytes_returned.value]


def get_string_descriptor(
    kernel32: Any, hub_handle: int, port_index: int, str_index: int
) -> str | None:
    if str_index == 0:
        return None
    raw = _get_usb_descriptor(
        kernel32, hub_handle, port_index, USB_STRING_DESCRIPTOR_TYPE, str_index, lang_id=0x0409, max_len=256
    )
    if not raw or len(raw) < 2:
        return None
    length = min(raw[0], len(raw))
    if length < 2 or raw[1] != USB_STRING_DESCRIPTOR_TYPE:
        return None
    return raw[2:length].decode("utf-16-le", errors="replace")


def parse_config_descriptor(raw: bytes) -> dict[str, Any]:
    if len(raw) < 9 or raw[1] != USB_CONFIGURATION_DESCRIPTOR_TYPE:
        return {"error": "Invalid configuration descriptor", "raw_len": len(raw)}

    (
        _b_len,
        _b_type,
        w_total_length,
        b_num_interfaces,
        b_config_value,
        i_configuration,
        bm_attributes,
        b_max_power,
    ) = struct.unpack_from("<BBHBBBBB", raw, 0)

    config: dict[str, Any] = {
        "bConfigurationValue": b_config_value,
        "wTotalLength": w_total_length,
        "bNumInterfaces": b_num_interfaces,
        "iConfiguration": i_configuration,
        "bmAttributes": f"0x{bm_attributes:02X}",
        "bMaxPower_mA": b_max_power * 2,
        "interfaces": [],
        "has_cdc_ncm": False,
        "has_usbmuxd": False,
    }

    offset = raw[0]
    current_iface: dict[str, Any] | None = None
    limit = min(len(raw), w_total_length)

    while offset + 2 <= limit:
        d_len = raw[offset]
        d_type = raw[offset + 1]
        if d_len == 0 or offset + d_len > limit:
            break

        if d_type == 0x04 and d_len >= 9:  # INTERFACE
            (
                _,
                _,
                b_iface_num,
                b_alt_setting,
                b_num_ep,
                b_cls,
                b_sub,
                b_proto,
                i_iface,
            ) = struct.unpack_from("<BBBBBBBBB", raw, offset)
            triple = (b_cls, b_sub, b_proto)
            role = USB_CLASS_NAMES.get(triple, "")
            if b_cls == 0x02 and b_sub == 0x0D:
                config["has_cdc_ncm"] = True
            if triple == (0xFF, 0xFE, 0x02):
                config["has_usbmuxd"] = True

            current_iface = {
                "bInterfaceNumber": b_iface_num,
                "bAlternateSetting": b_alt_setting,
                "bNumEndpoints": b_num_ep,
                "class_triple": f"{b_cls:02X}/{b_sub:02X}/{b_proto:02X}",
                "role": role,
                "iInterface": i_iface,
                "endpoints": [],
            }
            config["interfaces"].append(current_iface)

        elif d_type == 0x0B and d_len >= 8:  # INTERFACE ASSOCIATION DESCRIPTOR (IAD)
            _, _, first_if, if_cnt, f_cls, f_sub, f_proto, i_func = struct.unpack_from(
                "<BBBBBBBB", raw, offset
            )
            config.setdefault("iads", []).append(
                {
                    "firstInterface": first_if,
                    "interfaceCount": if_cnt,
                    "class_triple": f"{f_cls:02X}/{f_sub:02X}/{f_proto:02X}",
                    "iFunction": i_func,
                }
            )

        elif d_type == 0x24 and d_len >= 3 and current_iface is not None:  # CS_INTERFACE (CDC)
            subtype = raw[offset + 2]
            body = raw[offset : offset + d_len]
            cdc_entry: dict[str, Any] = {"subtype": f"0x{subtype:02X}", "raw": body.hex()}
            if subtype == 0x06 and d_len >= 5:  # CDC Union
                cdc_entry["name"] = "CDC Union"
                cdc_entry["controlInterface"] = body[3]
                cdc_entry["subordinateInterfaces"] = list(body[4:])
            elif subtype == 0x0F and d_len >= 13:  # CDC Ethernet Networking
                i_mac, bm_stats, w_max_seg, w_mc_filters, b_pwr = struct.unpack_from(
                    "<BIHHB", body, 3
                )
                cdc_entry["name"] = "CDC Ethernet Networking"
                cdc_entry["iMACAddress"] = i_mac
                cdc_entry["wMaxSegmentSize"] = w_max_seg
            elif subtype == 0x1A and d_len >= 6:  # CDC NCM Functional
                bcd_ncm, bm_caps = struct.unpack_from("<HB", body, 3)
                cdc_entry["name"] = "CDC NCM Functional"
                cdc_entry["bcdNcmVersion"] = f"{bcd_ncm >> 8}.{(bcd_ncm >> 4) & 0xF}{bcd_ncm & 0xF}"
                cdc_entry["bmNetworkCapabilities"] = f"0x{bm_caps:02X}"
            current_iface.setdefault("cdc_descriptors", []).append(cdc_entry)

        elif d_type == 0x05 and d_len >= 7 and current_iface is not None:  # ENDPOINT
            _, _, ep_addr, bm_attr, w_max_pkt, b_interval = struct.unpack_from(
                "<BBBBHB", raw, offset
            )
            direction = "IN" if (ep_addr & 0x80) else "OUT"
            xfer = ENDPOINT_TRANSFER_TYPES.get(bm_attr & 0x03, "Unknown")
            current_iface["endpoints"].append(
                {
                    "address": f"0x{ep_addr:02X}",
                    "direction": direction,
                    "type": xfer,
                    "maxPacketSize": w_max_pkt & 0x07FF,
                    "bInterval": b_interval,
                }
            )

        offset += d_len

    return config


def probe_usb_hubs(show_all: bool = False) -> list[dict[str, Any]]:
    setupapi, kernel32 = _setup_win32_apis()
    hub_paths = enumerate_usb_hub_paths(setupapi)
    devices: list[dict[str, Any]] = []

    for hub_path in hub_paths:
        handle = kernel32.CreateFileW(
            hub_path,
            GENERIC_WRITE,
            FILE_SHARE_WRITE | FILE_SHARE_READ,
            None,
            OPEN_EXISTING,
            0,
            None,
        )
        if handle == INVALID_HANDLE_VALUE:
            # Retry read-only
            handle = kernel32.CreateFileW(
                hub_path,
                GENERIC_READ,
                FILE_SHARE_WRITE | FILE_SHARE_READ,
                None,
                OPEN_EXISTING,
                0,
                None,
            )
        if handle == INVALID_HANDLE_VALUE:
            continue

        try:
            # Query USB_NODE_INFORMATION to get NumberOfPorts
            node_info = ctypes.create_string_buffer(128)
            bytes_ret = wintypes.DWORD(0)
            if not kernel32.DeviceIoControl(
                handle,
                IOCTL_USB_GET_NODE_INFORMATION,
                node_info,
                len(node_info),
                node_info,
                len(node_info),
                ctypes.byref(bytes_ret),
                None,
            ):
                continue

            # NodeType == 0 (UsbHub); USB_HUB_DESCRIPTOR.bNumberOfPorts sits at byte offset 6
            node_type = struct.unpack_from("<I", node_info.raw, 0)[0]
            if node_type != 0:
                continue
            num_ports = node_info.raw[6]

            for port in range(1, num_ports + 1):
                # Buffer large enough for USB_NODE_CONNECTION_INFORMATION_EX + up to 32 pipe infos
                conn_buf = ctypes.create_string_buffer(
                    ctypes.sizeof(USB_NODE_CONNECTION_INFORMATION_EX) + 32 * 32
                )
                conn = USB_NODE_CONNECTION_INFORMATION_EX.from_buffer(conn_buf)
                conn.ConnectionIndex = port

                ok = kernel32.DeviceIoControl(
                    handle,
                    IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX,
                    conn_buf,
                    len(conn_buf),
                    conn_buf,
                    len(conn_buf),
                    ctypes.byref(bytes_ret),
                    None,
                )
                if not ok or conn.ConnectionStatus != 1:  # 1 == DeviceConnected
                    continue

                dd = conn.DeviceDescriptor
                if not show_all and dd.idVendor != APPLE_VID:
                    continue

                # Check SuperSpeed / SuperSpeedPlus flags via V2 IOCTL
                # usbioctl.h USB_NODE_CONNECTION_INFORMATION_EX_V2_FLAGS:
                #   0x01: DeviceIsOperatingAtSuperSpeedOrHigher
                #   0x02: DeviceIsSuperSpeedCapableOrHigher
                #   0x04: DeviceIsOperatingAtSuperSpeedPlusOrHigher
                #   0x08: DeviceIsSuperSpeedPlusCapableOrHigher
                speed_label = USB_SPEED_NAMES.get(conn.Speed, f"Unknown ({conn.Speed})")
                v2 = USB_NODE_CONNECTION_INFORMATION_EX_V2()
                v2.ConnectionIndex = port
                v2.Length = ctypes.sizeof(USB_NODE_CONNECTION_INFORMATION_EX_V2)
                v2.SupportedUsbProtocols = 0x07  # USB 1.1 + 2.0 + 3.0
                if kernel32.DeviceIoControl(
                    handle,
                    IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX_V2,
                    ctypes.byref(v2),
                    ctypes.sizeof(v2),
                    ctypes.byref(v2),
                    ctypes.sizeof(v2),
                    ctypes.byref(bytes_ret),
                    None,
                ):
                    if v2.Flags & 0x04:
                        speed_label = "SuperSpeedPlus (USB 3.1 Gen 2 — 10 Gbps+)"
                    elif v2.Flags & 0x01:
                        speed_label = "SuperSpeed (USB 3.0/3.1 Gen 1 — 5 Gbps)"
                    elif v2.Flags & (0x02 | 0x08):
                        speed_label += " [UYARI: Cihaz USB 3.x destekliyor ama kablo/port USB 2.0!]"

                manufacturer = get_string_descriptor(kernel32, handle, port, dd.iManufacturer)
                product = get_string_descriptor(kernel32, handle, port, dd.iProduct)
                serial = get_string_descriptor(kernel32, handle, port, dd.iSerialNumber)

                configs: list[dict[str, Any]] = []
                for cfg_idx in range(dd.bNumConfigurations):
                    raw_cfg = _get_usb_descriptor(
                        kernel32, handle, port, USB_CONFIGURATION_DESCRIPTOR_TYPE, cfg_idx
                    )
                    if raw_cfg:
                        parsed = parse_config_descriptor(raw_cfg)
                        cfg_name = get_string_descriptor(
                            kernel32, handle, port, parsed.get("iConfiguration", 0)
                        )
                        if cfg_name:
                            parsed["configurationName"] = cfg_name
                        for iface in parsed.get("interfaces", []):
                            iname = get_string_descriptor(
                                kernel32, handle, port, iface.get("iInterface", 0)
                            )
                            if iname:
                                iface["interfaceName"] = iname
                            for cdc in iface.get("cdc_descriptors", []):
                                if "iMACAddress" in cdc and cdc["iMACAddress"]:
                                    mac = get_string_descriptor(
                                        kernel32, handle, port, cdc["iMACAddress"]
                                    )
                                    if mac:
                                        cdc["macAddress"] = mac
                        configs.append(parsed)

                bcd_usb = f"{dd.bcdUSB >> 8}.{(dd.bcdUSB >> 4) & 0xF}{dd.bcdUSB & 0xF}"
                devices.append(
                    {
                        "hub": hub_path,
                        "port": port,
                        "vid": f"0x{dd.idVendor:04X}",
                        "pid": f"0x{dd.idProduct:04X}",
                        "knownModel": KNOWN_APPLE_PIDS.get(dd.idProduct, ""),
                        "manufacturer": manufacturer,
                        "product": product,
                        "serial": serial,
                        "bcdUSB": bcd_usb,
                        "speed": speed_label,
                        "currentConfiguration": conn.CurrentConfigurationValue,
                        "numConfigurations": dd.bNumConfigurations,
                        "configurations": configs,
                    }
                )
        finally:
            kernel32.CloseHandle(handle)

    return devices


def query_pnp_apple_drivers() -> list[dict[str, str]]:
    """Fallback/supplement: query Windows PnP driver bindings for VID_05AC."""
    ps_cmd = (
        "Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue "
        "| Where-Object { $_.InstanceId -match 'VID_05AC' } "
        "| Select-Object Status, Class, FriendlyName, Service, InstanceId "
        "| ConvertTo-Json -Compress"
    )
    try:
        res = subprocess.run(
            ["powershell", "-NoProfile", "-Command", ps_cmd],
            capture_output=True,
            text=True,
            timeout=5,
            check=False,
        )
        out = res.stdout.strip()
        if not out:
            return []
        data = json.loads(out)
        return data if isinstance(data, list) else [data]
    except Exception:
        return []


def print_report(devices: list[dict[str, Any]], pnp: list[dict[str, str]], show_all: bool) -> None:
    print("=" * 76)
    print(" shit-sidecar | Phase 1 Windows USB Discovery Probe")
    print("=" * 76)

    if not devices:
        scope = "USB cihazı" if show_all else "Apple USB cihazı (VID 0x05AC)"
        print(f"\n[!] Hub IOCTL taramasında bağlı {scope} bulunamadı.")
    else:
        for i, dev in enumerate(devices, 1):
            print(
                f"\n[{i}] {dev.get('product') or dev.get('knownModel') or 'USB Device'} "
                f"({dev['vid']}:{dev['pid']})"
            )
            print(f"    Manufacturer : {dev.get('manufacturer') or '-'}")
            print(f"    Serial/UDID  : {dev.get('serial') or '-'}")
            print(f"    USB Version  : USB {dev['bcdUSB']}")
            print(f"    Link Speed   : {dev['speed']}")
            print(
                f"    Active Config: {dev['currentConfiguration']} / {dev['numConfigurations']}"
            )
            for cfg in dev["configurations"]:
                active_mark = (
                    " <-- ACTIVE"
                    if cfg.get("bConfigurationValue") == dev["currentConfiguration"]
                    else ""
                )
                tags = []
                if cfg.get("has_cdc_ncm"):
                    tags.append("CDC-NCM")
                if cfg.get("has_usbmuxd"):
                    tags.append("USBMUXD")
                tag_str = f" [{' | '.join(tags)}]" if tags else ""
                cname = f" ({cfg['configurationName']})" if cfg.get("configurationName") else ""
                print(
                    f"      Config {cfg.get('bConfigurationValue')}{cname}: "
                    f"{cfg.get('bNumInterfaces')} iface(s), {cfg.get('bMaxPower_mA')} mA"
                    f"{tag_str}{active_mark}"
                )
                for iface in cfg.get("interfaces", []):
                    eps = ", ".join(
                        f"{ep['address']} {ep['direction']} {ep['type']}({ep['maxPacketSize']}B)"
                        for ep in iface.get("endpoints", [])
                    )
                    iname = iface.get("interfaceName") or iface.get("role") or ""
                    print(
                        f"        IF#{iface['bInterfaceNumber']} alt={iface['bAlternateSetting']} "
                        f"[{iface['class_triple']}] {iname}"
                    )
                    if eps:
                        print(f"          EP: {eps}")
                    for cdc in iface.get("cdc_descriptors", []):
                        cname_cdc = cdc.get("name") or f"CDC({cdc['subtype']})"
                        extras = []
                        if "controlInterface" in cdc:
                            extras.append(f"ctl={cdc['controlInterface']} sub={cdc['subordinateInterfaces']}")
                        if "macAddress" in cdc:
                            extras.append(f"MAC={cdc['macAddress']} MTU={cdc.get('wMaxSegmentSize')}")
                        if "bcdNcmVersion" in cdc:
                            extras.append(f"v{cdc['bcdNcmVersion']} caps={cdc['bmNetworkCapabilities']}")
                        if extras:
                            print(f"          {cname_cdc}: {', '.join(extras)}")

    if pnp:
        print("\n--- Windows PnP Driver Bindings (VID_05AC) ---")
        for row in pnp:
            status = str(row.get("Status") or "?")
            cls = str(row.get("Class") or "-")
            drv = str(row.get("Service") or "-")
            name = str(row.get("FriendlyName") or "-")
            inst = str(row.get("InstanceId") or "-")
            print(f"  [{status}] {cls:<12} drv={drv:<14} {name} ({inst})")
    print()


def main() -> int:
    parser = argparse.ArgumentParser(description="shit-sidecar Phase 1 USB Probe")
    parser.add_argument("--all", action="store_true", help="List all USB devices, not just Apple")
    parser.add_argument("--json", type=Path, help="Write structured JSON dump to path")
    parser.add_argument("--watch", action="store_true", help="Continuously watch for USB changes")
    args = parser.parse_args()

    if args.watch:
        last_sig = None
        print("[*] USB değişiklikleri izleniyor (çıkmak için Ctrl+C)...")
        try:
            while True:
                devices = probe_usb_hubs(show_all=args.all)
                sig = json.dumps(
                    [(d["vid"], d["pid"], d["currentConfiguration"], d["speed"]) for d in devices],
                    sort_keys=True,
                )
                if sig != last_sig:
                    pnp = query_pnp_apple_drivers()
                    print_report(devices, pnp, args.all)
                    last_sig = sig
                time.sleep(1.0)
        except KeyboardInterrupt:
            return 0

    devices = probe_usb_hubs(show_all=args.all)
    pnp = query_pnp_apple_drivers()
    print_report(devices, pnp, args.all)

    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(
            json.dumps({"usb_hub_devices": devices, "pnp_apple": pnp}, indent=2, ensure_ascii=False),
            encoding="utf-8",
        )
        print(f"[+] JSON dökümü kaydedildi: {args.json}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
