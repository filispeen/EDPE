#include "dittosr_pass.h"
#include "dittosr_shader.h"
#include "d3d_compile_flags.h"
#include "log.h"

#include <cstring>
#include <cwchar>
#include <d3dcompiler.h>
#include "shader_cache.h"
#include <string>
#include <vector>

namespace edpe {

namespace {

constexpr UINT kDittoSrvs = 11;
constexpr UINT kDittoUavs = 5;
constexpr UINT kDittoUpGX = 16;
constexpr UINT kDittoUpGY = 8;
constexpr UINT kDittoCbSize = (sizeof(DittoSrConstants) + 15u) & ~15u;

struct SavedComputeState {
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> cs;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cb;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> samp;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srvs[kDittoSrvs];
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uavs[kDittoUavs];

    void save(ID3D11DeviceContext* ctx) {
        ctx->CSGetShader(&cs, nullptr, nullptr);
        ctx->CSGetConstantBuffers(0, 1, &cb);
        ctx->CSGetSamplers(0, 1, &samp);
        ID3D11ShaderResourceView* rawSrvs[kDittoSrvs]{};
        ID3D11UnorderedAccessView* rawUavs[kDittoUavs]{};
        ctx->CSGetShaderResources(0, kDittoSrvs, rawSrvs);
        ctx->CSGetUnorderedAccessViews(0, kDittoUavs, rawUavs);
        for (UINT i = 0; i < kDittoSrvs; ++i) srvs[i].Attach(rawSrvs[i]);
        for (UINT i = 0; i < kDittoUavs; ++i) uavs[i].Attach(rawUavs[i]);
    }

    void restore(ID3D11DeviceContext* ctx) {
        ID3D11UnorderedAccessView* nullUavs[kDittoUavs]{};
        ctx->CSSetUnorderedAccessViews(0, kDittoUavs, nullUavs, nullptr);
        ID3D11ShaderResourceView* rawSrvs[kDittoSrvs]{};
        ID3D11UnorderedAccessView* rawUavs[kDittoUavs]{};
        UINT keepCounts[kDittoUavs];
        for (UINT i = 0; i < kDittoSrvs; ++i) rawSrvs[i] = srvs[i].Get();
        for (UINT i = 0; i < kDittoUavs; ++i) {
            rawUavs[i] = uavs[i].Get();
            keepCounts[i] = ~0u;
        }
        ctx->CSSetShaderResources(0, kDittoSrvs, rawSrvs);
        ctx->CSSetUnorderedAccessViews(0, kDittoUavs, rawUavs, keepCounts);
        ctx->CSSetShader(cs.Get(), nullptr, 0);
        ID3D11Buffer* rawCb = cb.Get();
        ctx->CSSetConstantBuffers(0, 1, &rawCb);
        ID3D11SamplerState* rawSamp = samp.Get();
        ctx->CSSetSamplers(0, 1, &rawSamp);
    }
};

} // namespace

bool DittoSrPass::compileShader(const char* label, const char* bodyHlsl,
                                const D3D_SHADER_MACRO* defines,
                                ID3D11ComputeShader** outShader) {
    if (!device_ || !bodyHlsl || !outShader) return false;
    std::string source;
    source.reserve(std::strlen(kDittoSrCommonHlsl) + std::strlen(bodyHlsl) + 4);
    source.append(kDittoSrCommonHlsl);
    source.push_back('\n');
    source.append(bodyHlsl);

    std::vector<D3D_SHADER_MACRO> macros;
    if (defines) {
        for (const D3D_SHADER_MACRO* m = defines; m->Name != nullptr; ++m) {
            macros.push_back(*m);
        }
    }
    // vkd3d-shader 1.19 (Wine/Proton) does not implement indexed TGSM stores (E5017);
    // disable LDS tile caches under Wine while keeping them active on native Windows.
    if (edpe::isWineShaderRuntime()) {
        macros.push_back({"EDPE_NO_LDS", "1"});
    }
    const D3D_SHADER_MACRO* finalDefines = nullptr;
    if (!macros.empty()) {
        macros.push_back({nullptr, nullptr});
        finalDefines = macros.data();
    }

    Microsoft::WRL::ComPtr<ID3DBlob> bytecode;
    Microsoft::WRL::ComPtr<ID3DBlob> errors;
    const HRESULT hr = edpe::compileShaderCached(
        source.data(), source.size(), label,
        finalDefines, nullptr, "main", "cs_5_0",
        edpe::d3dCompileOptFlags(), 0,
        &bytecode, &errors);
    if (FAILED(hr) || !bytecode) {
        const char* errText = (errors && errors->GetBufferPointer())
            ? static_cast<const char*>(errors->GetBufferPointer())
            : "unknown";
        swprintf_s(lastError_, L"DittoSR D3DCompile(%hs) failed (0x%08X)", label, static_cast<unsigned>(hr));
        wchar_t logMsg[512];
        swprintf_s(logMsg, L"EDPE: DittoSR shader compile failed (%hs, hr=0x%08X): %.256hs",
                   label, static_cast<unsigned>(hr), errText);
        EdpeLog(logMsg);
        return false;
    }

    const HRESULT chr = device_->CreateComputeShader(
        bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr, outShader);
    if (FAILED(chr)) {
        swprintf_s(lastError_, L"DittoSR CreateComputeShader(%hs) failed (0x%08X)", label, static_cast<unsigned>(chr));
        return false;
    }
    return true;
}

bool DittoSrPass::initialize(ID3D11Device* device) {
    shutdown();
    if (!device) {
        swprintf_s(lastError_, L"D3D11 device not initialized");
        return false;
    }
    if (device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) {
        swprintf_s(lastError_, L"DittoSR requires D3D11 feature level 11_0");
        return false;
    }

    device_ = device;
    lastError_[0] = L'\0';

    const D3D_SHADER_MACRO kAsMacros[] = { {"ANTI_SHIMMER", "1"}, {nullptr, nullptr} };
    const D3D_SHADER_MACRO kFmMacros[] = { {"FUSED_MOTION", "1"}, {nullptr, nullptr} };
    const D3D_SHADER_MACRO kAsFmMacros[] = { {"FUSED_MOTION", "1"}, {"ANTI_SHIMMER", "1"}, {nullptr, nullptr} };

    if (!compileShader("dittosr_convert", kDittoSrConvertHlsl, nullptr, &csConvert_) ||
        !compileShader("dittosr_motion", kDittoSrMotionHlsl, nullptr, &csMotion_) ||
        !compileShader("dittosr_upscale", kDittoSrUpscaleHlsl, nullptr, &csUpscale_) ||
        !compileShader("dittosr_upscale_as", kDittoSrUpscaleHlsl, kAsMacros, &csUpscaleAs_) ||
        !compileShader("dittosr_sharpen", kDittoSrSharpenHlsl, nullptr, &csSharpen_)) {
        shutdown();
        return false;
    }

    // 1x fused-motion variants are optional; if compilation fails, 1x falls back to separate motion pass.
    if (!compileShader("dittosr_upscale_fm", kDittoSrUpscaleHlsl, kFmMacros, &csUpscaleFm_[0])) {
        csUpscaleFm_[0].Reset();
    }
    if (!compileShader("dittosr_upscale_as_fm", kDittoSrUpscaleHlsl, kAsFmMacros, &csUpscaleFm_[1])) {
        csUpscaleFm_[1].Reset();
    }
    lastError_[0] = L'\0';

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = kDittoCbSize;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device_->CreateBuffer(&bd, nullptr, &cb_))) {
        swprintf_s(lastError_, L"DittoSR CreateBuffer(CB) failed");
        shutdown();
        return false;
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device_->CreateSamplerState(&sd, &sampler_))) {
        swprintf_s(lastError_, L"DittoSR CreateSamplerState failed");
        shutdown();
        return false;
    }

    initialized_ = true;
    resetPending_ = true;
    EdpeLog(L"EDPE: DittoSrPass initialized (native D3D11 SM 5.0)");
    return true;
}

void DittoSrPass::releaseResources() {
    releaseTextures();
    stagingOut_ = {};
    cachedDirectDestTex_ = nullptr;
    cachedDirectDestFmt_ = DXGI_FORMAT_UNKNOWN;
    cachedDirectOutUav_.Reset();
    resetPending_ = true;
    cur_ = 0;
    prevJit_[0] = 0.0f;
    prevJit_[1] = 0.0f;
}

void DittoSrPass::shutdown() {
    releaseResources();
    csConvert_.Reset();
    csMotion_.Reset();
    csUpscale_.Reset();
    csUpscaleAs_.Reset();
    csUpscaleFm_[0].Reset();
    csUpscaleFm_[1].Reset();
    csSharpen_.Reset();
    cb_.Reset();
    sampler_.Reset();
    device_ = nullptr;
    initialized_ = false;
    for (auto& entry : supportCache_) {
        entry = {};
    }
}

bool DittoSrPass::makeTex(Tex& t, uint32_t w, uint32_t h, DXGI_FORMAT fmt) {
    t = {};
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &t.res)) ||
        FAILED(device_->CreateShaderResourceView(t.res.Get(), nullptr, &t.srv)) ||
        FAILED(device_->CreateUnorderedAccessView(t.res.Get(), nullptr, &t.uav))) {
        t = {};
        return false;
    }
    t.fmt = fmt;
    t.w = w;
    t.h = h;
    return true;
}

void DittoSrPass::releaseTextures() {
    for (Tex* t : {&mda_[0], &mda_[1], &hist_[0], &hist_[1], &aux_[0], &aux_[1],
                   &stab_[0], &stab_[1], &mom_[0], &mom_[1], &change1_, &expo_[0], &expo_[1]}) {
        *t = {};
    }
    texValid_ = false;
}

bool DittoSrPass::ensureTextures(ID3D11DeviceContext* context, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh,
                                 DXGI_FORMAT histFmt, DXGI_FORMAT stabFmt, bool* outResized) {
    if (outResized) *outResized = false;
    if (texValid_ &&
        mda_[0].w == rw && mda_[0].h == rh &&
        hist_[0].w == ow && hist_[0].h == oh &&
        hist_[0].fmt == histFmt && stab_[0].fmt == stabFmt) {
        return true;
    }
    if (outResized) *outResized = true;
    releaseTextures();

    const bool ok =
        makeTex(mda_[0], rw, rh, DXGI_FORMAT_R16G16B16A16_FLOAT) &&
        makeTex(mda_[1], rw, rh, DXGI_FORMAT_R16G16B16A16_FLOAT) &&
        makeTex(hist_[0], ow, oh, histFmt) &&
        makeTex(hist_[1], ow, oh, histFmt) &&
        makeTex(aux_[0], rw, rh, DXGI_FORMAT_R8G8B8A8_UNORM) &&
        makeTex(aux_[1], rw, rh, DXGI_FORMAT_R8G8B8A8_UNORM) &&
        makeTex(stab_[0], ow, oh, stabFmt) &&
        makeTex(stab_[1], ow, oh, stabFmt) &&
        makeTex(mom_[0], ow, oh, DXGI_FORMAT_R16G16_FLOAT) &&
        makeTex(mom_[1], ow, oh, DXGI_FORMAT_R16G16_FLOAT) &&
        makeTex(change1_, 1, 1, DXGI_FORMAT_R32_FLOAT) &&
        makeTex(expo_[0], 1, 1, DXGI_FORMAT_R32_FLOAT) &&
        makeTex(expo_[1], 1, 1, DXGI_FORMAT_R32_FLOAT);
    if (!ok) {
        releaseTextures();
        swprintf_s(lastError_, L"DittoSR internal texture allocation failed (%ux%u -> %ux%u)", rw, rh, ow, oh);
        return false;
    }
    if (context) {
        const float zero[4]{0.0f, 0.0f, 0.0f, 0.0f};
        context->ClearUnorderedAccessViewFloat(expo_[0].uav.Get(), zero);
        context->ClearUnorderedAccessViewFloat(expo_[1].uav.Get(), zero);
    }
    texValid_ = true;
    return true;
}

bool DittoSrPass::ensureStagingOutput(uint32_t w, uint32_t h, DXGI_FORMAT fmt) {
    if (stagingOut_.res && stagingOut_.w == w && stagingOut_.h == h && stagingOut_.fmt == fmt) {
        return true;
    }
    return makeTex(stagingOut_, w, h, fmt);
}

bool DittoSrPass::supportsTypedUavStore(DXGI_FORMAT fmt) {
    for (const auto& entry : supportCache_) {
        if (entry.fmt == fmt) return entry.ok;
    }
    const DXGI_FORMAT viewFmt = dittoSrViewFormat(fmt, true);
    UINT s1 = 0;
    D3D11_FEATURE_DATA_FORMAT_SUPPORT2 fs2{viewFmt, 0};
    const bool ok =
        SUCCEEDED(device_->CheckFormatSupport(viewFmt, &s1)) &&
        ((s1 & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW) != 0) &&
        SUCCEEDED(device_->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &fs2, sizeof(fs2))) &&
        ((fs2.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0);
    for (size_t i = 3; i > 0; --i) {
        supportCache_[i] = supportCache_[i - 1];
    }
    supportCache_[0] = {fmt, ok};
    return ok;
}

bool DittoSrPass::evaluate(ID3D11DeviceContext* context,
                           const TemporalFrameInputs& inputs,
                           ID3D11Texture2D* destinationTexture,
                           bool callerRestoresState) {
    if (!initialized_ || !device_ || !context) return false;
    const uint32_t rw = inputs.renderWidth;
    const uint32_t rh = inputs.renderHeight;
    const uint32_t ow = inputs.outputWidth;
    const uint32_t oh = inputs.outputHeight;
    if (!rw || !rh || !ow || !oh) return false;

    ID3D11Texture2D* destTex = destinationTexture ? destinationTexture : inputs.color;
    if (!destTex) return false;

    // Resolve SRVs (prefer caller-provided views to avoid per-frame D3D11 view churn).
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> tmpColorSrv, tmpDepthSrv, tmpMvSrv, tmpExpoSrv, tmpReacSrv;
    auto resolveSrv = [&](ID3D11Texture2D* tex, ID3D11ShaderResourceView* existing,
                          Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& tmp) -> ID3D11ShaderResourceView* {
        if (existing) return existing;
        if (!tex) return nullptr;
        D3D11_TEXTURE2D_DESC td{};
        tex->GetDesc(&td);
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = dittoSrViewFormat(td.Format, false);
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(device_->CreateShaderResourceView(tex, &sd, &tmp))) {
            return nullptr;
        }
        return tmp.Get();
    };

    ID3D11ShaderResourceView* vColor = resolveSrv(inputs.color, inputs.colorSrv, tmpColorSrv);
    ID3D11ShaderResourceView* vDepth = resolveSrv(inputs.depth, inputs.depthSrv, tmpDepthSrv);
    ID3D11ShaderResourceView* vMv = resolveSrv(inputs.motionVectors, inputs.motionSrv, tmpMvSrv);
    ID3D11ShaderResourceView* vExpo = resolveSrv(inputs.exposure, inputs.exposureSrv, tmpExpoSrv);
    ID3D11ShaderResourceView* vReac = resolveSrv(inputs.reactiveMask, inputs.reactiveMaskSrv, tmpReacSrv);
    if (!vColor || !vDepth || !vMv) {
        swprintf_s(lastError_, L"DittoSR missing color/depth/motion SRV");
        return false;
    }

    D3D11_TEXTURE2D_DESC destDesc{};
    destTex->GetDesc(&destDesc);
    const DXGI_FORMAT uavFmt = dittoSrViewFormat(destDesc.Format, true);
    const bool directUav =
        destTex != inputs.color &&
        destDesc.Width == ow && destDesc.Height == oh &&
        destDesc.SampleDesc.Count == 1 &&
        ((destDesc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0) &&
        supportsTypedUavStore(uavFmt);

    bool usingDirectOut = false;
    ID3D11UnorderedAccessView* vOut = nullptr;
    if (directUav) {
        if (cachedDirectDestTex_ == destTex && cachedDirectDestFmt_ == uavFmt && cachedDirectOutUav_) {
            vOut = cachedDirectOutUav_.Get();
            usingDirectOut = true;
        } else {
            cachedDirectOutUav_.Reset();
            cachedDirectDestTex_ = nullptr;
            cachedDirectDestFmt_ = DXGI_FORMAT_UNKNOWN;
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = uavFmt;
            ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            if (SUCCEEDED(device_->CreateUnorderedAccessView(destTex, &ud, &cachedDirectOutUav_))) {
                cachedDirectDestTex_ = destTex;
                cachedDirectDestFmt_ = uavFmt;
                vOut = cachedDirectOutUav_.Get();
                usingDirectOut = true;
            }
        }
    }
    if (!vOut) {
        if (!supportsTypedUavStore(uavFmt)) {
            swprintf_s(lastError_, L"DittoSR output format %d does not support typed UAV stores", static_cast<int>(uavFmt));
            return false;
        }
        if (!ensureStagingOutput(ow, oh, uavFmt)) {
            swprintf_s(lastError_, L"DittoSR staging output texture allocation failed");
            return false;
        }
        vOut = stagingOut_.uav.Get();
    }

    const DXGI_FORMAT histFmt = settings_.history10Bit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT;
    const bool useAntiShimmer = (settings_.antiShimmer != 0.0f);
    const DXGI_FORMAT preferredStabFmt = useAntiShimmer ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R8_UNORM;
    const DXGI_FORMAT fallbackStabFmt = useAntiShimmer ? DXGI_FORMAT_R16G16_FLOAT : DXGI_FORMAT_R16_FLOAT;
    const DXGI_FORMAT stabFmt = supportsTypedUavStore(preferredStabFmt) ? preferredStabFmt : fallbackStabFmt;

    bool resized = false;
    if (!ensureTextures(context, rw, rh, ow, oh, histFmt, stabFmt, &resized)) {
        return false;
    }

    const bool reset = inputs.reset || resetPending_ || resized;
    resetPending_ = false;

    D3D11_TEXTURE2D_DESC colorDesc{};
    if (inputs.color) {
        inputs.color->GetDesc(&colorDesc);
    }
    const bool isHdr = inputs.colorIsHdr || (inputs.color && dittoSrIsFloatFormat(colorDesc.Format));
    const bool autoExpo = (!vExpo) && isHdr && (rw >= 16u);

    TemporalFrameInputs effectiveInputs = inputs;
    effectiveInputs.colorIsHdr = isHdr;

    DittoSrConstants k{};
    fillDittoSrConstants(k, settings_, effectiveInputs, reset,
                         vExpo != nullptr, autoExpo, vReac != nullptr,
                         hist_[0].fmt == DXGI_FORMAT_R10G10B10A2_UNORM, prevJit_);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        swprintf_s(lastError_, L"DittoSR Map(CB) failed");
        return false;
    }
    std::memcpy(mapped.pData, &k, sizeof(k));
    context->Unmap(cb_.Get(), 0);

    SavedComputeState saved;
    if (!callerRestoresState) {
        saved.save(context);
    }

    ID3D11Buffer* cbRaw = cb_.Get();
    ID3D11SamplerState* sampRaw = sampler_.Get();
    context->CSSetConstantBuffers(0, 1, &cbRaw);
    context->CSSetSamplers(0, 1, &sampRaw);

    auto runPass = [&](ID3D11ComputeShader* cs,
                       ID3D11ShaderResourceView* const (&srvs)[kDittoSrvs],
                       ID3D11UnorderedAccessView* const (&uavs)[kDittoUavs],
                       UINT gx, UINT gy) {
        context->CSSetUnorderedAccessViews(0, kDittoUavs, uavs, nullptr);
        context->CSSetShaderResources(0, kDittoSrvs, srvs);
        context->CSSetShader(cs, nullptr, 0);
        context->Dispatch(gx, gy, 1);
    };

    cur_ ^= 1;
    Tex& mdaC = mda_[cur_];
    Tex& mdaP = mda_[cur_ ^ 1];
    Tex& histC = hist_[cur_];
    Tex& histP = hist_[cur_ ^ 1];
    Tex& auxC = aux_[cur_];
    Tex& auxP = aux_[cur_ ^ 1];
    Tex& stabC = stab_[cur_];
    Tex& stabP = stab_[cur_ ^ 1];
    Tex& momC = mom_[cur_];
    Tex& momP = mom_[cur_ ^ 1];
    Tex& expoC = expo_[cur_];
    Tex& expoP = expo_[cur_ ^ 1];

    ID3D11ShaderResourceView* expoIn = autoExpo ? expoP.srv.Get() : vExpo;
    ID3D11ShaderResourceView* expoNow = autoExpo ? expoC.srv.Get() : vExpo;

    // 1. Convert pass (render size + extra row for global change & auto-exposure).
    {
        ID3D11ShaderResourceView* s[kDittoSrvs] = {
            vDepth, vMv, vColor, histP.srv.Get(), nullptr, expoIn
        };
        ID3D11UnorderedAccessView* u[kDittoUavs] = {
            mdaC.uav.Get(), change1_.uav.Get(), autoExpo ? expoC.uav.Get() : nullptr
        };
        runPass(csConvert_.Get(), s, u, (rw + 7u) / 8u, (rh + 7u) / 8u + 1u);
    }

    // 2. Motion pass (render size; fused into upscale at 1x Native AA when available).
    ID3D11ComputeShader* fm = (rw == ow && rh == oh) ? csUpscaleFm_[useAntiShimmer ? 1 : 0].Get() : nullptr;
    if (!fm) {
        ID3D11ShaderResourceView* s[kDittoSrvs] = {
            auxP.srv.Get(), mdaC.srv.Get(), vColor, mdaP.srv.Get(), nullptr, expoNow
        };
        ID3D11UnorderedAccessView* u[kDittoUavs] = { auxC.uav.Get() };
        runPass(csMotion_.Get(), s, u, (rw + 7u) / 8u, (rh + 7u) / 8u);
    }

    // 3. Upscale pass (output size).
    {
        ID3D11ShaderResourceView* s[kDittoSrvs] = {
            histP.srv.Get(), mdaC.srv.Get(), vColor, fm ? nullptr : auxC.srv.Get(),
            change1_.srv.Get(), expoNow, vReac, stabP.srv.Get(),
            fm ? auxP.srv.Get() : nullptr, fm ? mdaP.srv.Get() : nullptr, momP.srv.Get()
        };
        ID3D11UnorderedAccessView* u[kDittoUavs] = {
            histC.uav.Get(), vOut, stabC.uav.Get(), fm ? auxC.uav.Get() : nullptr, momC.uav.Get()
        };
        ID3D11ComputeShader* upCs = fm ? fm : (useAntiShimmer ? csUpscaleAs_.Get() : csUpscale_.Get());
        runPass(upCs, s, u, (ow + kDittoUpGX - 1u) / kDittoUpGX, (oh + kDittoUpGY - 1u) / kDittoUpGY);
    }

    // 4. Sharpen pass (output size; skipped when fused, debug view active, or sharpen off).
    if (settings_.debugView == 0 && k.fusedSharpen <= 0.0f && k.sharpenMode < 1.5f) {
        ID3D11ShaderResourceView* s[kDittoSrvs] = {
            histC.srv.Get(), mdaC.srv.Get(), nullptr, nullptr, nullptr, expoNow, nullptr, stabC.srv.Get()
        };
        ID3D11UnorderedAccessView* u[kDittoUavs] = { nullptr, vOut };
        runPass(csSharpen_.Get(), s, u, (ow + 7u) / 8u, (oh + 7u) / 8u);
    }

    if (!callerRestoresState) {
        saved.restore(context);
    } else {
        ID3D11UnorderedAccessView* nullUavs[kDittoUavs]{};
        ID3D11ShaderResourceView* nullSrvs[kDittoSrvs]{};
        context->CSSetUnorderedAccessViews(0, kDittoUavs, nullUavs, nullptr);
        context->CSSetShaderResources(0, kDittoSrvs, nullSrvs);
        context->CSSetShader(nullptr, nullptr, 0);
    }

    if (!usingDirectOut && stagingOut_.res) {
        context->CopyResource(destTex, stagingOut_.res.Get());
    }
    return true;
}

} // namespace edpe
