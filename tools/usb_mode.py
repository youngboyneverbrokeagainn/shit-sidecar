#!/usr/bin/env python3
"""
shit-sidecar — Phase 1 Apple USB Mode Query (0x45) & Switch (0x52) via WinUSB

Uses Windows native SetupAPI + winusb.dll (ctypes, zero external packages) to talk to
an Apple iOS/iPadOS composite child interface bound to WinUSB (typically MI_01,
Apple Mobile Device USB Device, VID 0x05AC).

Vendor-specific USB control transfers (from libimobiledevice/usbmuxd protocol):
  - GET_MODE: bmRequestType=0xC0, bRequest=0x45, wValue=0, wIndex=0, wLength=4
      Typical responses:
        03 03 03 00  -> Initial / default mode (4 configs, no CDC-NCM)
        05 03 03 00  -> Extended CDC-NCM mode (Config 5 exposed with CDC-NCM4)
  - SET_MODE: bmRequestType=0xC0, bRequest=0x52, wValue=0, wIndex=<mode>, wLength=1
      Modes:
        1 -> Initial mode
        2 -> Valeria (QuickTime H.265 capture)
        3 -> CDC-NCM / USB Ethernet (Config 5 — Sidecar / RemoteXPC network)

Usage:
  python tools/usb_mode.py                 # Safe read-only GET_MODE (0x45)
  python tools/usb_mode.py --set-mode 3    # Switch iPad to Mode 3 (Config 5 / CDC-NCM)
"""

from __future__ import annotations

import argparse
import ctypes
from ctypes import wintypes
import re
import struct
import sys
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

APPLE_VEND_SPECIFIC_GET_MODE = 0x45
APPLE_VEND_SPECIFIC_SET_MODE = 0x52


class GUID(ctypes.Structure):
    _fields_ = [
        ("Data1", wintypes.DWORD),
        ("Data2", wintypes.WORD),
        ("Data3", wintypes.WORD),
        ("Data4", ctypes.c_ubyte * 8),
    ]


# Known device interface GUIDs registered for Apple Mobile Device WinUSB (MI_01)
CANDIDATE_GUIDS: list[tuple[str, GUID]] = [
    (
        "GUID_DEVINTERFACE_WINUSB",
        GUID(
            0xDEE824EF,
            0x729B,
            0x4A0E,
            (ctypes.c_ubyte * 8)(0x9C, 0x14, 0xB7, 0x11, 0x7D, 0x33, 0xA8, 0x17),
        ),
    ),
    (
        "Apple KMDF/UMDF Interface",
        GUID(
            0x664BE590,
            0x54BD,
            0x4964,
            (ctypes.c_ubyte * 8)(0x8A, 0x8C, 0x6C, 0xD1, 0x31, 0x4F, 0x6D, 0xC2),
        ),
    ),
    (
        "Apple Mobile Device Interface",
        GUID(
            0xF0B32BE3,
            0x6678,
            0x4879,
            (ctypes.c_ubyte * 8)(0x92, 0x30, 0xE4, 0x38, 0x45, 0xD8, 0x05, 0xEE),
        ),
    ),
    (
        "GUID_DEVINTERFACE_USB_DEVICE",
        GUID(
            0xA5DCBF10,
            0x6530,
            0x11D2,
            (ctypes.c_ubyte * 8)(0x90, 0x1F, 0x00, 0xC0, 0x4F, 0xB9, 0x51, 0xED),
        ),
    ),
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


def _setup_apis() -> tuple[Any, Any, Any]:
    setupapi = ctypes.WinDLL("setupapi", use_last_error=True)
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    winusb = ctypes.WinDLL("winusb", use_last_error=True)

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

    kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
    kernel32.CloseHandle.restype = wintypes.BOOL

    winusb.WinUsb_Initialize.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)]
    winusb.WinUsb_Initialize.restype = wintypes.BOOL

    winusb.WinUsb_Free.argtypes = [ctypes.c_void_p]
    winusb.WinUsb_Free.restype = wintypes.BOOL

    winusb.WinUsb_ControlTransfer.argtypes = [
        ctypes.c_void_p,
        WINUSB_SETUP_PACKET,
        ctypes.c_void_p,
        wintypes.ULONG,
        ctypes.POINTER(wintypes.ULONG),
        ctypes.c_void_p,
    ]
    winusb.WinUsb_ControlTransfer.restype = wintypes.BOOL

    return setupapi, kernel32, winusb


def _parse_guid_str(text: str) -> GUID | None:
    m = re.match(
        r"^\{?([0-9a-fA-F]{8})-([0-9a-fA-F]{4})-([0-9a-fA-F]{4})-([0-9a-fA-F]{4})-([0-9a-fA-F]{12})\}?$",
        text.strip(),
    )
    if not m:
        return None
    d1 = int(m.group(1), 16)
    d2 = int(m.group(2), 16)
    d3 = int(m.group(3), 16)
    tail = bytes.fromhex(m.group(4) + m.group(5))
    return GUID(d1, d2, d3, (ctypes.c_ubyte * 8)(*tail))


def _discover_registry_guids_for_apple() -> list[tuple[str, GUID]]:
    """Read custom DeviceInterfaceGUID / DeviceInterfaceGUIDs (e.g. generated by Zadig) from registry."""
    found: list[tuple[str, GUID]] = []
    seen_str: set[str] = set()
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
                if "VID_05AC" not in dev_id.upper():
                    continue
                try:
                    with winreg.OpenKey(root, dev_id) as dev_key:
                        j = 0
                        while True:
                            try:
                                inst = winreg.EnumKey(dev_key, j)
                            except OSError:
                                break
                            j += 1
                            dp_path = f"{usb_root}\\{dev_id}\\{inst}\\Device Parameters"
                            try:
                                with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, dp_path) as dp:
                                    for val_name in ("DeviceInterfaceGUIDs", "DeviceInterfaceGUID"):
                                        try:
                                            val, _ = winreg.QueryValueEx(dp, val_name)
                                        except OSError:
                                            continue
                                        vals = val if isinstance(val, list) else [val]
                                        for s in vals:
                                            if not isinstance(s, str):
                                                continue
                                            norm = s.strip().lower()
                                            if norm in seen_str:
                                                continue
                                            g = _parse_guid_str(norm)
                                            if g is not None:
                                                seen_str.add(norm)
                                                found.append((f"Registry ({dev_id})", g))
                            except OSError:
                                continue
                except OSError:
                    continue
    except OSError:
        pass
    return found


def find_apple_interface_paths(setupapi: Any) -> list[tuple[str, str]]:
    found: list[tuple[str, str]] = []
    seen: set[str] = set()

    all_guids = _discover_registry_guids_for_apple() + list(CANDIDATE_GUIDS)

    for label, guid in all_guids:
        hdev = setupapi.SetupDiGetClassDevsW(
            ctypes.byref(guid),
            None,
            None,
            DIGCF_PRESENT | DIGCF_DEVICEINTERFACE,
        )
        if hdev == INVALID_HANDLE_VALUE:
            continue
        try:
            idx = 0
            while True:
                iface = SP_DEVICE_INTERFACE_DATA()
                iface.cbSize = ctypes.sizeof(SP_DEVICE_INTERFACE_DATA)
                if not setupapi.SetupDiEnumDeviceInterfaces(
                    hdev, None, ctypes.byref(guid), idx, ctypes.byref(iface)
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
                    if "vid_05ac" in path.lower() and path.lower() not in seen:
                        seen.add(path.lower())
                        found.append((label, path))
        finally:
            setupapi.SetupDiDestroyDeviceInfoList(hdev)

    return found


def open_winusb_apple(setupapi: Any, kernel32: Any, winusb: Any) -> tuple[int, int, str] | None:
    paths = find_apple_interface_paths(setupapi)
    if not paths:
        print("[!] VID_05AC için uygun WinUSB cihaz arayüzü bulunamadı.")
        return None

    for label, path in paths:
        print(f"[*] Deneniyor ({label}): {path}")
        dev_handle = kernel32.CreateFileW(
            path,
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            None,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED,
            None,
        )
        if dev_handle == INVALID_HANDLE_VALUE:
            err = ctypes.get_last_error()
            print(f"    CreateFileW başarısız (Win32 err={err}).")
            if err in (5, 32):
                print("    Not: Apple Mobile Device Service (usbmuxd) bu arayüzü kilitli tutuyor olabilir.")
            continue

        winusb_handle = ctypes.c_void_p(0)
        if not winusb.WinUsb_Initialize(dev_handle, ctypes.byref(winusb_handle)):
            err = ctypes.get_last_error()
            print(f"    WinUsb_Initialize başarısız (Win32 err={err}).")
            kernel32.CloseHandle(dev_handle)
            continue

        print(f"[+] WinUSB bağlantısı açıldı: {path}")
        return dev_handle, winusb_handle.value, path

    return None


def get_apple_mode(winusb: Any, winusb_handle: int) -> bytes | None:
    pkt = WINUSB_SETUP_PACKET(
        RequestType=0xC0,
        Request=APPLE_VEND_SPECIFIC_GET_MODE,
        Value=0,
        Index=0,
        Length=4,
    )
    buf = ctypes.create_string_buffer(4)
    transferred = wintypes.ULONG(0)
    ok = winusb.WinUsb_ControlTransfer(
        winusb_handle, pkt, buf, 4, ctypes.byref(transferred), None
    )
    if not ok:
        err = ctypes.get_last_error()
        print(f"[!] GET_MODE (0x45) başarısız (Win32 err={err}).")
        return None
    return buf.raw[: transferred.value]


def set_apple_mode(winusb: Any, winusb_handle: int, mode: int) -> bytes | None:
    pkt = WINUSB_SETUP_PACKET(
        RequestType=0xC0,
        Request=APPLE_VEND_SPECIFIC_SET_MODE,
        Value=0,
        Index=mode,
        Length=1,
    )
    buf = ctypes.create_string_buffer(1)
    transferred = wintypes.ULONG(0)
    ok = winusb.WinUsb_ControlTransfer(
        winusb_handle, pkt, buf, 1, ctypes.byref(transferred), None
    )
    if not ok:
        err = ctypes.get_last_error()
        print(f"[!] SET_MODE (0x52, mode={mode}) başarısız (Win32 err={err}).")
        return None
    return buf.raw[: transferred.value]


def main() -> int:
    parser = argparse.ArgumentParser(description="Apple USB GET_MODE (0x45) / SET_MODE (0x52) via WinUSB")
    parser.add_argument(
        "--set-mode",
        type=int,
        choices=[1, 2, 3],
        help="Switch Apple USB mode (1=Initial, 2=Valeria, 3=CDC-NCM / Config 5)",
    )
    args = parser.parse_args()

    setupapi, kernel32, winusb = _setup_apis()
    opened = open_winusb_apple(setupapi, kernel32, winusb)
    if not opened:
        return 1

    dev_handle, winusb_handle, _ = opened
    try:
        mode_bytes = get_apple_mode(winusb, winusb_handle)
        if mode_bytes is not None:
            hex_str = mode_bytes.hex()
            colon_str = ":".join(str(b) for b in mode_bytes)
            print(f"[+] Mevcut Apple USB Modu (GET_MODE 0x45): hex={hex_str} ({colon_str})")
            if hex_str == "03030300":
                print("    -> Varsayılan Mod (Config 1..4; CDC-NCM gizli)")
            elif hex_str == "05030300":
                print("    -> Genişletilmiş CDC-NCM Modu (Config 5 aktif!)")

        if args.set_mode is not None:
            print(f"[*] SET_MODE (0x52) gönderiliyor -> hedef mod: {args.set_mode} ...")
            resp = set_apple_mode(winusb, winusb_handle, args.set_mode)
            if resp is not None:
                print(f"[+] SET_MODE yanıtı: hex={resp.hex()} (cihaz yeniden numaralandırılabilir)")
                print("    2 saniye sonra `python tools/usb_probe.py` çalıştırıp Config 5'i doğrulayın.")
    finally:
        winusb.WinUsb_Free(winusb_handle)
        kernel32.CloseHandle(dev_handle)

    return 0


if __name__ == "__main__":
    sys.exit(main())
