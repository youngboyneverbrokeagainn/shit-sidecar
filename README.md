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

- `docs/` — Temiz oda protokol şartnamesi ([PROTOCOL_SPEC.md](docs/PROTOCOL_SPEC.md)) ve deney kayıtları (Deney #1–#5).
- `tools/` — Python 3.14 tabanlı USB descriptor, `GET_MODE`/`SET_MODE` (Config 5), user-mode CDC-NCM (`NTB-16`) IPv6/mDNS/TCP keşif araçları.
- `core/` — C++20 ana çekirdek:
  - `core/video/` — Zero-Copy D3D11 Compute Shader (`BGRA8→NV12`), Direct RTX 4060 NVENC (`H.264` & `HEVC`, `ULTRA_LOW_LATENCY`, B-frame=0, Intra-Refresh), `H.264 RFC 6184` & `HEVC RFC 7798` RTP paketleyici ve `nvenc_bench` gecikme profilleyici.
  - `core/protocol/` — Sıfır bağımlılıklı C++20 `TLV8` (384B parçalamalı), `OPACK` ve 4-byte `Rapport` TCP çerçeveleme.
  - `core/input/` — Windows 11 `InjectSyntheticPointerInput` tabanlı **Apple Pencil 2** (`PT_PEN`: basınç, eğim X/Y, azimut) + 10 parmak **Multi-Touch** (`PT_TOUCH`) enjektörü.
  - `core/tests/` — Uçtan uca protokol + canlı RTX 4060 NVENC → RTP kayıpsız doğrulama testleri (`core_tests`).
- `driver/` — Windows 11 UMDF 2 `IddCx` sanal ekran sürücüsü (`2388×1668 @ 60/120Hz`). *(Sıradaki)*
- `app/` — Tak-çalıştır PnP arka plan servisi ve sistem tepsisi arayüzü. *(Faz 5)*

## Canlı RTX 4060 Zero-Copy Benchmark Sonuçları (`2388×1668`, Deney #5)

| Profil | Kare Bütçesi | Ortalama (Shader + NVENC) | p95 | p99 | Max | Ort. Kare Boyutu |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **H.264 60Hz (35 Mbps)** | `16.67 ms` | **`2.94 ms`** | `3.34 ms` | `3.86 ms` | `4.11 ms` | `70 KB` |
| **HEVC 60Hz (35 Mbps)** | `16.67 ms` | **`2.81 ms`** | `3.60 ms` | `4.60 ms` | `5.30 ms` | `70 KB` |
| **HEVC 120Hz (65 Mbps)** | `8.33 ms` | **`2.74 ms`** | `4.25 ms` | `6.32 ms` | `7.72 ms` | `65 KB` |

## Hızlı Başlangıç

### Faz 1 — USB Keşfi (Python 3.14, harici paket yok)

```powershell
python tools/usb_probe.py
python tools/usb_mode.py --set-mode 3
python tools/ncm_mdns_probe.py --seconds 8
python tools/ncm_tcp_probe.py
```

### Faz 3 — C++20 Çekirdek Testleri & RTX 4060 Benchmark (`MSVC 14.44`)

```powershell
.\build\nvenc_bench.exe
.\build\core_tests.exe
```

## Yol Haritası

- [x] **Faz 0:** Depo iskeleti, güvenlik kuralları (`.gitignore`), protokol şartnamesi şablonu
- [x] **Faz 1:** USB descriptor/hız analizi, `SET_MODE` (Config 5 / `05030300`), user-mode CDC-NCM (`NTB-16`, 32 KB jumbo) + canlı IPv6 ping, mDNS & TCP/Rapport doğrulaması
- [x] **Faz 3A:** C++20 Zero-Copy D3D11 + Direct RTX 4060 NVENC (`2388×1668 @ 60/120Hz`, `2.74 ms` avg), H.264/HEVC RTP paketleyici, OPACK/TLV8/Rapport katmanı ve Windows Ink (`PT_PEN` + `PT_TOUCH`) enjektörü
- [ ] **Faz 3B:** C++20 `usb_ncm` + `lwIP` user-space IPv6 + `Pair-Verify (M1–M4)` / `SRTP` entegrasyonu ve UMDF 2 `IddCx` sanal monitör sürücüsü (`WDK`)
- [ ] **Faz 4:** Canlı Sidecar akışı (60Hz temel + 120Hz / HEVC 10-bit deneyleri)
- [ ] **Faz 5:** Apple Pencil 2 & Multi-Touch canlı entegrasyon + PnP tak-çalıştır servisi
