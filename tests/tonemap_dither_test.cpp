#include "tonemap_dither.h"
#include "bloom_stab.h"
#include "linear_blit_pass.h"
#include "d3d_compile_flags.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

inline constexpr char kFullscreenTriVsHlsl[] = R"hlsl(
float4 vs_main(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
)hlsl";

uint16_t floatToHalf(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    if (value == 0.0f) return static_cast<uint16_t>(sign);
    int exp = static_cast<int>((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x7FFFFFu;
    if (exp <= 0) {
        if (exp < -10) return static_cast<uint16_t>(sign);
        mant |= 0x800000u;
        const int shift = 14 - exp;
        return static_cast<uint16_t>(sign | (mant >> shift));
    }
    if (exp >= 31) {
        return static_cast<uint16_t>(sign | 0x7C00u);
    }
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

bool createFp16TestTexture(ID3D11Device* dev, UINT w, UINT h, float dimValue, float alphaValue,
                           ComPtr<ID3D11Texture2D>& outTex,
                           ComPtr<ID3D11ShaderResourceView>& outSrv) {
    std::vector<uint16_t> pixels(static_cast<size_t>(w) * h * 4u, 0u);
    const uint16_t hZero = floatToHalf(0.0f);
    const uint16_t hDim  = floatToHalf(dimValue);
    const uint16_t hAlpha = floatToHalf(alphaValue);
    for (UINT y = 0; y < h; ++y) {
        const uint16_t rgb = (y < 4u) ? hZero : hDim;
        for (UINT x = 0; x < w; ++x) {
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4u;
            pixels[idx + 0u] = rgb;
            pixels[idx + 1u] = rgb;
            pixels[idx + 2u] = rgb;
            pixels[idx + 3u] = hAlpha;
        }
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA srd{pixels.data(), w * 8u, 0u};
    if (FAILED(dev->CreateTexture2D(&td, &srd, &outTex))) return false;
    return SUCCEEDED(dev->CreateShaderResourceView(outTex.Get(), nullptr, &outSrv));
}

bool readbackRgba8(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex,
                   DXGI_FORMAT fmt, UINT w, UINT h, std::vector<uint32_t>& out) {
    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = w;
    sd.Height = h;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.Format = fmt;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &staging))) return false;
    ctx->CopyResource(staging.Get(), tex);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
    out.resize(static_cast<size_t>(w) * h);
    const auto* base = static_cast<const uint8_t*>(mapped.pData);
    for (UINT y = 0; y < h; ++y) {
        std::memcpy(&out[static_cast<size_t>(y) * w],
                    base + static_cast<size_t>(y) * mapped.RowPitch,
                    static_cast<size_t>(w) * sizeof(uint32_t));
    }
    ctx->Unmap(staging.Get(), 0);
    return true;
}

bool verifyPureBlackAndAlpha(const std::vector<uint32_t>& px, UINT w) {
    for (UINT y = 0; y < 4u; ++y) {
        for (UINT x = 0; x < w; ++x) {
            const uint32_t p = px[static_cast<size_t>(y) * w + x];
            const uint8_t r = static_cast<uint8_t>(p & 0xFFu);
            const uint8_t g = static_cast<uint8_t>((p >> 8) & 0xFFu);
            const uint8_t b = static_cast<uint8_t>((p >> 16) & 0xFFu);
            const uint8_t a = static_cast<uint8_t>((p >> 24) & 0xFFu);
            if (r != 0u || g != 0u || b != 0u) {
                std::fprintf(stderr, "Pure black disturbed at (%u,%u): %u,%u,%u\n", x, y, r, g, b);
                return false;
            }
            if (a < 127u || a > 128u) {
                std::fprintf(stderr, "Alpha corrupted at (%u,%u): %u\n", x, y, a);
                return false;
            }
        }
    }
    return true;
}

bool testFormatHelpersCpu() {
    if (!edpe::isEightBitUnormLdrFormat(DXGI_FORMAT_R8G8B8A8_UNORM) ||
        !edpe::isEightBitUnormLdrFormat(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) ||
        !edpe::isEightBitUnormLdrFormat(DXGI_FORMAT_B8G8R8A8_UNORM) ||
        !edpe::isEightBitUnormLdrFormat(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)) {
        std::fprintf(stderr, "Expected 8-bit UNORM/SRGB formats to be accepted\n");
        return false;
    }
    if (edpe::isEightBitUnormLdrFormat(DXGI_FORMAT_R10G10B10A2_UNORM) ||
        edpe::isEightBitUnormLdrFormat(DXGI_FORMAT_R16G16B16A16_FLOAT) ||
        edpe::isEightBitUnormLdrFormat(DXGI_FORMAT_R11G11B10_FLOAT) ||
        edpe::isEightBitUnormLdrFormat(DXGI_FORMAT_R8G8B8A8_TYPELESS) ||
        edpe::isEightBitUnormLdrFormat(DXGI_FORMAT_UNKNOWN)) {
        std::fprintf(stderr, "Non-8bit or typeless format unexpectedly accepted\n");
        return false;
    }
    if (!edpe::isSrgbLdrFormat(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) ||
        !edpe::isSrgbLdrFormat(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) ||
        edpe::isSrgbLdrFormat(DXGI_FORMAT_R8G8B8A8_UNORM) ||
        edpe::isSrgbLdrFormat(DXGI_FORMAT_B8G8R8A8_UNORM)) {
        std::fprintf(stderr, "isSrgbLdrFormat classification failed\n");
        return false;
    }
    return true;
}

bool testTonemapDitherResolveGpu(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    const UINT compileFlags = edpe::d3dCompileOptFlags();
    ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
    if (FAILED(D3DCompile(kFullscreenTriVsHlsl, sizeof(kFullscreenTriVsHlsl) - 1, nullptr, nullptr, nullptr,
                          "vs_main", "vs_5_0", compileFlags, 0, &vsBlob, &errBlob)) || !vsBlob) {
        std::fprintf(stderr, "Fullscreen VS compile failed\n");
        return false;
    }
    errBlob.Reset();
    if (FAILED(D3DCompile(edpe::kTonemapDitherResolvePsHlsl, sizeof(edpe::kTonemapDitherResolvePsHlsl) - 1,
                          nullptr, nullptr, nullptr, "ps_main", "ps_5_0", compileFlags, 0, &psBlob, &errBlob)) || !psBlob) {
        std::fprintf(stderr, "Tonemap dither PS compile failed\n");
        return false;
    }

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    if (FAILED(dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs)) ||
        FAILED(dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps))) {
        return false;
    }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(edpe::TonemapDitherCb);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ComPtr<ID3D11Buffer> cb;
    if (FAILED(dev->CreateBuffer(&cbd, nullptr, &cb))) return false;

    constexpr UINT kW = 64u;
    constexpr UINT kH = 16u;

    auto runTarget = [&](DXGI_FORMAT fmt, bool isSrgb, float inputLinear) -> bool {
        ComPtr<ID3D11Texture2D> srcTex, dstTex;
        ComPtr<ID3D11ShaderResourceView> srcSrv;
        ComPtr<ID3D11RenderTargetView> dstRtv;
        if (!createFp16TestTexture(dev, kW, kH, inputLinear, 0.5f, srcTex, srcSrv)) return false;

        D3D11_TEXTURE2D_DESC td{};
        td.Width = kW;
        td.Height = kH;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &dstTex)) ||
            FAILED(dev->CreateRenderTargetView(dstTex.Get(), nullptr, &dstRtv))) {
            return false;
        }

        auto renderFrame = [&](float scale, uint32_t frameIdx, std::vector<uint32_t>& outPx) -> bool {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(ctx->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
            edpe::TonemapDitherCb c{};
            c.ditherScale = scale;
            c.frameIndex = frameIdx;
            c.isSrgbRtv = isSrgb ? 1u : 0u;
            std::memcpy(mapped.pData, &c, sizeof(c));
            ctx->Unmap(cb.Get(), 0);

            const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH), 0.0f, 1.0f};
            ctx->RSSetViewports(1, &vp);
            ctx->IASetInputLayout(nullptr);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->VSSetShader(vs.Get(), nullptr, 0);
            ctx->PSSetShader(ps.Get(), nullptr, 0);
            ctx->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
            ctx->PSSetShaderResources(0, 1, srcSrv.GetAddressOf());
            ctx->OMSetRenderTargets(1, dstRtv.GetAddressOf(), nullptr);
            ctx->Draw(3, 0);
            ID3D11ShaderResourceView* nullSrv = nullptr;
            ID3D11RenderTargetView* nullRtv = nullptr;
            ctx->PSSetShaderResources(0, 1, &nullSrv);
            ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
            return readbackRgba8(dev, ctx, dstTex.Get(), fmt, kW, kH, outPx);
        };

        // 1) Dither disabled => flat plateau on dim band
        std::vector<uint32_t> offPx;
        if (!renderFrame(0.0f, 0u, offPx) || !verifyPureBlackAndAlpha(offPx, kW)) return false;
        const uint8_t offFirst = static_cast<uint8_t>(offPx[4u * kW] & 0xFFu);
        for (UINT y = 4u; y < 12u; ++y) {
            for (UINT x = 0; x < kW; ++x) {
                if (static_cast<uint8_t>(offPx[static_cast<size_t>(y) * kW + x] & 0xFFu) != offFirst) {
                    std::fprintf(stderr, "Expected uniform un-dithered plateau when ditherScale=0\n");
                    return false;
                }
            }
        }

        // 2) Dither enabled across 8 temporal frames
        std::vector<uint32_t> frame0Px, frame1Px;
        double sumMultiFrame = 0.0;
        size_t countDimPixels = 0u;
        for (uint32_t f = 0; f < 8u; ++f) {
            std::vector<uint32_t> px;
            if (!renderFrame(1.0f / 255.0f, f, px) || !verifyPureBlackAndAlpha(px, kW)) return false;
            if (f == 0u) frame0Px = px;
            if (f == 1u) frame1Px = px;

            uint32_t zeroCount = 0u;
            uint32_t nonZeroCount = 0u;
            double frameSum = 0.0;
            for (UINT y = 4u; y < 12u; ++y) {
                for (UINT x = 0; x < kW; ++x) {
                    const uint8_t r = static_cast<uint8_t>(px[static_cast<size_t>(y) * kW + x] & 0xFFu);
                    if (r == 0u) ++zeroCount;
                    else ++nonZeroCount;
                    if (r > 2u) {
                        std::fprintf(stderr, "Dim dither out of [0,2] LSB range around 0.5: %u\n", r);
                        return false;
                    }
                    frameSum += static_cast<double>(r);
                    sumMultiFrame += static_cast<double>(r);
                    ++countDimPixels;
                }
            }
            if (zeroCount == 0u || nonZeroCount == 0u) {
                std::fprintf(stderr, "Dither failed to break plateau on frame %u (zeros=%u nonzero=%u)\n",
                             f, zeroCount, nonZeroCount);
                return false;
            }
            const double frameMean = frameSum / static_cast<double>(8u * kW);
            if (std::fabs(frameMean - 0.5) > 0.35) {
                std::fprintf(stderr, "Single-frame mean drifted: %.3f (expected ~0.5)\n", frameMean);
                return false;
            }
        }

        size_t diffs = 0u;
        for (UINT y = 4u; y < 12u; ++y) {
            for (UINT x = 0; x < kW; ++x) {
                const size_t idx = static_cast<size_t>(y) * kW + x;
                if ((frame0Px[idx] & 0xFFu) != (frame1Px[idx] & 0xFFu)) ++diffs;
            }
        }
        if (diffs == 0u) {
            std::fprintf(stderr, "Expected temporal IGN frames 0 and 1 to differ\n");
            return false;
        }

        const double multiMean = sumMultiFrame / static_cast<double>(countDimPixels);
        if (std::fabs(multiMean - 0.5) > 0.15) {
            std::fprintf(stderr, "8-frame mean drifted: %.3f (expected ~0.5)\n", multiMean);
            return false;
        }
        return true;
    };

    if (!runTarget(DXGI_FORMAT_R8G8B8A8_UNORM, false, 0.5f / 255.0f)) {
        std::fprintf(stderr, "UNORM dither resolve test failed\n");
        return false;
    }
    // Linear value corresponding to 0.5 / 255.0 in IEC 61966-2-1 sRGB toe (y = x * 12.92):
    if (!runTarget(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, true, (0.5f / 255.0f) / 12.92f)) {
        std::fprintf(stderr, "SRGB dither resolve test failed\n");
        return false;
    }
    return true;
}

bool testLinearBlitPassDitherGpu(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    edpe::LinearBlitPass pass;
    if (!pass.initialize(dev)) return false;

    constexpr UINT kW = 32u;
    constexpr UINT kH = 16u;
    ComPtr<ID3D11Texture2D> srcTex, dstTex;
    ComPtr<ID3D11ShaderResourceView> srcSrv;
    ComPtr<ID3D11RenderTargetView> dstRtv;
    if (!createFp16TestTexture(dev, kW, kH, 0.5f / 255.0f, 1.0f, srcTex, srcSrv)) return false;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = kW;
    td.Height = kH;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &dstTex)) ||
        FAILED(dev->CreateRenderTargetView(dstTex.Get(), nullptr, &dstRtv))) {
        return false;
    }

    if (!pass.blit(ctx, srcSrv.Get(), dstRtv.Get(), kW, kH, false, /*dither8Bit=*/false, 0u)) return false;
    std::vector<uint32_t> offPx;
    if (!readbackRgba8(dev, ctx, dstTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, kW, kH, offPx)) return false;
    const uint8_t offVal = static_cast<uint8_t>(offPx[8u * kW] & 0xFFu);
    for (UINT y = 6u; y < 14u; ++y) {
        for (UINT x = 0; x < kW; ++x) {
            if (static_cast<uint8_t>(offPx[static_cast<size_t>(y) * kW + x] & 0xFFu) != offVal) {
                std::fprintf(stderr, "LinearBlitPass un-dithered dim region not uniform\n");
                return false;
            }
        }
    }

    if (!pass.blit(ctx, srcSrv.Get(), dstRtv.Get(), kW, kH, false, /*dither8Bit=*/true, 3u)) return false;
    std::vector<uint32_t> onPx;
    if (!readbackRgba8(dev, ctx, dstTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, kW, kH, onPx)) return false;
    for (UINT y = 0; y < 3u; ++y) {
        for (UINT x = 0; x < kW; ++x) {
            if ((onPx[static_cast<size_t>(y) * kW + x] & 0x00FFFFFFu) != 0u) {
                std::fprintf(stderr, "LinearBlitPass dither disturbed pure black at (%u,%u)\n", x, y);
                return false;
            }
        }
    }
    uint32_t zeros = 0u, ones = 0u;
    for (UINT y = 6u; y < 14u; ++y) {
        for (UINT x = 0; x < kW; ++x) {
            const uint8_t r = static_cast<uint8_t>(onPx[static_cast<size_t>(y) * kW + x] & 0xFFu);
            if (r == 0u) ++zeros;
            else if (r == 1u) ++ones;
        }
    }
    if (zeros == 0u || ones == 0u) {
        std::fprintf(stderr, "LinearBlitPass dither did not span 0 and 1 (z=%u o=%u)\n", zeros, ones);
        return false;
    }
    pass.shutdown();
    return true;
}

float halfToFloat(uint16_t h) {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x3FFu;
    uint32_t bits = sign;
    if (exp == 0u) {
        if (mant != 0u) {
            int e = -14;
            uint32_t m = mant;
            while ((m & 0x400u) == 0u) { m <<= 1; --e; }
            m &= 0x3FFu;
            bits = sign | (static_cast<uint32_t>(e + 127) << 23) | (m << 13);
        }
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp - 15u + 127u) << 23) | (mant << 13);
    }
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

bool testBloomStabGpu(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    if (edpe::shouldStabilizeBloomForTonemap(true, true)) return false;
    if (!edpe::shouldStabilizeBloomForTonemap(true, false)) return false;
    if (edpe::shouldStabilizeBloomForTonemap(false, false)) return false;
    if (edpe::shouldStabilizeBloomForTonemap(false, true)) return false;

    ComPtr<ID3DBlob> csBlob, errBlob;
    HRESULT hr = D3DCompile(
        edpe::kBloomStabilizeCsHlsl, sizeof(edpe::kBloomStabilizeCsHlsl) - 1,
        nullptr, nullptr, nullptr, "cs_main", "cs_5_0",
        edpe::d3dCompileOptFlags(), 0, &csBlob, &errBlob);
    if (FAILED(hr) || !csBlob) {
        std::fprintf(stderr, "BloomStab CS compile failed: %s\n",
                     errBlob ? static_cast<const char*>(errBlob->GetBufferPointer()) : "unknown");
        return false;
    }
    ComPtr<ID3D11ComputeShader> cs;
    if (FAILED(dev->CreateComputeShader(csBlob->GetBufferPointer(), csBlob->GetBufferSize(), nullptr, &cs))) {
        return false;
    }

    constexpr UINT kW = 8u, kH = 8u, kSlices = 32u, kSampleCount = 16u, kWriteSlice = 15u;
    std::vector<uint16_t> ringData(static_cast<size_t>(kW) * kH * kSlices * 4u, 0u);
    auto setPx = [&](UINT slice, UINT x, UINT y, float r, float g, float b) {
        const size_t idx = ((static_cast<size_t>(slice) * kH + y) * kW + x) * 4u;
        ringData[idx + 0u] = floatToHalf(r);
        ringData[idx + 1u] = floatToHalf(g);
        ringData[idx + 2u] = floatToHalf(b);
        ringData[idx + 3u] = floatToHalf(1.0f);
    };

    for (UINT i = 0u; i < kSampleCount; ++i) {
        const UINT slice = (kWriteSlice + kSlices - i) & (kSlices - 1u);
        const bool isCurr = (i == 0u);
        for (UINT y = 0u; y < kH; ++y) {
            for (UINT x = 0u; x < kW; ++x) {
                if (x < 3u && y < 3u) {
                    // Region 1: pure black current slice, bright orange stale history.
                    if (isCurr) setPx(slice, x, y, 0.0f, 0.0f, 0.0f);
                    else setPx(slice, x, y, 0.5f, 0.15f, 0.0f);
                } else if (x >= 4u && y < 3u) {
                    // Region 2: dim outer bloom halo current slice, bright stale history.
                    if (isCurr) setPx(slice, x, y, 0.004f, 0.001f, 0.0f);
                    else setPx(slice, x, y, 0.5f, 0.15f, 0.0f);
                } else if (y >= 4u) {
                    // Region 3: stationary jittering bloom oscillating between 0.40 and 0.50
                    // within a [0.40, 0.50] 3x3 neighborhood.
                    const float v = (((x + y + i) & 1u) == 0u) ? 0.50f : 0.40f;
                    setPx(slice, x, y, v, v * 0.5f, v * 0.25f);
                }
            }
        }
    }

    D3D11_TEXTURE2D_DESC rd{};
    rd.Width = kW;
    rd.Height = kH;
    rd.MipLevels = 1;
    rd.ArraySize = kSlices;
    rd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    rd.SampleDesc.Count = 1;
    rd.Usage = D3D11_USAGE_DEFAULT;
    rd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::vector<D3D11_SUBRESOURCE_DATA> sub(kSlices);
    for (UINT s = 0u; s < kSlices; ++s) {
        sub[s].pSysMem = ringData.data() + static_cast<size_t>(s) * kW * kH * 4u;
        sub[s].SysMemPitch = kW * 8u;
        sub[s].SysMemSlicePitch = 0u;
    }
    ComPtr<ID3D11Texture2D> ringTex, outTex, staging;
    ComPtr<ID3D11ShaderResourceView> ringSrv;
    ComPtr<ID3D11UnorderedAccessView> outUav;
    if (FAILED(dev->CreateTexture2D(&rd, sub.data(), &ringTex)) ||
        FAILED(dev->CreateShaderResourceView(ringTex.Get(), nullptr, &ringSrv))) {
        return false;
    }

    D3D11_TEXTURE2D_DESC od = rd;
    od.ArraySize = 1;
    od.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(dev->CreateTexture2D(&od, nullptr, &outTex)) ||
        FAILED(dev->CreateUnorderedAccessView(outTex.Get(), nullptr, &outUav))) {
        return false;
    }

    D3D11_TEXTURE2D_DESC sd = od;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &staging))) return false;

    struct Params { UINT texSize[2]; UINT writeSlice; UINT sampleCount; };
    const Params params{{kW, kH}, kWriteSlice, kSampleCount};
    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(params);
    cbd.Usage = D3D11_USAGE_IMMUTABLE;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA cbInit{&params, 0, 0};
    ComPtr<ID3D11Buffer> cb;
    if (FAILED(dev->CreateBuffer(&cbd, &cbInit, &cb))) return false;

    ID3D11ShaderResourceView* srv = ringSrv.Get();
    ID3D11UnorderedAccessView* uav = outUav.Get();
    ID3D11Buffer* cbPtr = cb.Get();
    ctx->CSSetShader(cs.Get(), nullptr, 0);
    ctx->CSSetShaderResources(0, 1, &srv);
    ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    ctx->CSSetConstantBuffers(0, 1, &cbPtr);
    ctx->Dispatch(1, 1, 1);

    ctx->CopyResource(staging.Get(), outTex.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
    auto readRgb = [&](UINT x, UINT y, float& r, float& g, float& b) {
        const auto* row = reinterpret_cast<const uint16_t*>(
            static_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch);
        r = halfToFloat(row[x * 4u + 0u]);
        g = halfToFloat(row[x * 4u + 1u]);
        b = halfToFloat(row[x * 4u + 2u]);
    };

    float r = 0.0f, g = 0.0f, b = 0.0f;
    readRgb(1u, 1u, r, g, b);
    if (r != 0.0f || g != 0.0f || b != 0.0f) {
        std::fprintf(stderr, "BloomStab lifted pure black: %f,%f,%f\n", r, g, b);
        ctx->Unmap(staging.Get(), 0);
        return false;
    }

    readRgb(5u, 1u, r, g, b);
    if (r >= 0.0055f || g >= 0.002f) {
        std::fprintf(stderr, "BloomStab smeared stale bright history onto dim halo: %f,%f,%f\n", r, g, b);
        ctx->Unmap(staging.Get(), 0);
        return false;
    }

    readRgb(4u, 5u, r, g, b);
    if (std::fabs(r - 0.45f) >= 0.01f) {
        std::fprintf(stderr, "BloomStab failed stationary stabilization: r=%f (expected ~0.45)\n", r);
        ctx->Unmap(staging.Get(), 0);
        return false;
    }
    ctx->Unmap(staging.Get(), 0);
    return true;
}

} // namespace

int main() {
    if (!testFormatHelpersCpu()) return 1;

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1,
                                   D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (FAILED(hr) || !dev || !ctx) {
        std::fprintf(stderr, "WARP device unavailable: 0x%08lx\n", static_cast<unsigned long>(hr));
        return 2;
    }

    if (!testTonemapDitherResolveGpu(dev.Get(), ctx.Get())) return 3;
    if (!testLinearBlitPassDitherGpu(dev.Get(), ctx.Get())) return 4;
    if (!testBloomStabGpu(dev.Get(), ctx.Get())) return 5;
    return 0;
}
