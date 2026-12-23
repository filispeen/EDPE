# ENG-01 Design & Research Gate: Runtime Render-Scale Switching (No Restart)

- **Дата аудиту:** 2026-12-23
- **Статус Research Gate:** **`CONDITIONAL-GO`**
  - Статичний аналіз `EliteDangerous64.exe` (build `337764`) повністю підтвердив механізм зміни рендер-скейлу в рантаймі без перезапуску гри та відсутність рушійного нижнього клампа `0.5f` на `SSAAMultiplier`.
  - Реалізація оформлюється як opt-in прототип під `[Experimental] LiveRenderScale=0` (вимкнено за замовчуванням до живого тесту 10 послідовних перемикань у грі across DLSS / FSR / XeSS / TAAv2 / FG).
- **Пов'язані документи:** [game-optimization-opportunities.md](game-optimization-opportunities.md), [runtime_rva_resolver_design.md](runtime_rva_resolver_design.md)

## 1. Ідентифікація цільового бінарника та докази REA

- **Файл:** `EliteDangerous64.exe` (Odyssey 4.5.x, build `337764`)
- **SHA-256:** `b1e9c86ca6c3d7ea693cc86972562cedd6251702b19d1e1565b37108378ae8ae`
- **Розмір на диску:** `104,334,336` байт
- **PE32+:** `ImageBase=0x140000000`, `TimeDateStamp=0x6B2311B2`, `SizeOfImage=0x064DC000`, `.text=0x1000..0x4E63F3E`
- **REA `inspect-pe-unwind-ranges`:**
  - `evidence_id`: `ev_a4dca162e8adabcd72ce67c474771380fc7655570f852d12f4ca6fc2f7d467b0`
  - `.pdata` RVA: `0x611E000`, розмір: `3,075,432` B
  - Записів: **`256,286`** (`137,869` primary, `118,417` chained `UNW_FLAG_CHAININFO`, `0` unknown, `0` issues)

## 2. Строкові ключі та повний ланцюжок Cobra

### 2.1 `.rdata` рядки
| RVA | Рядок | Примітки |
| :--- | :--- | :--- |
| `0x053A13F0` | `"SSAAMultiplier"` | XML ключ у `Custom.*.fxcfg` |
| `0x053A1600` | `"gSSAAMultiplier"` | Шейдерний глобал `[gfxState + 0x359C] * [gfxState + 0x35A0]` |
| `0x053A1610` | `"gSSAAMultiplierSqrt"` | `sqrt(gSSAAMultiplier)` |
| `0x053A11E8` | `"UpscalingQuality"` | `int` індекс `2` (`0x288B3D0`), `+0x1C` у `GraphicsSettings` (`+0x3444` у `gfxState`) |
| `0x056CD038` | `"$UPSCALINGMODE_NORMAL;"` | UI рядок |
| `0x056CD050` | `"$UPSCALINGMODE_FFXCAS;"` | UI рядок |
| `0x056CD068` | `"$UPSCALINGMODE_FFXFSR;"` | UI рядок |

### 2.2 Повний пайплайн від XML/UI до перебудови Render Targets
1. **`GraphicsSettings::ctor` (`RVA 0x28417C0`):** ініціалізує 5 float-трійок `{value, min, max}` починаючи з `+0x124`:
   - `i=0` (`+0x124`, `LODDistanceScale`): `val=1.0f`, `min=0.5f` (`0x4E90D78`), `max=1.0f`
   - `i=1` (`+0x130`, `HMDRenderTargetMultiplier`): `val=1.0f`, `min=0.5f`, `max=2.0f` (`0x4E9AB24`)
   - **`i=2` (`+0x13C`, `SSAAMultiplier`):** `val=1.0f`, **`min=FLT_EPSILON`** (`0x34000000 = 1.1920929e-7f` @ `0x5119AD8`), **`max=FLT_MAX`** (`0x7F7FFFFF`)
2. **`GraphicsSettings::LoadFromXml` (`RVA 0x289E110`, span `0x1B8`, 1 chunk)** і **`SaveToXml` (`RVA 0x28DBE20`, span `0x15E`, 1 chunk):** читають/пишуть `+0x13C`, клампують до `[+0x140, +0x144]` (`[FLT_EPSILON, FLT_MAX]`).
3. **UI Apply (`RVA 0x48F69F0`, виклик @ `0x48F6B8D`):** викликає віртуальний `SetSSAAMultiplier` (`RVA 0x28BF750`, leaf, vtable `.rdata 0x0539EAD8`):
   - `gfxState = *(void**)(this + 0x18)` (той самий об'єкт, що `*(void**)(renderSystem + 0x1180)`).
   - `gfxState + 0x3428` містить вбудовану структуру `GraphicsSettings`.
   - `SetSSAAMultiplier` записує кламповане значення в `gfxState + 0x3564` (`0x3428 + 0x13C`).
4. **`ApplyGraphicsSettings` (`RVA 0x285EE00`, span `0x354`, 5 `CHAININFO` чанків):** порівнює `[gfxState + 0x359C]` (`active`) vs `[gfxState + 0x3564]` (`requested`). Якщо значення відрізняються — ставить **`*(uint8_t*)(renderSystem + 0x10C8) = 1`** (`m_dirtyRenderTargets`).
5. **`RenderFrame` (`RVA 0x28D0100`, span `0x17E2`, 1 chunk):**
   - Сигнатура: `void __fastcall RenderFrame(void* renderSystem /* RCX */, float dt /* XMM1 */)`.
   - Потік: **render thread**, викликається раз на кадр.
   - На `+0x155` (`0x28D0255`): читає `[gfxState + 0x3564]`, порівнює з `1.0f`, викликає `SetSsaaActive` (`0x28D76E0`).
   - На `+0x7B2` (`0x28D08B2`): `or byte ptr [renderSystem + 0x10C8], cl`; якщо не нуль — синхронно викликає **`RebuildRenderTargets` (`RVA 0x28D70A0`)** перед малюванням кадру.
6. **`RebuildRenderTargets` (`RVA 0x28D70A0`, span `0x632`, 1 chunk):**
   - Сигнатура: `void __fastcall RebuildRenderTargets(void* renderSystem /* RCX */)`.
   - Скидає `*(uint8_t*)(renderSystem + 0x10C8) = 0`.
   - Копіює `[gfxState + 0x359C] = [gfxState + 0x3564]`.
   - Читає розмір вікна/свопчейну `(outputW, outputH)` (`r11d, r10d`) і зберігає у `resMgr = *(void**)(renderSystem + 0x11C8)` за офсетами `+0x40` / `+0x44`.
   - Обчислює внутрішню роздільну здатність рендеру і зберігає в `resMgr + 0x30` / `+0x34`.
   - Викликає `ResizeRenderTargetPool` (`0x28BE9C0`) -> `0x28D6EA0` -> per-view `0x28F3530` -> `ResizeTexture` (`0x06CA5C0`) для перестворення G-Buffer, Depth, Post-FX і quarter-res (`renderW >> 2`, `renderH >> 2` у `0x28F37E0`) таргетів.
7. **`UpdateShaderSSAA` (`RVA 0x28CF990`, span `0x76E`, 1 chunk):** оновлює `gSSAAMultiplier` (`[gfxState + 0x359C] * [gfxState + 0x35A0]`) і `gSSAAMultiplierSqrt` (`sqrt(...)`).

### 2.3 Карта перевірених офсетів
| Структура | Офсет | Тип | Призначення |
| :--- | :--- | :--- | :--- |
| `RenderSystem` | `+0x10C8` | `uint8_t` | `m_dirtyRenderTargets` (скидається в `RebuildRenderTargets`) |
| `RenderSystem` | `+0x1180` | `void*` | `gfxState` |
| `RenderSystem` | `+0x11C8` | `void*` | `resMgr` |
| `gfxState` | `+0x3564` | `float` | `requestedSSAAMultiplier` |
| `gfxState` | `+0x3568` | `float` | `ssaaMin` (`FLT_EPSILON`) |
| `gfxState` | `+0x356C` | `float` | `ssaaMax` (`FLT_MAX`) |
| `gfxState` | `+0x359C` | `float` | `activeSSAAMultiplier` |
| `gfxState` | `+0x35A0` | `float` | `heightScale1080` (`float(renderH) / 1080.0f`) |
| `resMgr` | `+0x30` | `uint32_t` | `renderWidth` |
| `resMgr` | `+0x34` | `uint32_t` | `renderHeight` |
| `resMgr` | `+0x40` | `uint32_t` | `outputWidth` (window / swapchain) |
| `resMgr` | `+0x44` | `uint32_t` | `outputHeight` (window / swapchain) |

## 3. Аудит клампа `0.5f` та формула `renderW x renderH`

- **Клампу `0.5f` на `SSAAMultiplier` у рушії НЕМАЄ.**
  - Константи `0.5f` (`0x3F000000` @ `0x4E90D78`) використовуються лише для `LODDistanceScale` (`+0x124`) та `HMDRenderTargetMultiplier` (`+0x130`).
  - Значення `0.50x` як мінімум для `Supersampling` — це виключно обмеження списку UI (`uiInt / 100.0f` у `0x48E1E51..0x48E1EAE`).
  - Жодного бінарного патчу клампа не потрібно, щоб задавати `0.333333f` (Ultra Performance).
- **Точна формула Cobra (`0x28D71E7..0x28D722A` і `0x2895389..0x28953BA`):**
  ```cpp
  renderW = static_cast<uint32_t>(static_cast<float>(outputW) * scale); // cvttss2si (усічення до нуля)
  renderH = static_cast<uint32_t>(static_cast<float>(outputH) * scale); // cvttss2si (усічення до нуля)
  ```
  - Без округлення і без вирівнювання до кратних `2`/`4`/`8`/`16` (`0x28EBB20` записує значення без змін).
- **Оцінка ризиків для `< 0.5f` (до `0.333333f`):**
  | Базовий розмір вікна | `scale = 0.333333f` (`cvttss2si`) | Quarter-res (`>> 2`) | Коментар |
  | :--- | :--- | :--- | :--- |
  | `1920x1080` | `639x359` | `159x89` | Без нульових міпів/ділень на нуль |
  | `2560x1440` | `853x479` | `213x119` | Без нульових міпів/ділень на нуль |
  | `3840x2160` | `1279x719` | `319x179` | Без нульових міпів/ділень на нуль |
  - **Знайдений дефект у самому EDPE:** старий `isMainSceneMrtDepth()` у `src/context_census.cpp` вимагав `dd.Width >= outW / 3 && dd.Height >= outH / 3`. Через усічення `cvttss2si` (`639 < 640`, `479 < 480`, `1279 < 1280`) режим Ultra Performance міг бути помилково відкинутий. Виправляється у Stage 2 через `edpe::isMainSceneDepthSizeValid()`.
  - Мінімальний запобіжник EDPE: `renderW >= 256 && renderH >= 144` (`clampRenderScale()`).

## 4. Потокова безпека та архітектура двосторонньої синхронізації

- **Потоки:** UI-меню гри змінює `gfxState + 0x3564` на main/UI-потоці; `RenderFrame` і `RebuildRenderTargets` виконуються **на render thread** синхронно в одному кадрі.
- **Схема синхронізації (`edpe::RenderScaleSync`):**
  - Єдиним джерелом правди для цільової роздільної здатності завжди є `windowW x windowH` (`resMgr + 0x40/+0x44` / swapchain), НІКОЛИ не попередня внутрішня роздільна здатність.
  - **Подвійне масштабування `(game_window * SSAA) * EDPE_R_SCALE` неможливе:** EDPE або пише один `effectiveScale` у `gfxState + 0x3564` і виставляє `renderSystem + 0x10C8 = 1`, або спостерігає вже помножений грою `depthDesc.Width x depthDesc.Height` без повторного множення.
  - **Захист від петлі зворотного зв'язку:** після запису `scaleToWrite` (`edpe_ui` або `drs`) активується `echoSuppressActive_` до моменту, поки `activeSSAAMultiplier` не дорівнюватиме `echoExpectedScale_`. Будь-яка реальна зміна користувачем у меню гри негайно скидає приглушення та синхронізує EDPE UI (`game_menu`, відповідний пресет або `Custom (X.XXx)`).
  - **Fail-open:** при помилці резолву (`matches != 1`), невалідному вказівнику, помилці sanity-check (`minScale`, `maxScale`, `outW/H`) або SEH-помилці хук миттєво йде в stand-down і EDPE повертається до штатного `Custom.*.fxcfg`.

## 5. Верифіковані сигнатури (`edpe::rva_resolver`)

Повний скан усіх `256,286` `.pdata`-записів `EliteDangerous64.exe` (build `337764`) без раннього виходу:

| Хук | RVA | Span | Чанків (`CHAININFO`) | Довжина паттерна | Body Witnesses | `Matches` |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `RenderFrame` | `0x28D0100` | `0x17E2` | `1` | `58B` | `0x3564@+0x159`, `0x10C8@+0x7B5` | **`1`** |
| `RebuildRenderTargets` | `0x28D70A0` | `0x0632` | `1` | `62B` | `0x10C8@+0x24`, `0x3564@+0x11A`, `0x359C@+0x122` | **`1`** |

- Прологи обох функцій у перших 24 байтах не містять RIP-relative інструкцій, тому релокація трамплінів у `code_hook.h` безпечна.
- Жодного використання `RtlLookupFunctionEntry()` у циклі; пошук виконується напряму по `.pdata` з `UNW_FLAG_CHAININFO`.

## 6. Критерії приймання для переведення у `GO` (живий тест)

Opt-in прапорець: `[Experimental] LiveRenderScale=1` у `edpe.ini`.

1. 10+ послідовних перемикань (`1.0x -> 0.67x -> 0.58x -> 0.50x -> 0.333x -> 0.75x -> 1.0x`) у грі без перезапуску.
2. Перевірка на DLSS, FSR 3.1.2 / FSR 4, XeSS, TAAv2 та активному FG (DLSS-G / FSR FG).
3. Підтвердити за `edpe.log`:
   - `EDPE [RenderScale]: source=game_menu|edpe_ui|drs window=WxH scale=prev->next render=rWxH switchMs=X.X reset=1`
   - `switchMs < 250 ms`, `0` крашів, `0` чорних екранів, `0` витоків VRAM, коректна двостороння синхронізація з меню `Graphics > Supersampling`.

## 7. Результати живого тесту (build `337764`) і фікс спалаху експозиції

- **Перший живий тест (`a565dbf`, PID `10904`, `2560x1440`, RTX 3060):**
  - Встановлено `tier=1 (profile)` (`RenderFrame=0x28D0100`, `RebuildRenderTargets=0x28D70A0`) за `0.02 ms` через near jump relay stubs (`FF 25 <abs64>` — усунуто `> 2 GB` rel32 відмову `commitPatch`).
  - **30+ живих перемикань** (`1.000 -> 0.667 -> 0.580 -> 0.500 -> 0.333 -> 1.000`, включно з `853x479` на DLSS і FSR 3.1) виконані за **`25.2–28.9 ms`** (`<< 250 ms`), **0 fault'ів / stand-down**, коректна двостороння синхронізація (`game_menu` і `edpe_ui`).
- **Виявлена причина ~1-секундного спалаху яскравості при перемиканні:**
  - Усередині `RebuildRenderTargets` (`0x28D70A0`) Cobra викликає `HdrEffect::resize` (`0x3595B60`) для кожного `HdrEffect*` у `renderSystem + 0x118 + i*8` (`i = 0..3`).
  - При зміні розмірів `HdrEffect::resize` знищує старий `HdrPostProcessResources` (`0xB40` B за `*(hdrEffect + 0xD8)`) і створює новий (`0x358D9B0`), скидаючи:
    - CPU `m_currentLuminance` (`+0x8C`) і `m_adaptedLuminance` (`+0x90`, лишається `0.0001f` за замовчуванням) у `0.0001f` (`0x38D1B717`).
    - GPU **`6×1` `ID3D11Texture2D`** eye adaptation (`*(hdrRes + 0xA60)` → `*(cobraTex + 0x140)`, `SysMemPitch=24B`, створена за `0x359291C..0x35929B5`) у нулі (`0x557C530`).
- **Виправлення (`src/cobra_render_scale_hook.h/.cpp`, zero new hooks, fail-open):**
  - До `origRebuildRenderTargets` зберігаються `+0x8C`, `+0x90` та GPU-копія `6×1` `ID3D11Texture2D` (`CopyResource` у тимчасову `D3D11_USAGE_DEFAULT` текстуру; `oldTex` відпускається до виклику `orig`) після перевірки відбитка `+0x80=0.0001f`, `+0x84=10000.0f`, `+0x88=5000.0f`.
  - Після `origRebuildRenderTargets`, якщо `newHdrRes != oldHdrRes` і відбиток збігається, незалежно відновлюються `+0x8C` (якщо `> 0.0001f`) і `+0x90` (якщо `> 0.0001f`).
  - Оскільки `HdrPostProcessResources::ctor` (`0x358D9B0`) залишає `[newHdrRes + 0xA60] = nullptr`, а сама `6×1` `ID3D11Texture2D` створюється **ліниво на першому кадрі** всередині `0x35919E0` (`span=0x29E3`), GPU-копія відновлюється через відкладений гард у вже існуючому `observedCreateTexture2D` (hot path — один relaxed atomic load) до першого звернення compute-шейдера eye adaptation. У лог виводиться `eyeAdapt=%u/%u` (`cpu/captured`) і `eye-adaptation restored on CreateTexture2D (...)`.
  - Будь-яка невідповідність відбитка чи SEH-помилка тихо пропускає відновлення без інкременту лічильника fault'ів.

## 8. Dynamic Resolution Scaling (DRS)

- **Статус:** `LiveRenderScale` переведено в режим за замовчуванням без тогла `[Experimental] LiveRenderScale` (fail-open збережено). Над ним реалізовано чистий контролер DRS ([src/drs_controller.h](../src/drs_controller.h)) із тестами ([tests/drs_controller_test.cpp](../tests/drs_controller_test.cpp)).
- **Дискретна драбина масштабів:** `{ 0.333333, 0.40, 0.45, 0.50, 0.58, 0.666667, 0.75, 0.85, 1.00 }` (фільтрується до `[MinScale, MaxScale]`). Це запобігає тротлінгу `RebuildRenderTargets` (~24–29 мс на RTX 3060) від дрібних флуктуацій часу кадру.
- **Імунітет до спайку перебудови:** після будь-якої зміни масштабу перші `6` кадрів (`kDrsPostSwitchSettleFrames`) ігноруються, щоб ~25 мс stall не спричинив каскадного падіння роздільної здатності.
- **Виключення паузи FrameLimiter:** час реальної роботи рахується як `max(0.5, frameDeltaMs - lastWaitMs)`, тому активний лімітер FPS не сприймається як навантаження GPU.
- **Цільовий FPS — завжди відрендерений (pre-FG):** ручний `TargetFps` (`[30, 360]`) або `Auto` (`0.0`): бере `effectiveGameCapFps` (уже з урахуванням VRR і FG-множника) або `displayRefreshHz / fgMultiplier` при активному FG, fallback `60 FPS`.
- **Гістерезис, CPU-bound захист та anti-ping-pong:**
  - Асиметрична EMA (`alphaDown = 0.20`, `alphaUp = 0.10`), мертва зона `[0.80, 1.05] * budgetMs`.
  - Вниз: `> 1.05x` протягом `0.50 с` (cooldown `1.50 с`; `2` сходинки при `> 1.35x`).
  - Вгору: `< 0.80x` протягом `2.00 с` (cooldown `3.00 с`, подвоюється до `10.0 с` при реверсі протягом `6.0 с`).
  - CPU-bound hold: якщо після зменшення масштабу `emaWorkMs` покращився менш ніж на `3%` за `0.50 с` після стабілізації, подальші зниження блокуються на `8.0 с`.
- **Конфігурація (`edpe.ini`, секція `[DRS]`):** `Enabled=0`, `TargetFps=0.0`, `MinScale=0.500`, `MaxScale=1.000`.
- **Умови паузи (stand-down):** вимкнений DRS, неактивний/невалідний `LiveRenderScale`, не-SR бекенд (`None` / `TAA` / `BasicTaa`), меню/завантаження, режим карти, оклюзія, відсутність scene depth. Зовнішня зміна `game_menu` переякорює DRS із cooldown `3.0 с`.
- **Інваріант без подвійного масштабування:** кожен запит `DrsController` передає один множник відносно `windowW x windowH` у `LiveRenderScaleHook::requestScale(..., RenderScaleSource::kDrs)`.
