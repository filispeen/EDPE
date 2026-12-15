#pragma once
#include <d3d11.h>
#include <windows.h>

void hookShaderCreation(ID3D11Device* device);
void processDeviceCreated(ID3D11Device* device, ID3D11DeviceContext* context, UINT flags, D3D_FEATURE_LEVEL featureLevel);
ID3D11Device* GetPrimaryD3D11Device();
void SetPrimaryD3D11Device(ID3D11Device* device, ID3D11DeviceContext* context = nullptr);
void ResetPrimaryD3D11Device();
void ObserveDxgiFactory(REFIID iid, void* factory);
void ObserveDxgiSwapChain(IDXGISwapChain* swap_chain);
void ObserveDxgiFactory(REFIID iid, void* factory);
void EnsureRenderDocFactoryHooked();
void syncConfigOnce();

struct ObservedSwapChainPresentInfo {
    bool flipUpgraded = false;
    bool nativeFlipModel = false;
    bool tearingEnabled = false;
    UINT bufferCount = 0;
    bool exclusiveFullscreen = false;
};
ObservedSwapChainPresentInfo GetObservedSwapChainPresentInfo();
int& edpeSwapChainFlipMutationDepth();

namespace edpe {
void installD3D11Hooks();
bool isSmoothMotionDetected();
}

extern "C" HRESULT WINAPI EdpeD3D11CreateDevice(
    IDXGIAdapter* adapter,
    D3D_DRIVER_TYPE driver_type,
    HMODULE software,
    UINT flags,
    const D3D_FEATURE_LEVEL* feature_levels,
    UINT feature_level_count,
    UINT sdk_version,
    ID3D11Device** device,
    D3D_FEATURE_LEVEL* feature_level,
    ID3D11DeviceContext** context);

extern "C" HRESULT WINAPI EdpeD3D11CreateDeviceAndSwapChain(
    IDXGIAdapter* pAdapter,
    D3D_DRIVER_TYPE DriverType,
    HMODULE Software,
    UINT Flags,
    const D3D_FEATURE_LEVEL* pFeatureLevels,
    UINT FeatureLevels,
    UINT SDKVersion,
    const DXGI_SWAP_CHAIN_DESC* pSwapChainDesc,
    IDXGISwapChain** ppSwapChain,
    ID3D11Device** ppDevice,
    D3D_FEATURE_LEVEL* pFeatureLevel,
    ID3D11DeviceContext** ppImmediateContext);
