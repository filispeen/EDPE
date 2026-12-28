#include "transient_surface_pool.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <cstdio>

using Microsoft::WRL::ComPtr;

namespace {

int fail(int code, const char* msg) {
    std::fprintf(stderr, "transient_surface_pool_test FAIL [%d]: %s\n", code, msg);
    return code;
}

struct __declspec(uuid("6A92E1C4-31D8-4E5B-9A7C-2B8F0D1E3C11")) DestructionProbe : IUnknown {
    std::atomic<ULONG> refs{1};
    bool* destroyedFlag = nullptr;

    explicit DestructionProbe(bool* flag) : destroyedFlag(flag) {}
    ~DestructionProbe() {
        if (destroyedFlag) *destroyedFlag = true;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(DestructionProbe)) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return refs.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = refs.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (r == 0u) delete this;
        return r;
    }
};

void attachProbe(ID3D11Resource* res, bool* destroyedFlag) {
    *destroyedFlag = false;
    auto* probe = new DestructionProbe(destroyedFlag);
    res->SetPrivateDataInterface(__uuidof(DestructionProbe), probe);
    probe->Release();
}

} // namespace

int main() {
    ComPtr<ID3D11Device> dev1;
    ComPtr<ID3D11DeviceContext> ctx1;
    if (FAILED(D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &dev1, nullptr, &ctx1))) {
        return fail(1, "failed to create WARP device 1");
    }

    ComPtr<ID3D11Device> dev2;
    ComPtr<ID3D11DeviceContext> ctx2;
    if (FAILED(D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &dev2, nullptr, &ctx2))) {
        return fail(2, "failed to create WARP device 2");
    }

    auto& pool = edpe::TransientSurfacePool::instance();
    pool.reset();
    pool.resetStats();
    pool.setEnabled(true);
    pool.setMaxIdleFrames(120u);

    constexpr UINT kBind = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

    // 1. Sequential acquire -> release -> acquire returns the exact same ID3D11Texture2D*.
    ID3D11Texture2D* texA = nullptr;
    bool destroyedA = false;
    {
        auto l1 = pool.acquire(dev1.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, kBind, "PoolTestA");
        if (!l1 || !l1.texture() || !l1.rtv() || !l1.srv() || !l1.uav()) {
            return fail(10, "initial acquire failed or missing views");
        }
        texA = l1.texture();
        attachProbe(texA, &destroyedA);
    }
    if (destroyedA) {
        return fail(11, "pooled texture destroyed on normal release");
    }
    {
        auto l2 = pool.acquire(dev1.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, kBind, "PoolTestA");
        if (!l2 || l2.texture() != texA) {
            return fail(12, "sequential acquire did not reuse same ID3D11Texture2D*");
        }
    }
    {
        const auto st = pool.stats();
        if (st.hits != 1 || st.misses != 1 || st.overlapAllocs != 0 || st.activeLeases != 0) {
            return fail(13, "unexpected stats after sequential reuse");
        }
    }

    // 2. Simultaneous dual-lease returns two distinct textures; releasing both reuses both.
    ID3D11Texture2D* texB = nullptr;
    bool destroyedB = false;
    {
        auto l1 = pool.acquire(dev1.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, kBind);
        auto l2 = pool.acquire(dev1.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, kBind);
        if (!l1 || !l2 || l1.texture() == l2.texture()) {
            return fail(20, "simultaneous leases returned aliased texture");
        }
        texB = l2.texture();
        attachProbe(texB, &destroyedB);
    }
    {
        auto l1 = pool.acquire(dev1.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, kBind);
        auto l2 = pool.acquire(dev1.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, kBind);
        if (!l1 || !l2 || l1.texture() == l2.texture()) {
            return fail(21, "re-acquired simultaneous leases aliased");
        }
        const bool samePair = (l1.texture() == texA && l2.texture() == texB) ||
                              (l1.texture() == texB && l2.texture() == texA);
        if (!samePair) {
            return fail(22, "simultaneous re-acquire did not reuse the two pooled slots");
        }
    }
    {
        const auto st = pool.stats();
        if (st.overlapAllocs != 1 || st.totalCreated != 2 || st.pooledCount != 2) {
            return fail(23, "unexpected stats after overlap alloc and reuse");
        }
    }

    // 3. Size/format/bindFlags mismatch allocates distinct textures; reset() releases all COM refs.
    bool destroyedSize = false;
    bool destroyedFmt = false;
    bool destroyedBind = false;
    {
        auto lSize = pool.acquire(dev1.Get(), 128, 64, DXGI_FORMAT_R8G8B8A8_UNORM, kBind);
        auto lFmt = pool.acquire(dev1.Get(), 64, 64, DXGI_FORMAT_R16G16B16A16_FLOAT, kBind);
        auto lBind = pool.acquire(dev1.Get(), 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
        if (!lSize || !lFmt || !lBind) {
            return fail(30, "mismatch acquires failed");
        }
        if (lSize.texture() == texA || lFmt.texture() == texA || lBind.texture() == texA ||
            lSize.texture() == lFmt.texture() || lSize.texture() == lBind.texture() ||
            lFmt.texture() == lBind.texture()) {
            return fail(31, "mismatched keys unexpectedly aliased");
        }
        if (lBind.rtv() != nullptr || lBind.uav() != nullptr || lBind.srv() == nullptr) {
            return fail(32, "bind-flag-gated views incorrect");
        }
        attachProbe(lSize.texture(), &destroyedSize);
        attachProbe(lFmt.texture(), &destroyedFmt);
        attachProbe(lBind.texture(), &destroyedBind);
    }
    pool.reset();
    ctx1->ClearState();
    ctx1->Flush();
    if (!destroyedA || !destroyedB || !destroyedSize || !destroyedFmt || !destroyedBind) {
        return fail(33, "reset() leaked one or more pooled COM textures");
    }
    if (pool.stats().pooledCount != 0) {
        return fail(34, "pooledCount != 0 after reset()");
    }

    // 4. Idle eviction after maxIdleFrames.
    pool.resetStats();
    pool.setMaxIdleFrames(3u);
    bool destroyedIdle = false;
    {
        auto l = pool.acquire(dev1.Get(), 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
        if (!l) return fail(40, "idle test acquire failed");
        attachProbe(l.texture(), &destroyedIdle);
    }
    pool.tickFrame();
    pool.tickFrame();
    if (destroyedIdle || pool.stats().pooledCount != 1) {
        return fail(41, "slot evicted prematurely before maxIdleFrames");
    }
    pool.tickFrame();
    ctx1->ClearState();
    ctx1->Flush();
    if (!destroyedIdle || pool.stats().evictions != 1 || pool.stats().pooledCount != 0) {
        return fail(42, "slot not evicted with refcount==0 at maxIdleFrames");
    }

    // 5. Device change automatically resets old device slots.
    pool.setMaxIdleFrames(120u);
    bool destroyedDev1 = false;
    bool destroyedDev2 = false;
    {
        auto l1 = pool.acquire(dev1.Get(), 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
        if (!l1) return fail(50, "dev1 acquire failed");
        attachProbe(l1.texture(), &destroyedDev1);
    }
    {
        auto l2 = pool.acquire(dev2.Get(), 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
        if (!l2) return fail(51, "dev2 acquire failed");
        attachProbe(l2.texture(), &destroyedDev2);
        ctx1->ClearState();
        ctx1->Flush();
        if (!destroyedDev1) {
            return fail(52, "old device slot not released on device switch");
        }
    }
    pool.reset();
    ctx2->ClearState();
    ctx2->Flush();
    if (!destroyedDev2) {
        return fail(53, "dev2 slot leaked on reset()");
    }

    // 6. Disabled mode bypasses pooling and destroys immediately on release.
    pool.setEnabled(false);
    bool destroyedDisabled = false;
    {
        auto l = pool.acquire(dev1.Get(), 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
        if (!l) return fail(60, "disabled-mode acquire failed");
        attachProbe(l.texture(), &destroyedDisabled);
    }
    ctx1->ClearState();
    ctx1->Flush();
    if (!destroyedDisabled || pool.stats().pooledCount != 0) {
        return fail(61, "disabled mode retained pooled texture");
    }

    // 7. Reset while a lease is still live drops pool refs without breaking or leaking the live lease.
    pool.setEnabled(true);
    bool destroyedLive = false;
    {
        auto live = pool.acquire(dev1.Get(), 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
        if (!live) return fail(70, "live-reset acquire failed");
        attachProbe(live.texture(), &destroyedLive);
        pool.reset();
        if (pool.stats().pooledCount != 0) {
            return fail(71, "pool did not clear pooledCount on reset while lease live");
        }
        if (destroyedLive) {
            return fail(72, "live lease destroyed before exiting scope");
        }
    }
    ctx1->ClearState();
    ctx1->Flush();
    if (!destroyedLive || pool.stats().activeLeases != 0) {
        return fail(73, "live lease leaked after post-reset release");
    }

    pool.reset();
    std::printf("transient_surface_pool_test: ALL PASSED\n");
    return 0;
}
