#pragma once

#include "temporal_inputs.h"

#include <d3d11.h>
#include <memory>

struct ID3D11DeviceContext4;
struct ID3D12Fence;

namespace edpe {

struct BridgeFrameOutputs;
struct MotionPassExternalOutputs;

// Intel XeSS Super Resolution & Native AA engine using dynamically loaded libxess.dll
// over EDPE's D3D11/D3D12 interop bridge (works on Intel Arc XMX as well as NVIDIA/AMD DP4a).
class IntelXessEngine {
public:
    IntelXessEngine();
    ~IntelXessEngine();

    IntelXessEngine(const IntelXessEngine&) = delete;
    IntelXessEngine& operator=(const IntelXessEngine&) = delete;

    // Cheap file check: true when libxess.dll sits beside dxgi.dll (or executable).
    static bool filesPresent();

    // Loads libxess.dll and reads version info; D3D12 bridge creation is deferred until ensureBridgeReady().
    bool initialize(ID3D11Device* device);
    bool ensureBridgeReady();

    // Releases the XeSS context and shared bridge textures to save VRAM when XeSS is inactive,
    // keeping the D3D12 bridge and loaded DLL alive for fast re-activation.
    void releaseResources();
    void shutdown();

    bool isReady() const;
    const wchar_t* lastError() const;
    const char* providerLabel() const;

    bool evaluate(ID3D11DeviceContext* context,
                  const TemporalFrameInputs& inputs,
                  ID3D11Texture2D* destination);

    void resetHistory();

    void setAllowZeroCopyOutput(bool allow);
    bool wasLastEvalZeroCopy() const;
    ID3D11Texture2D* latestOutputTexture() const;
    ID3D11ShaderResourceView* latestOutputSrv() const;
    bool acquireSharedMotionDepthSlot(ID3D11DeviceContext4* ctx4,
                                      uint32_t renderW,
                                      uint32_t renderH,
                                      MotionPassExternalOutputs* out);
    bool getLatestBridgeFrameOutputs(BridgeFrameOutputs* out) const;
    void recordSlotExternalFence(uint32_t slot, ID3D12Fence* fence, uint64_t value);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace edpe
