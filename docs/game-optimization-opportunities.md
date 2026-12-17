# Каталог можливостей оптимізації Elite Dangerous: Odyssey для EDPE

- **Дата аудиту:** 2026-12-18
- **Базовий стан EDPE:** `v0.9.0` (гілка `master`, базовий коміт `2c5bf33`) `[VERIFIED: STATUS.md, git HEAD 2c5bf33]`
- **Цільова гра:** Elite Dangerous: Odyssey — 2D Direct3D 11 рендерер рушія Cobra Engine, гілка 4.5.x (підтверджені білди `337337`, `337574`, `337764`) `[VERIFIED: src/station_opt_hooks.h]`
- **Цільові платформи:** Windows 10/11 (нативний D3D11 + `D3D11↔D3D12` міст для FSR 4 / XeSS 3 / Frame Generation) та Linux / Proton (DXVK / `vkd3d-shader` / `vkd3d-proton`) `[VERIFIED: STATUS.md, docs/linux-proton-and-renderdoc-research.md]`
- **Пов'язані документи:** [PLAN.md](../PLAN.md), [STATUS.md](../STATUS.md), [elite_dangerous_optimization_roadmap.md](elite_dangerous_optimization_roadmap.md), [v0.8.2-optimizations.md](v0.8.2-optimizations.md), [renderdoc-pipeline-analysis.md](renderdoc-pipeline-analysis.md), [runtime_rva_resolver_design.md](runtime_rva_resolver_design.md), [phase-17-low-latency-framework-research.md](phase-17-low-latency-framework-research.md), [phase-18-nvidia-dlss-rr-research.md](phase-18-nvidia-dlss-rr-research.md), [phase-19-mod-compatibility-research.md](phase-19-mod-compatibility-research.md)

---

## 1. Overview & Evidence Legend

Цей документ є доказовим, пріоритизованим інженерним каталогом оптимізацій клієнтського рендерингу, CPU/GPU-пайплайну, пам'яті, culling та презентації кадрів **Elite Dangerous: Odyssey** через **EDPE (`dxgi.dll` proxy)**. Він повністю замінює початковий брейншторм від `2026-11-15`, синхронізує всі попередні ідентифікатори з [elite_dangerous_optimization_roadmap.md](elite_dangerous_optimization_roadmap.md) та додає результати глибокого аудиту кодової бази й пайплайну Cobra Engine.

### 1.1 Межі проєкту та архітектурні шари

Усі пропозиції обмежуються **суто клієнтським рендерингом і презентацією** (жодних змін ігрової логіки, фізики, мережевих пакетів або переваг, що порушують ToS). Кожна ідея класифікується за оптимальним шаром реалізації:

| Шар | Механізм в EDPE | Стійкість до патчів гри | Обов'язкові запобіжники |
| :--- | :--- | :--- | :--- |
| **`D3D11/DXGI`** | COM vtable-хуки `ID3D11Device` / `ID3D11DeviceContext` / `IDXGI*` із `dxgi.dll` (без проксі `d3d11.dll` для сумісності з EDHM/3Dmigoto) `[VERIFIED: src/d3d11_proxy.cpp, src/dxgi_proxy.cpp]` | Максимальна | Fail-open при помилці API/формату; байпас deferred-контекстів; валідація D3D11 Debug Layer |
| **`DXBC`** | Структурний аналіз / заміна байткоду шейдерів через `src/dxbc_fanout.h` + кеш `src/shader_cache.cpp` + оновлення хешів через `tools/remap_dxbc_hashes.py` `[VERIFIED: src/dxbc_fanout.h, tools/remap_dxbc_hashes.py]` | Середня (чутлива до перекомпіляції `.arc`) | Перевірка сигнатури входів/CB; fail-open на оригінальний шейдер; `python3 tests/check_linux_shaders.py` (`-O1`, `EDPE_NO_LDS=1`) |
| **`Cobra`** | Нативні inline-хуки у `EliteDangerous64.exe` (як у `src/cobra_camera_inject.h` та `src/station_opt_hooks.cpp`) `[VERIFIED: src/cobra_camera_inject.h, src/station_opt_hooks.cpp]` | Низька без резолвера; висока для хотфіксів після `edpe::rva_resolver` `[VERIFIED: docs/runtime_rva_resolver_design.md]` | Gate-first, пролог + witness-перевірка (`uniqueness == 1`), `SehFaultGuard`, перевірка в Ghidra через [tools/findedpeoffsets.java](../tools/findedpeoffsets.java) |

### 1.2 Легенда доказовості (Zero Hallucination Gate)

- **`[VERIFIED: <артефакт/шлях>]`** — підтверджено вихідним кодом EDPE, юніт-тестами, зафіксованим RenderDoc-захопленням (`menu.rdc`, `gameplay.rdc`, `edo(issue11).rdc`, `EDO1.rdc`, `EDO2.rdc`, `shipMotions-frame48383.rdc`) або логом профілювання в репозиторії.
- **`[INFERRED: <обґрунтування>]`** — логічно виведено зі специфікації D3D11/DXGI/DXVK/`vkd3d-proton` або підтвердженої будови пайплайну Cobra Engine.
- **`[HYPOTHESIS: потребує профілювання]`** — інженерна гіпотеза, яка вимагає емпіричної перевірки живим захопленням (PIX, RenderDoc, ETW/WPA, PresentMon, `DXVK_HUD` або Ghidra) перед проєктуванням чи реалізацією.

### 1.3 Легенда статусів

- **`IMPLEMENTED`** — реалізовано та верифіковано у поточній гілці `master`.
- **`IN_PROGRESS`** — дизайн-док або фазова специфікація затверджені й перебувають в активній дорожній карті (`Phase 17–19` або `Runtime .pdata RVA Resolver`).
- **`EXTENSIBLE`** — базова реалізація вже є в `master`, але існує підтверджений напрямок розширення.
- **`CANDIDATE`** — пріоритетна відкрита можливість із чітким механізмом, fail-open контрактом і протоколом верифікації (`Tier 1` / `Tier 2`).
- **`RESEARCH_GATE`** — перспективна ідея, що потребує попереднього профілювання або RE-дослідження перед ухваленням рішення `GO / NO-GO` (`Tier 3`).
- **`REJECTED`** — відхилено через негативний ROI, регресійну пастку, високий ризик поломки пайплайну або вихід за межі скоупу.

---

## 2. Master Priority Matrix

Єдина зведена матриця відкритих можливостей (`CANDIDATE` та `RESEARCH_GATE`). Вже реалізовані й активні фазові пункти (`PRES-01`, `PRES-02`, `PLAT-03`, `VIS-01`, `VIS-04`, `station_opt`, Waves 1–4) винесені в §3.

| ID | Назва | Домен | Ботлнек | Шар | Очікуваний ефект | Складність | Ризик | Win / Proton | Доказовість | Статус |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **`GPU-02`** | Розширена фільтрація надлишкових D3D11 state-біндів (`ContextShadowState`) | CPU / D3D11 | ~9 400+ API-викликів/кадр; CPU-валідація драйвера й DXVK | `D3D11` | Середній (CPU render thread; макс. під DXVK) `[HYPOTHESIS]` | Низька–Сер. | Низький | Win + Proton | `[VERIFIED]` (база) / `[HYPOTHESIS]` (% дублів) | `CANDIDATE` (Tier 1) |
| **`CPU-01`** | Оптимізація гарячих шляхів хуків EDPE на CPU-bound сценах поселень | CPU / D3D11 | Overhead `Map`/`Unmap` і draw-хуків EDPE при 2 500–5 000 draws | `D3D11` | Низький–Сер. (-0.10–0.25 мс CPU на важких сценах) `[HYPOTHESIS]` | Низька | Низький | Win + Proton | `[VERIFIED]` (`v0.8.2` профіль) / `[HYPOTHESIS]` (поселення) | `CANDIDATE` (Tier 1) |
| **`GPU-01`** | Спрощення важких проходів поселень і конкорсів (Bloom, SSAO, Shadow Filter, Spot-Shadow Scale) | GPU Shading | 30–50% падіння FPS у заживлених поселеннях Odyssey | `DXBC` + `D3D11` | Високий (`>= 30%` на цільових проходах `>= 0.5 мс`) `[HYPOTHESIS]` | Середня | Середній | Win + Proton | `[INFERRED]` / `[HYPOTHESIS]` | `CANDIDATE` (Tier 1) |
| **`PLAT-04`** | Діагностика DXVK vendor-spoof (FSR4→FSR3) + VRAM-бюджет (`PLAT-01`) + interop fallback (`PLAT-02`) | Linux / Proton | Тихий фолбек FSR 4 на AMD, 8 GB VRAM spill, shared-handle gaps | `DXGI` + `D3D11/12` | Високий на Linux/Proton (усунення спайків `> 100 мс` і фолбеку FSR4) `[HYPOTHESIS]` | Середня | Низький–Сер. | Proton-Only | `[VERIFIED]` (`gpu_vendor.h`) / `[HYPOTHESIS]` (матриця драйверів) | `CANDIDATE` (Tier 1) |
| **`VIS-02`** | Підвищення точності Pass 06 Directional Shadow Atlas (`R16_TYPELESS` → `R24G8`/`R32`) | GPU Shadows / Якість | 16-бітний shadow acne і мерехтіння каскадів (`3072×1024 D16`) | `D3D11` | Високий (якість тіней + стабільність темпорального апскейлу) `[INFERRED]` | Середня | Середній | Win + Proton | `[VERIFIED]` (layout) / `[HYPOTHESIS]` (bias parity) | `CANDIDATE` (Tier 1) |
| **`GPU-03`** | Темпоральна амортизація `Pass 28–29` (Env Probe / cubemap) і `Pass 25–26` (Radar) | Culling / GPU | Постійний або періодичний GPU-кошт `1024×1024` env probe та `512×512` радара | `D3D11` | Середній (згладжування 1% / 0.1% low, економія `>= 0.5 мс`) `[HYPOTHESIS]` | Середня | Середній | Win + Proton | `[VERIFIED]` (проходи) / `[HYPOTHESIS]` (мс, cadence і persistence) | `CANDIDATE` (Tier 2) |
| **`GPU-05`** | Динамічна амортизація дальнього каскаду тіней (`Pass 06` Cascade 2) | GPU Shadows / CPU | 386 draws/кадр у `Pass 06` (`3072×1024`), надлишкові оновлення далеких тіней | `D3D11` | Середній–Високий (зниження CPU+GPU витрат тіней поза ангаром) `[HYPOTHESIS]` | Середня–Вис. | Середній | Win + Proton | `[VERIFIED]` (`station_opt_draw_mask.h`) / `[HYPOTHESIS]` (split-cascade clear) | `CANDIDATE` (Tier 2) |
| **`MEM-01`** | Аудит і мітигація мікрофрізів `Create*` / `Map(READ)` / `UpdateSubresource*` (`GPU-04` + streaming) | Memory / Stutters | Спайки 15–60 мс при виході з суперкруїзу, підльоті до планет/поселень | `D3D11` | Середній–Високий (суттєве покращення 1% та 0.1% low) `[HYPOTHESIS]` | Середня–Вис. | Середній | Win + Proton | `[VERIFIED]` (хуки є) / `[HYPOTHESIS]` (розподіл stalls) | `CANDIDATE` (Tier 2) |
| **`FG-01`** | Зниження overhead і синхронізаційних затримок мосту `D3D11↔D3D12` (FG + D3D12 SR) | Presentation / Bridge | Resize `waitAllGpuIdle()`, `cpuWaitCount()`, ~175 мс FG-enable transient | `D3D11/12` | Середній (чистіший frame pacing у FG, менше VRAM-піків) `[INFERRED]` | Середня | Середній | Win + Proton | `[VERIFIED]` (`PLAN.md` §17.4) / `[HYPOTHESIS]` (живі заміри) | `CANDIDATE` (Tier 2) |
| **`GPU-06`** | Точковий DXBC-патчинг прозорого overdraw (`Pass 27`), туману/атмосфери та пост-ефектів | GPU Shading | Піксельний overdraw (дим, скло, частинки), raymarch атмосфери | `DXBC` | Середній–Високий на GPU-bound сценах (кільця, атмосфера, дим) `[HYPOTHESIS]` | Висока | Середній–Вис. | Win + Proton | `[VERIFIED]` (`Pass 27`) / `[HYPOTHESIS]` (GPU ms) | `CANDIDATE` (Tier 2) |
| **`CULL-01`** | Масштабування `edpe::station_opt` на Concourse, інтер'єри поселень Odyssey та планетарні бази | Scene Culling | Екстер'єрна геометрія та світло, що рендеряться за стінами інтер'єрів | `Cobra` | Дуже високий у Concourse та інтер'єрах поселень `[HYPOTHESIS]` | Висока | Високий | Win + Proton | `[VERIFIED]` (`station_opt`) / `[HYPOTHESIS]` (портали/зони) | `RESEARCH_GATE` (Tier 3) |
| **`CULL-02`** | Дослідження instancing / LOD-пайплайну астероїдних кілець та планетарного scatter | Scene Culling / GPU | Високий draw/shadow кошт дрібного scatter і LOD-popping у кільцях | `D3D11` / `Cobra` | Середній у RES-кільцях і на поверхнях планет `[HYPOTHESIS]` | Висока | Високий | Win + Proton | `[HYPOTHESIS]` | `RESEARCH_GATE` (Tier 3) |
| **`ENG-01`** | Живий Runtime Render-Scale без рестарту (обхід `0.5f` clamp) + DRS на базі `rva_resolver` | Engine / Upscaling | Жорстке обмеження `<SSAAMultiplier>` через перезапуск; неможливість DRS | `Cobra` + `D3D11` | Дуже високий (UX + динамічне утримання цільового FPS у поселеннях) `[INFERRED]` | Висока | Високий | Win + Proton | `[INFERRED]` (`dxgi_proxy.cpp`, `runtime_rva_resolver_design.md`) | `RESEARCH_GATE` (Tier 3) |
| **`MEM-02`** | Повний аудит VRAM-бюджету 8 GB GPU (Upscaler + FG + `UiLayer`) та пулінг/аліасинг буферів | Memory / VRAM | PCIe/WDDM/DXVK thrashing на 8 GB картах при комбінації Ultra + SR + FG | `D3D11/12` | Середній–Високий на 8 GB GPU (запобігання колапсу FPS) `[INFERRED]` | Середня | Низький–Сер. | Win + Proton | `[INFERRED]` (`v0.8.2-optimizations.md`) / `[HYPOTHESIS]` (повний перепис) | `RESEARCH_GATE` (Tier 3) |
| **`VIS-03`** | Виправлення шейдера ліній орбіт (AMD RDNA2/3 + аналітичний AA) | GPU Shading / Якість | Зламані/обрізані орбіти на AMD RDNA2/3, 1 px ступінчастість | `DXBC` | Середній (візуальна коректність у суперкруїзі) `[INFERRED]` | Середня | Низький–Сер. | Win + Proton | `[HYPOTHESIS]` (потрібен `gameplay_supercruise.rdc`) | `RESEARCH_GATE` (Tier 3) |
| **`PRES-03`** | Опційний 10-бітний SDR (`R10G10B10A2_UNORM`) swapchain поверх `PRES-01` | Presentation | 8-бітна квантизація на 10-бітних SDR-дисплеях навіть після дизерингу | `DXGI` + `D3D11` | Низький–Сер. (чистіші градієнти космосу/туманностей) `[INFERRED]` | Середня | Середній | Win-Only | `[INFERRED]` / `[HYPOTHESIS]` (`Tex#6879` + 2-bit alpha) | `RESEARCH_GATE` (Tier 3) |

---

## 3. Implemented & Active Baseline (Реєстр вже зробленого)

### 3.1 Таблиця відповідності `Legacy ID -> Current ID / Status`

Забезпечує 100% зворотну сумісність із попереднім брейнштормом `docs/game-optimization-opportunities.md` (`2026-11-15`) та усіма перехресними посиланнями в [PLAN.md](../PLAN.md), [STATUS.md](../STATUS.md), [elite_dangerous_optimization_roadmap.md](elite_dangerous_optimization_roadmap.md) і документах Фаз 17–19.

| Старий пункт / ID | Джерело | Новий ID / Розділ | Поточний статус | Підтвердження в репозиторії |
| :--- | :--- | :--- | :--- | :--- |
| *Shader hash replacement and simplification* | `game-optimization-opportunities.md` (2026-11-15) | `GPU-01`, `GPU-06`, `VIS-03` | `CANDIDATE` / `RESEARCH_GATE` | Частково закладено інфраструктуру: [src/dxbc_fanout.h](../src/dxbc_fanout.h), [tools/remap_dxbc_hashes.py](../tools/remap_dxbc_hashes.py), [src/flare_stab.h](../src/flare_stab.h) (`IMPLEMENTED`), [src/tonemap_dither.h](../src/tonemap_dither.h) (`IMPLEMENTED`) `[VERIFIED]` |
| *D3D11 state caching and redundant call filtering* | `game-optimization-opportunities.md` (2026-11-15) | `GPU-02` (state filter) + §8 (`Clear*` rejected) | `EXTENSIBLE` → `CANDIDATE` | `ContextShadowState` для `VSSetShader` + `OMSetDepthStencilState` вже реалізовано у Wave 4A ([src/context_state_shadow.h](../src/context_state_shadow.h)); фільтрація `Clear*` відхилена (§8) `[VERIFIED]` |
| *Resource and streaming optimization (`CreateTexture2D` / `UpdateSubresource` / `Map`)* | `game-optimization-opportunities.md` (2026-11-15) | `MEM-01` (включає `GPU-04`), `MEM-02` | `CANDIDATE` / `RESEARCH_GATE` | Власні EDPE-stalls усунуто в Waves 1–2 ([docs/v0.8.2-optimizations.md](v0.8.2-optimizations.md), [src/cb_map_bounce.h](../src/cb_map_bounce.h)); аудит ресурсів самої Cobra відкрито в `MEM-01` `[VERIFIED]` |
| *Geometry and draw call reduction (experimental)* | `game-optimization-opportunities.md` (2026-11-15) | `station_opt` (§3.2) + `CULL-01`, `CULL-02`, `GPU-05` + §8 | `IMPLEMENTED` (ангари) / `RESEARCH_GATE` (інше) | Реалізовано на рівні Cobra admission для ангарів ([src/station_opt.cpp](../src/station_opt.cpp)); евристичний culling на `DrawIndexed` відхилено (§8) `[VERIFIED]` |
| **`PRES-01`** | `elite_dangerous_optimization_roadmap.md` | §3.2 (Phase 17.1) | `IN_PROGRESS` | Спроєктовано в [docs/phase-17-low-latency-framework-research.md](phase-17-low-latency-framework-research.md) та [PLAN.md](../PLAN.md) §4 (Phase 17.1) `[VERIFIED]` |
| **`PRES-02`** | `elite_dangerous_optimization_roadmap.md` | §3.2 (Phase 17.3) | `IN_PROGRESS` | Спроєктовано в [docs/phase-17-low-latency-framework-research.md](phase-17-low-latency-framework-research.md) (`ILatencyBackend`, NVAPI Reflex + Anti-Lag 2 DX11) `[VERIFIED]` |
| **`PRES-03`** | `elite_dangerous_optimization_roadmap.md` | `PRES-03` (Tier 3) | `RESEARCH_GATE` | Потребує аудиту `Tex#6879` і 2-bit dest alpha після `PRES-01` `[VERIFIED: docs/elite_dangerous_optimization_roadmap.md]` |
| **`VIS-01`** | `elite_dangerous_optimization_roadmap.md` | §3.2 (`BloomDither`) | `IMPLEMENTED` / `EXTENSIBLE` | TPDF IGN дизеринг для FP16→8-bit bloom-resolve реалізовано в [src/tonemap_dither.h](../src/tonemap_dither.h) (`[Upscaler] BloomDither=1`); повний кросплатформенний пост-тонемап шлях (`HighPrecisionTonemapTarget=0|1` на `R16G16B16A16_FLOAT` + `OutputDither=1`, незалежний від Windows-only `PRES-03`) зафіксовано в [docs/elite_dangerous_optimization_roadmap.md](elite_dangerous_optimization_roadmap.md) `[VERIFIED: STATUS.md, src/tonemap_dither.h]` |
| **`VIS-02`** | `elite_dangerous_optimization_roadmap.md` | `VIS-02` (Tier 1) | `CANDIDATE` | Збережено як пріоритетний кандидат із capture-gate `[VERIFIED: docs/elite_dangerous_optimization_roadmap.md]` |
| **`VIS-03`** | `elite_dangerous_optimization_roadmap.md` | `VIS-03` (Tier 3) | `RESEARCH_GATE` | Очікує `gameplay_supercruise.rdc` `[VERIFIED: docs/elite_dangerous_optimization_roadmap.md]` |
| **`VIS-04`** | `elite_dangerous_optimization_roadmap.md` | §3.2 (Phase 19.2–19.3) | `IN_PROGRESS` | Спроєктовано в [docs/phase-19-mod-compatibility-research.md](phase-19-mod-compatibility-research.md) та [PLAN.md](../PLAN.md) §4 `[VERIFIED]` |
| **`GPU-01`** | `elite_dangerous_optimization_roadmap.md` | `GPU-01` (Tier 1) | `CANDIDATE` | Збережено як пріоритетний кандидат із PIX-гейтом `>= 0.5 мс` `[VERIFIED: docs/elite_dangerous_optimization_roadmap.md]` |
| **`GPU-02`** | `elite_dangerous_optimization_roadmap.md` | `GPU-02` (Tier 1) | `CANDIDATE` | Розширює вже наявний [src/context_state_shadow.h](../src/context_state_shadow.h) `[VERIFIED]` |
| **`GPU-03`** | `elite_dangerous_optimization_roadmap.md` | `GPU-03` (Tier 2) | `CANDIDATE` | Збережено як Tier 2 кандидат із перевіркою каденції граней cubemap (у т.ч. гіпотетичних періодичних спайків `[HYPOTHESIS]`) `[VERIFIED: docs/elite_dangerous_optimization_roadmap.md]` |
| **`GPU-04`** | `elite_dangerous_optimization_roadmap.md` | `MEM-01` (Tier 2) | `CANDIDATE` | Об'єднано з аудитом `Create*`-статерів у `MEM-01` (ID `GPU-04` збережено як псевдонім) `[VERIFIED]` |
| **`PLAT-01`** | `elite_dangerous_optimization_roadmap.md` | `PLAT-04` (Tier 1) | `CANDIDATE` | Консолідовано з DXVK vendor-spoof у `PLAT-04` (ID `PLAT-01` збережено як підпункт) `[VERIFIED]` |
| **`PLAT-02`** | `elite_dangerous_optimization_roadmap.md` | `PLAT-04` (Tier 1) | `CANDIDATE` | Консолідовано у `PLAT-04` (ID `PLAT-02` збережено як підпункт) `[VERIFIED]` |
| **`PLAT-03`** | `elite_dangerous_optimization_roadmap.md` | §3.2 (Phase 17.1) | `IN_PROGRESS` | Спроєктовано в [docs/phase-17-low-latency-framework-research.md](phase-17-low-latency-framework-research.md) та [PLAN.md](../PLAN.md) §4 `[VERIFIED]` |

### 3.2 Вже реалізована та активна інженерна база EDPE

| Підсистема | Статус | Короткий зміст і верифікований ефект | Файли в репозиторії |
| :--- | :--- | :--- | :--- |
| **Optimized Stations (`edpe::station_opt`)** | `IMPLEMENTED` / `EXTENSIBLE` | Lock-free відсікання екстер'єрної геометрії через 8 Cobra-хуків (`AdmissionStore`, `rigVeto`, `ProducerB[0..1]`, `PadReader[0..3]`, білди `337337/337574/337764`), пропуск D16 сонячних тіней (`OptimizedStationSunShadows`) у закритому ангарі та on-foot у sun-off Station Concourse, deferred sun lighting gate і read-only діагностика `ConcourseDiagState` / `ConcoursePrefixCensus` `[VERIFIED]` | [src/station_opt.cpp](../src/station_opt.cpp), [src/station_opt_hooks.h](../src/station_opt_hooks.h), [src/station_opt_draw_mask.h](../src/station_opt_draw_mask.h), [src/station_opt_core.h](../src/station_opt_core.h) |
| **EDPE Waves 1–4 (CPU/GPU/VRAM/Bridge)** | `IMPLEMENTED` | Знижено внутрішні витрати EDPE до ~0.34 мс CPU і ~0.30 мс GPU (без оцінки апскейлера) на 1440p; `ContextShadowState` (`VS`+`DS`), дисковий `ShaderCache`, precompiled FXC DXBC `MotionPass`, `UiBlurPass` zero-copy/scissor, `D3D11_USAGE_DYNAMIC` буфери, пакування TAA/DittoSR, єдиний спільний `ID3D12Device` + прямий запис `MotionPass` у shared UAV `[VERIFIED]` | [docs/v0.8.2-optimizations.md](v0.8.2-optimizations.md), [src/context_state_shadow.h](../src/context_state_shadow.h), [src/shader_cache.cpp](../src/shader_cache.cpp), [tools/compile_motion_shaders.py](../tools/compile_motion_shaders.py), [src/ui_blur_pass.cpp](../src/ui_blur_pass.cpp), [src/d3d12_bridge.cpp](../src/d3d12_bridge.cpp) |
| **Wine/Proton Hardening & Sampler/CB Pool** | `IMPLEMENTED` | `CbMapBounce` (8-слотовий RAM bounce для WC BAR `Map(WRITE_DISCARD)`), lock-free `SamplerBiasManager` (1024 слоти), `EDPE_NO_LDS=1`, `-O1` компіляція під Wine, `gpu_vendor.h` AMD spoof guard `[VERIFIED]` | [src/cb_map_bounce.h](../src/cb_map_bounce.h), [src/sampler_bias_manager.cpp](../src/sampler_bias_manager.cpp), [src/gpu_vendor.h](../src/gpu_vendor.h), [tests/check_linux_shaders.py](../tests/check_linux_shaders.py) |
| **Preserve Native UI, BloomDither & FlareStab** | `IMPLEMENTED` | 3-шаровий нативний `UiLayer`, лінійний `UiCompositePass`, стабілізація спалахів станцій (`flare_stab.h`), TPDF IGN дизеринг (`tonemap_dither.h`) `[VERIFIED]` | [src/ui_layer.cpp](../src/ui_layer.cpp), [src/ui_composite_pass.cpp](../src/ui_composite_pass.cpp), [src/flare_stab.h](../src/flare_stab.h), [src/tonemap_dither.h](../src/tonemap_dither.h) |
| **Phase 17 Low-Latency (`PRES-01`, `PRES-02`, `PLAT-03`)** | `IN_PROGRESS` | `FrameLimiter` і Streamline `sl.reflex` (під DLSS-G) вже працюють; `17.1`–`17.5` (`D3D11FlipModel`, `SetMaximumFrameLatency`, `LatencyManager`, NVAPI Reflex D3D11, Anti-Lag 2 DX11/DX12) спроєктовано `[VERIFIED]` | [src/frame_limiter.cpp](../src/frame_limiter.cpp), [docs/phase-17-low-latency-framework-research.md](phase-17-low-latency-framework-research.md) |
| **Phase 18 G-Buffer & DLSS-NR** | `IN_PROGRESS` | `18.1` DXBC-аудит `RTV0..3`, `18.2a` G-Buffer reactive/specular masking, `18.2b` Specular AA, `18.3` DLSS-NR; DLSS-RR відхилено `[VERIFIED]` | [docs/phase-18-nvidia-dlss-rr-research.md](phase-18-nvidia-dlss-rr-research.md) |
| **Phase 19 Mod Compat (`VIS-04`)** | `IN_PROGRESS` | `[Proxy] ChainDxgiDll` реалізовано; `ChainD3D11Dll`, `EdhmCompatMode` і структурний матчер `VIS-04` спроєктовано `[VERIFIED]` | [src/dxgi_proxy.cpp](../src/dxgi_proxy.cpp), [docs/phase-19-mod-compatibility-research.md](phase-19-mod-compatibility-research.md) |
| **Runtime `.pdata` RVA Resolver** | `IN_PROGRESS` | 4-рівнева резолюція всіх 9 Cobra-хуків (`Tier 0..3`) без оновлення EDPE після мінорних хотфіксів гри `[VERIFIED]` | [docs/runtime_rva_resolver_design.md](runtime_rva_resolver_design.md) |

---

## 4. Tier 1 — High ROI / Lower Risk (Пріоритетні кандидати)

### `GPU-02` — Розширена фільтрація надлишкових D3D11 state-object біндів (`ContextShadowState`)
- **Домен:** CPU & D3D11 API / State Overhead | **Шар:** `D3D11` | **Статус:** `CANDIDATE`
- **Доказовість:** `[VERIFIED: docs/renderdoc-pipeline-analysis.md, src/context_state_shadow.h]` (9 412 API-викликів/кадр у `gameplay.rdc`, базовий `ContextShadowState` для `VS`+`DS` уже працює) / `[HYPOTHESIS: потребує профілювання]` (частка дублікатів на `PS`/`RS`/`BS`/`PSSetSamplers`)
- **Ботлнек:** На CPU-bound сценах (поселення Odyssey, станції) та особливо під Linux/Proton (DXVK транслює D3D11 state-зміни у Vulkan pipeline/descriptor state) повторні ідентичні виклики `PSSetShader`, `RSSetState`, `OMSetBlendState` і `PSSetSamplers` створюють зайву роботу драйвера `[INFERRED: D3D11/DXVK state-validation модель]`.
- **Механізм:**
  1. **Крок 1 (профілювальний гейт):** додати в `src/context_census.cpp` лічильники `DEV=1` для частки дублікатів (`skipped / total`) по кожному слоту за 300 кадрів у Сцені B (поселення).
  2. **Крок 2 (вибіркова фільтрація):** для слотів із дублюванням `>= 15%` розширити [src/context_state_shadow.h](../src/context_state_shadow.h):
     - `OMSetBlendState`: ключ `(pBlendState, BlendFactor[4]` з нормалізацією `nullptr -> {1,1,1,1}`, `SampleMask)`;
     - `PSSetShader` / `VSSetShader`: байпас і інвалідація при `NumClassInstances > 0`;
     - `PSSetSamplers`: запуск **після** `SamplerBiasManager` (порівняння вже ремаплених вказівників на слотах `0..15`), щоб не пропустити оновлення `MipLODBias`;
     - `RSSetState`: запуск після можливої підміни RS у `VIS-02` з обов'язковою інвалідацією на вході/виході Pass 06;
     - Захист від ABA без `ComPtr`-циклів: не-власницькі вказівники + per-type `std::atomic<uint64_t>` епохи (`fetch_add(release)` у наявних `CreateVertexShader`/`CreatePixelShader`/`CreateSamplerState` та нових `CreateRasterizerState`/`CreateBlendState` хуках [src/d3d11_proxy.cpp](../src/d3d11_proxy.cpp)) + повна інвалідація на `ClearState`, `ExecuteCommandList(!Restore)`, `SwapDeviceContextState`, `Present`/`Present1` і після кожного внутрішнього проходу EDPE.
- **Сумісність із пайплайном EDPE:** Повна з DLSS/FSR/XeSS/DittoSR/TAAv2, `MotionPass`, Frame Generation (`D3D11↔D3D12` bridge) і `Preserve Native UI` за умови інвалідації після внутрішніх проходів EDPE.
- **Сумісність із платформами:** Windows (D3D11) та Linux/Proton (DXVK — найбільший відносний виграш). Deferred-контексти (`D3D11_DEVICE_CONTEXT_DEFERRED`) повністю пропускаються.
- **Fail-Open стратегія:** За замовчуванням вимкнено (`[GameOptimizations] StateFilter=0`); автоматично вимикається при виявленні сторонніх оверлеїв/чейнінгу (ReShade/RTSS), що можуть змінювати стан поза хуками EDPE.
- **Протокол верифікації:**
  - *Сцена:* Сцена B (заживлене поселення Odyssey, on-foot) + Сцена A (ангар/конкорс).
  - *Інструменти:* `EDPE PROFILE_SUB` ([src/context_census.cpp](../src/context_census.cpp)) + `ProfileZone` ([src/profiler.h](../src/profiler.h)), RenderDoc (FG Off — перевірка біт-ідентичності кадру), `DXVK_HUD=fps,frametimes,drawcalls`, ETW/WPA.
  - *Метрики:* `%` відфільтрованих state-викликів, CPU render-thread time (мс), 1% low.
  - *Критерій `GO / NO-GO`:* **GO**, якщо дублювання `>= 15%` хоча б на одному гарячому слоті, економія CPU `>= 0.15 мс` (Windows або DXVK), 0 помилок D3D11 Debug Layer і 0 візуальних відмінностей у RenderDoc. Інакше **NO-GO**.

---

### `CPU-01` — Оптимізація гарячих шляхів хуків EDPE на CPU-bound сценах поселень
- **Домен:** CPU & D3D11 API / State Overhead | **Шар:** `D3D11` | **Статус:** `CANDIDATE`
- **Доказовість:** `[VERIFIED: docs/v0.8.2-optimizations.md]` (замір після Waves 1–3: `map` med `0.147 мс`, `upscaleHook` med `0.145 мс`, `om` med `0.034 мс`, `draw` med `0.014 мс` при 1440p DLSS Performance) / `[HYPOTHESIS: потребує профілювання]` (масштабування overhead на сценах із 3 000–5 000+ draws/кадр та під Wine/DXVK)
- **Ботлнек:** `src/context_census.cpp` (~19 280 рядків) перехоплює `Map`/`Unmap`, `OMSetRenderTargets*`, `PSSetSamplers`, `VSSetShader`, `OMSetDepthStencilState`, `ClearDepthStencilView` і `Draw*` `[VERIFIED: src/context_census.cpp]`. У важких поселеннях Odyssey кількість `Map`/`Unmap` і `Draw*` зростає в рази, і навіть 50–100 нс зайвого бранчингу чи хеш-пошуку на виклик сумуються у 0.2–0.5 мс на головному render-потоці `[INFERRED: лінійне масштабування overhead хуків]`.
- **Механізм:**
  - Профілювання мікро-затримок кожного хуку через `EDPE PROFILE_SUB` (`SubZone::MapMiss`, `Unmap208`, `Unmap5376`, `OmRtvScan`, `DeferredCb0Vp`, `WeaponCapture` у [src/context_census.cpp](../src/context_census.cpp)) та `ProfileZone` (`MapUnmap`, `OMSetRenderTargets`, `DrawProbe` у [src/profiler.h](../src/profiler.h)), ETW/WPA sampling і мікробенчмарк `hookbench` (розробляється у гілці `feat/hookbench`).
  - Ранній O(1) вихід у `observedMap`/`observedUnmap` для буферів, чий розмір не відповідає цільовим CB (`5360`/`5376`/`208` байт і tracked dynamic CB) через lock-free перевірку кешу без зайвих перевірок контексту.
  - Швидкий шлях у `observedDraw*`: єдина бітова маска активних фаз кадру (`uint32_t activeDrawPhases`, relaxed load) замість кількох незалежних перевірок (`s_hud_mask_active_pass`, `motion_pair_active`, `station_opt`, `LoadingMeshReplacer`, `DeferredCb0ViewportJitterScope`), щоб поза 3D-вікном (`s_scene_window_closed_frame == cur`) і поза HUD-вікном хук робив один `test + jz` і негайно переходив на `origDraw`.
  - Пропуск перевірок `WeaponMotionTracker` до захоплення основного `DSV #2` в поточному кадрі.
- **Сумісність із пайплайном EDPE:** Нульовий вплив на поведінку Upscalers, `MotionPass`, FG і `Preserve Native UI` — це суто еквівалентна реорганізація fast-path перевірок.
- **Сумісність із платформами:** Windows (D3D11) та Linux/Proton (DXVK).
- **Fail-Open стратегія:** Усі fast-path біти скидаються на `Present`/`Present1`, `ClearState` і `ResizeBuffers`; збереження покриття тестами `context_state_shadow`, `vtable_hook` та `proxy_smoke`.
- **Протокол верифікації:**
  - *Сцена:* Сцена B (заживлене поселення Odyssey на CPU-обмеженій роздільності 720p/Performance) + синтетичний `hookbench` (гілка `feat/hookbench`).
  - *Інструменти:* `EDPE PROFILE_SUB`, ETW/WPA (CPU sampling), `ctest`.
  - *Метрики:* сумарний медіанний та p95 CPU-час хуків EDPE (`map + om + draw + wmCap + defVp`, мс/кадр).
  - *Критерій `GO / NO-GO`:* **GO**, якщо зниження CPU-часу хуків EDPE становить `>= 20%` (або `>= 0.10 мс` p95 у поселенні) без жодної регресії в `ctest` та HUD/MotionPass. Інакше **NO-GO**.

---

### `GPU-01` — Спрощення важких проходів поселень і конкорсів (Bloom, SSAO, Shadow Filter, Spot-Shadow Atlas Scale)
- **Домен:** GPU Shading, Lighting & Post-Processing | **Шар:** `DXBC` + `D3D11` | **Статус:** `CANDIDATE`
- **Доказовість:** `[VERIFIED: docs/renderdoc-pipeline-analysis.md]` (10-прохідна Kawase Bloom піраміда `Pass 36–45` `1280×720 → 80×45 → 1280×720`, SSAO `Pass 14–16` `160×90 → 640×360`, Shadow Filter `Pass 07–08` `1536×512 R16G16B16A16_UNORM`, Clustered Deferred Lighting `Pass 23–24`) / `[HYPOTHESIS: потребує профілювання]` (точний розподіл GPU мс у заживленому поселенні)
- **Ботлнек:** У заживлених наземних поселеннях Odyssey та конкорсах активуються 10–20+ локальних прожекторів із тінями, що в поєднанні з 10-прохідним Bloom, SSAO та фільтрацією тіней спричиняє падіння GPU FPS на 30–50% `[INFERRED: docs/elite_dangerous_optimization_roadmap.md §4.2]`.
- **Механізм (суворо без евристичного culling окремих `DrawIndexed`):**
  1. Заміряти точний GPU-час кожного проходу в Сцені B через Microsoft PIX (Windows) або `GpuProfileZone` / AMD RGP / Nsight (Linux).
  2. Для кожного проходу з базовим часом `>= 0.5 мс` (1440p Ultra, RTX 3060-клас) реалізувати незалежні opt-in опції під `[GameOptimizations]` (за замовчуванням `0`):
     - `FastBloom=1`: згортання 10-прохідного Kawase Bloom (`Pass 36–45`) у 6-прохідний dual-filter або пропуск найтоншого рівня `1280×720` зі збереженням контракту `Tex#44224` для Pass 52 Tonemap;
     - `FastSsao=1` / `FastShadowFilter=1`: спрощені compute-шейдери з меншою кількістю вибірок на `Pass 15–16` і `Pass 07–08` (сумісні з `vkd3d-shader`, `EDPE_NO_LDS=1`, `-O1`);
     - `SpotShadowAtlasScale=0.5`: рівномірне масштабування роздільності атласу точкових тіней на етапі `CreateTexture2D` (після перевірки, що створення відбувається після `CreateSwapChain`, відсутні колізії дескрипторів та `CopyResource`-несумісності) з пропорційним масштабуванням `RSSetViewports`/`RSSetScissorRects`.
- **Сумісність із пайплайном EDPE:**
  - *Upscalers / `MotionPass`:* Повна — `DSV #2`, `cb1` і G-Buffer не змінюються; `FastBloom` виконується після Pass 35.
  - *`Preserve Native UI`:* Критично зберегти формат і розмір виходу Bloom (`Tex#44224`) для Pass 52 Tonemap та re-issue в `UiLayer`.
  - *Frame Generation:* Повна (працює до `D3D11D3D12Bridge`).
- **Сумісність із платформами:** Windows + Linux/Proton (обов'язкова перевірка `python3 tests/check_linux_shaders.py --vkd3d`).
- **Fail-Open стратегія:** Усі шейдерні заміни валідують хеш + сигнатуру біндів і тихо відкочуються на ванільний шейдер із одноразовим попередженням у `edpe.log`. Для незмінюваного `SpotShadowAtlasScale` при виявленні невідповідності `CopyResource` — лог помилки й авто-вимкнення в `edpe.ini` на наступний запуск.
- **Протокол верифікації:**
  - *Сцена:* Сцена B (заживлене поселення Odyssey з увімкненими прожекторами, 1440p Ultra).
  - *Інструменти:* Microsoft PIX (Windows), `GpuProfileZone` / AMD RGP (Linux), RenderDoc (візуальне порівняння), `tests/check_linux_shaders.py`.
  - *Метрики:* GPU мс цільового проходу, сумарний GPU frametime, 1% low.
  - *Критерій `GO / NO-GO`:* **GO**, якщо цільовий прохід у базі `>= 0.5 мс` і оптимізація дає `>= 30%` скорочення його часу (або `>= 0.3 мс` чистої економії) без light-leaking, артефактів тонемапу або зламаного bloom зірок/HUD. Інакше **NO-GO**.

---

### `PLAT-04` — Комплексна оптимізація Linux/Proton: DXVK vendor-spoof (FSR4), VRAM-бюджет (`PLAT-01`) та Interop Fallback (`PLAT-02`)
- **Домен:** Linux / Proton (DXVK & `vkd3d-proton`) | **Шар:** `DXGI` + `D3D11/12` | **Статус:** `CANDIDATE`
- **Доказовість:** `[VERIFIED: src/gpu_vendor.h, docs/linux-proton-and-renderdoc-research.md]` (DXVK форсує NVIDIA vendor ID `0x10DE` / `0x1586` для `EliteDangerous64.exe`; відкриті прогалини `VK_KHR_external_memory_win32`) / `[HYPOTHESIS: потребує профілювання]` (поведінка Cobra при `QueryVideoMemoryInfo` та 8 GB VRAM over-commit)
- **Ботлнек:** Три взаємопов'язані проблеми на Linux/Proton:
  1. **Тихий фолбек FSR 4 → FSR 3 на AMD GPU:** вбудований профіль DXVK для `EliteDangerous64.exe` задає `dxgi.customVendorId=10de`, через що рантайм AMD FSR 4.1.1+ на Linux може не розпізнати RDNA3/4 і тихо впасти на FSR 3 `[INFERRED: src/gpu_vendor.h + польові звіти Proton]`.
  2. **VRAM over-commit (`PLAT-01`):** на 8 GB GPU під Proton сумарне споживання Cobra + DXVK + EDPE (FSR 4 / XeSS / FG) призводить до витіснення у системну RAM через PCIe і багаторазових пауз `> 100 мс` `[HYPOTHESIS: потребує профілювання]`.
  3. **Неуніфікований shared-handle interop (`PLAT-02`):** відмінності підтримки `VK_KHR_external_memory_win32` / `VK_KHR_external_semaphore_win32` між Mesa RADV, NVK і NVIDIA Linux драйверами `[VERIFIED: docs/linux-proton-and-renderdoc-research.md §4]`.
- **Механізм:**
  - **DXVK Vendor-Spoof Diagnostic:** під `isRunningUnderWine()` при виявленні AMD GPU через `classifyGpuVendor()` ([src/gpu_vendor.h](../src/gpu_vendor.h)) із підміненим `VendorId == 0x10DE` та вибраним FSR 4 — виводити чітку підказку в `F5` і `edpe.log` щодо `DXVK_CONFIG="dxgi.customVendorId=-1;dxgi.hideAmdGpu=False"`.
  - **VRAM-бюджет без обгортання `IDXGIAdapter*` (`PLAT-01`):** встановити прямі COM vtable-хуки (із TLS-захистом від реентрантності для власних запитів EDPE) на реальні `IDXGIAdapter*` (`GetDesc*`, `QueryVideoMemoryInfo`), залогувати частоту й тип запитів Cobra, показувати попередження на `<= 8 GB` GPU без локального `dxvk.conf`, і (за підтвердженням реакції Cobra) додати opt-in `[Linux] VramHeadroomMB=512`.
  - **D3D12→D3D11 Shared-Handle Fallback (`PLAT-02`):** у [src/d3d12_bridge.cpp](../src/d3d12_bridge.cpp) додати зворотне створення shared-текстури з D3D12 та імпорт через `ID3D11Device1::OpenSharedResource1`, якщо D3D11→D3D12 NT-handle імпорт провалюється під конкретним Vulkan-драйвером.
- **Сумісність із пайплайном EDPE:** Покращує стабільність FSR 4, XeSS 3 та FG під Proton без змін у `MotionPass` чи `UiLayer`. Не обгортає `IDXGIAdapter*`, тому зберігає сумісність з EDHM/3Dmigoto.
- **Сумісність із платформами:** Строго `[Linux/Proton-Only]` (повний no-op при `!isRunningUnderWine()`).
- **Fail-Open стратегія:** Якщо обидва напрямки shared-handles або shared-fence (`OpenSharedFence`) не підтримуються, `D3D11D3D12Bridge` чисто вимикає D3D12-фічі та переводить користувача на нативний D3D11 (`FSR 3.1.2`, `DittoSR`, `TAAv2`). `VramHeadroomMB` за замовчуванням вимкнено.
- **Протокол верифікації:**
  - *Сцена:* Сцена E (30-хвилинний прогін орбітальний планер → заживлене поселення → станція на 8 GB GPU під Proton Experimental / GE-Proton).
  - *Інструменти:* `DXVK_HUD=fps,frametimes,drawcalls,memory`, `EDPE PROFILE_SUB`, `d3d12PrepareMs`/`d3d12CopyMs`, `d3d11_d3d12_bridge_test`.
  - *Метрики:* кількість frametime-спайків `> 100 мс` через VRAM spill, статус активації FSR 4.1.2 на AMD RDNA3/4, кількість `VK_ERROR_DEVICE_LOST`.
  - *Критерій `GO / NO-GO`:* **GO**, якщо за 30 хв зафіксовано `0` `VK_ERROR_DEVICE_LOST`, `0` VRAM-spill спайків `> 100 мс` (при активному VRAM-гейті) та підтверджено коректну діагностику vendor-spoof. Інакше **NO-GO**.

---

### `VIS-02` — Підвищення точності Pass 06 Directional Shadow Atlas (`R16_TYPELESS` → `R24G8`/`R32`) та масштабування `DepthBias`
- **Домен:** GPU Shadows & Temporal Stability | **Шар:** `D3D11` | **Статус:** `CANDIDATE`
- **Доказовість:** `[VERIFIED: docs/renderdoc-pipeline-analysis.md]` (Pass 06 — 3 каскади по `1024×1024` у `3072×1024 D16_UNORM`, 386 draws) / `[HYPOTHESIS: потребує профілювання]` (час створення після `CreateSwapChain`, унікальність дескриптора, точні значення `DepthBias` у `D3D11_RASTERIZER_DESC`)
- **Ботлнек:** 16-бітна точність глибини (65 536 кроків) на великих дистанціях станцій і планет викликає shadow acne та мерехтіння тіней, що додатково погіршує темпоральну стабільність DLSS/FSR/XeSS/TAAv2 (хибні спрацювання дизоклюзії/мерехтіння історії) `[INFERRED: docs/elite_dangerous_optimization_roadmap.md §4.1]`.
- **Механізм:**
  - У хуку `CreateTexture2D` ([src/d3d11_proxy.cpp](../src/d3d11_proxy.cpp)) перехопити верифікований атлас `3072×1024` (або `6144×2048`) `R16_TYPELESS` із прапорами `BIND_DEPTH_STENCIL | BIND_SHADER_RESOURCE` і промоутити до `DXGI_FORMAT_R24G8_TYPELESS` (DSV → `D24_UNORM_S8_UINT`, SRV → `R24_UNORM_X8_TYPELESS`), масштабуючи цілочисельний `DepthBias` у `256×` через компаньйонний `ID3D11RasterizerState` (`R32_TYPELESS` дозволено лише якщо `DepthBias == 0`).
  - Реєстр промоучених текстур захистити `std::mutex` + `SetPrivateDataInterface` для ABA-безпечного видалення при знищенні.
  - Координація з `GPU-02`: інвалідувати RS-слот у `ContextShadowState` на кожному вході/виході з Pass 06; тримати оригінальний RS у `ComPtr` зі звільненням на unbind/`Present`.
- **Сумісність із пайплайном EDPE:** Повна з усіма апскейлерами (зменшує shadow-shimmer у темпоральній історії), `MotionPass`, `UiLayer`, FG та `OptimizedStationSunShadows` (перевірити сумісність `ClearDepthStencilView` у [src/station_opt_draw_mask.h](../src/station_opt_draw_mask.h) та [src/station_opt_core.h](../src/station_opt_core.h) для `D24_UNORM_S8_UINT`).
- **Сумісність із платформами:** Windows + Linux/Proton (DXVK підтримує `VK_FORMAT_D24_UNORM_S8_UINT` та `VK_FORMAT_D32_SFLOAT`).
- **Fail-Open стратегія:** Opt-in (`[Quality] ShadowAtlasPrecision=0`). Якщо у майбутньому патчі гри з'явиться `CopyResource` із атласу в 16-бітну ціль — лог помилки й авто-вимкнення опції в `edpe.ini`.
- **Протокол верифікації:**
  - *Сцена:* Сцена A (ангар станції при низькому куті сонця) + Сцена D (поверхня планети).
  - *Інструменти:* RenderDoc (інспекція дескрипторів `CreateTexture2D`, `CreateDepthStencilView`, `CreateShaderResourceView`, `D3D11_RASTERIZER_DESC`), D3D11 Debug Layer, PIX.
  - *Метрики:* 0 помилок D3D11 Debug Layer, дельта GPU-часу Pass 06 (`<= +0.15 мс`), VRAM `+6.3 MB` на `3072×1024`, візуальне зникнення shadow acne.
  - *Критерій `GO / NO-GO`:* **GO**, якщо підтверджено створення після `CreateSwapChain`, 0 колізій дескриптора, 0 `CopyResource` в 16-біт, точний `DepthBias` parity та GPU overhead `<= +0.15 мс`. Інакше **NO-GO**.

---

## 5. Tier 2 — High Impact / Medium-High Complexity

### `GPU-03` — Темпоральна амортизація `Pass 28–29` (Environment Probe / Cubemap) та `Pass 25–26` (Cockpit Radar)
- **Домен:** Scene Culling & Periodic Render Passes | **Шар:** `D3D11` | **Статус:** `CANDIDATE`
- **Доказовість:** `[VERIFIED: docs/renderdoc-pipeline-analysis.md]` (`Pass 28–29`: `1024×1024 R11G11B10_FLOAT` + `D16_UNORM` + compute cubemap convolution; `Pass 25–26`: два `512×512` radar/hologram проходи) / `[HYPOTHESIS: потребує профілювання]` (точний GPU мс, persistence цілей між кадрами, каденція 6 граней vs 1 грань/кадр та можливі періодичні ~1 Hz cubemap-спайки)
- **Ботлнек:** Допоміжні рендер-проходи відбиттів і 3D-радара витрачають GPU-час щокадру або створюють регулярні 1 Hz спайки frametime під час польоту, стикування й бою `[INFERRED: docs/elite_dangerous_optimization_roadmap.md §4.2]`.
- **Механізм (суворо після RenderDoc-перевірки persistence):**
  - Атомарний пропуск `Clear*` + draw/dispatch + `CopySubresourceRegion`/`GenerateMips` на пропущених кадрах для `Pass 28–29` (`[GameOptimizations] EnvProbeInterval`) і `Pass 25–26` (`[GameOptimizations] HalfRateRadar=1`).
  - **Захист від голодування граней cubemap:** якщо Cobra оновлює по 1 грані/кадр (`frameIndex % 6`), скалярне ділення на `2/3/4/6/12` назавжди «заморозить» частину граней — використовувати взаємно просте число (`5` або `7`) або автомат «burst 6 кадрів → sleep `6 * k` кадрів».
  - Миттєве примусове оновлення (burst 6 кадрів для cubemap) при переміщенні камери `> 5 м`, повороті `> 30°` або camera cut за даними `s_camera_now`/`s_camera_previous` ([src/context_census.cpp](../src/context_census.cpp)).
- **Сумісність із пайплайном EDPE:** Не зачіпає основний `DSV #2`, `MotionPass` чи `UiLayer` (за умови підтвердження, що цілі `Pass 28–29` і `Pass 25–26` не перевикористовуються як scratch-буфери для `Pass 30` або `Pass 35`). Повна сумісність з Upscalers та FG.
- **Сумісність із платформами:** Windows + Linux/Proton.
- **Fail-Open стратегія:** За замовчуванням вимкнено; автоматично відключається, якщо `s_camera_now` не захоплено або формат/розміри цілей не збігаються з верифікованою сигнатурою.
- **Протокол верифікації:**
  - *Сцена:* Сцена A (ангар/конкорс) + Сцена B (поселення) + активний бій/обертання корабля.
  - *Інструменти:* PIX (Windows), `GpuProfileZone` (Linux), RenderDoc (перевірка lifetime/aliasing ресурсів за 2–6 послідовних кадрів), PresentMon (1% / 0.1% low).
  - *Метрики:* GPU мс `Pass 28–29` і `Pass 25–26`, амплітуда 1 Hz спайків, візуальна коректність усіх 6 граней відбиттів і радара.
  - *Критерій `GO / NO-GO`:* **GO**, якщо цільовий прохід коштує `>= 0.5 мс` (або створює спайк `>= 2.0 мс` на 1 Hz), RenderDoc підтверджує відсутність аліасингу цілей і немає артефактів на склі кабіни (`Pass 30`) та радарі. Інакше **NO-GO**.

---

### `GPU-05` — Динамічна амортизація дальнього каскаду тіней (`Pass 06` Cascade 2)
- **Домен:** Scene Culling & Shadow Passes | **Шар:** `D3D11` | **Статус:** `CANDIDATE`
- **Доказовість:** `[VERIFIED: docs/renderdoc-pipeline-analysis.md, src/station_opt_draw_mask.h, src/station_opt_core.h]` (`Pass 06` рендерить 3 каскади `1024×1024` у `3072×1024 D16_UNORM`, 386 draws; EDPE вже успішно ідентифікує та перехоплює D16 sun shadow pass у [src/station_opt_draw_mask.h](../src/station_opt_draw_mask.h) та [src/station_opt_core.h](../src/station_opt_core.h)) / `[HYPOTHESIS: потребує профілювання]` (чи очищує Cobra весь атлас одним `ClearDepthStencilView` чи по-каскадно, і яка частка з 386 draws припадає на Cascade 2)
- **Ботлнек:** Поза закритим ангаром і sun-off Station Concourse (де вже працює `OptimizedStationSunShadows` `[VERIFIED: src/station_opt.cpp]`) Cobra щокадру перерендерить усі 3 каскади сонячних тіней. Третій, найдальший каскад (Cascade 2, сотні метрів) змінюється повільно, але генерує значну частку draw-викликів і вершинного навантаження `[INFERRED: типова поведінка CSM у відкритих світах]`.
- **Механізм (capture-gated):**
  - Якщо RenderDoc підтверджує, що Cascade 2 має окремий viewport `TopLeftX == 2048, Width == 1024` (для `3072×1024`), а дані попереднього кадру зберігаються:
    - На непарних кадрах (або `frame % N != 0`, `N = 2..3`) зберігати прямокутник Cascade 2 (якщо Cobra робить повний `ClearDepthStencilView` усього атласу — зберегти/відновити прямокутник `1024×1024` через `CopySubresourceRegion` у shadow-кеш розміром 2 MB, що дешевше за ~100–150 draw calls) і пропускати draw calls, чий активний viewport/scissor лежить виключно в межах Cascade 2.
    - Миттєве примусове оновлення на будь-якому кадрі при швидкому русі/повороті камери або зміні матриці світла понад поріг (наприклад, зміщення фрустума > 1 текселя Cascade 2).
- **Сумісність із пайплайном EDPE:** Повна з Upscalers, `MotionPass`, `UiLayer` і FG (`Pass 06` не залежить від джитера камери `[VERIFIED: docs/renderdoc-pipeline-analysis.md §2]`). При активному `OptimizedStationSunShadows` у закритому ангарі каскад пропускається повністю як і раніше.
- **Сумісність із платформами:** Windows + Linux/Proton (чистий D3D11).
- **Fail-Open стратегія:** Opt-in (`[GameOptimizations] FarShadowCascadeInterval=1` за замовчуванням = вимкнено); при незбігу геометрії viewport/DSV або відсутності камери — негайний пропуск усіх 3 каскадів без втручання.
- **Протокол верифікації:**
  - *Сцена:* Сцена B (поселення на поверхні планети) + Сцена D (низький політ над поверхнею).
  - *Інструменти:* RenderDoc (аналіз `ClearDepthStencilView` і розподілу 386 draws по viewport-ах `0/1024/2048`), PIX (GPU мс), `EDPE PROFILE_SUB` (CPU draw time).
  - *Метрики:* кількість пропущених draws/кадр, GPU мс `Pass 06`, CPU render-thread мс, візуальна відсутність «ривків» далеких тіней.
  - *Критерій `GO / NO-GO`:* **GO**, якщо Cascade 2 становить `>= 25%` draws або `>= 0.4 мс` GPU-часу `Pass 06`, а чиста економія (з урахуванням можливого `CopySubresourceRegion`) становить `>= 0.3 мс` GPU або `>= 0.15 мс` CPU без помітного лагу тіней. Інакше **NO-GO**.

---

### `MEM-01` — Аудит і мітигація мікрофрізів створення ресурсів/шейдерів та синхронних CPU–GPU stalls (включає `GPU-04`)
- **Домен:** Memory, Streaming, Shader Creation & Frame-Time Stutters | **Шар:** `D3D11` | **Статус:** `CANDIDATE`
- **Доказовість:** `[VERIFIED: src/d3d11_proxy.cpp]` (`CreateBuffer`, `CreateTexture2D`, `CreateVertexShader`, `CreatePixelShader`, `CreateSamplerState` вже перехоплені) / `[HYPOTHESIS: потребує профілювання]` (точна причина спайків 15–60 мс при переходах у суперкруїз, підльоті до планет і наближенні до поселень)
- **Ботлнек:** Під час переходів між інстансами, орбітального планеру й наближення до поселень виникають характерні спайки 15–60 мс (падіння 0.1% low). Потенційні джерела на рівні D3D11: (а) синхронні виклики Cobra `CreateVertexShader`/`CreatePixelShader` (драйверна/DXVK компіляція на render-потоці); (б) `CreateTexture2D` / staging `CopyResource`; (в) блокуючі `Map(D3D11_MAP_READ)` без `DO_NOT_WAIT`; (г) масові `UpdateSubresource*` у `D3D11_USAGE_DEFAULT` буфери `[INFERRED: архітектура D3D11 + docs/elite_dangerous_optimization_roadmap.md §4.2 GPU-04]`.
- **Механізм (двофазний, строго за даними профілювання):**
  - **Фаза 1 (Stutter Telemetry, `DEV=1`):** додати легкий таймер (`QueryPerformanceCounter`) у хуки `CreateVertexShader`, `CreatePixelShader`, `CreateTexture2D`, `CreateBuffer`, `Map(READ)`, `UpdateSubresource`/`UpdateSubresource1` і `Copy*` на `STAGING` — логувати лише події з тривалістю `>= 1.0 мс` із групуванням за `(ByteWidth/Width×Height, Format, BindFlags, MiscFlags)` та перевіркою, чи створений ресурс після `CreateSwapChain`.
  - **Фаза 2 (Точкова мітигація за результатами Фази 1):**
    - Для `GPU-04`: якщо виявлено гарячі `USAGE_DEFAULT` буфери, для яких на 100% виконуються умови нульових колізій (лише `pDstBox == nullptr`, лише `IMMEDIATE` контекст, жодних `Copy*`-записів, легальні `BindFlags`/`MiscFlags`), — opt-in промоушн у `D3D11_USAGE_DYNAMIC` + `Map(WRITE_DISCARD)` (через `CbMapBounce` під Wine/DXVK).
    - Якщо домінують власні ліниві алокації/компіляції EDPE під час переходів (наприклад, `WeaponMotionTracker` SO-пул або рекомпіляція при зміні стану) — перенести прогрів у кеш / асинхронну підготовку.
- **Сумісність із пайплайном EDPE:** Повна з усіма підсистемами EDPE; не порушує семантику `Map(READ)` (читання ніколи не підміняється фейковими даними).
- **Сумісність із платформами:** Windows (D3D11) та Linux/Proton (DXVK — особливо корисно для виявлення `UpdateSubresource` та shader-compile stalls).
- **Fail-Open стратегія:** Фаза 1 — суто діагностична (`DEV=1`). Фаза 2 — opt-in (`Default=0`); при виявленні несподіваного `pDstBox != nullptr`, deferred-контексту чи `Copy*` на промоучений буфер — CPU shadow re-upload або лог + авто-вимкнення в `edpe.ini`.
- **Протокол верифікації:**
  - *Сцена:* Сцена E (суперкруїз → орбітальний планер → захід на посадку в поселення, 3 прогони).
  - *Інструменти:* PresentMon / CapFrameX (0.1% low, кількість спайків `> 25 мс`), ETW/WPA (Thread/Wait аналіз), `DEV=1` Stutter Telemetry, D3D11 Debug Layer.
  - *Метрики:* розподіл спайків `>= 1 мс` за API-викликом, 1% та 0.1% low FPS.
  - *Критерій `GO / NO-GO`:* **GO** для Фази 2 лише за наявності підтверджених `>= 50` full-buffer `UpdateSubresource*`/кадр або повторюваних stalls `>= 1.0 мс` із вимірюваним покращенням 0.1% low `>= 10%` і 0 помилок D3D11 Debug Layer. Інакше залишити лише як діагностичний інструмент (`NO-GO` для мутації дескрипторів).

---

### `FG-01` — Зниження overhead і синхронізаційних затримок на мості `D3D11↔D3D12` (Frame Generation & D3D12 SR)
- **Домен:** Presentation, Frame Pacing & D3D11→D3D12 Bridge | **Шар:** `D3D11/12` | **Статус:** `CANDIDATE`
- **Доказовість:** `[VERIFIED: PLAN.md §4 (Phase 17.4), src/d3d12_bridge.cpp, src/fg_integration.cpp]` (підтверджені відкриті пункти: `FgRuntime` resize `waitAllGpuIdle()`, аудит `D3D11D3D12Bridge::cpuWaitCount()`, ~175 мс DWM transient при вмиканні FG) / `[HYPOTHESIS: потребує профілювання]` (величина економії при оптимізації бар'єрів і аліасингу проміжних текстур у ланцюжку D3D12 SR + D3D12 FG)
- **Ботлнек:** Попри об'єднання `ID3D12Device` і прямий запис `MotionPass` у shared UAV у Wave 4B/4C (~0.08 мс D3D12 copy на 1440p `[VERIFIED: STATUS.md]`), залишаються: (1) синхронні `waitAllGpuIdle()` при resize/перемиканні режимів; (2) потенційні CPU-очікування на shared fence (`cpuWaitCount()`) під навантаженням; (3) ~175 мс візуальна затримка DWM при створенні `WS_CHILD` вікна `D3D12ProxyPresenter`; (4) зайві переходи ресурсів і VRAM-дублювання при одночасній роботі D3D12 Upscaler (FSR 4 / XeSS 3) + D3D12 FG `[INFERRED: src/d3d12_bridge.cpp, src/fg_integration.cpp]`.
- **Механізм:**
  - Профілювати `D3D11D3D12Bridge::cpuWaitCount()`, `d3d12PrepareMs` та `d3d12CopyMs` у живих сесіях Windows і Proton (особливо у парі FSR 4 + FSR FG та XeSS 3 + FSR FG).
  - Коалесцирувати послідовні `waitAllGpuIdle()` при серії `ResizeBuffers`/Alt-Tab.
  - Провести аудит `D3D12ProxyPresenter` на предмет прогріву/повторного використання `WS_CHILD` HWND без ~175 мс DWM-паузи при вмиканні FG.
  - Перевірити можливість усунення зайвих `ResourceBarrier` / проміжних копій при D3D12-to-D3D12 передачі `hudlessColor`/`depth`/`motion` між `Fsr4Engine`/`IntelXessEngine` та `FgRuntime`.
- **Сумісність із пайплайном EDPE:** Напряму покращує D3D12 SR (`FSR 4`, `XeSS 3`) та Frame Generation (`FSR FG`, `DLSS-G`), зберігаючи `Preserve Native UI` (`FgUiPackPass`) та інваріанти синхронізації через `ID3D11Fence`/`ID3D12Fence` (без `KeyedMutex`).
- **Сумісність із платформами:** Windows (D3D12) + Linux/Proton (`vkd3d-proton`).
- **Fail-Open стратегія:** Будь-яка помилка мосту чи `D3D12ProxyPresenter` миттєво переводить презентацію на нативний D3D11 `Present` без чорного екрана `[VERIFIED: STATUS.md]`.
- **Протокол верифікації:**
  - *Сцена:* Сцена A (ангар) + Сцена B (поселення) з активними `FSR 4 + FSR FG` та `DLSS + DLSS-G` / `FSR FG`, плюс серія 10× Alt-Tab і Toggle FG On/Off.
  - *Інструменти:* PIX (D3D12 timeline), PresentMon (`MsBetweenPresents` p99 / 0.1% low), `EDPE PROFILE_SUB` (`d3d12PrepareMs`, `d3d12CopyMs`, `cpuWaitCount`).
  - *Метрики:* `cpuWaitCount` за 1 000 кадрів, час перемикання FG (мс), `d3d12PrepareMs + d3d12CopyMs`, 0.1% low.
  - *Критерій `GO / NO-GO`:* **GO**, якщо `cpuWaitCount` зведено до `0` у стабільному геймплеї, скорочено FG-enable transient на `>= 50%` або знижено `d3d12PrepareMs + d3d12CopyMs` на `>= 20%` із 0 `DEVICE_LOST`/deadlock при 10× Alt-Tab. Інакше **NO-GO**.

---

### `GPU-06` — Точковий DXBC-патчинг прозорого overdraw (`Pass 27`), об'ємного туману/атмосфери та пост-ефектів
- **Домен:** GPU Shading, Volumetric & Transparency Overdraw | **Шар:** `DXBC` | **Статус:** `CANDIDATE`
- **Доказовість:** `[VERIFIED: docs/renderdoc-pipeline-analysis.md]` (`Pass 27`: 56+ forward draws космічного пилу, шлейфів двигунів і прозорих частинок; наявність інфраструктури DXBC-аналізу в [src/dxbc_fanout.h](../src/dxbc_fanout.h) та [tools/remap_dxbc_hashes.py](../tools/remap_dxbc_hashes.py)) / `[HYPOTHESIS: потребує профілювання]` (GPU мс `Pass 27`, атмосферних/туманних raymarch-шейдерів та їхній внесок у 1% low у кільцях і поселеннях)
- **Ботлнек:** У диму/пожежах поселень Odyssey, астероїдних кільцях із туманом та на планетах із тонкою атмосферою багатошарові повнороздільні прозорі частинки й об'ємні піксельні шейдери створюють важкий pixel-overdraw і ALU/bandwidth bottleneck, який не вирішується стандартними налаштуваннями гри `[HYPOTHESIS: потребує профілювання]`.
- **Механізм (capture-gated):**
  - За допомогою PIX + RenderDoc у Сцені C (астероїдне кільце з пилом) та Сцені D (поверхня атмосферної планети / дим у поселенні) ідентифікувати топ-5 найдорожчих піксельних шейдерів `Pass 27` і об'ємного туману.
  - Для шейдерів із циклом raymarching / багатовибірковою фільтрацією (вартістю `>= 0.5 мс`) — розробити opt-in DXBC-заміни зі зменшеною кількістю кроків (наприклад, 50–65% кроків + легкий blue-noise/IGN jitter кроку, який згладжується активним темпоральним апскейлером EDPE).
  - Зберігати хеш-таблиці у форматі, сумісному з [tools/remap_dxbc_hashes.py](../tools/remap_dxbc_hashes.py) для швидкого оновлення після патчів Frontier.
- **Сумісність із пайплайном EDPE:**
  - *Upscalers:* Синергія з DLSS/FSR/XeSS/DittoSR/TAAv2 (темпоральна реконструкція згладжує стохастичний jitter зменшених вибірок).
  - *`MotionPass` / `Preserve Native UI` / FG:* Не зачіпає `DSV #2`, `Pass 35` HUD або `UiLayer`.
- **Сумісність із платформами:** Windows + Linux/Proton (суворе дотримання правил `tests/check_linux_shaders.py --vkd3d`).
- **Fail-Open стратегія:** Строго opt-in (`[GameOptimizations]`); перевірка хешу + кількості/типів SRV/CB; при будь-якій невідповідності — прозорий fallback на оригінальний DXBC Cobra з одноразовим записом у `edpe.log`.
- **Протокол верифікації:**
  - *Сцена:* Сцена C (астероїдне кільце з туманом) + Сцена D (атмосферна планета / дим у поселенні).
  - *Інструменти:* PIX (Windows), `GpuProfileZone` / RGP (Linux), RenderDoc (дизасемблінг DXBC), `tests/check_linux_shaders.py`.
  - *Метрики:* GPU мс цільових шейдерів, сумарний GPU frametime, візуальний A/B-контроль артефактів (banding/шум) при активному DLSS/FSR/TAAv2.
  - *Критерій `GO / NO-GO`:* **GO**, якщо базовий шейдер коштує `>= 0.5 мс`, заміна економить `>= 30%` часу проходу без помітної візуальної деградації на 100% зумі та проходить `--vkd3d`. Інакше **NO-GO**.

---

## 6. Tier 3 — Deep Engine & Research Gates

Ці напрямки мають високий потенціал, але вимагають обов'язкового етапу дослідження (Ghidra / RenderDoc / PIX) до будь-якого проєктування продакшн-коду.

### `CULL-01` — Масштабування `edpe::station_opt` (`AdmissionStore` / `rigVeto`) на Concourse, інтер'єри поселень Odyssey та планетарні бази
- **Домен:** Scene Culling & Visibility | **Шар:** `Cobra` | **Статус:** `RESEARCH_GATE`
- **Доказовість:** `[VERIFIED: src/station_opt.cpp, src/station_opt_hooks.h, docs/runtime_rva_resolver_design.md]` (8 Cobra-хуків уже стабільно працюють у закритих ангарах на білдах `337337/337574/337764`; у `src/station_opt.cpp` вже працює on-foot D16 sun-shadow skip у sun-off Concourse та read-only діагностика `ConcourseDiagState` / `ConcoursePrefixCensus`) / `[HYPOTHESIS: потребує профілювання]` (структура зон/порталів Cobra для admission-culling геометрії у Concourse та інтер'єрах поселень)
- **Ботлнек:** Навіть коли гравець перебуває всередині закритої будівлі поселення Odyssey (Power Building, Command Center) або у Station Concourse, Cobra часто продовжує подавати в рендер значну частину зовнішньої геометрії, рельєфу й далеких вузлів, перевантажуючи CPU traversal і GPU `[HYPOTHESIS: потребує профілювання]`.
- **Механізм та дослідницький гейт:**
  1. **Обов'язкова передумова:** спочатку реалізувати [Runtime `.pdata` RVA Resolver](runtime_rva_resolver_design.md), щоб розширення Cobra-хуків не збільшувало вартість підтримки патчів.
  2. **Ghidra + `Status.json` / `AdmissionStore` дослідження:** перевірити, чи містить структура запису (`record + 0x208` `viewMask`, `node + 0x00` імена вузлів, `rig + 0x3A8`) надійні ознаки внутрішніх приміщень поселень і Concourse, та як обробити **вікна у Concourse** (на відміну від герметичного ангара, у Concourse крізь панорамне скло видно док-камеру — сліпий box-culling зламає вид із вікон, потрібен портал/фрустум-гейт).
  3. **Суворе правило ToS/геймплею:** абсолютна заборона відсікати NPC, гравців, інтерактивні об'єкти, гранати/снаряди або геометрію, що впливає на видимість у бою.
- **Сумісність із пайплайном EDPE:** Повна з Upscalers, `MotionPass`, `UiLayer` і FG (відсікання відбувається до D3D11-подачі, як у `station_opt`).
- **Сумісність із платформами:** Windows + Linux/Proton (`EliteDangerous64.exe` має ідентичний PE32+ образ під Wine `[VERIFIED: docs/runtime_rva_resolver_design.md §6]`).
- **Fail-Open стратегія:** Gate-first, `uniqueness == 1` через `rva_resolver`, `isValidUserPtr`, `SehFaultGuard` circuit breaker (миттєве зняття при першому fault або невизначеному стані зони), opt-in прапор у `edpe.ini`.
- **Протокол верифікації:**
  - *Сцена:* Сцена A (Station Concourse біля вікна та в коридорі) + Сцена B (інтер'єр будівлі заживленого поселення).
  - *Інструменти:* Ghidra + [tools/findedpeoffsets.java](../tools/findedpeoffsets.java), RenderDoc (підрахунок draws до/після), PresentMon / `F7` HUD.
  - *Метрики:* кількість відсічених draws/кадр, приріст CPU/GPU FPS, 0 випадків popping за вікнами або зникнення NPC/інтер'єрних стін.
  - *Критерій `GO / NO-GO`:* **GO**, якщо підтверджено детермінований маркер герметичності/порталу без хибного відсікання видимих через вікна об'єктів чи NPC і приріст `>= 10%` FPS у цільових інтер'єрах. Інакше **NO-GO**.

---

### `CULL-02` — Дослідження instancing та LOD-пайплайну астероїдних кілець і планетарного scatter
- **Домен:** Scene Culling & Geometry | **Шар:** `D3D11` / `Cobra` | **Статус:** `RESEARCH_GATE`
- **Доказовість:** `[HYPOTHESIS: потребує профілювання]` (тип подачі геометрії — GPU-driven `DrawIndexedInstancedIndirect` vs CPU instancing — ще не зафіксовано в `.rdc` репозиторію)
- **Ботлнек:** Астероїдні кільця (RES/hotspots) та планетарний scatter (каміння/флора Odyssey) створюють високе навантаження на draw calls, вершинні шейдери й shadow-каскади `[HYPOTHESIS: потребує профілювання]`.
- **Механізм та дослідницький гейт:** Зняти RenderDoc + PIX у Сцені C (астероїдне кільце) та Сцені D (поверхня планети з густим scatter), щоб визначити: (а) частку GPU/CPU часу саме на scatter/астероїди у G-Buffer і `Pass 06`; (б) чи можливе безпечне відсікання **тільки** дрібних декоративних камінців у shadow-pass (`Pass 06`) на великій відстані без впливу на видиму геометрію та колізії.
- **Сумісність із пайплайном EDPE:** За умови обмеження лише тінями дрібного декоративного scatter — не ламає `DSV #2`, `MotionPass`, Upscalers, `UiLayer` або FG.
- **Сумісність із платформами:** Windows + Linux/Proton.
- **Fail-Open стратегія:** Opt-in; автоматичний байпас при нерозпізнаній сигнатурі буферів/шейдерів.
- **Протокол верифікації:**
  - *Сцена:* Сцена C (астероїдне кільце) + Сцена D (планетарна поверхня).
  - *Інструменти:* RenderDoc, PIX, PresentMon.
  - *Метрики:* GPU мс і кількість draws/instances на scatter/астероїди у G-Buffer та `Pass 06`.
  - *Критерій `GO / NO-GO`:* **GO**, якщо scatter/кільця займають `>= 1.0 мс` GPU або `>= 25%` draws у `Pass 06` і існує детермінований спосіб ідентифікувати суто декоративні тіні без popping великих астероїдів/об'єктів. Інакше **NO-GO**.

---

### `ENG-01` — Живий Runtime Render-Scale без рестарту (обхід `0.5f` clamp) та фундамент для Dynamic Resolution Scaling (DRS)
- **Домен:** Engine / Upscaling Pipeline | **Шар:** `Cobra` + `D3D11` | **Статус:** `RESEARCH_GATE`
- **Доказовість:** `[VERIFIED: PLAN.md §3 Phase 10, src/config.h, src/config.c, src/dxgi_proxy.cpp, docs/runtime_rva_resolver_design.md]` (зараз EDPE синхронізує `<SSAAMultiplier>` через `Custom.*.fxcfg` у [src/config.h](../src/config.h) / [src/config.c](../src/config.c) із логуванням у [src/dxgi_proxy.cpp](../src/dxgi_proxy.cpp)) / `[HYPOTHESIS: потребує профілювання]` (точне розташування нижнього clamp `0.5f` у Cobra Engine та безпека зміни внутрішнього scale-коефіцієнта в рантаймі без витоків чи `ResizeBuffers`-крашів)
- **Ботлнек:** Гравці не можуть перемикати якість апскейлу (`Quality` / `Balanced` / `Performance` / `Ultra Performance` < 0.5x) на льоту без перезапуску, а також неможливо реалізувати **Dynamic Resolution Scaling (DRS)** — найефективніший спосіб утримувати стабільні 60/120 FPS при переході з космосу в заживлене поселення Odyssey `[INFERRED: архітектура Phase 10]`.
- **Механізм та дослідницький гейт:**
  - Завершити Ghidra-дослідження функції застосування налаштувань рендер-масштабу в `EliteDangerous64.exe` (після впровадження `edpe::rva_resolver`) та перевірити: (1) чи безпечно зняти нижній clamp `0.5f` (наприклад, до `0.333f` для `Ultra Performance`); (2) чи перебудовує Cobra G-Buffer/DSV без витоків пам'яті при зміні масштабу в рантаймі і чи коректно `ContextCensus`, `MotionPass`, `UiLayer` та `D3D11D3D12Bridge` підхоплюють зміну `renderW × renderH` без чорного екрана.
- **Сумісність із пайплайном EDPE:** Вимагає синхронізованого скидання історії апскейлерів (DLSS/FSR/XeSS/DittoSR/TAAv2), перебудови `MotionPass` та перевірки `FgRuntime` (`D3D11D3D12Bridge`) на зміну вхідної роздільності. `Preserve Native UI` (`UiLayer`) продовжує працювати в нативній роздільності дисплея.
- **Сумісність із платформами:** Windows + Linux/Proton (за умови повної підтримки `edpe::rva_resolver`).
- **Fail-Open стратегія:** При відсутності унікального збігу RVA (`matches != 1`) або помилці перебудови цілей — чистий відкат на поточну схему синхронізації `Custom.*.fxcfg`.
- **Протокол верифікації:**
  - *Сцена:* Сцена A (ангар) + Сцена B (поселення), 10 послідовних перемикань масштабу (`1.0x → 0.67x → 0.50x → 0.33x → 1.0x`) із DLSS, FSR 3.1.2/4.1.2, XeSS 3, TAAv2 та FG.
  - *Інструменти:* Ghidra, D3D11 Debug Layer, PIX / `DXVK_HUD=memory` (перевірка відсутності витоку VRAM при зміні масштабу), `edpe.log`.
  - *Метрики:* `0` крашів, `0` витоків VRAM після 10 перемикань, час перемикання `< 250 мс`.
  - *Критерій `GO / NO-GO`:* **GO**, якщо зміна масштабу в рантаймі проходить 10/10 ітерацій без витоків VRAM, артефактів `MotionPass`/`UiLayer` і крашів FG. Інакше **NO-GO**.

---

### `MEM-02` — Аудит тиску на VRAM для 8 GB GPU (Upscaler + FG + `UiLayer`) та аліасинг проміжних буферів
- **Домен:** Memory & VRAM Management | **Шар:** `D3D11/12` | **Статус:** `RESEARCH_GATE`
- **Доказовість:** `[VERIFIED: docs/v0.8.2-optimizations.md §3.3]` (Wave 2 вже прибрав 350–600+ MB мертвої VRAM через lazy-алокацію `sharedUi_`, `WeaponMotionTracker` та `releaseResources()`) / `[HYPOTHESIS: потребує профілювання]` (залишковий сумарний пік VRAM у комбінації `Ultra + FSR 4 / XeSS 3 + FG + UiLayer + WeaponMotionTracker 64 MiB SO`)
- **Ботлнек:** На відеокартах із 8 GB VRAM поєднання Ultra-текстур Odyssey, `D3D11↔D3D12` shared-текстур (4-слотовий ринг), трьох нативних текстур `UiLayer` і 64 MiB SO-пулу `WeaponMotionTracker` може наближати процес до межі WDDM/DXVK budget і провокувати thrashing `[INFERRED: розрахунок footprint у docs/v0.8.2-optimizations.md]`.
- **Механізм та дослідницький гейт:**
  - Провести повний пооб'єктний перепис VRAM усіх алокацій EDPE у 1440p і 4K через PIX Memory Profiler / `DXVK_HUD=memory`.
  - Оцінити: (1) зменшення SO-пулу `WeaponMotionTracker` ([src/weapon_motion.cpp](../src/weapon_motion.cpp)) або динамічне зростання замість фіксованого піку на сценах без NPC; (2) зниження довжини рингу `sharedUi_` / проміжних текстур там, де це не викликає `cpuWaitCount() > 0`; (3) перевірку реакції Cobra на `IDXGIAdapter3::QueryVideoMemoryInfo` (`PLAT-01`) на Windows і Proton.
- **Сумісність із пайплайном EDPE:** Прямий позитивний вплив на стабільність усіх Upscalers (DLSS/FSR/XeSS/DittoSR/TAAv2), `MotionPass` (динамічний SO-пул `WeaponMotionTracker` із гарантованим фолбеком при переповненні), FG та `UiLayer` на 8 GB GPU.
- **Сумісність із платформами:** Windows + Linux/Proton.
- **Fail-Open стратегія:** Консервативний профіль пам'яті (opt-in або автоматичний на `<= 8 GB` GPU) із миттєвим поверненням до стандартного пулу при переповненні.
- **Протокол верифікації:**
  - *Сцена:* Сцена E (30 хв: станція → суперкруїз → заживлене поселення) на 8 GB GPU при 1440p Ultra + SR + FG.
  - *Інструменти:* PIX Memory Profiler (Windows), `DXVK_HUD=memory` (Linux), `F7` HUD VRAM telemetry, PresentMon.
  - *Метрики:* пікове споживання VRAM EDPE (MB), кількість подій WDDM/DXVK eviction, 0.1% low.
  - *Критерій `GO / NO-GO`:* **GO**, якщо аудит знаходить `>= 100 MB` безпечно скорочуваної або аліасованої VRAM на 1440p без зростання `cpuWaitCount()` чи регресії GPU-часу. Інакше **NO-GO**.

---

### `VIS-03` — Виправлення шейдера ліній орбіт (AMD RDNA2/3 + аналітичний AA)
- **Домен:** GPU Shading / Візуальні виправлення | **Шар:** `DXBC` | **Статус:** `RESEARCH_GATE`
- **Доказовість:** `[INFERRED: docs/elite_dangerous_optimization_roadmap.md §4.1 VIS-03]` / `[HYPOTHESIS: потребує профілювання]` (точні VS/PS DXBC-хеші та топологія `LINELIST` vs розширені квади не зафіксовані в `.rdc`)
- **Ботлнек / Дефект:** Лінії орбіт і зони виключення в суперкруїзі мають 1 px ступінчастість на всіх GPU та періодично ламаються/обрізаються на AMD RDNA2/3 `[INFERRED: docs/elite_dangerous_optimization_roadmap.md]`.
- **Механізм:** Зняти `gameplay_supercruise.rdc`, перевірити топологію (`LINELIST`/`LINESTRIP` vs quad-стрічки) та замінити відповідний DXBC-шейдер (із `fwidth` smoothstep AA, якщо це квади, або лише AMD-фікс, якщо апаратні 1 px лінії).
- **Сумісність із пайплайном EDPE:** Не повинно порушувати `UiLayer` або `MotionPass`; сумісне з усіма Upscalers і FG.
- **Сумісність із платформами:** Windows + Linux/Proton (`--vkd3d`).
- **Fail-Open стратегія:** `[Quality] FixOrbitLines=1` із fail-open на ванільний шейдер при незбігу хешу/сигнатури.
- **Протокол верифікації:**
  - *Сцена:* Сцена E (суперкруїз біля планети з увімкненими орбітами).
  - *Інструменти:* RenderDoc (`gameplay_supercruise.rdc`), `tests/check_linux_shaders.py --vkd3d`, візуальний тест на NVIDIA + AMD (Windows і RADV).
  - *Метрики:* цілісність ліній орбіт, 0 артефактів `UiLayer`, 0 помилок `--vkd3d`.
  - *Критерій `GO / NO-GO`:* **GO** після підтвердження хешів/топології у `gameplay_supercruise.rdc` і верифікації на AMD RDNA2/3. Інакше **NO-GO**.

---

### `PRES-03` — Опційний 10-бітний SDR (`R10G10B10A2_UNORM`) swapchain поверх `PRES-01`
- **Домен:** Presentation & Color Precision | **Шар:** `DXGI` + `D3D11` | **Статус:** `RESEARCH_GATE`
- **Доказовість:** `[VERIFIED: docs/renderdoc-pipeline-analysis.md]` (Cobra використовує `R8G8B8A8_UNORM` для `Tex#6879` і swapchain `Tex#44`) / `[HYPOTHESIS: потребує профілювання]` (унікальність дескриптора `Tex#6879` при `CreateTexture2D`, відсутність залежності `UiLayer`/ImGui/Pass 54 від 8-бітної destination alpha)
- **Ботлнек / Дефект:** 8-бітний вихід обмежує точність градієнтів на 10-бітних SDR/OLED-дисплеях навіть із дизерингом (`src/tonemap_dither.h`) `[INFERRED: docs/elite_dangerous_optimization_roadmap.md §4.3 PRES-03]`.
- **Механізм:** Після впровадження `PRES-01` (Flip Model) — opt-in `[Presentation] TenBitOutput=0|1` лише за умови `IDXGIOutput6::GetDesc1().BitsPerColor >= 10` (визначеного через `MonitorFromWindow` + `EnumOutputs` до створення swapchain), із промоушном `Tex#6879` (або композитингом із `s_clean_hdr_scene_texture`) та конверсією через `LinearBlitPass` при вмиканні FG на льоту.
- **Сумісність із пайплайном EDPE:** Upscalers (DLSS/FSR/XeSS/DittoSR/TAAv2) та `MotionPass` не зачіпаються, оскільки `PRES-03` працює на виході `Pass 52`/`Present`; потребує аудиту blend-станів `UiLayer`, ImGui, `Pass 54` на `DEST_ALPHA` (у `R10G10B10A2` лише 2 біти альфи) та `LinearBlitPass` фолбеку для FG.
- **Сумісність із платформами:** Строго `[Windows-Only]` (`!isRunningUnderWine()`).
- **Fail-Open стратегія:** За замовчуванням `0`; авто-відкат на `R8G8B8A8_UNORM` на 8-бітних дисплеях або при помилці `CreateSwapChain`.
- **Протокол верифікації:**
  - *Сцена:* Сцена E (темна туманність і край атмосфери планети на 10-бітному моніторі).
  - *Інструменти:* RenderDoc (підтвердження 10-bit end-to-end від Pass 52 до swapchain + аудит blend-станів), тест перемикання FG на льоту.
  - *Метрики:* 0 `CopyResource`/blend помилок, візуальне зникнення бандингу, коректний перехід у FG.
  - *Критерій `GO / NO-GO`:* **GO** лише після завершення `PRES-01` та підтвердження відсутності 2-bit dest-alpha артефактів у RenderDoc. Інакше **NO-GO**.

---

## 7. Measurement & Profiling Playbook

Жоден кандидат із позначкою `[HYPOTHESIS]` не переходить у реалізацію без емпіричного підтвердження за цим протоколом.

### 7.1 Стандартизовані бенчмарк-сцени Elite Dangerous: Odyssey

| Сцена | Локація та умови | Основний тип навантаження | Цільові кандидати |
| :--- | :--- | :--- | :--- |
| **Сцена A — Station Hangar / Concourse** | Орбітальна станція (Coriolis/Orbis): закритий ангар + вихід у Concourse біля панорамного вікна | Directional CSM (`Pass 06`), `Pass 28–29` Env Probe, `Pass 25–26` Radar, GPU-bound presentation queue | `VIS-02`, `GPU-03`, `FG-01`, `CULL-01`, `ENG-01`, Phase 17 |
| **Сцена B — Powered On-Foot Settlement** | Заживлене наземне поселення Odyssey вночі/в сутінках із активними прожекторами та NPC | Worst-case CPU draw calls (2 500–5 000+), Spot Shadows, SSAO (`Pass 14–16`), Deferred Lighting (`Pass 23–24`), Bloom (`Pass 36–45`) | `GPU-01`, `GPU-02`, `CPU-01`, `GPU-05`, `CULL-01`, `FG-01` |
| **Сцена C — Asteroid Ring (RES)** | Щільне планетарне кільце з пилом/туманом і сонячним освітленням | Instanced geometry/LOD, `Pass 27` прозорий overdraw, shadow casters | `GPU-06`, `CULL-02` |
| **Сцена D — Planetary Surface (Atmosphere)** | Низький політ і посадка на планеті з тонкою атмосферою та густим scatter | Атмосферний raymarching, планетарний scatter, дальні каскади тіней (`Pass 06` Cascade 2) | `VIS-02`, `GPU-05`, `GPU-06`, `CULL-02` |
| **Сцена E — Supercruise & Orbital Glide Transition** | Перехід у суперкруїз → проліт повз темну туманність/орбіти → орбітальний планер → захід на поселення (15–30 хв) | Asset streaming, `Create*`/staging/upload stalls, 8 GB VRAM over-commit, орбіти та 8-бітний бандинг | `MEM-01` (`GPU-04`), `MEM-02`, `PLAT-04` (`PLAT-01`/`PLAT-02`), `VIS-03`, `PRES-03` |

### 7.2 Порядок збору даних та інструменти

1. **Базовий прогін FPS / Frame Pacing (PresentMon / CapFrameX):**
   - Тривалість: `60 с` (для Сцен A–D) або `15–30 хв` (для Сцени E), фіксована камера/маршрут, прогрів 30 с.
   - Фіксувати: `Avg FPS`, `1% Low`, `0.1% Low`, `p99 MsBetweenPresents`, `PresentMode`, `RenderQueue`, `MsUntilDisplayed` / `ClickToPhoton`.
2. **GPU-таймінги проходів (Microsoft PIX / AMD RGP / Nsight / `GpuProfileZone`):**
   - На Windows — **Microsoft PIX** для точних апаратних GPU мс кожного проходу (`Pass 06`, `07–08`, `14–16`, `23–24`, `25–26`, `28–29`, `36–45`).
   - На Linux/Proton — **AMD RGP**, **NVIDIA Nsight Graphics** або вбудований `GpuProfileZone` (`[Debug] EnableProfiler=1` → `edpe.log`). **Ніколи** не використовувати реплей-таймінги RenderDoc для ранжування GPU мс.
3. **Інспекція кадрів, ресурсів і шейдерів (RenderDoc з вимкненим FG):**
   - Windows: запускати з **FG Off** та `FSR 3.1.2` або `TAAv2` (`[RenderDoc] EnableAnnotations=1`, `[Overlay] DEV=1`), оскільки NGX і D3D12 FG автоматично обходяться під `renderdoc.dll` `[VERIFIED: docs/linux-proton-and-renderdoc-research.md §3.2]`.
   - Linux/Proton: `WINEDLLOVERRIDES="dxgi=n,b" ENABLE_VULKAN_RENDERDOC_CAPTURE=1 DXVK_DEBUG=markers %command%` (`DXVK_ASYNC=0` для повного захоплення пайплайнів).
4. **CPU-профілювання та накладні витрати хуків (ETW/WPA, `EDPE PROFILE_SUB`, `hookbench`):**
   - Увімкнути `[Debug] EnableProfiler=1` в `edpe.ini` для збору 120-кадрових медіан/p95/max по підзонах (`map`, `om`, `draw`, `wmCap`, `defVp`, `upscaleHook`).
   - Для глибокого аналізу lock contention, kernel waits та драйверних витрат D3D11 — зняти 15-секундний ETW-трейс (WPR `CPU` + `DirectX`) і проаналізувати у **Windows Performance Analyzer (WPA)**.
   - Для ізольованих мікробенчмарків vtable/detour хуків — використовувати `hookbench` (у гілці `feat/hookbench` після мерджу в `master`).
5. **Обов'язкові автоматичні перевірки перед PR:**
   - `ctest --test-dir build-ninja --output-on-failure`
   - `python3 tests/check_linux_shaders.py` (та `--vkd3d` у Linux CI) для будь-яких HLSL/DXBC змін.

### 7.3 Шаблон фіксації результатів (Before / After)

```markdown
### Benchmark Record: <ID> (<Назва>)
- **Дата / Коміт EDPE / Білд Elite:** YYYY-MM-DD / `<sha>` / `4.5.x (<build>)`
- **Конфігурація:** GPU + драйвер, CPU, ОС / Proton + DXVK версія, роздільність, Upscaler + Mode, FG On/Off
- **Сцена:** Сцена <A/B/C/D/E> (`60 s` / `30 min`)
- **До (Baseline):** Avg FPS | 1% Low | 0.1% Low | Target Pass GPU ms | CPU Hook ms | VRAM MB
- **Після (Candidate):** Avg FPS | 1% Low | 0.1% Low | Target Pass GPU ms | CPU Hook ms | VRAM MB
- **Дельта:** `+X.X%` Avg | `+X.X%` 1% Low | `-X.XX ms` Pass | `-X.XX ms` CPU | `±X MB` VRAM
- **Валідація:** D3D11 Debug Layer (0 errors) | RenderDoc visual diff (clean) | `check_linux_shaders.py` (pass)
- **Вердикт:** `GO` / `NO-GO` (причина)
```

---

## 8. Rejected / Low-ROI / Out-of-Scope (Kill-List)

Перелік підходів, які перевірено й відхилено, щоб уникнути повторних витрат часу:

| Відхилений підхід | Причина відхилення (`NO-GO`) | Джерело / Доказовість |
| :--- | :--- | :--- |
| **Глобальна обгортка `D3D11On12` для всього пайплайну Cobra** | Додає значний CPU/driver translation overhead, ламає сумісність із DXVK/Proton і поступається точковому `D3D11D3D12Bridge` + нативному D3D11 Flip Model (`PRES-01`). | `[VERIFIED: docs/elite_dangerous_optimization_roadmap.md §5, docs/phase-17-low-latency-framework-research.md]` |
| **Евристичне відсікання `DrawIndexed` за `indexCount` / розміром у D3D11 proxy** | Стіни, двері й великі оклюдери часто мають малу кількість трикутників; відсікання за `indexCount` викликає light-leaking і popping геометрії. Безпечний culling можливий лише через engine admission (як у `station_opt`). | `[VERIFIED: docs/elite_dangerous_optimization_roadmap.md §5]` |
| **Фільтрація `ClearRenderTargetView` / `ClearDepthStencilView`** | Потребує безпомилкового трекінгу всіх записів через aliased views, UAV, `Copy*`, `Resolve`, `GenerateMips` і Flip-Model `Present`; єдиний пропущений dirty-стан псує кадр при мізерному ROI. | `[VERIFIED: docs/elite_dangerous_optimization_roadmap.md §5]` |
| **Безумовне блокування або підміна `D3D11_MAP_READ` на буферах гри** | Повернення застарілих чи фіктивних даних ламає CPU-запити гри (occlusion readback, скріншоти, внутрішню логіку). Дозволено лише профілювання та zero-collision промоушн `UpdateSubresource*` (`MEM-01`/`GPU-04`). | `[VERIFIED: docs/elite_dangerous_optimization_roadmap.md §5]` |
| **NVIDIA DLSS-RR / AMD FSR Ray Regeneration / NRD / OIDN** | Ray-tracing денойзери не мають сенсу для суто растеризаційного D3D11 рушія Cobra без DXR і вимагають pre-lighting демодульованих сигналів. | `[VERIFIED: PLAN.md §4 Phase 18, docs/phase-18-nvidia-dlss-rr-research.md]` |
| **Пропуск `OutDepth` (`EDPE_CanonicalDepth`) у `MotionPass` для FSR 4 / XeSS / FG** | Регресійна пастка: без `R32_FLOAT` `OutDepth` FSR 4, XeSS і FG втрачають `CopyResource` fast path і запускають окремий 12 B/px depth-extract compute pass. Безпечно лише для `BasicTaa` при `FG=Off`. | `[VERIFIED: docs/v0.8.2-optimizations.md §2 #3]` |
| **Оптимізація NPC AI, navmesh, фізики, мережі або P2P-інстансингу в `EliteDangerous64.exe`** | Поза межами рендерингу, недоступно з D3D11, несе неприйнятний ризик крашів, десинхронізації та порушення ToS/античіту. | `[VERIFIED: PLAN.md §1, docs/elite_dangerous_optimization_roadmap.md §5]` |
| **Патчинг пропрієтарних vendor DLL (`sl.interposer.dll`) або зворотний чейнінг через `dinput8.dll` / ASI Loader** | Конфліктує з `src/input_hook.cpp` (`DINPUT8.dll`), ламає ранній DXGI factory hook (`PRES-01`), ламає простоту `WINEDLLOVERRIDES="dxgi=n,b"` під Proton і несе юридичні/стабільнісні ризики. | `[VERIFIED: docs/phase-19-mod-compatibility-research.md]` |
| **Безумовні shader-hash патчі без fail-open і сигнатурної валідації** | Ламаються при кожній перекомпіляції `.arc` архівів Frontier; кожна DXBC-заміна зобов'язана валідувати сигнатуру й тихо відкочуватися на ванільний шейдер. | `[VERIFIED: docs/elite_dangerous_optimization_roadmap.md §5]` |
