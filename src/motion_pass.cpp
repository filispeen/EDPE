#include "motion_pass.h"
#include "elite_camera.h"
#include <cstring>
#include "motion_shader.h"
#if defined(EDPE_HAS_PRECOMPILED_MOTION_SHADERS) && EDPE_HAS_PRECOMPILED_MOTION_SHADERS
#include "motion_shaders_dxbc.h"
#endif
#include "renderdoc_support.h"
#include "log.h"

#include <d3dcompiler.h>
#include "shader_cache.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>

namespace edpe {

namespace {

bool isWineRuntime() {
    static const bool s_wine = []() {
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll && GetProcAddress(ntdll, "wine_get_version") != nullptr;
    }();
    return s_wine;
}

UINT motionCompileFlags() {
    // Wine's builtin d3dcompiler_47 (vkd3d-shader) can stall or fail under -O3 on
    // large compute shaders; DXVK + RADV/ACO still optimize the resulting DXBC.
    static const bool s_optO0 = []() {
        wchar_t buf[16]{};
        const DWORD len = GetEnvironmentVariableW(L"EDPE_MOTION_OPT_O0", buf, 16);
        return len == 1 && buf[0] == L'1';
    }();
    if (isWineRuntime()) {
        return s_optO0
            ? (D3DCOMPILE_SKIP_OPTIMIZATION | D3DCOMPILE_OPTIMIZATION_LEVEL0)
            : D3DCOMPILE_OPTIMIZATION_LEVEL1;
    }
    return D3DCOMPILE_OPTIMIZATION_LEVEL3;
}

bool isMotionDiagEnabled() {
    static const bool s_diag = []() {
        wchar_t buf[16]{};
        const DWORD len = GetEnvironmentVariableW(L"EDPE_MOTION_DIAG", buf, 16);
        return len == 1 && buf[0] == L'1';
    }();
    return s_diag;
}

#if defined(EDPE_HAS_PRECOMPILED_MOTION_SHADERS) && EDPE_HAS_PRECOMPILED_MOTION_SHADERS
bool forceRuntimeMotionCompile() {
    static const bool s_force = []() {
        wchar_t buf[16]{};
        const DWORD len = GetEnvironmentVariableW(L"EDPE_MOTION_FORCE_RUNTIME_COMPILE", buf, 16);
        return len == 1 && buf[0] == L'1';
    }();
    return s_force;
}
#endif

bool usePrecompiledMotionShaders() {
#if defined(EDPE_HAS_PRECOMPILED_MOTION_SHADERS) && EDPE_HAS_PRECOMPILED_MOTION_SHADERS
    return !forceRuntimeMotionCompile();
#else
    return false;
#endif
}

bool compileMotionComputeShader(ID3D11Device* device,
                                const D3D_SHADER_MACRO* macros,
                                const char* entryPoint,
                                const wchar_t* tag,
                                Microsoft::WRL::ComPtr<ID3D11ComputeShader>& outShader) {
    if (!device || !entryPoint) return false;
    Microsoft::WRL::ComPtr<ID3DBlob> code;
    Microsoft::WRL::ComPtr<ID3DBlob> err;
    const UINT flags = motionCompileFlags();
    const HRESULT hr = edpe::compileShaderCached(kMotionShader, sizeof(kMotionShader) - 1, nullptr, macros,
        nullptr, entryPoint, "cs_5_0", flags, 0, &code, &err);
    if (FAILED(hr) || !code) {
        wchar_t errWide[256]{};
        if (err && err->GetBufferPointer() && err->GetBufferSize() > 0) {
            const char* raw = static_cast<const char*>(err->GetBufferPointer());
            const int rawLen = static_cast<int>(err->GetBufferSize() > 240 ? 240 : err->GetBufferSize());
            MultiByteToWideChar(CP_UTF8, 0, raw, rawLen, errWide, 255);
            for (wchar_t& ch : errWide) {
                if (ch == L'\r' || ch == L'\n') ch = L' ';
            }
        }
        wchar_t msg[512]{};
        swprintf_s(msg, L"EDPE: MotionPass D3DCompile(%ls) failed hr=0x%08X flags=0x%X%ls%ls",
            tag ? tag : L"cs", static_cast<unsigned>(hr), flags,
            errWide[0] ? L" err=" : L"", errWide);
        EdpeLog(msg);
        return false;
    }
    const HRESULT hrCs = device->CreateComputeShader(
        code->GetBufferPointer(), code->GetBufferSize(), nullptr, &outShader);
    if (FAILED(hrCs)) {
        wchar_t msg[192]{};
        swprintf_s(msg, L"EDPE: MotionPass CreateComputeShader(%ls) failed hr=0x%08X",
            tag ? tag : L"cs", static_cast<unsigned>(hrCs));
        EdpeLog(msg);
        return false;
    }
    return true;
}

} // namespace

bool createMotionComputeShaderFromDxbc(ID3D11Device* device,
                                       const void* bytecode,
                                       std::size_t bytecodeSize,
                                       const wchar_t* tag,
                                       Microsoft::WRL::ComPtr<ID3D11ComputeShader>& outShader) {
    if (!device || !bytecode || bytecodeSize < 32u || (bytecodeSize % 4u) != 0u) {
        wchar_t msg[256]{};
        swprintf_s(msg, L"EDPE: MotionPass precompiled DXBC(%ls) invalid header/size (ptr=%p size=%zu)",
            tag ? tag : L"cs", bytecode, bytecodeSize);
        EdpeLog(msg);
        return false;
    }
    const auto* bytes = static_cast<const unsigned char*>(bytecode);
    if (bytes[0] != 0x44u || bytes[1] != 0x58u || bytes[2] != 0x42u || bytes[3] != 0x43u) {
        wchar_t msg[256]{};
        swprintf_s(msg, L"EDPE: MotionPass precompiled DXBC(%ls) bad magic (0x%02X%02X%02X%02X)",
            tag ? tag : L"cs",
            static_cast<unsigned>(bytes[0]), static_cast<unsigned>(bytes[1]),
            static_cast<unsigned>(bytes[2]), static_cast<unsigned>(bytes[3]));
        EdpeLog(msg);
        return false;
    }
    const HRESULT hr = device->CreateComputeShader(bytecode, bytecodeSize, nullptr, &outShader);
    if (FAILED(hr) || !outShader) {
        wchar_t msg[256]{};
        swprintf_s(msg, L"EDPE: MotionPass CreateComputeShader(%ls, precompiled %zuB) failed hr=0x%08X",
            tag ? tag : L"cs", bytecodeSize, static_cast<unsigned>(hr));
        EdpeLog(msg);
        return false;
    }
    return true;
}

bool MotionPass::isDiagEnabled() {
    return isMotionDiagEnabled();
}

bool MotionPass::hasPrecompiledShaders() {
#if defined(EDPE_HAS_PRECOMPILED_MOTION_SHADERS) && EDPE_HAS_PRECOMPILED_MOTION_SHADERS
    return true;
#else
    return false;
#endif
}

bool MotionPass::initialize(ID3D11Device* device, ID3D11DeviceContext* context) {
    if (!device || !context || device_ ||
        device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0 ||
        context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return false;
    Microsoft::WRL::ComPtr<ID3D11Device1> device1;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device1))) ||
        FAILED(context->QueryInterface(IID_PPV_ARGS(&context_)))) return false;
    const auto level = device->GetFeatureLevel();
    const UINT flags = device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED
        ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED : 0;
    if (FAILED(device1->CreateDeviceContextState(flags, &level, 1, D3D11_SDK_VERSION,
            __uuidof(ID3D11Device1), nullptr, &state_))) {
        state_.Reset();
    }

    UINT mv_support = 0;
    UINT depth_support = 0;
    if (FAILED(device->CheckFormatSupport(DXGI_FORMAT_R16G16_FLOAT, &mv_support)) ||
        !(mv_support & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) ||
        FAILED(device->CheckFormatSupport(DXGI_FORMAT_R32_FLOAT, &depth_support)) ||
        !(depth_support & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE)) return false;

    const bool usePrecompiled = usePrecompiledMotionShaders();
    bool baseShaderOk = false;
#if defined(EDPE_HAS_PRECOMPILED_MOTION_SHADERS) && EDPE_HAS_PRECOMPILED_MOTION_SHADERS
    if (usePrecompiled) {
        baseShaderOk = createMotionComputeShaderFromDxbc(
            device,
            edpe::precompiled::kMotionCsBaseDxbc,
            edpe::precompiled::kMotionCsBaseDxbcSize,
            L"cs_base",
            compute_);
    }
#endif
    if (!usePrecompiled) {
        D3D_SHADER_MACRO macrosBase[5]{};
        int baseMacroCount = 0;
        macrosBase[baseMacroCount++] = {"EDPE_MOTION_HAS_WEAPON", "0"};
        macrosBase[baseMacroCount++] = {"EDPE_MOTION_HAS_CELESTIAL", "0"};
        macrosBase[baseMacroCount++] = {"EDPE_MOTION_GPU_CAMERAS", "0"};
        if (isWineRuntime()) {
            macrosBase[baseMacroCount++] = {"EDPE_NO_GATHER", "1"};
        }
        macrosBase[baseMacroCount] = {nullptr, nullptr};
        baseShaderOk = compileMotionComputeShader(device, macrosBase, "cs", L"cs_base", compute_);
    }
    if (!baseShaderOk) {
        return false;
    }

    D3D11_SAMPLER_DESC sampDesc{};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampDesc.MinLOD = 0.0f;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device->CreateSamplerState(&sampDesc, &point_sampler_))) return false;

    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = 40 * sizeof(float);
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&desc, nullptr, &constants_))) return false;
    device_ = device;
    using_precompiled_shaders_ = usePrecompiled;
    wchar_t initMsg[192]{};
    swprintf_s(initMsg, L"EDPE: MotionPass initialized (wine=%d precompiled=%d flags=0x%X ctxState=%d)",
        isWineRuntime() ? 1 : 0, using_precompiled_shaders_ ? 1 : 0, motionCompileFlags(), state_ ? 1 : 0);
    EdpeLog(initMsg);
    return true;
}

bool MotionPass::ensureFullComputeShader() {
    if (compute_full_) return true;
    if (compute_full_attempted_ || !device_) return false;
    compute_full_attempted_ = true;
#if defined(EDPE_HAS_PRECOMPILED_MOTION_SHADERS) && EDPE_HAS_PRECOMPILED_MOTION_SHADERS
    if (using_precompiled_shaders_) {
        return createMotionComputeShaderFromDxbc(
            device_.Get(),
            edpe::precompiled::kMotionCsFullDxbc,
            edpe::precompiled::kMotionCsFullDxbcSize,
            L"cs_full",
            compute_full_);
    }
#endif
    D3D_SHADER_MACRO macrosFull[5]{};
    int fullMacroCount = 0;
    macrosFull[fullMacroCount++] = {"EDPE_MOTION_HAS_WEAPON", "1"};
    macrosFull[fullMacroCount++] = {"EDPE_MOTION_HAS_CELESTIAL", "1"};
    macrosFull[fullMacroCount++] = {"EDPE_MOTION_GPU_CAMERAS", "0"};
    if (isWineRuntime()) {
        macrosFull[fullMacroCount++] = {"EDPE_NO_GATHER", "1"};
    }
    macrosFull[fullMacroCount] = {nullptr, nullptr};
    return compileMotionComputeShader(device_.Get(), macrosFull, "cs", L"cs_full", compute_full_);
}

bool MotionPass::ensureGpuComputeShader() {
    if (compute_gpu_) return true;
    if (compute_gpu_attempted_ || !device_) return false;
    compute_gpu_attempted_ = true;
#if defined(EDPE_HAS_PRECOMPILED_MOTION_SHADERS) && EDPE_HAS_PRECOMPILED_MOTION_SHADERS
    if (using_precompiled_shaders_) {
        return createMotionComputeShaderFromDxbc(
            device_.Get(),
            edpe::precompiled::kMotionCsGpuDxbc,
            edpe::precompiled::kMotionCsGpuDxbcSize,
            L"cs_gpu",
            compute_gpu_);
    }
#endif
    D3D_SHADER_MACRO macrosGpu[5]{};
    int gpuMacroCount = 0;
    macrosGpu[gpuMacroCount++] = {"EDPE_MOTION_HAS_WEAPON", "0"};
    macrosGpu[gpuMacroCount++] = {"EDPE_MOTION_HAS_CELESTIAL", "0"};
    macrosGpu[gpuMacroCount++] = {"EDPE_MOTION_GPU_CAMERAS", "1"};
    if (isWineRuntime()) {
        macrosGpu[gpuMacroCount++] = {"EDPE_NO_GATHER", "1"};
    }
    macrosGpu[gpuMacroCount] = {nullptr, nullptr};
    return compileMotionComputeShader(device_.Get(), macrosGpu, "cs_gpu", L"cs_gpu", compute_gpu_);
}

bool MotionPass::ensureCockpitTileShader() {
    if (cockpit_tile_cs_) return true;
    if (cockpit_tile_attempted_ || !device_) return false;
    cockpit_tile_attempted_ = true;
#if defined(EDPE_HAS_PRECOMPILED_MOTION_SHADERS) && EDPE_HAS_PRECOMPILED_MOTION_SHADERS
    if (using_precompiled_shaders_) {
        return createMotionComputeShaderFromDxbc(
            device_.Get(),
            edpe::precompiled::kMotionCsCockpitTilesDxbc,
            edpe::precompiled::kMotionCsCockpitTilesDxbcSize,
            L"cs_cockpit_tiles",
            cockpit_tile_cs_);
    }
#endif
    D3D_SHADER_MACRO macrosTile[3]{};
    int macroCount = 0;
    macrosTile[macroCount++] = {"EDPE_COCKPIT_TILE_PASS", "1"};
    if (isWineRuntime()) {
        macrosTile[macroCount++] = {"EDPE_NO_LDS", "1"};
    }
    macrosTile[macroCount] = {nullptr, nullptr};
    return compileMotionComputeShader(device_.Get(), macrosTile, "cs_cockpit_tiles", L"cs_cockpit_tiles", cockpit_tile_cs_);
}

bool MotionPass::ensureFgDilateShader() {
    if (fg_dilate_cs_) return true;
    if (fg_dilate_attempted_ || !device_) return false;
    fg_dilate_attempted_ = true;
#if defined(EDPE_HAS_PRECOMPILED_MOTION_SHADERS) && EDPE_HAS_PRECOMPILED_MOTION_SHADERS
    if (using_precompiled_shaders_) {
        return createMotionComputeShaderFromDxbc(
            device_.Get(),
            edpe::precompiled::kMotionCsFgDilateDxbc,
            edpe::precompiled::kMotionCsFgDilateDxbcSize,
            L"cs_fg_dilate_mvec",
            fg_dilate_cs_);
    }
#endif
    D3D_SHADER_MACRO macrosDilate[3]{};
    int macroCount = 0;
    macrosDilate[macroCount++] = {"EDPE_FG_DILATE_PASS", "1"};
    if (isWineRuntime()) {
        macrosDilate[macroCount++] = {"EDPE_NO_LDS", "1"};
    }
    macrosDilate[macroCount] = {nullptr, nullptr};
    return compileMotionComputeShader(device_.Get(), macrosDilate, "cs_fg_dilate_mvec", L"cs_fg_dilate_mvec", fg_dilate_cs_);
}

bool MotionPass::ensureDiagResources() {
    if (diag_disabled_) return false;
    if (diag_cs_ && diag_buf_ && diag_uav_ && diag_staging_) return true;
    if (diag_attempted_ || !device_) return false;
    diag_attempted_ = true;

    bool diagShaderOk = false;
#if defined(EDPE_HAS_PRECOMPILED_MOTION_SHADERS) && EDPE_HAS_PRECOMPILED_MOTION_SHADERS
    if (using_precompiled_shaders_) {
        diagShaderOk = createMotionComputeShaderFromDxbc(
            device_.Get(),
            edpe::precompiled::kMotionCsDiagDxbc,
            edpe::precompiled::kMotionCsDiagDxbcSize,
            L"cs_diag",
            diag_cs_);
    }
#endif
    if (!using_precompiled_shaders_) {
        const D3D_SHADER_MACRO macrosDiag[] = {
            {"EDPE_MOTION_DIAG_PASS", "1"},
            {nullptr, nullptr},
        };
        diagShaderOk = compileMotionComputeShader(device_.Get(), macrosDiag, "cs_diag", L"cs_diag", diag_cs_);
    }
    if (!diagShaderOk) {
        diag_cs_.Reset();
        diag_disabled_ = true;
        EdpeLog(L"EDPE: MotionPass Gate A0 diag shader init failed; disabling diagnostics");
        return false;
    }

    D3D11_BUFFER_DESC bufDesc{};
    bufDesc.ByteWidth = 64u;
    bufDesc.Usage = D3D11_USAGE_DEFAULT;
    bufDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bufDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bufDesc.StructureByteStride = 16u;

    D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.Format = DXGI_FORMAT_UNKNOWN;
    uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    uavDesc.Buffer.FirstElement = 0u;
    uavDesc.Buffer.NumElements = 4u;
    uavDesc.Buffer.Flags = 0u;

    D3D11_BUFFER_DESC stgDesc{};
    stgDesc.ByteWidth = 64u;
    stgDesc.Usage = D3D11_USAGE_STAGING;
    stgDesc.BindFlags = 0u;
    stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stgDesc.MiscFlags = 0u;
    stgDesc.StructureByteStride = 0u;

    const HRESULT hrBuf = device_->CreateBuffer(&bufDesc, nullptr, &diag_buf_);
    const HRESULT hrUav = SUCCEEDED(hrBuf)
        ? device_->CreateUnorderedAccessView(diag_buf_.Get(), &uavDesc, &diag_uav_)
        : hrBuf;
    const HRESULT hrStg = SUCCEEDED(hrUav)
        ? device_->CreateBuffer(&stgDesc, nullptr, &diag_staging_)
        : hrUav;
    if (FAILED(hrBuf) || FAILED(hrUav) || FAILED(hrStg) ||
        !diag_buf_ || !diag_uav_ || !diag_staging_) {
        diag_cs_.Reset();
        diag_buf_.Reset();
        diag_uav_.Reset();
        diag_staging_.Reset();
        diag_disabled_ = true;
        wchar_t msg[256]{};
        std::swprintf(msg, 256,
            L"EDPE: MotionPass Gate A0 diag buffer init failed (buf=0x%08X uav=0x%08X stg=0x%08X); disabling diagnostics",
            static_cast<unsigned>(hrBuf), static_cast<unsigned>(hrUav), static_cast<unsigned>(hrStg));
        EdpeLog(msg);
        return false;
    }

    SetD3D11DebugName(diag_buf_.Get(), "EDPE_MotionDiagBuf");
    SetD3D11DebugName(diag_staging_.Get(), "EDPE_MotionDiagStaging");
    return true;
}

bool MotionPass::ensureCockpitTileTexture(UINT width, UINT height) {
    if (!device_ || !width || !height) return false;
    const UINT tileW = (width + 15u) / 16u;
    const UINT tileH = (height + 15u) / 16u;
    if (cockpit_tile_tex_ && cockpit_tile_uav_ && cockpit_tile_srv_ &&
        cockpit_tile_w_ == tileW && cockpit_tile_h_ == tileH) {
        return true;
    }

    cockpit_tile_tex_.Reset();
    cockpit_tile_uav_.Reset();
    cockpit_tile_srv_.Reset();
    cockpit_tile_w_ = 0;
    cockpit_tile_h_ = 0;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = tileW;
    td.Height = tileH;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &tex)) ||
        FAILED(device_->CreateUnorderedAccessView(tex.Get(), nullptr, &uav)) ||
        FAILED(device_->CreateShaderResourceView(tex.Get(), nullptr, &srv))) {
        return false;
    }

    cockpit_tile_tex_ = tex;
    cockpit_tile_uav_ = uav;
    cockpit_tile_srv_ = srv;
    cockpit_tile_w_ = tileW;
    cockpit_tile_h_ = tileH;
    SetD3D11DebugName(cockpit_tile_tex_.Get(), "EDPE_CockpitMotionTiles");
    return true;
}

bool MotionPass::ensureFgDilatedOutput(UINT width, UINT height) {
    if (!device_ || !width || !height) return false;
    if (fg_dilated_tex_ && fg_dilated_uav_ && fg_dilated_srv_ &&
        fg_dilated_w_ == width && fg_dilated_h_ == height) {
        return true;
    }

    fg_dilated_tex_.Reset();
    fg_dilated_uav_.Reset();
    fg_dilated_srv_.Reset();
    fg_dilated_w_ = 0;
    fg_dilated_h_ = 0;
    invalidateFgDilateValidationCache();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16_FLOAT;
    td.SampleDesc.Count = 1;
    td.SampleDesc.Quality = 0;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &tex)) ||
        FAILED(device_->CreateUnorderedAccessView(tex.Get(), nullptr, &uav)) ||
        FAILED(device_->CreateShaderResourceView(tex.Get(), nullptr, &srv))) {
        return false;
    }

    fg_dilated_tex_ = tex;
    fg_dilated_uav_ = uav;
    fg_dilated_srv_ = srv;
    fg_dilated_w_ = width;
    fg_dilated_h_ = height;
    SetD3D11DebugName(fg_dilated_tex_.Get(), "EDPE_FgDilatedMotion");
    return true;
}

bool MotionPass::ensureOutputs(UINT width, UINT height, bool needClassOutput, bool needReactiveOutput,
    bool needPrevCanonicalDepth) {
    const bool sizeChanged = (width != width_ || height != height_);
    if (!output_texture_ || !depth_output_texture_[0] || sizeChanged) {
        D3D11_TEXTURE2D_DESC mvDesc{};
        mvDesc.Width = width;
        mvDesc.Height = height;
        mvDesc.MipLevels = mvDesc.ArraySize = 1;
        mvDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
        mvDesc.SampleDesc.Count = 1;
        mvDesc.Usage = D3D11_USAGE_DEFAULT;
        mvDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;

        Microsoft::WRL::ComPtr<ID3D11Texture2D> mvTex;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> mvUav;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> mvSrv;
        if (FAILED(device_->CreateTexture2D(&mvDesc, nullptr, &mvTex)) ||
            FAILED(device_->CreateUnorderedAccessView(mvTex.Get(), nullptr, &mvUav)) ||
            FAILED(device_->CreateShaderResourceView(mvTex.Get(), nullptr, &mvSrv))) return false;

        D3D11_TEXTURE2D_DESC depthDesc = mvDesc;
        depthDesc.Format = DXGI_FORMAT_R32_FLOAT;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> depthTex;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> depthUav;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> depthSrv;
        if (FAILED(device_->CreateTexture2D(&depthDesc, nullptr, &depthTex)) ||
            FAILED(device_->CreateUnorderedAccessView(depthTex.Get(), nullptr, &depthUav)) ||
            FAILED(device_->CreateShaderResourceView(depthTex.Get(), nullptr, &depthSrv))) return false;

        output_texture_ = mvTex;
        output_uav_ = mvUav;
        output_srv_ = mvSrv;
        SetD3D11DebugName(output_texture_.Get(), "EDPE_MotionVectors");

        depth_output_texture_[0] = depthTex;
        depth_output_uav_[0] = depthUav;
        depth_output_srv_[0] = depthSrv;
        depth_output_texture_[1].Reset();
        depth_output_uav_[1].Reset();
        depth_output_srv_[1].Reset();
        depth_write_idx_ = 0;
        depth_slot_valid_[0] = depth_slot_valid_[1] = false;
        has_prev_canonical_depth_ = false;
        SetD3D11DebugName(depth_output_texture_[0].Get(), "EDPE_CanonicalDepth");

        class_output_texture_.Reset();
        class_output_uav_.Reset();
        class_output_srv_.Reset();

        reactive_output_texture_.Reset();
        reactive_output_uav_.Reset();
        reactive_output_srv_.Reset();

        fg_dilated_tex_.Reset();
        fg_dilated_uav_.Reset();
        fg_dilated_srv_.Reset();
        fg_dilated_w_ = 0;
        fg_dilated_h_ = 0;
        invalidateFgDilateValidationCache();

        active_output_tex_ = nullptr;
        active_output_uav_ = nullptr;
        active_output_srv_ = nullptr;
        active_depth_tex_ = nullptr;
        active_depth_srv_ = nullptr;

        width_ = width;
        height_ = height;
    }

    if (needPrevCanonicalDepth) {
        if (!depth_output_texture_[1]) {
            D3D11_TEXTURE2D_DESC depthDesc{};
            depthDesc.Width = width;
            depthDesc.Height = height;
            depthDesc.MipLevels = depthDesc.ArraySize = 1;
            depthDesc.Format = DXGI_FORMAT_R32_FLOAT;
            depthDesc.SampleDesc.Count = 1;
            depthDesc.Usage = D3D11_USAGE_DEFAULT;
            depthDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;

            Microsoft::WRL::ComPtr<ID3D11Texture2D> depthTex;
            Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> depthUav;
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> depthSrv;
            if (SUCCEEDED(device_->CreateTexture2D(&depthDesc, nullptr, &depthTex)) &&
                SUCCEEDED(device_->CreateUnorderedAccessView(depthTex.Get(), nullptr, &depthUav)) &&
                SUCCEEDED(device_->CreateShaderResourceView(depthTex.Get(), nullptr, &depthSrv))) {
                depth_output_texture_[1] = depthTex;
                depth_output_uav_[1] = depthUav;
                depth_output_srv_[1] = depthSrv;
                depth_slot_valid_[1] = false;
                SetD3D11DebugName(depth_output_texture_[1].Get(), "EDPE_CanonicalDepthPrev");
            }
        }
    } else if (depth_output_texture_[1]) {
        if (depth_write_idx_ != 0) {
            std::swap(depth_output_texture_[0], depth_output_texture_[1]);
            std::swap(depth_output_uav_[0], depth_output_uav_[1]);
            std::swap(depth_output_srv_[0], depth_output_srv_[1]);
            std::swap(depth_slot_valid_[0], depth_slot_valid_[1]);
            depth_write_idx_ = 0;
        }
        depth_output_texture_[1].Reset();
        depth_output_uav_[1].Reset();
        depth_output_srv_[1].Reset();
        depth_slot_valid_[1] = false;
        has_prev_canonical_depth_ = false;
    }

    if (needClassOutput && !class_output_texture_) {
        D3D11_TEXTURE2D_DESC classDesc{};
        classDesc.Width = width;
        classDesc.Height = height;
        classDesc.MipLevels = classDesc.ArraySize = 1;
        classDesc.Format = DXGI_FORMAT_R8_UINT;
        classDesc.SampleDesc.Count = 1;
        classDesc.Usage = D3D11_USAGE_DEFAULT;
        classDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;

        Microsoft::WRL::ComPtr<ID3D11Texture2D> classTex;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> classUav;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> classSrv;
        if (SUCCEEDED(device_->CreateTexture2D(&classDesc, nullptr, &classTex)) &&
            SUCCEEDED(device_->CreateUnorderedAccessView(classTex.Get(), nullptr, &classUav)) &&
            SUCCEEDED(device_->CreateShaderResourceView(classTex.Get(), nullptr, &classSrv))) {
            class_output_texture_ = classTex;
            class_output_uav_ = classUav;
            class_output_srv_ = classSrv;
            SetD3D11DebugName(class_output_texture_.Get(), "EDPE_MotionClass");
        }
    }

    if (needReactiveOutput && !reactive_output_texture_) {
        D3D11_TEXTURE2D_DESC reactiveDesc{};
        reactiveDesc.Width = width;
        reactiveDesc.Height = height;
        reactiveDesc.MipLevels = reactiveDesc.ArraySize = 1;
        reactiveDesc.Format = DXGI_FORMAT_R8_UNORM;
        reactiveDesc.SampleDesc.Count = 1;
        reactiveDesc.Usage = D3D11_USAGE_DEFAULT;
        reactiveDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;

        Microsoft::WRL::ComPtr<ID3D11Texture2D> reactiveTex;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> reactiveUav;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> reactiveSrv;
        if (SUCCEEDED(device_->CreateTexture2D(&reactiveDesc, nullptr, &reactiveTex)) &&
            SUCCEEDED(device_->CreateUnorderedAccessView(reactiveTex.Get(), nullptr, &reactiveUav)) &&
            SUCCEEDED(device_->CreateShaderResourceView(reactiveTex.Get(), nullptr, &reactiveSrv))) {
            reactive_output_texture_ = reactiveTex;
            reactive_output_uav_ = reactiveUav;
            reactive_output_srv_ = reactiveSrv;
            SetD3D11DebugName(reactive_output_texture_.Get(), "EDPE_MotionReactive");
        }
    }
    return true;
}

bool MotionPass::render(ID3D11ShaderResourceView* depth, const CameraProjection& now,
    const CameraProjection& previous, UINT width, UINT height,
    float jitterX, float jitterY, float prevJitterX, float prevJitterY, bool reset,
    ID3D11ShaderResourceView* prevDepth,
    bool preserveContextState,
    bool zeroTranslation,
    bool enableClassOutput,
    ID3D11ShaderResourceView* weaponMotion,
    ID3D11ShaderResourceView* sceneStencil,
    ID3D11ShaderResourceView* celestialRecords,
    uint32_t celestialCount,
    bool clampCockpit,
    bool enableReactiveOutput,
    bool inSrv,
    ID3D11ShaderResourceView* emissiveColor,
    float emissiveReactiveScale,
    ID3D11ShaderResourceView* holoMask,
    bool keepPrevCanonicalDepth,
    const MotionPassExternalOutputs* externalOutputs,
    bool conservativeReactive,
    float viewmodelNearScale,
    bool hasNpcOrShipMotion,
    bool writeDepthOutput) {
    active_output_tex_ = nullptr;
    active_output_uav_ = nullptr;
    active_output_srv_ = nullptr;
    active_depth_tex_ = nullptr;
    active_depth_srv_ = nullptr;
    if (!device_ || !depth || !width || !height ||
        !(now.scaleX > 0 && now.scaleY > 0 && now.depthB > 0 &&
          previous.scaleX > 0 && previous.scaleY > 0) ||
        !std::isfinite(now.scaleX) || !std::isfinite(now.scaleY) ||
        !std::isfinite(now.depthB) || !std::isfinite(previous.scaleX) ||
        !std::isfinite(previous.scaleY) ||
        !std::isfinite(jitterX) || !std::isfinite(jitterY) ||
        !std::isfinite(prevJitterX) || !std::isfinite(prevJitterY)) return false;
    for (float value : now.worldFromView) if (!std::isfinite(value)) return false;
    for (float value : previous.worldFromView) if (!std::isfinite(value)) return false;
    const float emScale = std::isfinite(emissiveReactiveScale)
        ? std::clamp(emissiveReactiveScale, 0.0f, 1.0f) : 0.85f;
    const bool useWeapon = (weaponMotion != nullptr && !reset);
    const bool useCelestial = (celestialRecords != nullptr && celestialCount > 0u && !reset);
    const bool useEmissive = (emissiveColor != nullptr && enableReactiveOutput && !reset && emScale > 0.0f);
    const int modeFlags =
        ((prevDepth && !reset) ? 1 : 0) |
        (enableClassOutput ? 4 : 0) |
        (reset ? 8 : 0) |
        (useWeapon ? 16 : 0) |
        (useCelestial ? 32 : 0) |
        (clampCockpit ? 64 : 0) |
        (enableReactiveOutput ? 512 : 0) |
        (inSrv ? 1024 : 0) |
        (useEmissive ? 2048 : 0) |
        (holoMask != nullptr ? 4096 : 0) |
        ((enableReactiveOutput && conservativeReactive) ? 8192 : 0) |
        ((useWeapon && hasNpcOrShipMotion) ? 16384 : 0) |
        ((!writeDepthOutput && !keepPrevCanonicalDepth) ? 32768 : 0);
    // Precompute relative view-space transform M_rel = R_prev^T * R_now,
    // t_rel = R_prev^T * (t_now - t_prev) in double precision on CPU to avoid
    // float32 cancellation during translation and halve per-pixel ALU.
    const double dx = zeroTranslation ? 0.0
        : (static_cast<double>(now.worldFromView[3]) - static_cast<double>(previous.worldFromView[3]));
    const double dy = zeroTranslation ? 0.0
        : (static_cast<double>(now.worldFromView[7]) - static_cast<double>(previous.worldFromView[7]));
    const double dz = zeroTranslation ? 0.0
        : (static_cast<double>(now.worldFromView[11]) - static_cast<double>(previous.worldFromView[11]));
    float values[40]{};
    for (unsigned r = 0; r < 3; ++r) {
        const double p0 = static_cast<double>(previous.worldFromView[0 * 4 + r]);
        const double p1 = static_cast<double>(previous.worldFromView[1 * 4 + r]);
        const double p2 = static_cast<double>(previous.worldFromView[2 * 4 + r]);
        for (unsigned c = 0; c < 3; ++c) {
            values[r * 4 + c] = static_cast<float>(
                p0 * static_cast<double>(now.worldFromView[0 * 4 + c]) +
                p1 * static_cast<double>(now.worldFromView[1 * 4 + c]) +
                p2 * static_cast<double>(now.worldFromView[2 * 4 + c]));
        }
        values[r * 4 + 3] = static_cast<float>(p0 * dx + p1 * dy + p2 * dz);
    }
    const float wf = static_cast<float>(width);
    const float hf = static_cast<float>(height);
    values[12] = static_cast<float>(std::sqrt(dx * dx + dy * dy + dz * dz)); // prev0.x = translationStep
    values[13] = (now.depthB > 0.0f) ? (now.depthB / 50000.0f) : 1e-6f; // prev0.y = celestialDepthThresh
    values[14] = static_cast<float>(useCelestial ? (celestialCount > 16u ? 16u : celestialCount) : 0u); // prev0.z
    values[15] = emScale; // prev0.w = emissiveReactiveScale
    values[16] = 2.0f / wf;          // prev1.x
    values[17] = -2.0f / hf;         // prev1.y
    values[18] = 1.0f / now.scaleX;  // prev1.z
    values[19] = 1.0f / now.scaleY;  // prev1.w
    values[20] = previous.scaleX * (0.5f * wf);   // prev2.x
    values[21] = -previous.scaleY * (0.5f * hf);  // prev2.y
    values[22] = 0.5f * wf;                       // prev2.z
    values[23] = 0.5f * hf;                       // prev2.w
    values[24] = now.scaleX;
    values[25] = now.scaleY;
    values[26] = previous.scaleX;
    values[27] = previous.scaleY;
    values[28] = now.depthB;
    values[29] = wf;
    values[30] = hf;
    values[31] = static_cast<float>(modeFlags);
    values[32] = jitterX;
    values[33] = jitterY;
    values[34] = prevJitterX;
    values[35] = prevJitterY;
    values[36] = std::isfinite(viewmodelNearScale) ? std::clamp(viewmodelNearScale, 0.05f, 1.0f) : 1.0f;
    values[37] = (std::isfinite(previous.depthB) && previous.depthB > 0.0f) ? previous.depthB : now.depthB;
    values[38] = 1.0f / wf;
    values[39] = 1.0f / hf;
    return renderInternal(depth,
        (prevDepth && !reset) ? prevDepth : nullptr,
        useWeapon ? weaponMotion : nullptr,
        useWeapon ? sceneStencil : nullptr,
        useCelestial ? celestialRecords : nullptr,
        useEmissive ? emissiveColor : nullptr,
        holoMask,
        values, nullptr, nullptr, width, height, preserveContextState, enableClassOutput, enableReactiveOutput,
        keepPrevCanonicalDepth, externalOutputs, &now, &previous);
}

bool MotionPass::renderGpuCameras(ID3D11ShaderResourceView* depth,
    ID3D11Buffer* now, ID3D11Buffer* previous, UINT width, UINT height,
    float jitterX, float jitterY, float prevJitterX, float prevJitterY, bool reset,
    ID3D11ShaderResourceView* prevDepth,
    bool enableClassOutput) {
    active_output_tex_ = nullptr;
    active_output_uav_ = nullptr;
    active_output_srv_ = nullptr;
    active_depth_tex_ = nullptr;
    active_depth_srv_ = nullptr;
    if (!device_ || !now || !previous || !width || !height ||
        !std::isfinite(jitterX) || !std::isfinite(jitterY) ||
        !std::isfinite(prevJitterX) || !std::isfinite(prevJitterY)) return false;
    ID3D11Buffer* camera_buffers[] = {now, previous};
    for (auto* buffer : camera_buffers) {
        D3D11_BUFFER_DESC desc{};
        buffer->GetDesc(&desc);
        Microsoft::WRL::ComPtr<ID3D11Device> owner;
        buffer->GetDevice(&owner);
        if (owner.Get() != device_.Get() || !edpe::isSceneCbByteWidth(desc.ByteWidth) ||
            !(desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) return false;
    }
    const int modeFlags =
        ((prevDepth && !reset) ? 1 : 0) |
        (enableClassOutput ? 4 : 0) |
        (reset ? 8 : 0);
    float values[40]{};
    values[29] = static_cast<float>(width);
    values[30] = static_cast<float>(height);
    values[31] = static_cast<float>(modeFlags);
    values[32] = jitterX;
    values[33] = jitterY;
    values[34] = prevJitterX;
    values[35] = prevJitterY;
    values[36] = 1.0f;
    return renderInternal(depth,
        (prevDepth && !reset) ? prevDepth : nullptr,
        nullptr, nullptr, nullptr, nullptr, nullptr,
        values, now, previous, width, height, true, enableClassOutput, false);
}

bool MotionPass::renderInternal(ID3D11ShaderResourceView* depth,
    ID3D11ShaderResourceView* prevDepth,
    ID3D11ShaderResourceView* weaponMotion,
    ID3D11ShaderResourceView* sceneStencil,
    ID3D11ShaderResourceView* celestialRecords,
    ID3D11ShaderResourceView* emissiveColor,
    ID3D11ShaderResourceView* holoMask,
    const float (&values)[40], ID3D11Buffer* now, ID3D11Buffer* previous,
    UINT width, UINT height, bool preserveContextState, bool enableClassOutput, bool enableReactiveOutput,
    bool keepPrevCanonicalDepth,
    const MotionPassExternalOutputs* externalOutputs,
    const CameraProjection* cpuNow,
    const CameraProjection* cpuPrev) {
    active_output_tex_ = nullptr;
    active_output_uav_ = nullptr;
    active_output_srv_ = nullptr;
    active_depth_tex_ = nullptr;
    active_depth_srv_ = nullptr;
    if (!device_ || !depth || !width || !height) return false;
    Microsoft::WRL::ComPtr<ID3D11Resource> resource;
    depth->GetResource(&resource);
    if (!resource) return false;
    const bool depthCacheHit =
        (depth == validated_depth_srv_ &&
         resource.Get() == validated_depth_res_ &&
         width == validated_depth_w_ &&
         height == validated_depth_h_);
    if (!depthCacheHit) {
        D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
        depth->GetDesc(&srv_desc);
        if (srv_desc.Format != DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS ||
            srv_desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) return false;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        if (FAILED(resource.As(&texture))) return false;
        Microsoft::WRL::ComPtr<ID3D11Device> depth_device;
        texture->GetDevice(&depth_device);
        if (depth_device.Get() != device_.Get()) return false;
        D3D11_TEXTURE2D_DESC depth_desc{};
        texture->GetDesc(&depth_desc);
        if (depth_desc.Width != width || depth_desc.Height != height ||
            depth_desc.SampleDesc.Count != 1 || depth_desc.MipLevels != 1 ||
            depth_desc.ArraySize != 1 ||
            depth_desc.Format != DXGI_FORMAT_R32G8X24_TYPELESS) return false;
        validated_depth_srv_ = depth;
        validated_depth_res_ = resource.Get();
        validated_depth_w_ = width;
        validated_depth_h_ = height;
    }
    if (preserveContextState) {
        ID3D11DepthStencilView* bound_dsv = nullptr;
        context_->OMGetRenderTargets(0, nullptr, &bound_dsv);
        if (bound_dsv) { bound_dsv->Release(); return false; }
    }

    const bool diagEnabled = isMotionDiagEnabled();
    if (diagEnabled) {
        enableClassOutput = true;
    }

    if (!ensureOutputs(width, height, enableClassOutput, enableReactiveOutput, keepPrevCanonicalDepth)) return false;

    const bool isResetFrame = (static_cast<int>(values[31] + 0.1f) & 8) != 0;
    if (keepPrevCanonicalDepth && depth_output_texture_[1]) {
        if (depth_slot_valid_[depth_write_idx_]) {
            depth_write_idx_ ^= 1;
        }
        has_prev_canonical_depth_ = !isResetFrame && depth_slot_valid_[depth_write_idx_ ^ 1];
    } else {
        has_prev_canonical_depth_ = false;
    }

    float patched[40];
    for (int i = 0; i < 40; ++i) patched[i] = values[i];
    int flags = static_cast<int>(patched[31] + 0.1f);

    // Bind a cached X32_TYPELESS_G8X24_UINT stencil view on the R32G8X24_TYPELESS scene depth
    // for both ship cockpit (0x80) and on-foot weapon/viewmodel (0x10) stencil masking.
    ID3D11ShaderResourceView* activeStencilSrv = sceneStencil;
    if (!activeStencilSrv) {
        for (int i = 0; i < 2; ++i) {
            if (cached_stencil_srv_[i] && cached_stencil_res_[i] == resource.Get()) {
                activeStencilSrv = cached_stencil_srv_[i].Get();
                break;
            }
        }
        if (!activeStencilSrv) {
            D3D11_SHADER_RESOURCE_VIEW_DESC stDesc{};
            stDesc.Format = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
            stDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            stDesc.Texture2D.MipLevels = 1;
            Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> createdSrv;
            if (SUCCEEDED(device_->CreateShaderResourceView(resource.Get(), &stDesc, &createdSrv))) {
                const int slot = cached_stencil_next_ & 1;
                cached_stencil_srv_[slot] = createdSrv;
                cached_stencil_res_[slot] = resource.Get();
                cached_stencil_next_ = slot ^ 1;
                activeStencilSrv = createdSrv.Get();
            }
        }
    }

    if (enableClassOutput && class_output_uav_) flags |= 4;
    else flags &= ~4;
    if (enableReactiveOutput && !reactive_output_uav_) flags &= ~(512 | 8192);
    if (!enableReactiveOutput) flags &= ~(512 | 8192);
    if (!emissiveColor || !enableReactiveOutput || !reactive_output_uav_) flags &= ~2048;
    if (!weaponMotion || !activeStencilSrv) flags &= ~16;
    if (!celestialRecords) flags &= ~32;
    if (!holoMask) flags &= ~4096;
    if (activeStencilSrv) flags |= 128;
    else flags &= ~128;

    const bool useWeapon = ((flags & 16) != 0);
    const bool useCelestial = ((flags & 32) != 0);
    const bool clampCockpit = ((flags & 64) != 0);
    const bool wantFullShader = (!now) && (useWeapon || useCelestial);
    const bool hasFullShader = wantFullShader && ensureFullComputeShader();
    if (wantFullShader && !hasFullShader) {
        flags &= ~(16 | 32);
    }
    const bool effectiveWeapon = ((flags & 16) != 0);
    const bool useCockpitTiles =
        (!now) && effectiveWeapon && clampCockpit && activeStencilSrv &&
        ensureCockpitTileShader() &&
        ensureCockpitTileTexture(width, height);
    if (useCockpitTiles) {
        flags |= 256;
    } else {
        flags &= ~256;
    }

    patched[31] = static_cast<float>(flags);
    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context_->Map(constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) && mapped.pData) {
            std::memcpy(mapped.pData, patched, sizeof(patched));
            context_->Unmap(constants_.Get(), 0);
        }
    }

    if (now && !ensureGpuComputeShader()) {
        return false;
    }

    Microsoft::WRL::ComPtr<ID3DDeviceContextState> prior;
    const bool swappedState = preserveContextState && (state_ != nullptr);
    if (swappedState) {
        context_->SwapDeviceContextState(state_.Get(), &prior);
    }

    if (useCockpitTiles) {
        ID3D11Buffer* tileCb = constants_.Get();
        ID3D11ShaderResourceView* tileSrvs[4] = {depth, nullptr, weaponMotion, activeStencilSrv};
        ID3D11UnorderedAccessView* tileUav = cockpit_tile_uav_.Get();
        context_->CSSetShader(cockpit_tile_cs_.Get(), nullptr, 0);
        context_->CSSetConstantBuffers(0, 1, &tileCb);
        context_->CSSetShaderResources(0, 4, tileSrvs);
        context_->CSSetUnorderedAccessViews(0, 1, &tileUav, nullptr);
        context_->Dispatch(cockpit_tile_w_, cockpit_tile_h_, 1u);

        ID3D11UnorderedAccessView* nullTileUav = nullptr;
        ID3D11ShaderResourceView* nullTileSrvs[4] = {nullptr, nullptr, nullptr, nullptr};
        context_->CSSetUnorderedAccessViews(0, 1, &nullTileUav, nullptr);
        context_->CSSetShaderResources(0, 4, nullTileSrvs);
    }

    ID3D11ShaderResourceView* srvs[8] = {
        depth, prevDepth, weaponMotion, activeStencilSrv, celestialRecords,
        useCockpitTiles ? cockpit_tile_srv_.Get() : nullptr,
        ((flags & 2048) != 0) ? emissiveColor : nullptr,
        ((flags & 4096) != 0) ? holoMask : nullptr
    };
    const bool useExtMotion =
        (externalOutputs != nullptr &&
         externalOutputs->motionTex != nullptr &&
         externalOutputs->motionUav != nullptr &&
         externalOutputs->motionSrv != nullptr);
    const bool useExtDepth =
        (!keepPrevCanonicalDepth &&
         externalOutputs != nullptr &&
         externalOutputs->depthTex != nullptr &&
         externalOutputs->depthUav != nullptr &&
         externalOutputs->depthSrv != nullptr);
    const bool skipDepthOutput =
        ((flags & 32768) != 0) && !keepPrevCanonicalDepth && !useExtDepth;

    ID3D11UnorderedAccessView* uavs[4] = {
        useExtMotion ? externalOutputs->motionUav : output_uav_.Get(),
        skipDepthOutput ? nullptr : (useExtDepth ? externalOutputs->depthUav : depth_output_uav_[depth_write_idx_].Get()),
        (enableClassOutput && class_output_uav_) ? class_output_uav_.Get() : nullptr,
        (enableReactiveOutput && reactive_output_uav_) ? reactive_output_uav_.Get() : nullptr
    };
    ID3D11Buffer* buffers[3] = {constants_.Get(), now, previous};
    ID3D11SamplerState* smp = point_sampler_.Get();
    ID3D11ComputeShader* activeCs = now
        ? compute_gpu_.Get()
        : (hasFullShader ? compute_full_.Get() : compute_.Get());
    if (!activeCs) {
        if (swappedState) {
            context_->SwapDeviceContextState(prior.Get(), nullptr);
        }
        return false;
    }

    context_->CSSetShader(activeCs, nullptr, 0);
    context_->CSSetSamplers(0, 1, &smp);
    context_->CSSetConstantBuffers(0, now ? 3 : 1, buffers);
    context_->CSSetShaderResources(0, 8, srvs);
    context_->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
    context_->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);
    active_output_tex_ = useExtMotion ? externalOutputs->motionTex : output_texture_.Get();
    active_output_uav_ = useExtMotion ? externalOutputs->motionUav : output_uav_.Get();
    active_output_srv_ = useExtMotion ? externalOutputs->motionSrv : output_srv_.Get();
    active_depth_tex_ = skipDepthOutput ? nullptr : (useExtDepth ? externalOutputs->depthTex : depth_output_texture_[depth_write_idx_].Get());
    active_depth_srv_ = skipDepthOutput ? nullptr : (useExtDepth ? externalOutputs->depthSrv : depth_output_srv_[depth_write_idx_].Get());
    if (!useExtDepth && !skipDepthOutput) {
        depth_slot_valid_[depth_write_idx_] = true;
    } else if (useExtDepth) {
        depth_slot_valid_[0] = false;
        depth_slot_valid_[1] = false;
        has_prev_canonical_depth_ = false;
    }

    ID3D11UnorderedAccessView* empty_uavs[4] = {nullptr, nullptr, nullptr, nullptr};
    ID3D11ShaderResourceView* empty_srvs[8] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    ID3D11SamplerState* null_smp = nullptr;
    context_->CSSetUnorderedAccessViews(0, 4, empty_uavs, nullptr);
    context_->CSSetShaderResources(0, 8, empty_srvs);
    context_->CSSetSamplers(0, 1, &null_smp);
    context_->CSSetShader(nullptr, nullptr, 0);

    if (diagEnabled && !diag_disabled_) {
        const uint64_t frameIdx = diag_frame_counter_++;
        if ((frameIdx % 60u) == 0u) {
            if (active_output_srv_ == nullptr || class_output_srv_ == nullptr) {
                if (!diag_skip_logged_) {
                    diag_skip_logged_ = true;
                    wchar_t skipMsg[256]{};
                    std::swprintf(skipMsg, 256,
                        L"EDPE: MotionPass Gate A0 diag skipped (active_output_srv=%p class_output_srv=%p)",
                        static_cast<const void*>(active_output_srv_),
                        static_cast<const void*>(class_output_srv_.Get()));
                    EdpeLog(skipMsg);
                }
            } else if (ensureDiagResources()) {
                ID3D11Buffer* diagCb = constants_.Get();
                ID3D11ShaderResourceView* diagSrvs[4] = {
                    depth,
                    prevDepth,
                    active_output_srv_,
                    class_output_srv_.Get()
                };
                ID3D11UnorderedAccessView* diagUav = diag_uav_.Get();
                context_->CSSetShader(diag_cs_.Get(), nullptr, 0);
                context_->CSSetConstantBuffers(0, 1, &diagCb);
                context_->CSSetShaderResources(0, 4, diagSrvs);
                context_->CSSetUnorderedAccessViews(0, 1, &diagUav, nullptr);
                context_->Dispatch(1u, 1u, 1u);

                ID3D11UnorderedAccessView* nullUav = nullptr;
                ID3D11ShaderResourceView* nullSrvs[4] = {nullptr, nullptr, nullptr, nullptr};
                ID3D11Buffer* nullCb = nullptr;
                context_->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
                context_->CSSetShaderResources(0, 4, nullSrvs);
                context_->CSSetConstantBuffers(0, 1, &nullCb);
                context_->CSSetShader(nullptr, nullptr, 0);

                context_->CopyResource(diag_staging_.Get(), diag_buf_.Get());
                D3D11_MAPPED_SUBRESOURCE diagMapped{};
                const HRESULT hrMap = context_->Map(diag_staging_.Get(), 0, D3D11_MAP_READ, 0, &diagMapped);
                if (SUCCEEDED(hrMap) && diagMapped.pData) {
                    float diagData[16]{};
                    std::memcpy(diagData, diagMapped.pData, sizeof(diagData));
                    context_->Unmap(diag_staging_.Get(), 0);

                    const int wi = static_cast<int>(width);
                    const int hi = static_cast<int>(height);
                    const int maxX = (wi > 0) ? (wi - 1) : 0;
                    const int maxY = (hi > 0) ? (hi - 1) : 0;
                    const int cx = std::clamp(wi / 2, 0, maxX);
                    const int cy = std::clamp(hi / 2, 0, maxY);
                    const int qx = std::clamp(wi / 4, 0, maxX);
                    const int qy = std::clamp(hi / 4, 0, maxY);
                    const wchar_t* activeCsName = now ? L"gpu" : (hasFullShader ? L"full" : L"base");
                    const float nowDepthB = cpuNow ? cpuNow->depthB : patched[28];
                    const float prevDepthB = cpuPrev ? cpuPrev->depthB : patched[37];

                    auto formatCpuControl = [&](int px, int py, float sd, wchar_t* outBuf, size_t outCap) {
                        if (!(sd > 0.0f && std::isfinite(sd))) {
                            std::swprintf(outBuf, outCap, L"sky/invalid");
                            return;
                        }
                        if (now != nullptr) {
                            std::swprintf(outBuf, outCap, L"gpu-cam");
                            return;
                        }
                        const double rawPx = (static_cast<double>(px) + 0.5) - static_cast<double>(patched[32]);
                        const double rawPy = (static_cast<double>(py) + 0.5) - static_cast<double>(patched[33]);
                        const double ndcX = rawPx * static_cast<double>(patched[16]) - 1.0;
                        const double ndcY = rawPy * static_cast<double>(patched[17]) + 1.0;
                        const double z = static_cast<double>(patched[28]) / static_cast<double>(sd);
                        const double vx = ndcX * static_cast<double>(patched[18]) * z;
                        const double vy = ndcY * static_cast<double>(patched[19]) * z;
                        const double vz = z;
                        const double priorX = static_cast<double>(patched[0]) * vx +
                                              static_cast<double>(patched[1]) * vy +
                                              static_cast<double>(patched[2]) * vz +
                                              static_cast<double>(patched[3]);
                        const double priorY = static_cast<double>(patched[4]) * vx +
                                              static_cast<double>(patched[5]) * vy +
                                              static_cast<double>(patched[6]) * vz +
                                              static_cast<double>(patched[7]);
                        const double priorZ = static_cast<double>(patched[8]) * vx +
                                              static_cast<double>(patched[9]) * vy +
                                              static_cast<double>(patched[10]) * vz +
                                              static_cast<double>(patched[11]);
                        if (!(priorZ > 0.0) || !std::isfinite(priorZ)) {
                            std::swprintf(outBuf, outCap, L"priorZ<=0");
                            return;
                        }
                        const double priorPxX = (priorX / priorZ) * static_cast<double>(patched[20]) + static_cast<double>(patched[22]);
                        const double priorPxY = (priorY / priorZ) * static_cast<double>(patched[21]) + static_cast<double>(patched[23]);
                        const double effPrevDepthB = (patched[37] > 0.0f && std::isfinite(patched[37]))
                            ? static_cast<double>(patched[37]) : static_cast<double>(patched[28]);
                        const double expPriorD = effPrevDepthB / priorZ;
                        const double cpuMvX = priorPxX - rawPx;
                        const double cpuMvY = priorPxY - rawPy;
                        std::swprintf(outBuf, outCap,
                            L"priorPx=(%.4f,%.4f) expPrevD=%.7g mv=(%.4f,%.4f)",
                            priorPxX, priorPxY, expPriorD, cpuMvX, cpuMvY);
                    };

                    wchar_t line[512]{};
                    std::swprintf(line, 512,
                        L"EDPE: MotionDiag[f=%llu] %ux%u activeCs=%ls flags=0x%X depth=%p prevDepth=%p nowDepthB=%.6g prevDepthB=%.6g scales=(%.6g,%.6g,%.6g,%.6g) jitter=(%.4f,%.4f,%.4f,%.4f)",
                        static_cast<unsigned long long>(frameIdx), width, height, activeCsName,
                        static_cast<unsigned>(flags),
                        static_cast<const void*>(depth), static_cast<const void*>(prevDepth),
                        static_cast<double>(nowDepthB), static_cast<double>(prevDepthB),
                        static_cast<double>(patched[24]), static_cast<double>(patched[25]),
                        static_cast<double>(patched[26]), static_cast<double>(patched[27]),
                        static_cast<double>(patched[32]), static_cast<double>(patched[33]),
                        static_cast<double>(patched[34]), static_cast<double>(patched[35]));
                    EdpeLog(line);

                    std::swprintf(line, 512,
                        L"EDPE: MotionDiag[f=%llu] rel0=(%.6g,%.6g,%.6g,%.6g) rel1=(%.6g,%.6g,%.6g,%.6g) rel2=(%.6g,%.6g,%.6g,%.6g)",
                        static_cast<unsigned long long>(frameIdx),
                        static_cast<double>(patched[0]), static_cast<double>(patched[1]),
                        static_cast<double>(patched[2]), static_cast<double>(patched[3]),
                        static_cast<double>(patched[4]), static_cast<double>(patched[5]),
                        static_cast<double>(patched[6]), static_cast<double>(patched[7]),
                        static_cast<double>(patched[8]), static_cast<double>(patched[9]),
                        static_cast<double>(patched[10]), static_cast<double>(patched[11]));
                    EdpeLog(line);

                    if (cpuNow) {
                        const float* m = cpuNow->worldFromView;
                        std::swprintf(line, 512,
                            L"EDPE: MotionDiag[f=%llu] nowWfv=[%.6g,%.6g,%.6g,%.6g; %.6g,%.6g,%.6g,%.6g; %.6g,%.6g,%.6g,%.6g]",
                            static_cast<unsigned long long>(frameIdx),
                            static_cast<double>(m[0]), static_cast<double>(m[1]), static_cast<double>(m[2]), static_cast<double>(m[3]),
                            static_cast<double>(m[4]), static_cast<double>(m[5]), static_cast<double>(m[6]), static_cast<double>(m[7]),
                            static_cast<double>(m[8]), static_cast<double>(m[9]), static_cast<double>(m[10]), static_cast<double>(m[11]));
                        EdpeLog(line);
                    }
                    if (cpuPrev) {
                        const float* m = cpuPrev->worldFromView;
                        std::swprintf(line, 512,
                            L"EDPE: MotionDiag[f=%llu] prevWfv=[%.6g,%.6g,%.6g,%.6g; %.6g,%.6g,%.6g,%.6g; %.6g,%.6g,%.6g,%.6g]",
                            static_cast<unsigned long long>(frameIdx),
                            static_cast<double>(m[0]), static_cast<double>(m[1]), static_cast<double>(m[2]), static_cast<double>(m[3]),
                            static_cast<double>(m[4]), static_cast<double>(m[5]), static_cast<double>(m[6]), static_cast<double>(m[7]),
                            static_cast<double>(m[8]), static_cast<double>(m[9]), static_cast<double>(m[10]), static_cast<double>(m[11]));
                        EdpeLog(line);
                    }

                    wchar_t cpuC[160]{};
                    wchar_t cpuQ[160]{};
                    formatCpuControl(cx, cy, diagData[0], cpuC, 160);
                    formatCpuControl(qx, qy, diagData[8], cpuQ, 160);

                    std::swprintf(line, 512,
                        L"EDPE: MotionDiag[f=%llu] c=(%d,%d) gpu(sd=%.7g pd=%.7g mv=(%.4f,%.4f) cls=%u) cpu(%ls)",
                        static_cast<unsigned long long>(frameIdx), cx, cy,
                        static_cast<double>(diagData[0]), static_cast<double>(diagData[1]),
                        static_cast<double>(diagData[2]), static_cast<double>(diagData[3]),
                        static_cast<unsigned>(diagData[4] + 0.5f), cpuC);
                    EdpeLog(line);

                    std::swprintf(line, 512,
                        L"EDPE: MotionDiag[f=%llu] q=(%d,%d) gpu(sd=%.7g pd=%.7g mv=(%.4f,%.4f) cls=%u) cpu(%ls)",
                        static_cast<unsigned long long>(frameIdx), qx, qy,
                        static_cast<double>(diagData[8]), static_cast<double>(diagData[9]),
                        static_cast<double>(diagData[10]), static_cast<double>(diagData[11]),
                        static_cast<unsigned>(diagData[12] + 0.5f), cpuQ);
                    EdpeLog(line);
                } else {
                    wchar_t mapMsg[160]{};
                    std::swprintf(mapMsg, 160,
                        L"EDPE: MotionPass Gate A0 diag Map(READ) failed hr=0x%08X",
                        static_cast<unsigned>(hrMap));
                    EdpeLog(mapMsg);
                }
            }
        }
    }

    if (swappedState) {
        context_->SwapDeviceContextState(prior.Get(), nullptr);
    }

    return true;
}

void MotionPass::invalidateFgDilateValidationCache() {
    for (auto& entry : fg_dilate_valid_cache_) {
        entry.device.Reset();
        entry.depthSrv.Reset();
        entry.motionSrv.Reset();
        entry.outUav.Reset();
        entry.depthRes.Reset();
        entry.motionRes.Reset();
        entry.width = 0;
        entry.height = 0;
        entry.valid = false;
    }
    fg_dilate_valid_next_ = 0;
}

bool MotionPass::dilateMotionForFg(ID3D11ShaderResourceView* srcDepthSrv,
                                   ID3D11ShaderResourceView* srcMotionSrv,
                                   UINT width, UINT height,
                                   ID3D11UnorderedAccessView* externalOutUav,
                                   bool preserveContextState) {
    if (!device_ || !context_ || !srcDepthSrv || !srcMotionSrv || !width || !height) {
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11Resource> depthRes;
    Microsoft::WRL::ComPtr<ID3D11Resource> motionRes;
    bool cacheHit = false;
    for (const auto& entry : fg_dilate_valid_cache_) {
        if (entry.valid &&
            entry.device.Get() == device_.Get() &&
            entry.depthSrv.Get() == srcDepthSrv &&
            entry.motionSrv.Get() == srcMotionSrv &&
            entry.outUav.Get() == externalOutUav &&
            entry.width == width &&
            entry.height == height) {
            depthRes = entry.depthRes;
            motionRes = entry.motionRes;
            cacheHit = true;
            ++fg_dilate_valid_hits_;
            break;
        }
    }

    if (!cacheHit) {
        ++fg_dilate_valid_misses_;
        D3D11_SHADER_RESOURCE_VIEW_DESC depthSrvDesc{};
        srcDepthSrv->GetDesc(&depthSrvDesc);
        if (depthSrvDesc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D ||
            (depthSrvDesc.Format != DXGI_FORMAT_R32_FLOAT &&
             depthSrvDesc.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS &&
             depthSrvDesc.Format != DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS)) {
            return false;
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC motionSrvDesc{};
        srcMotionSrv->GetDesc(&motionSrvDesc);
        if (motionSrvDesc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D ||
            motionSrvDesc.Format != DXGI_FORMAT_R16G16_FLOAT) {
            return false;
        }

        auto validateTex2d = [&](ID3D11Resource* res) -> bool {
            if (!res) return false;
            Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
            if (FAILED(res->QueryInterface(IID_PPV_ARGS(&tex))) || !tex) return false;
            Microsoft::WRL::ComPtr<ID3D11Device> owner;
            tex->GetDevice(&owner);
            if (owner.Get() != device_.Get()) return false;
            D3D11_TEXTURE2D_DESC td{};
            tex->GetDesc(&td);
            return td.Width == width && td.Height == height &&
                   td.MipLevels == 1 && td.ArraySize == 1 && td.SampleDesc.Count == 1;
        };

        srcDepthSrv->GetResource(&depthRes);
        srcMotionSrv->GetResource(&motionRes);
        if (!validateTex2d(depthRes.Get()) || !validateTex2d(motionRes.Get())) {
            return false;
        }

        if (externalOutUav != nullptr) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
            externalOutUav->GetDesc(&uavDesc);
            if (uavDesc.ViewDimension != D3D11_UAV_DIMENSION_TEXTURE2D ||
                uavDesc.Format != DXGI_FORMAT_R16G16_FLOAT) {
                return false;
            }
            Microsoft::WRL::ComPtr<ID3D11Resource> outRes;
            externalOutUav->GetResource(&outRes);
            if (!validateTex2d(outRes.Get())) {
                return false;
            }
            if (outRes.Get() == depthRes.Get() || outRes.Get() == motionRes.Get()) {
                return false;
            }
        }

        FgDilateValidationEntry& slot = fg_dilate_valid_cache_[fg_dilate_valid_next_];
        slot.device = device_;
        slot.depthSrv = srcDepthSrv;
        slot.motionSrv = srcMotionSrv;
        slot.outUav = externalOutUav;
        slot.depthRes = depthRes;
        slot.motionRes = motionRes;
        slot.width = width;
        slot.height = height;
        slot.valid = true;
        fg_dilate_valid_next_ = (fg_dilate_valid_next_ + 1) % kFgDilateValidationCacheSize;
    }

    if (!ensureFgDilateShader()) {
        return false;
    }

    ID3D11UnorderedAccessView* targetUav = externalOutUav;
    if (externalOutUav != nullptr) {
        fg_dilated_tex_.Reset();
        fg_dilated_uav_.Reset();
        fg_dilated_srv_.Reset();
        fg_dilated_w_ = 0;
        fg_dilated_h_ = 0;
    } else {
        if (!ensureFgDilatedOutput(width, height)) {
            return false;
        }
        if (static_cast<ID3D11Resource*>(fg_dilated_tex_.Get()) == depthRes.Get() ||
            static_cast<ID3D11Resource*>(fg_dilated_tex_.Get()) == motionRes.Get()) {
            return false;
        }
        targetUav = fg_dilated_uav_.Get();
    }

    float values[40]{};
    values[29] = static_cast<float>(width);
    values[30] = static_cast<float>(height);
    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) {
            return false;
        }
        std::memcpy(mapped.pData, values, sizeof(values));
        context_->Unmap(constants_.Get(), 0);
    }

    Microsoft::WRL::ComPtr<ID3DDeviceContextState> prior;
    const bool swappedState = preserveContextState && (state_ != nullptr);
    if (swappedState) {
        context_->SwapDeviceContextState(state_.Get(), &prior);
    }

    ID3D11Buffer* cb = constants_.Get();
    ID3D11ShaderResourceView* srvs[2] = {srcDepthSrv, srcMotionSrv};
    context_->CSSetShader(fg_dilate_cs_.Get(), nullptr, 0);
    context_->CSSetConstantBuffers(0, 1, &cb);
    context_->CSSetShaderResources(0, 2, srvs);
    context_->CSSetUnorderedAccessViews(0, 1, &targetUav, nullptr);
    context_->Dispatch((width + 7u) / 8u, (height + 7u) / 8u, 1u);

    ID3D11Buffer* nullCb = nullptr;
    ID3D11ShaderResourceView* nullSrvs[2] = {nullptr, nullptr};
    ID3D11UnorderedAccessView* nullUav = nullptr;
    context_->CSSetShader(nullptr, nullptr, 0);
    context_->CSSetConstantBuffers(0, 1, &nullCb);
    context_->CSSetShaderResources(0, 2, nullSrvs);
    context_->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);

    if (swappedState) {
        context_->SwapDeviceContextState(prior.Get(), nullptr);
    }
    return true;
}

void MotionPass::clear(ID3D11DeviceContext* context) {
    active_output_tex_ = nullptr;
    active_output_uav_ = nullptr;
    active_output_srv_ = nullptr;
    active_depth_tex_ = nullptr;
    active_depth_srv_ = nullptr;
    depth_slot_valid_[0] = depth_slot_valid_[1] = false;
    has_prev_canonical_depth_ = false;
    invalidateFgDilateValidationCache();
    if (!context) return;
    const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    if (fg_dilated_uav_) {
        context->ClearUnorderedAccessViewFloat(fg_dilated_uav_.Get(), zero);
    }
    if (!output_uav_) return;
    context->ClearUnorderedAccessViewFloat(output_uav_.Get(), zero);
    if (class_output_uav_) {
        const UINT resetCls[4] = {
            static_cast<UINT>(MotionPixelClass::Reset), 0u, 0u, 0u
        };
        context->ClearUnorderedAccessViewUint(class_output_uav_.Get(), resetCls);
    }
    if (reactive_output_uav_) {
        context->ClearUnorderedAccessViewFloat(reactive_output_uav_.Get(), zero);
    }
}

bool MotionPass::runDiagSmokeTest(ID3D11ShaderResourceView* depth,
                                  ID3D11ShaderResourceView* prevDepth,
                                  float outDiag[16]) {
    if (!device_ || !context_ || !depth || !outDiag ||
        !active_output_srv_ || !class_output_srv_ || !ensureDiagResources()) {
        return false;
    }
    Microsoft::WRL::ComPtr<ID3DDeviceContextState> prior;
    const bool swappedState = (state_ != nullptr);
    if (swappedState) {
        context_->SwapDeviceContextState(state_.Get(), &prior);
    }

    ID3D11Buffer* diagCb = constants_.Get();
    ID3D11ShaderResourceView* diagSrvs[4] = {
        depth,
        prevDepth,
        active_output_srv_,
        class_output_srv_.Get()
    };
    ID3D11UnorderedAccessView* diagUav = diag_uav_.Get();
    context_->CSSetShader(diag_cs_.Get(), nullptr, 0);
    context_->CSSetConstantBuffers(0, 1, &diagCb);
    context_->CSSetShaderResources(0, 4, diagSrvs);
    context_->CSSetUnorderedAccessViews(0, 1, &diagUav, nullptr);
    context_->Dispatch(1u, 1u, 1u);

    ID3D11UnorderedAccessView* nullUav = nullptr;
    ID3D11ShaderResourceView* nullSrvs[4] = {nullptr, nullptr, nullptr, nullptr};
    ID3D11Buffer* nullCb = nullptr;
    context_->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
    context_->CSSetShaderResources(0, 4, nullSrvs);
    context_->CSSetConstantBuffers(0, 1, &nullCb);
    context_->CSSetShader(nullptr, nullptr, 0);

    context_->CopyResource(diag_staging_.Get(), diag_buf_.Get());
    D3D11_MAPPED_SUBRESOURCE diagMapped{};
    bool ok = false;
    if (SUCCEEDED(context_->Map(diag_staging_.Get(), 0, D3D11_MAP_READ, 0, &diagMapped)) && diagMapped.pData) {
        std::memcpy(outDiag, diagMapped.pData, 16u * sizeof(float));
        context_->Unmap(diag_staging_.Get(), 0);
        ok = true;
    }
    if (swappedState) {
        context_->SwapDeviceContextState(prior.Get(), nullptr);
    }
    return ok;
}

} // namespace edpe
