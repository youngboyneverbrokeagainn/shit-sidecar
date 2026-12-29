# USB Native Sidecar Protocol Specification (Living Document)

Bu belge, Windows 11 host ile iPadOS yerleşik Sidecar alıcısı arasındaki **USB-C tabanlı birlikte çalışabilirlik (interoperability)** protokol katmanlarını ve canlı deney bulgularını takip eder.

---

## 0. Hedef Test Ortamı

- **Host:** Windows 11 x64 + NVIDIA RTX 4060 (Ada Lovelace, 8th Gen NVENC)
- **Target Device:** iPad Pro 11" (2nd Gen, Apple A12Z, `2388×1668`, ProMotion 120Hz, USB 3.1 Gen 2 — 10 Gbps)
- **Stylus:** Apple Pencil (2nd Gen — Pressure, Tilt X/Y, Azimuth, Double-Tap)
- **Apple USB Vendor ID:** `0x05AC`

---

## 1. Katman 1 — USB Enumeration & Mode Switching (`SET_MODE`)

### 1.1 Varsayılan ve Hedef USB Konfigürasyonları

Apple iOS/iPadOS cihazları takıldığında birden fazla USB konfigürasyonu (`bNumConfigurations`) sunar.

| Konfigürasyon | Tipik Arayüzler | Kullanım |
| :--- | :--- | :--- |
| Config 1..4 | PTP, Audio, HID, `usbmuxd` (`FF/FE/02`) | Varsayılan şarj / fotoğraf / `usbmuxd` / tethering |
| **Config 5 (`05030300`)** | `MI_00..MI_05` (PTP, usbmuxd, **CDC NCM4** vb.) | **Native Sidecar / RDLink / RemoteXPC USB ağı** |

### 1.2 Vendor Control Transfer (`SET_MODE`)
- Host, iPad'i Config 5'e geçirmek için vendor-specific USB kontrol transferi (`SET_MODE`) gönderir.
- *Faz 1 Hedefi:* iPad Pro 11" A12Z'nin mevcut `bNumConfigurations` değerini, her konfigürasyondaki `bInterfaceClass / SubClass / Protocol` üçlülerini ve `SET_MODE` öncesi/sonrası descriptor farklarını kaydetmek.

---

## 2. Katman 2 — USB CDC NCM (`NTB-16`) Taşıma Katmanı

- **Arayüz:** CDC NCM (Communications Class `0x02`, SubClass `0x0D` — Network Control Model) + CDC Data (`0x0A`).
- **Kritik Donanım Davranışı (Interrupt-IN Stall):**
  - iPad, CDC kontrol arayüzündeki `Interrupt-IN` bildirimleri (`NETWORK_CONNECTION`, `CONNECTION_SPEED_CHANGE`) host tarafından sürekli tahliye edilmezse (drained) `Bulk-IN` veri uç noktasını durdurur (stall).
  - Host, NCM oturumu boyunca arka planda sürekli asenkron `Interrupt-IN` okuma URB'leri tutmalıdır.
- **NTB Paketleme:**
  - `NTB-16` başlığı (`NTH16`, `NDP16`).
  - Düşük gecikme için gereksiz birleştirme zamanlayıcısı (*coalescing delay*) kullanılmamalı; bir video karesine ait RTP dilimleri en az NTB ile hemen gönderilmelidir.

---

## 3. Katman 3 — IPv6 Link-Local & mDNS Keşfi

- CDC NCM Ethernet çerçeveleri üzerinde **IPv6 Link-Local** (`fe80::/64`) ağı çalışır (NDP / Neighbor Solicitation & Router Solicitation).
- Keşfedilecek mDNS servisleri:
  - `_rdlink._tcp.local` — Sidecar kontrol kanalı
  - `_companion-link._tcp.local` — Rapport companion link
- **Canlı Yakalanan A12Z mDNS TXT Kayıtları:** *(Faz 1 sonunda buraya doldurulacak)*

| Servis | Port | TXT Anahtarları | Notlar |
| :--- | :--- | :--- | :--- |
| `_rdlink._tcp` | *TBD* | *TBD* | *Faz 1'de yakalanacak* |
| `_companion-link._tcp` | *TBD* | *TBD* | *Faz 1'de yakalanacak* |

---

## 4. Katman 4 — Rapport & Sidecar Oturum Yönetimi

### 4.1 Kimlik Doğrulama (`Pair-Verify M1–M4`)
- Kriptografik temel: **X25519** (ECDH) + **Ed25519** (kimlik imzası) + **HKDF** + **ChaCha20-Poly1305** (AEAD).
- iPad, gelen Ed25519 uzun vadeli açık anahtarını kendi güvenilen cihazlar veritabanıyla eşleştirir.

### 4.2 Sidecar Oturum Akışı
1. `Relay Open` (`com.apple.sidecar.display`)
2. `Display Request` (`SidecarServiceNameDisplay`)
3. `Dinit` (Display Initialization — binary plist: çözünürlük, ölçek, geometri, özellik bayrakları)
4. `AVC Offer / Answer` (codec, profil, `vcMediaStreamFramerate`, SRTP anahtarları)

### 4.3 60Hz vs. 120Hz & HEVC 10-Bit Araştırma Matrisi *(Faz 2 & 4)*

| Parametre | Varsayılan (macOS Stok) | Hedef Deney (A12Z 11") | Durum |
| :--- | :--- | :--- | :--- |
| Çözünürlük | `2388×1668` (2x Retina) | `2388×1668` (Doğal 1:1) | Planlandı |
| Yenileme Hızı (`vcMediaStreamFramerate`) | `60` | `60` (temel) → `90` / `120` (deneysel) | Planlandı |
| Video Codec | H.264 / HEVC 8-bit | **HEVC Main / Main 10 (10-bit)** | Planlandı |
| Renk Uzayı | sRGB / P3 | Display P3 | Planlandı |

---

## 5. Katman 5 — Medya Akışı (Downlink)

- **Format:** H.264 / HEVC Annex-B → **RTP (RFC 6184 / RFC 7798)** → **SRTP (Suite 5)**.
- **RTX 4060 NVENC Hedef Profili:**
  - Input: `IddCx` shared `ID3D11Texture2D` → GPU Compute Shader (`BGRA → NV12 / P010`)
  - Tuning: `NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY`, `B-frames = 0`, `Periodic Intra-Refresh`, `maxPendingEncodes = 1`
  - Hedef Encode Süresi: `< 1.5 ms` (`2388×1668`)

---

## 6. Katman 6 — Girdi Akışı (Uplink — `HIDRelay`)

- Ters kanal üzerinden taşınan girdi sınıfları:
  - **Apple Pencil 2:** X, Y, Pressure, Tilt X/Y (Altitude/Azimuth), Tip/Barrel, Double-Tap
  - **Multi-Touch:** Çoklu temas kimliği, X/Y, temas alanı, parmak hareketleri
  - **Keyboard & Trackpad:** Klavye kısayolları, Sidebar / Touch Bar eylemleri
- **Windows Enjeksiyonu:** `InjectSyntheticPointerInput` (`POINTER_TYPE_PEN` & `POINTER_TYPE_TOUCH`) — video thread'inden bağımsız yüksek öncelikli döngü.

---

## 7. Canlı Deney Kayıtları

### Deney #1 — iPad Pro 11" A12Z USB Enumeration & Hız Kontrolü
- **Tarih:** *Bekleniyor (Faz 1)*
- **Sonuç:** `python tools/usb_probe.py` çıktısı ile güncellenecek.
