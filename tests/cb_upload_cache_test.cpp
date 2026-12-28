#include "cb_upload_cache.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <cstdio>

using Microsoft::WRL::ComPtr;

namespace {

int fail(int code, const char* msg) {
    std::fprintf(stderr, "cb_upload_cache_test FAIL [%d]: %s\n", code, msg);
    return code;
}

struct __declspec(uuid("3C7F8D10-9B24-4A61-82E5-51F7D2A9E402")) DestructionProbe : IUnknown {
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

void attachProbe(ID3D11DeviceChild* obj, bool* destroyedFlag) {
    *destroyedFlag = false;
    auto* probe = new DestructionProbe(destroyedFlag);
    obj->SetPrivateDataInterface(__uuidof(DestructionProbe), probe);
    probe->Release();
}

struct TestCb {
    float values[4];
};

bool createDynamicCb(ID3D11Device* dev, ComPtr<ID3D11Buffer>& out) {
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(TestCb);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    return SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &out)) && out != nullptr;
}

bool createDefaultCb(ID3D11Device* dev, ComPtr<ID3D11Buffer>& out) {
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(TestCb);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = 0;
    return SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &out)) && out != nullptr;
}

} // namespace

int main() {
    ComPtr<ID3D11Device> dev1, dev2;
    ComPtr<ID3D11DeviceContext> ctx1, ctx2;
    if (FAILED(D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &dev1, nullptr, &ctx1))) {
        return fail(1, "failed to create WARP device 1");
    }
    if (FAILED(D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &dev2, nullptr, &ctx2))) {
        return fail(2, "failed to create WARP device 2");
    }

    ComPtr<ID3D11Buffer> cbA, cbB, cbDefault, cbDev2;
    if (!createDynamicCb(dev1.Get(), cbA) ||
        !createDynamicCb(dev1.Get(), cbB) ||
        !createDefaultCb(dev1.Get(), cbDefault) ||
        !createDynamicCb(dev2.Get(), cbDev2)) {
        return fail(3, "failed to create test constant buffers");
    }

    edpe::CbUploadCache<TestCb> cache;
    const TestCb d1{{1.0f, 2.0f, 3.0f, 4.0f}};
    const TestCb d2{{1.0f, 2.0f, 3.0f, 5.0f}};

    // 1. First call uploads, identical skips, changed uploads.
    if (!cache.upload(ctx1.Get(), cbA.Get(), d1)) return fail(10, "initial upload failed");
    if (cache.uploadCount() != 1 || cache.skipCount() != 0 || !cache.isValid()) {
        return fail(11, "unexpected stats after initial upload");
    }
    if (!cache.upload(ctx1.Get(), cbA.Get(), d1)) return fail(12, "identical upload failed");
    if (cache.uploadCount() != 1 || cache.skipCount() != 1) {
        return fail(13, "identical payload did not skip Map");
    }
    if (!cache.upload(ctx1.Get(), cbA.Get(), d2)) return fail(14, "modified upload failed");
    if (cache.uploadCount() != 2 || cache.skipCount() != 1) {
        return fail(15, "modified payload did not trigger upload");
    }

    // 2. Switching to a different ID3D11Buffer* with identical data forces upload.
    if (!cache.upload(ctx1.Get(), cbB.Get(), d2)) return fail(20, "buffer-switch upload failed");
    if (cache.uploadCount() != 3 || cache.skipCount() != 1) {
        return fail(21, "buffer switch did not force upload");
    }

    // 3. invalidate() forces re-upload and releases retained COM reference.
    cache.invalidate();
    if (cache.isValid()) return fail(30, "cache still valid after invalidate()");
    if (!cache.upload(ctx1.Get(), cbB.Get(), d2)) return fail(31, "post-invalidate upload failed");
    if (cache.uploadCount() != 4 || cache.skipCount() != 1) {
        return fail(32, "post-invalidate upload did not re-upload");
    }

    // 4. Map failure on non-CPU-writable buffer leaves valid_ == false and does not corrupt lastBytes_.
    if (cache.upload(ctx1.Get(), cbDefault.Get(), d1)) {
        return fail(40, "expected Map failure on D3D11_USAGE_DEFAULT buffer");
    }
    if (cache.isValid() || cache.mapFailureCount() != 1 || cache.uploadCount() != 4) {
        return fail(41, "Map failure left cache valid or altered upload count");
    }
    if (!cache.upload(ctx1.Get(), cbB.Get(), d2)) return fail(42, "recovery upload failed");
    if (!cache.isValid() || cache.uploadCount() != 5) {
        return fail(43, "recovery upload after Map failure did not upload");
    }

    // 5. enableCache == false bypasses dirty check and uploads every time.
    if (!cache.upload(ctx1.Get(), cbB.Get(), d2, false)) return fail(50, "uncached upload 1 failed");
    if (!cache.upload(ctx1.Get(), cbB.Get(), d2, false)) return fail(51, "uncached upload 2 failed");
    if (cache.uploadCount() != 7 || cache.skipCount() != 1 || cache.isValid()) {
        return fail(52, "enableCache==false did not bypass cache");
    }

    // 6. Device switch and COM release check via DestructionProbe.
    bool destroyedDev2Buf = false;
    attachProbe(cbDev2.Get(), &destroyedDev2Buf);
    if (!cache.upload(ctx2.Get(), cbDev2.Get(), d1, true)) return fail(60, "dev2 upload failed");
    cbDev2.Reset();
    ctx2->ClearState();
    ctx2->Flush();
    if (destroyedDev2Buf) {
        return fail(61, "cache did not retain ABA-safe COM ref to active buffer");
    }
    cache.invalidate();
    ctx2->ClearState();
    ctx2->Flush();
    if (!destroyedDev2Buf) {
        return fail(62, "invalidate() leaked retained buffer COM ref");
    }

    std::printf("cb_upload_cache_test: ALL PASSED\n");
    return 0;
}
