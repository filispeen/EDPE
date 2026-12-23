# Design Doc: Runtime `.pdata` RVA Resolver для EDPE

**Статус:** Implemented (`5f54e38`, `7d4958c`, `5cd7a4e`)  
**Цільовий проєкт:** EDPE (`src/rva_resolver.h`, `src/rva_resolver.cpp`, `src/cobra_camera_inject.h`, `src/station_opt_hooks.h/.cpp`)  
**Дата:** 2026-12-21  

## 1. Контекст і проблема

EDPE встановлює 9 engine-хуків у `EliteDangerous64.exe`:

- 1 хук у `src/cobra_camera_inject.h` — Cobra view-constant refresh (`kViewConstRefreshEntryRva`).
- 8 хуків у `src/station_opt_hooks.h` — `AdmissionStore`, `rigVeto`, `ProducerB[0..1]`, `PadReader[0..3]` (`r0..r3`).

Як показав перехід між мінорними патчами Odyssey 4.5 (`337337 → 337574 → 337764`), кожен хотфікс Frontier зміщує RVA усіх 9 функцій на `0x60`..`0x1AA0` байт, хоча **всі 9 функцій залишаються `IDENTICAL` або `RELOC-ONLY`** (змінюються лише відносні `rel32`/RIP-зсуви, а прологи, регістри, ABI й офсети полів у структурах не змінюються).

Через хардкод-RVA після кожного мінорного оновлення гри обидві підсистеми переходять у fail-closed stand-down до випуску нового патчу EDPE.

## 2. Цілі та не-цілі

### Цілі
- **Автоматичне переживання мінорних патчів гри** без оновлення EDPE для всіх 9 engine-хуків.
- **Fail-closed гарантія:** жоден хук не може бути встановлений при `0` або `≥ 2` збігах (`uniqueness == 1`), а також без проходження witness/prologue-верифікації.
- **Мінімальний вплив на час старту:**
  - теплий запуск (кеш або відомий профіль): `< 1 мс`;
  - холодний запуск після мінорного патчу (вікно `.pdata`): `< 5 мс`;
  - холодний запуск при великому зсуві (повний `.pdata` скан): `< 50 мс`.
- **Повна сумісність із Windows і Linux/Proton (Wine)** та нуль зовнішніх залежностей (чистий C++20 + стандартні PE-структури).
- **100% покриття чистої логіки юніт-тестами (CTest)** без запуску гри.

### Не-цілі
- Не вирішує **мажорні зміни ABI або layout-у структур** (наприклад, переїзд параметра камери з `RCX` у `R8` або зміна офсетів `+0x18`/`+0x208`/`+0x234`). У таких випадках резолвер зобов'язаний повернути `not_found` і перевести підсистему в stand-down.
- Не замінює оновлення **FNV-1a-64 хешів DXBC-шейдерів** при перекомпіляції `*.arc` архівів.
- Не вводить евристичне «вгадування» (fuzzy scoring без жорсткого контракту) — лише точні масковані сигнатури та структурні witness-перевірки.

## 3. Архітектура `edpe::rva_resolver`

### 3.1. Нові файли
- `src/rva_resolver.h` — чисті структури даних, PE/`.pdata` парсер (працює поверх довільного буфера в пам'яті для тестування), інтерфейс маскованого матчингу, чотирирівневий резолвер.
- `src/rva_resolver.cpp` — Win32-обгортка над поточним модулем (`GetModuleHandleW(nullptr)`, `VirtualQuery`), читання/запис дискового кешу через `src/atomic_file.h`, діагностика через `EdpeLog()`.
- `tests/rva_resolver_test.cpp` — CTest-набір на синтетичних `.pdata` таблицях і mock-буферах.
- `tools/extract_hook_signatures.py` — офлайн-утиліта для генерації й перевірки унікальності маскованих сигнатур на знятих бінарниках `EliteDangerous64.exe`.

### 3.2. Чотирирівнева схема резолюції (Tier 0 → Tier 3)

Кожен запит на резолюцію функції (або групи функцій) виконується строго зверху вниз:

| Tier | Джерело RVA | Очікуваний час | Правило прийняття |
| :--- | :--- | :--- | :--- |
| **Tier 0** | Дисковий кеш (`edpe_rva_cache.ini`) за ключем `(TimeDateStamp, SizeOfImage, SchemaVersion)` | `< 0.5 мс` | Обов'язкова повна переперевірка верифікатором/сигнатурою на живому `.exe`. Кеш — лише підказка, ніколи не сліпа довіра. |
| **Tier 1** | Вбудовані профілі відомих білдів (`337764`, `337574`, `337337`) | `< 0.5 мс` | Точний `.pdata` entry + верифікатор/сигнатура. |
| **Tier 2** | Локальне вікно `.pdata` (`[anchor - 256 KB, anchor + 256 KB]`) бінарним пошуком навколо найновішого відомого RVA | `1–5 мс` | Сканується **все** вікно (не зупиняємося на першому збігу). Приймається лише при `matches == 1`. |
| **Tier 3** | Повний прохід по таблиці `.pdata` в межах `.text` | `15–45 мс` | Сканується **вся** таблиця. Приймається лише при `matches == 1`. При успіху результат зберігається в Tier 0 кеш. |

> **Критичний інваріант щодо `.pdata`:** не викликати `RtlLookupFunctionEntry()` у циклі на десятки тисяч функцій (вона бере внутрішній lock таблиці функцій ОС). Замість цього одноразово читаємо `IMAGE_DIRECTORY_ENTRY_EXCEPTION` (`RUNTIME_FUNCTION[]`) напряму з PE-заголовка `EliteDangerous64.exe` в пам'яті. Таблиця гарантовано відсортована за `BeginAddress` згідно зі специфікацією PE32+ x64, що дає `O(log N)` для бінарного пошуку вікна Tier 2 та лінійний cache-friendly прохід без системних викликів для Tier 3.

### 3.3. Обробка `UNW_FLAG_CHAININFO` (MSVC shrink-wrapping)
Як уже виявлено в Issue #54 для `0x594B10`, MSVC може розбивати одну функцію на кілька `RUNTIME_FUNCTION`-записів із прапором `UNW_FLAG_CHAININFO`.

- При скануванні `.pdata` записи, чий `UNWIND_INFO.Flags` містить `UNW_FLAG_CHAININFO`, **пропускаються як кандидати на точку входу** (це хвостові чанки, не входи функцій).
- Для кожного первинного входу повний span функції обчислюється через існуючий `resolveChainedFunctionSpan()` (виноситься зі `src/cobra_camera_inject.h` у `src/rva_resolver.h` для спільного використання).

### 3.4. Модель сигнатур (`MaskedPattern`)

```cpp
struct MaskedPattern {
    const uint8_t* bytes;
    const uint8_t* mask;   // 0xFF = exact byte, 0x00 = wildcard (rel32 / RIP disp32)
    uint16_t length;       // типово 32..64 байти від початку функції
    uint16_t minFuncSize;  // мінімальна довжина RUNTIME_FUNCTION (0 = не перевіряти)
    uint16_t maxFuncSize;  // максимальна довжина RUNTIME_FUNCTION (0 = не перевіряти)
};
```

Правила формування маски (`tools/extract_hook_signatures.py`):
- **Фіксуємо (`0xFF`):** усі префікси, опкоди, `ModRM`/`SIB`, регістрові індекси, негайні константи розміру стека, а також **офсети полів у структурах** (`[reg + disp8/disp32]`, де `reg != RIP`).
- **Маскуємо (`0x00`):** 4-байтові `rel32` операнди в `call rel32` (`E8`), `jmp rel32` (`E9`), `jcc rel32` (`0F 80..8F`) та 4-байтові `disp32` у `RIP`-relative адресації (`ModRM` із `mod == 00 && rm == 101`).

Така маска інваріантна до всіх `RELOC-ONLY` змін між хотфіксами, але негайно відхиляє функцію при зміні регістра, ABI або офсета поля структури.

## 4. Контракти для всіх 9 хуків EDPE

### 4.1. Зведена таблиця хуків

| Підсистема | Хук | Build `337764` RVA | Ризик колізії прологу | Верифікатор для Tier 2/3 |
| :--- | :--- | :--- | :--- | :--- |
| Cobra Camera | `viewConstRefresh` (4.5+, `R8`) | `0x0594B70` | Низький | Існуючий `verifyRefreshFunctionBytes()` (пролог + камера-офсети `+0x250/+0x28C/+0x290/+0x220..`) + опційно `MaskedPattern` перших 32 байт |
| StationOpt | `AdmissionStore` | `0x439FEA0` | Дуже низький | Існуючий `verifyStoreInstall()` (16B пролог + 4 witness-офсети `+0x29/+0x5D/+0x5C7/+0x5DD`) |
| StationOpt | `rigVeto` | `0x43A8E80` | Середній | Новий `MaskedPattern` (48–64B) + witness на `+0x3A8`/`+0x370`/`+0x629` у тілі |
| StationOpt | `ProducerB[0]` | `0x43A0C60` | Середній | Новий `MaskedPattern` (48–64B) |
| StationOpt | `ProducerB[1]` | `0x370ED20` | Середній | Новий `MaskedPattern` (48–64B) |
| StationOpt | `PadReader[0]` (`r0`) | `0x12F0900` | Високий (6B пролог) | Новий `MaskedPattern` (32–64B) + `minFuncSize`/`maxFuncSize` |
| StationOpt | `PadReader[1]` (`r1`) | `0x12F7D90` | Високий (6B пролог) | Новий `MaskedPattern` (32–64B) + кластерний sanity-check `r1/r2/r3` |
| StationOpt | `PadReader[2]` (`r2`) | `0x12F7BF0` | Високий (6B пролог) | Новий `MaskedPattern` (32–64B) + кластерний sanity-check `r1/r2/r3` |
| StationOpt | `PadReader[3]` (`r3`) | `0x12F8130` | Високий (6B пролог) | Новий `MaskedPattern` (32–64B) + кластерний sanity-check `r1/r2/r3` |

### 4.2. Інтеграція з `src/cobra_camera_inject.h`
1. Спочатку Tier 0 (кеш) → Tier 1 (`kCandidates`: `337764`, `337574`, `337337`, legacy).
2. Якщо жоден кандидат не пройшов — запускаємо Tier 2 (`±256 KB` навколо `0x0594B70`), далі Tier 3 (повний `.pdata`) із предикатом `verifyRefreshFunctionBytes(..., cameraInR8 = true)`.
3. При `matches == 1` — встановлюємо gate-first хук як зазвичай і пишемо в кеш. При `0` або `≥ 2` — переходимо на D3D11 CB fallback із явним логом причини.

### 4.3. Атомарна інтеграція з `src/station_opt_hooks.cpp`
`StationOpt` має 8 взаємозалежних хуків, тому діє правило **all-or-nothing**:
1. Tier 0 (кеш) → Tier 1 (`kBuildProfiles`: `337764`, `337574`, `337337`).
2. Якщо жоден профіль не підійшов — резолвимо кожен із 8 хуків через Tier 2 → Tier 3.
3. **Додатковий кластерний інваріант:** для `r1`, `r2`, `r3` перевіряємо, що `max(r1, r2, r3) - min(r1, r2, r3) <= 0x2000` (у всіх білдах 4.5.x вони лежать у межах `0x540` байт один від одного).
4. Якщо **хоча б один** із 8 хуків повернув `not_found` або `ambiguous` (`matches >= 2`), не патчимо жодного байта і йдемо в stand-down.
5. Якщо всі 8 пройшли з `matches == 1` — встановлюємо хуки (gate-first) і зберігаємо знайдений профіль у `edpe_rva_cache.ini`.

## 5. Формат дискового кешу та логування

### 5.1. `edpe_rva_cache.ini` (поруч з `edpe.ini`, запис через `atomic_file.h`)

```ini
[Executable]
SchemaVersion=1
TimeDateStamp=0x6B2311B2
SizeOfImage=0x064DC000

[CobraCamera]
ViewConstRefresh=0x00594B70
CameraInR8=1

[StationOpt]
AdmissionStore=0x0439FEA0
RigVeto=0x043A8E80
ProducerB0=0x043A0C60
ProducerB1=0x0370ED20
PadReader0=0x012F0900
PadReader1=0x012F7D90
PadReader2=0x012F7BF0
PadReader3=0x012F8130
```

- Невідповідність `SchemaVersion`, `TimeDateStamp` або `SizeOfImage` миттєво інвалідує кеш.
- Відсутність прав на запис (read-only папка) не є помилкою: кеш просто пропускається (fail-open для кешу, fail-closed для хуків).

### 5.2. Діагностика в `edpe.log` (через `EdpeLog()`, ASCII)
- Успіх:
  - `EDPE: RvaResolver PE stamp=0x6B2311B2 imageSize=0x64DC000 pdataEntries=184231`
  - `EDPE: Cobra view-constant refresh resolved via tier=2 (window) RVA=0x594B70 in 2.4 ms`
  - `EDPE [StationOpt]: resolved 8/8 hooks via tier=2 (window) in 4.1 ms; cache updated`
- Stand-down (завжди з точною причиною):
  - `EDPE [StationOpt]: stand-down - hook ProducerB[1] ambiguous (matches=2, tier=3)`
  - `EDPE [StationOpt]: stand-down - hook RigVeto not found (tier=3, scanned=184231 entries in 28.6 ms)`

## 6. Безпека, продуктивність і edge cases

- **Читання пам'яті:** перед зверненням до будь-якого діапазону `.text` одноразово валідуємо межі секції через `VirtualQuery` (щоб не спіймати AV на нестандартному мапінгу або пошкодженому PE).
- **Конфлікт з іншим модом на вході функції:** якщо інший мод уже поставив `E9 rel32` (5-байтний jump) на перші байти функції, пролог не збіжиться і резолвер безпечно поверне `not_found` (stand-down без подвійного патчингу).
- **Wine / Proton:** `EliteDangerous64.exe` завантажується як стандартний PE32+ образ, тому `IMAGE_DIRECTORY_ENTRY_EXCEPTION` у пам'яті доступний напряму без Wine-специфічних розбіжностей.
- **Продуктивність на старті:** сканування `.pdata` викликається ліниво і рівно один раз за сесію (у `cobra_camera_inject` при ініціалізації контексту та в `station_opt_hooks::installHooks`), не блокує `DllMain`.
- **Опція вимкнення для відладки:** у `edpe.ini` під `[Diagnostics]` можна додати `RuntimeRvaScan=1` (за замовчуванням увімкнено; `0` залишає тільки Tier 1 хардкод-профілі).

## 7. План тестування та етапи впровадження

### 7.1. Юніт-тести (`tests/rva_resolver_test.cpp`, CTest)
1. Парсинг синтетичної таблиці `RUNTIME_FUNCTION[]` (перевірка бінарного пошуку вікна, обробки меж `anchor < window`, пропуску `UNW_FLAG_CHAININFO`).
2. `MaskedPattern` матчинг: точний збіг, ігнорування `0x00` wildcard-байтів, відхилення при зміні 1 фіксованого байта, фільтр `minFuncSize`/`maxFuncSize`.
3. **Uniqueness Gate:** `0 matches → kNotFound`, `1 match → kOk`, `2 matches → kAmbiguous` (у межах вікна та при повному скані).
4. **Tier fallback:** зіпсований кеш → Tier 1 → зсунутий RVA на `+0x1800` → Tier 2 знаходить → зсунутий RVA на `+0x200000` → Tier 3 знаходить.
5. **StationOpt атомарність:** 7/8 знайдено, 1 ambiguous → весь набір відхиляється; тест кластерного sanity-check `r1/r2/r3`.
6. **Cache serialization:** round-trip читання/запису, інвалідація при зміні `TimeDateStamp` або `SchemaVersion`.

### 7.2. Поетапна реалізація
- **Stage 1 (Core):** реалізувати `src/rva_resolver.h/.cpp` (PE/`.pdata` reader, `MaskedPattern`, Tier 0–3, кеш) + `tests/rva_resolver_test.cpp` у CMake/CTest.
- **Stage 2 (Cobra Camera):** підключити `rva_resolver` у `src/cobra_camera_inject.h` (використовуючи вже існуючий `verifyRefreshFunctionBytes()`), перевірити в грі при штучно зіпсованому Tier 1 RVA.
- **Stage 3 (StationOpt Signatures):** запустити `tools/extract_hook_signatures.py` на `EliteDangerous64.exe` (build `337764`), верифікувати `matches == 1` на всіх 8 функціях, підключити в `src/station_opt_hooks.h/.cpp`.
- **Stage 4 (Docs & Checklist):** оновити `docs/game_update_checklist.md` (кроки перевірки після хотфіксу скорочуються до перевірки `edpe.log` та `*.arc` SHA-256).

## 8. Верифіковані результати на реальному `EliteDangerous64.exe` (build `337764`)

Прогін `python tools/extract_hook_signatures.py --no-cpp "<EliteDangerous64.exe>"`:

- PE32+: `TimeDateStamp=0x6B2311B2`, `SizeOfImage=0x064DC000`, `.text=0x1000..0x4E63F3E`, `.pdata=256286` записів.
- Усі 9 engine-хуків дали **строго `matches == 1`** на повному скані `.pdata` без раннього виходу:

| Хук | RVA | Chained Span | Чанків (`CHAININFO`) | Довжина паттерна | `Matches` | Примітки |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `ViewConstRefresh` | `0x0594B70` | `0x583` | `9` | `63B` | `1` | `verifyRefreshFunctionBytes()` + `kViewConstRefreshPattern45` (`0x250@+0x57`, `0x230@+0x6B`, `0x220@+0x87`); без паттерна було 13 у Tier 2 / 893 у Tier 3 |
| `AdmissionStore` | `0x439FEA0` | `0x63D` | `7` | `59B` | `1` | `verifyStoreInstall()` (`storeWitness=OK`) |
| `RigVeto` | `0x43A8E80` | `0x2BB` | `7` | `64B` | `1` | `0x3A8@+0xE`, `0x370@+0x140`, `0x629@+0x21E` |
| `ProducerB0` | `0x43A0C60` | `0x3D9` | `3` | `60B` | `1` | `kProducerB0Pattern` |
| `ProducerB1` | `0x370ED20` | `0x630` | `5` | `64B` | `1` | `kProducerB1Pattern` |
| `PadReader0` | `0x12F0900` | `0x97` | `1` | `62B` | `1` | `verifyPadInstall()` + `kPadReader0Pattern` |
| `PadReader1` | `0x12F7D90` | `0x4D` | `1` | `63B` | `1` | `verifyPadInstall()` + `kPadReader1Pattern` |
| `PadReader2` | `0x12F7BF0` | `0x36` | `1` | `54B` | `1` | Кламповано до повного розміру функції `54B` |
| `PadReader3` | `0x12F8130` | `0x5F` | `1` | `63B` | `1` | `verifyPadInstall()` + `kPadReader3Pattern` |

- Кластер `PadReader r1/r2/r3`: `0x12F8130 - 0x12F7BF0 = 0x540 <= 0x2000` -> `OK`.
