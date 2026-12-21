#include "motion_pass.h"
#include "motion_shader.h"
#include "celestial_motion.h"
#include "weapon_motion.h"
#include "shader_probe.h"

#include <DirectXPackedVector.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

int testShipSeedAndInstancePropagation(ID3D11Device* device, ID3D11DeviceContext* context) {
    // 1. CPU DXBC header hash matching for ship seed shaders (VS 28587 & VS 27257).
    auto makeFakeDxbc = [](std::uint32_t h0, std::uint32_t h1, std::uint32_t h2, std::uint32_t h3) {
        std::array<std::uint8_t, 20> buf{};
        std::memcpy(buf.data(), "DXBC", 4);
        const std::uint32_t words[4] = {h0, h1, h2, h3};
        std::memcpy(buf.data() + 4, words, sizeof(words));
        return buf;
    };
    const auto dxbc28587 = makeFakeDxbc(0xcf00d00bu, 0x2929e894u, 0x5a14bf8au, 0x4c37bb03u);
    const auto dxbc27257 = makeFakeDxbc(0xcff3798du, 0x931c1d6du, 0x838339a9u, 0x08edcfa5u);
    const auto dxbcOther = makeFakeDxbc(0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u);
    if (!edpe::isShipSeedDxbc(dxbc28587.data(), dxbc28587.size()) ||
        !edpe::isShipSeedDxbc(dxbc27257.data(), dxbc27257.size()) ||
        edpe::isShipSeedDxbc(dxbcOther.data(), dxbcOther.size()) ||
        edpe::isShipSeedDxbc(dxbc28587.data(), 16u)) {
        return 210;
    }

    edpe::WeaponMotionTracker tracker;
    if (!tracker.initialize(device)) return 211;

    static constexpr char kShipVsSrc[] =
        "float4 main(float4 pos : POSITION) : SV_Position { return pos; }\n";
    static constexpr char kShipPsSrc[] =
        "float4 main() : SV_Target { return float4(1, 0, 0, 1); }\n";
    ComPtr<ID3DBlob> vsBlob, psBlob;
    ComPtr<ID3D11VertexShader> vsSeed, vsExcl;
    ComPtr<ID3D11PixelShader> ps;
    if (FAILED(D3DCompile(kShipVsSrc, sizeof(kShipVsSrc) - 1, nullptr, nullptr, nullptr,
            "main", "vs_5_0", 0, 0, &vsBlob, nullptr)) ||
        FAILED(D3DCompile(kShipPsSrc, sizeof(kShipPsSrc) - 1, nullptr, nullptr, nullptr,
            "main", "ps_5_0", 0, 0, &psBlob, nullptr)) ||
        FAILED(device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vsSeed)) ||
        FAILED(device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vsExcl)) ||
        FAILED(device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps))) {
        return 212;
    }
    const std::uint64_t seedHash = 0x51A05EED00000001ull;
    const std::uint64_t exclHash = 0x51A0E3C100000002ull;
    if (FAILED(vsSeed->SetPrivateData(kEdpeShaderHashGuid, sizeof(seedHash), &seedHash)) ||
        FAILED(vsSeed->SetPrivateData(kEdpeVertexBytecodeGuid,
            static_cast<UINT>(vsBlob->GetBufferSize()), vsBlob->GetBufferPointer())) ||
        FAILED(vsExcl->SetPrivateData(kEdpeShaderHashGuid, sizeof(exclHash), &exclHash)) ||
        FAILED(vsExcl->SetPrivateData(kEdpeVertexBytecodeGuid,
            static_cast<UINT>(vsBlob->GetBufferSize()), vsBlob->GetBufferPointer()))) {
        return 213;
    }
    tracker.setVsMotionClassForTest(seedHash, edpe::VsMotionClass::ShipSeed);
    tracker.setVsMotionClassForTest(exclHash, edpe::VsMotionClass::ExcludedWorldT33T38);

    D3D11_TEXTURE2D_DESC rtDesc{};
    rtDesc.Width = rtDesc.Height = 4;
    rtDesc.MipLevels = rtDesc.ArraySize = 1;
    rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtDesc.SampleDesc.Count = 1;
    rtDesc.Usage = D3D11_USAGE_DEFAULT;
    rtDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
    D3D11_TEXTURE2D_DESC dsTexDesc = rtDesc;
    dsTexDesc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
    dsTexDesc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> rtTex, dsTex;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11ShaderResourceView> depthSrv;
    D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
    dsvDesc.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    if (FAILED(device->CreateTexture2D(&rtDesc, nullptr, &rtTex)) ||
        FAILED(device->CreateTexture2D(&dsTexDesc, nullptr, &dsTex)) ||
        FAILED(device->CreateRenderTargetView(rtTex.Get(), nullptr, &rtv)) ||
        FAILED(device->CreateDepthStencilView(dsTex.Get(), &dsvDesc, &dsv)) ||
        FAILED(device->CreateShaderResourceView(dsTex.Get(), &srvDesc, &depthSrv))) {
        return 214;
    }

    D3D11_DEPTH_STENCIL_DESC dsOnFootDesc{};
    dsOnFootDesc.DepthEnable = TRUE;
    dsOnFootDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dsOnFootDesc.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
    dsOnFootDesc.StencilEnable = TRUE;
    dsOnFootDesc.StencilReadMask = 0xFF;
    dsOnFootDesc.StencilWriteMask = 0xFF;
    dsOnFootDesc.FrontFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;
    dsOnFootDesc.FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
    dsOnFootDesc.FrontFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE;
    dsOnFootDesc.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
    dsOnFootDesc.BackFace = dsOnFootDesc.FrontFace;
    D3D11_BLEND_DESC bsDesc{};
    bsDesc.RenderTarget[0].BlendEnable = FALSE;
    bsDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    D3D11_RASTERIZER_DESC rsDesc{};
    rsDesc.FillMode = D3D11_FILL_SOLID;
    rsDesc.CullMode = D3D11_CULL_NONE;
    rsDesc.DepthClipEnable = TRUE;
    ComPtr<ID3D11DepthStencilState> dsState;
    ComPtr<ID3D11BlendState> bsState;
    ComPtr<ID3D11RasterizerState> rsState;
    if (FAILED(device->CreateDepthStencilState(&dsOnFootDesc, &dsState)) ||
        FAILED(device->CreateBlendState(&bsDesc, &bsState)) ||
        FAILED(device->CreateRasterizerState(&rsDesc, &rsState))) {
        return 215;
    }

    const D3D11_INPUT_ELEMENT_DESC ilDesc{
        "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0
    };
    ComPtr<ID3D11InputLayout> il;
    if (FAILED(device->CreateInputLayout(&ilDesc, 1, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &il))) {
        return 216;
    }
    const float triVerts[3 * 4] = {
        -1.0f,  1.0f, 0.01f, 1.0f,
         1.0f,  1.0f, 0.01f, 1.0f,
        -1.0f, -1.0f, 0.01f, 1.0f,
    };
    const std::uint16_t triIdx[3] = {0, 1, 2};
    D3D11_BUFFER_DESC vbDesc{sizeof(triVerts), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
    D3D11_SUBRESOURCE_DATA vbInit{triVerts, 0, 0};
    D3D11_BUFFER_DESC ibDesc{sizeof(triIdx), D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER, 0, 0, 0};
    D3D11_SUBRESOURCE_DATA ibInit{triIdx, 0, 0};
    ComPtr<ID3D11Buffer> vb, ib;
    if (FAILED(device->CreateBuffer(&vbDesc, &vbInit, &vb)) ||
        FAILED(device->CreateBuffer(&ibDesc, &ibInit, &ib))) {
        return 217;
    }

    auto invokeInst = +[](ID3D11DeviceContext* ctx, UINT ic, UINT instCnt, UINT si, INT bv, UINT sInst) {
        ctx->DrawIndexedInstanced(ic, instCnt, si, bv, sInst);
    };
    auto setupDraw = [&](ID3D11VertexShader* vs, UINT stencilRef) {
        ID3D11RenderTargetView* rtvs[1] = {rtv.Get()};
        ID3D11Buffer* vbs[1] = {vb.Get()};
        const UINT stride = 16u;
        const UINT offset = 0u;
        const FLOAT blendZero[4] = {0, 0, 0, 0};
        const D3D11_VIEWPORT vp{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
        context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
        context->OMSetRenderTargets(1, rtvs, dsv.Get());
        context->OMSetDepthStencilState(dsState.Get(), stencilRef);
        context->OMSetBlendState(bsState.Get(), blendZero, 0xFFFFFFFFu);
        context->RSSetState(rsState.Get());
        context->RSSetViewports(1, &vp);
        context->IASetInputLayout(il.Get());
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->IASetVertexBuffers(0, 1, vbs, &stride, &offset);
        context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        context->VSSetShader(vs, nullptr, 0);
        context->PSSetShader(ps.Get(), nullptr, 0);
    };

    // Frame 1 (on foot, stencil 0x05): ShipSeed records startInstance 14534, ExcludedWorldT33T38
    // sharing startInstance 14534 is captured, unrelated building startInstance 11879 is skipped.
    tracker.beginFrame(context, 4, 4, 0.025f, 0.0675f);
    setupDraw(vsSeed.Get(), 0x05u);
    if (!tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 1u, 0u, 0, 14534u, invokeInst, true, dsv.Get())) {
        return 218;
    }
    setupDraw(vsExcl.Get(), 0x05u);
    if (!tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 1u, 0u, 0, 14534u, invokeInst, true, dsv.Get())) {
        return 219;
    }
    if (tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 1u, 0u, 0, 11879u, invokeInst, true, dsv.Get())) {
        return 220;
    }
    if (tracker.capturedDrawCount() != 2u) return 221;

    // Frame 2 (on foot): ExcludedWorldT33T38 part drawn BEFORE ShipSeed still captures via
    // previous-frame trackedShipInstances_, matching both draws into npcPairs.
    tracker.beginFrame(context, 4, 4, 0.025f, 0.0675f);
    setupDraw(vsExcl.Get(), 0x05u);
    if (!tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 1u, 0u, 0, 14534u, invokeInst, true, dsv.Get())) {
        return 222;
    }
    setupDraw(vsSeed.Get(), 0x05u);
    if (!tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 1u, 0u, 0, 14534u, invokeInst, true, dsv.Get())) {
        return 223;
    }
    context->OMSetRenderTargets(0, nullptr, nullptr);
    if (!tracker.resolve(context, 0.0f, 0.0f, 0.0f, 0.0f, false, depthSrv.Get()) ||
        tracker.matchedNpcDrawCount() != 2u || tracker.matchedDrawCount() != 2u) {
        return 224;
    }

    // Frames 3-4 (in-cockpit / 0x80 stencil): ShipSeed with 0x80 routes to viewmodel/cockpit path (not NPC).
    for (int f = 0; f < 2; ++f) {
        tracker.beginFrame(context, 4, 4, 0.025f, 0.0675f);
        setupDraw(vsSeed.Get(), 0x80u);
        if (!tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 1u, 0u, 0, 99u, invokeInst, false, dsv.Get())) {
            return 225;
        }
    }
    context->OMSetRenderTargets(0, nullptr, nullptr);
    if (!tracker.resolve(context, 0.0f, 0.0f, 0.0f, 0.0f, false, depthSrv.Get()) ||
        tracker.matchedDrawCount() != 1u || tracker.matchedNpcDrawCount() != 0u) {
        return 226;
    }

    // Frames 5-6 (on foot): Ship child attachments across separate startInstance blocks and
    // instancing (cockpit 1 inst, 4x RCS thrusters 4 inst) are matched via bounced vb0 + t33
    // dynamic bounding radii inside ShipSeed bounding spheres, while landing pad directly
    // underneath (dynRadius == 0), static radar, and distant small props are rejected.
    {
        std::vector<std::uint8_t> vb0Data(16000u * 8u, 0u);
        std::vector<std::uint8_t> t33Data(5000u * 336u, 0u);
        auto writeVb0 = [&](std::uint32_t slot, std::uint32_t t33Idx) {
            std::memcpy(vb0Data.data() + static_cast<std::size_t>(slot) * 8u, &t33Idx, sizeof(t33Idx));
        };
        auto writeT33 = [&](std::uint32_t t33Idx, float x, float y, float z, float dynRad) {
            std::uint8_t* rec = t33Data.data() + static_cast<std::size_t>(t33Idx) * 336u;
            const float pos[3] = {x, y, z};
            std::memcpy(rec + 16u, pos, sizeof(pos));
            std::memcpy(rec + 288u, &dynRad, sizeof(dynRad));
        };
        // Hull ShipSeed (startInstance=14534 -> t33[4560])
        writeVb0(14534u, 4560u);
        writeT33(4560u, -320.69f, 285.43f, 392.48f, 26.97f);
        // Cockpit interior (startInstance=10351 -> t33[931], 1 inst)
        writeVb0(10351u, 931u);
        writeT33(931u, -319.01f, 286.01f, 391.27f, 4.37f);
        // 4x RCS thrusters (startInstance=10294..10297 -> t33[834..837], 4 inst)
        for (std::uint32_t k = 0; k < 4u; ++k) {
            writeVb0(10294u + k, 834u + k);
            writeT33(834u + k, -310.77f + static_cast<float>(k) * 0.5f, 305.67f, 397.92f, 0.41f);
        }
        // Static landing pad ONLY 4.6 m below ship center (dynRadius == 0 -> REJECT)
        writeVb0(11163u, 1806u);
        writeT33(1806u, -320.55f, 287.77f, 388.43f, 0.0f);
        // Static distant radar (dynRadius == 0 -> REJECT)
        writeVb0(11879u, 2667u);
        writeT33(2667u, -178.72f, 365.05f, 355.81f, 0.0f);
        // Distant dynamic small prop ~98 m away (outside ship sphere -> REJECT)
        writeVb0(10500u, 506u);
        writeT33(506u, -236.59f, 320.42f, 347.52f, 0.08f);

        // Verify onVb0MapDiscard -> flushVb0BeforeUnmap -> extractVb0AfterUnmap round-trip
        std::vector<std::uint8_t> vb0RealDest(vb0Data.size(), 0xAAu);
        D3D11_BUFFER_DESC dynVbDesc{};
        dynVbDesc.ByteWidth = static_cast<UINT>(vb0Data.size());
        dynVbDesc.Usage = D3D11_USAGE_DYNAMIC;
        dynVbDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        dynVbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ComPtr<ID3D11Buffer> vb0DummyRes;
        if (FAILED(device->CreateBuffer(&dynVbDesc, nullptr, &vb0DummyRes))) return 243;
        void* bouncedPtr = tracker.onVb0MapDiscard(
            vb0DummyRes.Get(), context, vb0RealDest.data(), static_cast<UINT>(vb0Data.size()));
        if (!bouncedPtr || bouncedPtr == vb0RealDest.data()) return 244;
        std::memcpy(bouncedPtr, vb0Data.data(), vb0Data.size());
        if (!tracker.flushVb0BeforeUnmap(vb0DummyRes.Get(), context)) return 245;
        if (std::memcmp(vb0RealDest.data(), vb0Data.data(), vb0Data.size()) != 0) return 246;
        tracker.extractVb0AfterUnmap();
        tracker.updateT33Snapshot(t33Data.data(), t33Data.size());

        // Frame 5: ShipSeed first, then cockpit, 4x thrusters, landing pad, radar, distant prop.
        tracker.setCurrentFrame(5u);
        tracker.beginFrame(context, 4, 4, 0.025f, 0.0675f);
        setupDraw(vsSeed.Get(), 0x05u);
        if (!tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 1u, 0u, 0, 14534u, invokeInst, true, dsv.Get())) {
            return 247;
        }
        setupDraw(vsExcl.Get(), 0x05u);
        if (!tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 1u, 0u, 0, 10351u, invokeInst, true, dsv.Get())) {
            return 248;
        }
        if (!tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 4u, 0u, 0, 10294u, invokeInst, true, dsv.Get())) {
            return 249;
        }
        if (tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 1u, 0u, 0, 11163u, invokeInst, true, dsv.Get()) ||
            tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 1u, 0u, 0, 11879u, invokeInst, true, dsv.Get()) ||
            tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 1u, 0u, 0, 10500u, invokeInst, true, dsv.Get())) {
            return 250;
        }
        if (tracker.capturedDrawCount() != 3u) return 251;

        // Frame 6: Cockpit & 4x thrusters drawn BEFORE ShipSeed still match via prev-frame sphere.
        tracker.setCurrentFrame(6u);
        tracker.beginFrame(context, 4, 4, 0.025f, 0.0675f);
        setupDraw(vsExcl.Get(), 0x05u);
        if (!tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 1u, 0u, 0, 10351u, invokeInst, true, dsv.Get()) ||
            !tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 4u, 0u, 0, 10294u, invokeInst, true, dsv.Get())) {
            return 252;
        }
        if (tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 1u, 0u, 0, 11163u, invokeInst, true, dsv.Get())) {
            return 253;
        }
        setupDraw(vsSeed.Get(), 0x05u);
        if (!tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 1u, 0u, 0, 14534u, invokeInst, true, dsv.Get())) {
            return 254;
        }
        context->OMSetRenderTargets(0, nullptr, nullptr);
        if (!tracker.resolve(context, 0.0f, 0.0f, 0.0f, 0.0f, false, depthSrv.Get()) ||
            tracker.matchedNpcDrawCount() != 3u || tracker.matchedDrawCount() != 3u) {
            return 255;
        }
        if (!tracker.isShipPoolBounceWanted(6u) || tracker.isShipPoolBounceWanted(200u)) {
            return 256;
        }
    }

    // Frame 7: In-space (onFoot=false) instanced (instanceCount=2) ExcludedWorldT33T38 ship attachment capture.
    {
        tracker.setCurrentFrame(7u);
        tracker.beginFrame(context, 4, 4, 0.025f, 0.0675f);
        setupDraw(vsExcl.Get(), 0x05u);
        if (!tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 2u, 0u, 0, 10294u, invokeInst, false, dsv.Get())) {
            return 257;
        }
        if (tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 2u, 0u, 0, 11163u, invokeInst, false, dsv.Get())) {
            return 258;
        }
        setupDraw(vsSeed.Get(), 0x05u);
        if (!tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 1u, 0u, 0, 14534u, invokeInst, false, dsv.Get())) {
            return 259;
        }
        context->OMSetRenderTargets(0, nullptr, nullptr);
        if (!tracker.resolve(context, 0.0f, 0.0f, 0.0f, 0.0f, false, depthSrv.Get()) ||
            tracker.capturedDrawCount() != 2u ||
            tracker.matchedDrawCount() != 1u ||
            tracker.matchedNpcDrawCount() != 1u) {
            return 260;
        }
    }

    // Frame 8: Second in-space (onFoot=false) frame with matching instanceCount=2 matches both draws.
    {
        tracker.setCurrentFrame(8u);
        tracker.beginFrame(context, 4, 4, 0.025f, 0.0675f);
        setupDraw(vsExcl.Get(), 0x05u);
        if (!tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 2u, 0u, 0, 10294u, invokeInst, false, dsv.Get())) {
            return 261;
        }
        setupDraw(vsSeed.Get(), 0x05u);
        if (!tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 3u, 1u, 0u, 0, 14534u, invokeInst, false, dsv.Get())) {
            return 262;
        }
        context->OMSetRenderTargets(0, nullptr, nullptr);
        if (!tracker.resolve(context, 0.0f, 0.0f, 0.0f, 0.0f, false, depthSrv.Get()) ||
            tracker.capturedDrawCount() != 2u ||
            tracker.matchedDrawCount() != 2u ||
            tracker.matchedNpcDrawCount() != 2u) {
            return 263;
        }
    }
    return 0;
}

int testTriangleStripWithCut(ID3D11Device* device, ID3D11DeviceContext* context) {
    constexpr UINT W = 8;
    constexpr UINT H = 8;

    const char* vsSrc = R"(
cbuffer ShiftCB : register(b0) {
    float4 shift;
};
float4 main(float4 pos : POSITION) : SV_Position {
    return float4(pos.xy + shift.xy, shift.z, 1.0f);
}
)";
    const char* psSrc = R"(
float4 main() : SV_Target {
    return float4(1.0f, 1.0f, 1.0f, 1.0f);
}
)";
    ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
    if (FAILED(D3DCompile(vsSrc, std::strlen(vsSrc), nullptr, nullptr, nullptr,
                          "main", "vs_5_0", 0, 0, &vsBlob, &errBlob)) ||
        FAILED(D3DCompile(psSrc, std::strlen(psSrc), nullptr, nullptr, nullptr,
                          "main", "ps_5_0", 0, 0, &psBlob, &errBlob))) {
        return 270;
    }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    if (FAILED(device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs)) ||
        FAILED(device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps))) {
        return 271;
    }
    const std::uint64_t vsHash = 0x51A1C0FFEE000001ull;
    vs->SetPrivateData(kEdpeShaderHashGuid, sizeof(vsHash), &vsHash);
    vs->SetPrivateData(kEdpeVertexBytecodeGuid,
                       static_cast<UINT>(vsBlob->GetBufferSize()), vsBlob->GetBufferPointer());
    D3D11_INPUT_ELEMENT_DESC ilDesc{"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0};
    ComPtr<ID3D11InputLayout> il;
    if (FAILED(device->CreateInputLayout(&ilDesc, 1, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), &il))) {
        return 272;
    }

    // Two disjoint 3x3-pixel strips separated by 0xFFFF primitive restart cut on 8x8 target.
    struct Vertex { float x, y, z, w; };
    const Vertex verts[8] = {
        {-1.00f,  1.00f, 0.0f, 1.0f},
        {-0.25f,  1.00f, 0.0f, 1.0f},
        {-1.00f,  0.25f, 0.0f, 1.0f},
        {-0.25f,  0.25f, 0.0f, 1.0f},
        { 0.00f,  0.00f, 0.0f, 1.0f},
        { 0.75f,  0.00f, 0.0f, 1.0f},
        { 0.00f, -0.75f, 0.0f, 1.0f},
        { 0.75f, -0.75f, 0.0f, 1.0f},
    };
    const std::uint16_t indices[9] = {0u, 1u, 2u, 3u, 0xFFFFu, 4u, 5u, 6u, 7u};

    D3D11_BUFFER_DESC vbDesc{};
    vbDesc.ByteWidth = sizeof(verts);
    vbDesc.Usage = D3D11_USAGE_IMMUTABLE;
    vbDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA vbInit{verts, 0, 0};

    D3D11_BUFFER_DESC ibDesc{};
    ibDesc.ByteWidth = sizeof(indices);
    ibDesc.Usage = D3D11_USAGE_IMMUTABLE;
    ibDesc.BindFlags = D3D11_BIND_INDEX_BUFFER;
    D3D11_SUBRESOURCE_DATA ibInit{indices, 0, 0};

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = 16;
    cbDesc.Usage = D3D11_USAGE_DEFAULT;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;

    ComPtr<ID3D11Buffer> vb, ib, cb;
    if (FAILED(device->CreateBuffer(&vbDesc, &vbInit, &vb)) ||
        FAILED(device->CreateBuffer(&ibDesc, &ibInit, &ib)) ||
        FAILED(device->CreateBuffer(&cbDesc, nullptr, &cb))) {
        return 273;
    }

    D3D11_TEXTURE2D_DESC dsDesc{};
    dsDesc.Width = W;
    dsDesc.Height = H;
    dsDesc.MipLevels = dsDesc.ArraySize = 1;
    dsDesc.Format = DXGI_FORMAT_R24G8_TYPELESS;
    dsDesc.SampleDesc.Count = 1;
    dsDesc.Usage = D3D11_USAGE_DEFAULT;
    dsDesc.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> dsTex;
    if (FAILED(device->CreateTexture2D(&dsDesc, nullptr, &dsTex))) return 274;

    D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
    dsvDesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11DepthStencilView> dsv;
    if (FAILED(device->CreateDepthStencilView(dsTex.Get(), &dsvDesc, &dsv))) return 275;

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> depthSrv;
    if (FAILED(device->CreateShaderResourceView(dsTex.Get(), &srvDesc, &depthSrv))) return 276;

    D3D11_TEXTURE2D_DESC rtDesc{};
    rtDesc.Width = W;
    rtDesc.Height = H;
    rtDesc.MipLevels = rtDesc.ArraySize = 1;
    rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtDesc.SampleDesc.Count = 1;
    rtDesc.Usage = D3D11_USAGE_DEFAULT;
    rtDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> rtTex;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(device->CreateTexture2D(&rtDesc, nullptr, &rtTex)) ||
        FAILED(device->CreateRenderTargetView(rtTex.Get(), nullptr, &rtv))) {
        return 277;
    }

    D3D11_DEPTH_STENCIL_DESC dsStateDesc{};
    dsStateDesc.DepthEnable = TRUE;
    dsStateDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    dsStateDesc.DepthFunc = D3D11_COMPARISON_ALWAYS;
    dsStateDesc.StencilEnable = TRUE;
    dsStateDesc.StencilReadMask = 0xFFu;
    dsStateDesc.StencilWriteMask = 0xFFu;
    dsStateDesc.FrontFace.StencilFailOp = D3D11_STENCIL_OP_REPLACE;
    dsStateDesc.FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_REPLACE;
    dsStateDesc.FrontFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE;
    dsStateDesc.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
    dsStateDesc.BackFace = dsStateDesc.FrontFace;
    ComPtr<ID3D11DepthStencilState> dsState;
    if (FAILED(device->CreateDepthStencilState(&dsStateDesc, &dsState))) return 278;

    D3D11_RASTERIZER_DESC rsDesc{};
    rsDesc.FillMode = D3D11_FILL_SOLID;
    rsDesc.CullMode = D3D11_CULL_NONE;
    ComPtr<ID3D11RasterizerState> rsState;
    if (FAILED(device->CreateRasterizerState(&rsDesc, &rsState))) return 279;

    D3D11_BLEND_DESC bsDesc{};
    bsDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ComPtr<ID3D11BlendState> bsState;
    if (FAILED(device->CreateBlendState(&bsDesc, &bsState))) return 280;

    edpe::WeaponMotionTracker tracker;
    if (!tracker.initialize(device)) return 281;

    const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(W), static_cast<float>(H), 0.0f, 1.0f};
    const float blendZero[4] = {0, 0, 0, 0};
    auto setupStripDraw = [&]() {
        ID3D11RenderTargetView* rtvs[1] = {rtv.Get()};
        ID3D11Buffer* vbs[1] = {vb.Get()};
        UINT stride = sizeof(Vertex);
        UINT offset = 0;
        ID3D11Buffer* cbs[1] = {cb.Get()};
        context->OMSetRenderTargets(1, rtvs, dsv.Get());
        context->OMSetDepthStencilState(dsState.Get(), 0x15u);
        context->OMSetBlendState(bsState.Get(), blendZero, 0xFFFFFFFFu);
        context->RSSetState(rsState.Get());
        context->RSSetViewports(1, &vp);
        context->IASetInputLayout(il.Get());
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        context->IASetVertexBuffers(0, 1, vbs, &stride, &offset);
        context->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        context->VSSetShader(vs.Get(), nullptr, 0);
        context->VSSetConstantBuffers(0, 1, cbs);
        context->PSSetShader(ps.Get(), nullptr, 0);
    };
    struct StripDrawInvoker {
        static void STDMETHODCALLTYPE call(ID3D11DeviceContext* ctx, UINT indexCount, UINT instanceCount,
                                           UINT startIndex, INT baseVertex, UINT startInstance) {
            ctx->DrawIndexedInstanced(indexCount, instanceCount, startIndex, baseVertex, startInstance);
        }
    };
    const edpe::WeaponMotionTracker::DrawIndexedInstancedFn invokeInst = &StripDrawInvoker::call;

    // Frame 1: initial positions [0..2, 0..2] and [4..6, 4..6] at z = 0.25.
    tracker.setCurrentFrame(1u);
    tracker.beginFrame(context, W, H, 0.0f, 0.0f);
    context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0u);
    const float f1Cb[4] = {0.0f, 0.0f, 0.25f, 0.0f};
    context->UpdateSubresource(cb.Get(), 0, nullptr, f1Cb, 0, 0);
    setupStripDraw();
    if (!tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 9u, 1u, 0u, 0, 0u, invokeInst, true, dsv.Get())) {
        return 282;
    }
    context->OMSetRenderTargets(0, nullptr, nullptr);
    if (tracker.resolve(context, 0.0f, 0.0f, 0.0f, 0.0f, false, depthSrv.Get()) ||
        tracker.capturedDrawCount() != 1u) {
        return 283;
    }

    // Frame 2: translate (+1.0 px right, +1.0 px down) => (+0.25 NDC X, -0.25 NDC Y) -> [1..3, 1..3] and [5..7, 5..7].
    tracker.setCurrentFrame(2u);
    tracker.beginFrame(context, W, H, 0.0f, 0.0f);
    context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0u);
    const float f2Cb[4] = {0.25f, -0.25f, 0.25f, 0.0f};
    context->UpdateSubresource(cb.Get(), 0, nullptr, f2Cb, 0, 0);
    setupStripDraw();
    if (!tracker.captureDrawIndexedInstanced(context, dsTex.Get(), 9u, 1u, 0u, 0, 0u, invokeInst, true, dsv.Get())) {
        return 284;
    }
    context->DrawIndexedInstanced(9u, 1u, 0u, 0, 0u);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    if (!tracker.resolve(context, 0.0f, 0.0f, 0.0f, 0.0f, false, depthSrv.Get()) ||
        tracker.matchedDrawCount() != 1u || !tracker.weaponMotionTexture()) {
        return 285;
    }

    D3D11_TEXTURE2D_DESC rbDesc{};
    rbDesc.Width = W;
    rbDesc.Height = H;
    rbDesc.MipLevels = rbDesc.ArraySize = 1;
    rbDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    rbDesc.SampleDesc.Count = 1;
    rbDesc.Usage = D3D11_USAGE_STAGING;
    rbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> rbTex;
    if (FAILED(device->CreateTexture2D(&rbDesc, nullptr, &rbTex))) return 286;
    context->CopyResource(rbTex.Get(), tracker.weaponMotionTexture());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(rbTex.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 287;
    auto readPx = [&](UINT px, UINT py, float& mvx, float& mvy, float& w) {
        const auto* row = reinterpret_cast<const std::uint16_t*>(
            static_cast<const std::uint8_t*>(mapped.pData) + py * mapped.RowPitch);
        mvx = DirectX::PackedVector::XMConvertHalfToFloat(row[px * 4 + 0]);
        mvy = DirectX::PackedVector::XMConvertHalfToFloat(row[px * 4 + 1]);
        w = DirectX::PackedVector::XMConvertHalfToFloat(row[px * 4 + 3]);
    };

    // Strip 1 (both triangles): [1..3, 1..3]
    const UINT s1Coords[4][2] = {{1, 1}, {3, 1}, {1, 3}, {3, 3}};
    // Strip 2 (both triangles after 0xFFFF cut): [5..7, 5..7]
    const UINT s2Coords[4][2] = {{5, 5}, {7, 5}, {5, 7}, {7, 7}};
    for (int i = 0; i < 4; ++i) {
        float x1, y1, w1, x2, y2, w2;
        readPx(s1Coords[i][0], s1Coords[i][1], x1, y1, w1);
        readPx(s2Coords[i][0], s2Coords[i][1], x2, y2, w2);
        if (w1 < 0.5f || std::fabs(x1 - (-1.0f)) > 0.05f || std::fabs(y1 - (-1.0f)) > 0.05f) {
            context->Unmap(rbTex.Get(), 0);
            return 288;
        }
        if (w2 < 0.5f || std::fabs(x2 - (-1.0f)) > 0.05f || std::fabs(y2 - (-1.0f)) > 0.05f) {
            context->Unmap(rbTex.Get(), 0);
            return 289;
        }
    }
    // Bridge & empty pixels outside strips must remain empty (weight == 0).
    const UINT emptyCoords[4][2] = {{0, 0}, {4, 4}, {4, 2}, {2, 4}};
    for (int i = 0; i < 4; ++i) {
        float ex, ey, ew;
        readPx(emptyCoords[i][0], emptyCoords[i][1], ex, ey, ew);
        if (ew > 0.05f) {
            context->Unmap(rbTex.Get(), 0);
            return 290;
        }
    }
    context->Unmap(rbTex.Get(), 0);
    return 0;
}

int testConservativeReactiveDisocclusion(ID3D11Device* device, ID3D11DeviceContext* context, edpe::MotionPass& pass) {
    constexpr UINT W = 16;
    constexpr UINT H = 16;

    D3D11_TEXTURE2D_DESC dDesc{};
    dDesc.Width = W;
    dDesc.Height = H;
    dDesc.MipLevels = dDesc.ArraySize = 1;
    dDesc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
    dDesc.SampleDesc.Count = 1;
    dDesc.Usage = D3D11_USAGE_DEFAULT;
    dDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;

    std::array<std::uint64_t, W * H> curDepth{};
    std::array<std::uint64_t, W * H> prevDepth{};
    const auto packD = [](float d) {
        return static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(d)) |
               (static_cast<std::uint64_t>(0x05u) << 32);
    };
    curDepth.fill(packD(0.0f));
    prevDepth.fill(packD(0.0f));

    auto fillPrevPatch = [&](UINT yCenter, float dVal) {
        for (UINT dy = 0; dy < 3; ++dy) {
            const UINT y = yCenter - 1 + dy;
            for (UINT x = 9; x <= 12; ++x) {
                prevDepth[y * W + x] = packD(dVal);
            }
        }
    };
    // Case A (y=2, x=8): sky behind horizon radar (~178 m, prev=1.4e-4)
    curDepth[2 * W + 8] = packD(0.0f);
    fillPrevPatch(2, 1.4e-4f);
    // Case B (y=6, x=8): distant radar (~178 m, cur=1.4e-4) behind closer ship (~21 m, prev=1.2e-3)
    curDepth[6 * W + 8] = packD(1.4e-4f);
    fillPrevPatch(6, 1.2e-3f);
    // Case C1 (y=10, x=8): sub-pixel thin cable (cur=2.2e-4) over sky (prev=0.0)
    curDepth[10 * W + 8] = packD(2.2e-4f);
    fillPrevPatch(10, 0.0f);
    // Case C2 (y=14, x=8): sub-pixel thin cable (cur=2.2e-4) over farther mountain ridge (prev=5e-6)
    curDepth[14 * W + 8] = packD(2.2e-4f);
    fillPrevPatch(14, 5.0e-6f);

    D3D11_SUBRESOURCE_DATA curInit{curDepth.data(), W * sizeof(std::uint64_t), 0};
    D3D11_SUBRESOURCE_DATA prevInit{prevDepth.data(), W * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> curTex, prevTex;
    ComPtr<ID3D11ShaderResourceView> curSrv, prevSrv;
    if (FAILED(device->CreateTexture2D(&dDesc, &curInit, &curTex)) ||
        FAILED(device->CreateTexture2D(&dDesc, &prevInit, &prevTex)) ||
        FAILED(device->CreateShaderResourceView(curTex.Get(), &srvDesc, &curSrv)) ||
        FAILED(device->CreateShaderResourceView(prevTex.Get(), &srvDesc, &prevSrv))) {
        return 230;
    }

    D3D11_TEXTURE2D_DESC rbDesc{};
    rbDesc.Width = W;
    rbDesc.Height = H;
    rbDesc.MipLevels = rbDesc.ArraySize = 1;
    rbDesc.Format = DXGI_FORMAT_R8_UNORM;
    rbDesc.SampleDesc.Count = 1;
    rbDesc.Usage = D3D11_USAGE_STAGING;
    rbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> reactRb;
    if (FAILED(device->CreateTexture2D(&rbDesc, nullptr, &reactRb))) return 231;

    const edpe::CameraProjection camPrev{{1,0,0,0, 0,1,0,0, 0,0,1,0}, 1.0f, 1.0f, 0.025f};
    const float theta = std::atan(0.25f); // ~2.0 px yaw pan at center on 16x16
    const float c = std::cos(theta);
    const float s = std::sin(theta);
    const edpe::CameraProjection camPan{{c,0,s,0, 0,1,0,0, -s,0,c,0}, 1.0f, 1.0f, 0.025f};

    if (!pass.render(curSrv.Get(), camPan, camPrev, W, H,
            0.0f, 0.0f, 0.0f, 0.0f, false, prevSrv.Get(),
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, nullptr, nullptr, nullptr, 0u,
            /*clampCockpit=*/false, /*enableReactiveOutput=*/true, /*inSrv=*/false,
            nullptr, 0.85f, nullptr, /*keepPrevCanonicalDepth=*/false, nullptr,
            /*conservativeReactive=*/true) ||
        !pass.reactiveMaskTexture()) {
        return 232;
    }

    context->CopyResource(reactRb.Get(), pass.reactiveMaskTexture());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(reactRb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 233;
    auto sampleR = [&](UINT x, UINT y) {
        const auto* row = static_cast<const std::uint8_t*>(mapped.pData) + y * mapped.RowPitch;
        return static_cast<float>(row[x]) / 255.0f;
    };
    const float rSkyBehindRadar = sampleR(8, 2);
    const float rRadarBehindShip = sampleR(8, 6);
    const float rCableOverSky = sampleR(8, 10);
    const float rCableOverRidge = sampleR(8, 14);
    context->Unmap(reactRb.Get(), 0);

    if (rSkyBehindRadar < 0.99f) return 234;
    if (rRadarBehindShip < 0.99f) return 235;
    if (rCableOverSky > 0.01f) return 236;
    if (rCableOverRidge > 0.01f) return 237;

    // Stationary camera (mv == 0): sky over thin horizon antenna (~1.4e-4) stays 0,
    // while sky uncovered by nearby moving ship (~1.2e-3 > 5e-4) fires 1.0.
    fillPrevPatch(2, 1.4e-4f);
    prevDepth[2 * W + 8] = packD(1.4e-4f);
    prevDepth[6 * W + 8] = packD(1.2e-3f);
    curDepth[6 * W + 8] = packD(0.0f);
    ComPtr<ID3D11Texture2D> curStatTex, prevStatTex;
    ComPtr<ID3D11ShaderResourceView> curStatSrv, prevStatSrv;
    D3D11_SUBRESOURCE_DATA curStatInit{curDepth.data(), W * sizeof(std::uint64_t), 0};
    D3D11_SUBRESOURCE_DATA prevStatInit{prevDepth.data(), W * sizeof(std::uint64_t), 0};
    if (FAILED(device->CreateTexture2D(&dDesc, &curStatInit, &curStatTex)) ||
        FAILED(device->CreateTexture2D(&dDesc, &prevStatInit, &prevStatTex)) ||
        FAILED(device->CreateShaderResourceView(curStatTex.Get(), &srvDesc, &curStatSrv)) ||
        FAILED(device->CreateShaderResourceView(prevStatTex.Get(), &srvDesc, &prevStatSrv))) {
        return 238;
    }
    if (!pass.render(curStatSrv.Get(), camPrev, camPrev, W, H,
            0.0f, 0.0f, 0.0f, 0.0f, false, prevStatSrv.Get(),
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, nullptr, nullptr, nullptr, 0u,
            /*clampCockpit=*/false, /*enableReactiveOutput=*/true, /*inSrv=*/false,
            nullptr, 0.85f, nullptr, /*keepPrevCanonicalDepth=*/false, nullptr,
            /*conservativeReactive=*/true)) {
        return 239;
    }
    context->CopyResource(reactRb.Get(), pass.reactiveMaskTexture());
    if (FAILED(context->Map(reactRb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 240;
    const float rStatSkyAntenna = sampleR(8, 2);
    const float rStatSkyShip = sampleR(8, 6);
    context->Unmap(reactRb.Get(), 0);
    if (rStatSkyAntenna > 0.01f) return 241;
    if (rStatSkyShip < 0.99f) return 242;

    return 0;
}


int testWeaponRotationInvariantJacobian(ID3D11Device* device, ID3D11DeviceContext* context) {
    edpe::WeaponMotionTracker tracker;
    if (!tracker.initialize(device)) return 300;

    // 8x8 scene depth at d = 0.25
    std::array<std::uint64_t, 64> depthData{};
    const std::uint64_t d25 = static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.25f)) |
                              (static_cast<std::uint64_t>(0x10u) << 32);
    depthData.fill(d25);
    D3D11_TEXTURE2D_DESC dsDesc{};
    dsDesc.Width = dsDesc.Height = 8;
    dsDesc.MipLevels = dsDesc.ArraySize = 1;
    dsDesc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
    dsDesc.SampleDesc.Count = 1;
    dsDesc.Usage = D3D11_USAGE_DEFAULT;
    dsDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA dsInit{depthData.data(), 8 * sizeof(std::uint64_t), 0};
    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    ComPtr<ID3D11Texture2D> dsTex;
    ComPtr<ID3D11ShaderResourceView> dsSrv;
    if (FAILED(device->CreateTexture2D(&dsDesc, &dsInit, &dsTex)) ||
        FAILED(device->CreateShaderResourceView(dsTex.Get(), &srvDesc, &dsSrv))) {
        return 301;
    }

    D3D11_TEXTURE2D_DESC rbDesc{};
    rbDesc.Width = rbDesc.Height = 8;
    rbDesc.MipLevels = rbDesc.ArraySize = 1;
    rbDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    rbDesc.SampleDesc.Count = 1;
    rbDesc.Usage = D3D11_USAGE_STAGING;
    rbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> rbTex;
    if (FAILED(device->CreateTexture2D(&rbDesc, nullptr, &rbTex))) return 302;

    const edpe::WeaponDrawIdentity id{7u, 0x22330044u, 6u, 1u};
    const float z = 0.25f;
    // Current quad: standard [-0.75, 0.75]
    const std::array<float, 24> curQuad = {
        -0.75f,  0.75f, z, 1.0f,
         0.75f,  0.75f, z, 1.0f,
        -0.75f, -0.75f, z, 1.0f,
         0.75f,  0.75f, z, 1.0f,
         0.75f, -0.75f, z, 1.0f,
        -0.75f, -0.75f, z, 1.0f,
    };
    // 90-degree rotated previous quad: (x, y) -> (y, -x) so dPrevX=(0,1), dPrevY=(-1,0), det=+1.
    const std::array<float, 24> rot90PrevQuad = {
         0.75f,  0.75f, z, 1.0f,
         0.75f, -0.75f, z, 1.0f,
        -0.75f,  0.75f, z, 1.0f,
         0.75f, -0.75f, z, 1.0f,
        -0.75f, -0.75f, z, 1.0f,
        -0.75f,  0.75f, z, 1.0f,
    };
    // Mirrored previous quad: (x, y) -> (-x, y) so det = -1 < 0 -> must discard.
    const std::array<float, 24> mirrorPrevQuad = {
         0.75f,  0.75f, z, 1.0f,
        -0.75f,  0.75f, z, 1.0f,
         0.75f, -0.75f, z, 1.0f,
        -0.75f,  0.75f, z, 1.0f,
        -0.75f, -0.75f, z, 1.0f,
         0.75f, -0.75f, z, 1.0f,
    };
    const D3D11_BOX box{0u, 0u, 0u, static_cast<UINT>(sizeof(curQuad)), 1u, 1u};

    // Case 1: 90-degree rotation must NOT be discarded.
    tracker.beginFrame(context, 8, 8, 0.025f, 0.0675f);
    std::uint32_t off = 0;
    if (!tracker.recordCapturedDraw(id, 6u, &off, false)) return 303;
    context->UpdateSubresource(tracker.currentSoBuffer(), 0, &box, rot90PrevQuad.data(), 0, 0);

    tracker.beginFrame(context, 8, 8, 0.025f, 0.0675f);
    if (!tracker.recordCapturedDraw(id, 6u, &off, false)) return 304;
    context->UpdateSubresource(tracker.currentSoBuffer(), 0, &box, curQuad.data(), 0, 0);

    if (!tracker.resolve(context, 0.0f, 0.0f, 0.0f, 0.0f, false, dsSrv.Get()) ||
        !tracker.weaponMotionTexture()) {
        return 305;
    }
    context->CopyResource(rbTex.Get(), tracker.weaponMotionTexture());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(rbTex.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 306;
    const auto* row4 = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(mapped.pData) + 4 * mapped.RowPitch);
    const float wRot = DirectX::PackedVector::XMConvertHalfToFloat(row4[4 * 4 + 3]);
    context->Unmap(rbTex.Get(), 0);
    if (std::fabs(wRot - 1.0f) > 0.05f) return 307;

    // Case 2: Mirrored (det < 0) must be discarded (w == 0).
    tracker.beginFrame(context, 8, 8, 0.025f, 0.0675f);
    if (!tracker.recordCapturedDraw(id, 6u, &off, false)) return 308;
    context->UpdateSubresource(tracker.currentSoBuffer(), 0, &box, mirrorPrevQuad.data(), 0, 0);

    tracker.beginFrame(context, 8, 8, 0.025f, 0.0675f);
    if (!tracker.recordCapturedDraw(id, 6u, &off, false)) return 309;
    context->UpdateSubresource(tracker.currentSoBuffer(), 0, &box, curQuad.data(), 0, 0);

    if (!tracker.resolve(context, 0.0f, 0.0f, 0.0f, 0.0f, false, dsSrv.Get())) return 310;
    context->CopyResource(rbTex.Get(), tracker.weaponMotionTexture());
    if (FAILED(context->Map(rbTex.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 311;
    const auto* row4m = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(mapped.pData) + 4 * mapped.RowPitch);
    const float wMirror = DirectX::PackedVector::XMConvertHalfToFloat(row4m[4 * 4 + 3]);
    context->Unmap(rbTex.Get(), 0);
    if (wMirror > 0.1f) return 312;

    return 0;
}

int testWeaponVsBufferTriangleFilterAndFallback(ID3D11Device* device, ID3D11DeviceContext* context) {
    constexpr UINT W = 8;
    constexpr UINT H = 8;

    edpe::WeaponMotionTracker tracker;
    if (!tracker.initialize(device)) return 460;

    // 8x8 scene depth at d = 0.25
    std::array<std::uint64_t, W * H> depthData{};
    const std::uint64_t d25 = static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.25f)) |
                              (static_cast<std::uint64_t>(0x10u) << 32);
    depthData.fill(d25);
    D3D11_TEXTURE2D_DESC dsDesc{};
    dsDesc.Width = W;
    dsDesc.Height = H;
    dsDesc.MipLevels = dsDesc.ArraySize = 1;
    dsDesc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
    dsDesc.SampleDesc.Count = 1;
    dsDesc.Usage = D3D11_USAGE_DEFAULT;
    dsDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA dsInit{depthData.data(), W * sizeof(std::uint64_t), 0};
    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    ComPtr<ID3D11Texture2D> dsTex;
    ComPtr<ID3D11ShaderResourceView> dsSrv;
    if (FAILED(device->CreateTexture2D(&dsDesc, &dsInit, &dsTex)) ||
        FAILED(device->CreateShaderResourceView(dsTex.Get(), &srvDesc, &dsSrv))) {
        return 461;
    }

    D3D11_TEXTURE2D_DESC rbDesc{};
    rbDesc.Width = W;
    rbDesc.Height = H;
    rbDesc.MipLevels = rbDesc.ArraySize = 1;
    rbDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    rbDesc.SampleDesc.Count = 1;
    rbDesc.Usage = D3D11_USAGE_STAGING;
    rbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> rbTex;
    if (FAILED(device->CreateTexture2D(&rbDesc, nullptr, &rbTex))) return 462;

    auto readCenter = [&](float& outMvx, float& outMvy, float& outZ, float& outW) -> bool {
        context->CopyResource(rbTex.Get(), tracker.weaponMotionTexture());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(rbTex.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
        const auto* row = reinterpret_cast<const std::uint16_t*>(
            static_cast<const std::uint8_t*>(mapped.pData) + 4 * mapped.RowPitch);
        outMvx = DirectX::PackedVector::XMConvertHalfToFloat(row[4 * 4 + 0]);
        outMvy = DirectX::PackedVector::XMConvertHalfToFloat(row[4 * 4 + 1]);
        outZ = DirectX::PackedVector::XMConvertHalfToFloat(row[4 * 4 + 2]);
        outW = DirectX::PackedVector::XMConvertHalfToFloat(row[4 * 4 + 3]);
        context->Unmap(rbTex.Get(), 0);
        return true;
    };

    const edpe::WeaponDrawIdentity idValid{11u, 0x33440055u, 3u, 1u};
    const D3D11_BOX triBox{0u, 0u, 0u, 12u * sizeof(float), 1u, 1u};

    // Case 1: Valid triangle shifted +1.0 px in X (NDC +0.25 on 8x8) -> MV = (-1.0, 0.0), w = 1.0.
    {
        const std::array<float, 12> prevTri = {
            -1.0f,  1.0f, 0.25f, 1.0f,
             3.0f,  1.0f, 0.25f, 1.0f,
            -1.0f, -3.0f, 0.25f, 1.0f,
        };
        const std::array<float, 12> curTri = {
            -0.75f,  1.0f, 0.25f, 1.0f,
             3.25f,  1.0f, 0.25f, 1.0f,
            -0.75f, -3.0f, 0.25f, 1.0f,
        };
        std::uint32_t off = 0;
        tracker.beginFrame(context, W, H, 0.025f, 0.0675f);
        if (!tracker.recordCapturedDraw(idValid, 3u, &off, false)) return 463;
        context->UpdateSubresource(tracker.currentSoBuffer(), 0, &triBox, prevTri.data(), 0, 0);

        tracker.beginFrame(context, W, H, 0.025f, 0.0675f);
        if (!tracker.recordCapturedDraw(idValid, 3u, &off, false)) return 464;
        context->UpdateSubresource(tracker.currentSoBuffer(), 0, &triBox, curTri.data(), 0, 0);

        if (!tracker.resolve(context, 0.0f, 0.0f, 0.0f, 0.0f, false, dsSrv.Get()) ||
            !tracker.weaponMotionTexture()) {
            return 465;
        }
        float mvx = 0, mvy = 0, z = 0, w = 0;
        if (!readCenter(mvx, mvy, z, w)) return 466;
        if (std::fabs(w - 1.0f) > 0.05f || std::fabs(mvx - (-1.0f)) > 0.05f || std::fabs(mvy) > 0.05f) {
            return 467;
        }
    }

    // Case 2: Stretched triangle (prev 2x scaled -> |prevE - curE| = 16 px > 0.20 * 8 = 1.6 px,
    // while PS Jacobian det=4, len=2 would pass) must be culled in VS (w == 0).
    {
        const std::array<float, 12> curTri = {
            -1.0f,  1.0f, 0.25f, 1.0f,
             3.0f,  1.0f, 0.25f, 1.0f,
            -1.0f, -3.0f, 0.25f, 1.0f,
        };
        const std::array<float, 12> stretchedPrevTri = {
            -2.0f,  2.0f, 0.25f, 1.0f,
             6.0f,  2.0f, 0.25f, 1.0f,
            -2.0f, -6.0f, 0.25f, 1.0f,
        };
        std::uint32_t off = 0;
        tracker.beginFrame(context, W, H, 0.025f, 0.0675f);
        if (!tracker.recordCapturedDraw(idValid, 3u, &off, false)) return 468;
        context->UpdateSubresource(tracker.currentSoBuffer(), 0, &triBox, stretchedPrevTri.data(), 0, 0);

        tracker.beginFrame(context, W, H, 0.025f, 0.0675f);
        if (!tracker.recordCapturedDraw(idValid, 3u, &off, false)) return 469;
        context->UpdateSubresource(tracker.currentSoBuffer(), 0, &triBox, curTri.data(), 0, 0);

        if (!tracker.resolve(context, 0.0f, 0.0f, 0.0f, 0.0f, false, dsSrv.Get())) return 470;
        float mvx = 0, mvy = 0, z = 0, w = 0;
        if (!readCenter(mvx, mvy, z, w)) return 471;
        if (w > 0.05f) return 472;
    }

    // Case 3: Near-plane z > w bypass: same 2x-stretched triangle, but v0 has z = 1.25 > w = 1.0.
    // VS must bypass screen-space edge rejection so the visible (z <= w) fragment at (4,4) rasterizes (w == 1.0).
    {
        const std::array<float, 12> nearCurTri = {
            -1.0f,  1.0f, 1.25f, 1.0f,
             3.0f,  1.0f, 0.05f, 1.0f,
            -1.0f, -3.0f, 0.05f, 1.0f,
        };
        const std::array<float, 12> nearPrevTri = {
            -2.0f,  2.0f, 1.25f, 1.0f,
             6.0f,  2.0f, 0.05f, 1.0f,
            -2.0f, -6.0f, 0.05f, 1.0f,
        };
        std::uint32_t off = 0;
        tracker.beginFrame(context, W, H, 0.025f, 0.0675f);
        if (!tracker.recordCapturedDraw(idValid, 3u, &off, false)) return 473;
        context->UpdateSubresource(tracker.currentSoBuffer(), 0, &triBox, nearPrevTri.data(), 0, 0);

        tracker.beginFrame(context, W, H, 0.025f, 0.0675f);
        if (!tracker.recordCapturedDraw(idValid, 3u, &off, false)) return 474;
        context->UpdateSubresource(tracker.currentSoBuffer(), 0, &triBox, nearCurTri.data(), 0, 0);

        if (!tracker.resolve(context, 0.0f, 0.0f, 0.0f, 0.0f, false, nullptr)) return 475;
        float mvx = 0, mvy = 0, z = 0, w = 0;
        if (!readCenter(mvx, mvy, z, w)) return 476;
        if (std::fabs(w - 1.0f) > 0.05f) return 477;
    }

    // Case 4: sceneDepthSrv == nullptr fallback writes o.depth = rawDepth (reversed-Z GREATER test).
    // Draw closer triangle (z=0.60, mvx=+1.0) first and farther triangle (z=0.20, mvx=-1.0) second;
    // closer triangle must win depth test.
    {
        const edpe::WeaponDrawIdentity idNear{12u, 0x33440066u, 3u, 1u};
        const edpe::WeaponDrawIdentity idFar{13u, 0x33440077u, 3u, 1u};
        const std::array<float, 12> nearPrev = {
            -0.75f,  1.0f, 0.60f, 1.0f,
             3.25f,  1.0f, 0.60f, 1.0f,
            -0.75f, -3.0f, 0.60f, 1.0f,
        };
        const std::array<float, 12> nearCur = {
            -1.0f,  1.0f, 0.60f, 1.0f,
             3.0f,  1.0f, 0.60f, 1.0f,
            -1.0f, -3.0f, 0.60f, 1.0f,
        };
        const std::array<float, 12> farPrev = {
            -1.0f,  1.0f, 0.20f, 1.0f,
             3.0f,  1.0f, 0.20f, 1.0f,
            -1.0f, -3.0f, 0.20f, 1.0f,
        };
        const std::array<float, 12> farCur = {
            -0.75f,  1.0f, 0.20f, 1.0f,
             3.25f,  1.0f, 0.20f, 1.0f,
            -0.75f, -3.0f, 0.20f, 1.0f,
        };
        auto uploadAt = [&](std::uint32_t byteOff, const std::array<float, 12>& data) {
            const D3D11_BOX b{byteOff, 0u, 0u, byteOff + static_cast<UINT>(sizeof(data)), 1u, 1u};
            context->UpdateSubresource(tracker.currentSoBuffer(), 0, &b, data.data(), 0, 0);
        };
        std::uint32_t offNear = 0, offFar = 0;
        tracker.beginFrame(context, W, H, 0.025f, 0.0675f);
        if (!tracker.recordCapturedDraw(idNear, 3u, &offNear, false) ||
            !tracker.recordCapturedDraw(idFar, 3u, &offFar, false)) {
            return 478;
        }
        uploadAt(offNear, nearPrev);
        uploadAt(offFar, farPrev);

        tracker.beginFrame(context, W, H, 0.025f, 0.0675f);
        if (!tracker.recordCapturedDraw(idNear, 3u, &offNear, false) ||
            !tracker.recordCapturedDraw(idFar, 3u, &offFar, false)) {
            return 479;
        }
        uploadAt(offNear, nearCur);
        uploadAt(offFar, farCur);

        if (!tracker.resolve(context, 0.0f, 0.0f, 0.0f, 0.0f, false, nullptr)) return 480;
        float mvx = 0, mvy = 0, z = 0, w = 0;
        if (!readCenter(mvx, mvy, z, w)) return 481;
        if (std::fabs(w - 1.0f) > 0.05f || std::fabs(mvx - 1.0f) > 0.05f || std::fabs(mvy) > 0.05f) {
            return 482;
        }
    }

    return 0;
}


int testViewmodelNearScaleAndNeighborFill(ID3D11Device* device, ID3D11DeviceContext* context, edpe::MotionPass& pass) {
    constexpr UINT W = 8, H = 8;
    auto packDs = [](float d, std::uint32_t st) -> std::uint64_t {
        return static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(d)) |
               (static_cast<std::uint64_t>(st) << 32);
    };
    auto half = [](float v) -> std::uint16_t {
        return DirectX::PackedVector::XMConvertFloatToHalf(v);
    };

    std::array<std::uint64_t, W * H> dsData{};
    dsData.fill(packDs(0.005f, 0x04u)); // Distant world
    dsData[2 * W + 2] = packDs(0.27f, 0x10u); // Uncovered weapon pixel (zView = 0.0926 < 0.60)
    dsData[2 * W + 4] = packDs(0.27f, 0x10u); // Valid weapon neighbor at +2px
    dsData[6 * W + 2] = packDs(0.10f, 0x04u); // Non-0x10 near wall (zView = 0.25 < 0.60), no weapon neighbor

    D3D11_TEXTURE2D_DESC dsDesc{};
    dsDesc.Width = W; dsDesc.Height = H; dsDesc.MipLevels = dsDesc.ArraySize = 1;
    dsDesc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
    dsDesc.SampleDesc.Count = 1;
    dsDesc.Usage = D3D11_USAGE_DEFAULT;
    dsDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SHADER_RESOURCE_VIEW_DESC dsSrvDesc{};
    dsSrvDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    dsSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    dsSrvDesc.Texture2D.MipLevels = 1;

    D3D11_TEXTURE2D_DESC wmDesc{};
    wmDesc.Width = W; wmDesc.Height = H; wmDesc.MipLevels = wmDesc.ArraySize = 1;
    wmDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    wmDesc.SampleDesc.Count = 1;
    wmDesc.Usage = D3D11_USAGE_DEFAULT;
    wmDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_TEXTURE2D_DESC mvRbDesc{W, H, 1, 1, DXGI_FORMAT_R16G16_FLOAT, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
    D3D11_TEXTURE2D_DESC dpRbDesc{W, H, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
    ComPtr<ID3D11Texture2D> mvRb, dpRb;
    if (FAILED(device->CreateTexture2D(&mvRbDesc, nullptr, &mvRb)) ||
        FAILED(device->CreateTexture2D(&dpRbDesc, nullptr, &dpRb))) {
        return 315;
    }

    edpe::CameraProjection cam{{1,0,0,0, 0,1,0,0, 0,0,1,0}, 1.0f, 1.0f, 0.025f};
    const float vmScale = 0.025f / 0.0675f;

    auto runCase = [&](const std::array<std::uint64_t, W * H>& dsArr,
                       const std::array<std::uint16_t, W * H * 4>& wmArr,
                       float& outMx, float& outMy, float& outD22, float& outD26,
                       bool clampCockpit = false,
                       float vmScaleOverride = -1.0f) -> bool {
        const float activeVmScale = (vmScaleOverride > 0.0f) ? vmScaleOverride : vmScale;
        D3D11_SUBRESOURCE_DATA dsInit{dsArr.data(), W * sizeof(std::uint64_t), 0};
        D3D11_SUBRESOURCE_DATA wmInit{wmArr.data(), W * 4 * sizeof(std::uint16_t), 0};
        ComPtr<ID3D11Texture2D> dsTex, wmTex;
        ComPtr<ID3D11ShaderResourceView> dsSrv, wmSrv;
        if (FAILED(device->CreateTexture2D(&dsDesc, &dsInit, &dsTex)) ||
            FAILED(device->CreateShaderResourceView(dsTex.Get(), &dsSrvDesc, &dsSrv)) ||
            FAILED(device->CreateTexture2D(&wmDesc, &wmInit, &wmTex)) ||
            FAILED(device->CreateShaderResourceView(wmTex.Get(), nullptr, &wmSrv))) {
            return false;
        }
        if (!pass.render(dsSrv.Get(), cam, cam, W, H,
                0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
                /*preserveContextState=*/true, /*zeroTranslation=*/false,
                /*enableClassOutput=*/true, wmSrv.Get(), nullptr, nullptr, 0u,
                clampCockpit, /*enableReactiveOutput=*/false, /*inSrv=*/false,
                nullptr, 0.85f, nullptr, /*keepPrevCanonicalDepth=*/false, nullptr,
                /*conservativeReactive=*/false, activeVmScale)) {
            return false;
        }
        context->CopyResource(mvRb.Get(), pass.outputTexture());
        context->CopyResource(dpRb.Get(), pass.canonicalDepthTexture());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(context->Map(mvRb.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
        const auto* r2 = reinterpret_cast<const std::uint16_t*>(
            static_cast<const std::uint8_t*>(m.pData) + 2 * m.RowPitch);
        outMx = DirectX::PackedVector::XMConvertHalfToFloat(r2[2 * 2 + 0]);
        outMy = DirectX::PackedVector::XMConvertHalfToFloat(r2[2 * 2 + 1]);
        context->Unmap(mvRb.Get(), 0);

        if (FAILED(context->Map(dpRb.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
        const auto* d2 = reinterpret_cast<const float*>(static_cast<const std::uint8_t*>(m.pData) + 2 * m.RowPitch);
        const auto* d6 = reinterpret_cast<const float*>(static_cast<const std::uint8_t*>(m.pData) + 6 * m.RowPitch);
        outD22 = d2[2];
        outD26 = d6[2];
        context->Unmap(dpRb.Get(), 0);
        return true;
    };

    // Case 1: valid weapon neighbor (w=1.0) fills (2,2) MV=(4,-2) and scales depth; non-0x10 wall (2,6) stays 0.10.
    std::array<std::uint16_t, W * H * 4> wmData{};
    wmData[(2 * W + 4) * 4 + 0] = half(4.0f);
    wmData[(2 * W + 4) * 4 + 1] = half(-2.0f);
    wmData[(2 * W + 4) * 4 + 2] = half(0.10f);
    wmData[(2 * W + 4) * 4 + 3] = half(1.0f);
    float mx = 0, my = 0, d22 = 0, d26 = 0;
    if (!runCase(dsData, wmData, mx, my, d22, d26)) return 316;
    if (std::fabs(mx - 4.0f) > 0.05f || std::fabs(my - (-2.0f)) > 0.05f) return 317;
    if (std::fabs(d22 - 0.10f) > 1e-3f) return 318;
    if (std::fabs(d26 - 0.10f) > 1e-3f) return 319;

    // Case 2: near skinned neighbor (w=2.0, zView = 0.0926 < 0.60) is accepted -> (2,2) MV=(12,8), depth scaled.
    wmData[(2 * W + 4) * 4 + 0] = half(12.0f);
    wmData[(2 * W + 4) * 4 + 1] = half(8.0f);
    wmData[(2 * W + 4) * 4 + 3] = half(2.0f);
    if (!runCase(dsData, wmData, mx, my, d22, d26)) return 320;
    if (std::fabs(mx - 12.0f) > 0.05f || std::fabs(my - 8.0f) > 0.05f) return 321;
    if (std::fabs(d22 - 0.10f) > 1e-3f) return 322;

    // Case 3: far neighbor (zView >= 0.60) with w=1.0 must be ignored.
    auto dsFar = dsData;
    dsFar[2 * W + 4] = packDs(0.01f, 0x10u); // zView = 2.5 >= 0.60
    wmData[(2 * W + 4) * 4 + 0] = half(9.0f);
    wmData[(2 * W + 4) * 4 + 1] = half(5.0f);
    wmData[(2 * W + 4) * 4 + 3] = half(1.0f);
    if (!runCase(dsFar, wmData, mx, my, d22, d26)) return 323;
    if (std::fabs(mx) > 0.05f || std::fabs(my) > 0.05f) return 324;

    // Case 4: far on-foot neighbor (zView >= 0.60) with w=2.0 must be ignored.
    wmData[(2 * W + 4) * 4 + 3] = half(2.0f);
    if (!runCase(dsFar, wmData, mx, my, d22, d26)) return 325;
    if (std::fabs(mx) > 0.05f || std::fabs(my) > 0.05f) return 326;

    // Case 5: central on-foot skinned pixel (w=2.0):
    //   - zView < 0.60 -> accepted by tryWeaponOverride with canonicalDepth = saturate(depth * vmScale)
    //   - zView >= 0.60 -> rejected by tryWeaponOverride, falls through to classifyAndFinishWorld with canonicalDepth == depth
    std::array<std::uint16_t, W * H * 4> wmCenter{};
    wmCenter[(2 * W + 2) * 4 + 0] = half(6.0f);
    wmCenter[(2 * W + 2) * 4 + 1] = half(-3.0f);
    wmCenter[(2 * W + 2) * 4 + 2] = half(0.5f);
    wmCenter[(2 * W + 2) * 4 + 3] = half(2.0f);
    if (!runCase(dsData, wmCenter, mx, my, d22, d26, false)) return 327;
    if (std::fabs(mx - 6.0f) > 0.05f || std::fabs(my - (-3.0f)) > 0.05f) return 328;
    if (std::fabs(d22 - 0.10f) > 1e-3f) return 329;

    auto dsCenterFar = dsData;
    dsCenterFar[2 * W + 2] = packDs(0.01f, 0x10u); // zView = 2.5 >= 0.60
    if (!runCase(dsCenterFar, wmCenter, mx, my, d22, d26, false)) return 355;
    if (std::fabs(mx - 6.0f) > 0.05f || std::fabs(my - (-3.0f)) > 0.05f) return 356;
    if (std::fabs(d22 - 0.01f) > 1e-4f) return 357;

    // Case 6: cockpit skinned pixel (clampCockpit=true, stencil 0x80u, zView = 1.0 < 5.0) -> cockpit MV and FP32 canonicalDepth == depth.
    auto dsCockpit = dsData;
    dsCockpit[2 * W + 2] = packDs(0.025f, 0x80u); // zView = 1.0 < 5.0
    std::array<std::uint16_t, W * H * 4> wmCockpit{};
    wmCockpit[(2 * W + 2) * 4 + 0] = half(5.0f);
    wmCockpit[(2 * W + 2) * 4 + 1] = half(-1.0f);
    wmCockpit[(2 * W + 2) * 4 + 2] = half(0.5f);
    wmCockpit[(2 * W + 2) * 4 + 3] = half(2.0f);
    if (!runCase(dsCockpit, wmCockpit, mx, my, d22, d26, true)) return 358;
    if (std::fabs(mx - 5.0f) > 0.05f || std::fabs(my - (-1.0f)) > 0.05f) return 359;
    if (std::fabs(d22 - 0.025f) > 1e-4f) return 360;

    // Case 7: exterior NPC with 0xE7u stencil (clampCockpit=true, zView = 12.5 >= 5.0) -> skips 0b and exits classifyAndFinishWorld with canonicalDepth == depth, not cockpit tile/static MV.
    auto dsExtNpc = dsData;
    dsExtNpc.fill(packDs(0.25f, 0x80u));
    dsExtNpc[2 * W + 2] = packDs(0.002f, 0xE7u); // zView = 12.5 >= 5.0
    std::array<std::uint16_t, W * H * 4> wmExtNpc{};
    for (UINT i = 0; i < W * H; ++i) {
        wmExtNpc[i * 4 + 0] = half(20.0f);
        wmExtNpc[i * 4 + 1] = half(20.0f);
        wmExtNpc[i * 4 + 2] = half(0.25f);
        wmExtNpc[i * 4 + 3] = half(1.0f);
    }
    wmExtNpc[(2 * W + 2) * 4 + 0] = half(3.0f);
    wmExtNpc[(2 * W + 2) * 4 + 1] = half(4.0f);
    wmExtNpc[(2 * W + 2) * 4 + 2] = half(0.5f);
    wmExtNpc[(2 * W + 2) * 4 + 3] = half(2.0f);
    if (!runCase(dsExtNpc, wmExtNpc, mx, my, d22, d26, true)) return 361;
    if (std::fabs(mx - 3.0f) > 0.05f || std::fabs(my - 4.0f) > 0.05f) return 362;
    if (std::fabs(d22 - 0.002f) > 1e-5f) return 363;

    // Case 8: un-stenciled exterior hull in classifyAndFinishWorld (clampCockpit=true, w=0, worldMatches=false)
    //   via sampleCockpitNeighborMotion with w=2.0 cockpit neighbors:
    //   - zView < cockpitSkinnedMaxZ() (2.0 < 5.0) -> accepted and passes prevDepthMatches
    //   - zView >= cockpitSkinnedMaxZ() (6.25 >= 5.0) -> ignored
    {
        edpe::MotionPass hullPass;
        if (!hullPass.initialize(device, context)) return 364;

        std::array<std::uint64_t, W * H> dsHullPrev{};
        dsHullPrev.fill(packDs(0.5f, 0x00u));
        dsHullPrev[1 * W + 5] = packDs(0.01f, 0x00u); // Target for (2,2) + (3,-1) = (5,1)

        std::array<std::uint64_t, W * H> dsHullCur{};
        dsHullCur.fill(packDs(0.5f, 0x00u));
        dsHullCur[2 * W + 2] = packDs(0.01f, 0x00u); // Un-stenciled hull, zView = 2.5 < 10.0

        std::array<std::uint16_t, W * H * 4> wmHullCur{};
        wmHullCur[(2 * W + 4) * 4 + 0] = half(3.0f);
        wmHullCur[(2 * W + 4) * 4 + 1] = half(-1.0f);
        wmHullCur[(2 * W + 4) * 4 + 2] = half(0.025f);
        wmHullCur[(2 * W + 4) * 4 + 3] = half(2.0f);

        auto camHullNow = cam;
        camHullNow.worldFromView[3] = 50.0f;
        camHullNow.worldFromView[7] = 50.0f;

        auto runHull = [&](float neighborDepth, float& outHullMx, float& outHullMy) -> bool {
            dsHullCur[2 * W + 4] = packDs(neighborDepth, 0x80u);
            D3D11_SUBRESOURCE_DATA prevInit{dsHullPrev.data(), W * sizeof(std::uint64_t), 0};
            D3D11_SUBRESOURCE_DATA curInit{dsHullCur.data(), W * sizeof(std::uint64_t), 0};
            D3D11_SUBRESOURCE_DATA wmCurInit{wmHullCur.data(), W * 4 * sizeof(std::uint16_t), 0};
            ComPtr<ID3D11Texture2D> pDsTex, cDsTex, cWmTex;
            ComPtr<ID3D11ShaderResourceView> pDsSrv, cDsSrv, cWmSrv;
            if (FAILED(device->CreateTexture2D(&dsDesc, &prevInit, &pDsTex)) ||
                FAILED(device->CreateShaderResourceView(pDsTex.Get(), &dsSrvDesc, &pDsSrv)) ||
                FAILED(device->CreateTexture2D(&dsDesc, &curInit, &cDsTex)) ||
                FAILED(device->CreateShaderResourceView(cDsTex.Get(), &dsSrvDesc, &cDsSrv)) ||
                FAILED(device->CreateTexture2D(&wmDesc, &wmCurInit, &cWmTex)) ||
                FAILED(device->CreateShaderResourceView(cWmTex.Get(), nullptr, &cWmSrv))) {
                return false;
            }
            if (!hullPass.render(cDsSrv.Get(), camHullNow, cam, W, H,
                    0.0f, 0.0f, 0.0f, 0.0f, false, pDsSrv.Get(),
                    true, false, true, cWmSrv.Get(), nullptr, nullptr, 0u,
                    true, false, false, nullptr, 0.85f, nullptr, false, nullptr, false, vmScale)) {
                return false;
            }
            context->CopyResource(mvRb.Get(), hullPass.outputTexture());
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(context->Map(mvRb.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
            const auto* r2 = reinterpret_cast<const std::uint16_t*>(
                static_cast<const std::uint8_t*>(m.pData) + 2 * m.RowPitch);
            outHullMx = DirectX::PackedVector::XMConvertHalfToFloat(r2[2 * 2 + 0]);
            outHullMy = DirectX::PackedVector::XMConvertHalfToFloat(r2[2 * 2 + 1]);
            context->Unmap(mvRb.Get(), 0);
            return true;
        };

        if (!runHull(0.0125f, mx, my)) return 365; // zView = 2.0 < 5.0
        if (std::fabs(mx - 3.0f) > 0.05f || std::fabs(my - (-1.0f)) > 0.05f) return 366;

        if (!runHull(0.004f, mx, my)) return 367;  // zView = 6.25 >= 5.0
        if (std::fabs(mx - 3.0f) < 1.0f && std::fabs(my - (-1.0f)) < 1.0f) return 368;
    }

    // Case 9: on-foot seam-healing (!clampCockpit) with w=2.0 neighbors:
    //   9a: w=0, stencil=0x10 central pixel with w=2.0 neighbor on ring 0 (r = 2 px)
    {
        auto dsSeam = dsData;
        dsSeam[2 * W + 4] = packDs(0.27f, 0x10u); // zView = 0.0926 < 0.60
        std::array<std::uint16_t, W * H * 4> wmSeam{};
        wmSeam[(2 * W + 4) * 4 + 0] = half(14.0f);
        wmSeam[(2 * W + 4) * 4 + 1] = half(-6.0f);
        wmSeam[(2 * W + 4) * 4 + 2] = half(0.10f);
        wmSeam[(2 * W + 4) * 4 + 3] = half(2.0f);
        if (!runCase(dsSeam, wmSeam, mx, my, d22, d26, false)) return 403;
        if (std::fabs(mx - 14.0f) > 0.05f || std::fabs(my - (-6.0f)) > 0.05f) return 404;

        dsSeam[2 * W + 4] = packDs(0.01f, 0x10u); // zView = 2.5 >= 0.60
        if (!runCase(dsSeam, wmSeam, mx, my, d22, d26, false)) return 405;
        if (std::fabs(mx) > 0.05f || std::fabs(my) > 0.05f) return 406;
    }
    //   9b: else if (!clampCockpit) +-6px seam-healing in tryWeaponOverride with w=2.0 neighbors
    {
        constexpr UINT HW = 16, HH = 16;
        edpe::MotionPass healPass;
        if (!healPass.initialize(device, context)) return 407;

        std::array<std::uint64_t, HW * HH> dsHeal{};
        dsHeal.fill(packDs(0.005f, 0x04u));
        dsHeal[8 * HW + 8] = packDs(0.27f, 0x10u);

        std::array<std::uint16_t, HW * HH * 4> wmHeal{};
        wmHeal[(8 * HW + 8) * 4 + 0] = half(40.0f);
        wmHeal[(8 * HW + 8) * 4 + 1] = half(40.0f);
        wmHeal[(8 * HW + 8) * 4 + 2] = half(0.10f);
        wmHeal[(8 * HW + 8) * 4 + 3] = half(1.0f);

        struct ProbePos { UINT x; UINT y; };
        const std::array<ProbePos, 4> probes{{{14, 8}, {2, 8}, {8, 14}, {8, 2}}};
        for (auto [px, py] : probes) {
            wmHeal[(py * HW + px) * 4 + 0] = half(2.0f);
            wmHeal[(py * HW + px) * 4 + 1] = half(-1.0f);
            wmHeal[(py * HW + px) * 4 + 2] = half(0.10f);
            wmHeal[(py * HW + px) * 4 + 3] = half(2.0f);
        }

        auto runHeal = [&](float probeDepth, float& outHx, float& outHy) -> bool {
            for (auto [px, py] : probes) {
                dsHeal[py * HW + px] = packDs(probeDepth, 0x10u);
            }
            D3D11_TEXTURE2D_DESC ds16Desc{HW, HH, 1, 1, DXGI_FORMAT_R32G8X24_TYPELESS, {1, 0},
                                          D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
            D3D11_TEXTURE2D_DESC wm16Desc{HW, HH, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0},
                                          D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
            D3D11_TEXTURE2D_DESC rb16Desc{HW, HH, 1, 1, DXGI_FORMAT_R16G16_FLOAT, {1, 0},
                                          D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
            D3D11_SUBRESOURCE_DATA dsInit{dsHeal.data(), HW * sizeof(std::uint64_t), 0};
            D3D11_SUBRESOURCE_DATA wmInit{wmHeal.data(), HW * 4 * sizeof(std::uint16_t), 0};
            ComPtr<ID3D11Texture2D> dsTex, wmTex, rbTex;
            ComPtr<ID3D11ShaderResourceView> dsSrv, wmSrv;
            if (FAILED(device->CreateTexture2D(&ds16Desc, &dsInit, &dsTex)) ||
                FAILED(device->CreateShaderResourceView(dsTex.Get(), &dsSrvDesc, &dsSrv)) ||
                FAILED(device->CreateTexture2D(&wm16Desc, &wmInit, &wmTex)) ||
                FAILED(device->CreateShaderResourceView(wmTex.Get(), nullptr, &wmSrv)) ||
                FAILED(device->CreateTexture2D(&rb16Desc, nullptr, &rbTex))) {
                return false;
            }
            if (!healPass.render(dsSrv.Get(), cam, cam, HW, HH,
                    0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
                    true, false, true, wmSrv.Get(), nullptr, nullptr, 0u,
                    false, false, false, nullptr, 0.85f, nullptr, false, nullptr, false, vmScale)) {
                return false;
            }
            context->CopyResource(rbTex.Get(), healPass.outputTexture());
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(context->Map(rbTex.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
            const auto* r8 = reinterpret_cast<const std::uint16_t*>(
                static_cast<const std::uint8_t*>(m.pData) + 8 * m.RowPitch);
            outHx = DirectX::PackedVector::XMConvertHalfToFloat(r8[8 * 2 + 0]);
            outHy = DirectX::PackedVector::XMConvertHalfToFloat(r8[8 * 2 + 1]);
            context->Unmap(rbTex.Get(), 0);
            return true;
        };

        if (!runHeal(0.27f, mx, my)) return 408; // zView = 0.0926 < 0.60 -> healed to (2, -1)
        if (std::fabs(mx - 2.0f) > 0.05f || std::fabs(my - (-1.0f)) > 0.05f) return 409;

        if (!runHeal(0.01f, mx, my)) return 410; // zView = 2.5 >= 0.60 -> ignored, stays (40, 40)
        if (std::fabs(mx - 40.0f) > 0.05f || std::fabs(my - 40.0f) > 0.05f) return 411;
    }

    // Case 10 (Issue #30): ADS on-foot weapon reach scales with extraParams.x (vmScale = 1.0 when
    // weaponNear == worldNear == 0.025 m). An ADS rifle barrel/scope pixel at zView = 0.90 m
    // (0.60 <= zView < 1.62 m) must be accepted by tryWeaponOverride when vmScale = 1.0,
    // while hip-fire (vmScale = 0.025/0.0675 -> maxZ = 0.60 m) rejects zView = 0.90 m,
    // and far world pixels (zView = 2.5 m >= 1.62 m) remain rejected even in ADS.
    {
        const float adsDepth090 = 0.025f / 0.90f;
        auto dsAds = dsData;
        dsAds[2 * W + 2] = packDs(adsDepth090, 0x10u);
        std::array<std::uint16_t, W * H * 4> wmAds{};
        wmAds[(2 * W + 2) * 4 + 0] = half(2.5f);
        wmAds[(2 * W + 2) * 4 + 1] = half(-1.5f);
        wmAds[(2 * W + 2) * 4 + 2] = half(adsDepth090);
        wmAds[(2 * W + 2) * 4 + 3] = half(1.0f);

        // ADS (vmScale = 1.0): accepted by tryWeaponOverride -> MV=(2.5, -1.5).
        if (!runCase(dsAds, wmAds, mx, my, d22, d26, false, 1.0f)) return 412;
        if (std::fabs(mx - 2.5f) > 0.05f || std::fabs(my - (-1.5f)) > 0.05f) return 413;

        // Hip-fire (vmScale = 0.025/0.0675): zView = 0.90 >= 0.60 -> rejected, falls back to static world MV=(0,0).
        if (!runCase(dsAds, wmAds, mx, my, d22, d26, false, vmScale)) return 414;
        if (std::fabs(mx) > 0.05f || std::fabs(my) > 0.05f) return 415;

        // ADS far world pixel (zView = 2.5 m >= 1.62 m): still rejected -> MV=(0,0).
        auto dsAdsFar = dsAds;
        dsAdsFar[2 * W + 2] = packDs(0.01f, 0x10u);
        if (!runCase(dsAdsFar, wmAds, mx, my, d22, d26, false, 1.0f)) return 416;
        if (std::fabs(mx) > 0.05f || std::fabs(my) > 0.05f) return 417;
    }

    // Case 11: step 0b (!clampCockpit, weaponMotion == nullptr) must use onFootWeaponMaxZ()
    // instead of hardcoded 0.60m. With lateral camera translation (20 px world MV) and
    // zView = 1.0 m (rawDepth = 0.025):
    //   - ADS (vmScale = 1.0 -> maxZ = 1.62 m): caught by step 0b -> MV=(0,0).
    //   - Hip-fire (vmScale = 0.025/0.0675 -> maxZ = 0.60 m): skipped -> world MV (~20, 0).
    {
        edpe::CameraProjection camMoved = cam;
        camMoved.worldFromView[3] = 5.0f;
        const float z10Depth = 0.025f;
        auto runStep0b = [&](std::uint32_t stencil, float activeVmScale, float& outMx, float& outMy) -> bool {
            std::array<std::uint64_t, W * H> dsArr{};
            dsArr.fill(packDs(z10Depth, stencil));
            D3D11_SUBRESOURCE_DATA dsInit{dsArr.data(), W * sizeof(std::uint64_t), 0};
            ComPtr<ID3D11Texture2D> dsTex;
            ComPtr<ID3D11ShaderResourceView> dsSrv;
            if (FAILED(device->CreateTexture2D(&dsDesc, &dsInit, &dsTex)) ||
                FAILED(device->CreateShaderResourceView(dsTex.Get(), &dsSrvDesc, &dsSrv))) {
                return false;
            }
            if (!pass.render(dsSrv.Get(), camMoved, cam, W, H,
                    0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
                    /*preserveContextState=*/true, /*zeroTranslation=*/false,
                    /*enableClassOutput=*/true, nullptr, nullptr, nullptr, 0u,
                    /*clampCockpit=*/false, /*enableReactiveOutput=*/false, /*inSrv=*/false,
                    nullptr, 0.85f, nullptr, /*keepPrevCanonicalDepth=*/false, nullptr,
                    /*conservativeReactive=*/false, activeVmScale)) {
                return false;
            }
            context->CopyResource(mvRb.Get(), pass.outputTexture());
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(context->Map(mvRb.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
            const auto* r2 = reinterpret_cast<const std::uint16_t*>(
                static_cast<const std::uint8_t*>(m.pData) + 2 * m.RowPitch);
            outMx = DirectX::PackedVector::XMConvertHalfToFloat(r2[2 * 2 + 0]);
            outMy = DirectX::PackedVector::XMConvertHalfToFloat(r2[2 * 2 + 1]);
            context->Unmap(mvRb.Get(), 0);
            return true;
        };

        for (std::uint32_t st : {0x10u, 0x00u}) {
            if (!runStep0b(st, 1.0f, mx, my)) return 418;
            if (std::fabs(mx) > 0.05f || std::fabs(my) > 0.05f) return 419;

            if (!runStep0b(st, vmScale, mx, my)) return 420;
            if (std::fabs(mx - 20.0f) > 0.5f || std::fabs(my) > 0.5f) return 421;
        }
    }

    return 0;
}


int testCockpitOutlierThreshUltrawide(ID3D11Device* device, ID3D11DeviceContext* context) {
    constexpr UINT W = 3440, H = 64;
    edpe::MotionPass uwPass;
    if (!uwPass.initialize(device, context)) return 411;

    auto packDs = [](float d, std::uint32_t st) -> std::uint64_t {
        return static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(d)) |
               (static_cast<std::uint64_t>(st) << 32);
    };
    auto half = [](float v) -> std::uint16_t {
        return DirectX::PackedVector::XMConvertFloatToHalf(v);
    };

    std::vector<std::uint64_t> dsArr(static_cast<size_t>(W) * H, packDs(0.25f, 0x80u));
    std::vector<std::uint16_t> wmArr(static_cast<size_t>(W) * H * 4, 0);
    auto setWm = [&](UINT x, UINT y, float mvx, float mvy) {
        const size_t idx = (static_cast<size_t>(y) * W + x) * 4;
        wmArr[idx + 0] = half(mvx);
        wmArr[idx + 1] = half(mvy);
        wmArr[idx + 2] = half(0.25f);
        wmArr[idx + 3] = half(1.0f);
    };

    // At W=3440, outlierThresh = max(16, 0.015 * 3440) = 51.6 px.
    // (32, 32) has diff = 30 px from +-24 px probe (56, 32): 30^2 = 900 > 625 (old), <= 51.6^2 (new) -> accepted.
    setWm(56, 32, 10.0f, 0.0f);
    setWm(32, 32, 40.0f, 0.0f);

    // (100, 32) has diff = 65 px from all +-24 px probes and tile hull at (10, 0): 65^2 = 4225 > 51.6^2 -> rejected, falls back to 10.
    setWm(76, 32, 10.0f, 0.0f);
    setWm(124, 32, 10.0f, 0.0f);
    setWm(100, 8, 10.0f, 0.0f);
    setWm(100, 56, 10.0f, 0.0f);
    for (UINT x = 96; x <= 108; ++x) {
        if (x != 100) setWm(x, 32, 10.0f, 0.0f);
    }
    setWm(100, 32, 75.0f, 0.0f);

    D3D11_TEXTURE2D_DESC dsDesc{W, H, 1, 1, DXGI_FORMAT_R32G8X24_TYPELESS, {1, 0}, D3D11_USAGE_DEFAULT,
                                D3D11_BIND_SHADER_RESOURCE, 0, 0};
    D3D11_SHADER_RESOURCE_VIEW_DESC dsSrvDesc{};
    dsSrvDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    dsSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    dsSrvDesc.Texture2D.MipLevels = 1;
    D3D11_SUBRESOURCE_DATA dsInit{dsArr.data(), W * sizeof(std::uint64_t), 0};

    D3D11_TEXTURE2D_DESC wmDesc{W, H, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                D3D11_BIND_SHADER_RESOURCE, 0, 0};
    D3D11_SUBRESOURCE_DATA wmInit{wmArr.data(), W * 4 * sizeof(std::uint16_t), 0};

    ComPtr<ID3D11Texture2D> dsTex, wmTex, mvRb;
    ComPtr<ID3D11ShaderResourceView> dsSrv, wmSrv;
    D3D11_TEXTURE2D_DESC mvRbDesc{W, H, 1, 1, DXGI_FORMAT_R16G16_FLOAT, {1, 0}, D3D11_USAGE_STAGING, 0,
                                  D3D11_CPU_ACCESS_READ, 0};
    if (FAILED(device->CreateTexture2D(&dsDesc, &dsInit, &dsTex)) ||
        FAILED(device->CreateShaderResourceView(dsTex.Get(), &dsSrvDesc, &dsSrv)) ||
        FAILED(device->CreateTexture2D(&wmDesc, &wmInit, &wmTex)) ||
        FAILED(device->CreateShaderResourceView(wmTex.Get(), nullptr, &wmSrv)) ||
        FAILED(device->CreateTexture2D(&mvRbDesc, nullptr, &mvRb))) {
        return 412;
    }

    edpe::CameraProjection cam{{1,0,0,0, 0,1,0,0, 0,0,1,0}, 1.0f, 1.0f, 0.025f};
    if (!uwPass.render(dsSrv.Get(), cam, cam, W, H,
            0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
            true, false, false, wmSrv.Get(), nullptr, nullptr, 0u,
            true, false, false, nullptr, 0.85f)) {
        return 413;
    }

    context->CopyResource(mvRb.Get(), uwPass.outputTexture());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context->Map(mvRb.Get(), 0, D3D11_MAP_READ, 0, &m))) return 414;
    const auto* r32 = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(m.pData) + 32 * m.RowPitch);
    const float mxAccept = DirectX::PackedVector::XMConvertHalfToFloat(r32[32 * 2 + 0]);
    const float myAccept = DirectX::PackedVector::XMConvertHalfToFloat(r32[32 * 2 + 1]);
    const float mxReject = DirectX::PackedVector::XMConvertHalfToFloat(r32[100 * 2 + 0]);
    const float myReject = DirectX::PackedVector::XMConvertHalfToFloat(r32[100 * 2 + 1]);
    context->Unmap(mvRb.Get(), 0);

    if (std::fabs(mxAccept - 40.0f) > 0.1f || std::fabs(myAccept) > 0.1f) return 415;
    if (std::fabs(mxReject - 10.0f) > 0.1f || std::fabs(myReject) > 0.1f) return 416;
    return 0;
}

int testWeaponMotionSetNearPlanes() {
    edpe::WeaponMotionTracker tracker;
    tracker.setNearPlanes(0.05f, 0.12f);
    if (std::fabs(tracker.worldNear() - 0.05f) > 1e-6f ||
        std::fabs(tracker.weaponNear() - 0.12f) > 1e-6f) {
        return 420;
    }

    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    const float infVal = std::numeric_limits<float>::infinity();

    for (float badWorld : {nanVal, infVal, 0.0f, -1.0f}) {
        tracker.setNearPlanes(badWorld, 0.12f);
        if (std::fabs(tracker.worldNear() - 0.05f) > 1e-6f ||
            std::fabs(tracker.weaponNear() - 0.12f) > 1e-6f) {
            return 421;
        }
    }

    for (float badWeapon : {nanVal, infVal, 0.0f, -0.5f}) {
        tracker.setNearPlanes(0.05f, badWeapon);
        if (std::fabs(tracker.worldNear() - 0.05f) > 1e-6f ||
            std::fabs(tracker.weaponNear() - 0.05f) > 1e-6f) {
            return 422;
        }
    }

    return 0;
}

int testCockpitTilesTwoPass(ID3D11Device* device, ID3D11DeviceContext* context, edpe::MotionPass& pass) {
    constexpr UINT W = 16, H = 16;
    auto packDs = [](float d, std::uint32_t st) -> std::uint64_t {
        return static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(d)) |
               (static_cast<std::uint64_t>(st) << 32);
    };
    auto half = [](float v) -> std::uint16_t {
        return DirectX::PackedVector::XMConvertFloatToHalf(v);
    };

    // Compile both LDS and EDPE_NO_LDS variants of cs_cockpit_tiles directly.
    const D3D_SHADER_MACRO macrosLds[] = {
        {"EDPE_COCKPIT_TILE_PASS", "1"},
        {nullptr, nullptr},
    };
    const D3D_SHADER_MACRO macrosNoLds[] = {
        {"EDPE_COCKPIT_TILE_PASS", "1"},
        {"EDPE_NO_LDS", "1"},
        {nullptr, nullptr},
    };
    ComPtr<ID3DBlob> blobLds, blobNoLds, blobNoLdsO3;
    ComPtr<ID3D11ComputeShader> csLds, csNoLds;
    if (FAILED(D3DCompile(edpe::kMotionShader, sizeof(edpe::kMotionShader) - 1, nullptr, macrosLds, nullptr,
            "cs_cockpit_tiles", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &blobLds, nullptr)) ||
        FAILED(D3DCompile(edpe::kMotionShader, sizeof(edpe::kMotionShader) - 1, nullptr, macrosNoLds, nullptr,
            "cs_cockpit_tiles", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &blobNoLds, nullptr)) ||
        FAILED(D3DCompile(edpe::kMotionShader, sizeof(edpe::kMotionShader) - 1, nullptr, macrosNoLds, nullptr,
            "cs_cockpit_tiles", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blobNoLdsO3, nullptr)) ||
        FAILED(device->CreateComputeShader(blobLds->GetBufferPointer(), blobLds->GetBufferSize(), nullptr, &csLds)) ||
        FAILED(device->CreateComputeShader(blobNoLds->GetBufferPointer(), blobNoLds->GetBufferSize(), nullptr, &csNoLds))) {
        return 330;
    }
    // CORE-OPT-07: verify EDPE_NO_LDS scalar bitmask emits zero dcl_indexableTemp at both -O1 and -O3.
    {
        ID3DBlob* checkBlobs[2] = {blobNoLds.Get(), blobNoLdsO3.Get()};
        for (int b = 0; b < 2; ++b) {
            ComPtr<ID3DBlob> disasm;
            if (FAILED(D3DDisassemble(checkBlobs[b]->GetBufferPointer(), checkBlobs[b]->GetBufferSize(),
                    0, nullptr, &disasm)) || !disasm) {
                return 340 + b;
            }
            const std::string asmText(static_cast<const char*>(disasm->GetBufferPointer()),
                                      disasm->GetBufferSize());
            if (asmText.find("dcl_indexableTemp") != std::string::npos) {
                return 342 + b;
            }
        }
    }

    D3D11_BUFFER_DESC cbDesc{40 * sizeof(float), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    float cbVals[40]{};
    cbVals[28] = 0.025f;
    cbVals[29] = static_cast<float>(W);
    cbVals[30] = static_cast<float>(H);
    D3D11_SUBRESOURCE_DATA cbInit{cbVals, 0, 0};
    ComPtr<ID3D11Buffer> cb;
    if (FAILED(device->CreateBuffer(&cbDesc, &cbInit, &cb))) return 331;

    D3D11_TEXTURE2D_DESC outDesc{1, 1, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                 D3D11_BIND_UNORDERED_ACCESS, 0, 0};
    D3D11_TEXTURE2D_DESC rbDesc = outDesc;
    rbDesc.Usage = D3D11_USAGE_STAGING;
    rbDesc.BindFlags = 0;
    rbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> outTex, rbTex;
    ComPtr<ID3D11UnorderedAccessView> outUav;
    if (FAILED(device->CreateTexture2D(&outDesc, nullptr, &outTex)) ||
        FAILED(device->CreateUnorderedAccessView(outTex.Get(), nullptr, &outUav)) ||
        FAILED(device->CreateTexture2D(&rbDesc, nullptr, &rbTex))) {
        return 332;
    }

    std::array<std::uint64_t, W * H> dsData{};
    dsData.fill(packDs(0.25f, 0x80u));
    D3D11_TEXTURE2D_DESC dsDesc{W, H, 1, 1, DXGI_FORMAT_R32G8X24_TYPELESS, {1, 0}, D3D11_USAGE_DEFAULT,
                                D3D11_BIND_SHADER_RESOURCE, 0, 0};
    D3D11_SUBRESOURCE_DATA dsInit{dsData.data(), W * sizeof(std::uint64_t), 0};
    D3D11_SHADER_RESOURCE_VIEW_DESC stSrvDesc{};
    stSrvDesc.Format = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
    stSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    stSrvDesc.Texture2D.MipLevels = 1;
    D3D11_SHADER_RESOURCE_VIEW_DESC dpSrvDesc = stSrvDesc;
    dpSrvDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    ComPtr<ID3D11Texture2D> dsTex;
    ComPtr<ID3D11ShaderResourceView> stSrv, dpSrv;
    if (FAILED(device->CreateTexture2D(&dsDesc, &dsInit, &dsTex)) ||
        FAILED(device->CreateShaderResourceView(dsTex.Get(), &stSrvDesc, &stSrv)) ||
        FAILED(device->CreateShaderResourceView(dsTex.Get(), &dpSrvDesc, &dpSrv))) {
        return 333;
    }

    auto runTileCs = [&](ID3D11ComputeShader* cs, ID3D11ShaderResourceView* depthSrv,
                         std::uint32_t modeFlags, const std::array<std::uint16_t, W * H * 4>& wmArr,
                         float (&outTile)[4]) -> bool {
        D3D11_TEXTURE2D_DESC wmDesc{W, H, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                    D3D11_BIND_SHADER_RESOURCE, 0, 0};
        D3D11_SUBRESOURCE_DATA wmInit{wmArr.data(), W * 4 * sizeof(std::uint16_t), 0};
        ComPtr<ID3D11Texture2D> wmTex;
        ComPtr<ID3D11ShaderResourceView> wmSrv;
        if (FAILED(device->CreateTexture2D(&wmDesc, &wmInit, &wmTex)) ||
            FAILED(device->CreateShaderResourceView(wmTex.Get(), nullptr, &wmSrv))) {
            return false;
        }
        cbVals[31] = static_cast<float>(modeFlags);
        context->UpdateSubresource(cb.Get(), 0, nullptr, cbVals, 0, 0);
        ID3D11Buffer* cbs[1] = {cb.Get()};
        ID3D11ShaderResourceView* srvs[4] = {depthSrv, nullptr, wmSrv.Get(), stSrv.Get()};
        ID3D11UnorderedAccessView* uavs[1] = {outUav.Get()};
        context->CSSetShader(cs, nullptr, 0);
        context->CSSetConstantBuffers(0, 1, cbs);
        context->CSSetShaderResources(0, 4, srvs);
        context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
        context->Dispatch(1, 1, 1);
        ID3D11ShaderResourceView* nullSrvs[4] = {nullptr, nullptr, nullptr, nullptr};
        ID3D11UnorderedAccessView* nullUav = nullptr;
        context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
        context->CSSetShaderResources(0, 4, nullSrvs);
        context->CSSetShader(nullptr, nullptr, 0);

        context->CopyResource(rbTex.Get(), outTex.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(context->Map(rbTex.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
        const auto* h4 = static_cast<const std::uint16_t*>(m.pData);
        for (int i = 0; i < 4; ++i) outTile[i] = DirectX::PackedVector::XMConvertHalfToFloat(h4[i]);
        context->Unmap(rbTex.Get(), 0);
        return true;
    };

    // Case 1: 15 valid pixels (4, 2) + 1 outlier (50, 0) -> trimmed to (4, 2), cnt=15, w=1.
    std::array<std::uint16_t, W * H * 4> wmOutlier{};
    for (int i = 0; i < 15; ++i) {
        wmOutlier[i * 4 + 0] = half(4.0f);
        wmOutlier[i * 4 + 1] = half(2.0f);
        wmOutlier[i * 4 + 2] = half(0.25f);
        wmOutlier[i * 4 + 3] = half(1.0f);
    }
    wmOutlier[15 * 4 + 0] = half(50.0f);
    wmOutlier[15 * 4 + 1] = half(0.0f);
    wmOutlier[15 * 4 + 2] = half(0.25f);
    wmOutlier[15 * 4 + 3] = half(1.0f);

    // Case 2: cnt1 == 0 -> (0, 0, 0, 0)
    std::array<std::uint16_t, W * H * 4> wmEmpty{};

    // Case 3: bimodal (-40, 0) x8 and (+40, 0) x8 -> avg=(0,0), all > outlierThresh(16) -> cnt2==0 -> w==0.
    std::array<std::uint16_t, W * H * 4> wmBimodal{};
    for (int i = 0; i < 16; ++i) {
        wmBimodal[i * 4 + 0] = half((i < 8) ? -40.0f : 40.0f);
        wmBimodal[i * 4 + 1] = half(0.0f);
        wmBimodal[i * 4 + 2] = half(0.25f);
        wmBimodal[i * 4 + 3] = half(1.0f);
    }

    // Case 4: skinned pixels (wm.w == 2.0) filtered by zView < cockpitSkinnedMaxZ() (5.0m ship, 2.5m SRV).
    std::array<std::uint16_t, W * H * 4> wmSkinned{};
    for (int i = 0; i < 16; ++i) {
        wmSkinned[i * 4 + 0] = half(6.0f);
        wmSkinned[i * 4 + 1] = half(-3.0f);
        wmSkinned[i * 4 + 2] = half(0.25f);
        wmSkinned[i * 4 + 3] = half(2.0f);
    }
    auto makeDepthSrv = [&](float dVal, ComPtr<ID3D11ShaderResourceView>& outSrv) -> bool {
        std::array<std::uint64_t, W * H> arr{};
        arr.fill(packDs(dVal, 0x80u));
        D3D11_SUBRESOURCE_DATA init{arr.data(), W * sizeof(std::uint64_t), 0};
        ComPtr<ID3D11Texture2D> tex;
        if (FAILED(device->CreateTexture2D(&dsDesc, &init, &tex)) ||
            FAILED(device->CreateShaderResourceView(tex.Get(), &dpSrvDesc, &outSrv))) {
            return false;
        }
        return true;
    };
    ComPtr<ID3D11ShaderResourceView> dpNearSrv, dpMidSrv, dpFarSrv;
    if (!makeDepthSrv(0.0125f, dpNearSrv) || // zView = 2.0 < 2.5
        !makeDepthSrv(0.008f, dpMidSrv) ||   // zView = 3.125 (2.5 < zView < 5.0)
        !makeDepthSrv(0.004f, dpFarSrv)) {   // zView = 6.25 >= 5.0
        return 333;
    }

    // Case 5: valid pixels spread across all 8 row pairs (m0..m7, including (0,0) and (15,15)) + outlier.
    std::array<std::uint16_t, W * H * 4> wmAllPairs{};
    for (UINT dy = 0u; dy < 16u; ++dy) {
        const UINT px = dy; // diagonal spans dx=0..15, dy=0..15, covering every pair 0..7
        const UINT idx = (dy * W + px) * 4u;
        wmAllPairs[idx + 0] = half(3.0f);
        wmAllPairs[idx + 1] = half(-1.5f);
        wmAllPairs[idx + 2] = half(0.25f);
        wmAllPairs[idx + 3] = half(1.0f);
    }
    wmAllPairs[(0u * W + 15u) * 4u + 0] = half(55.0f);
    wmAllPairs[(0u * W + 15u) * 4u + 1] = half(0.0f);
    wmAllPairs[(0u * W + 15u) * 4u + 2] = half(0.25f);
    wmAllPairs[(0u * W + 15u) * 4u + 3] = half(1.0f);

    // Case 6: single valid pixel at (15, 15) -> m7 bit 31 only.
    std::array<std::uint16_t, W * H * 4> wmCorner{};
    {
        const UINT idx = (15u * W + 15u) * 4u;
        wmCorner[idx + 0] = half(-2.5f);
        wmCorner[idx + 1] = half(4.0f);
        wmCorner[idx + 2] = half(0.25f);
        wmCorner[idx + 3] = half(1.0f);
    }

    // Case 7: non-multiple-of-16 dimensions (11x13) with poisoned outliers outside [0..10]x[0..12].
    std::array<std::uint16_t, W * H * 4> wmPartial{};
    for (UINT py = 0u; py < H; ++py) {
        for (UINT px = 0u; px < W; ++px) {
            const UINT idx = (py * W + px) * 4u;
            if (px < 11u && py < 13u) {
                if ((px == 0u && py == 0u) || (px == 10u && py == 12u) || (px == 5u && py == 7u)) {
                    wmPartial[idx + 0] = half(2.0f);
                    wmPartial[idx + 1] = half(1.0f);
                    wmPartial[idx + 2] = half(0.25f);
                    wmPartial[idx + 3] = half(1.0f);
                }
            } else {
                // Out-of-bounds pixels must never be read or included.
                wmPartial[idx + 0] = half(60.0f);
                wmPartial[idx + 1] = half(-60.0f);
                wmPartial[idx + 2] = half(0.25f);
                wmPartial[idx + 3] = half(1.0f);
            }
        }
    }

    ID3D11ComputeShader* variants[2] = {csLds.Get(), csNoLds.Get()};
    for (int v = 0; v < 2; ++v) {
        float t[4]{};
        if (!runTileCs(variants[v], dpSrv.Get(), 0u, wmOutlier, t)) return 334 + v * 10;
        if (std::fabs(t[0] - 4.0f) > 0.1f || std::fabs(t[1] - 2.0f) > 0.1f ||
            std::fabs(t[2] - 15.0f) > 0.5f || std::fabs(t[3] - 1.0f) > 0.05f) {
            return 335 + v * 10;
        }
        if (!runTileCs(variants[v], dpSrv.Get(), 0u, wmEmpty, t)) return 336 + v * 10;
        if (t[3] > 0.05f || std::fabs(t[0]) > 0.05f || std::fabs(t[1]) > 0.05f) {
            return 337 + v * 10;
        }
        if (!runTileCs(variants[v], dpSrv.Get(), 0u, wmBimodal, t)) return 338 + v * 10;
        if (t[3] > 0.05f || std::fabs(t[2]) > 0.05f) {
            return 339 + v * 10;
        }
        // w=2.0, zView=2.0 < 2.5 -> accepted in both ship (0) and SRV (1024)
        if (!runTileCs(variants[v], dpNearSrv.Get(), 0u, wmSkinned, t)) return 370 + v * 10;
        if (std::fabs(t[0] - 6.0f) > 0.1f || std::fabs(t[1] - (-3.0f)) > 0.1f || std::fabs(t[3] - 1.0f) > 0.05f) {
            return 371 + v * 10;
        }
        if (!runTileCs(variants[v], dpNearSrv.Get(), 1024u, wmSkinned, t)) return 372 + v * 10;
        if (std::fabs(t[0] - 6.0f) > 0.1f || std::fabs(t[1] - (-3.0f)) > 0.1f || std::fabs(t[3] - 1.0f) > 0.05f) {
            return 373 + v * 10;
        }
        // w=2.0, zView=3.125 (2.5 < zView < 5.0) -> accepted in ship (0), rejected in SRV (1024)
        if (!runTileCs(variants[v], dpMidSrv.Get(), 0u, wmSkinned, t)) return 374 + v * 10;
        if (std::fabs(t[0] - 6.0f) > 0.1f || std::fabs(t[1] - (-3.0f)) > 0.1f || std::fabs(t[3] - 1.0f) > 0.05f) {
            return 375 + v * 10;
        }
        if (!runTileCs(variants[v], dpMidSrv.Get(), 1024u, wmSkinned, t)) return 376 + v * 10;
        if (t[3] > 0.05f) return 377 + v * 10;
        // w=2.0, zView=6.25 >= 5.0 -> rejected in both ship (0) and SRV (1024)
        if (!runTileCs(variants[v], dpFarSrv.Get(), 0u, wmSkinned, t)) return 378 + v * 10;
        if (t[3] > 0.05f) return 379 + v * 10;
        if (!runTileCs(variants[v], dpFarSrv.Get(), 1024u, wmSkinned, t)) return 390 + v * 10;
        if (t[3] > 0.05f) return 391 + v * 10;
        // Case 5: all 8 row pairs + outlier -> trimmed to (3, -1.5), cnt=16, w=1.
        if (!runTileCs(variants[v], dpSrv.Get(), 0u, wmAllPairs, t)) return 392 + v * 10;
        if (std::fabs(t[0] - 3.0f) > 0.1f || std::fabs(t[1] - (-1.5f)) > 0.1f ||
            std::fabs(t[2] - 16.0f) > 0.5f || std::fabs(t[3] - 1.0f) > 0.05f) {
            return 393 + v * 10;
        }
        // Case 6: single pixel (15, 15) -> (-2.5, 4.0), cnt=1, w=1.
        if (!runTileCs(variants[v], dpSrv.Get(), 0u, wmCorner, t)) return 394 + v * 10;
        if (std::fabs(t[0] - (-2.5f)) > 0.1f || std::fabs(t[1] - 4.0f) > 0.1f ||
            std::fabs(t[2] - 1.0f) > 0.5f || std::fabs(t[3] - 1.0f) > 0.05f) {
            return 395 + v * 10;
        }
        // Case 7: 11x13 partial edge tile -> (2.0, 1.0), cnt=3, w=1.
        const float origW = cbVals[29];
        const float origH = cbVals[30];
        cbVals[29] = 11.0f;
        cbVals[30] = 13.0f;
        const bool partialOk = runTileCs(variants[v], dpSrv.Get(), 0u, wmPartial, t);
        cbVals[29] = origW;
        cbVals[30] = origH;
        if (!partialOk) return 396 + v * 10;
        if (std::fabs(t[0] - 2.0f) > 0.1f || std::fabs(t[1] - 1.0f) > 0.1f ||
            std::fabs(t[2] - 3.0f) > 0.5f || std::fabs(t[3] - 1.0f) > 0.05f) {
            return 397 + v * 10;
        }
    }

    // Also verify end-to-end via MotionPass::render (LDS cockpit tile pass): uncovered cockpit pixel (15,15) gets (4,2).
    D3D11_TEXTURE2D_DESC wmDesc{W, H, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                D3D11_BIND_SHADER_RESOURCE, 0, 0};
    D3D11_SUBRESOURCE_DATA wmInit{wmOutlier.data(), W * 4 * sizeof(std::uint16_t), 0};
    ComPtr<ID3D11Texture2D> wmTex;
    ComPtr<ID3D11ShaderResourceView> wmSrv;
    if (FAILED(device->CreateTexture2D(&wmDesc, &wmInit, &wmTex)) ||
        FAILED(device->CreateShaderResourceView(wmTex.Get(), nullptr, &wmSrv))) {
        return 350;
    }
    edpe::CameraProjection cam{{1,0,0,0, 0,1,0,0, 0,0,1,0}, 1.0f, 1.0f, 0.025f};
    if (!pass.render(dpSrv.Get(), cam, cam, W, H,
            0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/false, wmSrv.Get(), nullptr, nullptr, 0u,
            /*clampCockpit=*/true)) {
        return 351;
    }
    D3D11_TEXTURE2D_DESC mvRbDesc{W, H, 1, 1, DXGI_FORMAT_R16G16_FLOAT, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
    ComPtr<ID3D11Texture2D> mvRb;
    if (FAILED(device->CreateTexture2D(&mvRbDesc, nullptr, &mvRb))) return 352;
    context->CopyResource(mvRb.Get(), pass.outputTexture());
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context->Map(mvRb.Get(), 0, D3D11_MAP_READ, 0, &m))) return 353;
    const auto* row15 = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(m.pData) + 15 * m.RowPitch);
    const float fillX = DirectX::PackedVector::XMConvertHalfToFloat(row15[15 * 2 + 0]);
    const float fillY = DirectX::PackedVector::XMConvertHalfToFloat(row15[15 * 2 + 1]);
    context->Unmap(mvRb.Get(), 0);
    if (std::fabs(fillX - 4.0f) > 0.1f || std::fabs(fillY - 2.0f) > 0.1f) return 354;

    return 0;
}


int testPrevDepthBReprojection(ID3D11Device* device, ID3D11DeviceContext* context, edpe::MotionPass& pass) {
    constexpr UINT W = 8;
    constexpr UINT H = 8;

    D3D11_TEXTURE2D_DESC dDesc{};
    dDesc.Width = W;
    dDesc.Height = H;
    dDesc.MipLevels = dDesc.ArraySize = 1;
    dDesc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
    dDesc.SampleDesc.Count = 1;
    dDesc.Usage = D3D11_USAGE_DEFAULT;
    dDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;

    const auto packD = [](float d) {
        return static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(d)) |
               (static_cast<std::uint64_t>(0x04u) << 32);
    };

    // Stationary world surface at z = 10.0 m with different near planes:
    //   now.depthB      = 0.025 -> curDepth  = 0.0025
    //   previous.depthB = 0.050 -> prevDepth = 0.0050
    std::array<std::uint64_t, W * H> curDepth{};
    std::array<std::uint64_t, W * H> prevDepthMatchingPrevB{};
    std::array<std::uint64_t, W * H> prevDepthMatchingNowB{};
    curDepth.fill(packD(0.0025f));
    prevDepthMatchingPrevB.fill(packD(0.0050f));
    prevDepthMatchingNowB.fill(packD(0.0025f));

    D3D11_SUBRESOURCE_DATA curInit{curDepth.data(), W * sizeof(std::uint64_t), 0};
    D3D11_SUBRESOURCE_DATA prevBInit{prevDepthMatchingPrevB.data(), W * sizeof(std::uint64_t), 0};
    D3D11_SUBRESOURCE_DATA nowBInit{prevDepthMatchingNowB.data(), W * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> curTex, prevBTex, nowBTex;
    ComPtr<ID3D11ShaderResourceView> curSrv, prevBSrv, nowBSrv;
    if (FAILED(device->CreateTexture2D(&dDesc, &curInit, &curTex)) ||
        FAILED(device->CreateTexture2D(&dDesc, &prevBInit, &prevBTex)) ||
        FAILED(device->CreateTexture2D(&dDesc, &nowBInit, &nowBTex)) ||
        FAILED(device->CreateShaderResourceView(curTex.Get(), &srvDesc, &curSrv)) ||
        FAILED(device->CreateShaderResourceView(prevBTex.Get(), &srvDesc, &prevBSrv)) ||
        FAILED(device->CreateShaderResourceView(nowBTex.Get(), &srvDesc, &nowBSrv))) {
        return 430;
    }

    D3D11_TEXTURE2D_DESC clsRbDesc{};
    clsRbDesc.Width = W;
    clsRbDesc.Height = H;
    clsRbDesc.MipLevels = clsRbDesc.ArraySize = 1;
    clsRbDesc.Format = DXGI_FORMAT_R8_UINT;
    clsRbDesc.SampleDesc.Count = 1;
    clsRbDesc.Usage = D3D11_USAGE_STAGING;
    clsRbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> clsRb;
    if (FAILED(device->CreateTexture2D(&clsRbDesc, nullptr, &clsRb))) return 431;

    D3D11_TEXTURE2D_DESC reactRbDesc = clsRbDesc;
    reactRbDesc.Format = DXGI_FORMAT_R8_UNORM;
    ComPtr<ID3D11Texture2D> reactRb;
    if (FAILED(device->CreateTexture2D(&reactRbDesc, nullptr, &reactRb))) return 432;

    const edpe::CameraProjection camNow{{1,0,0,0, 0,1,0,0, 0,0,1,0}, 1.0f, 1.0f, 0.025f};
    const edpe::CameraProjection camPrevDiffB{{1,0,0,0, 0,1,0,0, 0,0,1,0}, 1.0f, 1.0f, 0.050f};

    // Case 1: previous.depthB (0.050) != now.depthB (0.025), prevDepth holds previous.depthB / z (0.0050).
    // expectedPriorDepth must use previous.depthB -> World class and reactive == 0.
    if (!pass.render(curSrv.Get(), camNow, camPrevDiffB, W, H,
            0.0f, 0.0f, 0.0f, 0.0f, false, prevBSrv.Get(),
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, nullptr, nullptr, nullptr, 0u,
            /*clampCockpit=*/false, /*enableReactiveOutput=*/true) ||
        !pass.pixelClassTexture() || !pass.reactiveMaskTexture()) {
        return 433;
    }
    context->CopyResource(clsRb.Get(), pass.pixelClassTexture());
    context->CopyResource(reactRb.Get(), pass.reactiveMaskTexture());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(clsRb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 434;
    const std::uint8_t clsMatch = (static_cast<const std::uint8_t*>(mapped.pData) + 4 * mapped.RowPitch)[4];
    context->Unmap(clsRb.Get(), 0);
    if (FAILED(context->Map(reactRb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 435;
    const float reactMatch = static_cast<float>(
        (static_cast<const std::uint8_t*>(mapped.pData) + 4 * mapped.RowPitch)[4]) / 255.0f;
    context->Unmap(reactRb.Get(), 0);
    if (clsMatch != static_cast<std::uint8_t>(edpe::MotionPixelClass::World) || reactMatch > 0.01f) {
        return 436;
    }

    // Case 2: previous.depthB (0.050) != now.depthB (0.025), but prevDepth holds now.depthB / z (0.0025).
    // Because expectedPriorDepth uses previous.depthB (0.0050 != 0.0025), pixel must be Disoccluded.
    if (!pass.render(curSrv.Get(), camNow, camPrevDiffB, W, H,
            0.0f, 0.0f, 0.0f, 0.0f, false, nowBSrv.Get(),
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, nullptr, nullptr, nullptr, 0u,
            /*clampCockpit=*/false, /*enableReactiveOutput=*/true)) {
        return 437;
    }
    context->CopyResource(clsRb.Get(), pass.pixelClassTexture());
    if (FAILED(context->Map(clsRb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 438;
    const std::uint8_t clsMismatch = (static_cast<const std::uint8_t*>(mapped.pData) + 4 * mapped.RowPitch)[4];
    context->Unmap(clsRb.Get(), 0);
    if (clsMismatch != static_cast<std::uint8_t>(edpe::MotionPixelClass::Disoccluded)) {
        return 439;
    }

    // Case 3: previous.depthB <= 0.0 falls back to now.depthB -> prevDepth (0.0025) matches as World.
    const edpe::CameraProjection camPrevZeroB{{1,0,0,0, 0,1,0,0, 0,0,1,0}, 1.0f, 1.0f, 0.0f};
    if (!pass.render(curSrv.Get(), camNow, camPrevZeroB, W, H,
            0.0f, 0.0f, 0.0f, 0.0f, false, nowBSrv.Get(),
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, nullptr, nullptr, nullptr, 0u,
            /*clampCockpit=*/false, /*enableReactiveOutput=*/true)) {
        return 440;
    }
    context->CopyResource(clsRb.Get(), pass.pixelClassTexture());
    if (FAILED(context->Map(clsRb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 441;
    const std::uint8_t clsFallback = (static_cast<const std::uint8_t*>(mapped.pData) + 4 * mapped.RowPitch)[4];
    context->Unmap(clsRb.Get(), 0);
    if (clsFallback != static_cast<std::uint8_t>(edpe::MotionPixelClass::World)) {
        return 442;
    }

    return 0;
}

int testPureZTranslationCenterAndQuarter(ID3D11Device* device, ID3D11DeviceContext* context, edpe::MotionPass& pass) {
    constexpr UINT W = 64;
    constexpr UINT H = 32;
    constexpr float kDepthB = 0.025f;
    constexpr float kWorldZ = 4.5f;
    constexpr float kCurDepth = kDepthB / kWorldZ;

    D3D11_TEXTURE2D_DESC dDesc{};
    dDesc.Width = W;
    dDesc.Height = H;
    dDesc.MipLevels = dDesc.ArraySize = 1;
    dDesc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
    dDesc.SampleDesc.Count = 1;
    dDesc.Usage = D3D11_USAGE_DEFAULT;
    dDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;

    const auto packD = [](float d) {
        return static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(d)) |
               (static_cast<std::uint64_t>(0x04u) << 32);
    };

    std::vector<std::uint64_t> curDepth(W * H, packD(kCurDepth));
    D3D11_SUBRESOURCE_DATA curInit{curDepth.data(), W * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> curTex;
    ComPtr<ID3D11ShaderResourceView> curSrv;
    if (FAILED(device->CreateTexture2D(&dDesc, &curInit, &curTex)) ||
        FAILED(device->CreateShaderResourceView(curTex.Get(), &srvDesc, &curSrv))) {
        return 490;
    }

    // Dummy all-zero WeaponMotion texture so MotionPass routes through cs_full
    // (EDPE_MOTION_HAS_WEAPON=1, EDPE_MOTION_HAS_CELESTIAL=1).
    D3D11_TEXTURE2D_DESC wmDesc{};
    wmDesc.Width = W;
    wmDesc.Height = H;
    wmDesc.MipLevels = wmDesc.ArraySize = 1;
    wmDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    wmDesc.SampleDesc.Count = 1;
    wmDesc.Usage = D3D11_USAGE_DEFAULT;
    wmDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::vector<std::uint16_t> wmZeros(W * H * 4u, 0u);
    D3D11_SUBRESOURCE_DATA wmInit{wmZeros.data(), W * 4u * sizeof(std::uint16_t), 0};
    ComPtr<ID3D11Texture2D> wmTex;
    ComPtr<ID3D11ShaderResourceView> wmSrv;
    if (FAILED(device->CreateTexture2D(&wmDesc, &wmInit, &wmTex)) ||
        FAILED(device->CreateShaderResourceView(wmTex.Get(), nullptr, &wmSrv))) {
        return 491;
    }

    D3D11_TEXTURE2D_DESC mvRbDesc{};
    mvRbDesc.Width = W;
    mvRbDesc.Height = H;
    mvRbDesc.MipLevels = mvRbDesc.ArraySize = 1;
    mvRbDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
    mvRbDesc.SampleDesc.Count = 1;
    mvRbDesc.Usage = D3D11_USAGE_STAGING;
    mvRbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> mvRb;
    if (FAILED(device->CreateTexture2D(&mvRbDesc, nullptr, &mvRb))) return 492;

    D3D11_TEXTURE2D_DESC clsRbDesc = mvRbDesc;
    clsRbDesc.Format = DXGI_FORMAT_R8_UINT;
    ComPtr<ID3D11Texture2D> clsRb;
    if (FAILED(device->CreateTexture2D(&clsRbDesc, nullptr, &clsRb))) return 493;

    D3D11_TEXTURE2D_DESC reactRbDesc = mvRbDesc;
    reactRbDesc.Format = DXGI_FORMAT_R8_UNORM;
    ComPtr<ID3D11Texture2D> reactRb;
    if (FAILED(device->CreateTexture2D(&reactRbDesc, nullptr, &reactRb))) return 494;

    const float relZSteps[2] = {-0.03f, +0.05f};
    const UINT cx = W / 2u;
    const UINT cy = H / 2u;
    const UINT qx = W / 4u;
    const UINT qy = H / 4u;

    for (int stepIdx = 0; stepIdx < 2; ++stepIdx) {
        const float relDz = relZSteps[stepIdx];
        const float priorZ = kWorldZ + relDz;
        const float prevDepthVal = kDepthB / priorZ;
        std::vector<std::uint64_t> prevDepth(W * H, packD(prevDepthVal));
        D3D11_SUBRESOURCE_DATA prevInit{prevDepth.data(), W * sizeof(std::uint64_t), 0};
        ComPtr<ID3D11Texture2D> prevTex;
        ComPtr<ID3D11ShaderResourceView> prevSrv;
        if (FAILED(device->CreateTexture2D(&dDesc, &prevInit, &prevTex)) ||
            FAILED(device->CreateShaderResourceView(prevTex.Get(), &srvDesc, &prevSrv))) {
            return 495 + stepIdx * 8;
        }

        const edpe::CameraProjection camPrev{{1,0,0,0, 0,1,0,0, 0,0,1,0}, 1.0f, 1.0f, kDepthB};
        edpe::CameraProjection camNow = camPrev;
        camNow.worldFromView[11] = relDz; // rel2.w = now.t_z - prev.t_z

        if (!pass.render(curSrv.Get(), camNow, camPrev, W, H,
                0.0f, 0.0f, 0.0f, 0.0f, false, prevSrv.Get(),
                /*preserveContextState=*/true, /*zeroTranslation=*/false,
                /*enableClassOutput=*/true, wmSrv.Get(), nullptr, nullptr, 0u,
                /*clampCockpit=*/true, /*enableReactiveOutput=*/true) ||
            !pass.outputTexture() || !pass.pixelClassTexture() || !pass.reactiveMaskTexture()) {
            return 496 + stepIdx * 8;
        }

        context->CopyResource(mvRb.Get(), pass.outputTexture());
        context->CopyResource(clsRb.Get(), pass.pixelClassTexture());
        context->CopyResource(reactRb.Get(), pass.reactiveMaskTexture());

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(mvRb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 497 + stepIdx * 8;
        struct MvSample { float x; float y; };
        auto sampleMv = [&](UINT x, UINT y) -> MvSample {
            const auto* row = reinterpret_cast<const std::uint16_t*>(
                static_cast<const std::uint8_t*>(mapped.pData) + y * mapped.RowPitch);
            return {
                DirectX::PackedVector::XMConvertHalfToFloat(row[x * 2u + 0u]),
                DirectX::PackedVector::XMConvertHalfToFloat(row[x * 2u + 1u])
            };
        };
        const MvSample mvC = sampleMv(cx, cy);
        const MvSample mvQ = sampleMv(qx, qy);
        context->Unmap(mvRb.Get(), 0);

        if (FAILED(context->Map(clsRb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 498 + stepIdx * 8;
        const std::uint8_t clsC = (static_cast<const std::uint8_t*>(mapped.pData) + cy * mapped.RowPitch)[cx];
        const std::uint8_t clsQ = (static_cast<const std::uint8_t*>(mapped.pData) + qy * mapped.RowPitch)[qx];
        context->Unmap(clsRb.Get(), 0);

        if (FAILED(context->Map(reactRb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 499 + stepIdx * 8;
        const float reactC = static_cast<float>(
            (static_cast<const std::uint8_t*>(mapped.pData) + cy * mapped.RowPitch)[cx]) / 255.0f;
        const float reactQ = static_cast<float>(
            (static_cast<const std::uint8_t*>(mapped.pData) + qy * mapped.RowPitch)[qx]) / 255.0f;
        context->Unmap(reactRb.Get(), 0);

        // Center pixel c=(W/2, H/2): pure Z translation must produce near-zero MV (catches rawPixel==(0,0) clobber).
        if (!(std::fabs(mvC.x) < 0.05f) || !(std::fabs(mvC.y) < 0.05f) ||
            clsC != static_cast<std::uint8_t>(edpe::MotionPixelClass::World) ||
            !(reactC < 0.01f)) {
            return 500 + stepIdx * 8;
        }

        // Quarter-screen pixel q=(W/4, H/4): must match analytical priorPixel - rawPixel (catches 2x MV bug).
        const double rawQx = static_cast<double>(qx) + 0.5;
        const double rawQy = static_cast<double>(qy) + 0.5;
        const double ndcQx = 2.0 * rawQx / static_cast<double>(W) - 1.0;
        const double ndcQy = 1.0 - 2.0 * rawQy / static_cast<double>(H);
        const double priorQx = (ndcQx * static_cast<double>(kWorldZ) / static_cast<double>(priorZ) + 1.0) * (0.5 * static_cast<double>(W));
        const double priorQy = (1.0 - ndcQy * static_cast<double>(kWorldZ) / static_cast<double>(priorZ)) * (0.5 * static_cast<double>(H));
        const float expQx = static_cast<float>(priorQx - rawQx);
        const float expQy = static_cast<float>(priorQy - rawQy);
        if (!(std::fabs(mvQ.x - expQx) < 0.05f) || !(std::fabs(mvQ.y - expQy) < 0.05f) ||
            clsQ != static_cast<std::uint8_t>(edpe::MotionPixelClass::World) ||
            !(reactQ < 0.01f)) {
            return 501 + stepIdx * 8;
        }
    }

    return 0;
}

int testPrecompiledDxbcValidationAndDiag(ID3D11Device* device, ID3D11DeviceContext* context, edpe::MotionPass& pass) {
    // 1. Verify precompiled mode matches build configuration + EDPE_MOTION_FORCE_RUNTIME_COMPILE escape hatch.
    wchar_t forceBuf[16]{};
    const DWORD forceLen = GetEnvironmentVariableW(L"EDPE_MOTION_FORCE_RUNTIME_COMPILE", forceBuf, 16);
    const bool forceRuntime = (forceLen == 1 && forceBuf[0] == L'1');
    const bool expectPrecompiled = edpe::MotionPass::hasPrecompiledShaders() && !forceRuntime;
    if (pass.isUsingPrecompiledShaders() != expectPrecompiled) {
        return 510;
    }

    // 2. Negative DXBC validation tests on production loader helper (must return false cleanly without crashing).
    ComPtr<ID3D11ComputeShader> badCs;
    if (edpe::createMotionComputeShaderFromDxbc(device, nullptr, 64u, L"null", badCs) || badCs) {
        return 511;
    }
    const std::array<unsigned char, 16> truncatedDxbc = {
        0x44, 0x58, 0x42, 0x43, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
    };
    if (edpe::createMotionComputeShaderFromDxbc(device, truncatedDxbc.data(), truncatedDxbc.size(), L"trunc", badCs) || badCs) {
        return 512;
    }
    std::array<unsigned char, 33> unalignedDxbc{};
    unalignedDxbc[0] = 0x44; unalignedDxbc[1] = 0x58; unalignedDxbc[2] = 0x42; unalignedDxbc[3] = 0x43;
    if (edpe::createMotionComputeShaderFromDxbc(device, unalignedDxbc.data(), unalignedDxbc.size(), L"unaligned", badCs) || badCs) {
        return 513;
    }
    std::array<unsigned char, 32> badMagicDxbc{};
    badMagicDxbc[0] = 'N'; badMagicDxbc[1] = 'O'; badMagicDxbc[2] = 'P'; badMagicDxbc[3] = 'E';
    if (edpe::createMotionComputeShaderFromDxbc(device, badMagicDxbc.data(), badMagicDxbc.size(), L"badmagic", badCs) || badCs) {
        return 514;
    }
    std::array<unsigned char, 32> corruptPayloadDxbc{};
    corruptPayloadDxbc[0] = 0x44; corruptPayloadDxbc[1] = 0x58; corruptPayloadDxbc[2] = 0x42; corruptPayloadDxbc[3] = 0x43;
    if (edpe::createMotionComputeShaderFromDxbc(device, corruptPayloadDxbc.data(), corruptPayloadDxbc.size(), L"corrupt", badCs) || badCs) {
        return 515;
    }

    // 3. Verify cs_diag (6th MotionPass shader variant) initializes and executes cleanly on WARP.
    constexpr UINT W = 16;
    constexpr UINT H = 16;
    constexpr float kDepthVal = 0.01f;
    D3D11_TEXTURE2D_DESC dDesc{};
    dDesc.Width = W;
    dDesc.Height = H;
    dDesc.MipLevels = dDesc.ArraySize = 1;
    dDesc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
    dDesc.SampleDesc.Count = 1;
    dDesc.Usage = D3D11_USAGE_DEFAULT;
    dDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    const std::uint64_t packed =
        static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(kDepthVal)) |
        (static_cast<std::uint64_t>(0x04u) << 32);
    std::vector<std::uint64_t> depthBuf(W * H, packed);
    D3D11_SUBRESOURCE_DATA initData{depthBuf.data(), W * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> dTex;
    ComPtr<ID3D11ShaderResourceView> dSrv;
    if (FAILED(device->CreateTexture2D(&dDesc, &initData, &dTex)) ||
        FAILED(device->CreateShaderResourceView(dTex.Get(), &srvDesc, &dSrv))) {
        return 516;
    }
    (void)context;
    const edpe::CameraProjection cam{{1,0,0,0, 0,1,0,0, 0,0,1,0}, 1.0f, 1.0f, 0.025f};
    if (!pass.render(dSrv.Get(), cam, cam, W, H,
            0.0f, 0.0f, 0.0f, 0.0f, false, dSrv.Get(),
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true)) {
        return 517;
    }
    float diagOut[16]{};
    if (!pass.runDiagSmokeTest(dSrv.Get(), dSrv.Get(), diagOut)) {
        return 518;
    }
    // diagOut[0]=sd_c, [1]=pd_c, [2]=mv_c.x, [3]=mv_c.y, [4]=cl_c
    if (!(std::fabs(diagOut[0] - kDepthVal) < 1e-5f) ||
        !(std::fabs(diagOut[1] - kDepthVal) < 1e-5f) ||
        !(std::fabs(diagOut[2]) < 0.05f) ||
        !(std::fabs(diagOut[3]) < 0.05f) ||
        !(std::fabs(diagOut[4] - static_cast<float>(edpe::MotionPixelClass::World)) < 0.01f)) {
        return 519;
    }

    return 0;
}

int testStationMotionDepthValidation(ID3D11Device* device, ID3D11DeviceContext* context, edpe::MotionPass& pass) {
    constexpr UINT W = 16;
    constexpr UINT H = 16;
    constexpr float kDepthFar = 0.0025f;  // z = 10.0m at depthB = 0.025
    constexpr float kDepthNear = 0.0050f; // z = 5.0m (2x depth step)

    D3D11_TEXTURE2D_DESC dDesc{};
    dDesc.Width = W;
    dDesc.Height = H;
    dDesc.MipLevels = dDesc.ArraySize = 1;
    dDesc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
    dDesc.SampleDesc.Count = 1;
    dDesc.Usage = D3D11_USAGE_DEFAULT;
    dDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SHADER_RESOURCE_VIEW_DESC dSrvDesc{};
    dSrvDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    dSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    dSrvDesc.Texture2D.MipLevels = 1;

    const auto packD = [](float d) {
        return static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(d)) |
               (static_cast<std::uint64_t>(0x05u) << 32);
    };

    // Depth step at x == 9: left [0..8] is kDepthFar (z=10m), right [9..15] is kDepthNear (z=5m).
    // Pixel (7, 8) sits at kDepthFar; a +3 px X shift lands at (10, 8) inside kDepthNear.
    std::array<std::uint64_t, W * H> curStep{};
    std::array<std::uint64_t, W * H> prevInvertedStep{};
    for (UINT y = 0; y < H; ++y) {
        for (UINT x = 0; x < W; ++x) {
            curStep[y * W + x] = packD(x < 9u ? kDepthFar : kDepthNear);
            prevInvertedStep[y * W + x] = packD(x >= 9u ? kDepthFar : kDepthNear);
        }
    }

    D3D11_SUBRESOURCE_DATA curInit{curStep.data(), W * sizeof(std::uint64_t), 0};
    D3D11_SUBRESOURCE_DATA prevInvInit{prevInvertedStep.data(), W * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> curTex, prevStationaryTex, prevRotatedTex;
    ComPtr<ID3D11ShaderResourceView> curSrv, prevStationarySrv, prevRotatedSrv;
    if (FAILED(device->CreateTexture2D(&dDesc, &curInit, &curTex)) ||
        FAILED(device->CreateTexture2D(&dDesc, &curInit, &prevStationaryTex)) ||
        FAILED(device->CreateTexture2D(&dDesc, &prevInvInit, &prevRotatedTex)) ||
        FAILED(device->CreateShaderResourceView(curTex.Get(), &dSrvDesc, &curSrv)) ||
        FAILED(device->CreateShaderResourceView(prevStationaryTex.Get(), &dSrvDesc, &prevStationarySrv)) ||
        FAILED(device->CreateShaderResourceView(prevRotatedTex.Get(), &dSrvDesc, &prevRotatedSrv))) {
        return 520;
    }

    D3D11_TEXTURE2D_DESC mvRbDesc{};
    mvRbDesc.Width = W;
    mvRbDesc.Height = H;
    mvRbDesc.MipLevels = mvRbDesc.ArraySize = 1;
    mvRbDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
    mvRbDesc.SampleDesc.Count = 1;
    mvRbDesc.Usage = D3D11_USAGE_STAGING;
    mvRbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    D3D11_TEXTURE2D_DESC clsRbDesc = mvRbDesc;
    clsRbDesc.Format = DXGI_FORMAT_R8_UINT;

    ComPtr<ID3D11Texture2D> mvRb, clsRb;
    if (FAILED(device->CreateTexture2D(&mvRbDesc, nullptr, &mvRb)) ||
        FAILED(device->CreateTexture2D(&clsRbDesc, nullptr, &clsRb))) {
        return 521;
    }

    auto makeRecordSrv = [&](float isStationTag, ComPtr<ID3D11Buffer>& outBuf,
                             ComPtr<ID3D11ShaderResourceView>& outSrv) -> bool {
        // View-space +3.75m X shift at z=10m on 16x16 (scaleX=1.0) => +3.0 px MV.
        edpe::CelestialRecord rec{};
        rec.relRow0[3] = 3.75f;
        rec.box[0] = 0.0f;
        rec.box[1] = 0.0f;
        rec.box[2] = static_cast<float>(W);
        rec.box[3] = static_cast<float>(H);
        rec.span[0] = 0.0001f;
        rec.span[1] = 0.1f;
        rec.span[2] = 0.0f;
        rec.span[3] = 100.0f;
        rec.center[0] = 0.5f * static_cast<float>(W);
        rec.center[1] = 0.5f * static_cast<float>(H);
        rec.center[2] = 1.0f;
        rec.center[3] = isStationTag;

        D3D11_BUFFER_DESC bDesc{};
        bDesc.ByteWidth = sizeof(edpe::CelestialRecord);
        bDesc.Usage = D3D11_USAGE_DEFAULT;
        bDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bDesc.StructureByteStride = sizeof(edpe::CelestialRecord);
        D3D11_SUBRESOURCE_DATA bInit{&rec, 0, 0};

        D3D11_SHADER_RESOURCE_VIEW_DESC sDesc{};
        sDesc.Format = DXGI_FORMAT_UNKNOWN;
        sDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sDesc.Buffer.FirstElement = 0;
        sDesc.Buffer.NumElements = 1;

        return SUCCEEDED(device->CreateBuffer(&bDesc, &bInit, &outBuf)) &&
               SUCCEEDED(device->CreateShaderResourceView(outBuf.Get(), &sDesc, &outSrv));
    };

    ComPtr<ID3D11Buffer> stationBuf, planetBuf;
    ComPtr<ID3D11ShaderResourceView> stationSrv, planetSrv;
    if (!makeRecordSrv(1.0f, stationBuf, stationSrv) ||
        !makeRecordSrv(0.0f, planetBuf, planetSrv)) {
        return 522;
    }

    auto readPixel = [&](UINT px, UINT py, float& outMvX, float& outMvY, std::uint8_t& outCls) -> bool {
        context->CopyResource(mvRb.Get(), pass.outputTexture());
        context->CopyResource(clsRb.Get(), pass.pixelClassTexture());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(mvRb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
        const auto* mvRow = reinterpret_cast<const std::uint16_t*>(
            static_cast<const std::uint8_t*>(mapped.pData) + py * mapped.RowPitch);
        outMvX = DirectX::PackedVector::XMConvertHalfToFloat(mvRow[px * 2 + 0]);
        outMvY = DirectX::PackedVector::XMConvertHalfToFloat(mvRow[px * 2 + 1]);
        context->Unmap(mvRb.Get(), 0);

        if (FAILED(context->Map(clsRb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
        outCls = (static_cast<const std::uint8_t*>(mapped.pData) + py * mapped.RowPitch)[px];
        context->Unmap(clsRb.Get(), 0);
        return true;
    };

    const edpe::CameraProjection cam{{1,0,0,0, 0,1,0,0, 0,0,1,0}, 1.0f, 1.0f, 0.025f};
    float mvX = 0.0f, mvY = 0.0f;
    std::uint8_t cls = 0u;

    // Case A: Stationary deck + bogus +3 px StationMotion (center.w == 1.0) -> rejected by
    // prevSceneDepth validation; falls back to worldMv == (0, 0) and kClassWorld.
    if (!pass.render(curSrv.Get(), cam, cam, W, H,
            0.0f, 0.0f, 0.0f, 0.0f, false, prevStationarySrv.Get(),
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, nullptr, nullptr, stationSrv.Get(), 1u,
            /*clampCockpit=*/false, /*enableReactiveOutput=*/false) ||
        !pass.outputTexture() || !pass.pixelClassTexture()) {
        return 523;
    }
    if (!readPixel(7u, 8u, mvX, mvY, cls)) return 524;
    if (std::fabs(mvX) > 0.05f || std::fabs(mvY) > 0.05f ||
        cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::World)) {
        return 525;
    }

    // Case B: Real rotating station (prevSceneDepth matches StationMotion +3 px shift,
    // while worldMv mismatches) -> accepted as kClassCelestial with mv == (+3, 0).
    if (!pass.render(curSrv.Get(), cam, cam, W, H,
            0.0f, 0.0f, 0.0f, 0.0f, false, prevRotatedSrv.Get(),
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, nullptr, nullptr, stationSrv.Get(), 1u,
            /*clampCockpit=*/false, /*enableReactiveOutput=*/false)) {
        return 526;
    }
    if (!readPixel(7u, 8u, mvX, mvY, cls)) return 527;
    if (std::fabs(mvX - 3.0f) > 0.05f || std::fabs(mvY) > 0.05f ||
        cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Celestial)) {
        return 528;
    }

    // Case C: Supercruise planet (center.w == 0.0) bypasses StationMotion depth gate unchanged.
    if (!pass.render(curSrv.Get(), cam, cam, W, H,
            0.0f, 0.0f, 0.0f, 0.0f, false, prevStationarySrv.Get(),
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, nullptr, nullptr, planetSrv.Get(), 1u,
            /*clampCockpit=*/false, /*enableReactiveOutput=*/false)) {
        return 529;
    }
    if (!readPixel(7u, 8u, mvX, mvY, cls)) return 530;
    if (std::fabs(mvX - 3.0f) > 0.05f || std::fabs(mvY) > 0.05f ||
        cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Celestial)) {
        return 531;
    }

    // Case D: prevDepth == nullptr (hasPrevDepth == false) must not reject valid StationMotion.
    if (!pass.render(curSrv.Get(), cam, cam, W, H,
            0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, nullptr, nullptr, stationSrv.Get(), 1u,
            /*clampCockpit=*/false, /*enableReactiveOutput=*/false)) {
        return 532;
    }
    if (!readPixel(7u, 8u, mvX, mvY, cls)) return 533;
    if (std::fabs(mvX - 3.0f) > 0.05f || std::fabs(mvY) > 0.05f ||
        cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Celestial)) {
        return 534;
    }

    // Case E: Disoccluded edge (!stationMatches && !worldMatches) -> must NOT accept bogus
    // StationMotion; falls back to worldMv == (0, 0) and kClassDisoccluded.
    std::array<std::uint64_t, W * H> prevAllNear{};
    for (auto& cell : prevAllNear) cell = packD(kDepthNear);
    D3D11_SUBRESOURCE_DATA prevNearInit{prevAllNear.data(), W * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> prevNearTex;
    ComPtr<ID3D11ShaderResourceView> prevNearSrv;
    if (FAILED(device->CreateTexture2D(&dDesc, &prevNearInit, &prevNearTex)) ||
        FAILED(device->CreateShaderResourceView(prevNearTex.Get(), &dSrvDesc, &prevNearSrv))) {
        return 535;
    }
    if (!pass.render(curSrv.Get(), cam, cam, W, H,
            0.0f, 0.0f, 0.0f, 0.0f, false, prevNearSrv.Get(),
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, nullptr, nullptr, stationSrv.Get(), 1u,
            /*clampCockpit=*/false, /*enableReactiveOutput=*/false)) {
        return 536;
    }
    if (!readPixel(7u, 8u, mvX, mvY, cls)) return 537;
    if (std::fabs(mvX) > 0.05f || std::fabs(mvY) > 0.05f ||
        cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Disoccluded)) {
        return 538;
    }

    // Case F: Flat rotating station face where both stationMatches and worldMatches succeed with
    // equal zero error -> prefer the CPU-confirmed rigid station solver (kClassCelestial, mv == +3).
    std::array<std::uint64_t, W * H> flatFar{};
    for (auto& cell : flatFar) cell = packD(kDepthFar);
    D3D11_SUBRESOURCE_DATA flatInit{flatFar.data(), W * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> flatTex;
    ComPtr<ID3D11ShaderResourceView> flatSrv;
    if (FAILED(device->CreateTexture2D(&dDesc, &flatInit, &flatTex)) ||
        FAILED(device->CreateShaderResourceView(flatTex.Get(), &dSrvDesc, &flatSrv))) {
        return 539;
    }
    if (!pass.render(flatSrv.Get(), cam, cam, W, H,
            0.0f, 0.0f, 0.0f, 0.0f, false, flatSrv.Get(),
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, nullptr, nullptr, stationSrv.Get(), 1u,
            /*clampCockpit=*/false, /*enableReactiveOutput=*/false)) {
        return 540;
    }
    if (!readPixel(7u, 8u, mvX, mvY, cls)) return 541;
    if (std::fabs(mvX - 3.0f) > 0.05f || std::fabs(mvY) > 0.05f ||
        cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Celestial)) {
        return 542;
    }

    // Case G: Non-rotating sloped surface inside station AABB/depth span where worldMatches
    // has zero error and stationMatches has a non-trivial mismatch (0.4% > 0.2% tie floor,
    // still inside 1% prevDepthMatchesEx tolerance) -> StationMotion must yield to kClassWorld.
    std::array<std::uint64_t, W * H> prevSlope{};
    for (UINT y = 0; y < H; ++y) {
        for (UINT x = 0; x < W; ++x) {
            prevSlope[y * W + x] = packD(x < 9u ? kDepthFar : (kDepthFar * 1.004f));
        }
    }
    D3D11_SUBRESOURCE_DATA prevSlopeInit{prevSlope.data(), W * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> prevSlopeTex;
    ComPtr<ID3D11ShaderResourceView> prevSlopeSrv;
    if (FAILED(device->CreateTexture2D(&dDesc, &prevSlopeInit, &prevSlopeTex)) ||
        FAILED(device->CreateShaderResourceView(prevSlopeTex.Get(), &dSrvDesc, &prevSlopeSrv))) {
        return 543;
    }
    if (!pass.render(curSrv.Get(), cam, cam, W, H,
            0.0f, 0.0f, 0.0f, 0.0f, false, prevSlopeSrv.Get(),
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, nullptr, nullptr, stationSrv.Get(), 1u,
            /*clampCockpit=*/false, /*enableReactiveOutput=*/false)) {
        return 544;
    }
    if (!readPixel(7u, 8u, mvX, mvY, cls)) return 545;
    if (std::fabs(mvX) > 0.05f || std::fabs(mvY) > 0.05f ||
        cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::World)) {
        return 546;
    }

    // Case H & I: Rotating station with t33+t38 npcWm (w == 2.0):
    //   Case H: Rigidly co-rotating station interior window (npcWm == (+3, 0) ~= stationMv)
    //           stays kClassCelestial with mv == (+3, 0).
    //   Case I: Independently flying NPC ship (npcWm == (-2, +1), |diff| > 1.5 px)
    //           yields out of StationMotion into kClassWeapon with mv == (-2, +1).
    {
        auto half = [](float v) -> std::uint16_t {
            return DirectX::PackedVector::XMConvertFloatToHalf(v);
        };
        D3D11_TEXTURE2D_DESC wmDesc{W, H, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0},
            D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
        std::vector<std::uint16_t> wmData(W * H * 4u, 0u);
        auto setNpcWm = [&](UINT x, UINT y, float nx, float ny) {
            const size_t idx = (y * W + x) * 4u;
            wmData[idx + 0] = half(nx);
            wmData[idx + 1] = half(ny);
            wmData[idx + 2] = half(kDepthFar);
            wmData[idx + 3] = half(2.0f);
        };
        setNpcWm(7u, 8u, 3.0f, 0.0f);   // Case H: matches stationMv (+3, 0)
        setNpcWm(6u, 8u, -2.0f, 1.0f);  // Case I: differs from stationMv (+3, 0)
        D3D11_SUBRESOURCE_DATA wmInit{wmData.data(), W * 4u * sizeof(std::uint16_t), 0};
        ComPtr<ID3D11Texture2D> wmTex;
        ComPtr<ID3D11ShaderResourceView> wmSrv;
        if (FAILED(device->CreateTexture2D(&wmDesc, &wmInit, &wmTex)) ||
            FAILED(device->CreateShaderResourceView(wmTex.Get(), nullptr, &wmSrv))) {
            return 547;
        }
        if (!pass.render(curSrv.Get(), cam, cam, W, H,
                0.0f, 0.0f, 0.0f, 0.0f, false, prevRotatedSrv.Get(),
                /*preserveContextState=*/true, /*zeroTranslation=*/false,
                /*enableClassOutput=*/true, wmSrv.Get(), nullptr, stationSrv.Get(), 1u,
                /*clampCockpit=*/false, /*enableReactiveOutput=*/false)) {
            return 548;
        }
        if (!readPixel(7u, 8u, mvX, mvY, cls)) return 549;
        if (std::fabs(mvX - 3.0f) > 0.05f || std::fabs(mvY) > 0.05f ||
            cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Celestial)) {
            return 550;
        }
        if (!readPixel(6u, 8u, mvX, mvY, cls)) return 551;
        if (std::fabs(mvX - (-2.0f)) > 0.05f || std::fabs(mvY - 1.0f) > 0.05f ||
            cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Weapon)) {
            return 552;
        }
    }

    return 0;
}

int testShipInnerCowlClamp(ID3D11Device* device, ID3D11DeviceContext* context, edpe::MotionPass& pass) {
    // Un-stenciled ship cowl pixel at z = 1.8m (1.5 < z < 2.2) on a flat slope where worldMatches == true:
    // - inSrv=false (in ship): innerCockpitZ = 2.2 -> cockpit neighbor motion overrides worldMv -> Weapon / CockpitStatic.
    // - inSrv=true  (in SRV):  innerCockpitZ = 1.5 -> flat worldMatches == true keeps World.
    constexpr UINT W = 16, H = 16;
    constexpr float kDepthB = 0.025f;
    constexpr float kCowlZ = 1.8f;
    constexpr float kCowlDepth = kDepthB / kCowlZ;

    auto packDs = [](float d, std::uint32_t st) -> std::uint64_t {
        return static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(d)) |
               (static_cast<std::uint64_t>(st) << 32);
    };
    auto half = [](float v) -> std::uint16_t {
        return DirectX::PackedVector::XMConvertFloatToHalf(v);
    };

    std::array<std::uint64_t, W * H> curDepth{};
    curDepth.fill(packDs(kCowlDepth, 0x80u)); // Neighbor cockpit pixels carry 0x80 stencil
    curDepth[8u * W + 8u] = packDs(kCowlDepth, 0x00u); // Un-stenciled cowl pixel at (8, 8)
    D3D11_TEXTURE2D_DESC dDesc{W, H, 1, 1, DXGI_FORMAT_R32G8X24_TYPELESS, {1, 0},
        D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    D3D11_SUBRESOURCE_DATA curInit{curDepth.data(), W * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> curTex;
    ComPtr<ID3D11ShaderResourceView> curSrv;
    if (FAILED(device->CreateTexture2D(&dDesc, &curInit, &curTex)) ||
        FAILED(device->CreateShaderResourceView(curTex.Get(), &srvDesc, &curSrv))) {
        return 560;
    }

    D3D11_TEXTURE2D_DESC wmDesc{W, H, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0},
        D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    auto makeWmSrv = [&](float mvx, float mvy, ComPtr<ID3D11ShaderResourceView>& outSrv) -> bool {
        std::vector<std::uint16_t> wmData(W * H * 4u, 0u);
        for (UINT y = 0; y < H; ++y) {
            for (UINT x = 0; x < W; ++x) {
                if (x == 8u && y == 8u) continue; // No direct wm on cowl pixel
                const size_t idx = (y * W + x) * 4u;
                wmData[idx + 0] = half(mvx);
                wmData[idx + 1] = half(mvy);
                wmData[idx + 2] = half(kCowlDepth);
                wmData[idx + 3] = half(1.0f);
            }
        }
        D3D11_SUBRESOURCE_DATA init{wmData.data(), W * 4u * sizeof(std::uint16_t), 0};
        ComPtr<ID3D11Texture2D> tex;
        return SUCCEEDED(device->CreateTexture2D(&wmDesc, &init, &tex)) &&
               SUCCEEDED(device->CreateShaderResourceView(tex.Get(), nullptr, &outSrv));
    };

    ComPtr<ID3D11ShaderResourceView> wmMovingSrv, wmStaticSrv;
    if (!makeWmSrv(1.25f, -0.5f, wmMovingSrv) || !makeWmSrv(0.0f, 0.0f, wmStaticSrv)) {
        return 561;
    }

    D3D11_TEXTURE2D_DESC mvRbDesc{W, H, 1, 1, DXGI_FORMAT_R16G16_FLOAT, {1, 0},
        D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
    D3D11_TEXTURE2D_DESC clsRbDesc = mvRbDesc;
    clsRbDesc.Format = DXGI_FORMAT_R8_UINT;
    ComPtr<ID3D11Texture2D> mvRb, clsRb;
    if (FAILED(device->CreateTexture2D(&mvRbDesc, nullptr, &mvRb)) ||
        FAILED(device->CreateTexture2D(&clsRbDesc, nullptr, &clsRb))) {
        return 562;
    }

    const edpe::CameraProjection camPrev{{1,0,0,0, 0,1,0,0, 0,0,1,0}, 1.0f, 1.0f, kDepthB};
    edpe::CameraProjection camNow = camPrev;
    camNow.worldFromView[3] = 0.25f; // Produces non-zero worldMv while flat curSrv gives worldMatches == true

    auto readCowl = [&](float& outMx, float& outMy, std::uint8_t& outCls) -> bool {
        context->CopyResource(mvRb.Get(), pass.outputTexture());
        context->CopyResource(clsRb.Get(), pass.pixelClassTexture());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(context->Map(mvRb.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
        const auto* r = reinterpret_cast<const std::uint16_t*>(
            static_cast<const std::uint8_t*>(m.pData) + 8u * m.RowPitch);
        outMx = DirectX::PackedVector::XMConvertHalfToFloat(r[8u * 2u + 0u]);
        outMy = DirectX::PackedVector::XMConvertHalfToFloat(r[8u * 2u + 1u]);
        context->Unmap(mvRb.Get(), 0);
        if (FAILED(context->Map(clsRb.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
        outCls = (static_cast<const std::uint8_t*>(m.pData) + 8u * m.RowPitch)[8u];
        context->Unmap(clsRb.Get(), 0);
        return true;
    };

    float mx = 0.0f, my = 0.0f;
    std::uint8_t cls = 0u;

    // 1. Ship moving cockpit (inSrv=false): un-stenciled cowl at z=1.8m gets shipMv -> kClassWeapon.
    if (!pass.render(curSrv.Get(), camNow, camPrev, W, H,
            0.0f, 0.0f, 0.0f, 0.0f, false, curSrv.Get(),
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, wmMovingSrv.Get(), nullptr, nullptr, 0u,
            /*clampCockpit=*/true, /*enableReactiveOutput=*/false, /*inSrv=*/false)) {
        return 563;
    }
    if (!readCowl(mx, my, cls)) return 564;
    if (std::fabs(mx - 1.25f) > 0.05f || std::fabs(my - (-0.5f)) > 0.05f ||
        cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Weapon)) {
        return 565;
    }

    // 2. Ship static cockpit (inSrv=false): un-stenciled cowl at z=1.8m gets (0,0) -> kClassCockpitStatic.
    if (!pass.render(curSrv.Get(), camNow, camPrev, W, H,
            0.0f, 0.0f, 0.0f, 0.0f, false, curSrv.Get(),
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, wmStaticSrv.Get(), nullptr, nullptr, 0u,
            /*clampCockpit=*/true, /*enableReactiveOutput=*/false, /*inSrv=*/false)) {
        return 566;
    }
    if (!readCowl(mx, my, cls)) return 567;
    if (std::fabs(mx) > 0.05f || std::fabs(my) > 0.05f ||
        cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::CockpitStatic)) {
        return 568;
    }

    // 3. SRV (inSrv=true): innerCockpitZ remains 1.5m, so flat worldMatches == true at z=1.8m stays kClassWorld.
    if (!pass.render(curSrv.Get(), camNow, camPrev, W, H,
            0.0f, 0.0f, 0.0f, 0.0f, false, curSrv.Get(),
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, wmMovingSrv.Get(), nullptr, nullptr, 0u,
            /*clampCockpit=*/true, /*enableReactiveOutput=*/false, /*inSrv=*/true)) {
        return 569;
    }
    if (!readCowl(mx, my, cls)) return 570;
    if (cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::World)) {
        return 571;
    }

    // 4. World hangar wall at z = 15.0m (un-stenciled, z >= innerCockpitZ) where worldMatches == true
    // has a small 0.3% depth quantization residual (within 1% tol) while prevDepth at rawPixel and
    // rawPixel + shipMv matches exactly (err == 0). Both Headlook (wmMovingSrv) and elevator/static
    // cockpit (wmStaticSrv) must preserve kClassWorld with worldMv (+3, 0), never leaking Weapon
    // or CockpitStatic patches onto world hangar walls.
    {
        constexpr float kWallZ = 15.0f;
        constexpr float kWallDepth = kDepthB / kWallZ;
        std::array<std::uint64_t, W * H> wallCurDepth = curDepth;
        wallCurDepth[8u * W + 8u] = packDs(kWallDepth, 0x00u);
        std::array<std::uint64_t, W * H> wallPrevDepth{};
        for (UINT y = 0; y < H; ++y) {
            for (UINT x = 0; x < W; ++x) {
                const float d = (x < 11u) ? kWallDepth : (kWallDepth * 1.003f);
                wallPrevDepth[y * W + x] = packDs(d, 0x00u);
            }
        }
        D3D11_SUBRESOURCE_DATA wallCurInit{wallCurDepth.data(), W * sizeof(std::uint64_t), 0};
        D3D11_SUBRESOURCE_DATA wallPrevInit{wallPrevDepth.data(), W * sizeof(std::uint64_t), 0};
        ComPtr<ID3D11Texture2D> wallCurTex, wallPrevTex;
        ComPtr<ID3D11ShaderResourceView> wallCurSrv, wallPrevSrv;
        if (FAILED(device->CreateTexture2D(&dDesc, &wallCurInit, &wallCurTex)) ||
            FAILED(device->CreateShaderResourceView(wallCurTex.Get(), &srvDesc, &wallCurSrv)) ||
            FAILED(device->CreateTexture2D(&dDesc, &wallPrevInit, &wallPrevTex)) ||
            FAILED(device->CreateShaderResourceView(wallPrevTex.Get(), &srvDesc, &wallPrevSrv))) {
            return 572;
        }
        edpe::CameraProjection camWallNow = camPrev;
        camWallNow.worldFromView[3] = 5.625f; // At z=15m, scaleX=1, W=16: priorPixel = (11.5, 8.5), worldMv = (+3.0, 0.0)

        for (int variant = 0; variant < 2; ++variant) {
            ID3D11ShaderResourceView* wmVariant = (variant == 0) ? wmMovingSrv.Get() : wmStaticSrv.Get();
            if (!pass.render(wallCurSrv.Get(), camWallNow, camPrev, W, H,
                    0.0f, 0.0f, 0.0f, 0.0f, false, wallPrevSrv.Get(),
                    /*preserveContextState=*/true, /*zeroTranslation=*/false,
                    /*enableClassOutput=*/true, wmVariant, nullptr, nullptr, 0u,
                    /*clampCockpit=*/true, /*enableReactiveOutput=*/false, /*inSrv=*/false)) {
                return 573 + variant * 4;
            }
            if (!readCowl(mx, my, cls)) return 574 + variant * 4;
            if (std::fabs(mx - 3.0f) > 0.05f || std::fabs(my) > 0.05f ||
                cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::World)) {
                return 575 + variant * 4;
            }
        }
    }

    return 0;
}

int testExteriorShipHullCapture(ID3D11Device* device, ID3D11DeviceContext* context, edpe::MotionPass& pass) {
    // Exterior player ship hull/nose (clampCockpit=true, inSrv=false, z=12.0m >= cockpitSkinnedMaxZ()).
    constexpr UINT W = 64, H = 64;
    constexpr float kDepthB = 0.025f;
    constexpr float kHullZ = 12.0f;
    constexpr float kHullDepth = kDepthB / kHullZ;
    constexpr UINT kPx = 16, kPy = 16;

    auto packDs = [](float d, std::uint32_t st) -> std::uint64_t {
        return static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(d)) |
               (static_cast<std::uint64_t>(st) << 32);
    };
    auto half = [](float v) -> std::uint16_t {
        return DirectX::PackedVector::XMConvertFloatToHalf(v);
    };

    D3D11_TEXTURE2D_DESC dDesc{W, H, 1, 1, DXGI_FORMAT_R32G8X24_TYPELESS, {1, 0},
        D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    D3D11_SHADER_RESOURCE_VIEW_DESC dSrvDesc{};
    dSrvDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    dSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    dSrvDesc.Texture2D.MipLevels = 1;

    D3D11_TEXTURE2D_DESC wmDesc{W, H, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0},
        D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};

    D3D11_TEXTURE2D_DESC mvRbDesc{W, H, 1, 1, DXGI_FORMAT_R16G16_FLOAT, {1, 0},
        D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
    D3D11_TEXTURE2D_DESC clsRbDesc = mvRbDesc;
    clsRbDesc.Format = DXGI_FORMAT_R8_UINT;
    ComPtr<ID3D11Texture2D> mvRb, clsRb;
    if (FAILED(device->CreateTexture2D(&mvRbDesc, nullptr, &mvRb)) ||
        FAILED(device->CreateTexture2D(&clsRbDesc, nullptr, &clsRb))) {
        return 700;
    }

    auto makeDepthSrv = [&](const std::vector<std::uint64_t>& data, ComPtr<ID3D11ShaderResourceView>& outSrv) -> bool {
        D3D11_SUBRESOURCE_DATA init{data.data(), W * sizeof(std::uint64_t), 0};
        ComPtr<ID3D11Texture2D> tex;
        return SUCCEEDED(device->CreateTexture2D(&dDesc, &init, &tex)) &&
               SUCCEEDED(device->CreateShaderResourceView(tex.Get(), &dSrvDesc, &outSrv));
    };
    auto makeWmSrv = [&](const std::vector<std::uint16_t>& data, ComPtr<ID3D11ShaderResourceView>& outSrv) -> bool {
        D3D11_SUBRESOURCE_DATA init{data.data(), W * 4u * sizeof(std::uint16_t), 0};
        ComPtr<ID3D11Texture2D> tex;
        return SUCCEEDED(device->CreateTexture2D(&wmDesc, &init, &tex)) &&
               SUCCEEDED(device->CreateShaderResourceView(tex.Get(), nullptr, &outSrv));
    };
    auto readPx = [&](UINT x, UINT y, float& outMx, float& outMy, std::uint8_t& outCls) -> bool {
        context->CopyResource(mvRb.Get(), pass.outputTexture());
        context->CopyResource(clsRb.Get(), pass.pixelClassTexture());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(context->Map(mvRb.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
        const auto* r = reinterpret_cast<const std::uint16_t*>(
            static_cast<const std::uint8_t*>(m.pData) + y * m.RowPitch);
        outMx = DirectX::PackedVector::XMConvertHalfToFloat(r[x * 2u + 0u]);
        outMy = DirectX::PackedVector::XMConvertHalfToFloat(r[x * 2u + 1u]);
        context->Unmap(mvRb.Get(), 0);
        if (FAILED(context->Map(clsRb.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
        outCls = (static_cast<const std::uint8_t*>(m.pData) + y * m.RowPitch)[x];
        context->Unmap(clsRb.Get(), 0);
        return true;
    };

    const edpe::CameraProjection camPrev{{1,0,0,0, 0,1,0,0, 0,0,1,0}, 1.0f, 1.0f, kDepthB};
    float mx = 0.0f, my = 0.0f;
    std::uint8_t cls = 0u;

    // Common current depth: exterior 0x80 hull at z=12m across scene, close cockpit seed at (17, 16).
    std::vector<std::uint64_t> curDepth(W * H, packDs(kHullDepth, 0x80u));
    curDepth[16u * W + 17u] = packDs(kDepthB / 2.0f, 0x80u);
    ComPtr<ID3D11ShaderResourceView> curSrv;
    if (!makeDepthSrv(curDepth, curSrv)) return 701;

    // Test A1: wm.w == 1.0 on exterior 0x80 nose (z=12m) with worldMatches == true and worldMv != wm.
    // worldMv = (+4.0, 0.0), wm = (0.5, 0.0) -> must keep wm (0.5, 0.0) and kClassWeapon.
    {
        edpe::CameraProjection camNow = camPrev;
        camNow.worldFromView[3] = 1.5f; // at z=12m, W=64, scaleX=1 -> worldMv.x = +4.0 px
        std::vector<std::uint64_t> prevDepth(W * H, packDs(kHullDepth, 0x80u));
        std::vector<std::uint16_t> wmData(W * H * 4u, 0u);
        const size_t idx = (kPy * W + kPx) * 4u;
        wmData[idx + 0] = half(0.5f);
        wmData[idx + 1] = half(0.0f);
        wmData[idx + 2] = half(kHullDepth);
        wmData[idx + 3] = half(1.0f);
        ComPtr<ID3D11ShaderResourceView> prevSrv, wmSrv;
        if (!makeDepthSrv(prevDepth, prevSrv) || !makeWmSrv(wmData, wmSrv)) return 702;
        if (!pass.render(curSrv.Get(), camNow, camPrev, W, H, 0, 0, 0, 0, false, prevSrv.Get(),
                true, false, true, wmSrv.Get(), nullptr, nullptr, 0u, true, false, false)) {
            return 703;
        }
        if (!readPx(kPx, kPy, mx, my, cls)) return 704;
        if (std::fabs(mx - 0.5f) > 0.05f || std::fabs(my) > 0.05f ||
            cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Weapon)) {
            return 705;
        }

        // Test A2: Static 0x80 hangar wall where wm.xy == worldMv == (+4.0, 0.0) must stay kClassWorld.
        wmData[idx + 0] = half(4.0f);
        ComPtr<ID3D11ShaderResourceView> wmStaticWorldSrv;
        if (!makeWmSrv(wmData, wmStaticWorldSrv)) return 706;
        if (!pass.render(curSrv.Get(), camNow, camPrev, W, H, 0, 0, 0, 0, false, prevSrv.Get(),
                true, false, true, wmStaticWorldSrv.Get(), nullptr, nullptr, 0u, true, false, false)) {
            return 707;
        }
        if (!readPx(kPx, kPy, mx, my, cls)) return 708;
        if (std::fabs(mx - 4.0f) > 0.05f || std::fabs(my) > 0.05f ||
            cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::World)) {
            return 709;
        }
    }

    // Test B1: wm.w == 2.0 exterior ship hull (z=12m) with forward flight (tz = +2.0m -> prior.z = 14m)
    // where worldMatches == true against expectedPriorDepth (kDepthB / 14m), while prevSceneDepth at
    // rawPixel + npcWm matches curDepthInPrevScale (kDepthB / 12m), NOT expectedPriorDepth.
    {
        edpe::CameraProjection camNow = camPrev;
        camNow.worldFromView[3] = 3.0f;  // lateral + forward shift so worldMv != npcWm
        camNow.worldFromView[11] = 2.0f; // prior.z = 14.0m
        const float expectedPriorDepth = kDepthB / 14.0f;
        std::vector<std::uint64_t> prevDepth(W * H, packDs(expectedPriorDepth, 0x00u));
        prevDepth[kPy * W + kPx] = packDs(kHullDepth, 0x80u);
        prevDepth[kPy * W + (kPx + 1u)] = packDs(kHullDepth, 0x80u);
        std::vector<std::uint16_t> wmData(W * H * 4u, 0u);
        const size_t idx = (kPy * W + kPx) * 4u;
        wmData[idx + 0] = half(0.5f);
        wmData[idx + 1] = half(0.0f);
        wmData[idx + 2] = half(kHullDepth);
        wmData[idx + 3] = half(2.0f);
        ComPtr<ID3D11ShaderResourceView> prevSrv, wmSrv;
        if (!makeDepthSrv(prevDepth, prevSrv) || !makeWmSrv(wmData, wmSrv)) return 710;
        if (!pass.render(curSrv.Get(), camNow, camPrev, W, H, 0, 0, 0, 0, false, prevSrv.Get(),
                true, false, true, wmSrv.Get(), nullptr, nullptr, 0u, true, false, false)) {
            return 711;
        }
        if (!readPx(kPx, kPy, mx, my, cls)) return 712;
        if (std::fabs(mx - 0.5f) > 0.05f || std::fabs(my) > 0.05f ||
            cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Weapon)) {
            return 713;
        }
    }

    // Test B2: wm.w == 2.0 fast flight (|worldMv| = 40 px > maxNpcRelPx = 32 px), !worldMatches,
    // prevSceneDepth matches curDepthInPrevScale at rawPixel + npcWm -> accepted as kClassWeapon.
    {
        edpe::CameraProjection camNow = camPrev;
        camNow.worldFromView[3] = 15.0f; // worldMv.x = +40.0 px (in-bounds on 64x64)
        std::vector<std::uint64_t> prevDepth(W * H, packDs(kDepthB / 500.0f, 0x00u));
        prevDepth[kPy * W + kPx] = packDs(kHullDepth, 0x80u);
        prevDepth[kPy * W + (kPx + 1u)] = packDs(kHullDepth, 0x80u);
        std::vector<std::uint16_t> wmData(W * H * 4u, 0u);
        const size_t idx = (kPy * W + kPx) * 4u;
        wmData[idx + 0] = half(0.5f);
        wmData[idx + 1] = half(0.0f);
        wmData[idx + 2] = half(kHullDepth);
        wmData[idx + 3] = half(2.0f);
        ComPtr<ID3D11ShaderResourceView> prevSrv, wmSrv;
        if (!makeDepthSrv(prevDepth, prevSrv) || !makeWmSrv(wmData, wmSrv)) return 714;
        if (!pass.render(curSrv.Get(), camNow, camPrev, W, H, 0, 0, 0, 0, false, prevSrv.Get(),
                true, false, true, wmSrv.Get(), nullptr, nullptr, 0u, true, false, false)) {
            return 715;
        }
        if (!readPx(kPx, kPy, mx, my, cls)) return 716;
        if (std::fabs(mx - 0.5f) > 0.05f || std::fabs(my) > 0.05f ||
            cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Weapon)) {
            return 717;
        }
    }

    // Test C1: Grazing 0x80 hull edge (wm.w == 1.0, !worldMatches) with 2.0% depth-edge mismatch
    // (fails strict 1% prevDepthMatches, passes 2.5% 3x3 fallback).
    {
        edpe::CameraProjection camNow = camPrev;
        camNow.worldFromView[3] = 3.0f; // worldMv.x = +8.0 px
        std::vector<std::uint64_t> prevDepth(W * H, packDs(kDepthB / 500.0f, 0x00u));
        prevDepth[kPy * W + (kPx + 1u)] = packDs(kHullDepth * 1.02f, 0x80u);
        std::vector<std::uint16_t> wmData(W * H * 4u, 0u);
        const size_t idx = (kPy * W + kPx) * 4u;
        wmData[idx + 0] = half(0.5f);
        wmData[idx + 1] = half(0.0f);
        wmData[idx + 2] = half(kHullDepth);
        wmData[idx + 3] = half(1.0f);
        ComPtr<ID3D11ShaderResourceView> prevSrv, wmSrv;
        if (!makeDepthSrv(prevDepth, prevSrv) || !makeWmSrv(wmData, wmSrv)) return 718;
        if (!pass.render(curSrv.Get(), camNow, camPrev, W, H, 0, 0, 0, 0, false, prevSrv.Get(),
                true, false, true, wmSrv.Get(), nullptr, nullptr, 0u, true, false, false)) {
            return 719;
        }
        if (!readPx(kPx, kPy, mx, my, cls)) return 720;
        if (std::fabs(mx - 0.5f) > 0.05f || std::fabs(my) > 0.05f ||
            cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Weapon)) {
            return 721;
        }
    }

    // Test C2: Grazing 0x80 hull edge (wm.w == 1.0, !worldMatches) with huge depth mismatch,
    // rescued via cockpit tile neighbor agreement (close cockpit pixel at (17, 16), z=2.0m).
    {
        edpe::CameraProjection camNow = camPrev;
        camNow.worldFromView[3] = 3.0f;
        std::vector<std::uint64_t> prevDepth(W * H, packDs(kDepthB / 500.0f, 0x00u));
        std::vector<std::uint16_t> wmData(W * H * 4u, 0u);
        const size_t idx = (kPy * W + kPx) * 4u;
        wmData[idx + 0] = half(0.5f);
        wmData[idx + 1] = half(0.0f);
        wmData[idx + 2] = half(kHullDepth);
        wmData[idx + 3] = half(1.0f);
        const size_t seedIdx = (16u * W + 17u) * 4u;
        wmData[seedIdx + 0] = half(0.5f);
        wmData[seedIdx + 1] = half(0.0f);
        wmData[seedIdx + 2] = half(kDepthB / 2.0f);
        wmData[seedIdx + 3] = half(1.0f);
        ComPtr<ID3D11ShaderResourceView> prevSrv, wmSrv;
        if (!makeDepthSrv(prevDepth, prevSrv) || !makeWmSrv(wmData, wmSrv)) return 722;
        if (!pass.render(curSrv.Get(), camNow, camPrev, W, H, 0, 0, 0, 0, false, prevSrv.Get(),
                true, false, true, wmSrv.Get(), nullptr, nullptr, 0u, true, false, false)) {
            return 723;
        }
        if (!readPx(kPx, kPy, mx, my, cls)) return 724;
        if (std::fabs(mx - 0.5f) > 0.05f || std::fabs(my) > 0.05f ||
            cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Weapon)) {
            return 725;
        }
    }

    // Test C3: Untracked wm.w == 0 pixel with 0x80 stencil at z=12m, !worldMatches, 3.5% depth slope
    // (exceeds un-stenciled 2.5% tolerance, passes stenciled 4.0% shipTol with static cockpit tile (0,0)).
    {
        edpe::CameraProjection camNow = camPrev;
        camNow.worldFromView[3] = 3.0f;
        std::vector<std::uint64_t> prevDepth(W * H, packDs(kDepthB / 500.0f, 0x00u));
        prevDepth[kPy * W + (kPx + 1u)] = packDs(kHullDepth * 1.035f, 0x80u);
        std::vector<std::uint16_t> wmData(W * H * 4u, 0u);
        const size_t seedIdx = (16u * W + 17u) * 4u;
        wmData[seedIdx + 0] = half(0.0f);
        wmData[seedIdx + 1] = half(0.0f);
        wmData[seedIdx + 2] = half(kDepthB / 2.0f);
        wmData[seedIdx + 3] = half(1.0f);
        ComPtr<ID3D11ShaderResourceView> prevSrv, wmSrv;
        if (!makeDepthSrv(prevDepth, prevSrv) || !makeWmSrv(wmData, wmSrv)) return 726;
        if (!pass.render(curSrv.Get(), camNow, camPrev, W, H, 0, 0, 0, 0, false, prevSrv.Get(),
                true, false, true, wmSrv.Get(), nullptr, nullptr, 0u, true, false, false)) {
            return 727;
        }
        if (!readPx(kPx, kPy, mx, my, cls)) return 728;
        if (std::fabs(mx) > 0.05f || std::fabs(my) > 0.05f ||
            cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::CockpitStatic)) {
            return 729;
        }
    }

    return 0;
}

int testFgDilateMvec(ID3D11Device* device, ID3D11DeviceContext* context) {
    constexpr UINT W = 8, H = 8;
    auto half = [](float v) -> std::uint16_t {
        return DirectX::PackedVector::XMConvertFloatToHalf(v);
    };

    edpe::MotionPass dilatePass;
    if (!dilatePass.initialize(device, context)) return 360;

    std::array<float, W * H> depthData{};
    depthData.fill(0.0f);
    depthData[2 * W + 2] = 0.05f;
    depthData[2 * W + 6] = 5e-5f;
    depthData[0 * W + 0] = 0.20f;
    depthData[7 * W + 7] = 0.30f;
    depthData[6 * W + 4] = std::numeric_limits<float>::quiet_NaN();
    depthData[7 * W + 0] = 0.10f;
    depthData[0 * W + 7] = 0.15f;

    std::array<std::uint16_t, W * H * 2> mvData{};
    for (UINT i = 0; i < W * H; ++i) {
        mvData[i * 2 + 0] = half(1.0f);
        mvData[i * 2 + 1] = half(1.0f);
    }
    auto setMv = [&](UINT x, UINT y, float vx, float vy) {
        mvData[(y * W + x) * 2 + 0] = half(vx);
        mvData[(y * W + x) * 2 + 1] = half(vy);
    };
    setMv(2, 2, 10.0f, -5.0f);
    setMv(6, 2, -7.0f, 3.0f);
    setMv(0, 0, 3.0f, 4.0f);
    setMv(7, 7, -3.0f, -4.0f);
    setMv(4, 6, 99.0f, 99.0f); // NaN depth must be ignored
    // NaN & Inf motion at (0,7) must sanitize to (0,0)
    mvData[(7 * W + 0) * 2 + 0] = 0x7E00u; // fp16 NaN
    mvData[(7 * W + 0) * 2 + 1] = 0x7C00u; // fp16 +Inf
    setMv(7, 0, 65504.0f, -65504.0f); // +-kFp16Max

    D3D11_TEXTURE2D_DESC dDesc{W, H, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_SHADER_RESOURCE, 0, 0};
    D3D11_SUBRESOURCE_DATA dInit{depthData.data(), W * sizeof(float), 0};
    D3D11_TEXTURE2D_DESC mDesc{W, H, 1, 1, DXGI_FORMAT_R16G16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0};
    D3D11_SUBRESOURCE_DATA mInit{mvData.data(), W * 2 * sizeof(std::uint16_t), 0};
    ComPtr<ID3D11Texture2D> dTex, mTex;
    ComPtr<ID3D11ShaderResourceView> dSrv, mSrv;
    ComPtr<ID3D11UnorderedAccessView> mAliasUav;
    if (FAILED(device->CreateTexture2D(&dDesc, &dInit, &dTex)) ||
        FAILED(device->CreateShaderResourceView(dTex.Get(), nullptr, &dSrv)) ||
        FAILED(device->CreateTexture2D(&mDesc, &mInit, &mTex)) ||
        FAILED(device->CreateShaderResourceView(mTex.Get(), nullptr, &mSrv)) ||
        FAILED(device->CreateUnorderedAccessView(mTex.Get(), nullptr, &mAliasUav))) {
        return 361;
    }

    D3D11_TEXTURE2D_DESC rbDesc{W, H, 1, 1, DXGI_FORMAT_R16G16_FLOAT, {1, 0}, D3D11_USAGE_STAGING,
                                0, D3D11_CPU_ACCESS_READ, 0};
    ComPtr<ID3D11Texture2D> rbTex;
    if (FAILED(device->CreateTexture2D(&rbDesc, nullptr, &rbTex))) return 362;

    auto readPx = [&](ID3D11Texture2D* src, UINT x, UINT y, float& ox, float& oy) -> bool {
        context->CopyResource(rbTex.Get(), src);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(context->Map(rbTex.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
        const auto* row = reinterpret_cast<const std::uint16_t*>(
            static_cast<const std::uint8_t*>(m.pData) + y * m.RowPitch);
        ox = DirectX::PackedVector::XMConvertHalfToFloat(row[x * 2 + 0]);
        oy = DirectX::PackedVector::XMConvertHalfToFloat(row[x * 2 + 1]);
        context->Unmap(rbTex.Get(), 0);
        return true;
    };

    // 1. Internal output dilation
    if (!dilatePass.dilateMotionForFg(dSrv.Get(), mSrv.Get(), W, H, nullptr, true) ||
        !dilatePass.fgDilatedMotionTexture() || !dilatePass.fgDilatedMotion()) {
        return 363;
    }
    float vx = 0, vy = 0;
    // Neighbor of d=0.05 at (2,2)
    if (!readPx(dilatePass.fgDilatedMotionTexture(), 3, 2, vx, vy) ||
        std::fabs(vx - 10.0f) > 0.05f || std::fabs(vy - (-5.0f)) > 0.05f) return 364;
    // Neighbor of d=5e-5 at (6,2)
    if (!readPx(dilatePass.fgDilatedMotionTexture(), 5, 2, vx, vy) ||
        std::fabs(vx - (-7.0f)) > 0.05f || std::fabs(vy - 3.0f) > 0.05f) return 365;
    // Boundary (0,0) -> (1,0)
    if (!readPx(dilatePass.fgDilatedMotionTexture(), 1, 0, vx, vy) ||
        std::fabs(vx - 3.0f) > 0.05f || std::fabs(vy - 4.0f) > 0.05f) return 366;
    // Boundary (7,7) -> (6,7)
    if (!readPx(dilatePass.fgDilatedMotionTexture(), 6, 7, vx, vy) ||
        std::fabs(vx - (-3.0f)) > 0.05f || std::fabs(vy - (-4.0f)) > 0.05f) return 367;
    // NaN depth at (4,6) ignored -> neighbor (4,5) stays (1,1)
    if (!readPx(dilatePass.fgDilatedMotionTexture(), 4, 5, vx, vy) ||
        std::fabs(vx - 1.0f) > 0.05f || std::fabs(vy - 1.0f) > 0.05f) return 368;
    // NaN/Inf MV at (0,7) sanitized to (0,0), and +-kFp16Max at (7,0) preserved
    if (!readPx(dilatePass.fgDilatedMotionTexture(), 0, 7, vx, vy) ||
        std::fabs(vx) > 0.05f || std::fabs(vy) > 0.05f) return 369;
    if (!readPx(dilatePass.fgDilatedMotionTexture(), 7, 0, vx, vy) ||
        std::fabs(vx - 65504.0f) > 32.0f || std::fabs(vy - (-65504.0f)) > 32.0f) return 381;
    // Sky pixel (4,4) stays (1,1)
    if (!readPx(dilatePass.fgDilatedMotionTexture(), 4, 4, vx, vy) ||
        std::fabs(vx - 1.0f) > 0.05f || std::fabs(vy - 1.0f) > 0.05f) return 370;

    // 2. MotionPass::clear() clears fg_dilated_uav_ even when output_uav_ was never allocated.
    dilatePass.clear(context);
    if (!readPx(dilatePass.fgDilatedMotionTexture(), 3, 2, vx, vy) ||
        std::fabs(vx) > 0.05f || std::fabs(vy) > 0.05f) return 371;

    // 3. externalOutUav != nullptr writes directly to external UAV and releases internal fg_dilated_*.
    ComPtr<ID3D11Texture2D> extTex;
    ComPtr<ID3D11UnorderedAccessView> extUav;
    if (FAILED(device->CreateTexture2D(&mDesc, nullptr, &extTex)) ||
        FAILED(device->CreateUnorderedAccessView(extTex.Get(), nullptr, &extUav))) {
        return 372;
    }
    if (!dilatePass.dilateMotionForFg(dSrv.Get(), mSrv.Get(), W, H, extUav.Get(), false)) return 373;
    if (dilatePass.fgDilatedMotionTexture() != nullptr || dilatePass.fgDilatedMotion() != nullptr) return 374;
    if (!readPx(extTex.Get(), 3, 2, vx, vy) ||
        std::fabs(vx - 10.0f) > 0.05f || std::fabs(vy - (-5.0f)) > 0.05f) return 375;

    // 4. Reject dimension mismatch, format mismatch, and SRV/UAV aliasing.
    if (dilatePass.dilateMotionForFg(dSrv.Get(), mSrv.Get(), 4, 4, nullptr, false)) return 376;
    if (dilatePass.dilateMotionForFg(dSrv.Get(), mSrv.Get(), W, H, mAliasUav.Get(), false)) return 377;
    D3D11_TEXTURE2D_DESC badDesc{W, H, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                 D3D11_BIND_SHADER_RESOURCE, 0, 0};
    ComPtr<ID3D11Texture2D> badTex;
    ComPtr<ID3D11ShaderResourceView> badSrv;
    if (FAILED(device->CreateTexture2D(&badDesc, nullptr, &badTex)) ||
        FAILED(device->CreateShaderResourceView(badTex.Get(), nullptr, &badSrv))) {
        return 378;
    }
    if (dilatePass.dilateMotionForFg(badSrv.Get(), mSrv.Get(), W, H, nullptr, false)) return 379;
    if (dilatePass.dilateMotionForFg(dSrv.Get(), badSrv.Get(), W, H, nullptr, false)) return 380;

    // 5. Validation cache hit/miss tracking and invalidation across clear() and new UAVs.
    {
        dilatePass.clear(context);
        const uint64_t hitsBefore = dilatePass.fgDilateValidationHits();
        const uint64_t missesBefore = dilatePass.fgDilateValidationMisses();
        if (!dilatePass.dilateMotionForFg(dSrv.Get(), mSrv.Get(), W, H, extUav.Get(), false)) return 382;
        if (dilatePass.fgDilateValidationMisses() != missesBefore + 1 ||
            dilatePass.fgDilateValidationHits() != hitsBefore) return 383;
        if (!dilatePass.dilateMotionForFg(dSrv.Get(), mSrv.Get(), W, H, extUav.Get(), false)) return 384;
        if (dilatePass.fgDilateValidationHits() != hitsBefore + 1 ||
            dilatePass.fgDilateValidationMisses() != missesBefore + 1) return 385;

        ComPtr<ID3D11Texture2D> extTex2;
        ComPtr<ID3D11UnorderedAccessView> extUav2;
        if (FAILED(device->CreateTexture2D(&mDesc, nullptr, &extTex2)) ||
            FAILED(device->CreateUnorderedAccessView(extTex2.Get(), nullptr, &extUav2))) {
            return 386;
        }
        if (!dilatePass.dilateMotionForFg(dSrv.Get(), mSrv.Get(), W, H, extUav2.Get(), false)) return 387;
        if (dilatePass.fgDilateValidationMisses() != missesBefore + 2) return 388;
        if (!dilatePass.dilateMotionForFg(dSrv.Get(), mSrv.Get(), W, H, extUav.Get(), false)) return 389;
        if (dilatePass.fgDilateValidationHits() != hitsBefore + 2) return 390;

        // clear() must invalidate cached validation entries.
        dilatePass.clear(context);
        if (!dilatePass.dilateMotionForFg(dSrv.Get(), mSrv.Get(), W, H, extUav.Get(), false)) return 391;
        if (dilatePass.fgDilateValidationMisses() != missesBefore + 3) return 392;
    }

    // 6. Parity between 10x10 LDS and EDPE_NO_LDS=1 (9-load) variants on non-multiple-of-8 size (13x11).
    {
        constexpr UINT pW = 13, pH = 11;
        std::vector<float> pDepth(pW * pH, 0.0f);
        std::vector<std::uint16_t> pMv(pW * pH * 2, 0);
        for (UINT y = 0; y < pH; ++y) {
            for (UINT x = 0; x < pW; ++x) {
                const UINT idx = y * pW + x;
                pDepth[idx] = 0.001f * static_cast<float>((x * 7u + y * 13u) % 100u);
                pMv[idx * 2 + 0] = half(static_cast<float>(x) - 6.0f);
                pMv[idx * 2 + 1] = half(static_cast<float>(y) - 5.0f);
            }
        }
        // Edge peaks, center min/max, 0 depth, NaN depth, >1 depth, NaN/Inf motion
        pDepth[0] = 0.99f;
        pDepth[pW - 1] = 0.0f;
        pDepth[(pH - 1) * pW + (pW - 1)] = 1.0f;
        pDepth[5 * pW + 6] = 0.95f;
        pDepth[2 * pW + 9] = std::numeric_limits<float>::quiet_NaN();
        pDepth[8 * pW + 10] = 1.5f;
        pDepth[9 * pW + 2] = 0.0f;
        pMv[(9 * pW + 2) * 2 + 0] = 0x7E00u; // fp16 NaN
        pMv[(9 * pW + 2) * 2 + 1] = 0x7C00u; // fp16 +Inf

        D3D11_TEXTURE2D_DESC pdDesc{pW, pH, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                    D3D11_BIND_SHADER_RESOURCE, 0, 0};
        D3D11_SUBRESOURCE_DATA pdInit{pDepth.data(), pW * sizeof(float), 0};
        D3D11_TEXTURE2D_DESC pmDesc{pW, pH, 1, 1, DXGI_FORMAT_R16G16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                    D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0};
        D3D11_SUBRESOURCE_DATA pmInit{pMv.data(), pW * 2 * sizeof(std::uint16_t), 0};
        D3D11_TEXTURE2D_DESC prbDesc{pW, pH, 1, 1, DXGI_FORMAT_R16G16_FLOAT, {1, 0}, D3D11_USAGE_STAGING,
                                     0, D3D11_CPU_ACCESS_READ, 0};

        ComPtr<ID3D11Texture2D> pdTex, pmTex, outLdsTex, outNoLdsTex, prbTex;
        ComPtr<ID3D11ShaderResourceView> pdSrv, pmSrv;
        ComPtr<ID3D11UnorderedAccessView> outLdsUav, outNoLdsUav;
        if (FAILED(device->CreateTexture2D(&pdDesc, &pdInit, &pdTex)) ||
            FAILED(device->CreateShaderResourceView(pdTex.Get(), nullptr, &pdSrv)) ||
            FAILED(device->CreateTexture2D(&pmDesc, &pmInit, &pmTex)) ||
            FAILED(device->CreateShaderResourceView(pmTex.Get(), nullptr, &pmSrv)) ||
            FAILED(device->CreateTexture2D(&pmDesc, nullptr, &outLdsTex)) ||
            FAILED(device->CreateUnorderedAccessView(outLdsTex.Get(), nullptr, &outLdsUav)) ||
            FAILED(device->CreateTexture2D(&pmDesc, nullptr, &outNoLdsTex)) ||
            FAILED(device->CreateUnorderedAccessView(outNoLdsTex.Get(), nullptr, &outNoLdsUav)) ||
            FAILED(device->CreateTexture2D(&prbDesc, nullptr, &prbTex))) {
            return 393;
        }

        auto compileVariant = [&](bool noLds, ComPtr<ID3D11ComputeShader>& outCs) -> bool {
            D3D_SHADER_MACRO macros[3]{};
            int n = 0;
            macros[n++] = {"EDPE_FG_DILATE_PASS", "1"};
            if (noLds) macros[n++] = {"EDPE_NO_LDS", "1"};
            macros[n] = {nullptr, nullptr};
            ComPtr<ID3DBlob> code, err;
            if (FAILED(D3DCompile(edpe::kMotionShader, sizeof(edpe::kMotionShader) - 1, nullptr,
                    macros, nullptr, "cs_fg_dilate_mvec", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &code, &err))) {
                return false;
            }
            return SUCCEEDED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &outCs));
        };

        ComPtr<ID3D11ComputeShader> csLds, csNoLds;
        if (!compileVariant(false, csLds) || !compileVariant(true, csNoLds)) return 394;

        float cbVals[40]{};
        cbVals[29] = static_cast<float>(pW);
        cbVals[30] = static_cast<float>(pH);
        D3D11_BUFFER_DESC cbDesc{sizeof(cbVals), D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA cbInit{cbVals, 0, 0};
        ComPtr<ID3D11Buffer> cb;
        if (FAILED(device->CreateBuffer(&cbDesc, &cbInit, &cb))) return 395;

        auto runVariant = [&](ID3D11ComputeShader* cs, ID3D11UnorderedAccessView* uav) {
            ID3D11Buffer* cbs[1] = {cb.Get()};
            ID3D11ShaderResourceView* srvs[2] = {pdSrv.Get(), pmSrv.Get()};
            context->CSSetShader(cs, nullptr, 0);
            context->CSSetConstantBuffers(0, 1, cbs);
            context->CSSetShaderResources(0, 2, srvs);
            context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
            context->Dispatch((pW + 7u) / 8u, (pH + 7u) / 8u, 1u);
            ID3D11UnorderedAccessView* nullUav = nullptr;
            ID3D11ShaderResourceView* nullSrvs[2] = {nullptr, nullptr};
            context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
            context->CSSetShaderResources(0, 2, nullSrvs);
            context->CSSetShader(nullptr, nullptr, 0);
        };
        runVariant(csLds.Get(), outLdsUav.Get());
        runVariant(csNoLds.Get(), outNoLdsUav.Get());

        if (!dilatePass.dilateMotionForFg(pdSrv.Get(), pmSrv.Get(), pW, pH, nullptr, false)) return 396;

        auto readAll = [&](ID3D11Texture2D* tex, std::vector<std::uint32_t>& out) -> bool {
            context->CopyResource(prbTex.Get(), tex);
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(context->Map(prbTex.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
            out.resize(pW * pH);
            for (UINT y = 0; y < pH; ++y) {
                std::memcpy(out.data() + y * pW,
                            static_cast<const std::uint8_t*>(m.pData) + y * m.RowPitch,
                            pW * sizeof(std::uint32_t));
            }
            context->Unmap(prbTex.Get(), 0);
            return true;
        };

        std::vector<std::uint32_t> ldsOut, noLdsOut, passOut;
        if (!readAll(outLdsTex.Get(), ldsOut) ||
            !readAll(outNoLdsTex.Get(), noLdsOut) ||
            !readAll(dilatePass.fgDilatedMotionTexture(), passOut)) {
            return 397;
        }
        if (ldsOut != noLdsOut) return 398;
        if (passOut != ldsOut) return 399;
    }

    return 0;
}

} // namespace

int main() {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &device, nullptr, &context))) return 1;

    std::array<std::uint64_t, 16> depths{};
    depths.fill(std::bit_cast<std::uint32_t>(0.0025f));
    depths[0] = 0;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = 4;
    desc.MipLevels = desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL;
    D3D11_SUBRESOURCE_DATA initial{depths.data(), 4 * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> depth;
    ComPtr<ID3D11ShaderResourceView> depth_view;
    D3D11_SHADER_RESOURCE_VIEW_DESC view_desc{};
    view_desc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    view_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    view_desc.Texture2D.MipLevels = 1;
    if (FAILED(device->CreateTexture2D(&desc, &initial, &depth)) ||
        FAILED(device->CreateShaderResourceView(depth.Get(), &view_desc, &depth_view))) return 2;

    edpe::MotionPass pass;
    if (!pass.initialize(device.Get(), context.Get())) return 3;
    edpe::CameraProjection previous{{1,0,0,0, 0,1,0,0, 0,0,1,0}, 1,1,.025f};
    auto now = previous;
    now.worldFromView[3] = now.worldFromView[7] = 10;
    const D3D11_VIEWPORT prior_viewport{0, 0, 2, 2, 0, 1};
    context->RSSetViewports(1, &prior_viewport);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINELIST);
    if (!pass.render(depth_view.Get(), now, previous, 4, 4) || !pass.output()) return 4;

    D3D11_PRIMITIVE_TOPOLOGY topology{};
    UINT viewport_count = 1;
    D3D11_VIEWPORT viewport{};
    context->IAGetPrimitiveTopology(&topology);
    context->RSGetViewports(&viewport_count, &viewport);
    if (topology != D3D11_PRIMITIVE_TOPOLOGY_LINELIST ||
        viewport_count != 1 || viewport.Width != 2) return 5;

    auto* first_output = pass.output();
    if (!pass.render(depth_view.Get(), now, previous, 4, 4) ||
        pass.output() != first_output) return 6;

    ComPtr<ID3D11Resource> output_resource;
    pass.output()->GetResource(&output_resource);
    ComPtr<ID3D11Texture2D> output;
    if (FAILED(output_resource.As(&output))) return 7;
    desc.Format = DXGI_FORMAT_R16G16_FLOAT;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> readback;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &readback))) return 8;
    context->CopyResource(readback.Get(), output.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 9;
    const auto* invalid = static_cast<const std::uint16_t*>(mapped.pData);
    const auto* valid = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch + 4);
    const bool correct = invalid[0] == 0 && invalid[1] == 0 &&
        valid[0] == 0x4000 && valid[1] == 0xC000;
    context->Unmap(readback.Get(), 0);
    if (!correct) return 10;

    // Camera rows and projection scales from a user-confirmed Odyssey scene capture.
    previous = {{-.965338f,-.0708149f,-.251214f,19.5594f,
                 -.00114341f,.963628f,-.267244f,-39.2084f,
                 .261002f,-.257694f,-.930307f,-99.7282f},
                .974278629f,1.73205078f,.0250000004f};
    now = previous;
    now.worldFromView[3] += 2.5f;
    now.worldFromView[7] -= 1.25f;
    float expected_x = 0, expected_y = 0;
    if (!edpe::cameraDepthMotion(now, previous, 4, 4, 1, 1, .0025f,
            &expected_x, &expected_y)) return 11;
    if (!pass.render(depth_view.Get(), now, previous, 4, 4)) return 12;
    context->CopyResource(readback.Get(), output.Get());
    if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 13;
    valid = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch + 4);
    const float actual_x = DirectX::PackedVector::XMConvertHalfToFloat(valid[0]);
    const float actual_y = DirectX::PackedVector::XMConvertHalfToFloat(valid[1]);
    context->Unmap(readback.Get(), 0);
    if (std::fabs(actual_x - expected_x) >= .01f ||
        std::fabs(actual_y - expected_y) >= .01f) return 14;

    // The observed 5376-byte dynamic camera CB can be retained on the GPU.
    D3D11_BUFFER_DESC camera_desc{};
    camera_desc.ByteWidth = 5376;
    camera_desc.Usage = D3D11_USAGE_DYNAMIC;
    camera_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    camera_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ComPtr<ID3D11Buffer> game_camera, gpu_camera, verify_camera;
    if (FAILED(device->CreateBuffer(&camera_desc, nullptr, &game_camera))) return 15;
    D3D11_MAPPED_SUBRESOURCE camera_map{};
    if (FAILED(context->Map(game_camera.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0,
            &camera_map))) return 16;
    auto* camera_words = static_cast<float*>(camera_map.pData);
    std::fill_n(camera_words, 5376 / sizeof(float), 0.0f);
    camera_words[932] = 19.5594f;
    camera_words[1094] = .025f;
    context->Unmap(game_camera.Get(), 0);
    camera_desc.Usage = D3D11_USAGE_DEFAULT;
    camera_desc.CPUAccessFlags = 0;
    if (FAILED(device->CreateBuffer(&camera_desc, nullptr, &gpu_camera))) return 17;
    camera_desc.Usage = D3D11_USAGE_STAGING;
    camera_desc.BindFlags = 0;
    camera_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateBuffer(&camera_desc, nullptr, &verify_camera))) return 18;
    context->CopyResource(gpu_camera.Get(), game_camera.Get());
    context->CopyResource(verify_camera.Get(), gpu_camera.Get());
    if (FAILED(context->Map(verify_camera.Get(), 0, D3D11_MAP_READ, 0,
            &camera_map))) return 19;
    camera_words = static_cast<float*>(camera_map.pData);
    const bool camera_copied = camera_words[932] == 19.5594f &&
        camera_words[1094] == .025f;
    context->Unmap(verify_camera.Get(), 0);
    if (!camera_copied) return 20;

    static constexpr char camera_shader[] = R"(
        cbuffer Camera : register(b0) { float4 words[336]; };
        RWTexture2D<float4> result : register(u0);
        [numthreads(1, 1, 1)]
        void main(uint3 id : SV_DispatchThreadID) {
            result[id.xy] = float4(words[233].x, words[273].z, 0, 1);
        }
    )";
    ComPtr<ID3DBlob> code;
    ComPtr<ID3D11ComputeShader> shader;
    if (FAILED(D3DCompile(camera_shader, sizeof(camera_shader) - 1, nullptr,
            nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, nullptr)) ||
        FAILED(device->CreateComputeShader(code->GetBufferPointer(),
            code->GetBufferSize(), nullptr, &shader))) return 21;
    D3D11_TEXTURE2D_DESC camera_result_desc{};
    camera_result_desc.Width = camera_result_desc.Height = 1;
    camera_result_desc.MipLevels = camera_result_desc.ArraySize = 1;
    camera_result_desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    camera_result_desc.SampleDesc.Count = 1;
    camera_result_desc.Usage = D3D11_USAGE_DEFAULT;
    camera_result_desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    ComPtr<ID3D11Texture2D> camera_result, camera_result_readback;
    ComPtr<ID3D11UnorderedAccessView> camera_result_uav;
    if (FAILED(device->CreateTexture2D(&camera_result_desc, nullptr, &camera_result)) ||
        FAILED(device->CreateUnorderedAccessView(camera_result.Get(), nullptr,
            &camera_result_uav))) return 22;
    camera_result_desc.Usage = D3D11_USAGE_STAGING;
    camera_result_desc.BindFlags = 0;
    camera_result_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateTexture2D(&camera_result_desc, nullptr,
            &camera_result_readback))) return 23;
    auto* gpu_cb = gpu_camera.Get();
    auto* uav = camera_result_uav.Get();
    context->CSSetShader(shader.Get(), nullptr, 0);
    context->CSSetConstantBuffers(0, 1, &gpu_cb);
    context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    context->Dispatch(1, 1, 1);
    context->CopyResource(camera_result_readback.Get(), camera_result.Get());
    if (FAILED(context->Map(camera_result_readback.Get(), 0, D3D11_MAP_READ, 0,
            &camera_map))) return 24;
    const auto* shader_values = static_cast<const float*>(camera_map.pData);
    const bool shader_read = shader_values[0] == 19.5594f && shader_values[1] == .025f;
    context->Unmap(camera_result_readback.Get(), 0);
    if (!shader_read) return 25;

    // The game CB stores scaled basis columns at float offsets 1080..1091,
    // translation at 935/939/943 and reversed-Z depthB at 1094.
    auto pack_camera = [](const edpe::CameraProjection& camera) {
        std::array<float, 1344> words{};
        for (unsigned row = 0; row < 3; ++row) {
            words[932 + row * 4 + 3] = camera.worldFromView[row * 4 + 3];
            words[1080 + row * 4] = camera.worldFromView[row * 4] * camera.scaleX;
            words[1081 + row * 4] = camera.worldFromView[row * 4 + 1] * camera.scaleY;
            words[1083 + row * 4] = camera.worldFromView[row * 4 + 2];
        }
        words[1094] = camera.depthB;
        return words;
    };
    const auto now_words = pack_camera(now);
    const auto previous_words = pack_camera(previous);
    camera_desc.Usage = D3D11_USAGE_DEFAULT;
    camera_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    camera_desc.CPUAccessFlags = 0;
    ComPtr<ID3D11Buffer> previous_gpu_camera;
    if (FAILED(device->CreateBuffer(&camera_desc, nullptr, &previous_gpu_camera))) return 26;
    context->UpdateSubresource(gpu_camera.Get(), 0, nullptr, now_words.data(), 0, 0);
    context->UpdateSubresource(previous_gpu_camera.Get(), 0, nullptr,
        previous_words.data(), 0, 0);
    if (!pass.renderGpuCameras(depth_view.Get(), gpu_camera.Get(),
            previous_gpu_camera.Get(), 4, 4)) return 27;
    context->CopyResource(readback.Get(), output.Get());
    if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 28;
    valid = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch + 4);
    const float gpu_x = DirectX::PackedVector::XMConvertHalfToFloat(valid[0]);
    const float gpu_y = DirectX::PackedVector::XMConvertHalfToFloat(valid[1]);
    context->Unmap(readback.Get(), 0);
    if (std::fabs(gpu_x - expected_x) >= .01f ||
        std::fabs(gpu_y - expected_y) >= .01f) return 29;

    // A camera turn exercises different current and previous projection bases.
    constexpr float cosine = .965925826f, sine = .258819045f;
    previous = {{1,0,0,0, 0,1,0,0, 0,0,1,0}, .974278629f,1.73205078f,.025f};
    now = {{cosine,0,sine,0, 0,1,0,0, -sine,0,cosine,0},
        previous.scaleX, previous.scaleY, previous.depthB};
    if (!edpe::cameraDepthMotion(now, previous, 4, 4, 1, 1, .0025f,
            &expected_x, &expected_y)) return 30;
    const auto turned_now = pack_camera(now);
    const auto turned_previous = pack_camera(previous);
    context->UpdateSubresource(gpu_camera.Get(), 0, nullptr, turned_now.data(), 0, 0);
    context->UpdateSubresource(previous_gpu_camera.Get(), 0, nullptr,
        turned_previous.data(), 0, 0);
    if (!pass.renderGpuCameras(depth_view.Get(), gpu_camera.Get(),
            previous_gpu_camera.Get(), 4, 4)) return 31;
    context->CopyResource(readback.Get(), output.Get());
    if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 32;
    valid = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch + 4);
    const float turned_x = DirectX::PackedVector::XMConvertHalfToFloat(valid[0]);
    const float turned_y = DirectX::PackedVector::XMConvertHalfToFloat(valid[1]);
    context->Unmap(readback.Get(), 0);
    if (std::fabs(turned_x - expected_x) >= .01f ||
        std::fabs(turned_y - expected_y) >= .01f) return 33;

    // Pure camera rotation (translationStep == 0) must clamp camera-attached viewmodel
    // geometry (disambiguated via static prevSceneDepth at z < 10m) to 0 MV
    // while keeping non-zero rotational MV for world background pixels.
    std::array<std::uint64_t, 16> vm_depths{};
    vm_depths.fill(std::bit_cast<std::uint32_t>(0.0025f));
    vm_depths[5] = std::bit_cast<std::uint32_t>(0.1676f); // pixel (1,1): z=0.149m viewmodel
    vm_depths[6] = std::bit_cast<std::uint32_t>(0.0357f); // pixel (2,1): z=0.70m barrel/cockpit
    D3D11_TEXTURE2D_DESC vm_depth_desc{};
    vm_depth_desc.Width = vm_depth_desc.Height = 4;
    vm_depth_desc.MipLevels = vm_depth_desc.ArraySize = 1;
    vm_depth_desc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
    vm_depth_desc.SampleDesc.Count = 1;
    vm_depth_desc.Usage = D3D11_USAGE_DEFAULT;
    vm_depth_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL;
    D3D11_SUBRESOURCE_DATA vm_init{vm_depths.data(), 4 * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> vm_depth, prev_vm_depth;
    ComPtr<ID3D11ShaderResourceView> vm_depth_view, prev_vm_depth_view;
    if (FAILED(device->CreateTexture2D(&vm_depth_desc, &vm_init, &vm_depth)) ||
        FAILED(device->CreateShaderResourceView(vm_depth.Get(), &view_desc, &vm_depth_view)) ||
        FAILED(device->CreateTexture2D(&vm_depth_desc, &vm_init, &prev_vm_depth)) ||
        FAILED(device->CreateShaderResourceView(prev_vm_depth.Get(), &view_desc, &prev_vm_depth_view))) {
        return 34;
    }
    float bg_expected_x = 0.0f, bg_expected_y = 0.0f;
    if (!edpe::cameraDepthMotion(now, previous, 4, 4, 3, 1, .0025f,
            &bg_expected_x, &bg_expected_y)) return 38;
    if (!pass.render(vm_depth_view.Get(), now, previous, 4, 4,
            0.0f, 0.0f, 0.0f, 0.0f, false, prev_vm_depth_view.Get())) return 35;
    context->CopyResource(readback.Get(), output.Get());
    if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 36;
    const auto* row1 = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch);
    const float vm_x = DirectX::PackedVector::XMConvertHalfToFloat(row1[2]);
    const float vm_y = DirectX::PackedVector::XMConvertHalfToFloat(row1[3]);
    const float bar_x = DirectX::PackedVector::XMConvertHalfToFloat(row1[4]);
    const float bar_y = DirectX::PackedVector::XMConvertHalfToFloat(row1[5]);
    const float bg_x = DirectX::PackedVector::XMConvertHalfToFloat(row1[6]);
    const float bg_y = DirectX::PackedVector::XMConvertHalfToFloat(row1[7]);
    context->Unmap(readback.Get(), 0);
    if (std::fabs(vm_x) >= 1e-4f || std::fabs(vm_y) >= 1e-4f) return 37;
    if (std::fabs(bar_x) >= 1e-4f || std::fabs(bar_y) >= 1e-4f) return 39;
    if (std::fabs(bg_x - bg_expected_x) >= 0.05f || std::fabs(bg_y - bg_expected_y) >= 0.05f) return 40;

    // Verify canonical OutDepth and OutClass outputs from Compute Shader MotionPass.
    if (!pass.canonicalDepth()) return 41;
    if (!pass.render(vm_depth_view.Get(), now, previous, 4, 4,
            0.0f, 0.0f, 0.0f, 0.0f, false, prev_vm_depth_view.Get(),
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true)) return 42;
    if (!pass.pixelClass()) return 43;

    D3D11_TEXTURE2D_DESC depth_rb_desc{};
    depth_rb_desc.Width = depth_rb_desc.Height = 4;
    depth_rb_desc.MipLevels = depth_rb_desc.ArraySize = 1;
    depth_rb_desc.Format = DXGI_FORMAT_R32_FLOAT;
    depth_rb_desc.SampleDesc.Count = 1;
    depth_rb_desc.Usage = D3D11_USAGE_STAGING;
    depth_rb_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> depth_rb;
    if (FAILED(device->CreateTexture2D(&depth_rb_desc, nullptr, &depth_rb))) return 44;
    context->CopyResource(depth_rb.Get(), pass.canonicalDepthTexture());
    if (FAILED(context->Map(depth_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 45;
    const auto* drow1 = reinterpret_cast<const float*>(
        static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch);
    const float canonical_vm_d = drow1[1];
    context->Unmap(depth_rb.Get(), 0);
    if (std::fabs(canonical_vm_d - 0.1676f) >= 1e-4f) return 46;

    D3D11_TEXTURE2D_DESC cls_rb_desc = depth_rb_desc;
    cls_rb_desc.Format = DXGI_FORMAT_R8_UINT;
    ComPtr<ID3D11Texture2D> cls_rb;
    if (FAILED(device->CreateTexture2D(&cls_rb_desc, nullptr, &cls_rb))) return 47;
    context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
    if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 48;
    const auto* crow1 = static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch;
    const std::uint8_t vm_cls = crow1[1];
    context->Unmap(cls_rb.Get(), 0);
    if (vm_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::CockpitStatic)) return 49;

    // Near world wall (z = 2.0m < 3.5m) during fast lateral translation (translationStep = 1.0m > 0.35m)
    // must NOT be zeroed when prevSceneDepth matches the reprojected world position.
    std::array<std::uint64_t, 16> near_cur{}, near_prev{};
    near_cur.fill(std::bit_cast<std::uint32_t>(0.0125f));  // z = 0.025 / 0.0125 = 2.0m
    near_prev.fill(std::bit_cast<std::uint32_t>(0.0125f)); // same plane at z = 2.0m
    D3D11_SUBRESOURCE_DATA near_cur_init{near_cur.data(), 4 * sizeof(std::uint64_t), 0};
    D3D11_SUBRESOURCE_DATA near_prev_init{near_prev.data(), 4 * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> near_cur_tex, near_prev_tex;
    ComPtr<ID3D11ShaderResourceView> near_cur_srv, near_prev_srv;
    if (FAILED(device->CreateTexture2D(&vm_depth_desc, &near_cur_init, &near_cur_tex)) ||
        FAILED(device->CreateShaderResourceView(near_cur_tex.Get(), &view_desc, &near_cur_srv)) ||
        FAILED(device->CreateTexture2D(&vm_depth_desc, &near_prev_init, &near_prev_tex)) ||
        FAILED(device->CreateShaderResourceView(near_prev_tex.Get(), &view_desc, &near_prev_srv))) {
        return 50;
    }
    edpe::CameraProjection walkPrev{{1,0,0,0, 0,1,0,0, 0,0,1,0}, 1, 1, 0.025f};
    auto walkNow = walkPrev;
    walkNow.worldFromView[3] = 1.0f; // 1.0m lateral step (> 0.35m), pixel (1,1) reprojects to (2.5, 1.5) -> mv.x = +1.0
    if (!pass.render(near_cur_srv.Get(), walkNow, walkPrev, 4, 4,
            0.0f, 0.0f, 0.0f, 0.0f, false, near_prev_srv.Get(),
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true)) return 51;
    context->CopyResource(readback.Get(), pass.outputTexture());
    context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
    if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 52;
    const auto* walk_row1 = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch);
    const float walk_mv_x = DirectX::PackedVector::XMConvertHalfToFloat(walk_row1[2]);
    const float walk_mv_y = DirectX::PackedVector::XMConvertHalfToFloat(walk_row1[3]);
    context->Unmap(readback.Get(), 0);
    if (std::fabs(walk_mv_x - 1.0f) >= 0.05f || std::fabs(walk_mv_y) >= 0.05f) return 53;
    if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 54;
    const std::uint8_t walk_cls = (static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[1];
    context->Unmap(cls_rb.Get(), 0);
    if (walk_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::World)) return 55;

    // Planar bilinear prevDepthMatches: sloped floor where depth varies linearly across 2x2 quad
    // by > 1% per texel, yet exact bilinear matches expected depth within 1% and twist == 0.
    std::array<std::uint64_t, 16> slope_prev{}, slope_cur{};
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            const float d = 0.010f + 0.002f * static_cast<float>(x) + 0.002f * static_cast<float>(y);
            slope_prev[y * 4 + x] = std::bit_cast<std::uint32_t>(d);
            slope_cur[y * 4 + x] = std::bit_cast<std::uint32_t>(d);
        }
    }
    // Pixel (1,1) has priorPixel shifted by (+0.5, +0.5) via jitter-free small camera shift:
    // bilinear at (2.0, 2.0) -> raster (1.5, 1.5) -> midpoint of (1,1),(2,1),(1,2),(2,2) = 0.010 + 0.003 + 0.003 = 0.016.
    // Nearest texels are 0.014, 0.016, 0.016, 0.018; use shift (+0.5, 0) where midpoint of (1,1)=0.014 and (2,1)=0.016 is 0.015 (6.7% from both!).
    slope_cur[5] = std::bit_cast<std::uint32_t>(0.015f);
    D3D11_SUBRESOURCE_DATA slope_cur_init{slope_cur.data(), 4 * sizeof(std::uint64_t), 0};
    D3D11_SUBRESOURCE_DATA slope_prev_init{slope_prev.data(), 4 * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> slope_cur_tex, slope_prev_tex;
    ComPtr<ID3D11ShaderResourceView> slope_cur_srv, slope_prev_srv;
    if (FAILED(device->CreateTexture2D(&vm_depth_desc, &slope_cur_init, &slope_cur_tex)) ||
        FAILED(device->CreateShaderResourceView(slope_cur_tex.Get(), &view_desc, &slope_cur_srv)) ||
        FAILED(device->CreateTexture2D(&vm_depth_desc, &slope_prev_init, &slope_prev_tex)) ||
        FAILED(device->CreateShaderResourceView(slope_prev_tex.Get(), &view_desc, &slope_prev_srv))) {
        return 56;
    }
    // For z = 0.025 / 0.015 = 1.66667m, scaleX = 1, width = 4: dx = 0.5 * z / (0.5 * 4) = 0.416667m shifts priorPixel.x by +0.5.
    auto slopeNow = walkPrev;
    slopeNow.worldFromView[3] = (0.025f / 0.015f) * 0.25f;
    if (!pass.render(slope_cur_srv.Get(), slopeNow, walkPrev, 4, 4,
            0.0f, 0.0f, 0.0f, 0.0f, false, slope_prev_srv.Get(),
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true)) return 57;
    context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
    if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 58;
    const std::uint8_t slope_cls = (static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[1];
    context->Unmap(cls_rb.Get(), 0);
    if (slope_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::World)) return 59;

    // Offscreen FG vector preservation & fp16 clamp:
    // Large lateral shift moves priorPixel well outside [0, 4) -> MV must stay physical (not zero),
    // finite, clamped to <= 65504, and tagged OffscreenFG.
    auto offscreenNow = walkPrev;
    offscreenNow.worldFromView[3] = 20.0f; // at z = 10m, priorPixel.x = 1.5 + 4.0 = 5.5 (offscreen), mv.x = +4.0
    if (!pass.render(depth_view.Get(), offscreenNow, walkPrev, 4, 4,
            0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true)) return 60;
    context->CopyResource(readback.Get(), pass.outputTexture());
    context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
    if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 61;
    const auto* off_row1 = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch);
    const float off_mv_x = DirectX::PackedVector::XMConvertHalfToFloat(off_row1[2]);
    context->Unmap(readback.Get(), 0);
    if (!std::isfinite(off_mv_x) || std::fabs(off_mv_x - 4.0f) >= 0.05f) return 62;
    if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 63;
    const std::uint8_t off_cls = (static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[1];
    context->Unmap(cls_rb.Get(), 0);
    if (off_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::OffscreenFG)) return 64;

    // Extreme huge translation must clamp cleanly to fp16 max (65504), never producing Inf/NaN.
    auto hugeNow = walkPrev;
    hugeNow.worldFromView[3] = 1e7f;
    if (!pass.render(depth_view.Get(), hugeNow, walkPrev, 4, 4)) return 65;
    context->CopyResource(readback.Get(), pass.outputTexture());
    if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 66;
    const auto* huge_row1 = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch);
    const float huge_mv_x = DirectX::PackedVector::XMConvertHalfToFloat(huge_row1[2]);
    context->Unmap(readback.Get(), 0);
    if (!std::isfinite(huge_mv_x) || std::fabs(huge_mv_x - 65504.0f) >= 64.0f) return 67;

    // Floating-origin re-anchor (zeroTranslation = true): 5000m jump with zero rotation -> 0 MV.
    auto rebaseNow = walkPrev;
    rebaseNow.worldFromView[3] = 5000.0f;
    if (!pass.render(depth_view.Get(), rebaseNow, walkPrev, 4, 4,
            0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
            /*preserveContextState=*/true, /*zeroTranslation=*/true)) return 68;
    context->CopyResource(readback.Get(), pass.outputTexture());
    if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 69;
    const auto* reb_row1 = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch);
    const float reb_mv_x = DirectX::PackedVector::XMConvertHalfToFloat(reb_row1[2]);
    const float reb_mv_y = DirectX::PackedVector::XMConvertHalfToFloat(reb_row1[3]);
    context->Unmap(readback.Get(), 0);
    if (std::fabs(reb_mv_x) >= 1e-4f || std::fabs(reb_mv_y) >= 1e-4f) return 70;

    // Stage 2.1 GPU test: stencil 0x10 pixel covered by valid WeaponMotion overrides
    // OutMotion, rescales OutDepth to canonicalDepth, and classifies pixel as Weapon (4).
    std::array<std::uint64_t, 16> st_depths{};
    st_depths.fill(std::bit_cast<std::uint32_t>(0.0025f));
    // Pixel (1,1): depth=0.27f, stencil=0x10 (upper 32-bit word low byte in R32G8X24_TYPELESS).
    st_depths[5] = static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.27f)) |
                   (static_cast<std::uint64_t>(0x10u) << 32);
    D3D11_SUBRESOURCE_DATA st_init{st_depths.data(), 4 * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> st_depth_tex;
    ComPtr<ID3D11ShaderResourceView> st_depth_srv;
    if (FAILED(device->CreateTexture2D(&vm_depth_desc, &st_init, &st_depth_tex)) ||
        FAILED(device->CreateShaderResourceView(st_depth_tex.Get(), &view_desc, &st_depth_srv))) return 71;

    std::array<std::uint16_t, 16 * 4> wm_pixels{};
    wm_pixels[5 * 4 + 0] = DirectX::PackedVector::XMConvertFloatToHalf(3.25f);
    wm_pixels[5 * 4 + 1] = DirectX::PackedVector::XMConvertFloatToHalf(-1.5f);
    wm_pixels[5 * 4 + 2] = DirectX::PackedVector::XMConvertFloatToHalf(0.10f); // canonicalDepth
    wm_pixels[5 * 4 + 3] = DirectX::PackedVector::XMConvertFloatToHalf(1.0f);  // valid
    D3D11_TEXTURE2D_DESC wm_desc{};
    wm_desc.Width = wm_desc.Height = 4;
    wm_desc.MipLevels = wm_desc.ArraySize = 1;
    wm_desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    wm_desc.SampleDesc.Count = 1;
    wm_desc.Usage = D3D11_USAGE_DEFAULT;
    wm_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA wm_sub{wm_pixels.data(), 4 * 4 * sizeof(std::uint16_t), 0};
    ComPtr<ID3D11Texture2D> wm_tex;
    ComPtr<ID3D11ShaderResourceView> wm_srv;
    if (FAILED(device->CreateTexture2D(&wm_desc, &wm_sub, &wm_tex)) ||
        FAILED(device->CreateShaderResourceView(wm_tex.Get(), nullptr, &wm_srv))) return 72;

    if (!pass.render(st_depth_srv.Get(), walkPrev, walkPrev, 4, 4,
            0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, wm_srv.Get(), nullptr)) return 73;
    context->CopyResource(readback.Get(), pass.outputTexture());
    context->CopyResource(depth_rb.Get(), pass.canonicalDepthTexture());
    context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
    if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 74;
    const auto* wm_row1 = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch);
    const float w_out_x = DirectX::PackedVector::XMConvertHalfToFloat(wm_row1[2]);
    const float w_out_y = DirectX::PackedVector::XMConvertHalfToFloat(wm_row1[3]);
    context->Unmap(readback.Get(), 0);
    if (std::fabs(w_out_x - 3.25f) >= 0.02f || std::fabs(w_out_y - (-1.5f)) >= 0.02f) return 75;
    if (FAILED(context->Map(depth_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 76;
    const float w_out_d = reinterpret_cast<const float*>(
        static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[1];
    context->Unmap(depth_rb.Get(), 0);
    if (std::fabs(w_out_d - 0.10f) >= 1e-3f) return 77;
    if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 78;
    const std::uint8_t w_out_cls = (static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[1];
    context->Unmap(cls_rb.Get(), 0);
    if (w_out_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Weapon)) return 79;

    // Stage 2.2 GPU test: Supercruise CelestialRecord overrides world reprojection
    // for pixels inside the body's screen box, depth span, and radial shell.
    const float celCur[12] = {1,0,0,0, 0,1,0,0, 0,0,1,10.0f};
    const float celPrev[12] = {1,0,0,5.0f, 0,1,0,0, 0,0,1,10.0f}; // +5m X shift -> +1.0px at z=10m
    edpe::CelestialRecord celRec = edpe::buildCelestialRecord(
        celCur, celPrev, 0.0f, 0.0f, 4.0f, 4.0f, 0.001f, 0.01f, 1.5f, 1.5f, 0.0f, 4.0f);
    D3D11_BUFFER_DESC cel_desc{};
    cel_desc.ByteWidth = sizeof(edpe::CelestialRecord);
    cel_desc.Usage = D3D11_USAGE_DEFAULT;
    cel_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    cel_desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    cel_desc.StructureByteStride = sizeof(edpe::CelestialRecord);
    D3D11_SUBRESOURCE_DATA cel_init{&celRec, 0, 0};
    ComPtr<ID3D11Buffer> cel_buf;
    ComPtr<ID3D11ShaderResourceView> cel_srv;
    D3D11_SHADER_RESOURCE_VIEW_DESC cel_srv_desc{};
    cel_srv_desc.Format = DXGI_FORMAT_UNKNOWN;
    cel_srv_desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    cel_srv_desc.Buffer.NumElements = 1;
    if (FAILED(device->CreateBuffer(&cel_desc, &cel_init, &cel_buf)) ||
        FAILED(device->CreateShaderResourceView(cel_buf.Get(), &cel_srv_desc, &cel_srv))) return 80;

    if (!pass.render(depth_view.Get(), walkPrev, walkPrev, 4, 4,
            0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, nullptr, nullptr, cel_srv.Get(), 1u)) return 81;
    context->CopyResource(readback.Get(), pass.outputTexture());
    context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
    if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 82;
    const auto* cel_row1 = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch);
    const float cel_mv_x = DirectX::PackedVector::XMConvertHalfToFloat(cel_row1[2]);
    context->Unmap(readback.Get(), 0);
    if (std::fabs(cel_mv_x - 1.0f) >= 0.05f) return 83;
    if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 84;
    const std::uint8_t cel_cls = (static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[1];
    context->Unmap(cls_rb.Get(), 0);
    if (cel_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Celestial)) return 85;

    // Ship cockpit stencil mask (0x80): cockpit interior (z=2.0m < 5.0m, stencil=0x95) clamps to
    // (0,0) CockpitStatic even without prevDepth, whereas distant world surfaces carrying 0x80
    // (e.g. station window / hangar floor at z=20.0m >= 5.0m) are NOT hijacked and preserve World MV.
    std::array<std::uint64_t, 16> ship_st_depths{};
    ship_st_depths.fill(static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.0025f)) |
                        (static_cast<std::uint64_t>(0x05u) << 32)); // hangar wall (z=10m, stencil=0x05)
    ship_st_depths[5] = static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.0125f)) |
                        (static_cast<std::uint64_t>(0x95u) << 32); // cockpit interior (z=2.0m < 5.0m, stencil=0x95)
    ship_st_depths[7] = static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.00125f)) |
                        (static_cast<std::uint64_t>(0x80u) << 32); // distant 0x80 world surface (z=20.0m >= 5.0m)
    D3D11_SUBRESOURCE_DATA ship_st_init{ship_st_depths.data(), 4 * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> ship_st_tex;
    ComPtr<ID3D11ShaderResourceView> ship_st_srv;
    if (FAILED(device->CreateTexture2D(&vm_depth_desc, &ship_st_init, &ship_st_tex)) ||
        FAILED(device->CreateShaderResourceView(ship_st_tex.Get(), &view_desc, &ship_st_srv))) return 86;

    if (!pass.render(ship_st_srv.Get(), walkNow, walkPrev, 4, 4,
            0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, nullptr, nullptr, nullptr, 0u,
            /*clampCockpit=*/true)) return 87;
    context->CopyResource(readback.Get(), pass.outputTexture());
    context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
    if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 88;
    const auto* ship_row1 = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch);
    const float ship_nose_x = DirectX::PackedVector::XMConvertHalfToFloat(ship_row1[2]);
    const float ship_nose_y = DirectX::PackedVector::XMConvertHalfToFloat(ship_row1[3]);
    const float ship_wall_x = DirectX::PackedVector::XMConvertHalfToFloat(ship_row1[4]);
    const float ship_dist80_x = DirectX::PackedVector::XMConvertHalfToFloat(ship_row1[6]);
    context->Unmap(readback.Get(), 0);
    if (std::fabs(ship_nose_x) >= 1e-4f || std::fabs(ship_nose_y) >= 1e-4f) return 89;
    if (std::fabs(ship_wall_x) < 0.1f) return 90;
    if (std::fabs(ship_dist80_x - 0.10f) >= 0.02f) return 601;
    if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 91;
    const auto* ship_cls_row1 = static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch;
    const std::uint8_t ship_nose_cls = ship_cls_row1[1];
    const std::uint8_t ship_wall_cls = ship_cls_row1[2];
    const std::uint8_t ship_dist80_cls = ship_cls_row1[3];
    context->Unmap(cls_rb.Get(), 0);
    if (ship_nose_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::CockpitStatic)) return 92;
    if (ship_wall_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::World)) return 93;
    if (ship_dist80_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::World)) return 602;

    // Static cockpit pixel (clampCockpit=true, z < 5.0m, wm=(0,0,depth,1.0)) must classify as
    // CockpitStatic rather than Weapon, while moving cockpit (wm=(5,-1,depth,1.0)) classifies as Weapon.
    {
        std::array<std::uint16_t, 16 * 4> ckp_wm{};
        ckp_wm[5 * 4 + 0] = DirectX::PackedVector::XMConvertFloatToHalf(0.0f);
        ckp_wm[5 * 4 + 1] = DirectX::PackedVector::XMConvertFloatToHalf(0.0f);
        ckp_wm[5 * 4 + 2] = DirectX::PackedVector::XMConvertFloatToHalf(0.0125f);
        ckp_wm[5 * 4 + 3] = DirectX::PackedVector::XMConvertFloatToHalf(1.0f);
        D3D11_SUBRESOURCE_DATA ckp_sub{ckp_wm.data(), 4 * 4 * sizeof(std::uint16_t), 0};
        ComPtr<ID3D11Texture2D> ckp_tex;
        ComPtr<ID3D11ShaderResourceView> ckp_srv;
        if (FAILED(device->CreateTexture2D(&wm_desc, &ckp_sub, &ckp_tex)) ||
            FAILED(device->CreateShaderResourceView(ckp_tex.Get(), nullptr, &ckp_srv))) return 603;
        if (!pass.render(ship_st_srv.Get(), walkNow, walkPrev, 4, 4,
                0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
                /*preserveContextState=*/true, /*zeroTranslation=*/false,
                /*enableClassOutput=*/true, ckp_srv.Get(), nullptr, nullptr, 0u,
                /*clampCockpit=*/true)) return 604;
        context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
        if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 605;
        const auto* ckp_cls_row = static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch;
        const std::uint8_t static_ckp_cls = ckp_cls_row[1];
        const std::uint8_t dist80_with_wm_cls = ckp_cls_row[3];
        context->Unmap(cls_rb.Get(), 0);
        if (static_ckp_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::CockpitStatic)) return 606;
        if (dist80_with_wm_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::World)) return 607;

        ckp_wm[5 * 4 + 0] = DirectX::PackedVector::XMConvertFloatToHalf(5.0f);
        ckp_wm[5 * 4 + 1] = DirectX::PackedVector::XMConvertFloatToHalf(-1.0f);
        ComPtr<ID3D11Texture2D> ckp_mov_tex;
        ComPtr<ID3D11ShaderResourceView> ckp_mov_srv;
        if (FAILED(device->CreateTexture2D(&wm_desc, &ckp_sub, &ckp_mov_tex)) ||
            FAILED(device->CreateShaderResourceView(ckp_mov_tex.Get(), nullptr, &ckp_mov_srv))) return 608;
        if (!pass.render(ship_st_srv.Get(), walkNow, walkPrev, 4, 4,
                0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
                /*preserveContextState=*/true, /*zeroTranslation=*/false,
                /*enableClassOutput=*/true, ckp_mov_srv.Get(), nullptr, nullptr, 0u,
                /*clampCockpit=*/true)) return 609;
        context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
        if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 610;
        const std::uint8_t mov_ckp_cls = (static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[1];
        context->Unmap(cls_rb.Get(), 0);
        if (mov_ckp_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Weapon)) return 611;
    }

    // On-foot weapon fallback (clampCockpit=false, weaponMotion=nullptr):
    // stencil 0x14 barrel and un-stenciled z<0.60m muzzle clamp to (0,0) Weapon,
    // while ground (z=2.74m, stencil=0x04) preserves world motion.
    std::array<std::uint64_t, 16> foot_depths{};
    foot_depths.fill(static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.00912f)) |
                     (static_cast<std::uint64_t>(0x04u) << 32)); // ground (z=2.74m, stencil=0x04)
    foot_depths[5] = static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.06485f)) |
                     (static_cast<std::uint64_t>(0x14u) << 32); // barrel (z=0.385m, stencil=0x14)
    foot_depths[6] = static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.0625f)) |
                     (static_cast<std::uint64_t>(0x04u) << 32); // un-stenciled muzzle (z=0.40m, stencil=0x04)
    D3D11_SUBRESOURCE_DATA foot_init{foot_depths.data(), 4 * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> foot_tex;
    ComPtr<ID3D11ShaderResourceView> foot_srv;
    if (FAILED(device->CreateTexture2D(&vm_depth_desc, &foot_init, &foot_tex)) ||
        FAILED(device->CreateShaderResourceView(foot_tex.Get(), &view_desc, &foot_srv))) return 94;

    if (!pass.render(foot_srv.Get(), walkNow, walkPrev, 4, 4,
            0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, nullptr, nullptr, nullptr, 0u,
            /*clampCockpit=*/false)) return 95;
    context->CopyResource(readback.Get(), pass.outputTexture());
    context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
    if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 96;
    const auto* foot_row1 = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch);
    const float barrel_x = DirectX::PackedVector::XMConvertHalfToFloat(foot_row1[2]);
    const float barrel_y = DirectX::PackedVector::XMConvertHalfToFloat(foot_row1[3]);
    const float muzzle_x = DirectX::PackedVector::XMConvertHalfToFloat(foot_row1[4]);
    const float muzzle_y = DirectX::PackedVector::XMConvertHalfToFloat(foot_row1[5]);
    const float ground_x = DirectX::PackedVector::XMConvertHalfToFloat(foot_row1[6]);
    context->Unmap(readback.Get(), 0);
    if (std::fabs(barrel_x) >= 1e-4f || std::fabs(barrel_y) >= 1e-4f) return 97;
    if (std::fabs(muzzle_x) >= 1e-4f || std::fabs(muzzle_y) >= 1e-4f) return 98;
    if (std::fabs(ground_x) < 0.1f) return 99;
    if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 100;
    const auto* foot_cls_row1 = static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch;
    const std::uint8_t barrel_cls = foot_cls_row1[1];
    const std::uint8_t muzzle_cls = foot_cls_row1[2];
    const std::uint8_t ground_cls = foot_cls_row1[3];
    context->Unmap(cls_rb.Get(), 0);
    if (barrel_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Weapon)) return 101;
    if (muzzle_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Weapon)) return 102;
    if (ground_cls == static_cast<std::uint8_t>(edpe::MotionPixelClass::Weapon)) return 103;

    // Issue #25 test 1: WeaponMotionTracker::isOpaqueVisibleViewmodelDraw state gate.
    D3D11_TEXTURE2D_DESC gate_rt_desc{};
    gate_rt_desc.Width = gate_rt_desc.Height = 4;
    gate_rt_desc.MipLevels = gate_rt_desc.ArraySize = 1;
    gate_rt_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    gate_rt_desc.SampleDesc.Count = 1;
    gate_rt_desc.Usage = D3D11_USAGE_DEFAULT;
    gate_rt_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> gate_rt_tex;
    ComPtr<ID3D11RenderTargetView> gate_rtv;
    if (FAILED(device->CreateTexture2D(&gate_rt_desc, nullptr, &gate_rt_tex)) ||
        FAILED(device->CreateRenderTargetView(gate_rt_tex.Get(), nullptr, &gate_rtv))) {
        return 104;
    }

    std::array<std::uint64_t, 16> gate_depths{};
    gate_depths.fill(std::bit_cast<std::uint32_t>(0.01f)); // background z=2.5m
    gate_depths[0] = 0u; // sky at (0,0)
    gate_depths[5] = std::bit_cast<std::uint32_t>(0.20f); // visible weapon at (1,1)
    D3D11_SUBRESOURCE_DATA gate_depth_init{gate_depths.data(), 4 * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> gate_depth_tex;
    ComPtr<ID3D11DepthStencilView> gate_dsv;
    ComPtr<ID3D11ShaderResourceView> gate_depth_srv;
    D3D11_DEPTH_STENCIL_VIEW_DESC gate_dsv_desc{};
    gate_dsv_desc.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    gate_dsv_desc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    if (FAILED(device->CreateTexture2D(&vm_depth_desc, &gate_depth_init, &gate_depth_tex)) ||
        FAILED(device->CreateDepthStencilView(gate_depth_tex.Get(), &gate_dsv_desc, &gate_dsv)) ||
        FAILED(device->CreateShaderResourceView(gate_depth_tex.Get(), &view_desc, &gate_depth_srv))) {
        return 105;
    }

    static constexpr char kTestPsSrc[] = "float4 main() : SV_Target { return float4(1, 1, 1, 1); }";
    ComPtr<ID3DBlob> test_ps_blob;
    ComPtr<ID3D11PixelShader> test_ps;
    if (FAILED(D3DCompile(kTestPsSrc, sizeof(kTestPsSrc) - 1, nullptr, nullptr, nullptr,
            "main", "ps_5_0", 0, 0, &test_ps_blob, nullptr)) ||
        FAILED(device->CreatePixelShader(test_ps_blob->GetBufferPointer(),
            test_ps_blob->GetBufferSize(), nullptr, &test_ps))) {
        return 106;
    }

    D3D11_DEPTH_STENCIL_DESC ds_weapon_desc{};
    ds_weapon_desc.DepthEnable = TRUE;
    ds_weapon_desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO; // G-buffer after Z-prepass
    ds_weapon_desc.DepthFunc = D3D11_COMPARISON_EQUAL;
    ds_weapon_desc.StencilEnable = TRUE;
    ds_weapon_desc.StencilReadMask = 0xFF;
    ds_weapon_desc.StencilWriteMask = 0xFF;
    ds_weapon_desc.FrontFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;
    ds_weapon_desc.FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
    ds_weapon_desc.FrontFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE;
    ds_weapon_desc.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
    ds_weapon_desc.BackFace = ds_weapon_desc.FrontFace;
    ds_weapon_desc.BackFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
    ComPtr<ID3D11DepthStencilState> ds_weapon, ds_depth_off, ds_stencil_ro;
    if (FAILED(device->CreateDepthStencilState(&ds_weapon_desc, &ds_weapon))) return 107;
    auto ds_depth_off_desc = ds_weapon_desc;
    ds_depth_off_desc.DepthEnable = FALSE;
    if (FAILED(device->CreateDepthStencilState(&ds_depth_off_desc, &ds_depth_off))) return 108;
    auto ds_stencil_ro_desc = ds_weapon_desc;
    ds_stencil_ro_desc.FrontFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
    if (FAILED(device->CreateDepthStencilState(&ds_stencil_ro_desc, &ds_stencil_ro))) return 109;

    D3D11_BLEND_DESC bs_desc{};
    bs_desc.RenderTarget[0].BlendEnable = FALSE;
    bs_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ComPtr<ID3D11BlendState> bs_opaque, bs_translucent, bs_color_masked;
    if (FAILED(device->CreateBlendState(&bs_desc, &bs_opaque))) return 110;
    auto bs_trans_desc = bs_desc;
    bs_trans_desc.RenderTarget[0].BlendEnable = TRUE;
    bs_trans_desc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bs_trans_desc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bs_trans_desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bs_trans_desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bs_trans_desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    bs_trans_desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    if (FAILED(device->CreateBlendState(&bs_trans_desc, &bs_translucent))) return 111;
    auto bs_masked_desc = bs_desc;
    bs_masked_desc.RenderTarget[0].RenderTargetWriteMask = 0;
    if (FAILED(device->CreateBlendState(&bs_masked_desc, &bs_color_masked))) return 112;

    ID3D11RenderTargetView* gate_rtvs[1] = {gate_rtv.Get()};
    const float blend_zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    context->OMSetRenderTargets(1, gate_rtvs, gate_dsv.Get());
    context->PSSetShader(test_ps.Get(), nullptr, 0);
    context->OMSetDepthStencilState(ds_weapon.Get(), 0x15u);
    context->OMSetBlendState(bs_opaque.Get(), blend_zero, 0xFFFFFFFFu);

    if (!edpe::WeaponMotionTracker::isOpaqueVisibleViewmodelDraw(context.Get(), gate_depth_tex.Get(), true)) return 113;
    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu); // null blend state = default opaque
    if (!edpe::WeaponMotionTracker::isOpaqueVisibleViewmodelDraw(context.Get(), gate_depth_tex.Get(), true)) return 114;

    context->OMSetDepthStencilState(ds_weapon.Get(), 0x95u); // parked SRV/ship stencil (0x80 | 0x15)
    if (edpe::WeaponMotionTracker::isOpaqueVisibleViewmodelDraw(context.Get(), gate_depth_tex.Get(), true)) return 115;
    if (!edpe::WeaponMotionTracker::isOpaqueVisibleViewmodelDraw(context.Get(), gate_depth_tex.Get(), false)) return 116;

    context->OMSetDepthStencilState(ds_weapon.Get(), 0x15u);
    context->OMSetBlendState(bs_translucent.Get(), blend_zero, 0xFFFFFFFFu);
    if (edpe::WeaponMotionTracker::isOpaqueVisibleViewmodelDraw(context.Get(), gate_depth_tex.Get(), true)) return 117;
    context->OMSetBlendState(bs_color_masked.Get(), blend_zero, 0xFFFFFFFFu);
    if (edpe::WeaponMotionTracker::isOpaqueVisibleViewmodelDraw(context.Get(), gate_depth_tex.Get(), true)) return 118;
    context->OMSetBlendState(bs_opaque.Get(), blend_zero, 0u);
    if (edpe::WeaponMotionTracker::isOpaqueVisibleViewmodelDraw(context.Get(), gate_depth_tex.Get(), true)) return 119;
    context->OMSetBlendState(bs_opaque.Get(), blend_zero, 0xFFFFFFFFu);

    context->OMSetDepthStencilState(ds_depth_off.Get(), 0x15u);
    if (edpe::WeaponMotionTracker::isOpaqueVisibleViewmodelDraw(context.Get(), gate_depth_tex.Get(), true)) return 120;
    context->OMSetDepthStencilState(ds_stencil_ro.Get(), 0x15u);
    if (edpe::WeaponMotionTracker::isOpaqueVisibleViewmodelDraw(context.Get(), gate_depth_tex.Get(), true)) return 121;
    context->OMSetDepthStencilState(ds_weapon.Get(), 0x15u);

    context->PSSetShader(nullptr, nullptr, 0);
    if (edpe::WeaponMotionTracker::isOpaqueVisibleViewmodelDraw(context.Get(), gate_depth_tex.Get(), true)) return 122;
    context->PSSetShader(test_ps.Get(), nullptr, 0);
    context->OMSetRenderTargets(0, nullptr, gate_dsv.Get());
    if (edpe::WeaponMotionTracker::isOpaqueVisibleViewmodelDraw(context.Get(), gate_depth_tex.Get(), true)) return 123;

    // Issue #25 test 2: WeaponMotionTracker::resolve discards invisible foreground mesh
    // whose rawDepth (0.50) mismatches sceneDepth (0.20 on weapon, 0.01 on world), preserving
    // the visible weapon's true MV at (1,1) and leaving background pixels at w == 0.
    edpe::WeaponMotionTracker wm_tracker;
    if (!wm_tracker.initialize(device.Get())) return 124;

    static constexpr char kTestVsSrc[] =
        "cbuffer ShiftCb : register(b0) { float4 shiftAndZ; };\n"
        "float4 main(float4 pos : POSITION) : SV_Position {\n"
        "    return float4(pos.xy + shiftAndZ.xy, shiftAndZ.z, 1.0);\n"
        "}\n";
    ComPtr<ID3DBlob> test_vs_blob;
    ComPtr<ID3D11VertexShader> test_vs;
    if (FAILED(D3DCompile(kTestVsSrc, sizeof(kTestVsSrc) - 1, nullptr, nullptr, nullptr,
            "main", "vs_5_0", 0, 0, &test_vs_blob, nullptr)) ||
        FAILED(device->CreateVertexShader(test_vs_blob->GetBufferPointer(),
            test_vs_blob->GetBufferSize(), nullptr, &test_vs))) {
        return 125;
    }
    const std::uint64_t test_vs_hash = 0x123456789ABCDEF0ull;
    if (FAILED(test_vs->SetPrivateData(kEdpeShaderHashGuid, sizeof(test_vs_hash), &test_vs_hash)) ||
        FAILED(test_vs->SetPrivateData(kEdpeVertexBytecodeGuid,
            static_cast<UINT>(test_vs_blob->GetBufferSize()), test_vs_blob->GetBufferPointer()))) {
        return 126;
    }

    const D3D11_INPUT_ELEMENT_DESC test_il_desc{
        "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0
    };
    ComPtr<ID3D11InputLayout> test_il;
    if (FAILED(device->CreateInputLayout(&test_il_desc, 1,
            test_vs_blob->GetBufferPointer(), test_vs_blob->GetBufferSize(), &test_il))) {
        return 127;
    }

    const float test_verts[6 * 4] = {
        -1.0f, -1.0f, 0.0f, 1.0f,
        -1.0f,  3.0f, 0.0f, 1.0f,
         3.0f, -1.0f, 0.0f, 1.0f,
        -1.0f, -1.0f, 0.0f, 1.0f,
        -1.0f,  3.0f, 0.0f, 1.0f,
         3.0f, -1.0f, 0.0f, 1.0f,
    };
    const std::uint16_t test_indices[3] = {0, 1, 2};
    D3D11_BUFFER_DESC vb_desc{sizeof(test_verts), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
    D3D11_SUBRESOURCE_DATA vb_init{test_verts, 0, 0};
    D3D11_BUFFER_DESC ib_desc{sizeof(test_indices), D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER, 0, 0, 0};
    D3D11_SUBRESOURCE_DATA ib_init{test_indices, 0, 0};
    D3D11_BUFFER_DESC cb_desc{16u, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    ComPtr<ID3D11Buffer> test_vb, test_ib, test_cb;
    if (FAILED(device->CreateBuffer(&vb_desc, &vb_init, &test_vb)) ||
        FAILED(device->CreateBuffer(&ib_desc, &ib_init, &test_ib)) ||
        FAILED(device->CreateBuffer(&cb_desc, nullptr, &test_cb))) {
        return 128;
    }

    D3D11_RASTERIZER_DESC rs_none_desc{};
    rs_none_desc.FillMode = D3D11_FILL_SOLID;
    rs_none_desc.CullMode = D3D11_CULL_NONE;
    rs_none_desc.DepthClipEnable = TRUE;
    ComPtr<ID3D11RasterizerState> rs_none;
    if (FAILED(device->CreateRasterizerState(&rs_none_desc, &rs_none))) return 129;

    const D3D11_VIEWPORT full_vp{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
    ID3D11Buffer* vb_ptr = test_vb.Get();
    const UINT vb_stride = 16u;
    const UINT vb_offset = 0u;
    ID3D11Buffer* vs_cb_ptr = test_cb.Get();
    context->OMSetRenderTargets(1, gate_rtvs, gate_dsv.Get());
    context->OMSetDepthStencilState(ds_weapon.Get(), 0x15u);
    context->OMSetBlendState(bs_opaque.Get(), blend_zero, 0xFFFFFFFFu);
    context->RSSetState(rs_none.Get());
    context->RSSetViewports(1, &full_vp);
    context->IASetInputLayout(test_il.Get());
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->IASetVertexBuffers(0, 1, &vb_ptr, &vb_stride, &vb_offset);
    context->IASetIndexBuffer(test_ib.Get(), DXGI_FORMAT_R16_UINT, 0);
    context->VSSetShader(test_vs.Get(), nullptr, 0);
    context->VSSetConstantBuffers(0, 1, &vs_cb_ptr);
    context->PSSetShader(test_ps.Get(), nullptr, 0);

    auto invokeDrawIndexed = +[](ID3D11DeviceContext* ctx, UINT ic, UINT si, INT bv) {
        ctx->DrawIndexed(ic, si, bv);
    };

    // Frame 0 (previous): weapon at depth 0.20 shifted (+1.25px, -0.75px),
    // invisible foreground mesh at closer depth 0.50 shifted (+2.0px, +2.0px).
    wm_tracker.beginFrame(context.Get(), 4, 4, 0.025f, 0.025f);
    const float prev_weapon_cb[4] = {0.625f, 0.375f, 0.20f, 0.0f};
    context->UpdateSubresource(test_cb.Get(), 0, nullptr, prev_weapon_cb, 0, 0);
    if (!wm_tracker.captureDrawIndexed(context.Get(), gate_depth_tex.Get(), 3u, 0u, 0, invokeDrawIndexed, true)) {
        return 130;
    }
    const float prev_fg_cb[4] = {1.0f, -1.0f, 0.50f, 0.0f};
    context->UpdateSubresource(test_cb.Get(), 0, nullptr, prev_fg_cb, 0, 0);
    if (!wm_tracker.captureDrawIndexed(context.Get(), gate_depth_tex.Get(), 3u, 0u, 3, invokeDrawIndexed, true)) {
        return 131;
    }

    // Frame 1 (current): both unshifted at current frame.
    wm_tracker.beginFrame(context.Get(), 4, 4, 0.025f, 0.025f);
    const float cur_weapon_cb[4] = {0.0f, 0.0f, 0.20f, 0.0f};
    context->UpdateSubresource(test_cb.Get(), 0, nullptr, cur_weapon_cb, 0, 0);
    if (!wm_tracker.captureDrawIndexed(context.Get(), gate_depth_tex.Get(), 3u, 0u, 0, invokeDrawIndexed, true)) {
        return 132;
    }
    const float cur_fg_cb[4] = {0.0f, 0.0f, 0.50f, 0.0f};
    context->UpdateSubresource(test_cb.Get(), 0, nullptr, cur_fg_cb, 0, 0);
    if (!wm_tracker.captureDrawIndexed(context.Get(), gate_depth_tex.Get(), 3u, 0u, 3, invokeDrawIndexed, true)) {
        return 133;
    }

    context->OMSetRenderTargets(0, nullptr, nullptr);
    if (!wm_tracker.resolve(context.Get(), 0.0f, 0.0f, 0.0f, 0.0f, false, gate_depth_srv.Get())) {
        return 134;
    }

    D3D11_TEXTURE2D_DESC wm_rb_desc{};
    wm_rb_desc.Width = wm_rb_desc.Height = 4;
    wm_rb_desc.MipLevels = wm_rb_desc.ArraySize = 1;
    wm_rb_desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    wm_rb_desc.SampleDesc.Count = 1;
    wm_rb_desc.Usage = D3D11_USAGE_STAGING;
    wm_rb_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> wm_rb;
    if (FAILED(device->CreateTexture2D(&wm_rb_desc, nullptr, &wm_rb))) return 135;
    context->CopyResource(wm_rb.Get(), wm_tracker.weaponMotionTexture());
    if (FAILED(context->Map(wm_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 136;
    const auto* wm_out_row0 = reinterpret_cast<const std::uint16_t*>(mapped.pData);
    const auto* wm_out_row1 = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch);
    const float sky_w = DirectX::PackedVector::XMConvertHalfToFloat(wm_out_row0[3]);
    const float weap_x = DirectX::PackedVector::XMConvertHalfToFloat(wm_out_row1[4 + 0]);
    const float weap_y = DirectX::PackedVector::XMConvertHalfToFloat(wm_out_row1[4 + 1]);
    const float weap_d = DirectX::PackedVector::XMConvertHalfToFloat(wm_out_row1[4 + 2]);
    const float weap_w = DirectX::PackedVector::XMConvertHalfToFloat(wm_out_row1[4 + 3]);
    const float bg_w = DirectX::PackedVector::XMConvertHalfToFloat(wm_out_row1[8 + 3]);
    context->Unmap(wm_rb.Get(), 0);
    if (sky_w != 0.0f) return 137;
    if (bg_w != 0.0f) return 138;
    if (std::fabs(weap_w - 1.0f) >= 0.02f ||
        std::fabs(weap_x - 1.25f) >= 0.05f ||
        std::fabs(weap_y - (-0.75f)) >= 0.05f ||
        std::fabs(weap_d - 0.20f) >= 0.02f) {
        return 139;
    }

    // Issue #25 test 3: On-foot MotionPass (clampCockpit=false) treats parked SRV/ship
    // pixel (stencil 0x95 = 0x80 | 0x15, even at z=0.40m < 0.60m and with non-zero weaponMotion)
    // as World using camera-depth reprojection, not Weapon or (0,0).
    std::array<std::uint64_t, 16> srv_depths{};
    srv_depths.fill(static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.00912f)) |
                    (static_cast<std::uint64_t>(0x04u) << 32));
    srv_depths[5] = static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.0625f)) |
                    (static_cast<std::uint64_t>(0x95u) << 32); // parked SRV tire at z=0.40m
    D3D11_SUBRESOURCE_DATA srv_depth_init{srv_depths.data(), 4 * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> srv_depth_tex;
    ComPtr<ID3D11ShaderResourceView> srv_depth_view;
    if (FAILED(device->CreateTexture2D(&vm_depth_desc, &srv_depth_init, &srv_depth_tex)) ||
        FAILED(device->CreateShaderResourceView(srv_depth_tex.Get(), &view_desc, &srv_depth_view))) {
        return 140;
    }
    std::array<std::uint16_t, 16 * 4> srv_wm_pixels{};
    srv_wm_pixels[5 * 4 + 0] = DirectX::PackedVector::XMConvertFloatToHalf(4.5f);
    srv_wm_pixels[5 * 4 + 1] = DirectX::PackedVector::XMConvertFloatToHalf(-3.5f);
    srv_wm_pixels[5 * 4 + 2] = DirectX::PackedVector::XMConvertFloatToHalf(0.0625f);
    srv_wm_pixels[5 * 4 + 3] = DirectX::PackedVector::XMConvertFloatToHalf(1.0f);
    D3D11_SUBRESOURCE_DATA srv_wm_init{srv_wm_pixels.data(), 4 * 4 * sizeof(std::uint16_t), 0};
    ComPtr<ID3D11Texture2D> srv_wm_tex;
    ComPtr<ID3D11ShaderResourceView> srv_wm_view;
    if (FAILED(device->CreateTexture2D(&wm_desc, &srv_wm_init, &srv_wm_tex)) ||
        FAILED(device->CreateShaderResourceView(srv_wm_tex.Get(), nullptr, &srv_wm_view))) {
        return 141;
    }
    auto srvWalkNow = walkPrev;
    srvWalkNow.worldFromView[3] = 0.20f; // at z = 0.40m, priorPixel.x = 2.5 (on-screen), mv.x = +1.0
    float srv_expected_x = 0.0f, srv_expected_y = 0.0f;
    if (!edpe::cameraDepthMotion(srvWalkNow, walkPrev, 4, 4, 1, 1, 0.0625f,
            &srv_expected_x, &srv_expected_y)) {
        return 142;
    }
    if (!pass.render(srv_depth_view.Get(), srvWalkNow, walkPrev, 4, 4,
            0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, srv_wm_view.Get(), nullptr, nullptr, 0u,
            /*clampCockpit=*/false)) {
        return 143;
    }
    context->CopyResource(readback.Get(), pass.outputTexture());
    context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
    if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 144;
    const auto* srv_row1 = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch);
    const float srv_out_x = DirectX::PackedVector::XMConvertHalfToFloat(srv_row1[2]);
    const float srv_out_y = DirectX::PackedVector::XMConvertHalfToFloat(srv_row1[3]);
    context->Unmap(readback.Get(), 0);
    if (std::fabs(srv_out_x - srv_expected_x) >= 0.05f ||
        std::fabs(srv_out_y - srv_expected_y) >= 0.05f) {
        return 145;
    }
    if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 146;
    const std::uint8_t srv_cls = (static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[1];
    context->Unmap(cls_rb.Get(), 0);
    if (srv_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::World)) return 147;

    // Issue #25 Phase 2 test 1: WeaponMotionTracker::resolve tie-breaks overlapping
    // draws within tolerance by lowest |rawDepth - sceneDepth|, independent of draw order.
    auto bindWeaponDrawState = [&]() {
        context->OMSetRenderTargets(1, gate_rtvs, gate_dsv.Get());
        context->OMSetDepthStencilState(ds_weapon.Get(), 0x15u);
        context->OMSetBlendState(bs_opaque.Get(), blend_zero, 0xFFFFFFFFu);
        context->RSSetState(rs_none.Get());
        context->RSSetViewports(1, &full_vp);
        context->IASetInputLayout(test_il.Get());
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->IASetVertexBuffers(0, 1, &vb_ptr, &vb_stride, &vb_offset);
        context->IASetIndexBuffer(test_ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        context->VSSetShader(test_vs.Get(), nullptr, 0);
        context->VSSetConstantBuffers(0, 1, &vs_cb_ptr);
        context->PSSetShader(test_ps.Get(), nullptr, 0);
    };
    auto readWeaponMotionAt11 = [&](float& outX, float& outY, float& outD, float& outW) -> bool {
        context->CopyResource(wm_rb.Get(), wm_tracker.weaponMotionTexture());
        if (FAILED(context->Map(wm_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
        const auto* row1 = reinterpret_cast<const std::uint16_t*>(
            static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch);
        outX = DirectX::PackedVector::XMConvertHalfToFloat(row1[4 + 0]);
        outY = DirectX::PackedVector::XMConvertHalfToFloat(row1[4 + 1]);
        outD = DirectX::PackedVector::XMConvertHalfToFloat(row1[4 + 2]);
        outW = DirectX::PackedVector::XMConvertHalfToFloat(row1[4 + 3]);
        context->Unmap(wm_rb.Get(), 0);
        return true;
    };

    // Baseline frame for order-1 test: exact bv=0 shifted (+1.25px, -0.75px) at z=0.20000,
    // bogus bv=3 shifted (+2.0px, +2.0px) at z=0.20015 (within 0.2% tolerance of sceneDepth=0.20).
    bindWeaponDrawState();
    wm_tracker.beginFrame(context.Get(), 4, 4, 0.0f, 0.0f);
    const float f2_exact_cb[4] = {0.625f, 0.375f, 0.20000f, 0.0f};
    context->UpdateSubresource(test_cb.Get(), 0, nullptr, f2_exact_cb, 0, 0);
    if (!wm_tracker.captureDrawIndexed(context.Get(), gate_depth_tex.Get(), 3u, 0u, 0, invokeDrawIndexed, true)) {
        return 148;
    }
    const float f2_bogus_cb[4] = {1.0f, -1.0f, 0.20015f, 0.0f};
    context->UpdateSubresource(test_cb.Get(), 0, nullptr, f2_bogus_cb, 0, 0);
    if (!wm_tracker.captureDrawIndexed(context.Get(), gate_depth_tex.Get(), 3u, 0u, 3, invokeDrawIndexed, true)) {
        return 149;
    }
    context->OMSetRenderTargets(0, nullptr, nullptr);
    if (!wm_tracker.resolve(context.Get(), 0.0f, 0.0f, 0.0f, 0.0f, false, gate_depth_srv.Get())) {
        return 150;
    }

    // Order 1: bogus (0.20015) drawn FIRST, exact (0.20000) drawn SECOND -> exact must win.
    bindWeaponDrawState();
    wm_tracker.beginFrame(context.Get(), 4, 4, 0.0f, 0.0f);
    const float f3_bogus_cb[4] = {0.0f, 0.0f, 0.20015f, 0.0f};
    context->UpdateSubresource(test_cb.Get(), 0, nullptr, f3_bogus_cb, 0, 0);
    if (!wm_tracker.captureDrawIndexed(context.Get(), gate_depth_tex.Get(), 3u, 0u, 3, invokeDrawIndexed, true)) {
        return 151;
    }
    const float f3_exact_cb[4] = {0.0f, 0.0f, 0.20000f, 0.0f};
    context->UpdateSubresource(test_cb.Get(), 0, nullptr, f3_exact_cb, 0, 0);
    if (!wm_tracker.captureDrawIndexed(context.Get(), gate_depth_tex.Get(), 3u, 0u, 0, invokeDrawIndexed, true)) {
        return 152;
    }
    context->OMSetRenderTargets(0, nullptr, nullptr);
    if (!wm_tracker.resolve(context.Get(), 0.0f, 0.0f, 0.0f, 0.0f, false, gate_depth_srv.Get())) {
        return 153;
    }
    float tie_x = 0.0f, tie_y = 0.0f, tie_d = 0.0f, tie_w = 0.0f;
    if (!readWeaponMotionAt11(tie_x, tie_y, tie_d, tie_w)) return 154;
    if (std::fabs(tie_w - 1.0f) >= 0.02f ||
        std::fabs(tie_x - 1.25f) >= 0.05f ||
        std::fabs(tie_y - (-0.75f)) >= 0.05f ||
        std::fabs(tie_d - 0.20f) >= 0.02f) {
        return 155;
    }

    // Order 2: exact (0.20000) drawn FIRST, bogus (0.20015) drawn SECOND -> exact must STILL win.
    bindWeaponDrawState();
    wm_tracker.beginFrame(context.Get(), 4, 4, 0.0f, 0.0f);
    const float f4_exact_cb[4] = {-0.25f, -0.125f, 0.20000f, 0.0f}; // MV = (+0.50, -0.25)
    context->UpdateSubresource(test_cb.Get(), 0, nullptr, f4_exact_cb, 0, 0);
    if (!wm_tracker.captureDrawIndexed(context.Get(), gate_depth_tex.Get(), 3u, 0u, 0, invokeDrawIndexed, true)) {
        return 156;
    }
    const float f4_bogus_cb[4] = {-0.50f, -0.50f, 0.20015f, 0.0f}; // MV = (+1.00, -1.00)
    context->UpdateSubresource(test_cb.Get(), 0, nullptr, f4_bogus_cb, 0, 0);
    if (!wm_tracker.captureDrawIndexed(context.Get(), gate_depth_tex.Get(), 3u, 0u, 3, invokeDrawIndexed, true)) {
        return 157;
    }
    context->OMSetRenderTargets(0, nullptr, nullptr);
    if (!wm_tracker.resolve(context.Get(), 0.0f, 0.0f, 0.0f, 0.0f, false, gate_depth_srv.Get())) {
        return 158;
    }
    if (!readWeaponMotionAt11(tie_x, tie_y, tie_d, tie_w)) return 159;
    if (std::fabs(tie_w - 1.0f) >= 0.02f ||
        std::fabs(tie_x - 0.50f) >= 0.05f ||
        std::fabs(tie_y - (-0.25f)) >= 0.05f ||
        std::fabs(tie_d - 0.20f) >= 0.02f) {
        return 160;
    }

    // Issue #25 Phase 2 test 2: On-foot MotionPass (clampCockpit=false) heals isolated 1 px
    // weapon silhouette seam (+40, -30) at (8,8) using mutually consistent +-6px weapon probes (+2, -1).
    D3D11_TEXTURE2D_DESC depth16_desc = vm_depth_desc;
    depth16_desc.Width = 16;
    depth16_desc.Height = 16;
    std::array<std::uint64_t, 16 * 16> depths16{};
    depths16.fill(static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.20f)) |
                  (static_cast<std::uint64_t>(0x15u) << 32));
    D3D11_SUBRESOURCE_DATA depth16_init{depths16.data(), 16 * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> depth16_tex;
    ComPtr<ID3D11ShaderResourceView> depth16_view;
    if (FAILED(device->CreateTexture2D(&depth16_desc, &depth16_init, &depth16_tex)) ||
        FAILED(device->CreateShaderResourceView(depth16_tex.Get(), &view_desc, &depth16_view))) {
        return 161;
    }

    D3D11_TEXTURE2D_DESC wm16_desc = wm_desc;
    wm16_desc.Width = 16;
    wm16_desc.Height = 16;
    std::array<std::uint16_t, 16 * 16 * 4> wm16_pixels{};
    for (std::size_t i = 0; i < 16u * 16u; ++i) {
        wm16_pixels[i * 4 + 0] = DirectX::PackedVector::XMConvertFloatToHalf(2.0f);
        wm16_pixels[i * 4 + 1] = DirectX::PackedVector::XMConvertFloatToHalf(-1.0f);
        wm16_pixels[i * 4 + 2] = DirectX::PackedVector::XMConvertFloatToHalf(0.20f);
        wm16_pixels[i * 4 + 3] = DirectX::PackedVector::XMConvertFloatToHalf(1.0f);
    }
    const std::size_t seam_idx = 8u * 16u + 8u;
    wm16_pixels[seam_idx * 4 + 0] = DirectX::PackedVector::XMConvertFloatToHalf(40.0f);
    wm16_pixels[seam_idx * 4 + 1] = DirectX::PackedVector::XMConvertFloatToHalf(-30.0f);
    D3D11_SUBRESOURCE_DATA wm16_init{wm16_pixels.data(), 16 * 4 * sizeof(std::uint16_t), 0};
    ComPtr<ID3D11Texture2D> wm16_tex;
    ComPtr<ID3D11ShaderResourceView> wm16_view;
    if (FAILED(device->CreateTexture2D(&wm16_desc, &wm16_init, &wm16_tex)) ||
        FAILED(device->CreateShaderResourceView(wm16_tex.Get(), nullptr, &wm16_view))) {
        return 162;
    }

    if (!pass.render(depth16_view.Get(), walkPrev, walkPrev, 16, 16,
            0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, wm16_view.Get(), nullptr, nullptr, 0u,
            /*clampCockpit=*/false)) {
        return 163;
    }

    D3D11_TEXTURE2D_DESC out16_rb_desc{}, cls16_rb_desc{};
    readback->GetDesc(&out16_rb_desc);
    out16_rb_desc.Width = 16;
    out16_rb_desc.Height = 16;
    cls_rb->GetDesc(&cls16_rb_desc);
    cls16_rb_desc.Width = 16;
    cls16_rb_desc.Height = 16;
    ComPtr<ID3D11Texture2D> out16_rb, cls16_rb;
    if (FAILED(device->CreateTexture2D(&out16_rb_desc, nullptr, &out16_rb)) ||
        FAILED(device->CreateTexture2D(&cls16_rb_desc, nullptr, &cls16_rb))) {
        return 164;
    }
    context->CopyResource(out16_rb.Get(), pass.outputTexture());
    context->CopyResource(cls16_rb.Get(), pass.pixelClassTexture());
    if (FAILED(context->Map(out16_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 165;
    const auto* out16_row8 = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(mapped.pData) + 8 * mapped.RowPitch);
    const float seam_out_x = DirectX::PackedVector::XMConvertHalfToFloat(out16_row8[8 * 2 + 0]);
    const float seam_out_y = DirectX::PackedVector::XMConvertHalfToFloat(out16_row8[8 * 2 + 1]);
    context->Unmap(out16_rb.Get(), 0);
    if (std::fabs(seam_out_x - 2.0f) >= 0.05f ||
        std::fabs(seam_out_y - (-1.0f)) >= 0.05f) {
        return 166;
    }
    if (FAILED(context->Map(cls16_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 167;
    const std::uint8_t seam_cls =
        (static_cast<const std::uint8_t*>(mapped.pData) + 8 * mapped.RowPitch)[8];
    context->Unmap(cls16_rb.Get(), 0);
    if (seam_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Weapon)) return 168;

    // Issue #36 regression test: On-foot world character/corpse pixel with stencil 0x10
    // at world distance (z = 2.5m >= 0.60m) must use world camera-depth reprojection
    // (World class) rather than clamping to (0,0) Weapon or taking stale WeaponMotion.
    std::array<std::uint64_t, 16> corpse_depths{};
    corpse_depths.fill(static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.01f)) |
                       (static_cast<std::uint64_t>(0x04u) << 32)); // ground at z=2.5m
    corpse_depths[5] = static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.01f)) |
                       (static_cast<std::uint64_t>(0x14u) << 32); // Flight Suit corpse at z=2.5m (stencil 0x10)
    D3D11_SUBRESOURCE_DATA corpse_init{corpse_depths.data(), 4 * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> corpse_tex;
    ComPtr<ID3D11ShaderResourceView> corpse_srv;
    if (FAILED(device->CreateTexture2D(&vm_depth_desc, &corpse_init, &corpse_tex)) ||
        FAILED(device->CreateShaderResourceView(corpse_tex.Get(), &view_desc, &corpse_srv))) {
        return 169;
    }
    float corpse_expected_x = 0.0f, corpse_expected_y = 0.0f;
    if (!edpe::cameraDepthMotion(walkNow, walkPrev, 4, 4, 1, 1, 0.01f,
            &corpse_expected_x, &corpse_expected_y)) {
        return 170;
    }
    // Case A: without WeaponMotion (on-foot stencil fallback must NOT clamp z>=0.60m to (0,0)).
    if (!pass.render(corpse_srv.Get(), walkNow, walkPrev, 4, 4,
            0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, nullptr, nullptr, nullptr, 0u,
            /*clampCockpit=*/false)) {
        return 171;
    }
    context->CopyResource(readback.Get(), pass.outputTexture());
    context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
    if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 172;
    const auto* corpse_row1 = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch);
    const float corpse_a_x = DirectX::PackedVector::XMConvertHalfToFloat(corpse_row1[2]);
    const float corpse_a_y = DirectX::PackedVector::XMConvertHalfToFloat(corpse_row1[3]);
    context->Unmap(readback.Get(), 0);
    if (std::fabs(corpse_a_x - corpse_expected_x) >= 0.05f ||
        std::fabs(corpse_a_y - corpse_expected_y) >= 0.05f) {
        return 173;
    }
    if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 174;
    const std::uint8_t corpse_a_cls = (static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[1];
    context->Unmap(cls_rb.Get(), 0);
    if (corpse_a_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::World)) return 175;

    // Case B: with non-zero WeaponMotion (tryWeaponOverride must NOT override z>=0.60m on foot).
    if (!pass.render(corpse_srv.Get(), walkNow, walkPrev, 4, 4,
            0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, srv_wm_view.Get(), nullptr, nullptr, 0u,
            /*clampCockpit=*/false)) {
        return 176;
    }
    context->CopyResource(readback.Get(), pass.outputTexture());
    context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
    if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 177;
    const auto* corpse_b_row1 = reinterpret_cast<const std::uint16_t*>(
        static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch);
    const float corpse_b_x = DirectX::PackedVector::XMConvertHalfToFloat(corpse_b_row1[2]);
    const float corpse_b_y = DirectX::PackedVector::XMConvertHalfToFloat(corpse_b_row1[3]);
    context->Unmap(readback.Get(), 0);
    if (std::fabs(corpse_b_x - corpse_expected_x) >= 0.05f ||
        std::fabs(corpse_b_y - corpse_expected_y) >= 0.05f) {
        return 178;
    }
    if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 179;
    const std::uint8_t corpse_b_cls = (static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[1];
    context->Unmap(cls_rb.Get(), 0);
    if (corpse_b_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::World)) return 180;

    // RTV3 emissive reactive mask test: bright HDR emissive on world pixels triggers
    // high OutReactive (>= 0.78), non-emissive world pixels stay ~0, and static cockpit
    // emissive lamps (stencil 0x80 -> kClassCockpitStatic) stay ~0.
    std::array<std::uint64_t, 16> em_depths{};
    em_depths.fill(static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.01f)) |
                   (static_cast<std::uint64_t>(0x04u) << 32)); // World pixels
    em_depths[1 * 4 + 2] = static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.25f)) |
                           (static_cast<std::uint64_t>(0x80u) << 32); // Cockpit lamp
    D3D11_SUBRESOURCE_DATA em_depth_init{em_depths.data(), 4 * sizeof(std::uint64_t), 0};
    ComPtr<ID3D11Texture2D> em_depth_tex;
    ComPtr<ID3D11ShaderResourceView> em_depth_srv;
    if (FAILED(device->CreateTexture2D(&vm_depth_desc, &em_depth_init, &em_depth_tex)) ||
        FAILED(device->CreateShaderResourceView(em_depth_tex.Get(), &view_desc, &em_depth_srv))) {
        return 181;
    }

    std::array<DirectX::PackedVector::XMFLOAT3PK, 16> em_pixels{};
    for (auto& px : em_pixels) px = DirectX::PackedVector::XMFLOAT3PK(0.0f, 0.0f, 0.0f);
    em_pixels[1 * 4 + 1] = DirectX::PackedVector::XMFLOAT3PK(3.0f, 1.5f, 0.2f); // World emissive thruster
    em_pixels[1 * 4 + 2] = DirectX::PackedVector::XMFLOAT3PK(3.0f, 1.5f, 0.2f); // Static cockpit lamp
    D3D11_TEXTURE2D_DESC rtv3_desc{};
    rtv3_desc.Width = 4;
    rtv3_desc.Height = 4;
    rtv3_desc.MipLevels = rtv3_desc.ArraySize = 1;
    rtv3_desc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
    rtv3_desc.SampleDesc.Count = 1;
    rtv3_desc.Usage = D3D11_USAGE_DEFAULT;
    rtv3_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA rtv3_init{em_pixels.data(), 4 * sizeof(DirectX::PackedVector::XMFLOAT3PK), 0};
    ComPtr<ID3D11Texture2D> rtv3_tex;
    ComPtr<ID3D11ShaderResourceView> rtv3_srv;
    if (FAILED(device->CreateTexture2D(&rtv3_desc, &rtv3_init, &rtv3_tex)) ||
        FAILED(device->CreateShaderResourceView(rtv3_tex.Get(), nullptr, &rtv3_srv))) {
        return 182;
    }

    if (!pass.render(em_depth_srv.Get(), walkPrev, walkPrev, 4, 4,
            0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, nullptr, nullptr, nullptr, 0u,
            /*clampCockpit=*/true, /*enableReactiveOutput=*/true, /*inSrv=*/false,
            rtv3_srv.Get()) ||
        !pass.reactiveMaskTexture()) {
        return 183;
    }

    D3D11_TEXTURE2D_DESC react_rb_desc{};
    react_rb_desc.Width = 4;
    react_rb_desc.Height = 4;
    react_rb_desc.MipLevels = react_rb_desc.ArraySize = 1;
    react_rb_desc.Format = DXGI_FORMAT_R8_UNORM;
    react_rb_desc.SampleDesc.Count = 1;
    react_rb_desc.Usage = D3D11_USAGE_STAGING;
    react_rb_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> react_rb;
    if (FAILED(device->CreateTexture2D(&react_rb_desc, nullptr, &react_rb))) return 184;
    context->CopyResource(react_rb.Get(), pass.reactiveMaskTexture());
    if (FAILED(context->Map(react_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 185;
    const auto* r_row1 = static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch;
    const float r_bg = static_cast<float>(r_row1[0]) / 255.0f;
    const float r_world_em = static_cast<float>(r_row1[1]) / 255.0f;
    const float r_cockpit_em = static_cast<float>(r_row1[2]) / 255.0f;
    context->Unmap(react_rb.Get(), 0);
    if (r_bg > 0.02f || r_world_em < 0.78f || r_cockpit_em > 0.02f) {
        return 186;
    }

    // Dynamic emissiveReactiveScale (prev0.w = 0.50f) scales world emissive reactive weight
    // proportionally (~0.50) while preserving zero reactive response on bg and static cockpit.
    if (!pass.render(em_depth_srv.Get(), walkPrev, walkPrev, 4, 4,
            0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
            /*preserveContextState=*/true, /*zeroTranslation=*/false,
            /*enableClassOutput=*/true, nullptr, nullptr, nullptr, 0u,
            /*clampCockpit=*/true, /*enableReactiveOutput=*/true, /*inSrv=*/false,
            rtv3_srv.Get(), /*emissiveReactiveScale=*/0.50f) ||
        !pass.reactiveMaskTexture()) {
        return 187;
    }
    context->CopyResource(react_rb.Get(), pass.reactiveMaskTexture());
    if (FAILED(context->Map(react_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 188;
    const auto* r2_row1 = static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch;
    const float r2_bg = static_cast<float>(r2_row1[0]) / 255.0f;
    const float r2_world_em = static_cast<float>(r2_row1[1]) / 255.0f;
    const float r2_cockpit_em = static_cast<float>(r2_row1[2]) / 255.0f;
    context->Unmap(react_rb.Get(), 0);
    if (r2_bg > 0.02f || r2_world_em < 0.45f || r2_world_em > 0.55f || r2_cockpit_em > 0.02f) {
        return 189;
    }

    // Skinned NPC Stream-Output motion override test:
    // 1) Verify known skinned NPC VS hash classification.
    if (!edpe::isSkinnedNpcVertexShader(0xD99AFDC250D19A3Full) ||
        !edpe::isSkinnedNpcVertexShader(0x3A1F9455F5460BC6ull) ||
        !edpe::isSkinnedNpcVertexShader(0xA6A39338C06E03A1ull) ||
        !edpe::isSkinnedNpcVertexShader(0x2046C2F60892FFB1ull) ||
        !edpe::isSkinnedNpcVertexShader(0x33A5025C48FC8259ull) ||
        !edpe::isSkinnedNpcVertexShader(0xDB14AF2F2F33D220ull) ||
        edpe::isSkinnedNpcVertexShader(0x123456789ABCDEF0ull)) {
        return 190;
    }
    // 2) Verify WeaponMotionTracker::resolve tags isSkinnedNpc=true draws with w=2.0
    //    and MotionPass applies exact NPC MV (class=Weapon, reactive=0) on world pixels.
    {
        edpe::WeaponMotionTracker npc_tracker;
        if (!npc_tracker.initialize(device.Get())) return 191;
        const edpe::WeaponDrawIdentity npc_id{1u, 0x12340056u, 6u, 1u};
        const float npc_d = 0.01f;
        const std::array<float, 24> prev_quad = {
            -1.0f,  1.0f, npc_d, 1.0f,
             1.0f,  1.0f, npc_d, 1.0f,
            -1.0f, -1.0f, npc_d, 1.0f,
             1.0f,  1.0f, npc_d, 1.0f,
             1.0f, -1.0f, npc_d, 1.0f,
            -1.0f, -1.0f, npc_d, 1.0f,
        };
        // Shift current quad +1.0 px in X (NDC +0.5 on 4x4 target) -> expected MV = (-1.0, 0.0)
        const std::array<float, 24> cur_quad = {
            -0.5f,  1.0f, npc_d, 1.0f,
             1.5f,  1.0f, npc_d, 1.0f,
            -0.5f, -1.0f, npc_d, 1.0f,
             1.5f,  1.0f, npc_d, 1.0f,
             1.5f, -1.0f, npc_d, 1.0f,
            -0.5f, -1.0f, npc_d, 1.0f,
        };
        const D3D11_BOX quad_box{0u, 0u, 0u, static_cast<UINT>(sizeof(prev_quad)), 1u, 1u};
        npc_tracker.beginFrame(context.Get(), 4, 4, 0.025f, 0.025f);
        uint32_t off0 = 0;
        if (!npc_tracker.recordCapturedDraw(npc_id, 6u, &off0, true)) return 192;
        context->UpdateSubresource(npc_tracker.currentSoBuffer(), 0, &quad_box, prev_quad.data(), 0, 0);

        npc_tracker.beginFrame(context.Get(), 4, 4, 0.025f, 0.025f);
        uint32_t off1 = 0;
        if (!npc_tracker.recordCapturedDraw(npc_id, 6u, &off1, true)) return 193;
        context->UpdateSubresource(npc_tracker.currentSoBuffer(), 0, &quad_box, cur_quad.data(), 0, 0);

        if (!npc_tracker.resolve(context.Get(), 0.0f, 0.0f, 0.0f, 0.0f, false, em_depth_srv.Get()) ||
            npc_tracker.matchedNpcDrawCount() != 1u || !npc_tracker.weaponMotionSrv()) {
            return 194;
        }
        if (!pass.render(em_depth_srv.Get(), walkPrev, walkPrev, 4, 4,
                0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
                /*preserveContextState=*/true, /*zeroTranslation=*/false,
                /*enableClassOutput=*/true, npc_tracker.weaponMotionSrv(), nullptr, nullptr, 0u,
                /*clampCockpit=*/false, /*enableReactiveOutput=*/true, /*inSrv=*/false,
                nullptr) ||
            !pass.outputTexture() || !pass.pixelClassTexture()) {
            return 195;
        }
        context->CopyResource(readback.Get(), pass.outputTexture());
        if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 196;
        const auto* npc_row = reinterpret_cast<const std::uint16_t*>(
            static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch);
        const float npc_mvx = DirectX::PackedVector::XMConvertHalfToFloat(npc_row[1 * 2 + 0]);
        const float npc_mvy = DirectX::PackedVector::XMConvertHalfToFloat(npc_row[1 * 2 + 1]);
        context->Unmap(readback.Get(), 0);
        if (std::fabs(npc_mvx - (-1.0f)) > 0.05f || std::fabs(npc_mvy) > 0.05f) {
            return 197;
        }
        context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
        if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 198;
        const std::uint8_t npc_cls = (static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[1];
        context->Unmap(cls_rb.Get(), 0);
        if (npc_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Weapon)) {
            return 199;
        }

        // Stationary npcWm pixel (wm.w == 2.0, npcWm.xy == worldMv == (0,0)) must remain kClassWorld.
        npc_tracker.beginFrame(context.Get(), 4, 4, 0.025f, 0.025f);
        uint32_t off2 = 0;
        if (!npc_tracker.recordCapturedDraw(npc_id, 6u, &off2, true)) return 612;
        context->UpdateSubresource(npc_tracker.currentSoBuffer(), 0, &quad_box, cur_quad.data(), 0, 0);
        if (!npc_tracker.resolve(context.Get(), 0.0f, 0.0f, 0.0f, 0.0f, false, em_depth_srv.Get()) ||
            npc_tracker.matchedNpcDrawCount() != 1u || !npc_tracker.weaponMotionSrv()) {
            return 613;
        }
        if (!pass.render(em_depth_srv.Get(), walkPrev, walkPrev, 4, 4,
                0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
                /*preserveContextState=*/true, /*zeroTranslation=*/false,
                /*enableClassOutput=*/true, npc_tracker.weaponMotionSrv(), nullptr, nullptr, 0u,
                /*clampCockpit=*/false, /*enableReactiveOutput=*/true, /*inSrv=*/false,
                nullptr) ||
            !pass.outputTexture() || !pass.pixelClassTexture()) {
            return 614;
        }
        context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
        if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 615;
        const std::uint8_t static_npc_cls = (static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[1];
        context->Unmap(cls_rb.Get(), 0);
        if (static_npc_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::World)) {
            return 616;
        }

        // Disoccluded & world-matched regression with prevSceneDepth (hasPrevDepth = true):
        // (a) Stationary npcWm (relObjSq == 0) on a !worldMatches pixel stays kClassDisoccluded.
        // (b) Swapped/bogus +3px npcWm (relObjSq > 1.0) when worldMatches == true and destination
        //     mismatches prevSceneDepth is rejected and stays kClassWorld.
        // (c) Valid moving +3px npcWm on a !worldMatches pixel resolves as kClassWeapon.
        std::array<std::uint64_t, 16> prev_npc_mismatch_depths{};
        prev_npc_mismatch_depths.fill(static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.25f)) |
                                      (static_cast<std::uint64_t>(0x04u) << 32));
        D3D11_SUBRESOURCE_DATA prev_npc_mismatch_init{prev_npc_mismatch_depths.data(), 4 * sizeof(std::uint64_t), 0};
        ComPtr<ID3D11Texture2D> prev_npc_mismatch_tex;
        ComPtr<ID3D11ShaderResourceView> prev_npc_mismatch_srv;
        if (FAILED(device->CreateTexture2D(&vm_depth_desc, &prev_npc_mismatch_init, &prev_npc_mismatch_tex)) ||
            FAILED(device->CreateShaderResourceView(prev_npc_mismatch_tex.Get(), &view_desc, &prev_npc_mismatch_srv))) {
            return 617;
        }
        // (a) Stationary npcWm + !worldMatches at pixel (0, 1) -> must remain kClassDisoccluded.
        if (!pass.render(em_depth_srv.Get(), walkPrev, walkPrev, 4, 4,
                0.0f, 0.0f, 0.0f, 0.0f, false, prev_npc_mismatch_srv.Get(),
                /*preserveContextState=*/true, /*zeroTranslation=*/false,
                /*enableClassOutput=*/true, npc_tracker.weaponMotionSrv(), nullptr, nullptr, 0u,
                /*clampCockpit=*/false, /*enableReactiveOutput=*/true, /*inSrv=*/false,
                nullptr) ||
            !pass.pixelClassTexture()) {
            return 618;
        }
        context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
        if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 619;
        const std::uint8_t static_disoccl_cls = (static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[0];
        context->Unmap(cls_rb.Get(), 0);
        if (static_disoccl_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Disoccluded)) {
            return 620;
        }

        // Fast-moving +3.0 px npcWm (prev_quad shifted +1.5 NDC relative to cur_quad) -> relObjSq = 9.0 > 4.0.
        const std::array<float, 24> prev_fast_quad = {
            0.5f,  1.0f, npc_d, 1.0f,
            2.5f,  1.0f, npc_d, 1.0f,
            0.5f, -1.0f, npc_d, 1.0f,
            2.5f,  1.0f, npc_d, 1.0f,
            2.5f, -1.0f, npc_d, 1.0f,
            0.5f, -1.0f, npc_d, 1.0f,
        };
        npc_tracker.beginFrame(context.Get(), 4, 4, 0.025f, 0.025f);
        uint32_t off3 = 0;
        if (!npc_tracker.recordCapturedDraw(npc_id, 6u, &off3, true)) return 621;
        context->UpdateSubresource(npc_tracker.currentSoBuffer(), 0, &quad_box, prev_fast_quad.data(), 0, 0);
        npc_tracker.beginFrame(context.Get(), 4, 4, 0.025f, 0.025f);
        uint32_t off4 = 0;
        if (!npc_tracker.recordCapturedDraw(npc_id, 6u, &off4, true)) return 622;
        context->UpdateSubresource(npc_tracker.currentSoBuffer(), 0, &quad_box, prev_quad.data(), 0, 0);
        if (!npc_tracker.resolve(context.Get(), 0.0f, 0.0f, 0.0f, 0.0f, false, em_depth_srv.Get()) ||
            npc_tracker.matchedNpcDrawCount() != 1u || !npc_tracker.weaponMotionSrv()) {
            return 623;
        }
        // (b) Swapped/bogus +3px npcWm at (0, 1) when worldMatches == true (prevSceneDepth = 0.01f at (0, 1),
        //     0.25f at destination col 3) -> rejected cleanly into kClassWorld.
        prev_npc_mismatch_depths[1 * 4 + 0] = static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.01f)) |
                                             (static_cast<std::uint64_t>(0x04u) << 32);
        ComPtr<ID3D11Texture2D> prev_npc_world_tex;
        ComPtr<ID3D11ShaderResourceView> prev_npc_world_srv;
        if (FAILED(device->CreateTexture2D(&vm_depth_desc, &prev_npc_mismatch_init, &prev_npc_world_tex)) ||
            FAILED(device->CreateShaderResourceView(prev_npc_world_tex.Get(), &view_desc, &prev_npc_world_srv))) {
            return 624;
        }
        if (!pass.render(em_depth_srv.Get(), walkPrev, walkPrev, 4, 4,
                0.0f, 0.0f, 0.0f, 0.0f, false, prev_npc_world_srv.Get(),
                /*preserveContextState=*/true, /*zeroTranslation=*/false,
                /*enableClassOutput=*/true, npc_tracker.weaponMotionSrv(), nullptr, nullptr, 0u,
                /*clampCockpit=*/false, /*enableReactiveOutput=*/true, /*inSrv=*/false,
                nullptr) ||
            !pass.pixelClassTexture()) {
            return 625;
        }
        context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
        if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 626;
        const std::uint8_t bogus_npc_cls = (static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[0];
        context->Unmap(cls_rb.Get(), 0);
        if (bogus_npc_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::World)) {
            return 627;
        }

        // (c) Valid +3px npcWm at (0, 1) on a !worldMatches pixel -> resolves as kClassWeapon.
        prev_npc_mismatch_depths[1 * 4 + 0] = static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.25f)) |
                                             (static_cast<std::uint64_t>(0x04u) << 32);
        prev_npc_mismatch_depths[1 * 4 + 3] = static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.01f)) |
                                             (static_cast<std::uint64_t>(0x04u) << 32);
        prev_npc_mismatch_depths[2 * 4 + 3] = prev_npc_mismatch_depths[1 * 4 + 3];
        ComPtr<ID3D11Texture2D> prev_npc_match_tex;
        ComPtr<ID3D11ShaderResourceView> prev_npc_match_srv;
        if (FAILED(device->CreateTexture2D(&vm_depth_desc, &prev_npc_mismatch_init, &prev_npc_match_tex)) ||
            FAILED(device->CreateShaderResourceView(prev_npc_match_tex.Get(), &view_desc, &prev_npc_match_srv))) {
            return 628;
        }
        if (!pass.render(em_depth_srv.Get(), walkPrev, walkPrev, 4, 4,
                0.0f, 0.0f, 0.0f, 0.0f, false, prev_npc_match_srv.Get(),
                /*preserveContextState=*/true, /*zeroTranslation=*/false,
                /*enableClassOutput=*/true, npc_tracker.weaponMotionSrv(), nullptr, nullptr, 0u,
                /*clampCockpit=*/false, /*enableReactiveOutput=*/true, /*inSrv=*/false,
                nullptr) ||
            !pass.pixelClassTexture()) {
            return 629;
        }
        context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
        if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 630;
        const std::uint8_t valid_fast_npc_cls = (static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[0];
        context->Unmap(cls_rb.Get(), 0);
        if (valid_fast_npc_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Weapon)) {
            return 631;
        }

        // (d) Corridor wall occlusion guard: skinned NPC 0.10% behind a solid wall (sceneD = 0.0025f,
        //     NPC rawDepth = 0.0024975f) must be discarded by WeaponMotionTracker::resolve so it
        //     never bleeds cyan onto sloped corridor walls, while exact-depth NPC passes as kClassWeapon.
        std::array<std::uint64_t, 16> wall_depths{};
        wall_depths.fill(static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.0025f)) |
                         (static_cast<std::uint64_t>(0x04u) << 32));
        D3D11_SUBRESOURCE_DATA wall_init{wall_depths.data(), 4 * sizeof(std::uint64_t), 0};
        ComPtr<ID3D11Texture2D> wall_tex;
        ComPtr<ID3D11ShaderResourceView> wall_srv;
        if (FAILED(device->CreateTexture2D(&vm_depth_desc, &wall_init, &wall_tex)) ||
            FAILED(device->CreateShaderResourceView(wall_tex.Get(), &view_desc, &wall_srv))) {
            return 632;
        }
        auto fillQuad = [](float xShift, float zVal) {
            return std::array<float, 24>{
                -1.0f + xShift,  1.0f, zVal, 1.0f,
                 1.0f + xShift,  1.0f, zVal, 1.0f,
                -1.0f + xShift, -1.0f, zVal, 1.0f,
                 1.0f + xShift,  1.0f, zVal, 1.0f,
                 1.0f + xShift, -1.0f, zVal, 1.0f,
                -1.0f + xShift, -1.0f, zVal, 1.0f,
            };
        };
        const auto occl_prev = fillQuad(0.0f, 0.0024975f);
        const auto occl_cur  = fillQuad(0.5f, 0.0024975f); // -1 px MV, 0.10% behind wall
        npc_tracker.beginFrame(context.Get(), 4, 4, 0.025f, 0.025f);
        uint32_t off5 = 0;
        if (!npc_tracker.recordCapturedDraw(npc_id, 6u, &off5, true)) return 633;
        context->UpdateSubresource(npc_tracker.currentSoBuffer(), 0, &quad_box, occl_prev.data(), 0, 0);
        npc_tracker.beginFrame(context.Get(), 4, 4, 0.025f, 0.025f);
        uint32_t off6 = 0;
        if (!npc_tracker.recordCapturedDraw(npc_id, 6u, &off6, true)) return 634;
        context->UpdateSubresource(npc_tracker.currentSoBuffer(), 0, &quad_box, occl_cur.data(), 0, 0);
        if (!npc_tracker.resolve(context.Get(), 0.0f, 0.0f, 0.0f, 0.0f, false, wall_srv.Get()) ||
            !npc_tracker.weaponMotionSrv()) {
            return 635;
        }
        if (!pass.render(wall_srv.Get(), walkPrev, walkPrev, 4, 4,
                0.0f, 0.0f, 0.0f, 0.0f, false, wall_srv.Get(),
                /*preserveContextState=*/true, /*zeroTranslation=*/false,
                /*enableClassOutput=*/true, npc_tracker.weaponMotionSrv(), nullptr, nullptr, 0u,
                /*clampCockpit=*/false, /*enableReactiveOutput=*/true, /*inSrv=*/false,
                nullptr) ||
            !pass.pixelClassTexture()) {
            return 636;
        }
        context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
        if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 637;
        const std::uint8_t occl_cls = (static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[1];
        context->Unmap(cls_rb.Get(), 0);
        if (occl_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::World)) {
            return 638;
        }

        const auto vis_prev = fillQuad(0.0f, 0.0025f);
        const auto vis_cur  = fillQuad(0.5f, 0.0025f); // -1 px MV at exact wall depth
        npc_tracker.beginFrame(context.Get(), 4, 4, 0.025f, 0.025f);
        uint32_t off7 = 0;
        if (!npc_tracker.recordCapturedDraw(npc_id, 6u, &off7, true)) return 639;
        context->UpdateSubresource(npc_tracker.currentSoBuffer(), 0, &quad_box, vis_prev.data(), 0, 0);
        npc_tracker.beginFrame(context.Get(), 4, 4, 0.025f, 0.025f);
        uint32_t off8 = 0;
        if (!npc_tracker.recordCapturedDraw(npc_id, 6u, &off8, true)) return 640;
        context->UpdateSubresource(npc_tracker.currentSoBuffer(), 0, &quad_box, vis_cur.data(), 0, 0);
        if (!npc_tracker.resolve(context.Get(), 0.0f, 0.0f, 0.0f, 0.0f, false, wall_srv.Get()) ||
            !npc_tracker.weaponMotionSrv()) {
            return 641;
        }
        if (!pass.render(wall_srv.Get(), walkPrev, walkPrev, 4, 4,
                0.0f, 0.0f, 0.0f, 0.0f, false, wall_srv.Get(),
                /*preserveContextState=*/true, /*zeroTranslation=*/false,
                /*enableClassOutput=*/true, npc_tracker.weaponMotionSrv(), nullptr, nullptr, 0u,
                /*clampCockpit=*/false, /*enableReactiveOutput=*/true, /*inSrv=*/false,
                nullptr) ||
            !pass.outputTexture() || !pass.pixelClassTexture()) {
            return 642;
        }
        context->CopyResource(readback.Get(), pass.outputTexture());
        if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 643;
        const auto* vis_row = reinterpret_cast<const std::uint16_t*>(
            static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch);
        const float vis_mvx = DirectX::PackedVector::XMConvertHalfToFloat(vis_row[1 * 2 + 0]);
        const float vis_mvy = DirectX::PackedVector::XMConvertHalfToFloat(vis_row[1 * 2 + 1]);
        context->Unmap(readback.Get(), 0);
        if (std::fabs(vis_mvx - (-1.0f)) > 0.05f || std::fabs(vis_mvy) > 0.05f) {
            return 644;
        }
        context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
        if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 645;
        const std::uint8_t vis_cls = (static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[1];
        context->Unmap(cls_rb.Get(), 0);
        if (vis_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Weapon)) {
            return 646;
        }

        // (e) Slow subpixel character motion (0.10 px/f, relObjSq = 0.01 < 0.0625) and stationary
        //     verified skinned character coverage (coverageTag == 3.0):
        //     - Generic t33+t38 (tag 2.0) moving at 0.10 px/f now resolves as kClassWeapon with
        //       exact 0.10 px MV instead of falling back to worldMv (0.0) and blurring.
        //     - Verified skinned character (tag 3.0) stays kClassWeapon even when stationary
        //       (relObjSq == 0) if worldMatches, while still preserving kClassDisoccluded when
        //       newly revealed behind an occluder (!worldMatches).
        const auto slow_prev = fillQuad(0.0f, 0.0025f);
        const auto slow_cur  = fillQuad(-0.05f, 0.0025f); // +0.10 px MV on 4px viewport
        npc_tracker.beginFrame(context.Get(), 4, 4, 0.025f, 0.025f);
        uint32_t off9 = 0;
        if (!npc_tracker.recordCapturedDraw(npc_id, 6u, &off9, true, false)) return 647;
        context->UpdateSubresource(npc_tracker.currentSoBuffer(), 0, &quad_box, slow_prev.data(), 0, 0);
        npc_tracker.beginFrame(context.Get(), 4, 4, 0.025f, 0.025f);
        uint32_t off10 = 0;
        if (!npc_tracker.recordCapturedDraw(npc_id, 6u, &off10, true, false)) return 648;
        context->UpdateSubresource(npc_tracker.currentSoBuffer(), 0, &quad_box, slow_cur.data(), 0, 0);
        if (!npc_tracker.resolve(context.Get(), 0.0f, 0.0f, 0.0f, 0.0f, false, wall_srv.Get()) ||
            !npc_tracker.weaponMotionSrv()) {
            return 649;
        }
        if (!pass.render(wall_srv.Get(), walkPrev, walkPrev, 4, 4,
                0.0f, 0.0f, 0.0f, 0.0f, false, wall_srv.Get(),
                /*preserveContextState=*/true, /*zeroTranslation=*/false,
                /*enableClassOutput=*/true, npc_tracker.weaponMotionSrv(), nullptr, nullptr, 0u,
                /*clampCockpit=*/false, /*enableReactiveOutput=*/true, /*inSrv=*/false,
                nullptr) ||
            !pass.outputTexture() || !pass.pixelClassTexture()) {
            return 650;
        }
        context->CopyResource(readback.Get(), pass.outputTexture());
        if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 651;
        const auto* slow_row = reinterpret_cast<const std::uint16_t*>(
            static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch);
        const float slow_mvx = DirectX::PackedVector::XMConvertHalfToFloat(slow_row[1 * 2 + 0]);
        const float slow_mvy = DirectX::PackedVector::XMConvertHalfToFloat(slow_row[1 * 2 + 1]);
        context->Unmap(readback.Get(), 0);
        if (std::fabs(slow_mvx - 0.10f) > 0.02f || std::fabs(slow_mvy) > 0.02f) {
            return 652;
        }
        context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
        if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 653;
        const std::uint8_t slow_cls = (static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[1];
        context->Unmap(cls_rb.Get(), 0);
        if (slow_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Weapon)) {
            return 654;
        }

        // Verified skinned character (isKnownSkinnedNpc = true -> coverageTag == 3.0) stationary:
        npc_tracker.beginFrame(context.Get(), 4, 4, 0.025f, 0.025f);
        uint32_t off11 = 0;
        if (!npc_tracker.recordCapturedDraw(npc_id, 6u, &off11, true, true)) return 655;
        context->UpdateSubresource(npc_tracker.currentSoBuffer(), 0, &quad_box, slow_prev.data(), 0, 0);
        npc_tracker.beginFrame(context.Get(), 4, 4, 0.025f, 0.025f);
        uint32_t off12 = 0;
        if (!npc_tracker.recordCapturedDraw(npc_id, 6u, &off12, true, true)) return 656;
        context->UpdateSubresource(npc_tracker.currentSoBuffer(), 0, &quad_box, slow_prev.data(), 0, 0);
        if (!npc_tracker.resolve(context.Get(), 0.0f, 0.0f, 0.0f, 0.0f, false, wall_srv.Get()) ||
            !npc_tracker.weaponMotionSrv()) {
            return 657;
        }
        // Stationary known character with matching prevSceneDepth -> kClassWeapon (full coverage).
        if (!pass.render(wall_srv.Get(), walkPrev, walkPrev, 4, 4,
                0.0f, 0.0f, 0.0f, 0.0f, false, wall_srv.Get(),
                /*preserveContextState=*/true, /*zeroTranslation=*/false,
                /*enableClassOutput=*/true, npc_tracker.weaponMotionSrv(), nullptr, nullptr, 0u,
                /*clampCockpit=*/false, /*enableReactiveOutput=*/true, /*inSrv=*/false,
                nullptr) ||
            !pass.pixelClassTexture()) {
            return 658;
        }
        context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
        if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 659;
        const std::uint8_t known_static_cls = (static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[1];
        context->Unmap(cls_rb.Get(), 0);
        if (known_static_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Weapon)) {
            return 660;
        }
        // Stationary known character revealed behind a closer occluder (!worldMatches, prevDepth=0.25 > 0.0025)
        // stays covered as kClassWeapon while still raising OutReactive = 1.0 to avoid occluder ghosting.
        if (!pass.render(wall_srv.Get(), walkPrev, walkPrev, 4, 4,
                0.0f, 0.0f, 0.0f, 0.0f, false, prev_npc_mismatch_srv.Get(),
                /*preserveContextState=*/true, /*zeroTranslation=*/false,
                /*enableClassOutput=*/true, npc_tracker.weaponMotionSrv(), nullptr, nullptr, 0u,
                /*clampCockpit=*/false, /*enableReactiveOutput=*/true, /*inSrv=*/false,
                nullptr) ||
            !pass.pixelClassTexture() || !pass.reactiveMaskTexture()) {
            return 661;
        }
        context->CopyResource(cls_rb.Get(), pass.pixelClassTexture());
        if (FAILED(context->Map(cls_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 662;
        const std::uint8_t known_disoccl_cls = (static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[1];
        context->Unmap(cls_rb.Get(), 0);
        if (known_disoccl_cls != static_cast<std::uint8_t>(edpe::MotionPixelClass::Weapon)) {
            return 663;
        }
        context->CopyResource(react_rb.Get(), pass.reactiveMaskTexture());
        if (FAILED(context->Map(react_rb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 664;
        const std::uint8_t known_disoccl_react = (static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[1];
        context->Unmap(react_rb.Get(), 0);
        if (known_disoccl_react < 250u) {
            return 665;
        }
    }

    // 3) Verify MotionPass direct-write into external shared UAV outputs and clean revert to internal outputs.
    {
        D3D11_TEXTURE2D_DESC extMvDesc{};
        extMvDesc.Width = 4;
        extMvDesc.Height = 4;
        extMvDesc.MipLevels = extMvDesc.ArraySize = 1;
        extMvDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
        extMvDesc.SampleDesc.Count = 1;
        extMvDesc.Usage = D3D11_USAGE_DEFAULT;
        extMvDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

        D3D11_TEXTURE2D_DESC extDepthDesc = extMvDesc;
        extDepthDesc.Format = DXGI_FORMAT_R32_FLOAT;

        ComPtr<ID3D11Texture2D> extMvTex, extDepthTex, extDepthRb;
        ComPtr<ID3D11UnorderedAccessView> extMvUav, extDepthUav;
        ComPtr<ID3D11ShaderResourceView> extMvSrv, extDepthSrv;
        if (FAILED(device->CreateTexture2D(&extMvDesc, nullptr, &extMvTex)) ||
            FAILED(device->CreateUnorderedAccessView(extMvTex.Get(), nullptr, &extMvUav)) ||
            FAILED(device->CreateShaderResourceView(extMvTex.Get(), nullptr, &extMvSrv)) ||
            FAILED(device->CreateTexture2D(&extDepthDesc, nullptr, &extDepthTex)) ||
            FAILED(device->CreateUnorderedAccessView(extDepthTex.Get(), nullptr, &extDepthUav)) ||
            FAILED(device->CreateShaderResourceView(extDepthTex.Get(), nullptr, &extDepthSrv))) {
            return 200;
        }
        extDepthDesc.Usage = D3D11_USAGE_STAGING;
        extDepthDesc.BindFlags = 0;
        extDepthDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device->CreateTexture2D(&extDepthDesc, nullptr, &extDepthRb))) {
            return 201;
        }

        edpe::CameraProjection extPrev{{1,0,0,0, 0,1,0,0, 0,0,1,0}, 1, 1, .025f};
        auto extNow = extPrev;
        extNow.worldFromView[3] = extNow.worldFromView[7] = 10.0f;

        edpe::MotionPassExternalOutputs ext{};
        ext.motionTex = extMvTex.Get();
        ext.motionUav = extMvUav.Get();
        ext.motionSrv = extMvSrv.Get();
        ext.depthTex = extDepthTex.Get();
        ext.depthUav = extDepthUav.Get();
        ext.depthSrv = extDepthSrv.Get();

        if (!pass.render(depth_view.Get(), extNow, extPrev, 4, 4,
                0.0f, 0.0f, 0.0f, 0.0f, false, nullptr,
                /*preserveContextState=*/true, /*zeroTranslation=*/false,
                /*enableClassOutput=*/false, nullptr, nullptr, nullptr, 0u,
                /*clampCockpit=*/true, /*enableReactiveOutput=*/false, /*inSrv=*/false,
                nullptr, 0.85f, nullptr, /*keepPrevCanonicalDepth=*/false, &ext)) {
            return 202;
        }
        if (pass.outputTexture() != extMvTex.Get() ||
            pass.output() != extMvSrv.Get() ||
            pass.canonicalDepthTexture() != extDepthTex.Get() ||
            pass.canonicalDepth() != extDepthSrv.Get()) {
            return 203;
        }

        context->CopyResource(readback.Get(), extMvTex.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 204;
        const auto* extValid = reinterpret_cast<const std::uint16_t*>(
            static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch + 4);
        const bool extMvOk = (extValid[0] == 0x4000 && extValid[1] == 0xC000);
        context->Unmap(readback.Get(), 0);
        if (!extMvOk) return 205;

        context->CopyResource(extDepthRb.Get(), extDepthTex.Get());
        if (FAILED(context->Map(extDepthRb.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 206;
        const float extDepthVal = reinterpret_cast<const float*>(
            static_cast<const std::uint8_t*>(mapped.pData) + mapped.RowPitch)[1];
        context->Unmap(extDepthRb.Get(), 0);
        if (std::fabs(extDepthVal - 0.0025f) > 1e-5f) return 207;

        // Reverting to internal outputs on the next call must not return the external textures.
        if (!pass.render(depth_view.Get(), extNow, extPrev, 4, 4)) return 208;
        if (pass.outputTexture() == extMvTex.Get() ||
            pass.canonicalDepthTexture() == extDepthTex.Get()) {
            return 209;
        }
    }

    if (const int rc = testShipSeedAndInstancePropagation(device.Get(), context.Get()); rc != 0) {
        return rc;
    }
    if (const int rc = testTriangleStripWithCut(device.Get(), context.Get()); rc != 0) {
        return rc;
    }
    if (const int rc = testConservativeReactiveDisocclusion(device.Get(), context.Get(), pass); rc != 0) {
        return rc;
    }
    if (const int rc = testWeaponRotationInvariantJacobian(device.Get(), context.Get()); rc != 0) {
        return rc;
    }
    if (const int rc = testWeaponVsBufferTriangleFilterAndFallback(device.Get(), context.Get()); rc != 0) {
        return rc;
    }
    if (const int rc = testWeaponMotionSetNearPlanes(); rc != 0) {
        return rc;
    }
    if (const int rc = testViewmodelNearScaleAndNeighborFill(device.Get(), context.Get(), pass); rc != 0) {
        return rc;
    }
    if (const int rc = testCockpitOutlierThreshUltrawide(device.Get(), context.Get()); rc != 0) {
        return rc;
    }
    if (const int rc = testCockpitTilesTwoPass(device.Get(), context.Get(), pass); rc != 0) {
        return rc;
    }
    if (const int rc = testFgDilateMvec(device.Get(), context.Get()); rc != 0) {
        return rc;
    }
    if (const int rc = testPrevDepthBReprojection(device.Get(), context.Get(), pass); rc != 0) {
        return rc;
    }
    if (const int rc = testPureZTranslationCenterAndQuarter(device.Get(), context.Get(), pass); rc != 0) {
        return rc;
    }
    if (const int rc = testPrecompiledDxbcValidationAndDiag(device.Get(), context.Get(), pass); rc != 0) {
        return rc;
    }
    if (const int rc = testStationMotionDepthValidation(device.Get(), context.Get(), pass); rc != 0) {
        return rc;
    }
    if (const int rc = testShipInnerCowlClamp(device.Get(), context.Get(), pass); rc != 0) {
        return rc;
    }
    if (const int rc = testExteriorShipHullCapture(device.Get(), context.Get(), pass); rc != 0) {
        return rc;
    }

    // Issue #30: Ultrawide 2560x120 (same 2560 width and H % 16 == 8 dispatch remainder as 2560x1080)
    // stationary sky (depth = 0) under nonzero Halton jitter must produce exact (0,0) MVs across
    // the right (~24 px) and bottom (~24 px) edge bands with zero reactive spikes.
    {
        constexpr UINT kUwW = 2560, kUwH = 120;
        std::vector<std::uint64_t> skyDepth(static_cast<size_t>(kUwW) * kUwH, 0ull);
        D3D11_TEXTURE2D_DESC skyDesc{};
        skyDesc.Width = kUwW;
        skyDesc.Height = kUwH;
        skyDesc.MipLevels = 1;
        skyDesc.ArraySize = 1;
        skyDesc.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
        skyDesc.SampleDesc.Count = 1;
        skyDesc.Usage = D3D11_USAGE_IMMUTABLE;
        skyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SHADER_RESOURCE_VIEW_DESC skySrvDesc{};
        skySrvDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        skySrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        skySrvDesc.Texture2D.MipLevels = 1;
        D3D11_SUBRESOURCE_DATA skyInit{skyDepth.data(), kUwW * sizeof(std::uint64_t), 0};
        ComPtr<ID3D11Texture2D> skyTex;
        ComPtr<ID3D11ShaderResourceView> skySrv;
        if (FAILED(device->CreateTexture2D(&skyDesc, &skyInit, &skyTex)) ||
            FAILED(device->CreateShaderResourceView(skyTex.Get(), &skySrvDesc, &skySrv))) {
            return 418;
        }
        edpe::CameraProjection skyCam{{1,0,0,0, 0,1,0,0, 0,0,1,0}, 0.725f, 0.725f * (2560.0f / 1080.0f), 0.025f};
        const auto jitCur = edpe::projectionJitter(5u, kUwW, 1080u, 32u);
        const auto jitPrev = edpe::projectionJitter(4u, kUwW, 1080u, 32u);
        if (!pass.render(skySrv.Get(), skyCam, skyCam, kUwW, kUwH,
                jitCur.pixelX, jitCur.pixelY, jitPrev.pixelX, jitPrev.pixelY,
                /*reset=*/false, skySrv.Get(), /*preserveContextState=*/true,
                /*zeroTranslation=*/false, /*enableClassOutput=*/false,
                nullptr, nullptr, nullptr, 0u, /*clampCockpit=*/false,
                /*enableReactiveOutput=*/true)) {
            return 419;
        }
        D3D11_TEXTURE2D_DESC mvRbDesc{kUwW, kUwH, 1, 1, DXGI_FORMAT_R16G16_FLOAT, {1, 0},
            D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
        D3D11_TEXTURE2D_DESC reactRbDesc{kUwW, kUwH, 1, 1, DXGI_FORMAT_R8_UNORM, {1, 0},
            D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
        ComPtr<ID3D11Texture2D> mvRb, reactRb;
        if (FAILED(device->CreateTexture2D(&mvRbDesc, nullptr, &mvRb)) ||
            FAILED(device->CreateTexture2D(&reactRbDesc, nullptr, &reactRb))) {
            return 420;
        }
        context->CopyResource(mvRb.Get(), pass.outputTexture());
        context->CopyResource(reactRb.Get(), pass.reactiveMaskTexture());
        D3D11_MAPPED_SUBRESOURCE mvMap{}, reactMap{};
        if (FAILED(context->Map(mvRb.Get(), 0, D3D11_MAP_READ, 0, &mvMap))) return 421;
        for (UINT y = 0; y < kUwH; ++y) {
            const auto* row = reinterpret_cast<const std::uint16_t*>(
                static_cast<const std::uint8_t*>(mvMap.pData) + y * mvMap.RowPitch);
            const UINT xStart = (y >= kUwH - 24u) ? 0u : (kUwW - 24u);
            for (UINT x = xStart; x < kUwW; ++x) {
                const float mx = DirectX::PackedVector::XMConvertHalfToFloat(row[x * 2 + 0]);
                const float my = DirectX::PackedVector::XMConvertHalfToFloat(row[x * 2 + 1]);
                if (!std::isfinite(mx) || !std::isfinite(my) ||
                    std::fabs(mx) > 1e-3f || std::fabs(my) > 1e-3f) {
                    context->Unmap(mvRb.Get(), 0);
                    return 422;
                }
            }
        }
        context->Unmap(mvRb.Get(), 0);
        if (FAILED(context->Map(reactRb.Get(), 0, D3D11_MAP_READ, 0, &reactMap))) return 423;
        for (UINT y = 0; y < kUwH; ++y) {
            const auto* row = static_cast<const std::uint8_t*>(reactMap.pData) + y * reactMap.RowPitch;
            const UINT xStart = (y >= kUwH - 24u) ? 0u : (kUwW - 24u);
            for (UINT x = xStart; x < kUwW; ++x) {
                if (row[x] != 0u) {
                    context->Unmap(reactRb.Get(), 0);
                    return 424;
                }
            }
        }
        context->Unmap(reactRb.Get(), 0);
    }

    // CORE-OPT-06: Batched resolve StructuredBuffer + DRAW_INDEX dynamic growth (>256 draws),
    // mixed coverage tags (1.0 weapon, 2.0 auto NPC, 3.0 known skinned NPC), and independent
    // npcJitterOverride verification.
    {
        constexpr UINT W = 16u, H = 16u;
        constexpr UINT kTotalDraws = 270u; // Exceeds kInitialDrawMetaCapacity (256)
        edpe::WeaponMotionTracker tracker;
        if (!tracker.initialize(device.Get())) return 430;

        // 16x16 scene depth at d = 0.25 across all pixels
        std::array<std::uint64_t, W * H> depthData{};
        const std::uint64_t d25 = static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(0.25f)) |
                                  (static_cast<std::uint64_t>(0x10u) << 32);
        depthData.fill(d25);
        D3D11_TEXTURE2D_DESC dsDesc{W, H, 1, 1, DXGI_FORMAT_R32G8X24_TYPELESS, {1, 0},
            D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
        D3D11_SUBRESOURCE_DATA dsInit{depthData.data(), W * sizeof(std::uint64_t), 0};
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MipLevels = 1;
        ComPtr<ID3D11Texture2D> dsTex;
        ComPtr<ID3D11ShaderResourceView> dsSrv;
        if (FAILED(device->CreateTexture2D(&dsDesc, &dsInit, &dsTex)) ||
            FAILED(device->CreateShaderResourceView(dsTex.Get(), &srvDesc, &dsSrv))) {
            return 431;
        }

        // Helper: 2D quad covering [x0..x1] x [y0..y1] in 16x16 target, shifted by dxPx.
        auto makeQuad = [&](float x0, float y0, float x1, float y1, float dxPx) {
            auto toNdcX = [](float px) { return (px / static_cast<float>(W)) * 2.0f - 1.0f; };
            auto toNdcY = [](float py) { return 1.0f - (py / static_cast<float>(H)) * 2.0f; };
            const float lx = toNdcX(x0 + dxPx);
            const float rx = toNdcX(x1 + dxPx);
            const float ty = toNdcY(y0);
            const float by = toNdcY(y1);
            return std::array<float, 24>{
                lx, ty, 0.25f, 1.0f,
                rx, ty, 0.25f, 1.0f,
                lx, by, 0.25f, 1.0f,
                rx, ty, 0.25f, 1.0f,
                rx, by, 0.25f, 1.0f,
                lx, by, 0.25f, 1.0f,
            };
        };

        auto recordBatch = [&](bool isCur) -> bool {
            tracker.beginFrame(context.Get(), W, H, 0.025f, 0.0675f);
            for (UINT i = 0u; i < kTotalDraws; ++i) {
                bool isNpc = false;
                bool isKnown = false;
                std::array<float, 24> q{};
                if (i == 0u) {
                    // Weapon draw covering [0..4] x [0..4], prev->cur dx=+1.0 => mv.x=-1.0, plus vmJit (+0.5) => -0.5
                    isNpc = false;
                    q = makeQuad(0.0f, 0.0f, 4.0f, 4.0f, isCur ? 1.0f : 0.0f);
                } else if (i == 268u) {
                    // Post-growth auto NPC draw covering [4..8] x [0..4], mv.x=-2.0, plus npcJit (-0.25) => -2.25
                    isNpc = true; isKnown = false;
                    q = makeQuad(4.0f, 0.0f, 8.0f, 4.0f, isCur ? 2.0f : 0.0f);
                } else if (i == 269u) {
                    // Post-growth known skinned NPC draw covering [8..12] x [0..4], mv.x=+1.0, plus npcJit (-0.25) => +0.75
                    isNpc = true; isKnown = true;
                    q = makeQuad(8.0f, 0.0f, 12.0f, 4.0f, isCur ? -1.0f : 0.0f);
                } else {
                    // Filler draws off-quad [12..16] x [12..16]
                    isNpc = (i % 2u) == 1u;
                    isKnown = isNpc && ((i % 4u) == 3u);
                    q = makeQuad(12.0f, 12.0f, 16.0f, 16.0f, 0.0f);
                }
                const edpe::WeaponDrawIdentity id{i, 0x77001122u | ((isCur ? 0xAAu : 0x55u) << 16), 6u, 1u, i + 1u};
                std::uint32_t off = 0u;
                if (!tracker.recordCapturedDraw(id, 6u, &off, isNpc, isKnown)) return false;
                const D3D11_BOX box{off, 0u, 0u, off + static_cast<UINT>(sizeof(q)), 1u, 1u};
                context->UpdateSubresource(tracker.currentSoBuffer(), 0, &box, q.data(), 0, 0);
            }
            return true;
        };

        if (!recordBatch(false) || !recordBatch(true)) return 432;
        const edpe::WeaponResolveJitter npcJit{-0.25f, 0.0f, 0.0f, 0.0f, true};
        if (!tracker.resolve(context.Get(), 0.5f, 0.0f, 0.0f, 0.0f, true, dsSrv.Get(), &npcJit)) return 433;
        if (tracker.matchedDrawCount() != kTotalDraws) return 434;

        D3D11_TEXTURE2D_DESC rbDesc{W, H, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0},
            D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
        ComPtr<ID3D11Texture2D> rbTex;
        if (FAILED(device->CreateTexture2D(&rbDesc, nullptr, &rbTex))) return 435;
        context->CopyResource(rbTex.Get(), tracker.weaponMotionTexture());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(rbTex.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return 436;
        auto sample = [&](UINT x, UINT y, float& mx, float& my, float& z, float& w) {
            const auto* row = reinterpret_cast<const std::uint16_t*>(
                static_cast<const std::uint8_t*>(mapped.pData) + y * mapped.RowPitch);
            mx = DirectX::PackedVector::XMConvertHalfToFloat(row[x * 4 + 0]);
            my = DirectX::PackedVector::XMConvertHalfToFloat(row[x * 4 + 1]);
            z  = DirectX::PackedVector::XMConvertHalfToFloat(row[x * 4 + 2]);
            w  = DirectX::PackedVector::XMConvertHalfToFloat(row[x * 4 + 3]);
        };
        float mx = 0, my = 0, z = 0, w = 0;
        // Weapon pixel (2, 2): mv = -1.0 + 0.5 = -0.5, z = 0.25 * (0.025/0.0675) ~= 0.0926, w = 1.0
        sample(2u, 2u, mx, my, z, w);
        if (std::fabs(mx - (-0.5f)) > 0.05f || std::fabs(w - 1.0f) > 0.05f || std::fabs(z - (0.25f * 0.025f / 0.0675f)) > 0.01f) {
            context->Unmap(rbTex.Get(), 0);
            return 437;
        }
        // Post-growth auto NPC pixel (6, 2): mv = -2.0 + (-0.25) = -2.25, z = 0.25, w = 2.0
        sample(6u, 2u, mx, my, z, w);
        if (std::fabs(mx - (-2.25f)) > 0.05f || std::fabs(w - 2.0f) > 0.05f || std::fabs(z - 0.25f) > 0.01f) {
            context->Unmap(rbTex.Get(), 0);
            return 438;
        }
        // Post-growth known skinned NPC pixel (10, 2): mv = +1.0 + (-0.25) = +0.75, z = 0.25, w = 3.0
        sample(10u, 2u, mx, my, z, w);
        if (std::fabs(mx - 0.75f) > 0.05f || std::fabs(w - 3.0f) > 0.05f || std::fabs(z - 0.25f) > 0.01f) {
            context->Unmap(rbTex.Get(), 0);
            return 439;
        }
        context->Unmap(rbTex.Get(), 0);
    }

    return 0;
}
