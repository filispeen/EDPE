// Verifies [Proxy] ChainD3D11Dll against a wrapper d3d11.dll next to the executable.
// The executable is named elitedangerous_* because EDPE installs its import hooks only in Elite.
#include "d3d11_chain_test.h"
#include "shader_probe.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <string>
#include <windows.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace {
int fail(const char* what) {
    std::printf("FAIL: %s\n", what);
    return 1;
}

int run(const wchar_t* proxyPath, bool chain) {
    wchar_t exe[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return fail("executable path");
    std::wstring dir(exe);
    dir.resize(dir.find_last_of(L'\\'));
    const std::wstring ini = dir + L"\\edpe.ini";
    // Keep the test away from the user's Elite settings, Discord and the network.
    SetEnvironmentVariableW(L"LOCALAPPDATA", dir.c_str());
    const bool configured =
        WritePrivateProfileStringW(L"Proxy", L"ChainD3D11Dll", chain ? L"Auto" : L"Off", ini.c_str()) &&
        WritePrivateProfileStringW(L"Upscaler", L"AutoSyncEliteConfig", L"0", ini.c_str()) &&
        WritePrivateProfileStringW(L"Discord", L"Enabled", L"0", ini.c_str()) &&
        WritePrivateProfileStringW(L"Update", L"CheckForUpdates", L"0", ini.c_str());
    if (!configured) return fail("write edpe.ini");

    const HMODULE proxy = LoadLibraryW(proxyPath);
    if (!proxy) return fail("load EDPE");
    const auto createFactory = reinterpret_cast<decltype(&CreateDXGIFactory1)>(
        GetProcAddress(proxy, "CreateDXGIFactory1"));
    ComPtr<IDXGIFactory1> factory;
    if (!createFactory || FAILED(createFactory(IID_PPV_ARGS(&factory)))) return fail("create factory");

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &device, nullptr, &context))) return fail("create device");
    ComPtr<IUnknown> wrapper;
    const bool wrapped = SUCCEEDED(device->QueryInterface(kChainTestWrapperGuid,
        reinterpret_cast<void**>(wrapper.GetAddressOf())));
    if (wrapped != chain) return fail(chain ? "wrapper was bypassed" : "wrapper used with chaining off");

    constexpr char source[] = "float4 main() : SV_Target { return float4(1, 0, 0, 1); }";
    ComPtr<ID3DBlob> code;
    if (FAILED(D3DCompile(source, sizeof(source) - 1, nullptr, nullptr, nullptr, "main", "ps_5_0",
            0, 0, &code, nullptr))) return fail("compile shader");
    ComPtr<ID3D11PixelShader> shader;
    if (FAILED(device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader)))
        return fail("create shader");

    // HUD classification must see the shader the game asked for...
    std::uint64_t hash = 0;
    UINT size = sizeof(hash);
    if (FAILED(shader->GetPrivateData(kEdpeShaderHashGuid, &size, &hash)))
        return fail("EDPE did not observe the shader");
    if (hash != EdpeShaderHash(code->GetBufferPointer(), code->GetBufferSize()))
        return fail("hash is not the game's shader");
    // ...while the digest still describes the bytecode that really runs.
    std::uint8_t digest[16]{};
    size = sizeof(digest);
    if (FAILED(shader->GetPrivateData(kEdpeDxbcDigestGuid, &size, digest))) return fail("no digest");
    const bool original = std::memcmp(digest,
        static_cast<const std::uint8_t*>(code->GetBufferPointer()) + 4, sizeof(digest)) == 0;
    if (original == chain) return fail("digest does not match the running shader");
    return 0;
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    const bool chain = argc == 3 && std::wcscmp(argv[2], L"chain") == 0;
    if (argc != 3 || (!chain && std::wcscmp(argv[2], L"off") != 0)) return 2;
    const int result = run(argv[1], chain);
    std::fflush(stdout);
    // EDPE keeps worker threads alive; skip static teardown like the game does.
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(result));
}
