#include "config.h"
#include "context_state_shadow.h"

#include <d3d11.h>
#include <windows.h>
#include <wrl/client.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL at line %d: %s\n", __LINE__, #cond);              \
            ++g_failures;                                                                \
        }                                                                                \
    } while (0)

void applySrvPlan(ID3D11DeviceContext* ctx,
                  edpe::ContextShadowState& shadow,
                  edpe::ShaderStage stage,
                  UINT startSlot,
                  UINT numViews,
                  ID3D11ShaderResourceView* const* views,
                  edpe::SrvBindPlan* outPlan = nullptr) {
    const auto plan = shadow.onStageSetShaderResources(
        stage, startSlot, numViews, views, true, true, true);
    if (outPlan) {
        *outPlan = plan;
    }
    if (plan.action == edpe::SrvBindAction::kSkip) {
        return;
    }
    const UINT effStart = (plan.action == edpe::SrvBindAction::kTrimmed) ? plan.startSlot : startSlot;
    const UINT effCount = (plan.action == edpe::SrvBindAction::kTrimmed) ? plan.numViews : numViews;
    ID3D11ShaderResourceView* const* effViews =
        views ? (views + (effStart - startSlot)) : nullptr;
    switch (stage) {
    case edpe::ShaderStage::kVS:
        ctx->VSSetShaderResources(effStart, effCount, effViews);
        break;
    case edpe::ShaderStage::kPS:
        ctx->PSSetShaderResources(effStart, effCount, effViews);
        break;
    case edpe::ShaderStage::kCS:
        ctx->CSSetShaderResources(effStart, effCount, effViews);
        break;
    }
}

void verifyD3d11SrvParity(ID3D11DeviceContext* ctx,
                          edpe::ShaderStage stage,
                          UINT slotCount,
                          ID3D11ShaderResourceView* const* expected) {
    CHECK(slotCount <= 128u);
    if (slotCount > 128u) {
        return;
    }
    ID3D11ShaderResourceView* actual[128]{};
    switch (stage) {
    case edpe::ShaderStage::kVS:
        ctx->VSGetShaderResources(0u, slotCount, actual);
        break;
    case edpe::ShaderStage::kPS:
        ctx->PSGetShaderResources(0u, slotCount, actual);
        break;
    case edpe::ShaderStage::kCS:
        ctx->CSGetShaderResources(0u, slotCount, actual);
        break;
    }
    for (UINT i = 0u; i < slotCount; ++i) {
        if (actual[i] != expected[i]) {
            std::fprintf(stderr, "FAIL parity stage=%u slot=%u: actual=%p expected=%p\n",
                         static_cast<unsigned>(stage), i,
                         static_cast<void*>(actual[i]), static_cast<void*>(expected[i]));
            ++g_failures;
        }
        ++g_checks;
        if (actual[i]) {
            actual[i]->Release();
        }
    }
}

void testWarpSrvHazardAndTrim() {
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    // Match commit 86dcae3: gate D3D11_CREATE_DEVICE_DEBUG strictly on EDPE_TEST_D3D11_DEBUG=1
    // so headless Windows CI runners without Graphics Tools never crash.
    wchar_t dbgEnv[8]{};
    const DWORD dbgLen = GetEnvironmentVariableW(L"EDPE_TEST_D3D11_DEBUG", dbgEnv, 8);
    const bool wantDebug = (dbgLen == 1u && dbgEnv[0] == L'1');
    HRESULT hr = E_FAIL;
    if (wantDebug) {
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_DEBUG,
            nullptr, 0u, D3D11_SDK_VERSION, dev.GetAddressOf(), nullptr, ctx.GetAddressOf());
    }
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0u,
            nullptr, 0u, D3D11_SDK_VERSION, dev.GetAddressOf(), nullptr, ctx.GetAddressOf());
    }
    CHECK(SUCCEEDED(hr) && dev && ctx);
    if (!dev || !ctx) return;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = 16u;
    td.Height = 16u;
    td.MipLevels = 1u;
    td.ArraySize = 1u;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1u;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> texA;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texB;
    CHECK(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, texA.GetAddressOf())));
    CHECK(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, texB.GetAddressOf())));
    if (!texA || !texB) return;

    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtvA;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uavA;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srvA;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srvB;
    CHECK(SUCCEEDED(dev->CreateRenderTargetView(texA.Get(), nullptr, rtvA.GetAddressOf())));
    CHECK(SUCCEEDED(dev->CreateUnorderedAccessView(texA.Get(), nullptr, uavA.GetAddressOf())));
    CHECK(SUCCEEDED(dev->CreateShaderResourceView(texA.Get(), nullptr, srvA.GetAddressOf())));
    CHECK(SUCCEEDED(dev->CreateShaderResourceView(texB.Get(), nullptr, srvB.GetAddressOf())));
    if (!rtvA || !uavA || !srvA || !srvB) return;

    edpe::ContextShadowState shadow{};
    ID3D11ShaderResourceView* null128[128]{};
    ID3D11ShaderResourceView* expectedPs[128]{};
    ID3D11ShaderResourceView* expectedVs[128]{};
    ID3D11ShaderResourceView* expectedCs[128]{};
    edpe::SrvBindPlan plan{};

    // 1. Cold-start 128-slot clear forwards all 128 slots across VS/PS/CS.
    applySrvPlan(ctx.Get(), shadow, edpe::ShaderStage::kPS, 0u, 128u, null128, &plan);
    CHECK(plan.action == edpe::SrvBindAction::kForward && plan.numViews == 128u);
    applySrvPlan(ctx.Get(), shadow, edpe::ShaderStage::kVS, 0u, 128u, null128, &plan);
    CHECK(plan.action == edpe::SrvBindAction::kForward && plan.numViews == 128u);
    applySrvPlan(ctx.Get(), shadow, edpe::ShaderStage::kCS, 0u, 128u, null128, &plan);
    CHECK(plan.action == edpe::SrvBindAction::kForward && plan.numViews == 128u);
    verifyD3d11SrvParity(ctx.Get(), edpe::ShaderStage::kPS, 128u, expectedPs);
    verifyD3d11SrvParity(ctx.Get(), edpe::ShaderStage::kVS, 128u, expectedVs);
    verifyD3d11SrvParity(ctx.Get(), edpe::ShaderStage::kCS, 128u, expectedCs);

    // 2. Bind srvA at slot 2 and srvB at slot 70 -> duplicate skip -> parity matches.
    ID3D11ShaderResourceView* oneA = srvA.Get();
    ID3D11ShaderResourceView* oneB = srvB.Get();
    applySrvPlan(ctx.Get(), shadow, edpe::ShaderStage::kPS, 2u, 1u, &oneA, &plan);
    CHECK(plan.action == edpe::SrvBindAction::kForward);
    applySrvPlan(ctx.Get(), shadow, edpe::ShaderStage::kPS, 70u, 1u, &oneB, &plan);
    CHECK(plan.action == edpe::SrvBindAction::kForward);
    applySrvPlan(ctx.Get(), shadow, edpe::ShaderStage::kPS, 2u, 1u, &oneA, &plan);
    CHECK(plan.action == edpe::SrvBindAction::kSkip);
    expectedPs[2] = oneA;
    expectedPs[70] = oneB;
    verifyD3d11SrvParity(ctx.Get(), edpe::ShaderStage::kPS, 128u, expectedPs);

    // 3. Bind rtvA as RTV -> D3D11 auto-unbinds srvA (slot 2), leaving srvB (slot 70) bound.
    ID3D11RenderTargetView* rtvs[1] = {rtvA.Get()};
    ctx->OMSetRenderTargets(1u, rtvs, nullptr);
    shadow.onOutputHazard();
    expectedPs[2] = nullptr;
    verifyD3d11SrvParity(ctx.Get(), edpe::ShaderStage::kPS, 128u, expectedPs);

    // 4. Re-bind srvA after unbinding rtvA: shadow MUST NOT stale-skip slot 2!
    ID3D11RenderTargetView* nullRtv = nullptr;
    ctx->OMSetRenderTargets(1u, &nullRtv, nullptr);
    applySrvPlan(ctx.Get(), shadow, edpe::ShaderStage::kPS, 2u, 1u, &oneA, &plan);
    CHECK(plan.action == edpe::SrvBindAction::kForward);
    expectedPs[2] = oneA;
    verifyD3d11SrvParity(ctx.Get(), edpe::ShaderStage::kPS, 128u, expectedPs);

    // 5. Trimmed pointer offset with startSlot > 0 and plan.startSlot > startSlot.
    //    Bind srvB at CS slot 12, then clear [10, 20) -> MUST trim to [12, 13).
    applySrvPlan(ctx.Get(), shadow, edpe::ShaderStage::kCS, 12u, 1u, &oneB, &plan);
    CHECK(plan.action == edpe::SrvBindAction::kForward);
    expectedCs[12] = oneB;
    verifyD3d11SrvParity(ctx.Get(), edpe::ShaderStage::kCS, 128u, expectedCs);
    applySrvPlan(ctx.Get(), shadow, edpe::ShaderStage::kCS, 10u, 10u, null128, &plan);
    CHECK(plan.action == edpe::SrvBindAction::kTrimmed &&
          plan.startSlot == 12u && plan.numViews == 1u && plan.slotsSaved == 9u);
    expectedCs[12] = nullptr;
    verifyD3d11SrvParity(ctx.Get(), edpe::ShaderStage::kCS, 128u, expectedCs);

    // 6. Full 128-slot PS null clear trims to [2, 70] (69 slots, 59 saved).
    applySrvPlan(ctx.Get(), shadow, edpe::ShaderStage::kPS, 0u, 128u, null128, &plan);
    CHECK(plan.action == edpe::SrvBindAction::kTrimmed &&
          plan.startSlot == 2u && plan.numViews == 69u && plan.slotsSaved == 59u);
    expectedPs[2] = nullptr;
    expectedPs[70] = nullptr;
    verifyD3d11SrvParity(ctx.Get(), edpe::ShaderStage::kPS, 128u, expectedPs);

    // 7. Second 128-slot null clear MUST skip completely.
    applySrvPlan(ctx.Get(), shadow, edpe::ShaderStage::kPS, 0u, 128u, null128, &plan);
    CHECK(plan.action == edpe::SrvBindAction::kSkip && plan.slotsSaved == 128u);
    verifyD3d11SrvParity(ctx.Get(), edpe::ShaderStage::kPS, 128u, expectedPs);

    // 8. Re-bind srvA on PS and VS, trigger OMSetRenderTargetsAndUnorderedAccessViews (KEEP_RTV + non-null UAV).
    applySrvPlan(ctx.Get(), shadow, edpe::ShaderStage::kPS, 2u, 1u, &oneA, &plan);
    CHECK(plan.action == edpe::SrvBindAction::kForward);
    applySrvPlan(ctx.Get(), shadow, edpe::ShaderStage::kVS, 5u, 1u, &oneA, &plan);
    CHECK(plan.action == edpe::SrvBindAction::kForward);
    expectedPs[2] = oneA;
    expectedVs[5] = oneA;
    verifyD3d11SrvParity(ctx.Get(), edpe::ShaderStage::kPS, 128u, expectedPs);
    verifyD3d11SrvParity(ctx.Get(), edpe::ShaderStage::kVS, 128u, expectedVs);
    ID3D11UnorderedAccessView* uavs[1] = {uavA.Get()};
    ctx->OMSetRenderTargetsAndUnorderedAccessViews(
        D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL, nullptr, nullptr, 0u, 1u, uavs, nullptr);
    shadow.onOutputHazard();
    expectedPs[2] = nullptr;
    expectedVs[5] = nullptr;
    verifyD3d11SrvParity(ctx.Get(), edpe::ShaderStage::kPS, 128u, expectedPs);
    verifyD3d11SrvParity(ctx.Get(), edpe::ShaderStage::kVS, 128u, expectedVs);
    ID3D11UnorderedAccessView* nullUav = nullptr;
    ctx->OMSetRenderTargetsAndUnorderedAccessViews(
        D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL, nullptr, nullptr, 0u, 1u, &nullUav, nullptr);

    // 9. Re-bind srvA on CS and PS, trigger CSSetUnorderedAccessViews hazard.
    applySrvPlan(ctx.Get(), shadow, edpe::ShaderStage::kCS, 3u, 1u, &oneA, &plan);
    CHECK(plan.action == edpe::SrvBindAction::kForward);
    applySrvPlan(ctx.Get(), shadow, edpe::ShaderStage::kPS, 2u, 1u, &oneA, &plan);
    CHECK(plan.action == edpe::SrvBindAction::kForward);
    expectedCs[3] = oneA;
    expectedPs[2] = oneA;
    ctx->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
    shadow.onOutputHazard();
    expectedCs[3] = nullptr;
    expectedPs[2] = nullptr;
    verifyD3d11SrvParity(ctx.Get(), edpe::ShaderStage::kCS, 128u, expectedCs);
    verifyD3d11SrvParity(ctx.Get(), edpe::ShaderStage::kPS, 128u, expectedPs);
    ctx->CSSetUnorderedAccessViews(0u, 1u, &nullUav, nullptr);

    // 10. Trimmed null clear after rebind + views == nullptr invalidation check.
    applySrvPlan(ctx.Get(), shadow, edpe::ShaderStage::kPS, 2u, 1u, &oneA, &plan);
    expectedPs[2] = oneA;
    verifyD3d11SrvParity(ctx.Get(), edpe::ShaderStage::kPS, 128u, expectedPs);
    // Do not invoke D3D11 PSSetShaderResources(2, 1, nullptr) on WARP (NumViews > 0 with
    // nullptr dereferences NULL in d3d11.dll); exercise shadow invalidation directly and
    // verify the subsequent valid rebind forwards instead of skipping.
    plan = shadow.onStageSetShaderResources(edpe::ShaderStage::kPS, 2u, 1u, nullptr, false, false, false);
    CHECK(plan.action == edpe::SrvBindAction::kForward);
    // Shadow invalidated slot 2, so the valid rebind below must forward.
    applySrvPlan(ctx.Get(), shadow, edpe::ShaderStage::kPS, 2u, 1u, &oneA, &plan);
    CHECK(plan.action == edpe::SrvBindAction::kForward);
    expectedPs[2] = oneA;
    verifyD3d11SrvParity(ctx.Get(), edpe::ShaderStage::kPS, 128u, expectedPs);
    shadow.onOutputHazard();
    applySrvPlan(ctx.Get(), shadow, edpe::ShaderStage::kPS, 0u, 128u, null128, &plan);
    CHECK(plan.action == edpe::SrvBindAction::kTrimmed &&
          plan.startSlot == 2u && plan.numViews == 1u && plan.slotsSaved == 127u);
    expectedPs[2] = nullptr;
    verifyD3d11SrvParity(ctx.Get(), edpe::ShaderStage::kPS, 128u, expectedPs);

    // 11. Basic CB and Sampler parity.
    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = 16u;
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cb;
    CHECK(SUCCEEDED(dev->CreateBuffer(&cbd, nullptr, cb.GetAddressOf())));
    if (cb) {
        ID3D11Buffer* cbPtr = cb.Get();
        CHECK(!shadow.onStageSetConstantBuffers(edpe::ShaderStage::kPS, 1u, 1u, &cbPtr, true));
        ctx->PSSetConstantBuffers(1u, 1u, &cbPtr);
        CHECK(shadow.onStageSetConstantBuffers(edpe::ShaderStage::kPS, 1u, 1u, &cbPtr, true));
        ID3D11Buffer* gotCb = nullptr;
        ctx->PSGetConstantBuffers(1u, 1u, &gotCb);
        CHECK(gotCb == cbPtr);
        if (gotCb) gotCb->Release();
    }
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> smp;
    CHECK(SUCCEEDED(dev->CreateSamplerState(&sd, smp.GetAddressOf())));
    if (smp) {
        ID3D11SamplerState* smpPtr = smp.Get();
        CHECK(!shadow.onStageSetSamplers(edpe::ShaderStage::kVS, 0u, 1u, &smpPtr, true));
        ctx->VSSetSamplers(0u, 1u, &smpPtr);
        CHECK(shadow.onStageSetSamplers(edpe::ShaderStage::kVS, 0u, 1u, &smpPtr, true));
        ID3D11SamplerState* gotSmp = nullptr;
        ctx->VSGetSamplers(0u, 1u, &gotSmp);
        CHECK(gotSmp == smpPtr);
        if (gotSmp) gotSmp->Release();
    }
}

void testConfigRoundTrip() {
    namespace fs = std::filesystem;
    const std::wstring name =
        L"edpe_state_filter_test_" + std::to_wstring(GetCurrentProcessId()) + L".ini";
    const fs::path tmpPath = fs::temp_directory_path() / name;
    std::error_code ec;
    fs::remove(tmpPath, ec);

    auto& cfg = edpe::Config::instance();
    const bool origMaster = cfg.stateFilterEnabled;
    const bool origCb = cfg.stateFilterCbEnabled;
    const bool origSrv = cfg.stateFilterSrvEnabled;
    const bool origTrim = cfg.stateFilterNullSrvTrimEnabled;

    // Defaults when keys absent -> all true (1).
    {
        std::ofstream f(tmpPath);
        f << "[Upscaler]\nBackend=0\n";
    }
    cfg.loadFrom(tmpPath.wstring());
    CHECK(cfg.stateFilterEnabled == true);
    CHECK(cfg.stateFilterCbEnabled == true);
    CHECK(cfg.stateFilterSrvEnabled == true);
    CHECK(cfg.stateFilterNullSrvTrimEnabled == true);

    // Master=0 with sub-flags=1.
    {
        std::ofstream f(tmpPath);
        f << "[Optimizations]\n"
          << "StateFilter=0\n"
          << "StateFilterCb=1\n"
          << "StateFilterSrv=1\n"
          << "StateFilterNullSrvTrim=1\n";
    }
    cfg.loadFrom(tmpPath.wstring());
    CHECK(cfg.stateFilterEnabled == false);
    CHECK(cfg.stateFilterCbEnabled == true);
    CHECK(cfg.stateFilterSrvEnabled == true);
    CHECK(cfg.stateFilterNullSrvTrimEnabled == true);

    // Explicit mixed values + verify save() -> loadFrom() round-trip.
    cfg.stateFilterEnabled = true;
    cfg.stateFilterCbEnabled = false;
    cfg.stateFilterSrvEnabled = true;
    cfg.stateFilterNullSrvTrimEnabled = false;
    CHECK(cfg.saveTo(tmpPath.wstring()));
    cfg.stateFilterEnabled = false;
    cfg.stateFilterCbEnabled = true;
    cfg.stateFilterSrvEnabled = false;
    cfg.stateFilterNullSrvTrimEnabled = true;
    cfg.loadFrom(tmpPath.wstring());
    CHECK(cfg.stateFilterEnabled == true);
    CHECK(cfg.stateFilterCbEnabled == false);
    CHECK(cfg.stateFilterSrvEnabled == true);
    CHECK(cfg.stateFilterNullSrvTrimEnabled == false);

    // Restore singleton fields & clean up temp file.
    cfg.stateFilterEnabled = origMaster;
    cfg.stateFilterCbEnabled = origCb;
    cfg.stateFilterSrvEnabled = origSrv;
    cfg.stateFilterNullSrvTrimEnabled = origTrim;
    fs::remove(tmpPath, ec);
}

} // namespace

int main() {
    testWarpSrvHazardAndTrim();
    testConfigRoundTrip();
    std::printf("state_filter_warp_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
