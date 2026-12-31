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
| `_companion-link._tcp` | Dinamik (ör. `49158`) | `rpBA`, `rpAD`, `rpFl=0x10000`, `rpHN`, `rpMac=1`, `rpVr=715.2` | **Deney #3'te canlı yakalandı (MI_04/05)** |
| `_remoted._tcp` | Dinamik (ör. `58749`) | *(boş)* | **Deney #3'te canlı yakalandı (CoreDevice/RSD, `ncm._remoted._tcp`)** |
| `_device-info._tcp` | — | `model=J417AP` | **Deney #3'te canlı yakalandı (iPad Pro 11" A12Z)** |
| `_rdlink._tcp` | *TBD* | *TBD* | *Başlangıçta yayınlanmadı; Pair 1 (`MI_02/03`) veya Rapport/remoted sonrası tetiklenip tetiklenmediği incelenecek* |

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

### Deney #1 — iPad Pro 11" (A12Z) Başlangıç USB Enumeration & Hız Kontrolü
- **Tarih:** 2026-12-29
- **Cihaz:** `Apple Inc. iPad` (`VID 0x05AC : PID 0x12AB`, CPID `0x8027` / A12Z)
- **USB Sürümü & Hız:** `bcdUSB = 2.10` (USB 3.x BOS yetenekli), şu anki kablo/port bağlantısı **High-Speed (USB 2.0 — 480 Mbps, Bulk maxPacketSize = 512B)** — cihazın kendisi SuperSpeed destekliyor (`V2_FLAGS & 0x02`).
- **Aktif Konfigürasyon:** `3 / 4` (Config 5 başlangıçta gizli — `SET_MODE` (`bRequest = 0x52`) öncesi durum):
  - **Config 1 (`PTP`):** `IF#0 [06/01/01]` (`EP 0x02 OUT Bulk 512B`, `0x81 IN Bulk 512B`, `0x83 IN Int 64B`)
  - **Config 2 (`iPod USB Interface`):** `IF#0 [01/01/00]`, `IF#1 [01/02/00]`, `IF#2 [03/00/00] HID`
  - **Config 3 (`PTP + Apple Mobile Device` — AKTİF):** `IF#0 [06/01/01] PTP` + `IF#1 [FF/FE/02] Apple USB Multiplexor` (`EP 0x04 OUT Bulk 512B`, `0x85 IN Bulk 512B`)
  - **Config 4 (`PTP + Apple Mobile Device + Apple USB Ethernet`):** `IF#0 PTP` + `IF#1 usbmuxd` + `IF#2 [FF/FD/01] AppleUSBEthernet` (`EP 0x86 IN Bulk 512B`, `0x05 OUT Bulk 512B`)
- **Windows PnP Sürücü Bağlantıları:**
  - Parent: `usbccgp` (`Apple Mobile Device USB Composite Device`)
  - `MI_00`: `WUDFWpdMtp` (`Apple iPad`)
  - `MI_01`: **`WINUSB`** (`Apple Mobile Device USB Device`)
- **Bulgular & Sonraki Adım:**
  1. `Config 5` (CDC NCM `02/0D/00`) varsayılan enumeration'da yok; Apple vendor kontrol transferi (`GET_MODE 0x45` / `SET_MODE 0x52`, `wIndex=3`) ile açılması gerekiyor.
  2. `MI_01` varsayılan Apple sürücüsünde `{WUDFRd, AppleKmdfFilter}` üst filtrelerine sahip olduğundan ham WinUSB açılışını `err=50` ile reddediyor; temiz Microsoft `WinUSB` sürücüsüyle `GET_MODE (0x45)` doğrudan okunabildi (`03030300`).

### Deney #2 — `SET_MODE (0x52, mode=3)` ile Config 5 (`05030300`) Canlı Açılışı
- **Tarih:** 2026-12-29
- **Tetikleme:** `python tools/usb_mode.py --set-mode 3` → `bmRequestType=0xC0, bRequest=0x52, wValue=0, wIndex=3` → Yanıt `0x00`
- **Sonuç:** iPad yeniden numaralandı ve **`Active Config: 5 / 5`** (`GET_MODE 0x45` = **`05030300`**) aktif oldu!
- **Config 5 Arayüz Haritası (A12Z 11"):**
  - `IF#0` `[06/01/01]` — `PTP` (`0x02 OUT`, `0x81 IN`, `0x83 Int`)
  - `IF#1` `[FF/FE/02]` — `Apple USB Multiplexor` (`0x04 OUT`, `0x85 IN`)
  - `IF#2` `[02/0D/00]` — `NCM Control #1` (`0x86 IN Interrupt 16B`) — **Tethering / Hotspot NCM**
  - `IF#3` `[0A/00/01]` — `NCM Data #1` (`alt=1`: `0x87 IN Bulk 512B`, `0x05 OUT Bulk 512B`)
  - **`IF#4` `[02/0D/00]` — `NCM Control #2`** *(Interrupt endpoint yok)* — **Sidecar / RDLink / RemoteXPC Özel NCM**
  - **`IF#5` `[0A/00/01]` — `NCM Data #2`** (`alt=1`: `0x88 IN Bulk 512B`, `0x06 OUT Bulk 512B`)
- **Kritik Windows Bulgusu (`UsbNcm` Neden `[Error]` Verdi?):**
  - Windows `usbccgp`, IAD (`0x0B`) olmadığı veya Apple özel CDC Union yapısından dolayı `MI_04` (`NCM Control`) ile `MI_05` (`NCM Data`) arayüzlerini ayrı alt aygıtlar olarak böldü.
  - Microsoft'un yerleşik `UsbNcm` sürücüsü yalnızca `MI_04` üstüne yüklendiği için `MI_05` veri uç noktalarını (`0x88 IN / 0x06 OUT`) göremedi ve `[Error]` durumuna düştü.
  - **Çözüm:** User-mode `WinUSB` ile `MI_04` (Control) + `MI_05` (Data `alt=1`) birlikte açılarak doğrudan `NTB-16` üzerinden IPv6 link-local + mDNS konuşulması doğrulandı.

### Deney #3 — User-Mode CDC-NCM (`NTB-16`) Üzerinden Canlı IPv6 Ping & mDNS Keşfi
- **Tarih:** 2026-12-29
- **Araç:** `python tools/ncm_mdns_probe.py --seconds 8` (harici paket ve çekirdek sürücüsü olmadan saf Python + WinUSB)
- **CDC-NCM Parametreleri (`GET_NTB_PARAMETERS` `0x80`):**
  - `bmNtbFormatsSupported = 0x0003` (hem **NTB-16** hem **NTB-32** destekli)
  - `dwNtbInMaxSize = 32764`, `dwNtbOutMaxSize = 32764` (32 KB jumbo NTB blokları)
  - `wNdpOutDivisor = 4`, `wNdpOutPayloadRemainder = 0`, `wNdpOutAlignment = 4`
  - `CDC Ethernet Networking`: `wMaxSegmentSize = 16014` byte (jumbo Ethernet çerçevesi)
- **Canlı IPv6 & NDP Sonucu:**
  - Host → iPad Router Solicitation & All-Nodes Echo Request (`ff02::1`) gönderildi.
  - iPad `ICMPv6 Type 135` (Neighbor Solicitation) gönderdi → Host `ICMPv6 Type 136` (Neighbor Advertisement) yanıtladı → iPad **`ICMPv6 Type 129` (Echo Reply)** ile IPv6 link-local (`fe80::/64`) bağlantısını doğruladı.
- **Canlı Yakalanan iPad mDNS Servisleri (`MI_04` + `MI_05`):**
  - `_device-info._tcp.local` → `model=J417AP`
  - `_companion-link._tcp.local` → Rapport TCP portu (ör. `49158`), `rpVr=715.2`, `rpFl=0x10000`, `rpMac=1`, `rpBA`, `rpAD`, `rpHN`
  - `_remoted._tcp.local` (`ncm._remoted._tcp.local`) → Remote Service Discovery (RSD / CoreDevice) TCP portu (ör. `58749`)
- **Önemli Gözlem:**
  - `MI_04/05` üzerinde doğrudan **`_companion-link._tcp` (`rpVr=715.2`)** ve **`_remoted._tcp`** aktif!
  - `_rdlink._tcp` servisinin başlangıçta yayınlanmamış olması, Sidecar'ın ya doğrudan **`_companion-link._tcp`** (Rapport TCP portu) üzerinden başlatıldığını ya da `_remoted._tcp` (RSD) / Pair-Verify sonrası tetiklendiğini gösteriyor.

### Deney #4 — User-Mode TCP/IPv6 Üzerinden Canlı `_remoted._tcp` (RSD) & `_companion-link._tcp` (Rapport) Probu
- **Tarih:** 2026-12-29
- **Araç:** `python tools/ncm_tcp_probe.py` (saf Python user-space TCP/IPv6 + HTTP/2 + OPACK/TLV8)
- **Sonuçlar:**
  1. **`_remoted._tcp` (RSD — HTTP/2 + RemoteXPC):**
     - User-mode TCP 3-way handshake (`SYN → SYN-ACK → ACK`) başarılı.
     - HTTP/2 `PRI` + `SETTINGS` + Stream 1/3 XPC el sıkışmasına iPad **147 byte** geçerli HTTP/2 + RemoteXPC ACK yanıtı döndü (RSD servis manifestosu için sonraki RemoteXPC check-in akışı incelenecek).
  2. **`_companion-link._tcp` (Rapport `rpVr=715.2` — Port `49158`):**
     - **OPACK + TLV8 çerçeveleme %100 doğrulandı!**
     - **`PS_Start (0x03)` (Pair-Setup M1 — `Method=0, State=1`)** gönderildiğinde iPad **`0x04` (`PS_Next`, 417 byte)** döndü:
       - `kTLVType_State = 0x02` (**M2 — Pair-Setup kabul edildi!**)
       - `kTLVType_Salt` (16 byte)
       - `kTLVType_PublicKey` (384 byte **SRP-6a 3072-bit** sunucu açık anahtarı `B`)
     - **`PV_Start (0x05)` (Pair-Verify M1 — rastgele 32B anahtar)** gönderildiğinde iPad **`0x06` (`PV_Next`, 12 byte)** döndü:
       - `kTLVType_Error = 0x01`, `kTLVType_State = 0x02` (çerçeve ayrıştırıldı, kimlik/bayrak doğrulaması bekleniyor).
- **Canlı Doğrulama (`--hold-ps 7`):**
  - `PS_Start (0x03)` sonrası TCP bağlantısı 7 saniye açık tutuldu; iPad 417 byte SRP-6a M2 yanıtı döndü ancak **ekranda kullanıcıya PIN penceresi göstermedi** (Apple TV'den farklı olarak iPadOS `rapportd`, harici PIN ile sıfırdan Pair-Setup açmıyor; eşleşme iCloud/yerel Rapport kimliği üzerinden `Pair-Verify` ile yürüyor).
- **Sonraki Adım:**
  - Faz 2 (macOS VM statik `SidecarCore` / `Rapport` / `Dinit` / 120Hz / HEVC 10-bit / `HIDRelay` protokol sözlüğü) veya Faz 3 (Windows `IddCx` + RTX 4060 NVENC Zero-Copy motoru).

### Deney #5 — RTX 4060 Laptop GPU Zero-Copy D3D11 + Direct NVENC Benchmark (`2388×1668`)
- **Tarih:** 2026-12-31
- **Donanım:** `NVIDIA GeForce RTX 4060 Laptop GPU` (Driver `621.47`, `nvEncodeAPI64.dll`), Windows 11 x64, `MSVC 14.44` C++20 (`/O2 /W4`)
- **Pipeline:** VRAM `BGRA8` → HLSL Compute Shader (`BT.709 BGRA→NV12`) → `NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX` (sıfır CPU kopyası, `NV_ENC_PRESET_P1`, `ULTRA_LOW_LATENCY`, B-frame=0, Periodic Intra-Refresh, sıkı CBR VBV)
- **Canlı Ölçüm Sonuçları (`build/nvenc_bench.exe`):**

| Profil (`2388×1668`) | Kare Bütçesi | Avg Toplam | p95 | p99 | Max | Gerçek Bitrate | Ort. Kare Boyutu | Sonuç |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **H.264 60Hz (35 Mbps)** | `16.67 ms` | **`2.94 ms`** | `3.34 ms` | `3.86 ms` | `4.11 ms` | `34.48 Mbps` | `70 KB` | **PASS** |
| **HEVC 60Hz (35 Mbps)** | `16.67 ms` | **`2.81 ms`** | `3.60 ms` | `4.60 ms` | `5.30 ms` | `34.47 Mbps` | `70 KB` | **PASS** |
| **HEVC 120Hz (65 Mbps)** | `8.33 ms` | **`2.74 ms`** | `4.25 ms` | `6.32 ms` | `7.72 ms` | `64.34 Mbps` | `65 KB` | **PASS** |

- **Mühendislik Çıkarımı:**
  - `2388×1668 @ 120Hz HEVC 65 Mbps` profilinde 240 ardışık karenin tamamı (`max = 7.72 ms < 8.33 ms`) sıfır kare düşüşüyle kodlandı; ortalama **`2.74 ms`**!
  - Ortalama `65 KB/kare` boyutu, iPad Pro A12Z’nin **32 KB jumbo CDC-NCM (`NTB-16`)** bloğuna yalnızca **2–3 USB paketinde** sığar.

### Deney #6 — Tam Uçtan Uca Host Hattı & 10/10 Kriptografi/Protokol Doğrulaması
- **Tarih:** 2026-12-31
- **Derleme:** `CMake + Ninja + MSVC 19.44` (`/std:c++20 /O2 /W4` — sıfır uyarı, 5 yürütülebilir hedef: `core_tests`, `nvenc_bench`, `live_pipeline_bench`, `ncm_probe_cpp`, `sidecar_host`)
- **`core_tests.exe` (10/10 PASS):**
  - `TLV8` (384B SRP parçalama), `OPACK` + `Rapport` (Deney #4 canlı iPad baytlarıyla eşleşme), `bplist00` (`Dinit` `vcMediaStreamFramerate=120`, `HEVC`, `enable10BitP3`), tam **`Pair-Verify (M1–M4)`** (Monocypher 4.0.2 X25519 + RFC 8032 Ed25519 + HKDF-SHA512 + **RFC 8439 IETF ChaCha20-Poly1305** `E_OPACK` + 1-bit bozulma reddi), **Windows DPAPI** kimlik kasası, **RFC 3711 SRTP** (`AES-128-CTR + HMAC-SHA1-80`), çoklu datagram **`NTB-16`**, user-space **IPv6/UDP/mDNS**, **`HIDRelay`** (Apple Pencil 2 + Multi-Touch) ve canlı RTX 4060 **120Hz NVENC → RTP → SRTP → Unprotect → NAL** kayıpsız döngüsü.
- **`live_pipeline_bench.exe` Canlı Ölçümü (`2388×1668 @ 120Hz HEVC 65 Mbps`):**
  - Masaüstü ekranı (`1920×1080`, AMD Radeon iGPU Optimus köprüsü): Capture `6.64 ms` *(UMDF 2 `IddCx` doğrudan RTX 4060’a bağlandığında `< 0.15 ms` zero-copy olur)*
  - **Bilinear GPU Ölçekleme (`1920×1080 → 2388×1668 NV12`) + RTX 4060 NVENC:** **`2.54 ms`**
  - **RFC 7798 RTP (15 KB Jumbo) + RFC 3711 SRTP + UDP/IPv6 + `NTB-16` Batch:** **`0.16 ms`** (`160 µs`!)
  - **Toplam Encode + Kripto + Ağ + USB Çerçeveleme:** **`2.70 ms`** (120Hz `8.33 ms` bütçesinin ~3 kat altında!)
  - **USB Çıktısı:** Ortalama **`1.90` NTB bloğu/kare** (`37 KB/kare`)
- **`sidecar_host.exe --status` Canlı Donanım Doğrulaması:**
  - RTX 4060 D3D11 + Direct NVENC 120Hz HEVC ✅
  - DXGI Desktop Duplication ✅
  - Windows Ink Synthetic `PT_PEN` (Apple Pencil 2) + `PT_TOUCH` (10 parmak) yönetici yetkisi gerekmeden canlı başlatıldı ✅
