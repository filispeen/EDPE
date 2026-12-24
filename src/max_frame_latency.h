#pragma once

#include <d3d11.h>
#include <dxgi1_2.h>

#include <atomic>
#include <cstdint>
#include <mutex>

namespace edpe {

struct MaxFrameLatencyDiagnostics {
    bool attached = false;
    bool active = false;
    bool suppressed = false;
    bool bypassedByEnv = false;
    unsigned configuredLatency = 0; // 0 = game default, 1..3 = forced queue cap
    unsigned cobraLatency = 3;      // Latest value observed/queried from Cobra
    unsigned appliedLatency = 3;    // Actual value currently applied to primary IDXGIDevice1
};

// PLAT-03: Intercepts IDXGIDevice1::SetMaximumFrameLatency (vtable slot 12) on the
// primary game device only, recording Cobra's requested latency and applying an optional
// queue depth cap (1..3) when active. Restores cobraLatency_ automatically when
// disabled, suppressed (e.g. FG / Reflex / Anti-Lag 2), or detached.
class MaxFrameLatencyController {
public:
    static constexpr size_t kSetMaxFrameLatencySlot = 12;

    static MaxFrameLatencyController& instance();

    MaxFrameLatencyController() = default;
    ~MaxFrameLatencyController();

    MaxFrameLatencyController(const MaxFrameLatencyController&) = delete;
    MaxFrameLatencyController& operator=(const MaxFrameLatencyController&) = delete;

    // Latches the primary game IDXGIDevice1* (ignoring subsequent secondary devices).
    // Bypassed cleanly under Wine/Proton or when RenderDoc is loaded.
    bool attachPrimaryDevice(ID3D11Device* d3d11Device, bool isWine, bool renderDocLoaded);

    // Direct IDXGIDevice1 attachment for deterministic unit testing (no DLL pinning).
    bool attachDxgiDevice1ForTest(IDXGIDevice1* dxgiDev1,
                                  bool isWine = false,
                                  bool renderDocLoaded = false);

    // Sets configured latency (0 = game default, 1..3 = queue cap).
    void setConfiguredLatency(unsigned latency);

    // Suppresses override (restoring cobraLatency_) while FG or Reflex/Anti-Lag 2 is active.
    void setSuppressed(bool suppressed);

    // Restores cobraLatency_, releases held COM reference, and clears latched device.
    void detachPrimaryDevice();

    // Restores the patched vtable slot (used by unit tests before destroying mock vtables).
    void unhookForTest();

    MaxFrameLatencyDiagnostics diagnostics() const;

private:
    using SetMaximumFrameLatencyFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIDevice1*, UINT);

    bool attachInternal(IDXGIDevice1* dxgiDev1, bool isWine, bool renderDocLoaded, bool pinModule);
    void applyEffectiveLatency();

    static HRESULT STDMETHODCALLTYPE hookedSetMaximumFrameLatency(IDXGIDevice1* self, UINT maxLatency);
    HRESULT onHookedSetMaximumFrameLatency(IDXGIDevice1* self, UINT maxLatency);

    mutable std::mutex stateMutex_;
    IDXGIDevice1* primaryDxgiDev1_ = nullptr; // Owns 1 COM ref while attached
    void** patchedVtable_ = nullptr;
    SetMaximumFrameLatencyFn origSetMaximumFrameLatency_ = nullptr;

    std::atomic<bool> attached_{false};
    std::atomic<bool> bypassedByEnv_{false};
    std::atomic<bool> suppressed_{false};
    std::atomic<unsigned> configuredLatency_{0};
    std::atomic<unsigned> cobraLatency_{3};
    std::atomic<unsigned> appliedLatency_{3};
    std::atomic<unsigned> effectiveOverride_{0};
};

} // namespace edpe
