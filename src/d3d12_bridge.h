#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string>

namespace edpe {

struct SharedD3D12Device;

// Zero-copy D3D11/D3D12 resource handles from the most recent upscaler evaluation on a slot.
struct BridgeFrameOutputs {
    ID3D12Device* d3d12Device = nullptr;
    uint32_t slot = 0;
    ID3D12Fence* doneFence = nullptr;
    uint64_t doneFenceValue = 0;
    ID3D11Texture2D* motionD3D11 = nullptr;
    ID3D12Resource* motionD3D12 = nullptr;
    ID3D11Texture2D* depthD3D11 = nullptr;
    ID3D12Resource* depthD3D12 = nullptr;
    ID3D11Texture2D* outputD3D11 = nullptr;
    ID3D12Resource* outputD3D12 = nullptr;
};

// Shared cross-API texture owned by D3D11 and opened on D3D12 via NT handle.
struct SharedBridgeTexture {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> d3d11;
    Microsoft::WRL::ComPtr<ID3D12Resource> d3d12;
    uint32_t width = 0;
    uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

    void reset() {
        d3d12.Reset();
        d3d11.Reset();
        width = 0;
        height = 0;
        format = DXGI_FORMAT_UNKNOWN;
    }

    bool isValid() const { return d3d11 != nullptr && d3d12 != nullptr; }
};

// Lazily-allocated shared D3D11/D3D12 texture slots for Phase 18.3b Neural Rendering (DLSS 5 NR).
// Allocated ONLY when [NeuralRendering] Enabled=1 and NR is active; zero VRAM overhead when off.
struct NeuralRenderingBridgeSlots {
    SharedBridgeTexture sceneColorIn;        // R16G16B16A16_FLOAT (workWidth x workHeight, pre-HUD)
    SharedBridgeTexture sceneColorOut;       // R16G16B16A16_FLOAT (workWidth x workHeight, NR UAV output)
    SharedBridgeTexture depthGuide;          // R32_FLOAT (guideWidth x guideHeight, reversed-Z)
    SharedBridgeTexture motionGuide;         // R16G16_FLOAT (guideWidth x guideHeight)
    SharedBridgeTexture unpackedNormalRough; // R16G16B16A16_FLOAT (guideWidth x guideHeight, optional G-Buffer guide)
    SharedBridgeTexture unpackedAlbedo;      // R8G8B8A8_UNORM (guideWidth x guideHeight, optional G-Buffer guide)
    SharedBridgeTexture unpackedMaterial;    // R16G16B16A16_FLOAT (guideWidth x guideHeight, optional G-Buffer guide)

    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> sceneColorOutSrv;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> unpackedNormalRoughUav;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> unpackedAlbedoUav;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> unpackedMaterialUav;

    uint32_t workWidth = 0;
    uint32_t workHeight = 0;
    uint32_t guideWidth = 0;
    uint32_t guideHeight = 0;
    bool hasGBufferGuides = false;

    void reset() {
        sceneColorOutSrv.Reset();
        unpackedNormalRoughUav.Reset();
        unpackedAlbedoUav.Reset();
        unpackedMaterialUav.Reset();
        sceneColorIn.reset();
        sceneColorOut.reset();
        depthGuide.reset();
        motionGuide.reset();
        unpackedNormalRough.reset();
        unpackedAlbedo.reset();
        unpackedMaterial.reset();
        workWidth = 0;
        workHeight = 0;
        guideWidth = 0;
        guideHeight = 0;
        hasGBufferGuides = false;
    }

    bool isCoreReady(uint32_t w, uint32_t h, uint32_t gw, uint32_t gh,
                     DXGI_FORMAT colorFmt = DXGI_FORMAT_UNKNOWN) const {
        const bool fmtOk = (colorFmt == DXGI_FORMAT_UNKNOWN) ||
                           (sceneColorIn.format == colorFmt && sceneColorOut.format == colorFmt);
        return sceneColorIn.isValid() && sceneColorOut.isValid() &&
               depthGuide.isValid() && motionGuide.isValid() &&
               workWidth == w && workHeight == h &&
               guideWidth == gw && guideHeight == gh &&
               fmtOk;
    }

    bool isGBufferReady() const {
        return hasGBufferGuides &&
               unpackedNormalRough.isValid() && unpackedNormalRoughUav != nullptr &&
               unpackedAlbedo.isValid() && unpackedAlbedoUav != nullptr &&
               unpackedMaterial.isValid() && unpackedMaterialUav != nullptr;
    }
};

// Isolated D3D11 <-> D3D12 interop bridge using shared NT handles and shared timeline fences.
// Keeps Elite's native D3D11 device untouched while allowing secondary D3D12 compute/FG work.
class D3D11D3D12Bridge {
public:
    static constexpr uint32_t kAllocatorCount = 4;

    D3D11D3D12Bridge() = default;
    ~D3D11D3D12Bridge();

    D3D11D3D12Bridge(const D3D11D3D12Bridge&) = delete;
    D3D11D3D12Bridge& operator=(const D3D11D3D12Bridge&) = delete;

    // Initializes secondary D3D12 device, direct command queue, command allocators, and shared fence
    // on the exact DXGI adapter backing d3d11Device (reusing an existing shared ID3D12Device for the
    // same d3d11Device + adapter when compatible).
    // When agilitySdkDir is non-null and holds D3D12Core.dll, the device is created through
    // ID3D12DeviceFactory from that Agility SDK runtime (some system runtimes, such as the Windows 10 inbox
    // one, may not offer FSR 4.1.2); if that fails the bridge falls back to the system D3D12 runtime.
    bool initialize(ID3D11Device* d3d11Device, const wchar_t* agilitySdkDir = nullptr);

    // Returns "<moduleDir>\\D3D12\\" if D3D12Core.dll is staged beside this module, or an empty string.
    static std::wstring stagedAgilitySdkDir();

    // True when the D3D12 device was created through ID3D12DeviceFactory for the requested Agility SDK version:
    // from the side-loaded D3D12Core.dll, or from a system runtime that already provides that version.
    bool usingAgilitySdk() const { return usingAgilitySdk_; }

    // Drains pending GPU work and releases all D3D12/shared resources.
    void shutdown();

    bool isInitialized() const { return initialized_; }

    // Lazily allocates/resizes shared D3D11/D3D12 slots for Neural Rendering (zero cost when NR is off).
    bool ensureNeuralRenderingSlots(uint32_t workWidth, uint32_t workHeight,
                                    uint32_t guideWidth, uint32_t guideHeight,
                                    bool allocateGBufferGuides,
                                    DXGI_FORMAT colorFormat = DXGI_FORMAT_R16G16B16A16_FLOAT);
    void releaseNeuralRenderingSlots();
    const NeuralRenderingBridgeSlots& neuralRenderingSlots() const { return nrSlots_; }

    enum class SharedTextureDirection : uint8_t {
        None = 0,
        D3D11ToD3D12 = 1,
        D3D12ToD3D11 = 2,
    };

    // Allocates a D3D11 texture with SHARED_NTHANDLE and opens the matching ID3D12Resource,
    // falling back to D3D12 D3D12_HEAP_FLAG_SHARED -> OpenSharedResource1 if D3D11->D3D12 fails.
    bool createSharedTexture(uint32_t width, uint32_t height, DXGI_FORMAT format,
                             UINT d3d11BindFlags, SharedBridgeTexture& out) const;

    SharedTextureDirection lastSharedTextureDirection() const { return lastSharedTextureDirection_; }
    void setForceD3D12SharedTextureFallbackForTest(bool force) { forceD3D12SharedTexFallback_ = force; }

    // Emits a D3D12 resource state transition barrier.
    static void transitionResource(ID3D12GraphicsCommandList* cmdList,
                                   ID3D12Resource* resource,
                                   D3D12_RESOURCE_STATES before,
                                   D3D12_RESOURCE_STATES after);

    // Emits up to two D3D12 resource state transition barriers in a single ResourceBarrier call.
    static void transitionResources2(ID3D12GraphicsCommandList* cmdList,
                                     ID3D12Resource* res0,
                                     D3D12_RESOURCE_STATES before0,
                                     D3D12_RESOURCE_STATES after0,
                                     ID3D12Resource* res1,
                                     D3D12_RESOURCE_STATES before1,
                                     D3D12_RESOURCE_STATES after1);

    // Returns the allocator ring slot index that the next beginCommandList() call will use.
    uint32_t nextAllocatorSlot() const { return frameCounter_ % kAllocatorCount; }

    // Opens a fresh command list for the next allocator ring slot (waits only if slot is still in flight).
    ID3D12GraphicsCommandList* beginCommandList(uint32_t& outSlot, bool* outDidCpuWait = nullptr);

    // Signals D3D11 fence, submits D3D12 command list after GPU wait on that fence, and signals completion.
    uint64_t submitAfterD3D11Signal(ID3D11DeviceContext4* ctx4, uint32_t slot, bool flushD11 = true);

    // Signals the shared fence on the D3D12 command queue and returns the signaled value (0 on failure).
    uint64_t signalD3D12Queue();

    // Enqueues a pure GPU-side wait on D3D11 for a prior D3D12 submission fence value.
    bool waitOnD3D11(ID3D11DeviceContext4* ctx4, uint64_t d12DoneFence) const;

    // Enqueues a pure GPU-side wait on D3D11 for the given allocator ring slot's last D3D12 work
    // (plus any external fences attached via recordSlotExternalFence).
    bool waitSlotOnD3D11(ID3D11DeviceContext4* ctx4, uint32_t slot);

    // Records an external D3D12 fence (e.g. from another bridge or DLSS-G async optical flow)
    // that must complete before `slot` is overwritten on D3D11 or D3D12.
    void recordSlotExternalFence(uint32_t slot, ID3D12Fence* fence, uint64_t value);

    // Queues GPU waits for any pending external fences recorded on `slot` onto D3D11 (no-op if none).
    bool waitSlotExternalWaitsOnD3D11(ID3D11DeviceContext4* ctx4, uint32_t slot);

    // Returns true if an external D3D12 fence is recorded on `slot` (populates first active fence).
    bool getSlotExternalFence(uint32_t slot, ID3D12Fence** outFence, uint64_t* outValue) const;

    // Blocks CPU until all previously submitted D3D12 work completes (used on resize/shutdown).
    void waitGpuIdle();

    // Queries completed D3D12->D3D11 fence value without blocking.
    uint64_t completedFenceValue() const;

    // Total number of CPU waits on allocator ring slots since initialize().
    uint64_t cpuWaitCount() const { return cpuWaitCount_; }
    uint64_t waitGpuIdleExecutedCount() const { return waitGpuIdleExecutedCount_; }
    uint64_t waitGpuIdleCoalescedCount() const { return waitGpuIdleCoalescedCount_; }

    // Overrides the active D3D12 command queue (e.g., with a Streamline-wrapped queue).
    // Passing nullptr restores the native queue created by initialize().
    bool setOverrideCommandQueue(ID3D12CommandQueue* overrideQueue);

    ID3D11Device* d3d11Device() const { return device11_; }
    ID3D11Device5* d3d11Device5() const { return device11_5_.Get(); }
    ID3D12Device* d3d12Device() const { return device12_.Get(); }
    ID3D12CommandQueue* commandQueue() const { return activeQueue(); }
    ID3D12Fence* d3d12Fence() const { return d12ToD11Fence12_.Get(); }
    ID3D11Fence* d3d11Fence() const { return d12ToD11Fence11_.Get(); }
    ID3D12Fence* d11ToD12Fence12() const { return d11ToD12Fence12_.Get(); }
    ID3D11Fence* d11ToD12Fence11() const { return d11ToD12Fence11_.Get(); }
    ID3D12Fence* d12ToD11Fence12() const { return d12ToD11Fence12_.Get(); }
    ID3D11Fence* d12ToD11Fence11() const { return d12ToD11Fence11_.Get(); }
    uint64_t sharedDeviceId() const { return sharedDeviceId_; }
    uint64_t timestampFrequency() const { return timestampFrequency_; }

    // Helper to dynamically serialize a D3D12 root signature without hard-linking d3d12.dll.
    static HRESULT serializeRootSignature(const D3D12_ROOT_SIGNATURE_DESC* desc,
                                          D3D_ROOT_SIGNATURE_VERSION version,
                                          ID3DBlob** blob,
                                          ID3DBlob** errorBlob);

private:
    ID3D12CommandQueue* activeQueue() const {
        return overrideQueue_ ? overrideQueue_.Get() : queue_.Get();
    }

    struct SlotExternalWait {
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        uint64_t value = 0;
    };

    bool initialized_ = false;
    HMODULE d3d12Module_ = nullptr;
    ID3D11Device* device11_ = nullptr; // Non-owning
    Microsoft::WRL::ComPtr<ID3D11Device5> device11_5_;
    std::shared_ptr<SharedD3D12Device> sharedDevice_; // keeps shared ID3D12Device + Agility runtime alive
    uint64_t sharedDeviceId_ = 0;
    bool usingAgilitySdk_ = false;
    Microsoft::WRL::ComPtr<ID3D12Device> device12_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> overrideQueue_;
    std::array<Microsoft::WRL::ComPtr<ID3D12CommandAllocator>, kAllocatorCount> allocators_;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cmdList_;
    // Separate monotonic shared fences (one writer per fence):
    // - d11ToD12: signaled ONLY by D3D11, waited ONLY by D3D12
    // - d12ToD11: signaled ONLY by D3D12, waited ONLY by D3D11 / CPU
    Microsoft::WRL::ComPtr<ID3D12Fence> d11ToD12Fence12_;
    Microsoft::WRL::ComPtr<ID3D11Fence> d11ToD12Fence11_;
    Microsoft::WRL::ComPtr<ID3D12Fence> d12ToD11Fence12_;
    Microsoft::WRL::ComPtr<ID3D11Fence> d12ToD11Fence11_;
    HANDLE fenceEvent_ = nullptr;
    uint64_t d11ToD12Value_ = 0;
    uint64_t d12ToD11Value_ = 0;
    uint64_t cpuWaitCount_ = 0;
    uint64_t lastIdleFenceValue_ = 0;
    uint64_t waitGpuIdleExecutedCount_ = 0;
    uint64_t waitGpuIdleCoalescedCount_ = 0;
    bool hasPendingQueueWork_ = false;
    std::array<uint64_t, kAllocatorCount> allocatorFence_{};
    std::array<std::array<SlotExternalWait, 2>, kAllocatorCount> slotExternalWaits_{};
    uint32_t frameCounter_ = 0;
    uint64_t timestampFrequency_ = 0;
    NeuralRenderingBridgeSlots nrSlots_;
    mutable SharedTextureDirection lastSharedTextureDirection_ = SharedTextureDirection::None;
    mutable bool loggedSharedTextureDirection_ = false;
    bool forceD3D12SharedTexFallback_ = false;
};

} // namespace edpe
