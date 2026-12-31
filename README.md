# shit-sidecar

Windows 11 host üzerinden **USB-C** ile bağlı bir **iPad Pro** cihazında iPadOS'un **yerleşik (native) Sidecar** alıcısını ultra düşük gecikmeyle, tam **Apple Pencil (Windows Ink)** ve **Multi-Touch** desteğiyle çalıştırmaya yönelik açık kaynaklı tersine mühendislik ve sistem mühendisliği projesi.

> **Hedef Referans Donanım:** Windows 11 + NVIDIA RTX 4060 (8. Nesil NVENC) ↔ USB 3.1 Gen 2 (10 Gbps) ↔ iPad Pro 11" (A12Z, `2388×1668`, ProMotion 120Hz, Apple Pencil 2)

## Mimari Hedefler

- **USB Katmanı (`core/usb_ncm`):** User-mode WinUSB + Overlapped Async URB havuzu ile `SET_MODE` (Config 5 / `05030300`), `CDC NCM (NTB-16)` ve kesintisiz `Interrupt-IN` tahliyesi.
- **Ağ Katmanı (`core/net`):** Windows NDIS sürücüsü gerektirmeyen user-space IPv6 link-local, NDP ve mDNS (`_rdlink._tcp`, `_companion-link._tcp`).
- **Protokol Katmanı (`core/protocol`):** Rapport, `Pair-Verify (M1–M4)`, `com.apple.sidecar.display`, `Dinit` bplist, `AVC Offer/Answer` (60Hz temel + 120Hz / HEVC 10-bit deneyleri) ve `HIDRelay`.
- **Görüntü Hattı (`driver/` + `core/video`):** UMDF 2 `IddCx` dinamik EDID sanal monitör → Zero-Copy D3D11 Compute Shader → Direct NVENC (`ULTRA_LOW_LATENCY`, B-frame=0, Intra-Refresh) → RTP/SRTP + `drop-oldest` frame pacing.
- **Girdi Hattı (`core/input`):** Ayrı yüksek öncelikli thread üzerinden Apple Pencil 2 (basınç, eğim X/Y, azimut, çift dokunma) ve Multi-Touch olaylarının **Windows Ink**'e enjekte edilmesi.

## Klasör Yapısı

- `docs/` — Temiz oda protokol şartnamesi ([PROTOCOL_SPEC.md](docs/PROTOCOL_SPEC.md)) ve deney kayıtları (Deney #1–#6).
- `tools/` — Python 3.14 tabanlı USB descriptor, `GET_MODE`/`SET_MODE` (Config 5), user-mode CDC-NCM (`NTB-16`) IPv6/mDNS/TCP keşif araçları.
- `third_party/monocypher/` — Denetlenmiş, sabit zamanlı `Monocypher 4.0.2` (CC0 / BSD-2-Clause: X25519, RFC 8032 Ed25519, SHA-512, RFC 8439 IETF ChaCha20-Poly1305).
- `core/` — C++20 ana çekirdek (`/W4 /O2`, sıfır uyarı):
  - `core/usb_ncm/` — User-mode WinUSB `OVERLAPPED` asenkron `CDC-NCM` + çoklu datagram `NTB-16` motoru + `GET_MODE`/`SET_MODE`.
  - `core/net/` — Sıfır bağımlılıklı user-space IPv6 link-local, NDP, mDNS, Jumbo UDP ve `UserTcpClient`.
  - `core/crypto/` — Tam `Pair-Verify (M1–M4)` + şifreli `E_OPACK (0x08)` (`Monocypher`) ve **RFC 3711 SRTP** (`AES-128-CTR + HMAC-SHA1-80`, Windows `bcrypt.lib`).
  - `core/protocol/` — `TLV8`, `OPACK`, Apple **`bplist00`**, `SidecarSessionProtocol` (`Relay Open`, `Dinit` 60/120Hz + HEVC), `HIDRelay` ve Windows **DPAPI** yerel kimlik kasası.
  - `core/video/` — `DXGI Desktop Duplication`, GPU Bilinear Resize + `BGRA8→NV12` Compute Shader, Direct RTX 4060 NVENC (`H.264` & `HEVC`, `ULTRA_LOW_LATENCY`, B-frame=0, Intra-Refresh) ve `H.264 RFC 6184` / `HEVC RFC 7798` RTP paketleyici.
  - `core/input/` — Windows 11 `InjectSyntheticPointerInput` tabanlı **Apple Pencil 2** (`PT_PEN`: basınç, eğim X/Y, azimut) + 10 parmak **Multi-Touch** (`PT_TOUCH`) enjektörü.
  - `core/tests/` — 10 aşamalı uçtan uca kriptografi, protokol ve canlı RTX 4060 NVENC → RTP → SRTP test paketi (`core_tests`).
- `app/` — Ana host orkestratörü (`sidecar_host`), uçtan uca canlı masaüstü hattı ölçeri (`live_pipeline_bench`) ve C++20 USB-NCM probu (`ncm_probe_cpp`).
- `driver/` — Windows 11 WDK'ya hazır UMDF 2 `IddCx` (`2388×1668 @ 60Hz & 120Hz`) sanal monitör sürücü iskeleti ve `.inf`.
- `scripts/` — Tek komutluk `MSVC 19.44 + CMake + Ninja` Release derleme betiği ([build_msvc.cmd](scripts/build_msvc.cmd)).

## Canlı RTX 4060 Ölçüm Sonuçları (`2388×1668`, Deney #5 & #6)

| Ölçüm (`2388×1668`) | Kare Bütçesi | Ortalama | p95 / p99 | Çıktı |
| :--- | :--- | :--- | :--- | :--- |
| **H.264 60Hz 35 Mbps (Shader + NVENC)** | `16.67 ms` | **`2.94 ms`** | `3.34 / 3.86 ms` | `70 KB/kare` |
| **HEVC 60Hz 35 Mbps (Shader + NVENC)** | `16.67 ms` | **`2.81 ms`** | `3.60 / 4.60 ms` | `70 KB/kare` |
| **HEVC 120Hz 65 Mbps (Shader + NVENC)** | `8.33 ms` | **`2.74 ms`** | `4.25 / 6.32 ms` | `65 KB/kare` |
| **Uçtan Uca (Shader + NVENC + RTP + SRTP + IPv6 + NTB-16)** | `8.33 ms` | **`2.70 ms`** | *(+ DXGI Optimus köprü: `6.64 ms`)* | **`1.90` NTB/kare** (`37 KB`) |

## Hızlı Başlangıç

### Tek Komutla Derleme (`CMake + Ninja + MSVC 2022`)

```powershell
cmd /c scripts\build_msvc.cmd
```

### Testler ve Araçlar

```powershell
# 10/10 kriptografi, protokol ve canlı RTX 4060 NVENC -> RTP -> SRTP testi
.\build\msvc-rel\core_tests.exe

# GPU, NVENC, DXGI, Windows Ink, iPad USB ve DPAPI durum kontrolü
.\build\msvc-rel\sidecar_host.exe --status

# Canlı RTX 4060 60Hz/120Hz benchmark ve uçtan uca masaüstü hattı ölçümü
.\build\msvc-rel\nvenc_bench.exe
.\build\msvc-rel\live_pipeline_bench.exe

# C++20 canlı iPad USB-C CDC-NCM keşfi ve IPv6 Ping RTT ölçümü (iPad bağlıyken)
.\build\msvc-rel\ncm_probe_cpp.exe
```

## Yol Haritası

- [x] **Faz 0:** Depo iskeleti, güvenlik kuralları (`.gitignore`), protokol şartnamesi şablonu
- [x] **Faz 1:** USB descriptor/hız analizi, `SET_MODE` (Config 5 / `05030300`), user-mode CDC-NCM (`NTB-16`, 32 KB jumbo) + canlı IPv6 ping, mDNS & TCP/Rapport doğrulaması
- [x] **Faz 3A:** C++20 Zero-Copy D3D11 + Direct RTX 4060 NVENC (`2388×1668 @ 60/120Hz`, `2.74 ms` avg), H.264/HEVC RTP paketleyici, OPACK/TLV8/Rapport katmanı ve Windows Ink (`PT_PEN` + `PT_TOUCH`) enjektörü
- [x] **Faz 3B:** C++20 asenkron `WinUsbNcmTransport`, user-space IPv6/mDNS/TCP/UDP, Monocypher `Pair-Verify (M1–M4)` + `E_OPACK`, Windows DPAPI, RFC 3711 SRTP, `bplist00` + `SidecarSession` + `HIDRelay`, canlı `DXGI Desktop Duplication` hattı, `sidecar_host` orkestratörü ve UMDF 2 `IddCx` sürücü iskeleti
- [ ] **Faz 4:** WDK ile `driver/IddSidecarDriver` derlemesi + yerel yetkili kimlikle canlı Sidecar oturumu (60Hz temel + 120Hz / HEVC 10-bit deneyleri)
- [ ] **Faz 5:** Apple Pencil 2 & Multi-Touch canlı çizim testi + PnP otomatik başlatma servisi
