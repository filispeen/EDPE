#include "cobra_render_scale_hook.h"

#include "cobra_camera_inject.h"
#include "config.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>

#ifdef _WIN32
#include "code_hook.h"
#include "log.h"
#include <d3d11.h>
#include <windows.h>
#include <wrl/client.h>
#endif

namespace edpe::cobra_render_scale {

#ifdef _WIN32

namespace {

inline constexpr uint32_t kMaxFaultsBeforeStandDown = 3u;

inline bool isValidUserPtr(uintptr_t addr) noexcept {
    return addr >= 0x10000ull && addr < 0x00007FFFFFFF0000ull;
}

// Isolated plain-C SEH memory helpers (zero C++ destructors inside __try/__except).
bool sehReadPtr(uintptr_t addr, uintptr_t* outVal) noexcept {
    if (!outVal || !isValidUserPtr(addr)) return false;
    __try {
        *outVal = *reinterpret_cast<const volatile uintptr_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool sehReadFloat(uintptr_t addr, float* outVal) noexcept {
    if (!outVal || !isValidUserPtr(addr)) return false;
    __try {
        *outVal = *reinterpret_cast<const volatile float*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool sehReadU32(uintptr_t addr, uint32_t* outVal) noexcept {
    if (!outVal || !isValidUserPtr(addr)) return false;
    __try {
        *outVal = *reinterpret_cast<const volatile uint32_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool sehWriteFloat(uintptr_t addr, float val) noexcept {
    if (!isValidUserPtr(addr)) return false;
    __try {
        *reinterpret_cast<volatile float*>(addr) = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool sehWriteU8(uintptr_t addr, uint8_t val) noexcept {
    if (!isValidUserPtr(addr)) return false;
    __try {
        *reinterpret_cast<volatile uint8_t*>(addr) = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool sehQueryAdaptedTex2D(
    uintptr_t d3dResAddr,
    ID3D11Texture2D** outTex,
    D3D11_TEXTURE2D_DESC* outDesc) noexcept {
    if (!outTex || !outDesc || !isValidUserPtr(d3dResAddr)) return false;
    *outTex = nullptr;
    *outDesc = {};
    __try {
        IUnknown* unk = reinterpret_cast<IUnknown*>(d3dResAddr);
        ID3D11Texture2D* tex = nullptr;
        const HRESULT hr = unk->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex));
        if (FAILED(hr) || !tex) {
            return false;
        }
        D3D11_TEXTURE2D_DESC desc{};
        tex->GetDesc(&desc);
        if (desc.Width < 1u || desc.Width > 16u ||
            desc.Height < 1u || desc.Height > 16u ||
            desc.MipLevels != 1u ||
            desc.ArraySize != 1u ||
            desc.SampleDesc.Count != 1u ||
            desc.Usage != D3D11_USAGE_DEFAULT) {
            tex->Release();
            return false;
        }
        *outTex = tex;
        *outDesc = desc;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool validateHdrResFingerprint(uintptr_t hdrRes) noexcept {
    if (!isValidUserPtr(hdrRes)) return false;
    float v80 = 0.0f;
    float v84 = 0.0f;
    float v88 = 0.0f;
    if (!sehReadFloat(hdrRes + kHdrResMinLumConstOff, &v80) ||
        !sehReadFloat(hdrRes + kHdrResMaxLumConstOff, &v84) ||
        !sehReadFloat(hdrRes + kHdrResKneeLumConstOff, &v88)) {
        return false;
    }
    return std::fabs(v80 - 0.0001f) < 1.0e-6f &&
           std::fabs(v84 - 10000.0f) < 1.0f &&
           std::fabs(v88 - 5000.0f) < 1.0f;
}

struct SavedHdrEyeAdapt {
    bool valid = false;
    bool hasLum = false;
    uintptr_t hdrEffect = 0u;
    uintptr_t oldHdrRes = 0u;
    float lum8C = 0.0f;
    float lum90 = 0.0f;
    D3D11_TEXTURE2D_DESC desc{};
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> backupTex;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> immCtx;
};

struct EyeAdaptCaptureDiag {
    uintptr_t hdrEffect = 0u;
    uintptr_t oldHdrRes = 0u;
    bool fpOk = false;
    uintptr_t oldCobraTex = 0u;
    uintptr_t oldD3dPtr = 0u;
};

struct PendingEyeAdaptRestore {
    uint32_t remainingRestores = 0u;
    uint32_t framesRemaining = 0u;
    DWORD threadId = 0u;
    D3D11_TEXTURE2D_DESC desc{};
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> immCtx;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> backupTex;

    void clear() noexcept {
        remainingRestores = 0u;
        framesRemaining = 0u;
        threadId = 0u;
        desc = {};
        backupTex.Reset();
        immCtx.Reset();
        dev.Reset();
    }
};

uint32_t captureHdrEyeAdaptation(
    void* renderSystem,
    std::array<SavedHdrEyeAdapt, kRenderSystemHdrEffectCount>& saved,
    EyeAdaptCaptureDiag* outDiag0) noexcept {
    if (outDiag0) *outDiag0 = {};
    if (!renderSystem) return 0u;
    uint32_t capturedTexCount = 0u;
    const uintptr_t rs = reinterpret_cast<uintptr_t>(renderSystem);
    for (size_t i = 0; i < kRenderSystemHdrEffectCount; ++i) {
        uintptr_t hdrEffect = 0u;
        uintptr_t oldHdrRes = 0u;
        if (!sehReadPtr(rs + kRenderSystemHdrEffectsOff + i * sizeof(uintptr_t), &hdrEffect) ||
            !isValidUserPtr(hdrEffect)) {
            continue;
        }
        if (i == 0u && outDiag0) outDiag0->hdrEffect = hdrEffect;
        if (!sehReadPtr(hdrEffect + kHdrEffectResourcesOff, &oldHdrRes)) {
            continue;
        }
        if (i == 0u && outDiag0) outDiag0->oldHdrRes = oldHdrRes;
        const bool fpOk = validateHdrResFingerprint(oldHdrRes);
        if (i == 0u && outDiag0) outDiag0->fpOk = fpOk;
        if (!fpOk) {
            continue;
        }

        SavedHdrEyeAdapt& s = saved[i];
        s.valid = true;
        s.hdrEffect = hdrEffect;
        s.oldHdrRes = oldHdrRes;

        if (sehReadFloat(oldHdrRes + kHdrResCurrentLumOff, &s.lum8C) &&
            sehReadFloat(oldHdrRes + kHdrResAdaptedLumOff, &s.lum90)) {
            s.hasLum = true;
        }

        uintptr_t oldCobraTex = 0u;
        uintptr_t oldD3dPtr = 0u;
        if (!sehReadPtr(oldHdrRes + kHdrResAdaptedTexOff, &oldCobraTex) ||
            !isValidUserPtr(oldCobraTex)) {
            continue;
        }
        if (i == 0u && outDiag0) outDiag0->oldCobraTex = oldCobraTex;
        if (!sehReadPtr(oldCobraTex + kCobraResourceD3dPtrOff, &oldD3dPtr)) {
            continue;
        }
        if (i == 0u && outDiag0) outDiag0->oldD3dPtr = oldD3dPtr;

        ID3D11Texture2D* rawOldTex = nullptr;
        D3D11_TEXTURE2D_DESC oldDesc{};
        if (!sehQueryAdaptedTex2D(oldD3dPtr, &rawOldTex, &oldDesc) || !rawOldTex) {
            continue;
        }
        Microsoft::WRL::ComPtr<ID3D11Texture2D> oldTex;
        oldTex.Attach(rawOldTex);

        Microsoft::WRL::ComPtr<ID3D11Device> dev;
        oldTex->GetDevice(&dev);
        if (!dev) continue;

        D3D11_TEXTURE2D_DESC backupDesc{};
        backupDesc.Width = oldDesc.Width;
        backupDesc.Height = oldDesc.Height;
        backupDesc.MipLevels = oldDesc.MipLevels;
        backupDesc.ArraySize = oldDesc.ArraySize;
        backupDesc.Format = oldDesc.Format;
        backupDesc.SampleDesc = oldDesc.SampleDesc;
        backupDesc.Usage = D3D11_USAGE_DEFAULT;
        backupDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        backupDesc.CPUAccessFlags = 0u;
        backupDesc.MiscFlags = 0u;

        Microsoft::WRL::ComPtr<ID3D11Texture2D> backupTex;
        if (FAILED(dev->CreateTexture2D(&backupDesc, nullptr, &backupTex)) || !backupTex) {
            continue;
        }

        Microsoft::WRL::ComPtr<ID3D11DeviceContext> immCtx;
        dev->GetImmediateContext(&immCtx);
        if (!immCtx) continue;

        immCtx->CopyResource(backupTex.Get(), oldTex.Get());
        s.desc = oldDesc;
        s.dev = std::move(dev);
        s.backupTex = std::move(backupTex);
        s.immCtx = std::move(immCtx);
        ++capturedTexCount;
        // oldTex released here before origRebuildRenderTargets destroys Cobra's old resource.
    }
    return capturedTexCount;
}

uint32_t restoreHdrEyeAdaptationCpu(
    const std::array<SavedHdrEyeAdapt, kRenderSystemHdrEffectCount>& saved) noexcept {
    uint32_t restoredCount = 0u;
    for (size_t i = 0; i < kRenderSystemHdrEffectCount; ++i) {
        const SavedHdrEyeAdapt& s = saved[i];
        if (!s.valid || !isValidUserPtr(s.hdrEffect)) continue;

        uintptr_t newHdrRes = 0u;
        if (!sehReadPtr(s.hdrEffect + kHdrEffectResourcesOff, &newHdrRes) ||
            newHdrRes == 0u ||
            newHdrRes == s.oldHdrRes ||
            !validateHdrResFingerprint(newHdrRes)) {
            continue;
        }

        bool restoredAny = false;
        if (s.hasLum && std::isfinite(s.lum8C) && s.lum8C > 0.0001f) {
            if (sehWriteFloat(newHdrRes + kHdrResCurrentLumOff, s.lum8C)) {
                restoredAny = true;
            }
        }
        if (s.hasLum && std::isfinite(s.lum90) && s.lum90 > 0.0001f) {
            if (sehWriteFloat(newHdrRes + kHdrResAdaptedLumOff, s.lum90)) {
                restoredAny = true;
            }
        }

        if (restoredAny) {
            ++restoredCount;
        }
    }
    return restoredCount;
}

// Builds a 14-byte absolute jump relay (FF 25 00 00 00 00 <abs64>) near `target`
// so CodeHook's 5-byte rel32 patch stays within INT32_MAX - 0x10000 even when
// EliteDangerous64.exe and dxgi.dll are loaded more than 2 GB apart.
void* buildNearRelay(void* target, void* detour, uint8_t** outRelayPage) noexcept {
    constexpr size_t kRelaySize = 64u;
    auto* page = static_cast<uint8_t*>(CodeHook::allocateNear(target, kRelaySize));
    if (!page) return nullptr;

    const intptr_t delta =
        reinterpret_cast<intptr_t>(page) - (reinterpret_cast<intptr_t>(target) + 5);
    constexpr intptr_t kMaxDelta = static_cast<intptr_t>(INT32_MAX) - 0x10000;
    if (delta < -kMaxDelta || delta > kMaxDelta) {
        VirtualFree(page, 0, MEM_RELEASE);
        return nullptr;
    }

    const uintptr_t absDetour = reinterpret_cast<uintptr_t>(detour);
    page[0] = 0xFF;
    page[1] = 0x25;
    page[2] = 0x00;
    page[3] = 0x00;
    page[4] = 0x00;
    page[5] = 0x00;
    std::memcpy(page + 6, &absDetour, sizeof(absDetour));

    DWORD oldProt = 0;
    VirtualProtect(page, kRelaySize, PAGE_EXECUTE_READ, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), page, kRelaySize);
    if (outRelayPage) *outRelayPage = page;
    return page;
}

using FnRenderFrame = void(__fastcall*)(void* renderSystem, float dt);
using FnRebuildRenderTargets = void(__fastcall*)(void* renderSystem);

struct PendingTransition {
    bool valid = false;
    RenderScaleSource source = RenderScaleSource::kNone;
    float prevScale = 1.0f;
    float nextScale = 1.0f;
};

struct HookRuntimeState {
    std::mutex mtx;
    std::mutex eyeAdaptMtx;
    PendingEyeAdaptRestore pendingEyeAdapt{};
    bool installAttempted = false;
    bool installed = false;
    bool failed = false;
    bool layoutValidated = false;
    std::atomic<bool> stoodDown{false};
    std::atomic<uint32_t> faultCount{0u};

    CodeHook renderFrameHook;
    CodeHook rebuildRtHook;
    uint8_t* renderFrameRelay = nullptr;
    uint8_t* rebuildRtRelay = nullptr;
    FnRenderFrame origRenderFrame = nullptr;
    FnRebuildRenderTargets origRebuildRt = nullptr;
    uint32_t renderFrameRva = 0u;
    uint32_t rebuildRtRva = 0u;

    RenderScaleSync sync;
    PendingTransition pendingRebuildMeta{};
    LiveRenderScaleSnapshot snap{};
};

HookRuntimeState& runtime() noexcept {
    static HookRuntimeState s_rt;
    return s_rt;
}

void recordFault(HookRuntimeState& rt, const wchar_t* where) noexcept {
    const uint32_t count = rt.faultCount.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    {
        std::lock_guard<std::mutex> lock(rt.mtx);
        rt.snap.faultCount = count;
    }
    if (count >= kMaxFaultsBeforeStandDown && !rt.stoodDown.exchange(true, std::memory_order_acq_rel)) {
        {
            std::lock_guard<std::mutex> lock(rt.mtx);
            rt.snap.active = false;
            rt.snap.failed = true;
        }
        wchar_t msg[192]{};
        swprintf_s(msg, L"EDPE [RenderScale]: fail-open stand-down after %u faults in %ls", count, where);
        EdpeLog(msg);
    }
}

struct LiveCobraFields {
    uintptr_t gfxState = 0u;
    uintptr_t resMgr = 0u;
    float reqScale = 0.0f;
    float minScale = 0.0f;
    float maxScale = 0.0f;
    float actScale = 0.0f;
    uint32_t renderW = 0u;
    uint32_t renderH = 0u;
    uint32_t outputW = 0u;
    uint32_t outputH = 0u;
};

bool readCobraFields(void* renderSystem, LiveCobraFields* out) noexcept {
    if (!renderSystem || !out) return false;
    *out = {};
    const uintptr_t rs = reinterpret_cast<uintptr_t>(renderSystem);
    uintptr_t gfx = 0u;
    uintptr_t rm = 0u;
    if (!sehReadPtr(rs + kRenderSystemGfxStateOff, &gfx) || !isValidUserPtr(gfx)) return false;
    if (!sehReadPtr(rs + kRenderSystemResMgrOff, &rm) || !isValidUserPtr(rm)) return false;

    float req = 0.0f, mn = 0.0f, mx = 0.0f, act = 0.0f;
    uint32_t rw = 0u, rh = 0u, ow = 0u, oh = 0u;
    if (!sehReadFloat(gfx + kGfxStateRequestedSsaaOff, &req) ||
        !sehReadFloat(gfx + kGfxStateSsaaMinOff, &mn) ||
        !sehReadFloat(gfx + kGfxStateSsaaMaxOff, &mx) ||
        !sehReadFloat(gfx + kGfxStateActiveSsaaOff, &act) ||
        !sehReadU32(rm + kResMgrRenderWOff, &rw) ||
        !sehReadU32(rm + kResMgrRenderHOff, &rh) ||
        !sehReadU32(rm + kResMgrOutputWOff, &ow) ||
        !sehReadU32(rm + kResMgrOutputHOff, &oh)) {
        return false;
    }

    out->gfxState = gfx;
    out->resMgr = rm;
    out->reqScale = req;
    out->minScale = mn;
    out->maxScale = mx;
    out->actScale = act;
    out->renderW = rw;
    out->renderH = rh;
    out->outputW = ow;
    out->outputH = oh;
    return true;
}

bool validateCobraLayout(const LiveCobraFields& f) noexcept {
    const bool minOk = std::isfinite(f.minScale) && f.minScale > 0.0f && f.minScale <= 0.5001f;
    const bool maxOk = std::isfinite(f.maxScale) && f.maxScale >= 2.0f;
    const bool outOk = (f.outputW >= 320u && f.outputW <= 16384u) &&
                       (f.outputH >= 200u && f.outputH <= 16384u);
    const bool reqOk = std::isfinite(f.reqScale) && f.reqScale > 0.0f && f.reqScale <= 4.0f;
    return minOk && maxOk && outOk && reqOk;
}

void logScaleTransition(
    RenderScaleSource source,
    uint32_t winW,
    uint32_t winH,
    float prevScale,
    float nextScale,
    uint32_t renderW,
    uint32_t renderH,
    double switchMs,
    bool reset,
    uint32_t eyeAdaptCpu,
    uint32_t eyeAdaptCap) noexcept {
    wchar_t msg[256]{};
    swprintf_s(
        msg,
        L"EDPE [RenderScale]: source=%hs window=%ux%u scale=%.3f->%.3f render=%ux%u switchMs=%.1f reset=%u eyeAdapt=%u/%u",
        renderScaleSourceName(source),
        winW,
        winH,
        prevScale,
        nextScale,
        renderW,
        renderH,
        switchMs,
        reset ? 1u : 0u,
        eyeAdaptCpu,
        eyeAdaptCap);
    EdpeLog(msg);
}

void __fastcall hookRenderFrame(void* renderSystem, float dt) {
    auto& rt = runtime();
    FnRenderFrame orig = rt.origRenderFrame;

    if (g_eyeAdaptRestorePending.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> lock(rt.eyeAdaptMtx);
        if (rt.pendingEyeAdapt.framesRemaining > 0u) {
            --rt.pendingEyeAdapt.framesRemaining;
        }
        if (rt.pendingEyeAdapt.framesRemaining == 0u || rt.pendingEyeAdapt.remainingRestores == 0u) {
            rt.pendingEyeAdapt.clear();
            g_eyeAdaptRestorePending.store(false, std::memory_order_release);
        }
    }

    if (!rt.stoodDown.load(std::memory_order_acquire) && renderSystem) {
        LiveCobraFields fields{};
        if (!readCobraFields(renderSystem, &fields)) {
            recordFault(rt, L"RenderFrame.read");
        } else if (!validateCobraLayout(fields)) {
            recordFault(rt, L"RenderFrame.layout");
        } else {
            bool needWrite = false;
            bool logLayoutNow = false;
            float writeScale = 1.0f;
            RenderScaleSync::TransitionEvent menuEv{};
            RenderScaleSync::TransitionEvent applyEv{};

            {
                std::lock_guard<std::mutex> lock(rt.mtx);
                if (!rt.layoutValidated) {
                    rt.layoutValidated = true;
                    rt.snap.layoutValidated = true;
                    logLayoutNow = true;
                }

                float obsReqScale = fields.reqScale;
                float obsActScale = fields.actScale;
                if (edpe::Config::instance().renderScaleGuardrailsEnabled) {
                    if (!std::isfinite(obsReqScale) || obsReqScale <= 0.0f || obsReqScale > kSupersamplingGuardrailMax) {
                        obsReqScale = 1.0f;
                    }
                    if (!std::isfinite(obsActScale) || obsActScale <= 0.0f || obsActScale > kSupersamplingGuardrailMax) {
                        obsActScale = obsReqScale;
                    }
                }
                menuEv = rt.sync.onGameObserved(fields.outputW, fields.outputH, obsReqScale, obsActScale);
                if (rt.sync.consumePendingApply(fields.outputW, fields.outputH, &writeScale, &applyEv)) {
                    needWrite = true;
                    rt.pendingRebuildMeta = { true, applyEv.source, applyEv.prevScale, applyEv.nextScale };
                } else if (menuEv.changed) {
                    rt.pendingRebuildMeta = { true, menuEv.source, menuEv.prevScale, menuEv.nextScale };
                }

                rt.snap.windowW = fields.outputW;
                rt.snap.windowH = fields.outputH;
                rt.snap.renderW = fields.renderW;
                rt.snap.renderH = fields.renderH;
                rt.snap.activeScale = rt.sync.activeScale();
                rt.snap.preset = rt.sync.syncedPreset();
                rt.snap.lastSource = rt.sync.lastSource();
            }

            if (logLayoutNow) {
                wchar_t okMsg[192]{};
                swprintf_s(okMsg,
                    L"EDPE [RenderScale]: layout validated window=%ux%u render=%ux%u ssaa=%.3f min=%.3e max=%.3e",
                    fields.outputW, fields.outputH, fields.renderW, fields.renderH,
                    fields.reqScale, static_cast<double>(fields.minScale), static_cast<double>(fields.maxScale));
                EdpeLog(okMsg);
            }

            if (needWrite) {
                const uintptr_t rs = reinterpret_cast<uintptr_t>(renderSystem);
                if (!sehWriteFloat(fields.gfxState + kGfxStateRequestedSsaaOff, writeScale) ||
                    !sehWriteU8(rs + kRenderSystemDirtyFlagOff, 1u)) {
                    recordFault(rt, L"RenderFrame.write");
                } else {
                    const RenderSize target = computeCobraRenderSize(fields.outputW, fields.outputH, writeScale);
                    auto& win = edpe::cobra_camera::frameWindow();
                    win.renderWidth.store(target.width, std::memory_order_relaxed);
                    win.renderHeight.store(target.height, std::memory_order_relaxed);
                }
            }
        }
    }

    if (orig) {
        orig(renderSystem, dt);
    }
}

void __fastcall hookRebuildRenderTargets(void* renderSystem) {
    auto& rt = runtime();
    FnRebuildRenderTargets orig = rt.origRebuildRt;
    if (!orig) return;

    const bool stoodDownBefore = rt.stoodDown.load(std::memory_order_acquire);
    std::array<SavedHdrEyeAdapt, kRenderSystemHdrEffectCount> savedEyeAdapt{};
    EyeAdaptCaptureDiag diag0{};
    uint32_t capturedTexCount = 0u;
    if (!stoodDownBefore && renderSystem) {
        capturedTexCount = captureHdrEyeAdaptation(renderSystem, savedEyeAdapt, &diag0);
        if (capturedTexCount > 0u) {
            for (size_t i = 0; i < kRenderSystemHdrEffectCount; ++i) {
                if (savedEyeAdapt[i].backupTex && savedEyeAdapt[i].immCtx && savedEyeAdapt[i].dev) {
                    std::lock_guard<std::mutex> lock(rt.eyeAdaptMtx);
                    rt.pendingEyeAdapt.remainingRestores = capturedTexCount;
                    rt.pendingEyeAdapt.framesRemaining = 4u;
                    rt.pendingEyeAdapt.threadId = GetCurrentThreadId();
                    rt.pendingEyeAdapt.desc = savedEyeAdapt[i].desc;
                    rt.pendingEyeAdapt.dev = savedEyeAdapt[i].dev;
                    rt.pendingEyeAdapt.immCtx = savedEyeAdapt[i].immCtx;
                    rt.pendingEyeAdapt.backupTex = savedEyeAdapt[i].backupTex;
                    g_eyeAdaptRestorePending.store(true, std::memory_order_release);
                    break;
                }
            }
        }
    }

    const auto t0 = std::chrono::steady_clock::now();
    orig(renderSystem);
    const double switchMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();

    if (rt.stoodDown.load(std::memory_order_acquire) || !renderSystem) {
        return;
    }

    const uint32_t eyeAdaptCpu = stoodDownBefore ? 0u : restoreHdrEyeAdaptationCpu(savedEyeAdapt);

    LiveCobraFields post{};
    if (!readCobraFields(renderSystem, &post)) {
        recordFault(rt, L"RebuildRenderTargets.read");
        return;
    }

    if (post.renderW > 0u && post.renderH > 0u) {
        auto& win = edpe::cobra_camera::frameWindow();
        win.renderWidth.store(post.renderW, std::memory_order_relaxed);
        win.renderHeight.store(post.renderH, std::memory_order_relaxed);
    }

    RenderScaleSource logSource = RenderScaleSource::kGameMenu;
    float prevScale = post.actScale;
    float nextScale = post.actScale;
    {
        std::lock_guard<std::mutex> lock(rt.mtx);
        if (rt.pendingRebuildMeta.valid) {
            logSource = rt.pendingRebuildMeta.source;
            prevScale = rt.pendingRebuildMeta.prevScale;
            nextScale = rt.pendingRebuildMeta.nextScale;
            rt.pendingRebuildMeta = {};
        } else {
            prevScale = rt.snap.activeScale;
            nextScale = (std::isfinite(post.actScale) && post.actScale > 0.0f) ? post.actScale : prevScale;
        }
        rt.snap.windowW = post.outputW;
        rt.snap.windowH = post.outputH;
        rt.snap.renderW = post.renderW;
        rt.snap.renderH = post.renderH;
        rt.snap.activeScale = nextScale;
        rt.snap.preset = classifyRenderScalePreset(nextScale);
        rt.snap.lastSource = logSource;
        rt.snap.lastSwitchMs = static_cast<float>(switchMs);
        ++rt.snap.switchCount;
    }

    if (capturedTexCount == 0u && std::fabs(nextScale - prevScale) > 1.0e-4f) {
        static std::atomic<bool> s_diagLogged{false};
        if (!s_diagLogged.exchange(true, std::memory_order_acq_rel)) {
            wchar_t diagMsg[256]{};
            swprintf_s(
                diagMsg,
                L"EDPE [RenderScale]: eyeAdapt capture miss slot0 hdrEffect=0x%llX oldHdrRes=0x%llX fpOk=%u oldCobraTex=0x%llX oldD3dPtr=0x%llX",
                static_cast<unsigned long long>(diag0.hdrEffect),
                static_cast<unsigned long long>(diag0.oldHdrRes),
                diag0.fpOk ? 1u : 0u,
                static_cast<unsigned long long>(diag0.oldCobraTex),
                static_cast<unsigned long long>(diag0.oldD3dPtr));
            EdpeLog(diagMsg);
        }
    }

    LiveRenderScaleHook::instance().signalTemporalReset();
    logScaleTransition(
        logSource,
        post.outputW,
        post.outputH,
        prevScale,
        nextScale,
        post.renderW,
        post.renderH,
        switchMs,
        true,
        eyeAdaptCpu,
        capturedTexCount);
}

} // namespace

LiveRenderScaleHook& LiveRenderScaleHook::instance() noexcept {
    static LiveRenderScaleHook s_instance;
    return s_instance;
}

bool LiveRenderScaleHook::ensureInstalled(bool allowRuntimeScan) {
    auto& rt = runtime();
    if (rt.stoodDown.load(std::memory_order_acquire)) {
        return false;
    }
    if (active_.load(std::memory_order_acquire)) {
        return true;
    }

    std::lock_guard<std::mutex> lock(rt.mtx);
    if (rt.installAttempted) {
        return rt.installed && !rt.stoodDown.load(std::memory_order_acquire);
    }
    rt.installAttempted = true;

    rva_resolver::PeImageView view{};
    if (!rva_resolver::getCurrentExecutablePeView(&view)) {
        rt.failed = true;
        rt.snap.failed = true;
        EdpeLog(L"EDPE [RenderScale]: fail-open (PE image view unavailable)");
        return false;
    }

    rva_resolver::RvaCacheData cacheData{};
    const rva_resolver::RenderScaleRvaSet* cachedOpt = nullptr;
    if (rva_resolver::loadDefaultRvaCache(view.identity, &cacheData) && cacheData.hasRenderScale) {
        cachedOpt = &cacheData.renderScale;
    }

    const rva_resolver::RenderScaleResolveResult res =
        resolveRenderScaleHooks(view, cachedOpt, allowRuntimeScan);
    if (res.status != rva_resolver::ResolveStatus::kOk) {
        rt.failed = true;
        rt.snap.failed = true;
        wchar_t msg[256]{};
        swprintf_s(
            msg,
            L"EDPE [RenderScale]: fail-open resolve status=%u tier=%hs failedHook=%hs matches=%zu (fallback to Custom.*.fxcfg)",
            static_cast<unsigned>(res.status),
            rva_resolver::resolveTierName(res.tier),
            res.failedHookName ? res.failedHookName : "none",
            res.failedHookResult.matchCount);
        EdpeLog(msg);
        return false;
    }

    if (res.tier == rva_resolver::ResolveTier::kTier2Window ||
        res.tier == rva_resolver::ResolveTier::kTier3Full) {
        rva_resolver::updateDefaultRvaCacheRenderScale(view.identity, res.rvas);
    }

    uint8_t* const base = const_cast<uint8_t*>(view.imageBase);
    void* targetRf = base + res.rvas.renderFrame;
    void* targetRt = base + res.rvas.rebuildRenderTargets;

    // Two-phase gate-first install: prepare both trampolines and near jump relays
    // before committing either patch.
    void* origRf = nullptr;
    void* origRt = nullptr;
    uint8_t* rfRelay = nullptr;
    uint8_t* rtRelay = nullptr;
    if (!rt.renderFrameHook.prepareTrampoline(targetRf, &origRf)) {
        rt.failed = true;
        rt.snap.failed = true;
        EdpeLog(L"EDPE [RenderScale]: fail-open (prepareTrampoline RenderFrame failed)");
        return false;
    }
    if (!rt.rebuildRtHook.prepareTrampoline(targetRt, &origRt)) {
        rt.renderFrameHook.discardPrepared();
        rt.failed = true;
        rt.snap.failed = true;
        EdpeLog(L"EDPE [RenderScale]: fail-open (prepareTrampoline RebuildRenderTargets failed)");
        return false;
    }
    void* rfRelayTarget = buildNearRelay(targetRf, reinterpret_cast<void*>(&hookRenderFrame), &rfRelay);
    if (!rfRelayTarget) {
        rt.renderFrameHook.discardPrepared();
        rt.rebuildRtHook.discardPrepared();
        rt.failed = true;
        rt.snap.failed = true;
        EdpeLog(L"EDPE [RenderScale]: fail-open (buildNearRelay RenderFrame failed)");
        return false;
    }
    void* rtRelayTarget = buildNearRelay(targetRt, reinterpret_cast<void*>(&hookRebuildRenderTargets), &rtRelay);
    if (!rtRelayTarget) {
        VirtualFree(rfRelay, 0, MEM_RELEASE);
        rt.renderFrameHook.discardPrepared();
        rt.rebuildRtHook.discardPrepared();
        rt.failed = true;
        rt.snap.failed = true;
        EdpeLog(L"EDPE [RenderScale]: fail-open (buildNearRelay RebuildRenderTargets failed)");
        return false;
    }

    rt.origRenderFrame = reinterpret_cast<FnRenderFrame>(origRf);
    rt.origRebuildRt = reinterpret_cast<FnRebuildRenderTargets>(origRt);
    rt.renderFrameRelay = rfRelay;
    rt.rebuildRtRelay = rtRelay;
    rt.renderFrameHook.setHoldOpen(true);
    rt.rebuildRtHook.setHoldOpen(true);
    std::atomic_thread_fence(std::memory_order_release);

    if (!rt.rebuildRtHook.commitPatch(rtRelayTarget)) {
        rt.renderFrameHook.discardPrepared();
        VirtualFree(rfRelay, 0, MEM_RELEASE);
        VirtualFree(rtRelay, 0, MEM_RELEASE);
        rt.renderFrameRelay = nullptr;
        rt.rebuildRtRelay = nullptr;
        rt.origRenderFrame = nullptr;
        rt.origRebuildRt = nullptr;
        rt.failed = true;
        rt.snap.failed = true;
        EdpeLog(L"EDPE [RenderScale]: fail-open (commitPatch RebuildRenderTargets failed)");
        return false;
    }

    if (!rt.renderFrameHook.commitPatch(rfRelayTarget)) {
        rt.rebuildRtHook.remove();
        // Keep rtRelay held open in case another thread entered before rollback.
        VirtualFree(rfRelay, 0, MEM_RELEASE);
        rt.renderFrameRelay = nullptr;
        rt.origRenderFrame = nullptr;
        rt.origRebuildRt = nullptr;
        rt.failed = true;
        rt.snap.failed = true;
        EdpeLog(L"EDPE [RenderScale]: fail-open (commitPatch RenderFrame failed; rolled back RebuildRenderTargets)");
        return false;
    }

    rt.renderFrameRva = res.rvas.renderFrame;
    rt.rebuildRtRva = res.rvas.rebuildRenderTargets;
    rt.installed = true;
    rt.snap.active = true;
    rt.snap.failed = false;
    rt.snap.renderFrameRva = res.rvas.renderFrame;
    rt.snap.rebuildRtRva = res.rvas.rebuildRenderTargets;
    active_.store(true, std::memory_order_release);

    wchar_t msg[256]{};
    swprintf_s(
        msg,
        L"EDPE [RenderScale]: installed tier=%hs RenderFrame=0x%X RebuildRenderTargets=0x%X elapsed=%.2fms",
        rva_resolver::resolveTierName(res.tier),
        res.rvas.renderFrame,
        res.rvas.rebuildRenderTargets,
        res.elapsedMs);
    EdpeLog(msg);
    return true;
}

void LiveRenderScaleHook::shutdown() {
    auto& rt = runtime();
    {
        std::lock_guard<std::mutex> eaLock(rt.eyeAdaptMtx);
        rt.pendingEyeAdapt.clear();
        g_eyeAdaptRestorePending.store(false, std::memory_order_release);
    }
    std::lock_guard<std::mutex> lock(rt.mtx);
    rt.stoodDown.store(true, std::memory_order_release);
    if (rt.renderFrameHook.isInstalled()) {
        rt.renderFrameHook.remove();
    }
    if (rt.rebuildRtHook.isInstalled()) {
        rt.rebuildRtHook.remove();
    }
    rt.installed = false;
    rt.snap.active = false;
    active_.store(false, std::memory_order_release);
}

void LiveRenderScaleHook::tryRestoreEyeAdaptOnCreateTexture2D(
    void* devicePtr, const void* descPtr, void* texPtr) noexcept {
    if (!devicePtr || !descPtr || !texPtr) return;
    auto& rt = runtime();
    static std::atomic<uint32_t> s_restoreLogs{0u};

    std::lock_guard<std::mutex> lock(rt.eyeAdaptMtx);
    auto& p = rt.pendingEyeAdapt;
    if (p.remainingRestores == 0u || !p.backupTex || !p.immCtx || !p.dev) {
        p.clear();
        g_eyeAdaptRestorePending.store(false, std::memory_order_release);
        return;
    }
    if (GetCurrentThreadId() != p.threadId || devicePtr != p.dev.Get()) {
        return;
    }

    const auto* desc = static_cast<const D3D11_TEXTURE2D_DESC*>(descPtr);
    if (desc->Width != p.desc.Width ||
        desc->Height != p.desc.Height ||
        desc->Format != p.desc.Format ||
        desc->MipLevels != p.desc.MipLevels ||
        desc->ArraySize != p.desc.ArraySize ||
        desc->SampleDesc.Count != p.desc.SampleDesc.Count ||
        desc->Usage != D3D11_USAGE_DEFAULT ||
        (desc->BindFlags & (D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS)) == 0u) {
        return;
    }

    auto* newTex = static_cast<ID3D11Texture2D*>(texPtr);
    p.immCtx->CopyResource(newTex, p.backupTex.Get());
    --p.remainingRestores;
    const uint32_t w = desc->Width;
    const uint32_t h = desc->Height;
    const unsigned fmt = static_cast<unsigned>(desc->Format);
    if (p.remainingRestores == 0u) {
        p.clear();
        g_eyeAdaptRestorePending.store(false, std::memory_order_release);
    }

    if (s_restoreLogs.fetch_add(1u, std::memory_order_relaxed) < 5u) {
        wchar_t msg[192]{};
        swprintf_s(
            msg,
            L"EDPE [RenderScale]: eye-adaptation restored on CreateTexture2D (%ux%u fmt=%u)",
            w, h, fmt);
        EdpeLog(msg);
    }
}

bool LiveRenderScaleHook::requestScale(float targetScale, RenderScaleSource source) noexcept {
    auto& rt = runtime();
    if (!active_.load(std::memory_order_acquire) || rt.stoodDown.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(rt.mtx);
    if (!rt.layoutValidated || rt.snap.windowW == 0u || rt.snap.windowH == 0u) {
        return false;
    }
    return rt.sync.requestScale(rt.snap.windowW, rt.snap.windowH, targetScale, source);
}

LiveRenderScaleSnapshot LiveRenderScaleHook::snapshot() const noexcept {
    auto& rt = runtime();
    std::lock_guard<std::mutex> lock(rt.mtx);
    return rt.snap;
}

#else // !_WIN32 stubs

LiveRenderScaleHook& LiveRenderScaleHook::instance() noexcept {
    static LiveRenderScaleHook s_instance;
    return s_instance;
}

bool LiveRenderScaleHook::ensureInstalled(bool) {
    return false;
}

void LiveRenderScaleHook::shutdown() {
    g_eyeAdaptRestorePending.store(false, std::memory_order_release);
    active_.store(false, std::memory_order_release);
}

void LiveRenderScaleHook::tryRestoreEyeAdaptOnCreateTexture2D(
    void*, const void*, void*) noexcept {}

bool LiveRenderScaleHook::requestScale(float, RenderScaleSource) noexcept {
    return false;
}

LiveRenderScaleSnapshot LiveRenderScaleHook::snapshot() const noexcept {
    return {};
}

#endif // _WIN32

} // namespace edpe::cobra_render_scale
