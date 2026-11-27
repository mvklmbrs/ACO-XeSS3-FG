# ACO-XeSS3-FG — Standalone Intel XeSS 3 (SR + XeLL + XeSS-FG) Mod for *Assassin's Creed Odyssey*

**Language:** [English](#english) | [Русский](#русский)

---

## English

**Version:** `1.2.0`  
A standalone, native C++20 `dinput8.dll` proxy mod that integrates **Intel XeSS Super Resolution (XeSS-SR)**, **Intel Xe Low Latency (XeLL)**, and **Intel XeSS Frame Generation / Multi-Frame Generation (2X / 3X / 4X)** directly into *Assassin's Creed Odyssey* (DirectX 11, v1.5.6) — with **no OptiScaler, no ReShade, and no external overlay dependencies**.

> **Note on AI-Assisted Development:** This project was developed with the assistance of AI coding tools under human direction, with render-pipeline analysis, iterative debugging, and full verification performed on real Intel Arc hardware and via the included automated GPU smoke-test suite.

---

### Features

- **Native DirectX 11 XeSS-SR (`libxess_dx11.dll`) + D3D12 Fallback (`libxess.dll`):**
  - Uses Intel's native DX11 XMX backend on Intel Arc GPUs for minimal CPU overhead and zero mid-frame D3D11↔D3D12 synchronization, with automatic fallback to D3D12 DP4a on non-Arc SM 6.4 GPUs (`Backend=auto`).
  - **True Upscale (`UICompositing` `t86` swap):** upscales lower internal render resolutions (e.g., `77.1%` / `1480x832` → `1920x1080` `UltraQualityPlus`) straight to full BackBuffer resolution while keeping HUD crisp.
  - **Responsive Pixel Mask (`t88`)**, **original TAA tile skip (`SkipGameTaa=1`)**, **automatic texture `MipLODBias` (`log2(GamePixelDensity)`)**, optional **RCAS sharpening (`[numthreads(16,8,1)]`)**, and optional early **`ACOdyssey.ini` `PixelDensity` patching** (with loader-lock-safe registry fallback for redirected `Documents` folders).
- **D3D12 Flip-Discard Proxy SwapChain (`IDXGISwapChain3`):**
  - Presents D3D11 game rendering through a 3-slot NT-shared transfer ring (`DXGI_SWAP_EFFECT_FLIP_DISCARD` + tearing/VRR support) with a single batched end-of-frame GPU fence sync.
  - Includes soft local VRAM reservation (`IDXGIAdapter3::SetVideoMemoryReservation`) and `D3D12_RESIDENCY_PRIORITY_HIGH` for transfer ring resources.
- **Intel XeLL (Xe Low Latency):**
  - Monotonic per-frame markers (`SIMULATION`, early `RENDERSUBMIT`, `PRESENT`) and GPU-queue latency reduction + accurate base-FPS pacing when XeSS-FG is active.
- **Intel XeSS Frame Generation / Multi-Frame Generation (2X / 3X / 4X):**
  - Live multiplier cycling (`OFF → 2X → 3X → 4X → OFF`) with `F8` press coalescing and safe GPU queue draining on transitions (`Multiplier=2` by default).
  - High-priority external D3D12 default heaps (with automatic SDK-heap fallback), persistent on-disk `ID3D12PipelineLibrary` PSO cache, zero-copy `RV_UNTIL_NEXT_PRESENT` tagging, and **World Map / Menu auto-pause** with hysteresis (`AutoPauseMenuDrawThreshold=230`).
- **UI Composition & Gamma-Matched HUD-less Pipeline (`GammaMatchPass`):**
  - Automatically probes AC Odyssey's live `UICompositing` gamma exponent (`cb6[0].x`) on the GPU and runs a fused 1-dispatch compute shader (`gamma_match.hlsl`) to match HUD-less color and premultiplied UI (`t85`) to the BackBuffer color space (`UiComposition=1`, `PassHudlessColor=1`) — eliminating brightness pulsing and HUD ghosting/halos.
  - Writes directly via UAV into idle NT-shared transfer slots (`fgDirectUav=1`), eliminating two full-screen `CopyResource` passes and ~16 MB VRAM, with automatic fallback to internal buffers + `CopyResource` if a driver rejects shared UAV/RTV.
- **Post-TAA `OutlineParams` Fix (`PreservePostTaaOverlays=1`):**
  - Detects enemy/animal wall-hack outline pixel shaders (`OutlineParams_DepthSource` + `OutlineParams_cbuffer`), redirects them onto a clean premultiplied-alpha overlay target, and composites them over XeSS-SR output in both True Upscale and NativeAA (0 ms cost when no outlines are active, plus safe fallback on invalid-jitter frames).
- **Lightweight Built-in OSD (`F10`):**
  - Pure D3D11 5×7 bitmap overlay rendered directly into the BackBuffer and UI layer (zero ImGui / DirectWrite overhead) showing live XeSS-SR backend/preset, XeSS-FG multiplier & menu-pause status, XeLL latency, base/output FPS, and resolution.
- **Low-Overhead Hooks & Windows 10/11 CPU Tweaks:**
  - Lock-free L1 shadow-buffer `Map`/`Unmap` redirect (zero Write-Combined PCIe reads) with split 128-byte/large TLS CB caches and protected cross-thread `TemporalAA_cbuffer` fallback, GPU `CopyResource` ring for camera constant buffers, thread-migration-safe lock-free shader tracking, P-core affinity pinning for render threads on hybrid Intel CPUs, PowerThrottling disable, MMCSS `"Games"` profile, and 0.5 ms timer resolution.
  - `LogLevel=off` by default (zero log files created on disk and zero hot-path telemetry overhead in release gameplay).

### Requirements

- **OS:** Windows 10 x64 (21H1 / build `19043` or later) or Windows 11 x64.
- **Game:** *Assassin's Creed Odyssey* v1.5.6 (DirectX 11, Steam / Ubisoft Connect / Epic).
  - Use **Windowed** or **Borderless** display mode for `ProxySwapChain` and XeSS-FG (exclusive fullscreen disables ProxySwapChain / FG).
  - Set in-game **Anti-Aliasing** to **High** (`Off` disables the game's TemporalAA pass and prevents the mod from running, while `Low`, `Medium`, and `Adaptive` secretly downscale internal resolution on top of the mod's settings).
- **CPU:** 64-bit CPU with **AVX2** support (Intel 4th Gen Haswell / AMD Ryzen or newer).
- **GPU:**
  - **Intel Arc** discrete GPUs (Alchemist A-Series, Battlemage B-Series) and **Intel Core Ultra** Xe/Xe2 integrated GPUs with driver **`32.0.101.7029` or newer** — full support for native DX11 XeSS-SR (XMX), XeLL, and **XeSS-FG 2X / 3X / 4X Multi-Frame Generation**. *(Developed and verified on Intel Arc A730M.)*
  - **NVIDIA GeForce (RTX 20+ / GTX 16 / GTX 10, SM 6.4+)** and **AMD Radeon (RX 5000+, SM 6.4+)** — supported by Intel XeSS 3 SDK via automatic D3D12 DP4a fallback (XeSS-SR + up to **2X** XeSS-FG + XeLL while FG is active). *Note: not yet live-tested on non-Intel GPUs; community feedback is welcome.*
- **Runtime:** [Microsoft Visual C++ 2015–2022 Redistributable (x64, 14.40+)](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist).

### Installation

1. **Obtain the mod files:** build `dinput8.dll` from source (see below) or download a release archive containing `dinput8.dll` and `ACOdysseyXeSS3.ini`.
2. **Obtain the official Intel XeSS 3 SDK runtime DLLs:**
   Download the official [Intel XeSS SDK](https://github.com/intel/xess) release and copy the following x64 DLLs from its `bin/` directory:
   - `libxess.dll` (XeSS-SR D3D12 / cross-vendor runtime)
   - `libxess_dx11.dll` (XeSS-SR native DirectX 11 runtime for Intel Arc)
   - `libxell.dll` (Intel Xe Low Latency — required for XeSS-FG)
   - `libxess_fg.dll` (Intel XeSS Frame Generation / Multi-Frame Generation)
3. **Copy all files into your *Assassin's Creed Odyssey* game root folder** (the same directory as `ACOdyssey.exe`):
   ```text
   <Game Directory>/
   ├── ACOdyssey.exe
   ├── dinput8.dll
   ├── ACOdysseyXeSS3.ini
   ├── libxess.dll
   ├── libxess_dx11.dll
   ├── libxell.dll
   └── libxess_fg.dll
   ```
4. **Launch the game:**
   - Set display mode to **Borderless** (recommended).
   - Set **Anti-Aliasing** to **High** and turn **Motion Blur OFF** for best Frame Generation clarity.
   - By default, `GamePixelDensity=0.771` (`1480x832` → `1920x1080` `UltraQualityPlus`), `Multiplier=2` (`2X` FG), `UiComposition=1`, `PreservePostTaaOverlays=1`, `AutoPauseMenuDrawThreshold=230`, `CycleDebugView=0`, and `LogLevel=off` are enabled.
   - To diagnose issues, set `[General] LogLevel=info` in `ACOdysseyXeSS3.ini`; logs will be written to `ACOdysseyXeSS3.log` next to `ACOdyssey.exe`.

#### Recommended In-Game Settings & Resolution Presets

- **Why Anti-Aliasing must stay on High:** In *Assassin's Creed Odyssey*, `Low`, `Medium`, and `Adaptive` are not simply "lighter anti-aliasing" — they secretly lower the game's internal render resolution behind the scenes. If you combine them with this mod, the game shrinks the image twice, making textures noticeably softer than they should be. Keeping **Anti-Aliasing = High** avoids double downscaling while ensuring the TemporalAA pass stays active.
- **How texture sharpness (`MipBias`) works:** When a game renders at a lower internal resolution for upscaling, the engine defaults to loading lower-detail (softer) versions of textures. This mod fixes that automatically at startup (`MipBias=auto`), matching the texture-sharpness adjustment directly to `GamePixelDensity` in `ACOdysseyXeSS3.ini`. Because DirectX 11 locks texture sampler settings when the game starts, changing Anti-Aliasing or the Resolution Modifier slider inside the in-game menu will **not** update `MipBias` — textures may end up slightly softer, or start shimmering if you raise the in-game slider to `100%` on top of a lower `GamePixelDensity`.

Use the table below to pick your desired preset via `GamePixelDensity` in `ACOdysseyXeSS3.ini` (keeping in-game **Anti-Aliasing = High**):

| `GamePixelDensity` | XeSS-SR Preset | Internal Resolution (at 1080p) | Auto `MipBias` | Notes |
| :---: | --- | :---: | :---: | --- |
| `1.00` | `NativeAA` | `1920x1080` | `0.0` | Native resolution XeSS anti-aliasing |
| `0.771` | `UltraQualityPlus` | `1480x832` | `-0.375` | **Default** — best balance of sharpness and FPS |
| `0.67` | `UltraQuality` | `1286x724` | `-0.578` | Higher FPS with crisp detail |
| `0.59` | `Quality` | `1133x637` | `-0.761` | Strong performance boost |
| `0.50` | `Balanced` | `960x540` | `-1.000` | Maximum performance |

> **Using the in-game Resolution Modifier slider instead:** If you prefer to control resolution from inside the game menu, set `GamePixelDensity=0` in `ACOdysseyXeSS3.ini` and set `MipBias` manually to match your chosen in-game percentage (for example, `-0.38` for `80%`, `-0.58` for `70%`, or `0.0` for `100%`).

### Hotkeys

All hotkeys can be customized in `ACOdysseyXeSS3.ini` under `[Hotkeys]` and `[Overlay]` using Win32 virtual-key codes (`F9` is intentionally unused because it is Quick Load in *Assassin's Creed Odyssey*):

| Key | Default VK | Action |
| --- | :---: | --- |
| **`F6`** | `117` | Toggle **XeSS-SR** ON / OFF (live switch between XeSS-SR and original Game TAA) |
| **`F8`** | `119` | Cycle **XeSS-FG** multiplier (`OFF` → `2X` → `3X` → `4X` → `OFF`; capped at `2X` on non-Intel GPUs) |
| **`F10`** | `121` | Toggle built-in **OSD Overlay** ON / OFF |
| **`F11`** | `122` | Toggle **Intel XeLL** ON / OFF *(kept ON while XeSS-FG is active)* |

> **Diagnostic Debug Views:** The motion-vector / depth visualization hotkey (`CycleDebugView`) is disabled by default (`0`) for normal gameplay. Set `CycleDebugView=118` (`F7`) under `[Hotkeys]` in `ACOdysseyXeSS3.ini` to cycle diagnostic views (`Off` → `MotionVectors` → `DeviceDepth` → `LinearDepth` → `PackedAlphaAndFarMask` → `QuadSplit`). Any hotkey can be disabled by setting its value to `0`.

### Building from Source (Release x64)

#### Prerequisites
- **Visual Studio 2022** (v17.x) or **Visual Studio 2026** (v18.x) with the **Desktop development with C++** workload (MSVC x64 toolset).
- **Windows 10 / 11 SDK** (providing `fxc.exe` for compiling HLSL shaders into C headers at build time).
- **CMake 3.21+**.
- **Intel XeSS 3 SDK headers** in `third_party/xess_sdk/inc/` (included; if running GPU smoke tests, also place the official runtime DLLs into `third_party/xess_sdk/bin/`).

#### Configure & Build

```powershell
# Visual Studio 2022 (or replace with "Visual Studio 18 2026")
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release --parallel
```

> If multiple Visual Studio / BuildTools instances are installed, pass `-DCMAKE_GENERATOR_INSTANCE="C:/Program Files/Microsoft Visual Studio/..."` to pin the full IDE instance.

Build outputs:
- `build/bin/dinput8.dll` — Release x64 proxy DLL (`/GL /LTCG /Gw /arch:AVX2 /guard:cf`)
- `build/bin/ACOdysseyXeSS3.ini` — automatically synced copy of the default configuration
- `build/Release/*.exe` — unit and live-GPU smoke test suite:
  - `vtable-indices-test.exe` — compile-time verification of D3D11/DXGI vtable slot indices
  - `camera-math-test.exe` — Reversed-Z camera matrix reconstruction & precision test
  - `motion-depth-smoke.exe` — GPU motion/depth decode, RCAS `[numthreads(16,8,1)]`, and `PostTaaOverlayCompositor` test
  - `hook-resilience-smoke.exe` — end-to-end deferred TAA, True Upscale, `OutlineParams`, invalid-jitter fallback, cross-thread migration, `cb6`/`cb2` TLS cache isolation, and `LogLevel=off` test
  - `xess-bridge-smoke.exe` — native DX11 & D3D12 XeSS-SR backend and `OsdOverlay` test
  - `proxy-swapchain-smoke.exe` — 8-phase `D3D12ProxySwapChain` + XeLL + XeSS-FG 2X/3X/4X + direct-UAV `GammaMatchPass` + PSO cache + menu auto-pause test

### Credits & Acknowledgments

- **[Assassins-Creed-Odyssey-DLAA](https://github.com/SAOG0721/Assassins-Creed-Odyssey-DLAA)** by **[SAOG0721](https://github.com/SAOG0721)** — key reference for the *Assassin's Creed Odyssey* **AnvilNext 2.0** DirectX 11 render pipeline, including TemporalAA shader signatures and resource bindings, constant-buffer layouts (`cb2`/`cb4`/`cb6`), 12-bit packed per-pixel motion vector encoding, and D3D11↔D3D12 shared-resource interop.
- **[Intel XeSS 3 SDK](https://github.com/intel/xess)** — Intel Xe Super Sampling, Xe Low Latency, and XeSS Frame Generation SDK. Public headers (`third_party/xess_sdk/inc/`) are licensed under the MIT License (`third_party/xess_sdk/inc/MIT.txt`); official runtime DLLs (`libxess.dll`, `libxess_dx11.dll`, `libxell.dll`, `libxess_fg.dll`) are governed by the Intel Simplified Software License (`third_party/xess_sdk/LICENSE.txt`).
- **[MinHook](https://github.com/TsudaKageyu/minhook)** by Tsuda Kageyu (`third_party/minhook/`) — minimalist x86/x64 API hooking library, licensed under the BSD 2-Clause License (`third_party/minhook/LICENSE.txt`).

#### License & Disclaimer

- **ACO-XeSS3-FG** is licensed under the [MIT License](LICENSE).
- This is an independent, unofficial modification and is not affiliated with or endorsed by Ubisoft or Intel. All trademarks belong to their respective owners.

---

## Русский

**Версия:** `1.2.0`  
Автономный нативный C++20 прокси-мод `dinput8.dll`, напрямую интегрирующий **Intel XeSS Super Resolution (XeSS-SR)**, **Intel Xe Low Latency (XeLL)** и **Intel XeSS Frame Generation / Multi-Frame Generation (2X / 3X / 4X)** в *Assassin's Creed Odyssey* (DirectX 11, v1.5.6) — **без OptiScaler, ReShade и сторонних оверлеев**.

> **Примечание о разработке с помощью ИИ:** Проект разработан с помощью ИИ-инструментов программирования под руководством человека — с анализом рендер-пайплайна, итеративной отладкой и полной проверкой на реальном оборудовании Intel Arc и встроенном наборе автоматических GPU smoke-тестов.

---

### Возможности

- **Нативный DirectX 11 XeSS-SR (`libxess_dx11.dll`) + D3D12 Fallback (`libxess.dll`):**
  - Использует нативный DX11 XMX бэкенд Intel на видеокартах Intel Arc с минимальным CPU-оверхедом и без межкадровой синхронизации D3D11↔D3D12, а на сторонних GPU с SM 6.4 автоматически переключается на D3D12 DP4a (`Backend=auto`).
  - **Честный апскейл (`UICompositing`, подмена `t86`):** масштабирует сниженное внутреннее разрешение рендера (например, `77.1%` / `1480x832` → `1920x1080` `UltraQualityPlus`) напрямую в полное разрешение BackBuffer, сохраняя интерфейс идеально чётким.
  - **Responsive Pixel Mask (`t88`)**, **пропуск плиток штатного TAA (`SkipGameTaa=1`)**, **автоматическая поправка чёткости текстур `MipLODBias` (`log2(GamePixelDensity)`)**, опциональный **RCAS-шарпенинг (`[numthreads(16,8,1)]`)** и опциональный ранний патч **`PixelDensity` в `ACOdyssey.ini`** (с безопасным fallback через реестр при перенаправленной папке `Documents`).
- **D3D12 Flip-Discard Proxy SwapChain (`IDXGISwapChain3`):**
  - Выводит D3D11-рендер игры через 3-слотовый NT-shared transfer ring (`DXGI_SWAP_EFFECT_FLIP_DISCARD` + поддержка tearing/VRR) с одной батчевой синхронизацией GPU fence в конце кадра.
  - Поддерживает мягкое резервирование локальной VRAM (`IDXGIAdapter3::SetVideoMemoryReservation`) и `D3D12_RESIDENCY_PRIORITY_HIGH` для ресурсов transfer ring.
- **Intel XeLL (Xe Low Latency):**
  - Монотонные покадровые маркеры (`SIMULATION`, ранний `RENDERSUBMIT`, `PRESENT`), снижение задержки очереди GPU и точный пейсинг базового FPS при активном XeSS-FG.
- **Intel XeSS Frame Generation / Multi-Frame Generation (2X / 3X / 4X):**
  - Живое переключение множителя (`OFF → 2X → 3X → 4X → OFF`) по `F8` с коалесцингом нажатий и безопасным дренированием GPU-очереди при смене режима (`Multiplier=2` по умолчанию).
  - Внешние D3D12-кучи повышенного приоритета (с автоматическим откатом на кучи SDK), персистентный дисковый `ID3D12PipelineLibrary` PSO-кэш, zero-copy тегирование `RV_UNTIL_NEXT_PRESENT` и **автопауза в карте мира / меню** с гистерезисом (`AutoPauseMenuDrawThreshold=230`).
- **UI Composition и гамма-согласованный HUD-less пайплайн (`GammaMatchPass`):**
  - Автоматически считывает живую гамму `UICompositing` игры (`cb6[0].x`) на GPU и в одном объединённом compute-диспатче (`gamma_match.hlsl`) приводит HUD-less цвет и premultiplied UI (`t85`) к цветовому пространству BackBuffer (`UiComposition=1`, `PassHudlessColor=1`) — полностью убирая пульсацию яркости и ореолы/шлейфы вокруг HUD.
  - Пишет напрямую через UAV в свободные NT-shared слоты transfer ring (`fgDirectUav=1`), исключая два полноэкранных `CopyResource` и экономя ~16 МБ VRAM, с автоматическим откатом на внутренние буферы + `CopyResource`, если драйвер не поддерживает shared UAV/RTV.
- **Фикс пост-TAA контуров (`OutlineParams`, `PreservePostTaaOverlays=1`):**
  - Распознаёт пиксельные шейдеры контуров врагов/животных (`OutlineParams_DepthSource` + `OutlineParams_cbuffer`), перенаправляет их в отдельный premultiplied-alpha буфер и накладывает поверх вывода XeSS-SR как в True Upscale, так и в NativeAA (0 мс при отсутствии контуров + безопасный откат на кадрах с невалидным jitter).
- **Лёгкий встроенный OSD (`F10`):**
  - Чистый D3D11 5×7 bitmap-оверлей без ImGui и DirectWrite, отрисовываемый прямо в BackBuffer и UI-слой: отображает бэкенд/пресет XeSS-SR, множитель и статус паузы XeSS-FG, задержку XeLL, базовый/итоговый FPS и разрешение.
- **Низкооверхедные хуки и CPU-оптимизации Windows 10/11:**
  - Lock-free L1 shadow-buffer перенаправление `Map`/`Unmap` (ноль чтений из Write-Combined PCIe-памяти) с разделёнными 128-байтным/крупным TLS-кэшами CB и защищённым кросс-поточным fallback `TemporalAA_cbuffer`, GPU `CopyResource`-ринг для камерных константных буферов, потокобезопасное отслеживание шейдеров при миграции контекстов, привязка рендер-потоков к P-ядрам гибридных CPU Intel, отключение PowerThrottling, профиль MMCSS `"Games"` и системный таймер 0.5 мс.
  - `LogLevel=off` по умолчанию (файл лога не создаётся на диске, а горячая телеметрия полностью отключена в обычной игре).

### Требования

- **ОС:** Windows 10 x64 (21H1 / сборка `19043` или новее) либо Windows 11 x64.
- **Игра:** *Assassin's Creed Odyssey* v1.5.6 (DirectX 11, Steam / Ubisoft Connect / Epic).
  - Используйте режим экрана **Оконный (Windowed)** или **Без рамки (Borderless)** для работы `ProxySwapChain` и XeSS-FG (эксклюзивный полноэкранный режим отключает ProxySwapChain / FG).
  - Установите внутриигровое **Сглаживание (Anti-Aliasing)** на **Высокое (High)** (`Выкл` отключает игровой проход TemporalAA и мод не запустится, а режимы `Низкое`, `Среднее` и `Адаптивное` скрыто снижают внутреннее разрешение поверх настроек мода).
- **Процессор:** 64-битный CPU с поддержкой **AVX2** (Intel Core 4-го поколения Haswell / AMD Ryzen или новее).
- **Видеокарта:**
  - Дискретные GPU **Intel Arc** (Alchemist A-серии, Battlemage B-серии) и встроенная графика **Intel Core Ultra** Xe/Xe2 с драйвером **`32.0.101.7029` или новее** — полная поддержка нативного DX11 XeSS-SR (XMX), XeLL и **XeSS-FG 2X / 3X / 4X Multi-Frame Generation**. *(Разработано и проверено на Intel Arc A730M.)*
  - **NVIDIA GeForce (RTX 20+ / GTX 16 / GTX 10, SM 6.4+)** и **AMD Radeon (RX 5000+, SM 6.4+)** — поддерживаются через автоматический D3D12 DP4a fallback в Intel XeSS 3 SDK (XeSS-SR + до **2X** XeSS-FG + XeLL при активном FG). *Примечание: на не-Intel видеокартах живое тестирование пока не проводилось; отзывы сообщества приветствуются.*
- **Рантайм:** [Microsoft Visual C++ 2015–2022 Redistributable (x64, 14.40+)](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist).

### Установка

1. **Получите файлы мода:** соберите `dinput8.dll` из исходников (инструкция ниже) или скачайте релизный архив с `dinput8.dll` и `ACOdysseyXeSS3.ini`.
2. **Получите официальные рантайм-DLL Intel XeSS 3 SDK:**
   Скачайте официальный релиз [Intel XeSS SDK](https://github.com/intel/xess) и скопируйте следующие x64 DLL из его папки `bin/`:
   - `libxess.dll` (рантайм XeSS-SR для D3D12 / кросс-вендорный)
   - `libxess_dx11.dll` (нативный DirectX 11 рантайм XeSS-SR для Intel Arc)
   - `libxell.dll` (Intel Xe Low Latency — требуется для XeSS-FG)
   - `libxess_fg.dll` (Intel XeSS Frame Generation / Multi-Frame Generation)
3. **Скопируйте все файлы в корневую папку *Assassin's Creed Odyssey*** (рядом с `ACOdyssey.exe`):
   ```text
   <Папка игры>/
   ├── ACOdyssey.exe
   ├── dinput8.dll
   ├── ACOdysseyXeSS3.ini
   ├── libxess.dll
   ├── libxess_dx11.dll
   ├── libxell.dll
   └── libxess_fg.dll
   ```
4. **Запустите игру:**
   - Выберите режим экрана **Без рамки (Borderless)** (рекомендуется).
   - Выставьте **Сглаживание = Высокое (High)** и отключите **Размытие в движении (Motion Blur OFF)** для максимальной чёткости при генерации кадров.
   - По умолчанию включены `GamePixelDensity=0.771` (`1480x832` → `1920x1080` `UltraQualityPlus`), `Multiplier=2` (`2X` FG), `UiComposition=1`, `PreservePostTaaOverlays=1`, `AutoPauseMenuDrawThreshold=230`, `CycleDebugView=0` и `LogLevel=off`.
   - Для диагностики проблем установите `[General] LogLevel=info` в `ACOdysseyXeSS3.ini` — лог будет записываться в `ACOdysseyXeSS3.log` рядом с `ACOdyssey.exe`.

#### Рекомендуемые настройки в игре и пресеты разрешения

- **Почему сглаживание нужно оставить на Высоком (High):** В *Assassin's Creed Odyssey* режимы `Низкое (Low)`, `Среднее (Medium)` и `Адаптивное (Adaptive)` — это не просто «более лёгкое сглаживание», а скрытое снижение внутреннего разрешения игры. Если использовать их вместе с модом, игра сжимает картинку дважды, и текстуры получаются заметно мягче, чем должны быть. Значение **Высокое (High)** исключает двойное сжатие и гарантирует работу прохода TemporalAA.
- **Как работает чёткость текстур (`MipBias`):** Когда игра рендерится в сниженном разрешении для апскейла, движок по умолчанию загружает менее детальные (более мыльные) версии текстур. Мод автоматически исправляет это при запуске игры (`MipBias=auto`), подбирая поправку чёткости ровно под значение `GamePixelDensity` из `ACOdysseyXeSS3.ini`. Поскольку DirectX 11 фиксирует эти настройки текстур на старте, изменение сглаживания или ползунка разрешения внутри меню игры **не** обновит `MipBias` — текстуры станут либо чуть мягче, либо могут начать рябить при подъёме ползунка до `100%` поверх низкого `GamePixelDensity`.

Выберите нужный пресет через параметр `GamePixelDensity` в `ACOdysseyXeSS3.ini` (при **Сглаживании = Высокое / High** в игре):

| `GamePixelDensity` | Пресет XeSS-SR | Внутреннее разрешение (на 1080p) | Авто `MipBias` | Примечание |
| :---: | --- | :---: | :---: | --- |
| `1.00` | `NativeAA` | `1920x1080` | `0.0` | Сглаживание XeSS в нативном разрешении |
| `0.771` | `UltraQualityPlus` | `1480x832` | `-0.375` | **По умолчанию** — лучший баланс чёткости и FPS |
| `0.67` | `UltraQuality` | `1286x724` | `-0.578` | Выше FPS при высокой детализации |
| `0.59` | `Quality` | `1133x637` | `-0.761` | Заметный прирост производительности |
| `0.50` | `Balanced` | `960x540` | `-1.000` | Максимальная производительность |

> **Если вы хотите менять разрешение ползунком в игре:** Выставьте `GamePixelDensity=0` в `ACOdysseyXeSS3.ini` и укажите `MipBias` вручную под выбранный в меню игры процент (например, `-0.38` для `80%`, `-0.58` для `70%` или `0.0` для `100%`).

### Горячие клавиши

Все клавиши можно переназначить в `ACOdysseyXeSS3.ini` в секциях `[Hotkeys]` и `[Overlay]` с помощью Win32 virtual-key кодов (`F9` намеренно не используется, так как в *Assassin's Creed Odyssey* это быстрая загрузка):

| Клавиша | Код VK по умолчанию | Действие |
| --- | :---: | --- |
| **`F6`** | `117` | Переключить **XeSS-SR** ВКЛ / ВЫКЛ (живое сравнение XeSS-SR и штатного TAA игры) |
| **`F8`** | `119` | Переключить множитель **XeSS-FG** (`OFF` → `2X` → `3X` → `4X` → `OFF`; на не-Intel GPU ограничен `2X`) |
| **`F10`** | `121` | Показать / скрыть встроенный **OSD-оверлей** |
| **`F11`** | `122` | Переключить **Intel XeLL** ВКЛ / ВЫКЛ *(остаётся включённым, пока активен XeSS-FG)* |

> **Диагностическая визуализация:** Хоткей режимов отладочной визуализации векторов движения и глубины (`CycleDebugView`) по умолчанию отключён (`0`) для обычной игры. Укажите `CycleDebugView=118` (`F7`) в секции `[Hotkeys]` файла `ACOdysseyXeSS3.ini`, чтобы переключать режимы (`Off` → `MotionVectors` → `DeviceDepth` → `LinearDepth` → `PackedAlphaAndFarMask` → `QuadSplit`). Любую горячую клавишу можно отключить, прописав для неё значение `0`.

### Сборка из исходников (Release x64)

#### Необходимые инструменты
- **Visual Studio 2022** (v17.x) или **Visual Studio 2026** (v18.x) с компонентом **Разработка классических приложений на C++** (MSVC x64).
- **Windows 10 / 11 SDK** (содержит `fxc.exe` для компиляции HLSL-шейдеров в C-заголовки на этапе сборки).
- **CMake 3.21+**.
- **Заголовки Intel XeSS 3 SDK** в `third_party/xess_sdk/inc/` (уже включены в репозиторий; для запуска GPU smoke-тестов также положите официальные рантайм-DLL в `third_party/xess_sdk/bin/`).

#### Конфигурация и сборка

```powershell
# Visual Studio 2022 (или замените генератор на "Visual Studio 18 2026")
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release --parallel
```

> Если установлено несколько экземпляров Visual Studio / BuildTools, передайте `-DCMAKE_GENERATOR_INSTANCE="C:/Program Files/Microsoft Visual Studio/..."`, чтобы выбрать нужную IDE.

Артефакты сборки:
- `build/bin/dinput8.dll` — прокси-DLL Release x64 (`/GL /LTCG /Gw /arch:AVX2 /guard:cf`)
- `build/bin/ACOdysseyXeSS3.ini` — автоматически синхронизируемая копия конфигурации по умолчанию
- `build/Release/*.exe` — набор модульных и live-GPU smoke-тестов:
  - `vtable-indices-test.exe` — compile-time проверка индексов vtable D3D11/DXGI
  - `camera-math-test.exe` — тест точности Reversed-Z реконструкции матриц камеры
  - `motion-depth-smoke.exe` — GPU-тест декодирования MV/Depth, RCAS `[numthreads(16,8,1)]` и `PostTaaOverlayCompositor`
  - `hook-resilience-smoke.exe` — end-to-end тест deferred TAA, True Upscale, `OutlineParams`, отката при невалидном jitter, кросс-потоковой миграции, изоляции TLS-кэша `cb6`/`cb2` и `LogLevel=off`
  - `xess-bridge-smoke.exe` — тест нативного DX11 и D3D12 бэкендов XeSS-SR и `OsdOverlay`
  - `proxy-swapchain-smoke.exe` — 8-фазный тест `D3D12ProxySwapChain` + XeLL + XeSS-FG 2X/3X/4X + direct-UAV `GammaMatchPass` + PSO-кэш + автопауза в меню

### Благодарности и сторонние компоненты

- **[Assassins-Creed-Odyssey-DLAA](https://github.com/SAOG0721/Assassins-Creed-Odyssey-DLAA)** автора **[SAOG0721](https://github.com/SAOG0721)** — ключевой референс по DirectX 11 рендер-пайплайну движка **AnvilNext 2.0** в *Assassin's Creed Odyssey*, включая сигнатуры и привязки ресурсов прохода TemporalAA, раскладку константных буферов (`cb2`/`cb4`/`cb6`), 12-битную упаковку попиксельных векторов движения и паттерн D3D11↔D3D12 interop.
- **[Intel XeSS 3 SDK](https://github.com/intel/xess)** — SDK для Intel Xe Super Sampling, Xe Low Latency и XeSS Frame Generation. Публичные заголовки (`third_party/xess_sdk/inc/`) распространяются под лицензией MIT (`third_party/xess_sdk/inc/MIT.txt`); официальные рантайм-DLL (`libxess.dll`, `libxess_dx11.dll`, `libxell.dll`, `libxess_fg.dll`) — под Intel Simplified Software License (`third_party/xess_sdk/LICENSE.txt`).
- **[MinHook](https://github.com/TsudaKageyu/minhook)** автора Tsuda Kageyu (`third_party/minhook/`) — минималистичная библиотека API-перехватов x86/x64 под лицензией BSD 2-Clause (`third_party/minhook/LICENSE.txt`).

#### Лицензия и отказ от ответственности

- **ACO-XeSS3-FG** распространяется под лицензией [MIT License](LICENSE).
- Это независимая неофициальная модификация, не связанная с Ubisoft или Intel и не одобренная ими. Все товарные знаки принадлежат их законным владельцам.
