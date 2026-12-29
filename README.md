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

- `docs/` — Temiz oda protokol şartnamesi ([PROTOCOL_SPEC.md](docs/PROTOCOL_SPEC.md)) ve deney kayıtları.
- `tools/` — Python 3.14 tabanlı USB descriptor, hız ve protokol keşif araçları.
- `core/` — C++20 ana çekirdek (`usb_ncm/`, `net/`, `protocol/`, `video/`, `input/`). *(Faz 1B+)*
- `driver/` — Windows 11 UMDF 2 `IddCx` sanal ekran sürücüsü. *(Faz 3)*
- `app/` — Tak-çalıştır PnP arka plan servisi ve sistem tepsisi arayüzü. *(Faz 5)*

## Faz 1 — Hızlı Başlangıç (USB Keşfi)

Harici Python paketi gerektirmez (Windows SetupAPI + USB Hub IOCTL'leri doğrudan `ctypes` ile kullanılır):

```powershell
# Bağlı Apple USB cihazlarını, hızlarını (USB 2.0 vs 3.1) ve tüm konfigürasyon descriptor'larını listele
python tools/usb_probe.py

# Detaylı descriptor dökümünü yerel captures/ klasörüne JSON olarak kaydet
python tools/usb_probe.py --json captures/ipad_usb_dump.json

# Tak-çıkar canlı izleme
python tools/usb_probe.py --watch
```

## Yol Haritası

- [x] **Faz 0:** Depo iskeleti, güvenlik kuralları (`.gitignore`), protokol şartnamesi şablonu
- [x] **Faz 1:** USB descriptor/hız analizi, `SET_MODE` (Config 5 / `05030300`), user-mode CDC-NCM (`NTB-16`) + canlı IPv6 ping & mDNS (`_companion-link._tcp`, `_remoted._tcp`)
- [ ] **Faz 2:** Statik Sidecar / Rapport / AVConference protokol şartnamesi (`Dinit`, `vcMediaStreamFramerate`, HEVC 10-bit, `HIDRelay`) + TCP/Rapport el sıkışması analizi
- [ ] **Faz 3:** Windows UMDF 2 `IddCx` (`2388×1668 @ 60/120Hz`) + RTX 4060 NVENC Zero-Copy (`< 2 ms` encode)
- [ ] **Faz 4:** Rapport `Pair-Verify` + Native Sidecar akışı (60Hz temel + 120Hz / HEVC 10-bit sınır testleri)
- [ ] **Faz 5:** Apple Pencil 2 & Multi-Touch (Windows Ink) + PnP tak-çalıştır servisi
