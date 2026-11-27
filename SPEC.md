# SPEC: Standalone Intel XeSS 3 (SR + XeLL + XeSS-FG) Mod for *Assassin's Creed Odyssey* (v1.2.0)

**Language:** [English](#english) | [Русский](#русский)

---

## English

### 1. Goal & Target Platform

A standalone, native C++20 modification (CMake + MSVC x64, `dinput8.dll` proxy) for ***Assassin's Creed Odyssey*** (DirectX 11, v1.5.6) with no OptiScaler, no ReShade, and no external overlay dependencies.

> **Note on AI-Assisted Development:** This project was developed with the assistance of AI coding tools under human direction, with render-pipeline diagnostics, iterative debugging, and verification performed on real Intel Arc hardware and via the included automated GPU smoke-test suite.

- **OS & CPU:** Windows 10 x64 (21H1 / build `19043`+) or Windows 11 x64; 64-bit CPU with **AVX2** support.
- **Target & Verified Platform:** Discrete **Intel Arc** GPUs (Alchemist / Battlemage) and integrated **Intel Core Ultra** Xe/Xe2 GPUs with driver `32.0.101.7029`+ — full support for native DX11 XeSS-SR (XMX), XeLL, and XeSS-FG 2X / 3X / 4X *(developed and verified on Intel Arc A730M)*.
- **Cross-Vendor Compatibility:** On NVIDIA and AMD GPUs with Shader Model 6.4+, XeSS-SR automatically falls back to D3D12 DP4a (`Backend=auto`) with up to 2X XeSS-FG supported by the Intel XeSS 3 SDK.

### 2. References & Third-Party Dependencies

- **[Assassins-Creed-Odyssey-DLAA](https://github.com/SAOG0721/Assassins-Creed-Odyssey-DLAA)** by **[SAOG0721](https://github.com/SAOG0721)** — reference for the **AnvilNext 2.0** render pipeline in *Assassin's Creed Odyssey*: TemporalAA pixel shader signatures and resource slots (`t80`–`t90`), constant-buffer layouts (`cb2` / `cb4` / `cb6`), 12-bit packed per-pixel motion vector encoding, and the D3D11↔D3D12 shared-resource + GPU fence interop pattern.
- **[Intel XeSS 3 SDK](https://github.com/intel/xess)** (`third_party/xess_sdk/inc/`) — official public headers (`xess.h`, `xess_d3d11.h`, `xess_d3d12.h`, `xell.h`, `xell_d3d12.h`, `xefg_swapchain.h`, `xefg_swapchain_d3d12.h`, `xefg_swapchain_debug.h`) and dynamically loaded runtimes (`libxess_dx11.dll`, `libxess.dll`, `libxell.dll`, `libxess_fg.dll`).
- **[MinHook](https://github.com/TsudaKageyu/minhook)** (`third_party/minhook/`, BSD 2-Clause License) — API hooking library for DXGI / Direct3D 11.

### 3. Current Architecture (v1.2.0)

#### 3.1. Entry Point & Low-Level Hooks (`dllmain.cpp`, `taa_hooks.cpp`)
- **`dinput8.dll` Proxy:** Transparent forwarding of system `dinput8.dll` exports with startup synchronization via `g_initReadyEvent` (`DirectInput8Create` waits up to 1500 ms for bootstrap completion, with an RAII signaler on all exit paths).
- **MinHook Detours:** `CreateDXGIFactory*`, `D3D11CreateDevice*`, `ID3D11Device` / `ID3D11DeviceContext` methods (`PSSetShader`, `Draw*`, `Map`/`Unmap`, `FinishCommandList`, `ExecuteCommandList`, `CreatePixelShader`, `CreateSamplerState`), and `IDXGISwapChain` (`Present`, `Present1`, `ResizeBuffers`, `SetFullscreenState`).
- **Low CPU Overhead & Thread Safety:**
  - Lock-free L1 shadow-buffer `Map`/`Unmap` redirection (zero Write-Combined PCIe reads), split into independent 128-byte (`cb6`, 32 sets × 4 ways) and large (`cb2`/`cb4`) TLS caches plus a dedicated cross-thread `TemporalAA_cbuffer` fallback validated by `cb6[1].xy` / `cb6[2].xy` (`FullResSize`/`LowResSize`), alongside a GPU `CopyResource` ring for camera constant buffers (`CpuTrackCameraCb2=0`).
  - Lock-free 16-slot active-shader tables (`TemporalAA`, `UICompositing`, `OutlineParams`) immune to worker thread migration; `g_pendingFrameCaptures` uses a fixed 16-slot array under a lightweight `std::mutex` with zero hot-path allocations.
  - Under the default release setting (`LogLevel=off`), log file creation, startup probes, SDK log callbacks, and hot-path `__rdtsc()` telemetry are completely disabled.

#### 3.2. Motion Vectors, Depth & Camera Math (`motion_depth_pass.cpp`, `camera_math.cpp`, `shaders/`)
- **MV & Depth Decode (`motion_depth_decode.hlsl`):** Unpacks 12-bit per-pixel motion vectors into `DXGI_FORMAT_R16G16_FLOAT` (`current → previous`) and converts linear depth to Reversed-Z device depth (`XESS_INIT_FLAG_INVERTED_DEPTH` / `XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH`). Defaults to raw (undilated) center motion (`MotionDilationMode=0`, fast `main_raw` path without LDS).
- **Camera Math (`camera_math.cpp`):** Double-precision `View` and `Projection` matrix reconstruction with `jitter` validation (`isfinite` and `|jitter| <= 0.5`).
- **Post-Processing & Outlines (`rcas_sharpen.hlsl`, `post_taa_composite.hlsl`):** Optional RCAS sharpening (`[numthreads(16,8,1)]`) and post-TAA enemy/animal outline preservation (`OutlineParams_DepthSource` + `OutlineParams_cbuffer`, `PreservePostTaaOverlays=1`) via redirection to a clean premultiplied-alpha overlay target composited over XeSS-SR output (0 ms cost when inactive, plus safe fallback on invalid-jitter frames).

#### 3.3. XeSS-SR Integration (`xess_sr_bridge.cpp`)
- **Backends (`Backend=auto`):** Prioritizes Intel's native DX11 backend (`libxess_dx11.dll`, XMX on Intel Arc, zero mid-frame D3D11↔D3D12 sync) with automatic fallback to D3D12 (`libxess.dll`, DP4a/XMX) on the same adapter LUID.
- **True Upscale & Image Quality:** Swaps `t86` inside `UICompositing` to upscale internal render resolution straight to BackBuffer resolution (e.g., `GamePixelDensity=0.771` → `1480×832` → `1920×1080` `UltraQualityPlus`), passes `ResponsivePixelMask` (`t88`), skips the 3 original TAA tile draws (`SkipGameTaa=1`), applies automatic texture `MipLODBias = log2(GamePixelDensity)`, and optionally patches `PixelDensity` in `ACOdyssey.ini` at early startup (with loader-lock-safe registry fallback for redirected `Documents` folders).

#### 3.4. D3D12 Proxy SwapChain, XeLL & XeSS-FG (`proxy_swapchain.cpp`, `xell_controller.cpp`, `xess_fg_controller.cpp`, `gamma_match_pass.cpp`)
- **D3D12 Proxy SwapChain (`IDXGISwapChain3`):** 3-slot NT-shared transfer ring (`DXGI_SWAP_EFFECT_FLIP_DISCARD` + `ALLOW_TEARING` in windowed/borderless mode), single batched end-of-frame fence synchronization (`ResetEvent` + `CompletedFence() >= targetFence` loop), `D3D12_RESIDENCY_PRIORITY_HIGH`, and soft local VRAM reservation (`IDXGIAdapter3::SetVideoMemoryReservation`).
- **Intel XeLL:** Monotonic `uint64_t frameId` shared across `xellSleep`, `xellAddMarkerData` (`SIMULATION`, early `RENDERSUBMIT`, `PRESENT`), and `xefgSwapChainSetPresentId`, linked to XeSS-FG via `xefgSwapChainSetLatencyReduction`.
- **Intel XeSS-FG / Multi-Frame Generation (2X / 3X / 4X):**
  - High-priority external D3D12 default heaps with automatic fallback to internal SDK heaps, persistent on-disk `ID3D12PipelineLibrary` PSO cache, and zero-copy `XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT` tagging (with `only_now` option for A/B testing).
  - Live multiplier cycling on `F8` (`OFF → 2X → 3X → 4X → OFF`, `Multiplier=2` by default) with press coalescing and safe GPU queue draining.
  - World Map / Menu auto-pause and XeLL FPS cap release driven by `DrawInstancedIndirect` frame counts with hysteresis (`AutoPauseMenuDrawThreshold=230`).
- **UI Composition & `GammaMatchPass` (`gamma_match.hlsl`, `cb_read_float.hlsl`):**
  - Automatic GPU probe of the live `UICompositing` gamma exponent (`cb6[0].x`) and a fused single-dispatch `main_pair` compute shader that brings HUD-less color and premultiplied UI (`t85`) into BackBuffer color space (`UiComposition=1`, `PassHudlessColor=1`).
  - Direct UAV output into idle NT-shared transfer ring slots (`fgDirectUav=1`, removing two full-screen `CopyResource` passes) with automatic fallback to internal buffers + `CopyResource` (and direct `CopyResource` bypass when `gamma == 1.0`).

#### 3.5. Built-in OSD, CPU Tweaks & Fail-Safe (`osd_overlay.cpp`, `cpu_tweaks.cpp`, `config.cpp`, `logger.cpp`)
- **Built-in OSD (`F10`):** Lightweight pure-D3D11 5×7 bitmap overlay with a 2-slot RTV cache and zero ImGui / DirectWrite overhead, rendered directly into the BackBuffer / UI layer.
- **CPU Tweaks:** Render-thread pinning to P-cores on hybrid Intel CPUs (`render-pcores`), `PowerThrottling` disable, `ABOVE_NORMAL` process priority, MMCSS `"Games"` profile, `500 µs` timer resolution (`NtSetTimerResolution` restored on shutdown), and soft `MinWorkingSetMB`.
- **Hotkeys & Fail-Safe:** Configured via `ACOdysseyXeSS3.ini`; defaults are `F6` (XeSS-SR), `F8` (cycle XeSS-FG `OFF/2X/3X/4X`), `F10` (OSD), `F11` (XeLL). The diagnostic MV/Depth debug visualization hotkey (`CycleDebugView`) is disabled by default (`0`) and can be enabled with `CycleDebugView=118` (`F7`). Any initialization or runtime error in XeSS-SR / XeLL / XeSS-FG triggers a clean fallback without crashing the game.

### 4. Implementation Status & Test Coverage

All 4 implementation stages are complete and verified in **v1.2.0**:
1. **Stage 1:** TemporalAA interception, MV/Depth decoding, camera reconstruction, and diagnostic MV/Depth visualization (enabled via `CycleDebugView=118`).
2. **Stage 2:** XeSS-SR integration (native DX11 + D3D12 fallback), True Upscale (`UICompositing`), `ResponsivePixelMask`, `SkipGameTaa`, `MipLODBias`, RCAS, and `OutlineParams` fix.
3. **Stage 3:** `D3D12ProxySwapChain` (3-slot NT-shared ring), Intel XeLL integration, built-in OSD (`F10`), and CPU Tweaks.
4. **Stage 4:** Intel XeSS-FG 2X/3X/4X integration, `GammaMatchPass` + UI Composition (with `fgDirectUav`), on-disk PSO cache, and World Map / Menu auto-pause.

**Automated Unit & Live-GPU Smoke Test Suite (`build/Release/*.exe`):**
- `vtable-indices-test.exe` — compile-time verification of D3D11/DXGI COM vtable slot indices.
- `camera-math-test.exe` — Reversed-Z `View`/`Projection` matrix reconstruction accuracy test.
- `motion-depth-smoke.exe` — GPU verification of MV/Depth decoding, RCAS, and `PostTaaOverlayCompositor`.
- `hook-resilience-smoke.exe` — end-to-end verification of deferred TAA, True Upscale, `OutlineParams`, invalid-jitter fallback, cross-thread migration, `cb6`/`cb2` TLS cache isolation, and `LogLevel=off`.
- `xess-bridge-smoke.exe` — native DX11 / D3D12 XeSS-SR backend and `OsdOverlay` test.
- `proxy-swapchain-smoke.exe` — 8-phase test of `D3D12ProxySwapChain`, XeLL, XeSS-FG 2X/3X/4X, direct-UAV `GammaMatchPass`, PSO cache, and menu auto-pause.

---

## Русский

### 1. Цель и целевая платформа

Автономный нативный C++20 мод (CMake + MSVC x64, прокси `dinput8.dll`) для ***Assassin's Creed Odyssey*** (DirectX 11, v1.5.6) без OptiScaler, ReShade и сторонних оверлеев.

> **Примечание о разработке с помощью ИИ:** Проект разработан с помощью ИИ-инструментов программирования под руководством человека; диагностика рендер-пайплайна, итеративная отладка и верификация выполнены на реальном оборудовании Intel Arc и встроенном наборе автоматических GPU smoke-тестов.

- **ОС и CPU:** Windows 10 x64 (21H1 / сборка `19043`+) или Windows 11 x64; 64-битный процессор с поддержкой **AVX2**.
- **Целевая и проверенная платформа:** дискретные GPU **Intel Arc** (Alchemist / Battlemage) и интегрированная графика **Intel Core Ultra** Xe/Xe2 с драйвером `32.0.101.7029`+ — полная поддержка нативного DX11 XeSS-SR (XMX), XeLL и XeSS-FG 2X / 3X / 4X *(разработано и проверено на Intel Arc A730M)*.
- **Кросс-вендорная совместимость:** на GPU NVIDIA и AMD с Shader Model 6.4+ предусмотрен автоматический fallback XeSS-SR на D3D12 DP4a (`Backend=auto`) и поддержка XeSS-FG до 2X средствами Intel XeSS 3 SDK.

### 2. Референсы и сторонние зависимости

- **[Assassins-Creed-Odyssey-DLAA](https://github.com/SAOG0721/Assassins-Creed-Odyssey-DLAA)** автора **[SAOG0721](https://github.com/SAOG0721)** — референс по рендер-пайплайну движка **AnvilNext 2.0** в *Assassin's Creed Odyssey*: сигнатуры и слоты ресурсов прохода TemporalAA (`t80`–`t90`), раскладка константных буферов (`cb2` / `cb4` / `cb6`), формат 12-битных упакованных попиксельных векторов движения и паттерн D3D11↔D3D12 interop с общими ресурсами и GPU fence.
- **[Intel XeSS 3 SDK](https://github.com/intel/xess)** (`third_party/xess_sdk/inc/`) — официальные заголовки (`xess.h`, `xess_d3d11.h`, `xess_d3d12.h`, `xell.h`, `xell_d3d12.h`, `xefg_swapchain.h`, `xefg_swapchain_d3d12.h`, `xefg_swapchain_debug.h`) и динамически загружаемые рантаймы (`libxess_dx11.dll`, `libxess.dll`, `libxell.dll`, `libxess_fg.dll`).
- **[MinHook](https://github.com/TsudaKageyu/minhook)** (`third_party/minhook/`, лицензия BSD 2-Clause) — библиотека API-перехватов для DXGI / Direct3D 11.

### 3. Актуальная архитектура (v1.2.0)

#### 3.1. Точка входа и низкоуровневые хуки (`dllmain.cpp`, `taa_hooks.cpp`)
- **Прокси `dinput8.dll`:** прозрачная проброска экспортов системного `dinput8.dll` + синхронизация старта через `g_initReadyEvent` (ожидание готовности `BootstrapModWorker` в `DirectInput8Create` с таймаутом 1500 мс и RAII-сигнализацией на всех путях выхода).
- **MinHook-перехваты:** `CreateDXGIFactory*`, `D3D11CreateDevice*`, методы `ID3D11Device` / `ID3D11DeviceContext` (`PSSetShader`, `Draw*`, `Map`/`Unmap`, `FinishCommandList`, `ExecuteCommandList`, `CreatePixelShader`, `CreateSamplerState`) и `IDXGISwapChain` (`Present`, `Present1`, `ResizeBuffers`, `SetFullscreenState`).
- **Низкий CPU-оверхед и потокобезопасность:**
  - Lock-free L1 shadow-buffer перенаправление `Map`/`Unmap` без чтения Write-Combined PCIe-памяти с разделёнными 128-байтным (`cb6`, 32 сета × 4 way) и крупным (`cb2`/`cb4`) TLS-кэшами плюс выделенный кросс-поточный fallback `TemporalAA_cbuffer` с валидацией по `cb6[1].xy` / `cb6[2].xy` (`FullResSize`/`LowResSize`), а также GPU `CopyResource`-ринг для камерных константных буферов (`CpuTrackCameraCb2=0`).
  - Lock-free 16-слотовые таблицы активных шейдеров (`TemporalAA`, `UICompositing`, `OutlineParams`), устойчивые к миграции контекстов между рабочими потоками; `g_pendingFrameCaptures` — фиксированный 16-слотовый буфер под лёгким `std::mutex` без аллокаций в горячем пути.
  - В релизной конфигурации (`LogLevel=off`) полностью отключены создание файла лога, стартовые пробы, SDK-колбэки и `__rdtsc()`-телеметрия в горячих хуках.

#### 3.2. Векторы движения, глубина и камера (`motion_depth_pass.cpp`, `camera_math.cpp`, `shaders/`)
- **Декодирование MV и глубины (`motion_depth_decode.hlsl`):** распаковка 12-битных упакованных попиксельных векторов движения в `DXGI_FORMAT_R16G16_FLOAT` (`current → previous`) и преобразование линейной глубины в Reversed-Z device depth (`XESS_INIT_FLAG_INVERTED_DEPTH` / `XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH`). По умолчанию используется сырой (недилатированный) центр пикселя (`MotionDilationMode=0`, быстрый путь `main_raw` без LDS).
- **Математика камеры (`camera_math.cpp`):** реконструкция матриц `View` и `Projection` в двойной точности (`double`) с валидацией `jitter` (`isfinite` и `|jitter| <= 0.5`).
- **Пост-обработка и контуры (`rcas_sharpen.hlsl`, `post_taa_composite.hlsl`):** опциональный RCAS (`[numthreads(16,8,1)]`) и сохранение пост-TAA контуров врагов/животных (`OutlineParams_DepthSource` + `OutlineParams_cbuffer`, `PreservePostTaaOverlays=1`) через редирект в чистый premultiplied-alpha буфер и композитинг поверх результата XeSS-SR (с нулевым оверхедом при отсутствии контуров и безопасным fallback при невалидном jitter).

#### 3.3. Интеграция XeSS-SR (`xess_sr_bridge.cpp`)
- **Бэкенды (`Backend=auto`):** приоритет нативного DX11 бэкенда (`libxess_dx11.dll`, XMX на Intel Arc, 0 межкадровой синхронизации D3D11↔D3D12) с автоматическим откатом на D3D12 (`libxess.dll`, DP4a/XMX) на том же LUID адаптера.
- **True Upscale и качество:** подмена `t86` в `UICompositing` для апскейла внутреннего разрешения рендера напрямую в разрешение BackBuffer (например, `GamePixelDensity=0.771` → `1480×832` → `1920×1080` `UltraQualityPlus`), поддержка `ResponsivePixelMask` (`t88`), пропуск 3 плиток штатного TAA (`SkipGameTaa=1`), автоматический `MipLODBias = log2(GamePixelDensity)` и ранний патч `PixelDensity` в `ACOdyssey.ini` (с безопасным fallback через реестр при перенаправленной папке `Documents`).

#### 3.4. D3D12 Proxy SwapChain, XeLL и XeSS-FG (`proxy_swapchain.cpp`, `xell_controller.cpp`, `xess_fg_controller.cpp`, `gamma_match_pass.cpp`)
- **D3D12 Proxy SwapChain (`IDXGISwapChain3`):** 3-слотовый NT-shared transfer ring (`DXGI_SWAP_EFFECT_FLIP_DISCARD` + `ALLOW_TEARING` в оконном/безрамочном режиме), единая батчевая синхронизация fence в конце кадра (`ResetEvent` + цикл проверки `CompletedFence() >= targetFence`), `D3D12_RESIDENCY_PRIORITY_HIGH` и мягкое резервирование VRAM (`IDXGIAdapter3::SetVideoMemoryReservation`).
- **Intel XeLL:** единый монотонный `uint64_t frameId` для `xellSleep`, `xellAddMarkerData` (`SIMULATION`, ранний `RENDERSUBMIT`, `PRESENT`) и `xefgSwapChainSetPresentId`, связанный с XeSS-FG через `xefgSwapChainSetLatencyReduction`.
- **Intel XeSS-FG / Multi-Frame Generation (2X / 3X / 4X):**
  - Внешние D3D12-кучи повышенного приоритета с автоматическим откатом на внутренние кучи SDK, персистентный дисковый `ID3D12PipelineLibrary` PSO-кэш, zero-copy тегирование `XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT` (с опцией `only_now` для A/B-тестов).
  - Живое переключение множителя по `F8` (`OFF → 2X → 3X → 4X → OFF`, `Multiplier=2` по умолчанию) с коалесцингом нажатий и безопасным дренированием GPU-очереди.
  - Автоматическая пауза FG и снятие лимита FPS XeLL в карте мира и меню по счётчику `DrawInstancedIndirect` с гистерезисом (`AutoPauseMenuDrawThreshold=230`).
- **UI Composition и `GammaMatchPass` (`gamma_match.hlsl`, `cb_read_float.hlsl`):**
  - Автоматический GPU-зонд гамма-коэффициента `UICompositing` (`cb6[0].x`) и объединённый 1-диспатч compute-шейдер `main_pair`, приводящий HUD-less цвет и premultiplied UI (`t85`) к цветовому пространству BackBuffer (`UiComposition=1`, `PassHudlessColor=1`).
  - Прямая запись через UAV в свободные NT-shared слоты transfer ring (`fgDirectUav=1`, без двух полноэкранных `CopyResource`) с автоматическим откатом на внутренние буферы + `CopyResource` (и прямым `CopyResource`-bypass при `gamma == 1.0`).

#### 3.5. Встроенный OSD, CPU Tweaks и fail-safe (`osd_overlay.cpp`, `cpu_tweaks.cpp`, `config.cpp`, `logger.cpp`)
- **Встроенный OSD (`F10`):** лёгкий D3D11 5×7 bitmap-оверлей без ImGui и DirectWrite (2-слотовый RTV-кэш, вывод прямо поверх BackBuffer / UI-слоя).
- **CPU Tweaks:** привязка рендер-потоков к P-ядрам гибридных CPU Intel (`render-pcores`), отключение `PowerThrottling`, приоритет `ABOVE_NORMAL`, профиль MMCSS `"Games"`, системный таймер `500 мкс` (`NtSetTimerResolution` с восстановлением при выходе) и мягкий `MinWorkingSetMB`.
- **Горячие клавиши и настройки:** `ACOdysseyXeSS3.ini`; по умолчанию `F6` (XeSS-SR), `F8` (цикл XeSS-FG `OFF/2X/3X/4X`), `F10` (OSD), `F11` (XeLL). Диагностическая визуализация MV/Depth (`CycleDebugView`) по умолчанию отключена (`0`) и при необходимости включается значением `CycleDebugView=118` (`F7`). При любой ошибке инициализации или исполнения XeSS-SR / XeLL / XeSS-FG выполняется безопасный откат без вылета игры.

### 4. Статус этапов и тестовое покрытие

Все 4 этапа спецификации реализованы и верифицированы в сборке **v1.2.0**:
1. **Этап 1:** перехват TemporalAA, декодирование MV/Depth, реконструкция камеры и диагностическая визуализация MV/Depth (включается через `CycleDebugView=118`).
2. **Этап 2:** интеграция XeSS-SR (нативный DX11 + D3D12 fallback), True Upscale (`UICompositing`), `ResponsivePixelMask`, `SkipGameTaa`, `MipLODBias`, RCAS и фикс `OutlineParams`.
3. **Этап 3:** `D3D12ProxySwapChain` (3-слотовый NT-shared ring), интеграция Intel XeLL, встроенный OSD (`F10`) и CPU Tweaks.
4. **Этап 4:** интеграция Intel XeSS-FG 2X/3X/4X, `GammaMatchPass` + UI Composition (с `fgDirectUav`), дисковый PSO-кэш и автопауза в карте/меню.

**Набор автоматических и live-GPU smoke-тестов (`build/Release/*.exe`):**
- `vtable-indices-test.exe` — compile-time проверка индексов vtable D3D11/DXGI.
- `camera-math-test.exe` — проверка Reversed-Z реконструкции `View`/`Projection`.
- `motion-depth-smoke.exe` — GPU-проверка декодирования MV/Depth, RCAS и `PostTaaOverlayCompositor`.
- `hook-resilience-smoke.exe` — end-to-end проверка deferred TAA, True Upscale, `OutlineParams`, invalid-jitter fallback, кросс-потоковой миграции, изоляции TLS-кэша `cb6`/`cb2` и `LogLevel=off`.
- `xess-bridge-smoke.exe` — проверка нативного DX11 / D3D12 XeSS-SR и `OsdOverlay`.
- `proxy-swapchain-smoke.exe` — 8-фазная проверка `D3D12ProxySwapChain`, XeLL, XeSS-FG 2X/3X/4X, direct-UAV `GammaMatchPass`, PSO-кэша и автопаузы в меню.
