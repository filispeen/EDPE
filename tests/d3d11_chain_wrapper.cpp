// Stand-in for EDHM / 3Dmigoto: a d3d11.dll that wraps the device and replaces pixel shaders.
// Like 3Dmigoto, it hands out the real device through IDXGIDevice.
#include "d3d11_chain_test.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

namespace {
using Microsoft::WRL::ComPtr;

class WrappedDevice final : public ID3D11Device {
public:
    explicit WrappedDevice(ID3D11Device* real) : real_(real) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11Device) || riid == kChainTestWrapperGuid) {
            *out = static_cast<ID3D11Device*>(this);
            AddRef();
            return S_OK;
        }
        return real_->QueryInterface(riid, out);
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG refs = InterlockedDecrement(&refs_);
        if (!refs) delete this;
        return refs;
    }

    HRESULT STDMETHODCALLTYPE CreatePixelShader(const void*, SIZE_T, ID3D11ClassLinkage* linkage,
        ID3D11PixelShader** shader) override {
        static constexpr char source[] = "float4 main() : SV_Target { return float4(0, 1, 0, 1); }";
        ComPtr<ID3DBlob> code;
        const HRESULT hr = D3DCompile(source, sizeof(source) - 1, nullptr, nullptr, nullptr,
            "main", "ps_5_0", 0, 0, &code, nullptr);
        if (FAILED(hr)) return hr;
        return real_->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), linkage, shader);
    }

    // Everything else goes straight to the real device.
#define FWD(name, params, args) HRESULT STDMETHODCALLTYPE name params override { return real_->name args; }
    FWD(CreateBuffer, (const D3D11_BUFFER_DESC* a, const D3D11_SUBRESOURCE_DATA* b, ID3D11Buffer** c), (a, b, c))
    FWD(CreateTexture1D, (const D3D11_TEXTURE1D_DESC* a, const D3D11_SUBRESOURCE_DATA* b, ID3D11Texture1D** c), (a, b, c))
    FWD(CreateTexture2D, (const D3D11_TEXTURE2D_DESC* a, const D3D11_SUBRESOURCE_DATA* b, ID3D11Texture2D** c), (a, b, c))
    FWD(CreateTexture3D, (const D3D11_TEXTURE3D_DESC* a, const D3D11_SUBRESOURCE_DATA* b, ID3D11Texture3D** c), (a, b, c))
    FWD(CreateShaderResourceView, (ID3D11Resource* a, const D3D11_SHADER_RESOURCE_VIEW_DESC* b, ID3D11ShaderResourceView** c), (a, b, c))
    FWD(CreateUnorderedAccessView, (ID3D11Resource* a, const D3D11_UNORDERED_ACCESS_VIEW_DESC* b, ID3D11UnorderedAccessView** c), (a, b, c))
    FWD(CreateRenderTargetView, (ID3D11Resource* a, const D3D11_RENDER_TARGET_VIEW_DESC* b, ID3D11RenderTargetView** c), (a, b, c))
    FWD(CreateDepthStencilView, (ID3D11Resource* a, const D3D11_DEPTH_STENCIL_VIEW_DESC* b, ID3D11DepthStencilView** c), (a, b, c))
    FWD(CreateInputLayout, (const D3D11_INPUT_ELEMENT_DESC* a, UINT b, const void* c, SIZE_T d, ID3D11InputLayout** e), (a, b, c, d, e))
    FWD(CreateVertexShader, (const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11VertexShader** d), (a, b, c, d))
    FWD(CreateGeometryShader, (const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11GeometryShader** d), (a, b, c, d))
    FWD(CreateGeometryShaderWithStreamOutput, (const void* a, SIZE_T b, const D3D11_SO_DECLARATION_ENTRY* c, UINT d, const UINT* e, UINT f, UINT g, ID3D11ClassLinkage* h, ID3D11GeometryShader** i), (a, b, c, d, e, f, g, h, i))
    FWD(CreateHullShader, (const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11HullShader** d), (a, b, c, d))
    FWD(CreateDomainShader, (const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11DomainShader** d), (a, b, c, d))
    FWD(CreateComputeShader, (const void* a, SIZE_T b, ID3D11ClassLinkage* c, ID3D11ComputeShader** d), (a, b, c, d))
    FWD(CreateClassLinkage, (ID3D11ClassLinkage** a), (a))
    FWD(CreateBlendState, (const D3D11_BLEND_DESC* a, ID3D11BlendState** b), (a, b))
    FWD(CreateDepthStencilState, (const D3D11_DEPTH_STENCIL_DESC* a, ID3D11DepthStencilState** b), (a, b))
    FWD(CreateRasterizerState, (const D3D11_RASTERIZER_DESC* a, ID3D11RasterizerState** b), (a, b))
    FWD(CreateSamplerState, (const D3D11_SAMPLER_DESC* a, ID3D11SamplerState** b), (a, b))
    FWD(CreateQuery, (const D3D11_QUERY_DESC* a, ID3D11Query** b), (a, b))
    FWD(CreatePredicate, (const D3D11_QUERY_DESC* a, ID3D11Predicate** b), (a, b))
    FWD(CreateCounter, (const D3D11_COUNTER_DESC* a, ID3D11Counter** b), (a, b))
    FWD(CreateDeferredContext, (UINT a, ID3D11DeviceContext** b), (a, b))
    FWD(OpenSharedResource, (HANDLE a, REFIID b, void** c), (a, b, c))
    FWD(CheckFormatSupport, (DXGI_FORMAT a, UINT* b), (a, b))
    FWD(CheckMultisampleQualityLevels, (DXGI_FORMAT a, UINT b, UINT* c), (a, b, c))
    FWD(CheckCounter, (const D3D11_COUNTER_DESC* a, D3D11_COUNTER_TYPE* b, UINT* c, LPSTR d, UINT* e, LPSTR f, UINT* g, LPSTR h, UINT* i), (a, b, c, d, e, f, g, h, i))
    FWD(CheckFeatureSupport, (D3D11_FEATURE a, void* b, UINT c), (a, b, c))
    FWD(GetPrivateData, (REFGUID a, UINT* b, void* c), (a, b, c))
    FWD(SetPrivateData, (REFGUID a, UINT b, const void* c), (a, b, c))
    FWD(SetPrivateDataInterface, (REFGUID a, const IUnknown* b), (a, b))
    FWD(GetDeviceRemovedReason, (), ())
    FWD(SetExceptionMode, (UINT a), (a))
#undef FWD
    void STDMETHODCALLTYPE CheckCounterInfo(D3D11_COUNTER_INFO* info) override { real_->CheckCounterInfo(info); }
    D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetFeatureLevel() override { return real_->GetFeatureLevel(); }
    UINT STDMETHODCALLTYPE GetCreationFlags() override { return real_->GetCreationFlags(); }
    void STDMETHODCALLTYPE GetImmediateContext(ID3D11DeviceContext** context) override { real_->GetImmediateContext(context); }
    UINT STDMETHODCALLTYPE GetExceptionMode() override { return real_->GetExceptionMode(); }

private:
    ComPtr<ID3D11Device> real_;
    volatile ULONG refs_ = 1;
};
} // namespace

// Exported as D3D11CreateDevice (see CMakeLists.txt).
extern "C" HRESULT WINAPI ChainTestCreateDevice(IDXGIAdapter* adapter, D3D_DRIVER_TYPE type, HMODULE software,
    UINT flags, const D3D_FEATURE_LEVEL* levels, UINT levelCount, UINT sdk, ID3D11Device** device,
    D3D_FEATURE_LEVEL* level, ID3D11DeviceContext** context) {
    wchar_t path[MAX_PATH]{};
    if (!GetSystemDirectoryW(path, MAX_PATH) || wcscat_s(path, L"\\d3d11.dll")) return E_FAIL;
    const HMODULE system = LoadLibraryW(path);
    const auto create = system ? reinterpret_cast<decltype(&D3D11CreateDevice)>(
        GetProcAddress(system, "D3D11CreateDevice")) : nullptr;
    if (!create) return E_FAIL;
    const HRESULT hr = create(adapter, type, software, flags, levels, levelCount, sdk, device, level, context);
    if (SUCCEEDED(hr) && device && *device) {
        auto* wrapped = new WrappedDevice(*device);
        (*device)->Release();
        *device = wrapped;
    }
    return hr;
}
