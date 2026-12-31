# UMDF 2 IddCx Virtual Monitor Driver (`driver/`)

Bu klasör, Windows 11'de gerçek bir ikinci ekran olarak **iPad Pro 11" (A12Z — `2388×1668 @ 60Hz & 120Hz`)** oluşturan ve GPU swap-chain'ini zero-copy olarak `core/video/d3d11_converter` + `nvenc_encoder` hattına aktaran **UMDF 2 Indirect Display Driver (`IddCx`)** sürücüsünün iskeletini içerir.

## Derleme Gereksinimleri
1. **Visual Studio 2022 Build Tools** (C++ VCTools — kurulu)
2. **Windows 11 WDK `10.0.26100.0`** (`IddCx.h`, `wdf.h` için — `winget install Microsoft.WindowsWDK.10.0.26100`)
3. Geliştirme/test kurulumu için Windows Test-Signing (`bcdedit /set testsigning on`) ve yerel test sertifikası (`signtool`).

## Tasarım Özellikleri
- **User-Mode Driver (UMDF 2):** Çekirdek çökmesi (BSOD) riski yoktur.
- **Desteklenen Modlar:**
  - `2388×1668 @ 60Hz` (Native Sidecar kararlı temel — 2x Retina `1194×834` mantıksal)
  - `2388×1668 @ 120Hz` (ProMotion 120Hz hedef modu)
  - `2732×2048 @ 60Hz` (iPad Pro 12.9" desteği)
- **Zero-Copy Paylaşım:** `IddCxSwapChainReleaseAndAcquireBuffer` ile alınan `ID3D11Texture2D` yüzeyi doğrudan GPU VRAM'de paylaşılır (`DXGI_SHARED_RESOURCE`) ve `IddCxSwapChainGetDirtyRects` ile durağan karelerde sıfır encode yükü üretir.
