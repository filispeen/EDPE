#include "context_census.h"
#include "fg_integration.h"
#include "system_dll.h"

#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdio>
#include <cwchar>
#include <vector>

using Microsoft::WRL::ComPtr;

#define REQUIRE(cond)                                                                          \
    do {                                                                                       \
        if (!(cond)) {                                                                         \
            std::fprintf(stderr, "REQUIRE failed at %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            return 1;                                                                          \
        }                                                                                      \
    } while (0)

namespace {

edpe::FgSceneSnapshot g_testSnap{};

// Destroy-message constant of fg_integration.cpp, mirrored here (the .cpp keeps it file-local). The teardown
// tests below drive FgRuntime::handleWindowMessage with it, mirroring how the game's hooked WndProc forwards it.
constexpr UINT kWmEdpeFgDestroyChildForTest = WM_APP + 0x4E3;
constexpr UINT kWmEdpeFgShowChildForTest = WM_APP + 0x4E4;

LRESULT CALLBACK fgIntegrationTestWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    LRESULT fgRes = 0;
    if (edpe::FgRuntime::handleWindowMessage(hwnd, msg, wp, lp, &fgRes)) {
        return fgRes;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Second window class for the destroy-message teardown tests: a plain child host that forwards nothing, so the
// only thing acting on kWmEdpeFgDestroyChildForTest is FgRuntime::handleWindowMessage called directly.
inline LRESULT CALLBACK fgDestroyHostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Sends the destroy message for a real child: the handler destroys it exactly once and claims the message. The
// duplicate send on the now-invalid child must still be claimed without destroying anything again. The parent's
// visibility is varied across scenarios to pin the handler's behavior in both states. Returns false on the
// first failed check so the caller's REQUIRE() fails the process; a void helper would only print and exit 0.
bool runDestroyOnceAndDuplicate(HWND parent, HWND child) {
    // FG-01: Verify SW_HIDE/SW_SHOWNA reuse message keeps the child HWND alive without destroying it.
    LRESULT hideRes = 0;
    if (!edpe::FgRuntime::handleWindowMessage(
            parent, kWmEdpeFgShowChildForTest, reinterpret_cast<WPARAM>(child), static_cast<LPARAM>(SW_HIDE), &hideRes) ||
        hideRes != 1 || !IsWindow(child) || (GetWindowLongW(child, GWL_STYLE) & WS_VISIBLE) != 0) {
        return false;
    }
    LRESULT showRes = 0;
    if (!edpe::FgRuntime::handleWindowMessage(
            parent, kWmEdpeFgShowChildForTest, reinterpret_cast<WPARAM>(child), static_cast<LPARAM>(SW_SHOWNA), &showRes) ||
        showRes != 1 || !IsWindow(child) || (GetWindowLongW(child, GWL_STYLE) & WS_VISIBLE) == 0) {
        return false;
    }
    LRESULT res = 0;
    const bool handled = edpe::FgRuntime::handleWindowMessage(
        parent, kWmEdpeFgDestroyChildForTest, 0, reinterpret_cast<LPARAM>(child), &res);
    if (!handled) return false;
    if (res != 1) return false;
    if (IsWindow(child)) return false;                           // the child was really destroyed

    // Duplicate: the child is gone, so the message is still claimed but nothing may act again.
    LRESULT res2 = 0;
    const bool handled2 = edpe::FgRuntime::handleWindowMessage(
        parent, kWmEdpeFgDestroyChildForTest, 0, reinterpret_cast<LPARAM>(child), &res2);
    if (!handled2) return false;                                 // the message is still claimed
    if (res2 != 1) return false;                                 // handler claims an invalid child with res 1
    return true;
}

bool createTexAndSrv(ID3D11Device* dev,
                     uint32_t w,
                     uint32_t h,
                     DXGI_FORMAT texFmt,
                     DXGI_FORMAT srvFmt,
                     UINT bindFlags,
                     const void* initData,
                     uint32_t rowPitch,
                     ComPtr<ID3D11Texture2D>& outTex,
                     ComPtr<ID3D11ShaderResourceView>& outSrv) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = texFmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = bindFlags;
    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = initData;
    init.SysMemPitch = rowPitch;
    if (FAILED(dev->CreateTexture2D(&td, initData ? &init : nullptr, &outTex))) return false;
    if (srvFmt != DXGI_FORMAT_UNKNOWN) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = srvFmt;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(dev->CreateShaderResourceView(outTex.Get(), &sd, &outSrv))) return false;
    }
    return true;
}

} // namespace

bool ContextCensusGetFgSnapshot(edpe::FgSceneSnapshot* outSnapshot) {
    if (!outSnapshot) return false;
    *outSnapshot = g_testSnap;
    return g_testSnap.valid;
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    HMODULE sysDxgi = LoadSystemDll(L"dxgi.dll");
    REQUIRE(sysDxgi != nullptr);
    using PFN_CreateDXGIFactory2 = HRESULT(WINAPI*)(UINT, REFIID, void**);
    auto createFactory2 = reinterpret_cast<PFN_CreateDXGIFactory2>(
        GetProcAddress(sysDxgi, "CreateDXGIFactory2"));
    REQUIRE(createFactory2 != nullptr);

    ComPtr<IDXGIFactory4> factory;
    REQUIRE(SUCCEEDED(createFactory2(0, IID_PPV_ARGS(&factory))));

    // Scenario 5: the gone-parent log line. The real cross-thread gone-parent state (live child of a dead
    // thread) cannot be reproduced in-process — Windows reaps a thread's windows at thread exit, and a live
    // owner would answer the destroy instead of leaving the child unreaped. Scenario 5 therefore pins the
    // exact logged text against kFgDestroyChildNoParentMessage, and scenario 3 already proves
    // handleWindowMessage claims the destroy message even when its child is invalid. CPU-only: runs before
    // D3D11CreateDevice so GPU-less CI runners exercise it too.
    {
        REQUIRE(std::wcscmp(edpe::kFgDestroyChildNoParentMessage,
                            L"EDPE FG: overlay child left unreaped; no live game window to send the destroy message to") == 0);
        std::printf("gone-parent constant pinned\n");
    }

    // CPU-only check: FG input diagnostic formatter covers both AmdFsrFg and NvidiaDlssG.
    {
        wchar_t buf[320]{};
        edpe::FgInputsDiagFields f{};
        f.backend = edpe::FrameGenerationBackend::AmdFsrFg;
        f.lowResMv = true;
        f.dilated = false;
        f.viewmodelNearScale = 0.3704f;
        f.onFoot = true;
        f.weaponMatched = 7u;
        f.hudlessFmt = 28u;
        f.bbRawFmt = 28u;
        f.bbCleanFmt = 28u;
        f.renderW = 1440u;
        f.renderH = 810u;
        f.outW = 1920u;
        f.outH = 1080u;
        f.isHdr = false;
        REQUIRE(edpe::formatFgInputsDiagLog(buf, f) > 0);
        REQUIRE(std::wcscmp(
            buf,
            L"EDPE FgRuntime: FG inputs backend=AmdFsrFg lowResMv=1 dilated=0 viewmodelNearScale=0.3704 onFoot=1 weaponMatched=7 hudlessFmt=28 bbRawFmt=28 bbCleanFmt=28 render=1440x810 out=1920x1080 hdr=0") == 0);

        f.backend = edpe::FrameGenerationBackend::NvidiaDlssG;
        f.lowResMv = false;
        f.dilated = true;
        f.onFoot = false;
        f.weaponMatched = 0u;
        f.isHdr = true;
        REQUIRE(edpe::formatFgInputsDiagLog(buf, f) > 0);
        REQUIRE(std::wcscmp(
            buf,
            L"EDPE FgRuntime: FG inputs backend=NvidiaDlssG lowResMv=0 dilated=1 viewmodelNearScale=0.3704 onFoot=0 weaponMatched=0 hudlessFmt=28 bbRawFmt=28 bbCleanFmt=28 render=1440x810 out=1920x1080 hdr=1") == 0);

        // Deduplication: first call logs; weaponMatched flicker alone does not; every other field does.
        const edpe::FgInputsDiagFields base = f;
        REQUIRE(edpe::shouldEmitFgInputsDiagLog(false, base, base));
        REQUIRE(!edpe::shouldEmitFgInputsDiagLog(true, base, base));
        {
            auto cur = base;
            cur.weaponMatched = 1u;
            REQUIRE(!edpe::shouldEmitFgInputsDiagLog(true, base, cur));
            REQUIRE(!edpe::shouldEmitFgInputsDiagLog(true, cur, base));
            cur.weaponMatched = 20u;
            REQUIRE(!edpe::shouldEmitFgInputsDiagLog(true, base, cur));
            REQUIRE(!edpe::shouldEmitFgInputsDiagLog(true, cur, base));
            cur.weaponMatched = 0u;
            cur.viewmodelNearScale = base.viewmodelNearScale + 0.0005f;
            REQUIRE(!edpe::shouldEmitFgInputsDiagLog(true, base, cur));
        }
        {
            auto cur = base; cur.backend = edpe::FrameGenerationBackend::AmdFsrFg;
            REQUIRE(edpe::shouldEmitFgInputsDiagLog(true, base, cur));
        }
        {
            auto cur = base; cur.lowResMv = !base.lowResMv;
            REQUIRE(edpe::shouldEmitFgInputsDiagLog(true, base, cur));
        }
        {
            auto cur = base; cur.dilated = !base.dilated;
            REQUIRE(edpe::shouldEmitFgInputsDiagLog(true, base, cur));
        }
        {
            auto cur = base; cur.viewmodelNearScale = 1.0f;
            REQUIRE(edpe::shouldEmitFgInputsDiagLog(true, base, cur));
        }
        {
            auto cur = base; cur.onFoot = !base.onFoot;
            REQUIRE(edpe::shouldEmitFgInputsDiagLog(true, base, cur));
        }
        {
            auto cur = base; cur.hudlessFmt = 29u;
            REQUIRE(edpe::shouldEmitFgInputsDiagLog(true, base, cur));
        }
        {
            auto cur = base; cur.bbRawFmt = 29u;
            REQUIRE(edpe::shouldEmitFgInputsDiagLog(true, base, cur));
        }
        {
            auto cur = base; cur.bbCleanFmt = 29u;
            REQUIRE(edpe::shouldEmitFgInputsDiagLog(true, base, cur));
        }
        {
            auto cur = base; cur.renderW = 1280u;
            REQUIRE(edpe::shouldEmitFgInputsDiagLog(true, base, cur));
        }
        {
            auto cur = base; cur.renderH = 720u;
            REQUIRE(edpe::shouldEmitFgInputsDiagLog(true, base, cur));
        }
        {
            auto cur = base; cur.outW = 2560u;
            REQUIRE(edpe::shouldEmitFgInputsDiagLog(true, base, cur));
        }
        {
            auto cur = base; cur.outH = 1440u;
            REQUIRE(edpe::shouldEmitFgInputsDiagLog(true, base, cur));
        }
        {
            auto cur = base; cur.isHdr = !base.isHdr;
            REQUIRE(edpe::shouldEmitFgInputsDiagLog(true, base, cur));
        }
        std::printf("FG inputs diag formatter and dedup pinned\n");
    }

    // Destroy-message teardown scenarios (CPU-only windows, no FG required): the child is destroyed exactly once,
    // a duplicate message is claimed but inert, and a hidden parent still destroys its child without any other effect.
    // Runs before D3D11CreateDevice so GPU-less CI runners exercise these paths.
    {
        WNDCLASSEXW hostWc{};
        hostWc.cbSize = sizeof(hostWc);
        hostWc.lpfnWndProc = &fgDestroyHostWndProc;
        hostWc.hInstance = GetModuleHandleW(nullptr);
        hostWc.lpszClassName = L"EDPE_FgDestroyHostTestWnd";
        REQUIRE(RegisterClassExW(&hostWc) != 0);

        HWND host = CreateWindowExW(0, hostWc.lpszClassName, L"EDPE FG destroy-host test",
                                     WS_OVERLAPPEDWINDOW, 200, 200, 320, 240,
                                     nullptr, nullptr, hostWc.hInstance, nullptr);
        REQUIRE(host != nullptr);
        ShowWindow(host, SW_SHOW);   // scenario 1 asserts a visible parent; make it visibly true

        // Scenario 1: visible parent, real child -> destroyed exactly once; duplicate inert.
        HWND child1 = CreateWindowExW(WS_EX_TRANSPARENT | WS_EX_NOACTIVATE, hostWc.lpszClassName, L"child1",
                                       WS_CHILD | WS_VISIBLE, 0, 0, 64, 64, host, nullptr, hostWc.hInstance, nullptr);
        REQUIRE(child1 != nullptr);
        REQUIRE(runDestroyOnceAndDuplicate(host, child1));

        // Scenario 2: hidden parent -> the child is still destroyed (the handler's destroy is unconditional)
        // and no other path runs.
        HWND child2 = CreateWindowExW(WS_EX_TRANSPARENT | WS_EX_NOACTIVATE, hostWc.lpszClassName, L"child2",
                                       WS_CHILD | WS_VISIBLE, 0, 0, 64, 64, host, nullptr, hostWc.hInstance, nullptr);
        REQUIRE(child2 != nullptr);
        ShowWindow(host, SW_HIDE);
        REQUIRE(runDestroyOnceAndDuplicate(host, child2));
        ShowWindow(host, SW_SHOW);

        // Scenario 3: invalid child -> the handler claims the message but nothing is destroyed.
        HWND ghost = child1;                  // destroyed in scenario 1, now an invalid handle
        LRESULT res3 = 0;
        REQUIRE(edpe::FgRuntime::handleWindowMessage(
            host, kWmEdpeFgDestroyChildForTest, 0, reinterpret_cast<LPARAM>(ghost), &res3));
        REQUIRE(res3 == 1);                   // message claimed, nothing acted on

        DestroyWindow(host);
        UnregisterClassW(hostWc.lpszClassName, hostWc.hInstance);
        std::printf("destroy-message teardown scenarios passed\n");
    }

    // Scenario 4: the destroy-child failure log strings. Calls the real production helper (declared in
    // fg_integration.h); a change to the wording there must be matched here. An invalid specifier makes
    // swprintf_s abort the process, so this also pins format validity. CPU-only: runs before
    // D3D11CreateDevice so GPU-less CI runners exercise it too.
    {
        wchar_t msg[224]{};
        const int n1 = edpe::formatDestroyChildFailure(msg, false, 1460, 0);   // !sent: timeout or dead window
        REQUIRE(n1 > 0 && n1 < 224);
        REQUIRE(std::wcsstr(msg, L"send failed (error 1460, res=0)") != nullptr);

        const int n2 = edpe::formatDestroyChildFailure(msg, true, 0, 42);      // sent, res != 1: unhooked parent via DefWindowProcW
        REQUIRE(n2 > 0 && n2 < 224);
        REQUIRE(std::wcsstr(msg, L"send not acted on (error 0, res=42)") != nullptr);
        std::printf("destroy-child failure formatting pinned\n");
    }

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1,
                                 D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        std::printf("fg_integration_test: skipped (no hardware D3D11 adapter).\n");
        return 0;
    }

    wchar_t envBuf[16]{};
    const bool fastMode = GetEnvironmentVariableW(L"EDPE_FAST_TESTS", envBuf, 16) > 0 ||
                          GetEnvironmentVariableW(L"CI", envBuf, 16) > 0 ||
                          GetEnvironmentVariableW(L"GITHUB_ACTIONS", envBuf, 16) > 0;
    const uint32_t kW = fastMode ? 640u : 1280u;
    const uint32_t kH = fastMode ? 360u : 720u;
    const uint32_t kResizeW = fastMode ? 800u : 1920u;
    const uint32_t kResizeH = fastMode ? 450u : 1080u;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &fgIntegrationTestWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"EDPE_FgIntegrationTestWnd";
    RegisterClassExW(&wc);

    HWND mainHwnd = CreateWindowExW(
        0, wc.lpszClassName, L"EDPE FG Integration Test",
        WS_OVERLAPPEDWINDOW, 100, 100, static_cast<int>(kW), static_cast<int>(kH),
        nullptr, nullptr, wc.hInstance, nullptr);
    REQUIRE(mainHwnd != nullptr);

    DXGI_SWAP_CHAIN_DESC1 scDesc{};
    scDesc.Width = kW;
    scDesc.Height = kH;
    scDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scDesc.SampleDesc.Count = 1;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = 3;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    ComPtr<IDXGISwapChain1> sc1;
    REQUIRE(SUCCEEDED(factory->CreateSwapChainForHwnd(
        dev.Get(), mainHwnd, &scDesc, nullptr, nullptr, &sc1)));

    auto& fg = edpe::FgRuntime::instance();
    fg.ensureCapabilitiesProbed(dev.Get());

    const bool amdAvail = fg.isBackendAvailable(edpe::FrameGenerationBackend::AmdFsrFg);
    const bool nvAvail = fg.isBackendAvailable(edpe::FrameGenerationBackend::NvidiaDlssG);
    std::printf("FgRuntime caps: AMD FSR FG=%d ('%S'), NVIDIA DLSS-G=%d ('%S')\n",
                amdAvail ? 1 : 0, fg.backendUnavailableReason(edpe::FrameGenerationBackend::AmdFsrFg),
                nvAvail ? 1 : 0, fg.backendUnavailableReason(edpe::FrameGenerationBackend::NvidiaDlssG));

    // Off mode must bypass proxy presentation cleanly.
    REQUIRE(fg.telemetry().dlssgPreset == 3u);
    fg.applyConfig(0, 2, false, 0.0f, false, 1);
    REQUIRE(fg.telemetry().dlssgPreset == 1u);
    fg.applyConfig(0, 2, false, 0.0f, false, 2);
    REQUIRE(fg.telemetry().dlssgPreset == 2u);
    fg.applyConfig(0, 2, false, 0.0f, false, 99);
    REQUIRE(fg.telemetry().dlssgPreset == 3u);
    fg.applyConfig(0, 2, false, 0.0f, false);
    REQUIRE(fg.telemetry().dlssgPreset == 3u);
    REQUIRE(!fg.isMotionNeeded());
    bool presentedViaProxy = true;
    fg.onPresent(sc1.Get(), 0, 0, &presentedViaProxy);
    REQUIRE(!presentedViaProxy);

    // Prepare typeless R32G8X24 depth (matching Elite's DSV #2!) + MV + HUD-less + UI layers.
    ComPtr<ID3D11Texture2D> depthTex;
    ComPtr<ID3D11ShaderResourceView> depthSrv;
    ComPtr<ID3D11Texture2D> mvecTex;
    ComPtr<ID3D11ShaderResourceView> mvecSrv;
    ComPtr<ID3D11Texture2D> hudlessTex;
    ComPtr<ID3D11ShaderResourceView> hudlessSrv;
    ComPtr<ID3D11Texture2D> hdrUiTex, ldrUiTex, multUiTex;
    ComPtr<ID3D11ShaderResourceView> hdrUiSrv, ldrUiSrv, multUiSrv;

    REQUIRE(createTexAndSrv(dev.Get(), kW, kH, DXGI_FORMAT_R32G8X24_TYPELESS,
                            DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS,
                            D3D11_BIND_SHADER_RESOURCE, nullptr, 0, depthTex, depthSrv));
    REQUIRE(createTexAndSrv(dev.Get(), kW, kH, DXGI_FORMAT_R16G16_FLOAT,
                            DXGI_FORMAT_R16G16_FLOAT,
                            D3D11_BIND_SHADER_RESOURCE, nullptr, 0, mvecTex, mvecSrv));
    REQUIRE(createTexAndSrv(dev.Get(), kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM,
                            DXGI_FORMAT_R8G8B8A8_UNORM,
                            D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                            nullptr, 0, hudlessTex, hudlessSrv));
    REQUIRE(createTexAndSrv(dev.Get(), kW, kH, DXGI_FORMAT_R16G16B16A16_FLOAT,
                            DXGI_FORMAT_R16G16B16A16_FLOAT,
                            D3D11_BIND_SHADER_RESOURCE, nullptr, 0, hdrUiTex, hdrUiSrv));
    REQUIRE(createTexAndSrv(dev.Get(), kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM,
                            DXGI_FORMAT_R8G8B8A8_UNORM,
                            D3D11_BIND_SHADER_RESOURCE, nullptr, 0, ldrUiTex, ldrUiSrv));
    REQUIRE(createTexAndSrv(dev.Get(), kW, kH, DXGI_FORMAT_R8G8B8A8_UNORM,
                            DXGI_FORMAT_R8G8B8A8_UNORM,
                            D3D11_BIND_SHADER_RESOURCE, nullptr, 0, multUiTex, multUiSrv));

    edpe::CameraProjection cam{};
    cam.worldFromView[0] = 1.0f;
    cam.worldFromView[5] = 1.0f;
    cam.worldFromView[10] = 1.0f;
    cam.scaleX = 1.0f;
    cam.scaleY = static_cast<float>(kW) / static_cast<float>(kH);
    cam.depthB = 0.025f;

    g_testSnap.valid = true;
    g_testSnap.hudlessColorTex = hudlessTex.Get();
    g_testSnap.depthSrv = depthSrv.Get();
    g_testSnap.motionVectorsTex = mvecTex.Get();
    g_testSnap.uiHdrSrv = hdrUiSrv.Get();
    g_testSnap.uiLdrSrv = ldrUiSrv.Get();
    g_testSnap.uiMultSrv = multUiSrv.Get();
    g_testSnap.renderWidth = kW;
    g_testSnap.renderHeight = kH;
    g_testSnap.outputWidth = kW;
    g_testSnap.outputHeight = kH;
    g_testSnap.frameTimeMs = 16.6667f;
    g_testSnap.cameraNow = cam;
    g_testSnap.cameraPrevious = cam;

    if (amdAvail) {
        // Toggle AMD FSR FG ON dynamically while parent D3D11 swapchain owns mainHwnd.
        fg.applyConfig(1, 2, false, 0.0f, false);
        REQUIRE(fg.isMotionNeeded());

        const uint64_t kFrames = fastMode ? 6u : 12u;
        const uint64_t pauseStart = fastMode ? 4u : 9u;
        for (uint64_t f = 1; f <= kFrames; ++f) {
            g_testSnap.frameIndex = f;
            g_testSnap.reset = (f == 1);
            g_testSnap.isPauseOrMenu = (f == pauseStart || f == pauseStart + 1);
            bool viaProxy = false;
            fg.onPresent(sc1.Get(), 0, 0, &viaProxy);
            if (!viaProxy) {
                const auto errTel = fg.telemetry();
                std::fprintf(stderr, "onPresent fail f=%llu active=%d initFailed=%d fsBlocked=%d status='%S'\n",
                             static_cast<unsigned long long>(f),
                             errTel.active ? 1 : 0,
                             errTel.initFailed ? 1 : 0,
                             errTel.exclusiveFullscreenBlocked ? 1 : 0,
                             errTel.statusMessage);
            }
            REQUIRE(viaProxy);
        }

        const auto tel = fg.telemetry();
        REQUIRE(tel.active);
        REQUIRE(!tel.pausedForMenu);
        REQUIRE(tel.activeBackend == edpe::FrameGenerationBackend::AmdFsrFg);
        std::printf("FgRuntime AMD FSR FG active: totalGen=%llu copyMs=%.3f status='%S'\n",
                    static_cast<unsigned long long>(tel.totalGeneratedFrames),
                    tel.d3d12CopyMs, tel.statusMessage);

        // Simulate ResizeBuffers -> clean teardown + automatic recovery on next Present.
        fg.onResize(sc1.Get());
        REQUIRE(SUCCEEDED(sc1->ResizeBuffers(3, kResizeW, kResizeH, DXGI_FORMAT_R8G8B8A8_UNORM, 0)));
        g_testSnap.valid = false; // Simulate menu/loading frame right after resize (fail-open 1x proxy)
        bool viaProxyAfterResize = false;
        fg.onPresent(sc1.Get(), 0, 0, &viaProxyAfterResize);
        REQUIRE(viaProxyAfterResize);
        REQUIRE(fg.telemetry().active);
        REQUIRE(fg.telemetry().pausedForMenu);
        REQUIRE(std::wcsstr(fg.telemetry().statusMessage, L"Stand down") != nullptr);

        // Toggle FG OFF dynamically back to parent D3D11 swapchain.
        fg.applyConfig(0, 2, false, 0.0f, false);
        bool viaProxyOff = true;
        fg.onPresent(sc1.Get(), 0, 0, &viaProxyOff);
        REQUIRE(!viaProxyOff);
        REQUIRE(!fg.telemetry().active);
        REQUIRE(SUCCEEDED(sc1->Present(0, 0)));
    }

    // Verify NVIDIA DLSS-G selection either runs cleanly (Ada RTX 40+) or fails open cleanly (Ampere RTX 3060).
    std::printf("Testing NVIDIA DLSS-G fail-open / live path...\n");
    fg.applyConfig(2, 2, false, 0.0f, true);
    bool nvViaProxy = false;
    fg.onPresent(sc1.Get(), 0, 0, &nvViaProxy);
    std::printf("NVIDIA onPresent done: nvViaProxy=%d initFailed=%d status='%S'\n",
                nvViaProxy ? 1 : 0,
                fg.telemetry().initFailed ? 1 : 0,
                fg.telemetry().statusMessage);
    if (!nvAvail) {
        REQUIRE(!nvViaProxy);
        REQUIRE(fg.telemetry().initFailed);
        REQUIRE(SUCCEEDED(sc1->Present(0, 0)));
    } else {
        REQUIRE(nvViaProxy);
    }

    std::printf("Testing teardown...\n");
    REQUIRE(!fg.fgDebugView());
    fg.setFgDebugView(true);
    REQUIRE(fg.fgDebugView());
    fg.setFgDebugView(false);
    REQUIRE(!fg.fgDebugView());
    fg.applyConfig(0, 2, false, 0.0f, false);
    fg.onSwapChainRelease(sc1.Get());
    fg.shutdown();
    sc1.Reset();
    DestroyWindow(mainHwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    std::printf("fg_integration_test passed.\n");
    return 0;
}
