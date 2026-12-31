#pragma once

#include "idle_resource_slot.h"
#include "cb_upload_cache.h"
#include "render_scale_sync.h"

#include <cstdint>

#ifdef _WIN32
#include <d3d11.h>
#include <wrl/client.h>
#endif

namespace edpe {

// Чистий класифікатор спалахів зброї та адитивних влучань по щитах (тестований без D3D11).
inline constexpr bool isWeaponsFireDraw(uint64_t vsHash, uint64_t psHash) noexcept {
    return (vsHash == 0x1F17BF54DB6EE407ull && psHash == 0xA75C1DB6562B8CA7ull) || // Лазери / болти
           (vsHash == 0x128798F964672DC3ull && psHash == 0xC5DF9CC943476289ull) || // Мультигармати
           (vsHash == 0xADDFAD4A6ABE2A97ull && psHash == 0xC49F999F7D3C801Dull);   // Адитивні удари по щитах
}

// Чистий класифікатор основного шару HUD (взаємно виключний із isWeaponsFireDraw).
inline constexpr bool isHudLayerDraw(uint64_t vsHash, uint64_t psHash, bool isHdrTarget) noexcept {
    if (!isHdrTarget || isWeaponsFireDraw(vsHash, psHash)) {
        return false;
    }
    if (vsHash == 0x81216C77F90DEDD6ull || vsHash == 0x9A80F437CC6C9D3Cull ||
        vsHash == 0x1989E6D3B405FDE0ull ||
        vsHash == 0x925ACEDA0153AA5Bull ||
        vsHash == 0xB7790CBFC6554097ull ||
        vsHash == 0xE508648660A352B2ull || vsHash == 0x1A6EE8FA9FE4F7B6ull ||
        vsHash == 0x5DA53D8B0133341Eull || vsHash == 0x78851FEC3D9213EDull ||
        vsHash == 0xDF3503CD07F9B10Cull ||
        vsHash == 0x5453D19B6D362364ull ||
        vsHash == 0x44DDCDEBAEA137D8ull ||
        vsHash == 0xA2C2D5510BF1926Dull ||
        vsHash == 0x9B34C331902DC1EDull ||
        vsHash == 0x9611A454527F7FEBull ||
        vsHash == 0xB932058F26B76691ull) {
        return true;
    }
    return ((vsHash == 0x2CECEC3065EF0D4Aull && psHash == 0xA4D03619D631B186ull) ||
            (vsHash == 0x0465548F9DE478A3ull && psHash == 0x59A23EE4E4F29063ull)) ||
           ((vsHash == 0x5559BD94B6852E83ull &&
             (psHash == 0xEA02FAC2BD6C643Cull || psHash == 0xE95634B0F61D218Full)) ||
            (vsHash == 0x8F0406C30FE7F2DCull &&
             (psHash == 0xF98A4172A82672DDull || psHash == 0xE6E29EE4A860F7BEull))) ||
           (vsHash == 0xF8D8A92E96419901ull && psHash == 0x16196F69ADE35E77ull) ||
           (vsHash == 0x1989B75BF034ECC3ull &&
            (psHash == 0xDB79AE788E049DFDull || psHash == 0x0082491602416C98ull)) ||
           ((vsHash == 0xC7FA0C0F5DD49180ull || vsHash == 0x922068CF3AB866A7ull) &&
            psHash == 0x6EEF165A350DA30Full) ||
           (vsHash == 0xA47A3315FFF5E2E4ull && psHash == 0x869FFF43E875906Eull) ||
           (vsHash == 0x27CC03C6B975C020ull && psHash == 0xE477BE9350D37DBBull) ||
           (vsHash == 0x320587120A79EEC0ull && psHash == 0x5BEB7F1695E118C3ull) ||
           ((vsHash == 0x9BFC7FD232328391ull || vsHash == 0x72A645B0F8726E57ull) &&
            psHash == 0xDBF1725726018F52ull) ||
           (vsHash == 0xE904D334BC8B11EAull && psHash == 0x095030F27D2C362Aull) ||
           (vsHash == 0x1012E00B3CB44469ull && psHash == 0x666EF0C4C616F67Eull) ||
           (vsHash == 0xA3E5D3FCBC1165F8ull && psHash == 0x019E81F4EECFB371ull) ||
           (vsHash == 0x1E8D013722FE71B8ull && psHash == 0x3D62E1CE0B0ECDF6ull) ||
           ((vsHash == 0x12382D2EA45E9632ull || vsHash == 0xF576B509683F05FCull) &&
            psHash == 0x855C469156AB997Full) ||
           ((vsHash == 0xC31238331D8AC3D4ull || vsHash == 0x9B1195D037242B7Aull) &&
            (psHash == 0xBD0FEB3276C8B2D7ull || psHash == 0x539A4858CE3A3477ull || psHash == 0x964221955A9E77E7ull));
}

// Стан лінивого очищення та життєвого циклу шару спалахів зброї в межах кадру.
struct WeaponsLayerFrameState {
    bool dirty = false;
    bool tonemapped = false;

    void beginFrame() noexcept {
        dirty = false;
        tonemapped = false;
    }

    bool markDrawAndNeedsClear() noexcept {
        const bool needsClear = !dirty;
        dirty = true;
        return needsClear;
    }

    void markTonemapped() noexcept {
        if (dirty) {
            tonemapped = true;
        }
    }

    bool hasWeaponsLayer() const noexcept {
        return dirty && tonemapped;
    }
};

// Tracks clamped dirty bounding box for localized menu/UI composite compute dispatch.
// Falls back cleanly to full-screen whenever any full-screen draw or unknown state is observed.
struct UiDirtyRect {
    uint32_t minX = 0;
    uint32_t minY = 0;
    uint32_t maxX = 0;
    uint32_t maxY = 0;
    bool valid = false;
    bool fullScreen = false;

    void reset() noexcept {
        minX = 0;
        minY = 0;
        maxX = 0;
        maxY = 0;
        valid = false;
        fullScreen = false;
    }

    void markFullScreen() noexcept {
        fullScreen = true;
        valid = false;
    }

    void addRect(int32_t left, int32_t top, int32_t right, int32_t bottom,
                 uint32_t outputW, uint32_t outputH) noexcept {
        if (fullScreen || outputW == 0u || outputH == 0u) {
            return;
        }
        if (right <= left || bottom <= top) {
            return;
        }
        const int64_t w64 = static_cast<int64_t>(outputW);
        const int64_t h64 = static_cast<int64_t>(outputH);
        const int64_t cL = std::max<int64_t>(0, std::min<int64_t>(left, w64));
        const int64_t cT = std::max<int64_t>(0, std::min<int64_t>(top, h64));
        const int64_t cR = std::max<int64_t>(0, std::min<int64_t>(right, w64));
        const int64_t cB = std::max<int64_t>(0, std::min<int64_t>(bottom, h64));
        if (cR <= cL || cB <= cT) {
            return;
        }
        const uint32_t uL = static_cast<uint32_t>(cL);
        const uint32_t uT = static_cast<uint32_t>(cT);
        const uint32_t uR = static_cast<uint32_t>(cR);
        const uint32_t uB = static_cast<uint32_t>(cB);
        if (!valid) {
            minX = uL;
            minY = uT;
            maxX = uR;
            maxY = uB;
            valid = true;
        } else {
            minX = std::min(minX, uL);
            minY = std::min(minY, uT);
            maxX = std::max(maxX, uR);
            maxY = std::max(maxY, uB);
        }
        if (minX == 0u && minY == 0u && maxX >= outputW && maxY >= outputH) {
            fullScreen = true;
        }
    }

    bool resolveLocalizedBounds(uint32_t outputW, uint32_t outputH,
                                uint32_t& outMinX, uint32_t& outMinY,
                                uint32_t& outMaxX, uint32_t& outMaxY) const noexcept {
        if (outputW == 0u || outputH == 0u || fullScreen || !valid) {
            outMinX = 0u;
            outMinY = 0u;
            outMaxX = outputW;
            outMaxY = outputH;
            return false;
        }
        const uint32_t cL = std::min(minX, outputW);
        const uint32_t cT = std::min(minY, outputH);
        const uint32_t cR = std::min(maxX, outputW);
        const uint32_t cB = std::min(maxY, outputH);
        if (cR <= cL || cB <= cT || (cL == 0u && cT == 0u && cR == outputW && cB == outputH)) {
            outMinX = 0u;
            outMinY = 0u;
            outMaxX = outputW;
            outMaxY = outputH;
            return false;
        }
        outMinX = cL;
        outMinY = cT;
        outMaxX = cR;
        outMaxY = cB;
        return true;
    }
};

#ifdef _WIN32

class UiLayer {
public:
    static UiLayer& instance();

    bool initialize(ID3D11Device* device);
    void shutdown();

    // Викликається на межі кадру при зміні розміру вікна:
    void resize(ID3D11Device* device, UINT width, UINT height);

    // Очищення шарів на початку кадру:
    void beginFrame(ID3D11DeviceContext* context);

    // Перевірка та перехоплення виклику Draw:
    bool shouldInterceptDraw(uint64_t vsHash, uint64_t psHash, bool isHdrTarget);
    void beginIntercept(ID3D11DeviceContext* context, float jitterX, float jitterY,
                        UINT renderW, UINT renderH, bool isHdr,
                        ID3D11DepthStencilView* overrideDsv = nullptr,
                        ID3D11DepthStencilState* overrideDsState = nullptr,
                        UINT overrideStencilRef = 0,
                        ID3D11BlendState* overrideBlend = nullptr,
                        ID3D11RenderTargetView* knownOrigRtv = nullptr,
                        ID3D11DepthStencilView* knownOrigDsv = nullptr,
                        ID3D11BlendState* knownOrigBlend = nullptr,
                        const FLOAT* knownOrigBlendFactor = nullptr,
                        UINT knownOrigSampleMask = 0xFFFFFFFF,
                        ID3D11DepthStencilState* knownOrigDsState = nullptr,
                        UINT knownOrigStencilRef = 0);
    void endIntercept(ID3D11DeviceContext* context);

    // Перехоплення спалахів зброї та ударів по щитах в окремий адитивний HDR-шар:
    void beginWeaponsIntercept(ID3D11DeviceContext* context, float jitterX, float jitterY,
                               UINT renderW, UINT renderH,
                               ID3D11DepthStencilView* overrideDsv = nullptr,
                               ID3D11DepthStencilState* overrideDsState = nullptr,
                               UINT overrideStencilRef = 0,
                               ID3D11RenderTargetView* knownOrigRtv = nullptr,
                               ID3D11DepthStencilView* knownOrigDsv = nullptr,
                               ID3D11BlendState* knownOrigBlend = nullptr,
                               const FLOAT* knownOrigBlendFactor = nullptr,
                               UINT knownOrigSampleMask = 0xFFFFFFFF,
                               ID3D11DepthStencilState* knownOrigDsState = nullptr,
                               UINT knownOrigStencilRef = 0);
    void endWeaponsIntercept(ID3D11DeviceContext* context);

    // Ремапінг SV_Position та Sobel-радіуса для 3D-голограм корабля/цілі (cb13):
    bool beginHoloRemap(ID3D11DeviceContext* context, uint64_t psHash,
                        UINT renderW, UINT renderH, float jitterX, float jitterY,
                        float sceneCb1Row120Z = 1.0f);
    void endHoloRemap(ID3D11DeviceContext* context);

    // Розгортання 1-піксельних ліній суперкруїзу (LINELIST) у згладжені смуги через Geometry Shader:
    bool beginSupercruiseBars(ID3D11DeviceContext* context, UINT renderW, UINT renderH);
    void endSupercruiseBars(ID3D11DeviceContext* context);

    // Додаткові LDR-буфери для відокремлення наекранного шолома (EID 18188):
    // visorDelta = tVisorLdr - tCleanLdr додається поверх реконструйованого 3D-світу.
    void setVisorDeltaSrvs(ID3D11ShaderResourceView* visorLdr, ID3D11ShaderResourceView* cleanLdr,
                           UINT visorW = 0, UINT visorH = 0);
    void resetVisorDelta();

    // Повторний запуск тонемапу (Tonemap Re-issue, модель E = T(H)):
    bool beginTonemapReissue(ID3D11DeviceContext* context,
                             ID3D11ShaderResourceView* gameLut = nullptr,
                             ID3D11Buffer* gameExposureCb = nullptr,
                             int hdrSlot = 1,
                             uint64_t psHash = 0);
    void endTonemapReissue(ID3D11DeviceContext* context);
    bool beginWeaponsTonemapReissue(ID3D11DeviceContext* context,
                                    ID3D11ShaderResourceView* gameLut = nullptr,
                                    ID3D11Buffer* gameExposureCb = nullptr,
                                    int hdrSlot = 1,
                                    uint64_t psHash = 0);
    void endWeaponsTonemapReissue(ID3D11DeviceContext* context);
    bool isWeaponsLayerDirty() const noexcept { return weaponsState_.dirty; }
    bool hasWeaponsLayer() const noexcept { return weaponsState_.hasWeaponsLayer() && weaponsLdrSrv_ != nullptr; }

    void recordDirtyRect(int32_t left, int32_t top, int32_t right, int32_t bottom) noexcept {
        dirtyRect_.addRect(left, top, right, bottom, width_, height_);
    }
    void markFullScreenDirty() noexcept { dirtyRect_.markFullScreen(); }
    const UiDirtyRect& dirtyRect() const noexcept { return dirtyRect_; }
    bool lastCompositeUsedLocalizedScissor() const noexcept { return lastCompositeUsedLocalizedScissor_; }

    struct UiLayerIdleVramStats {
        uint32_t idleReleases = 0u;
        uint32_t idleReallocs = 0u;
        uint64_t freedBytes = 0u;
    };
    UiLayerIdleVramStats takeIdleVramStats() noexcept {
        const UiLayerIdleVramStats out{mem04IdleReleases_, mem04IdleReallocs_, mem04FreedBytes_};
        mem04IdleReleases_ = 0u;
        mem04IdleReallocs_ = 0u;
        mem04FreedBytes_ = 0u;
        return out;
    }

    struct TonemapTuning {
        float uiBrightness = 1.0f;
        float uiGamma = 1.0f;
        float bgBrightness = 1.0f;
        float bgGamma = 1.0f;
        float bgAttenGamma = 2.2f;
    };
    TonemapTuning getTonemapTuning() const { return tonemapTuning_; }
    void setTonemapTuning(const TonemapTuning& t) { tonemapTuning_ = t; compositeCbCache_.invalidate(); }

    // Фінальний композитинг перед Pass 54 або Present (CS UAV або прямий PS RTV без проміжного копіювання):
    bool composite(ID3D11DeviceContext* context,
                   ID3D11ShaderResourceView* worldReconstruction,
                   ID3D11UnorderedAccessView* backbufferUav,
                   UINT outputWidth, UINT outputHeight,
                   bool debugView = false,
                   float sharpenStrength = 0.0f,
                   bool dither8Bit = false,
                   uint32_t ditherFrame = 0);
    bool compositeToRtv(ID3D11DeviceContext* context,
                        ID3D11ShaderResourceView* worldReconstruction,
                        ID3D11RenderTargetView* targetRtv,
                        UINT outputWidth, UINT outputHeight,
                        bool debugView = false,
                        bool callerRestoresState = false,
                        float sharpenStrength = 0.0f,
                        bool dither8Bit = false,
                        uint32_t ditherFrame = 0);

    ID3D11Texture2D* hdrLayerTexture() const { return hdrLayerTex_.Get(); }
    ID3D11RenderTargetView* hdrLayerRtv() const { return hdrLayerRtv_.Get(); }
    ID3D11ShaderResourceView* hdrLayerSrv() const { return hdrLayerSrv_.Get(); }

    ID3D11Texture2D* ldrLayerTexture() const { return ldrLayerTex_.Get(); }
    ID3D11RenderTargetView* ldrLayerRtv() const { return ldrLayerRtv_.Get(); }
    ID3D11ShaderResourceView* ldrLayerSrv() const { return ldrLayerSrv_.Get(); }

    ID3D11Texture2D* multLayerTexture() const { return multLayerTex_.Get(); }
    ID3D11RenderTargetView* multLayerRtv() const { return multLayerRtv_.Get(); }
    ID3D11ShaderResourceView* multLayerSrv() const { return multLayerSrv_.Get(); }

    ID3D11Texture2D* weaponsHdrTexture() const { return weaponsHdrTex_.Get(); }
    ID3D11RenderTargetView* weaponsHdrRtv() const { return weaponsHdrRtv_.Get(); }
    ID3D11ShaderResourceView* weaponsHdrSrv() const { return weaponsHdrSrv_.Get(); }

    ID3D11Texture2D* weaponsLdrTexture() const { return weaponsLdrTex_.Get(); }
    ID3D11RenderTargetView* weaponsLdrRtv() const { return weaponsLdrRtv_.Get(); }
    ID3D11ShaderResourceView* weaponsLdrSrv() const { return weaponsLdrSrv_.Get(); }

    uint32_t hdrLayerIdleFrames() const noexcept { return hdrLayerIdleSlot_.idleFrames(); }
    uint32_t ldrLayerIdleFrames() const noexcept { return ldrLayerIdleSlot_.idleFrames(); }
    uint32_t multLayerIdleFrames() const noexcept { return multLayerIdleSlot_.idleFrames(); }
    uint32_t weaponsHdrIdleFrames() const noexcept { return weaponsHdrIdleSlot_.idleFrames(); }
    uint32_t weaponsLdrIdleFrames() const noexcept { return weaponsLdrIdleSlot_.idleFrames(); }

    using CreateTex2DFn = HRESULT (*)(ID3D11Device*,
                                      const D3D11_TEXTURE2D_DESC*,
                                      const D3D11_SUBRESOURCE_DATA*,
                                      ID3D11Texture2D**);
    void setCreateTexture2DHookForTests(CreateTex2DFn fn) noexcept { createTex2DHook_ = fn; }
    static uint32_t faultCountForTests() noexcept;
    static bool isFaultBudgetTrippedForTests() noexcept;
    static void resetFaultBudgetForTests() noexcept;

    ID3D11ShaderResourceView* zeroBloomSrv() const { return zeroBloomSrv_.Get(); }

    UINT width() const { return width_; }
    UINT height() const { return height_; }
    ID3D11Device* device() const { return device_.Get(); }

private:
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> compositeCs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> compositePs_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constantBuffer_;

    Microsoft::WRL::ComPtr<ID3D11VertexShader> coverageVs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> coveragePs_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> toneRgbOnlyBlend_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> coverageAlphaOnlyBlend_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> alphaBlend_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> premulBlend_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> addBlend_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> scaledAddBlend_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> opaqueBlend_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> darkenBlend_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> multBlend_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> noDepthState_;

    // Чорна 1x1 текстура для обнулення слотів Bloom при повторному виклику тонемапу:
    Microsoft::WRL::ComPtr<ID3D11Texture2D> zeroBloomTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> zeroBloomSrv_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> visorSampler_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> visorLdrSrv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cleanLdrSrv_;

    // Ресурси для бінарного патчу 3D-голограм (PS b13):
    Microsoft::WRL::ComPtr<ID3D11PixelShader> holoPatchedPs_[3];
    bool holoPatchAttempted_[3]{};
    Microsoft::WRL::ComPtr<ID3D11Buffer> holoRemapCb_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> savedHoloPs_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> savedHoloCb13_;
    bool isHoloRemapped_ = false;
    struct HoloRemapCbData {
        float words[8];
    };
    CbUploadCache<HoloRemapCbData> holoRemapCbCache_;

    // Ресурси Geometry Shader для смуг суперкруїзу:
    Microsoft::WRL::ComPtr<ID3D11GeometryShader> supercruiseBarsGs_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> supercruiseBarsCb_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> barsRasterNoScissor_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> barsRasterScissor_;
    Microsoft::WRL::ComPtr<ID3D11GeometryShader> savedBarsGs_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> savedBarsGsCb0_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> savedBarsRs_;
    bool isBarsActive_ = false;
    struct SupercruiseBarsCbData {
        float params[4];
    };
    CbUploadCache<SupercruiseBarsCbData> supercruiseBarsCbCache_;

    // Позаекранні текстури інтерфейсу на нативній роздільності екрана D:
    Microsoft::WRL::ComPtr<ID3D11Texture2D> hdrLayerTex_;       // R16G16B16A16_FLOAT
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> hdrLayerRtv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> hdrLayerSrv_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> ldrLayerTex_;       // R8G8B8A8_UNORM
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> ldrLayerRtv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> ldrLayerSrv_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> multLayerTex_;      // R8G8B8A8_UNORM
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> multLayerRtv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> multLayerSrv_;

    // Окремий адитивний HDR/LDR шар спалахів зброї та влучань по щитах:
    Microsoft::WRL::ComPtr<ID3D11Texture2D> weaponsHdrTex_;       // R16G16B16A16_FLOAT
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> weaponsHdrRtv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> weaponsHdrSrv_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> weaponsLdrTex_;       // R8G8B8A8_UNORM
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> weaponsLdrRtv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> weaponsLdrSrv_;
    WeaponsLayerFrameState weaponsState_{};
    bool isWeaponsTonemapReissuing_ = false;

    // Збережений контекст для відновлення:
    D3D11_VIEWPORT savedViewports_[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT savedViewportCount_ = 0;
    D3D11_RECT savedScissors_[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT savedScissorCount_ = 0;
    bool viewportModified_ = false;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> savedRtv_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> savedDsv_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> savedBlend_;
    FLOAT savedBlendFactor_[4]{};
    UINT savedSampleMask_ = 0xFFFFFFFF;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> savedDsState_;
    UINT savedStencilRef_ = 0;

    // Збережений контекст для Tonemap Re-issue:
    D3D11_VIEWPORT savedToneViewport_{};
    UINT savedToneViewportCount_ = 0;
    D3D11_RECT savedToneScissors_[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT savedToneScissorCount_ = 0;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> savedToneRtv_;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> savedToneDsv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> savedToneSrvs_[5];
    Microsoft::WRL::ComPtr<ID3D11Buffer> savedToneExposureCb_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> savedToneBlend_;
    FLOAT savedToneBlendFactor_[4]{};
    UINT savedToneSampleMask_ = 0xFFFFFFFF;

    bool isIntercepting_ = false;
    bool isTonemapReissuing_ = false;
    bool hasHdrDraws_ = false;
    bool hdrLayerCleared_ = false;
    bool hasMultiplyDraws_ = false;
    bool multLayerCleared_ = false;
    bool resizedOnce_ = false;
    UINT visorW_ = 0;
    UINT visorH_ = 0;
    UINT width_ = 0;
    UINT height_ = 0;

    IdleResourceSlot hdrLayerIdleSlot_{kIdleThresholdUiAuxFrames};
    IdleResourceSlot ldrLayerIdleSlot_{kIdleThresholdUiAuxFrames};
    IdleResourceSlot multLayerIdleSlot_{kIdleThresholdUiAuxFrames};
    IdleResourceSlot weaponsHdrIdleSlot_{kIdleThresholdUiAuxFrames};
    IdleResourceSlot weaponsLdrIdleSlot_{kIdleThresholdUiAuxFrames};
    CreateTex2DFn createTex2DHook_ = nullptr;

    HRESULT createTexture2D(const D3D11_TEXTURE2D_DESC* desc,
                            const D3D11_SUBRESOURCE_DATA* init,
                            ID3D11Texture2D** out);
    void recordAllocationFault(const char* layerName, HRESULT hr);
    bool ensureHdrLayer(ID3D11DeviceContext* context);
    bool ensureLdrLayer(ID3D11DeviceContext* context);
    bool ensureMultLayer(ID3D11DeviceContext* context);
    bool ensureWeaponsHdrLayer();
    bool ensureWeaponsLdrLayer();
    void releaseHdrLayer();
    void releaseLdrLayer();
    void releaseMultLayer();
    void releaseWeaponsHdrLayer();
    void releaseWeaponsLdrLayer();

    void beginInterceptImpl(ID3D11DeviceContext* context, float jitterX, float jitterY,
                            UINT renderW, UINT renderH, bool isHdr,
                            ID3D11DepthStencilView* overrideDsv,
                            ID3D11DepthStencilState* overrideDsState,
                            UINT overrideStencilRef,
                            ID3D11BlendState* overrideBlend,
                            ID3D11RenderTargetView* knownOrigRtv,
                            ID3D11DepthStencilView* knownOrigDsv,
                            ID3D11BlendState* knownOrigBlend,
                            const FLOAT* knownOrigBlendFactor,
                            UINT knownOrigSampleMask,
                            ID3D11DepthStencilState* knownOrigDsState,
                            UINT knownOrigStencilRef);
    bool compositeImpl(ID3D11DeviceContext* context,
                       ID3D11ShaderResourceView* worldReconstruction,
                       ID3D11UnorderedAccessView* backbufferUav,
                       UINT outputWidth, UINT outputHeight,
                       bool debugView,
                       float sharpenStrength,
                       bool dither8Bit,
                       uint32_t ditherFrame);
    bool compositeToRtvImpl(ID3D11DeviceContext* context,
                            ID3D11ShaderResourceView* worldReconstruction,
                            ID3D11RenderTargetView* targetRtv,
                            UINT outputWidth, UINT outputHeight,
                            bool debugView,
                            bool callerRestoresState,
                            float sharpenStrength,
                            bool dither8Bit,
                            uint32_t ditherFrame);
    void updateCompositeConstants(ID3D11DeviceContext* context, UINT outputWidth, UINT outputHeight, bool debugView, float sharpenStrength, float ditherScale, uint32_t ditherFrame, bool ditherIsSrgb, UINT dirtyOriginX = 0, UINT dirtyOriginY = 0, UINT dirtyLimitX = 0, UINT dirtyLimitY = 0);
    struct CompositeCbData {
        uint32_t outputWidth;
        uint32_t outputHeight;
        uint32_t hasMultiply;
        uint32_t debugView;
        uint32_t visorMode;
        float bgBrightness;
        float bgGamma;
        float uiBrightness;
        float uiGamma;
        float bgAttenGamma;
        float sharpenStrength;
        uint32_t skipBlackFloor;
        float ditherScale;
        uint32_t ditherFrame;
        uint32_t ditherIsSrgb;
        uint32_t hasHdrUi;
        uint32_t hasWeaponsLayer;
        uint32_t padWeapons[3];
        uint32_t dirtyOriginX;
        uint32_t dirtyOriginY;
        uint32_t dirtyLimitX;
        uint32_t dirtyLimitY;
    };
    static_assert(sizeof(CompositeCbData) == sizeof(uint32_t) * 24, "CompositeCbData size mismatch");
    CbUploadCache<CompositeCbData> compositeCbCache_;
    TonemapTuning tonemapTuning_{};
    UiDirtyRect dirtyRect_{};
    bool lastCompositeUsedLocalizedScissor_ = false;
    bool hdrIdleReleased_ = false;
    bool ldrIdleReleased_ = false;
    bool multIdleReleased_ = false;
    bool weaponsHdrIdleReleased_ = false;
    bool weaponsLdrIdleReleased_ = false;
    uint32_t mem04IdleReleases_ = 0u;
    uint32_t mem04IdleReallocs_ = 0u;
    uint64_t mem04FreedBytes_ = 0u;
};

#endif // _WIN32

} // namespace edpe
