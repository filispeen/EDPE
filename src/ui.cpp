#include "ui.h"
#include "log.h"
#include "context_census.h"
#include "ui_layer.h"
#include "upscaler_backend.h"
#include "fg_integration.h"
#include "frame_limiter.h"
#include "loading_mesh.h"
#include "ngx_context.h"
#include "capture_format.h"
#include "config.h"
#include "perf_overlay.h"
#include "input_hook.h"
#include "jitter_logger.h"
#include "jitter_view_recorder.h"
#include "renderdoc_support.h"
#include "sampler_bias_manager.h"
#include "profiler.h"


#include <d3d11_1.h>
#include "d3d_compile_flags.h"
#include <d3dcompiler.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <windows.h>
#include <shellapi.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace {
struct InputMessage {
    HWND window;
    UINT message;
    WPARAM wparam;
    LPARAM lparam;
};

struct UiState {
    enum class CaptureKind {
        Depth,
        Motion,
        SceneColor,
        EarlyHdr,
        Backbuffer,
        Comparison,
        ComparisonBefore,
        ComparisonAfter,
        Hud,
    };

    struct TextureCaptureRequest {
        ID3D11Texture2D* staging = nullptr;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        UINT width = 0;
        UINT height = 0;
        unsigned attempts = 0;
        CaptureKind kind = CaptureKind::Depth;
        int index = -1;
        SYSTEMTIME timestamp{};
        std::wstring custom_name;
    };

    IDXGISwapChain* swap_chain = nullptr; // Weak: the game's Release owns its lifetime.
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    ID3D11RenderTargetView* backbuffer_rtv = nullptr;
    ID3D11Texture2D* depth_copy = nullptr;
    ID3D11ShaderResourceView* depth_srv = nullptr;
    ID3D11Texture2D* color_copy = nullptr;
    ID3D11ShaderResourceView* color_srv = nullptr;
    ID3D11ShaderResourceView* early_color_srv = nullptr;
    ID3D11ShaderResourceView* motion_srv = nullptr;
    ID3D11Texture2D* hud_copy = nullptr;
    ID3D11ShaderResourceView* hud_srv = nullptr;
    ImFont* font_proggy_forever = nullptr;
    std::vector<TextureCaptureRequest> pending_captures;
    // Comparison frames waiting for the performance HUD to be drawn onto them
    // (drawn in UiOnPresent, then handed to the normal BMP capture queue).
    struct OverlayCaptureItem {
        ID3D11Texture2D* texture = nullptr;
        ID3D11RenderTargetView* rtv = nullptr;
        std::wstring name;
        SYSTEMTIME time{};
        int backendId = -1;  // 0 = Before, 1 = DLSS, 2 = FSR, 3 = TAA, -1 = live HUD values
        float upscalerMs = 0.0f;
    };
    std::vector<OverlayCaptureItem> overlay_items;
    unsigned capture_serial = 0;
    bool pending_backbuffer_capture = false;
    bool snapshot_ready = false;
    UINT motion_width = 0;
    UINT motion_height = 0;
    bool motion_window_open = true;
    ID3D11PixelShader* motion_preview_shader = nullptr;
    bool motion_shader_failed = false;
    UINT color_width = 0;
    UINT color_height = 0;
    int color_snapshot_index = -1;
    bool color_window_open = true;
    bool color_image_logged = false;
    UINT early_color_width = 0;
    UINT early_color_height = 0;
    bool early_color_window_open = true;
    ID3D11PixelShader* depth_contrast_shader = nullptr;
    bool depth_shader_failed = false;
    bool depth_contrast = true;
    bool depth_shader_logged = false;
    ID3D11Texture2D* depth_samples = nullptr;
    DXGI_FORMAT depth_sample_format = DXGI_FORMAT_UNKNOWN;
    unsigned depth_sample_attempts = 0;
    bool depth_range_valid = false;
    bool depth_center_valid = false;
    float depth_min = 0;
    float depth_max = 0;
    float depth_center = 0;
    UINT depth_width = 0;
    UINT depth_height = 0;
    int depth_candidate = 1;
    int depth_snapshot_index = -1;
    bool depth_window_open = true;
    bool depth_image_logged = false;
    UINT hud_width = 0;
    UINT hud_height = 0;
    bool hud_window_open = true;
    bool hud_image_logged = false;
    bool debug_view_open = false;
    ImGuiContext* imgui = nullptr;
    HWND window = nullptr;
    WNDPROC original_wndproc = nullptr;
    bool failed = false;
    bool input_logged = false;
    wchar_t last_comparison_saved[128]{};
} ui;
std::atomic<bool> menu_visible{false};
std::mutex input_mutex;
std::vector<InputMessage> pending_input;
std::vector<InputMessage> render_input;
ImGuiStyle s_base_imgui_style;
bool s_base_style_initialized = false;
static bool s_reset_menu_layout = false;

void TextDisabledWrapped(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

bool isInputMessage(UINT message) {
    if (message >= WM_MOUSEFIRST && message <= WM_MOUSELAST) return true;
    if (message >= WM_KEYFIRST && message <= WM_KEYLAST) return true;
    return message == WM_INPUT;
}
} // namespace

bool UiProcessInput(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if ((message == WM_KEYDOWN || message == WM_SYSKEYDOWN) &&
        wparam == VK_F5 && !(lparam & (1LL << 30))) {
        const bool new_visible = !menu_visible.load();
        menu_visible.store(new_visible);
        if (new_visible) {
            edpe::releaseCursorForMenu();
        } else {
            if (ui.imgui) {
                ImGuiContext* prev = ImGui::GetCurrentContext();
                ImGui::SetCurrentContext(ui.imgui);
                ImGuiIO& io = ImGui::GetIO();
                io.ClearInputKeys();
                io.ClearInputMouse();
                if (prev) ImGui::SetCurrentContext(prev);
            }
            edpe::restoreCursorAfterMenu(ui.window ? ui.window : window);
        }
        return true;
    }
    if ((message == WM_KEYUP || message == WM_SYSKEYUP) && wparam == VK_F5) return true;

    auto& cfg = edpe::Config::instance();

    if ((message == WM_KEYDOWN || message == WM_SYSKEYDOWN) &&
        wparam == VK_F7 && !(lparam & (1LL << 30))) {
        cfg.showPerfOverlay = !cfg.showPerfOverlay;
        cfg.save();
        EdpeLog(cfg.showPerfOverlay ? L"EDPE: F7 pressed — Performance HUD enabled" : L"EDPE: F7 pressed — Performance HUD disabled");
        return true;
    }
    if ((message == WM_KEYUP || message == WM_SYSKEYUP) && wparam == VK_F7) return true;

    if (cfg.devMode) {
        // F8 debug views removed.

        if ((message == WM_KEYDOWN || message == WM_SYSKEYDOWN) &&
            wparam == VK_F9 && !(lparam & (1LL << 30))) {
            auto& recorder = edpe::JitterViewRecorder::instance();
            if (recorder.isSaving()) {
                EdpeLog(L"EDPE: jitter recorder is still flushing previous capture to disk");
            } else if (recorder.isIdle()) {
                EdpeLog(L"EDPE: F9 pressed - Jitter View recording started");
                recorder.startRecording();
            } else if (recorder.isRecording()) {
                EdpeLog(L"EDPE: F9 pressed - stopping Jitter View recording");
                recorder.stopRecording();
            }
            return true;
        }
        if ((message == WM_KEYUP || message == WM_SYSKEYUP) && wparam == VK_F9) return true;

    }
    if (menu_visible.load()) {
        if (message == WM_INPUT) return true;
        if (message == WM_SETCURSOR) {
            SetCursor(LoadCursor(nullptr, IDC_ARROW));
            return true;
        }
        if (message == WM_MOUSEACTIVATE) {
            return true;
        }
        if (message == WM_CHAR || message == WM_SYSCHAR ||
            message == WM_DEADCHAR || message == WM_SYSDEADCHAR) {
            return true;
        }
        if (isInputMessage(message)) {
            std::lock_guard lock(input_mutex);
            const InputMessage input{window, message, wparam, lparam};
            if (message == WM_MOUSEMOVE && !pending_input.empty() &&
                pending_input.back().message == WM_MOUSEMOVE) {
                pending_input.back() = input;
            } else {
                if (pending_input.size() == 256) pending_input.erase(pending_input.begin());
                pending_input.push_back(input);
            }
            return true;
        }
    }
    return false;
}

namespace {
LRESULT CALLBACK edpeWndProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    LRESULT fgResult = 0;
    if (edpe::FgRuntime::handleWindowMessage(window, message, wparam, lparam, &fgResult)) {
        return fgResult;
    }
    if (UiProcessInput(window, message, wparam, lparam)) {
        if (message == WM_SETCURSOR) return TRUE;
        if (message == WM_MOUSEACTIVATE) return MA_ACTIVATE;
        if (message == WM_INPUT) {
            return DefWindowProcW(window, message, wparam, lparam);
        }
        return 0;
    }
    return ui.original_wndproc ? CallWindowProcW(ui.original_wndproc, window, message, wparam, lparam)
                               : DefWindowProcW(window, message, wparam, lparam);
}

void ensureMotionPreviewShader();
void ensureDepthContrastShader();

void releaseBackbuffer() {
    if (ui.backbuffer_rtv) ui.backbuffer_rtv->Release();
    ui.backbuffer_rtv = nullptr;
}

void releaseDepthSnapshot() {
    if (ui.depth_samples) ui.depth_samples->Release();
    if (ui.depth_srv) ui.depth_srv->Release();
    if (ui.depth_copy) ui.depth_copy->Release();
    ui.depth_srv = nullptr;
    ui.depth_copy = nullptr;
    ui.depth_samples = nullptr;
    ui.depth_range_valid = false;
    ui.depth_center_valid = false;
    ui.depth_snapshot_index = -1;
    ui.depth_image_logged = false;
}

void releaseColorSnapshot() {
    if (ui.color_srv) ui.color_srv->Release();
    if (ui.color_copy) ui.color_copy->Release();
    ui.color_srv = nullptr;
    ui.color_copy = nullptr;
    ui.color_snapshot_index = -1;
    ui.color_image_logged = false;
}

void releaseEarlyColorSnapshot() {
    if (ui.early_color_srv) ui.early_color_srv->Release();
    ui.early_color_srv = nullptr;
}

void releaseHudSnapshot() {
    if (ui.hud_srv) { ui.hud_srv->Release(); ui.hud_srv = nullptr; }
    if (ui.hud_copy) { ui.hud_copy->Release(); ui.hud_copy = nullptr; }
    ui.hud_width = ui.hud_height = 0;
    ui.hud_image_logged = false;
}

void releaseMotionSnapshot() {
    if (ui.motion_srv) ui.motion_srv->Release();
    ui.motion_srv = nullptr;
}


void queueTextureCapture(ID3D11Texture2D* source, UiState::CaptureKind kind, int index = -1,
    const SYSTEMTIME* customTime = nullptr, const wchar_t* customName = nullptr) {
    if (!source || !ui.device || !ui.context) return;
    D3D11_TEXTURE2D_DESC desc{};
    source->GetDesc(&desc);
    if (!desc.Width || !desc.Height || desc.SampleDesc.Count != 1 ||
        static_cast<unsigned long long>(desc.Width) * desc.Height > 7680ull * 4320) {
        EdpeLog(L"EDPE: texture capture skipped (unsupported layout or dimensions)");
        return;
    }
    if (ui.pending_captures.size() >= 16) {
        EdpeLog(L"EDPE: texture capture skipped (too many pending captures)");
        return;
    }
    ID3D11Device* srcDevice = nullptr;
    source->GetDevice(&srcDevice);
    if (!srcDevice) srcDevice = ui.device;
    ID3D11DeviceContext* srcContext = nullptr;
    srcDevice->GetImmediateContext(&srcContext);
    D3D11_TEXTURE2D_DESC staging_desc = desc;
    staging_desc.Usage = D3D11_USAGE_STAGING;
    staging_desc.BindFlags = 0;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    staging_desc.MiscFlags = 0;
    staging_desc.MipLevels = 1;
    staging_desc.ArraySize = 1;
    ID3D11Texture2D* staging = nullptr;
    if (srcContext && SUCCEEDED(srcDevice->CreateTexture2D(&staging_desc, nullptr, &staging))) {
        srcContext->CopyResource(staging, source);
        SYSTEMTIME t{};
        if (customTime) {
            t = *customTime;
        } else {
            GetLocalTime(&t);
        }
        std::wstring cname = customName ? customName : L"";
        ui.pending_captures.push_back({staging, desc.Format, desc.Width, desc.Height, 0, kind, index, t, std::move(cname)});
        wchar_t msg[128];
        swprintf_s(msg, L"EDPE: queued %ls capture %ux%u format=%u",
            kind == UiState::CaptureKind::Depth ? L"depth" :
            kind == UiState::CaptureKind::Motion ? L"motion" :
            kind == UiState::CaptureKind::SceneColor ? L"scene color" :
            kind == UiState::CaptureKind::EarlyHdr ? L"early HDR" :
            kind == UiState::CaptureKind::Hud ? L"HUD mask" :
            kind == UiState::CaptureKind::ComparisonBefore ? L"comparison before" :
            kind == UiState::CaptureKind::ComparisonAfter ? L"comparison after" :
            kind == UiState::CaptureKind::Comparison ? L"comparison" :
            L"backbuffer",
            desc.Width, desc.Height, static_cast<unsigned>(desc.Format));
        EdpeLog(msg);
    } else {
        EdpeLog(L"EDPE: texture capture staging creation failed");
    }
    if (srcContext) srcContext->Release();
    if (srcDevice) srcDevice->Release();
}

ID3D11ShaderResourceView* cloneSrvToUiDevice(ID3D11ShaderResourceView* srv, ID3D11Texture2D** ioCopy = nullptr) {
    if (!srv || !ui.device || !ui.context) return srv;
    ID3D11Device* srvDevice = nullptr;
    srv->GetDevice(&srvDevice);
    if (srvDevice) srvDevice->Release();
    if (!srvDevice || srvDevice == ui.device) return srv;

    ID3D11DeviceContext* srvContext = nullptr;
    srvDevice->GetImmediateContext(&srvContext);
    if (!srvContext) return srv;

    ID3D11Resource* res = nullptr;
    srv->GetResource(&res);
    ID3D11Texture2D* srcTex = nullptr;
    if (res) {
        res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&srcTex));
        res->Release();
    }
    if (!srcTex) {
        srvContext->Release();
        return srv;
    }

    D3D11_TEXTURE2D_DESC desc{};
    srcTex->GetDesc(&desc);
    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srv->GetDesc(&srvDesc);

    ID3D11Texture2D* uiTex = nullptr;
    ID3D11ShaderResourceView* uiSrv = nullptr;

    D3D11_TEXTURE2D_DESC sharedDesc = desc;
    sharedDesc.Usage = D3D11_USAGE_DEFAULT;
    sharedDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    sharedDesc.CPUAccessFlags = 0;
    sharedDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    if (SUCCEEDED(ui.device->CreateTexture2D(&sharedDesc, nullptr, &uiTex)) && uiTex) {
        IDXGIResource* dxgiRes = nullptr;
        HANDLE sharedHandle = nullptr;
        if (SUCCEEDED(uiTex->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&dxgiRes))) && dxgiRes) {
            dxgiRes->GetSharedHandle(&sharedHandle);
            dxgiRes->Release();
        }
        ID3D11Texture2D* sharedOnSrc = nullptr;
        if (sharedHandle && SUCCEEDED(srvDevice->OpenSharedResource(sharedHandle,
                __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&sharedOnSrc))) && sharedOnSrc) {
            srvContext->CopyResource(sharedOnSrc, srcTex);
            srvContext->Flush();
            sharedOnSrc->Release();
            ui.device->CreateShaderResourceView(uiTex, &srvDesc, &uiSrv);
        }
        if (!uiSrv) {
            uiTex->Release();
            uiTex = nullptr;
        }
    }

    if (!uiSrv) {
        D3D11_TEXTURE2D_DESC stagDesc = desc;
        stagDesc.Usage = D3D11_USAGE_STAGING;
        stagDesc.BindFlags = 0;
        stagDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        stagDesc.MiscFlags = 0;
        ID3D11Texture2D* staging = nullptr;
        if (SUCCEEDED(srvDevice->CreateTexture2D(&stagDesc, nullptr, &staging)) && staging) {
            srvContext->CopyResource(staging, srcTex);
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(srvContext->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
                D3D11_TEXTURE2D_DESC dstDesc = desc;
                dstDesc.Usage = D3D11_USAGE_DEFAULT;
                dstDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                dstDesc.CPUAccessFlags = 0;
                dstDesc.MiscFlags = 0;
                D3D11_SUBRESOURCE_DATA initData{mapped.pData, mapped.RowPitch, 0};
                if (SUCCEEDED(ui.device->CreateTexture2D(&dstDesc, &initData, &uiTex)) && uiTex) {
                    ui.device->CreateShaderResourceView(uiTex, &srvDesc, &uiSrv);
                }
                srvContext->Unmap(staging, 0);
            }
            staging->Release();
        }
    }

    srcTex->Release();
    srvContext->Release();

    if (uiSrv) {
        srv->Release();
        if (ioCopy) {
            if (*ioCopy) (*ioCopy)->Release();
            *ioCopy = uiTex;
        } else if (uiTex) {
            uiTex->Release();
        }
        return uiSrv;
    }
    if (uiTex) uiTex->Release();
    srv->Release();
    return nullptr;
}

void queueTextureCaptureFromSrv(ID3D11ShaderResourceView* srv, UiState::CaptureKind kind, int index = -1) {
    if (!srv) return;
    ID3D11Resource* resource = nullptr;
    srv->GetResource(&resource);
    if (resource) {
        ID3D11Texture2D* tex = nullptr;
        if (SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex)))) {
            queueTextureCapture(tex, kind, index);
            tex->Release();
        }
        resource->Release();
    }
}

void queueComparisonItemInternal(ID3D11DeviceContext* context, const wchar_t* name, ID3D11Texture2D* texture, const SYSTEMTIME* customTime, int backendId = -1) {
    if (!texture || !context) return;
    if (!ui.device) {
        context->GetDevice(&ui.device);
    }
    if (!ui.context) {
        ui.context = context;
        ui.context->AddRef();
    }
    SYSTEMTIME now{};
    if (customTime) {
        now = *customTime;
    } else {
        GetLocalTime(&now);
    }
    if (edpe::Config::instance().captureOverlayInComparison && ui.overlay_items.size() < 8) {
        ID3D11Device* texDevice = nullptr;
        texture->GetDevice(&texDevice);
        const bool sameDevice = texDevice && texDevice == ui.device;
        if (texDevice) texDevice->Release();
        if (sameDevice) {
            D3D11_TEXTURE2D_DESC desc{};
            texture->GetDesc(&desc);
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_RENDER_TARGET;
            desc.CPUAccessFlags = 0;
            desc.MiscFlags = 0;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            ID3D11Texture2D* copy = nullptr;
            ID3D11RenderTargetView* rtv = nullptr;
            if (SUCCEEDED(ui.device->CreateTexture2D(&desc, nullptr, &copy)) && copy &&
                SUCCEEDED(ui.device->CreateRenderTargetView(copy, nullptr, &rtv)) && rtv) {
                context->CopyResource(copy, texture);
                float upscalerMs = 0.0f;
                if (backendId > 0) {
                    const auto backend = (backendId == 1) ? edpe::UpscalerBackend::NvidiaDlss :
                                         (backendId == 2) ? edpe::UpscalerBackend::AmdFsr :
                                         (backendId == 4) ? edpe::UpscalerBackend::BasicTaa : edpe::UpscalerBackend::Taa;
                    upscalerMs = edpe::UpscalerManager::instance().getBackendGpuTimeMs(backend);
                }
                ui.overlay_items.push_back({copy, rtv, name ? name : L"", now, backendId, upscalerMs});
                return;
            }
            if (rtv) rtv->Release();
            if (copy) copy->Release();
            EdpeLog(L"EDPE: comparison overlay target unavailable; capturing without HUD");
        } else {
            EdpeLog(L"EDPE: comparison frame on another device; capturing without HUD");
        }
    }
    queueTextureCapture(texture, UiState::CaptureKind::Comparison, -1, &now, name);
}

// Draws the current Dear ImGui frame (performance HUD) onto each pending comparison
// frame and queues it for BMP readback. With drawOverlay=false frames are queued as-is.
void flushOverlayCaptures(bool drawOverlay) {
    if (ui.overlay_items.empty()) return;
    auto& cfg = edpe::Config::instance();
    for (auto& item : ui.overlay_items) {
        if (drawOverlay && ui.context) {
            // One dedicated ImGui frame per image so each shows its own backend's information.
            edpe::PerfOverlayOverride ov{};
            ov.backendId = item.backendId > 0 ? item.backendId : 0;
            ov.upscalerMs = item.upscalerMs;
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();
            const float hudScale = std::clamp(cfg.perfOverlayScale, 0.5f, 2.5f);
            ImGui::GetStyle() = s_base_imgui_style;
            ImGui::GetStyle().ScaleAllSizes(hudScale);
            ImGui::GetStyle().FontScaleMain = hudScale;
            ImGui::GetIO().FontGlobalScale = 1.0f;
            edpe::PerfTracker::instance().renderOverlay(false, cfg.perfOverlayCorner, hudScale,
                item.backendId >= 0 ? &ov : nullptr);
            ImGui::Render();
            ui.context->OMSetRenderTargets(1, &item.rtv, nullptr);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        }
        queueTextureCapture(item.texture, UiState::CaptureKind::Comparison, -1, &item.time, item.name.c_str());
        item.rtv->Release();
        item.texture->Release();
    }
    ui.overlay_items.clear();
}

void queueComparisonCaptureInternal(ID3D11DeviceContext* context, ID3D11Texture2D* beforeTex, ID3D11Texture2D* afterTex) {
    if (!beforeTex || !afterTex || !context) return;
    SYSTEMTIME now{};
    GetLocalTime(&now);
    queueComparisonItemInternal(context, L"Before", beforeTex, &now, 0);
    queueComparisonItemInternal(context, L"After", afterTex, &now);
}

void pollFrameCapture() {
    if (ui.pending_captures.empty()) return;

    wchar_t executable[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, executable, MAX_PATH);
    std::filesystem::path baseDir;
    if (length && length < MAX_PATH) {
        baseDir = std::filesystem::path(executable).parent_path();
    } else {
        baseDir = std::filesystem::current_path();
    }

    for (auto it = ui.pending_captures.begin(); it != ui.pending_captures.end();) {
        auto& req = *it;
        const bool isComparison = (req.kind == UiState::CaptureKind::Comparison);
        std::filesystem::path folder = isComparison ? (baseDir / L"comparison") : (baseDir / L"edpe-captures");
        std::error_code dirErr;
        std::filesystem::create_directories(folder, dirErr);
        if (dirErr) {
            EdpeLog(L"EDPE: capture directory unavailable");
            folder.clear();
        }
        ID3D11Device* stagDevice = nullptr;
        ID3D11DeviceContext* stagContext = nullptr;
        if (req.staging) req.staging->GetDevice(&stagDevice);
        if (stagDevice) stagDevice->GetImmediateContext(&stagContext);
        if (!stagContext) stagContext = ui.context;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT result = stagContext->Map(req.staging, 0, D3D11_MAP_READ,
            D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);

        if (result == DXGI_ERROR_WAS_STILL_DRAWING && ++req.attempts < 120) {
            if (stagContext && stagContext != ui.context) stagContext->Release();
            if (stagDevice) stagDevice->Release();
            ++it;
            continue;
        }

        if (SUCCEEDED(result)) {
            // Populate preview textures on Present Device for Dear ImGui from CPU staging readback data
            if (ui.device) {
                if (req.kind == UiState::CaptureKind::Depth) {
                    std::vector<float> depthBuffer(static_cast<size_t>(req.width) * req.height);
                    for (UINT y = 0; y < req.height; ++y) {
                        const auto* source = static_cast<const unsigned char*>(mapped.pData) +
                            static_cast<size_t>(y) * mapped.RowPitch;
                        for (UINT x = 0; x < req.width; ++x) {
                            float depth = 0.0f;
                            if (req.format == DXGI_FORMAT_R32G8X24_TYPELESS ||
                                req.format == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS) {
                                std::memcpy(&depth, source + 8 * x, sizeof(depth));
                            } else if (req.format == DXGI_FORMAT_R24G8_TYPELESS ||
                                       req.format == DXGI_FORMAT_R24_UNORM_X8_TYPELESS ||
                                       req.format == DXGI_FORMAT_D24_UNORM_S8_UINT) {
                                uint32_t packed = 0;
                                std::memcpy(&packed, source + 4 * x, sizeof(packed));
                                depth = static_cast<float>(packed & 0x00FFFFFFu) / 16777215.0f;
                            } else if (req.format == DXGI_FORMAT_R32_TYPELESS ||
                                       req.format == DXGI_FORMAT_R32_FLOAT ||
                                       req.format == DXGI_FORMAT_D32_FLOAT) {
                                std::memcpy(&depth, source + 4 * x, sizeof(depth));
                            } else if (req.format == DXGI_FORMAT_R16_TYPELESS ||
                                       req.format == DXGI_FORMAT_R16_UNORM ||
                                       req.format == DXGI_FORMAT_D16_UNORM) {
                                uint16_t packed = 0;
                                std::memcpy(&packed, source + 2 * x, sizeof(packed));
                                depth = static_cast<float>(packed) / 65535.0f;
                            }
                            depthBuffer[static_cast<size_t>(y) * req.width + x] = depth;
                        }
                    }
                    D3D11_TEXTURE2D_DESC texDesc{};
                    texDesc.Width = req.width;
                    texDesc.Height = req.height;
                    texDesc.MipLevels = 1;
                    texDesc.ArraySize = 1;
                    texDesc.Format = DXGI_FORMAT_R32_FLOAT;
                    texDesc.SampleDesc.Count = 1;
                    texDesc.Usage = D3D11_USAGE_DEFAULT;
                    texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    D3D11_SUBRESOURCE_DATA subData{};
                    subData.pSysMem = depthBuffer.data();
                    subData.SysMemPitch = req.width * sizeof(float);
                    ID3D11Texture2D* previewTex = nullptr;
                    if (SUCCEEDED(ui.device->CreateTexture2D(&texDesc, &subData, &previewTex)) && previewTex) {
                        ID3D11ShaderResourceView* previewSrv = nullptr;
                        if (SUCCEEDED(ui.device->CreateShaderResourceView(previewTex, nullptr, &previewSrv)) && previewSrv) {
                            if (ui.depth_srv) ui.depth_srv->Release();
                            ui.depth_srv = previewSrv;
                            if (ui.depth_copy) ui.depth_copy->Release();
                            ui.depth_copy = previewTex;
                            previewTex->AddRef();
                            ui.depth_width = req.width;
                            ui.depth_height = req.height;
                            if (req.index >= 0) ui.depth_snapshot_index = req.index;
                            ui.depth_window_open = true;
                            ui.snapshot_ready = true;
                            ensureDepthContrastShader();
                        }
                        previewTex->Release();
                    }
                } else if (req.kind == UiState::CaptureKind::Motion) {
                    const size_t bytesPerPixel = (req.format == DXGI_FORMAT_R32G32_FLOAT) ? 8 : 4;
                    std::vector<unsigned char> motionBuffer(static_cast<size_t>(req.width) * req.height * bytesPerPixel);
                    for (UINT y = 0; y < req.height; ++y) {
                        const auto* source = static_cast<const unsigned char*>(mapped.pData) +
                            static_cast<size_t>(y) * mapped.RowPitch;
                        std::memcpy(&motionBuffer[static_cast<size_t>(y) * req.width * bytesPerPixel], source, static_cast<size_t>(req.width) * bytesPerPixel);
                    }
                    D3D11_TEXTURE2D_DESC texDesc{};
                    texDesc.Width = req.width;
                    texDesc.Height = req.height;
                    texDesc.MipLevels = 1;
                    texDesc.ArraySize = 1;
                    texDesc.Format = (req.format == DXGI_FORMAT_R32G32_FLOAT) ? DXGI_FORMAT_R32G32_FLOAT : DXGI_FORMAT_R16G16_FLOAT;
                    texDesc.SampleDesc.Count = 1;
                    texDesc.Usage = D3D11_USAGE_DEFAULT;
                    texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    D3D11_SUBRESOURCE_DATA subData{};
                    subData.pSysMem = motionBuffer.data();
                    subData.SysMemPitch = static_cast<UINT>(req.width * bytesPerPixel);
                    ID3D11Texture2D* previewTex = nullptr;
                    if (SUCCEEDED(ui.device->CreateTexture2D(&texDesc, &subData, &previewTex)) && previewTex) {
                        ID3D11ShaderResourceView* previewSrv = nullptr;
                        if (SUCCEEDED(ui.device->CreateShaderResourceView(previewTex, nullptr, &previewSrv)) && previewSrv) {
                            if (ui.motion_srv) ui.motion_srv->Release();
                            ui.motion_srv = previewSrv;
                            ui.motion_width = req.width;
                            ui.motion_height = req.height;
                            ui.motion_window_open = true;
                            ui.snapshot_ready = true;
                            ensureMotionPreviewShader();
                        }
                        previewTex->Release();
                    }
                } else if (req.kind == UiState::CaptureKind::SceneColor || req.kind == UiState::CaptureKind::EarlyHdr) {
                    std::vector<unsigned char> colorBuffer(static_cast<size_t>(req.width) * req.height * 4);
                    for (UINT y = 0; y < req.height; ++y) {
                        const auto* source = static_cast<const unsigned char*>(mapped.pData) +
                            static_cast<size_t>(y) * mapped.RowPitch;
                        for (UINT x = 0; x < req.width; ++x) {
                            unsigned char r = 0, g = 0, b = 0, a = 255;
                            if (req.format == DXGI_FORMAT_R11G11B10_FLOAT) {
                                uint32_t val = 0;
                                std::memcpy(&val, source + 4 * x, sizeof(val));
                                const float cr = edpe::decodeFloat11(val & 0x7FF);
                                const float cg = edpe::decodeFloat11((val >> 11) & 0x7FF);
                                const float cb = edpe::decodeFloat10((val >> 22) & 0x3FF);
                                r = edpe::toneMapSrgb(cr);
                                g = edpe::toneMapSrgb(cg);
                                b = edpe::toneMapSrgb(cb);
                            } else if (req.format == DXGI_FORMAT_R10G10B10A2_UNORM) {
                                uint32_t val = 0;
                                std::memcpy(&val, source + 4 * x, sizeof(val));
                                r = static_cast<unsigned char>((val & 0x3FF) >> 2);
                                g = static_cast<unsigned char>(((val >> 10) & 0x3FF) >> 2);
                                b = static_cast<unsigned char>(((val >> 20) & 0x3FF) >> 2);
                            } else if (req.format == DXGI_FORMAT_B8G8R8A8_UNORM || req.format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
                                const auto* px = source + 4 * x;
                                b = px[0];
                                g = px[1];
                                r = px[2];
                                a = px[3];
                            } else if (req.format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                                const auto* px = reinterpret_cast<const uint16_t*>(source + 8 * x);
                                r = edpe::toneMapSrgb(edpe::halfToFloat(px[0]));
                                g = edpe::toneMapSrgb(edpe::halfToFloat(px[1]));
                                b = edpe::toneMapSrgb(edpe::halfToFloat(px[2]));
                            } else {
                                const auto* px = source + 4 * x;
                                r = px[0];
                                g = px[1];
                                b = px[2];
                                a = px[3];
                            }
                            const size_t idx = (static_cast<size_t>(y) * req.width + x) * 4;
                            colorBuffer[idx + 0] = r;
                            colorBuffer[idx + 1] = g;
                            colorBuffer[idx + 2] = b;
                            colorBuffer[idx + 3] = a;
                        }
                    }
                    D3D11_TEXTURE2D_DESC desc{};
                    desc.Width = req.width;
                    desc.Height = req.height;
                    desc.MipLevels = 1;
                    desc.ArraySize = 1;
                    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    desc.SampleDesc.Count = 1;
                    desc.Usage = D3D11_USAGE_DEFAULT;
                    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    D3D11_SUBRESOURCE_DATA subData{};
                    subData.pSysMem = colorBuffer.data();
                    subData.SysMemPitch = req.width * 4;
                    ID3D11Texture2D* previewTex = nullptr;
                    if (SUCCEEDED(ui.device->CreateTexture2D(&desc, &subData, &previewTex)) && previewTex) {
                        ID3D11ShaderResourceView* previewSrv = nullptr;
                        if (SUCCEEDED(ui.device->CreateShaderResourceView(previewTex, nullptr, &previewSrv)) && previewSrv) {
                            if (req.kind == UiState::CaptureKind::SceneColor) {
                                if (ui.color_srv) ui.color_srv->Release();
                                ui.color_srv = previewSrv;
                                if (ui.color_copy) ui.color_copy->Release();
                                ui.color_copy = previewTex;
                                previewTex->AddRef();
                                ui.color_width = req.width;
                                ui.color_height = req.height;
                                if (req.index >= 0) ui.color_snapshot_index = req.index;
                                ui.color_window_open = true;
                                ui.snapshot_ready = true;
                            } else {
                                if (ui.early_color_srv) ui.early_color_srv->Release();
                                ui.early_color_srv = previewSrv;
                                ui.early_color_width = req.width;
                                ui.early_color_height = req.height;
                                ui.early_color_window_open = true;
                                ui.snapshot_ready = true;
                            }
                        }
                        previewTex->Release();
                    }
                }
            }

            if (!folder.empty()) {
                wchar_t name[128];
                switch (req.kind) {
                case UiState::CaptureKind::Depth:
                    if (req.index >= 0)
                        swprintf_s(name, L"depth-dsv%d-%04u%02u%02u-%02u%02u%02u-%03u-%u.bmp",
                            req.index, req.timestamp.wYear, req.timestamp.wMonth, req.timestamp.wDay, req.timestamp.wHour, req.timestamp.wMinute,
                            req.timestamp.wSecond, req.timestamp.wMilliseconds, ++ui.capture_serial);
                    else
                        swprintf_s(name, L"depth-%04u%02u%02u-%02u%02u%02u-%03u-%u.bmp",
                            req.timestamp.wYear, req.timestamp.wMonth, req.timestamp.wDay, req.timestamp.wHour, req.timestamp.wMinute,
                            req.timestamp.wSecond, req.timestamp.wMilliseconds, ++ui.capture_serial);
                    break;
                case UiState::CaptureKind::Motion:
                    swprintf_s(name, L"motion-%04u%02u%02u-%02u%02u%02u-%03u-%u.bmp",
                        req.timestamp.wYear, req.timestamp.wMonth, req.timestamp.wDay, req.timestamp.wHour, req.timestamp.wMinute,
                        req.timestamp.wSecond, req.timestamp.wMilliseconds, ++ui.capture_serial);
                    break;
                case UiState::CaptureKind::SceneColor:
                    if (req.index >= 0)
                        swprintf_s(name, L"color-dsv%d-%04u%02u%02u-%02u%02u%02u-%03u-%u.bmp",
                            req.index, req.timestamp.wYear, req.timestamp.wMonth, req.timestamp.wDay, req.timestamp.wHour, req.timestamp.wMinute,
                            req.timestamp.wSecond, req.timestamp.wMilliseconds, ++ui.capture_serial);
                    else
                        swprintf_s(name, L"color-%04u%02u%02u-%02u%02u%02u-%03u-%u.bmp",
                            req.timestamp.wYear, req.timestamp.wMonth, req.timestamp.wDay, req.timestamp.wHour, req.timestamp.wMinute,
                            req.timestamp.wSecond, req.timestamp.wMilliseconds, ++ui.capture_serial);
                    break;
                case UiState::CaptureKind::EarlyHdr:
                    swprintf_s(name, L"early-color-%04u%02u%02u-%02u%02u%02u-%03u-%u.bmp",
                        req.timestamp.wYear, req.timestamp.wMonth, req.timestamp.wDay, req.timestamp.wHour, req.timestamp.wMinute,
                        req.timestamp.wSecond, req.timestamp.wMilliseconds, ++ui.capture_serial);
                    break;
                case UiState::CaptureKind::Comparison:
                    swprintf_s(name, L"%02u-%02u-%02u-%ls.bmp",
                        req.timestamp.wDay, req.timestamp.wMonth, req.timestamp.wYear % 100,
                        req.custom_name.c_str());
                    break;
                case UiState::CaptureKind::ComparisonBefore:
                    swprintf_s(name, L"capture-%04u%02u%02u-%02u%02u%02u-before.bmp",
                        req.timestamp.wYear, req.timestamp.wMonth, req.timestamp.wDay,
                        req.timestamp.wHour, req.timestamp.wMinute, req.timestamp.wSecond);
                    break;
                case UiState::CaptureKind::ComparisonAfter:
                    swprintf_s(name, L"capture-%04u%02u%02u-%02u%02u%02u-after.bmp",
                        req.timestamp.wYear, req.timestamp.wMonth, req.timestamp.wDay,
                        req.timestamp.wHour, req.timestamp.wMinute, req.timestamp.wSecond);
                    break;
                case UiState::CaptureKind::Backbuffer:
                default:
                    swprintf_s(name, L"frame-%04u%02u%02u-%02u%02u%02u-%03u-%u.bmp",
                        req.timestamp.wYear, req.timestamp.wMonth, req.timestamp.wDay, req.timestamp.wHour, req.timestamp.wMinute,
                        req.timestamp.wSecond, req.timestamp.wMilliseconds, ++ui.capture_serial);
                    break;
                }

                const auto path = folder / name;
                std::ofstream file(path, std::ios::binary);
                const DWORD image_bytes = req.width * req.height * 4;
                BITMAPFILEHEADER header{};
                header.bfType = 0x4D42;
                header.bfOffBits = sizeof(header) + sizeof(BITMAPINFOHEADER);
                header.bfSize = header.bfOffBits + image_bytes;
                BITMAPINFOHEADER info{};
                info.biSize = sizeof(info);
                info.biWidth = static_cast<LONG>(req.width);
                info.biHeight = -static_cast<LONG>(req.height); // Top-down
                info.biPlanes = 1;
                info.biBitCount = 32;
                info.biCompression = BI_RGB;
                info.biSizeImage = image_bytes;
                file.write(reinterpret_cast<const char*>(&header), sizeof(header));
                file.write(reinterpret_cast<const char*>(&info), sizeof(info));

                std::vector<unsigned char> row(req.width * 4);
                for (UINT y = 0; y < req.height && file; ++y) {
                    const auto* source = static_cast<const unsigned char*>(mapped.pData) +
                        static_cast<size_t>(y) * mapped.RowPitch;

                    if (req.kind == UiState::CaptureKind::Depth) {
                        for (UINT x = 0; x < req.width; ++x) {
                            float depth = 0.0f;
                            if (req.format == DXGI_FORMAT_R32G8X24_TYPELESS ||
                                req.format == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS) {
                                std::memcpy(&depth, source + 8 * x, sizeof(depth));
                            } else if (req.format == DXGI_FORMAT_R24G8_TYPELESS ||
                                       req.format == DXGI_FORMAT_R24_UNORM_X8_TYPELESS ||
                                       req.format == DXGI_FORMAT_D24_UNORM_S8_UINT) {
                                uint32_t packed = 0;
                                std::memcpy(&packed, source + 4 * x, sizeof(packed));
                                depth = static_cast<float>(packed & 0x00FFFFFFu) / 16777215.0f;
                            } else if (req.format == DXGI_FORMAT_R32_TYPELESS ||
                                       req.format == DXGI_FORMAT_R32_FLOAT ||
                                       req.format == DXGI_FORMAT_D32_FLOAT) {
                                std::memcpy(&depth, source + 4 * x, sizeof(depth));
                            } else if (req.format == DXGI_FORMAT_R16_TYPELESS ||
                                       req.format == DXGI_FORMAT_R16_UNORM ||
                                       req.format == DXGI_FORMAT_D16_UNORM) {
                                uint16_t packed = 0;
                                std::memcpy(&packed, source + 2 * x, sizeof(packed));
                                depth = static_cast<float>(packed) / 65535.0f;
                            }
                            const float contrast = edpe::depthContrast(depth);
                            const auto gray = static_cast<unsigned char>(contrast * 255.0f + 0.5f);
                            row[4 * x + 0] = gray;
                            row[4 * x + 1] = gray;
                            row[4 * x + 2] = gray;
                            row[4 * x + 3] = 255;
                        }
                    } else if (req.kind == UiState::CaptureKind::Motion) {
                        for (UINT x = 0; x < req.width; ++x) {
                            float mx = 0.0f, my = 0.0f;
                            if (req.format == DXGI_FORMAT_R16G16_FLOAT) {
                                const auto* px = reinterpret_cast<const uint16_t*>(source + 4 * x);
                                mx = edpe::halfToFloat(px[0]);
                                my = edpe::halfToFloat(px[1]);
                            } else if (req.format == DXGI_FORMAT_R32G32_FLOAT) {
                                const auto* px = reinterpret_cast<const float*>(source + 8 * x);
                                mx = px[0];
                                my = px[1];
                            }
                            uint8_t mb = 128, mg = 128, mr = 128;
                            edpe::motionToBgr(mx, my, mb, mg, mr);
                            row[4 * x + 0] = mb;
                            row[4 * x + 1] = mg;
                            row[4 * x + 2] = mr;
                            row[4 * x + 3] = 255;
                        }
                    } else if (req.kind == UiState::CaptureKind::SceneColor ||
                               req.kind == UiState::CaptureKind::EarlyHdr) {
                        for (UINT x = 0; x < req.width; ++x) {
                            if (req.format == DXGI_FORMAT_R11G11B10_FLOAT) {
                                uint32_t val = 0;
                                std::memcpy(&val, source + 4 * x, sizeof(val));
                                const float cr = edpe::decodeFloat11(val & 0x7FF);
                                const float cg = edpe::decodeFloat11((val >> 11) & 0x7FF);
                                const float cb = edpe::decodeFloat10((val >> 22) & 0x3FF);
                                row[4 * x + 0] = edpe::toneMapSrgb(cb);
                                row[4 * x + 1] = edpe::toneMapSrgb(cg);
                                row[4 * x + 2] = edpe::toneMapSrgb(cr);
                                row[4 * x + 3] = 255;
                            } else if (req.format == DXGI_FORMAT_R10G10B10A2_UNORM) {
                                uint32_t val = 0;
                                std::memcpy(&val, source + 4 * x, sizeof(val));
                                row[4 * x + 0] = static_cast<unsigned char>(((val >> 20) & 0x3FF) >> 2);
                                row[4 * x + 1] = static_cast<unsigned char>(((val >> 10) & 0x3FF) >> 2);
                                row[4 * x + 2] = static_cast<unsigned char>((val & 0x3FF) >> 2);
                                row[4 * x + 3] = 255;
                            } else if (req.format == DXGI_FORMAT_B8G8R8A8_UNORM) {
                                const auto* px = source + 4 * x;
                                row[4 * x + 0] = px[0];
                                row[4 * x + 1] = px[1];
                                row[4 * x + 2] = px[2];
                                row[4 * x + 3] = 255;
                            } else {
                                const auto* px = source + 4 * x;
                                row[4 * x + 0] = px[2];
                                row[4 * x + 1] = px[1];
                                row[4 * x + 2] = px[0];
                                row[4 * x + 3] = 255;
                            }
                        }            } else { // Backbuffer, ComparisonBefore, ComparisonAfter, Comparison
                        for (UINT x = 0; x < req.width; ++x) {
                            if (req.format == DXGI_FORMAT_R10G10B10A2_UNORM) {
                                uint32_t val = 0;
                                std::memcpy(&val, source + 4 * x, sizeof(val));
                                row[4 * x + 0] = static_cast<unsigned char>(((val >> 20) & 0x3FF) >> 2);
                                row[4 * x + 1] = static_cast<unsigned char>(((val >> 10) & 0x3FF) >> 2);
                                row[4 * x + 2] = static_cast<unsigned char>((val & 0x3FF) >> 2);
                                row[4 * x + 3] = 255;
                            } else {
                                const auto* pixel = source + 4 * x;
                                const bool isRgba = (req.format == DXGI_FORMAT_R8G8B8A8_UNORM || req.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || req.format == DXGI_FORMAT_R8G8B8A8_TYPELESS);
                                row[4 * x + 0] = isRgba ? pixel[2] : pixel[0];
                                row[4 * x + 1] = pixel[1];
                                row[4 * x + 2] = isRgba ? pixel[0] : pixel[2];
                                row[4 * x + 3] = 255;
                            }
                        }
                    }
                    file.write(reinterpret_cast<const char*>(row.data()), row.size());
                }
                file.flush();
                if (file) {
                    wchar_t log_msg[256];
                    swprintf_s(log_msg, L"EDPE: %ls capture saved %ls",
                        req.kind == UiState::CaptureKind::Depth ? L"depth" :
                        req.kind == UiState::CaptureKind::Motion ? L"motion" :
                        req.kind == UiState::CaptureKind::SceneColor ? L"scene color" :
                        req.kind == UiState::CaptureKind::EarlyHdr ? L"early HDR" :
                        req.kind == UiState::CaptureKind::ComparisonBefore ? L"comparison before" :
                        req.kind == UiState::CaptureKind::ComparisonAfter ? L"comparison after" :
                        req.kind == UiState::CaptureKind::Comparison ? L"comparison" :
                        L"frame",
                        path.wstring().c_str());
                    EdpeLog(log_msg);
                    if (req.kind == UiState::CaptureKind::ComparisonAfter) {
                        swprintf_s(ui.last_comparison_saved, L"Saved %ls", name);
                    } else if (req.kind == UiState::CaptureKind::Comparison) {
                        swprintf_s(ui.last_comparison_saved, L"Saved %ls to comparison\\", name);
                    }
                } else {
                    EdpeLog(L"EDPE: capture file write failed");
                }
            }
            stagContext->Unmap(req.staging, 0);
        } else {
            EdpeLog(L"EDPE: capture readback failed or timed out");
        }
        if (stagContext && stagContext != ui.context) stagContext->Release();
        if (stagDevice) stagDevice->Release();
        req.staging->Release();
        it = ui.pending_captures.erase(it);
    }
}

void placeSnapshotWindow(int column, int row = 0) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float pad = 10.0f;
    const float width = std::clamp((display.x - 4.0f * pad) / 3.0f, 240.0f, 390.0f);
    const float height = std::clamp((display.y - 3.0f * pad) / 2.5f, 180.0f, 260.0f);
    const float left = pad + column * (width + pad);
    const float top = pad + row * (height + pad);
    const ImGuiCond condition = ui.snapshot_ready ? ImGuiCond_Always : ImGuiCond_Appearing;
    ImGui::SetNextWindowPos(ImVec2(left, top), condition);
    ImGui::SetNextWindowSize(ImVec2(width, height), condition);
}

void bindMotionPreviewShader(const ImDrawList*, const ImDrawCmd*) {
    auto* state = static_cast<ImGui_ImplDX11_RenderState*>(
        ImGui::GetPlatformIO().Renderer_RenderState);
    if (state && ui.motion_preview_shader)
        state->DeviceContext->PSSetShader(ui.motion_preview_shader, nullptr, 0);
}

void ensureMotionPreviewShader() {
    if (ui.motion_preview_shader || ui.motion_shader_failed) return;
    static constexpr char source[] = R"(
        struct PS_INPUT { float4 pos : SV_POSITION; float4 col : COLOR0; float2 uv : TEXCOORD0; };
        Texture2D<float2> texture0 : register(t0);
        SamplerState sampler0 : register(s0);
        float4 main(PS_INPUT input) : SV_Target {
            float2 motion = texture0.Sample(sampler0, input.uv);
            float2 color = 0.5 + 0.5 * motion / (abs(motion) + 10.0);
            return float4(color, 0.5, 1.0) * input.col;
        }
    )";
    ID3DBlob* bytecode = nullptr;
    HRESULT result = D3DCompile(source, sizeof(source) - 1, nullptr, nullptr, nullptr,
        "main", "ps_4_0", edpe::d3dCompileOptFlags(), 0, &bytecode, nullptr);
    if (SUCCEEDED(result)) result = ui.device->CreatePixelShader(bytecode->GetBufferPointer(),
        bytecode->GetBufferSize(), nullptr, &ui.motion_preview_shader);
    if (bytecode) bytecode->Release();
    if (FAILED(result)) {
        ui.motion_shader_failed = true;
        EdpeLog(L"EDPE: motion preview shader unavailable");
    } else {
        EdpeLog(L"EDPE: motion preview shader ready");
    }
}

void bindDepthContrastShader(const ImDrawList*, const ImDrawCmd*) {
    auto* state = static_cast<ImGui_ImplDX11_RenderState*>(
        ImGui::GetPlatformIO().Renderer_RenderState);
    if (!state || !ui.depth_contrast_shader) return;
    state->DeviceContext->PSSetShader(ui.depth_contrast_shader, nullptr, 0);
    if (!ui.depth_shader_logged) {
        EdpeLog(L"EDPE: depth contrast shader active in ImGui");
        ui.depth_shader_logged = true;
    }
}

void ensureDepthContrastShader() {
    if (ui.depth_contrast_shader || ui.depth_shader_failed) return;
    static constexpr char source[] = R"(
        struct PS_INPUT { float4 pos : SV_POSITION; float4 col : COLOR0; float2 uv : TEXCOORD0; };
        Texture2D<float> texture0 : register(t0);
        SamplerState sampler0 : register(s0);
        float4 main(PS_INPUT input) : SV_Target {
            float depth = texture0.Sample(sampler0, input.uv);
            float value = saturate(depth / (depth + 0.001));
            return float4(value, value, value, 1.0) * input.col;
        }
    )";
    ID3DBlob* bytecode = nullptr;
    HRESULT result = D3DCompile(source, sizeof(source) - 1, nullptr, nullptr, nullptr,
        "main", "ps_4_0", edpe::d3dCompileOptFlags(), 0, &bytecode, nullptr);
    if (SUCCEEDED(result)) {
        result = ui.device->CreatePixelShader(bytecode->GetBufferPointer(),
            bytecode->GetBufferSize(), nullptr, &ui.depth_contrast_shader);
    }
    if (bytecode) bytecode->Release();
    if (FAILED(result)) {
        ui.depth_shader_failed = true;
        wchar_t message[128];
        swprintf_s(message, L"EDPE: depth contrast unavailable HRESULT=0x%08X",
            static_cast<unsigned>(result));
        EdpeLog(message);
    }
}

void queueDepthSamples(const D3D11_TEXTURE2D_DESC& source_desc) {
    if (!ui.depth_copy) return;
    ID3D11Device* srcDevice = nullptr;
    ui.depth_copy->GetDevice(&srcDevice);
    if (!srcDevice) srcDevice = ui.device;
    ID3D11DeviceContext* srcContext = nullptr;
    srcDevice->GetImmediateContext(&srcContext);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = 8;
    desc.MipLevels = desc.ArraySize = 1;
    desc.Format = source_desc.Format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (!srcContext || FAILED(srcDevice->CreateTexture2D(&desc, nullptr, &ui.depth_samples))) {
        if (srcContext) srcContext->Release();
        if (srcDevice && srcDevice != ui.device) srcDevice->Release();
        else if (srcDevice == ui.device) srcDevice->Release();
        EdpeLog(L"EDPE: depth sample grid unavailable (staging creation failed)");
        return;
    }
    ui.depth_sample_format = desc.Format;
    ui.depth_sample_attempts = 0;
    for (UINT y = 0; y < 8; ++y) {
        for (UINT x = 0; x < 8; ++x) {
            const UINT sx = x == 4 && y == 4 ? source_desc.Width / 2
                : (2 * x + 1) * source_desc.Width / 16;
            const UINT sy = x == 4 && y == 4 ? source_desc.Height / 2
                : (2 * y + 1) * source_desc.Height / 16;
            const D3D11_BOX box{sx, sy, 0, sx + 1, sy + 1, 1};
            srcContext->CopySubresourceRegion(ui.depth_samples, 0, x, y, 0,
                ui.depth_copy, 0, &box);
        }
    }
    srcContext->Release();
    srcDevice->Release();
}

void pollDepthSamples() {
    if (!ui.depth_samples) return;
    ID3D11Device* stagDevice = nullptr;
    ID3D11DeviceContext* stagContext = nullptr;
    ui.depth_samples->GetDevice(&stagDevice);
    if (stagDevice) stagDevice->GetImmediateContext(&stagContext);
    if (!stagContext) stagContext = ui.context;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT result = stagContext->Map(ui.depth_samples, 0, D3D11_MAP_READ,
        D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
    if (result == DXGI_ERROR_WAS_STILL_DRAWING && ++ui.depth_sample_attempts < 120) {
        if (stagContext && stagContext != ui.context) stagContext->Release();
        if (stagDevice) stagDevice->Release();
        return;
    }
    if (FAILED(result)) {
        EdpeLog(L"EDPE: depth sample grid unavailable (nonblocking map failed or timed out)");
    } else {
        float minimum = 1.0f;
        float maximum = 0.0f;
        unsigned valid = 0;
        unsigned nonzero = 0;
        for (UINT y = 0; y < 8; ++y) {
            const auto* row = static_cast<const unsigned char*>(mapped.pData) + y * mapped.RowPitch;
            for (UINT x = 0; x < 8; ++x) {
                float depth = 0;
                if (ui.depth_sample_format == DXGI_FORMAT_R32G8X24_TYPELESS) {
                    std::memcpy(&depth, row + 8 * x, sizeof(depth));
                } else {
                    uint32_t packed = 0;
                    std::memcpy(&packed, row + 4 * x, sizeof(packed));
                    depth = static_cast<float>(packed & 0x00FFFFFFu) / 16777215.0f;
                }
                if (!std::isfinite(depth)) continue;
                if (x == 4 && y == 4) {
                    ui.depth_center = depth;
                    ui.depth_center_valid = true;
                }
                if (depth < minimum) minimum = depth;
                if (depth > maximum) maximum = depth;
                if (depth > 0.0f) ++nonzero;
                ++valid;
            }
        }
        stagContext->Unmap(ui.depth_samples, 0);
        ui.depth_range_valid = valid != 0;
        ui.depth_min = minimum;
        ui.depth_max = maximum;
        wchar_t message[220];
        swprintf_s(message, L"EDPE: depth sample grid valid=%u nonzero=%u min=%.9g max=%.9g centerValid=%u center=%.9g",
            valid, nonzero, minimum, maximum,
            static_cast<unsigned>(ui.depth_center_valid), ui.depth_center);
        EdpeLog(message);
    }
    if (stagContext && stagContext != ui.context) stagContext->Release();
    if (stagDevice) stagDevice->Release();
    ui.depth_samples->Release();
    ui.depth_samples = nullptr;
}

void captureDepthSnapshot(ID3D11DepthStencilView* view, unsigned index) {
    ID3D11Device* srcDevice = nullptr;
    view->GetDevice(&srcDevice);
    if (!srcDevice) srcDevice = ui.device;
    ID3D11DeviceContext* srcContext = nullptr;
    srcDevice->GetImmediateContext(&srcContext);
    if (!srcContext) {
        if (srcDevice) srcDevice->Release();
        return;
    }
    ID3D11DepthStencilView* bound = nullptr;
    srcContext->OMGetRenderTargets(0, nullptr, &bound);
    if (bound) {
        bound->Release();
        srcContext->Release();
        srcDevice->Release();
        EdpeLog(L"EDPE: depth snapshot skipped (depth still bound at Present)");
        return;
    }
    ID3D11Resource* resource = nullptr;
    view->GetResource(&resource);
    ID3D11Texture2D* source = nullptr;
    if (resource) {
        resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&source));
        resource->Release();
    }
    if (!source) {
        srcContext->Release();
        srcDevice->Release();
        EdpeLog(L"EDPE: depth snapshot skipped (not a Texture2D)");
        return;
    }
    D3D11_TEXTURE2D_DESC desc{};
    source->GetDesc(&desc);
    DXGI_FORMAT read_format = DXGI_FORMAT_UNKNOWN;
    if (desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS) read_format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    if (desc.Format == DXGI_FORMAT_R24G8_TYPELESS) read_format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    if (!desc.Width || !desc.Height || desc.MipLevels != 1 || desc.ArraySize != 1 ||
        desc.SampleDesc.Count != 1 || read_format == DXGI_FORMAT_UNKNOWN) {
        source->Release();
        srcContext->Release();
        srcDevice->Release();
        EdpeLog(L"EDPE: depth snapshot skipped (unsupported texture layout or format)");
        return;
    }
    D3D11_TEXTURE2D_DESC copy_desc = desc;
    copy_desc.Usage = D3D11_USAGE_DEFAULT;
    copy_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    copy_desc.CPUAccessFlags = 0;
    copy_desc.MiscFlags = 0;
    ID3D11Texture2D* copy = nullptr;
    HRESULT result = srcDevice->CreateTexture2D(&copy_desc, nullptr, &copy);
    ID3D11ShaderResourceView* srv = nullptr;
    if (SUCCEEDED(result)) {
        D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
        srv_desc.Format = read_format;
        srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srv_desc.Texture2D.MipLevels = 1;
        result = srcDevice->CreateShaderResourceView(copy, &srv_desc, &srv);
    }
    if (SUCCEEDED(result)) {
        srcContext->CopyResource(copy, source);
        releaseDepthSnapshot();
        ui.depth_copy = copy;
        ui.depth_srv = srv;
        ui.depth_width = desc.Width;
        ui.depth_height = desc.Height;
        ui.depth_snapshot_index = static_cast<int>(index);
        ui.depth_window_open = true;
        ui.snapshot_ready = true;
        ensureDepthContrastShader();
        queueDepthSamples(desc);
        queueTextureCapture(copy, UiState::CaptureKind::Depth, static_cast<int>(index));
        ui.depth_srv = cloneSrvToUiDevice(ui.depth_srv, &ui.depth_copy);
        wchar_t message[160];
        swprintf_s(message, L"EDPE: depth snapshot #%u copied %ux%u format=%u",
            index, desc.Width, desc.Height, static_cast<unsigned>(desc.Format));
        EdpeLog(message);
    } else {
        if (srv) srv->Release();
        if (copy) copy->Release();
        wchar_t message[128];
        swprintf_s(message, L"EDPE: depth snapshot unavailable HRESULT=0x%08X",
            static_cast<unsigned>(result));
        EdpeLog(message);
    }
    source->Release();
    srcContext->Release();
    srcDevice->Release();
}

void captureColorSnapshot(ID3D11RenderTargetView* view, unsigned index) {
    ID3D11Device* srcDevice = nullptr;
    view->GetDevice(&srcDevice);
    if (!srcDevice) srcDevice = ui.device;
    ID3D11DeviceContext* srcContext = nullptr;
    srcDevice->GetImmediateContext(&srcContext);
    if (!srcContext) {
        if (srcDevice) srcDevice->Release();
        return;
    }
    ID3D11RenderTargetView* bound[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    srcContext->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, bound, nullptr);
    bool still_bound = false;
    for (auto*& target : bound) {
        if (target == view) still_bound = true;
        if (target) target->Release();
    }
    EdpeLog(still_bound ? L"EDPE: scene color RTV still bound at Present"
                        : L"EDPE: scene color RTV unbound at Present");
    D3D11_RENDER_TARGET_VIEW_DESC target{};
    view->GetDesc(&target);
    if (target.Format != DXGI_FORMAT_R11G11B10_FLOAT) {
        srcContext->Release();
        srcDevice->Release();
        EdpeLog(L"EDPE: scene color snapshot skipped (last RTV0 is not R11G11B10_FLOAT)");
        return;
    }
    ID3D11Resource* resource = nullptr;
    view->GetResource(&resource);
    ID3D11Texture2D* source = nullptr;
    if (resource) {
        resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&source));
        resource->Release();
    }
    if (!source) {
        srcContext->Release();
        srcDevice->Release();
        EdpeLog(L"EDPE: scene color snapshot skipped (not a Texture2D)");
        return;
    }
    D3D11_TEXTURE2D_DESC desc{};
    source->GetDesc(&desc);
    if (!desc.Width || !desc.Height || desc.MipLevels != 1 || desc.ArraySize != 1 ||
        desc.SampleDesc.Count != 1 || desc.Format != target.Format) {
        source->Release();
        srcContext->Release();
        srcDevice->Release();
        EdpeLog(L"EDPE: scene color snapshot skipped (unsupported texture layout)");
        return;
    }
    D3D11_TEXTURE2D_DESC copy_desc = desc;
    copy_desc.Usage = D3D11_USAGE_DEFAULT;
    copy_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    copy_desc.CPUAccessFlags = 0;
    copy_desc.MiscFlags = 0;
    ID3D11Texture2D* copy = nullptr;
    HRESULT result = srcDevice->CreateTexture2D(&copy_desc, nullptr, &copy);
    ID3D11ShaderResourceView* srv = nullptr;
    if (SUCCEEDED(result)) result = srcDevice->CreateShaderResourceView(copy, nullptr, &srv);
    if (SUCCEEDED(result)) {
        srcContext->CopyResource(copy, source);
        releaseColorSnapshot();
        ui.color_copy = copy;
        ui.color_srv = srv;
        ui.color_width = desc.Width;
        ui.color_height = desc.Height;
        ui.color_snapshot_index = static_cast<int>(index);
        ui.color_window_open = true;
        queueTextureCapture(copy, UiState::CaptureKind::SceneColor, static_cast<int>(index));
        ui.color_srv = cloneSrvToUiDevice(ui.color_srv, &ui.color_copy);
        wchar_t message[160];
        swprintf_s(message, L"EDPE: scene color snapshot #%u copied %ux%u format=%u",
            index, desc.Width, desc.Height, static_cast<unsigned>(desc.Format));
        EdpeLog(message);
    } else {
        if (srv) srv->Release();
        if (copy) copy->Release();
        wchar_t message[128];
        swprintf_s(message, L"EDPE: scene color snapshot unavailable HRESULT=0x%08X",
            static_cast<unsigned>(result));
        EdpeLog(message);
    }
    source->Release();
    srcContext->Release();
    srcDevice->Release();
}

static void applyUiScale(float scale) {
    if (!ui.imgui) return;
    ImGuiContext* previous = ImGui::GetCurrentContext();
    ImGui::SetCurrentContext(ui.imgui);
    if (!s_base_style_initialized) {
        s_base_imgui_style = ImGui::GetStyle();
        s_base_style_initialized = true;
    }
    scale = std::clamp(scale, 0.5f, 2.5f);
    ImGuiIO& io = ImGui::GetIO();
    io.FontGlobalScale = 1.0f;
    ImGui::GetStyle() = s_base_imgui_style;
    ImGui::GetStyle().ScaleAllSizes(scale);
    ImGui::GetStyle().FontScaleMain = scale;
    ImGui::SetCurrentContext(previous);
}

void shutdownUi() {
    menu_visible.store(false);
    edpe::resetSavedClipCursor();
    if (ui.window && ui.original_wndproc &&
        reinterpret_cast<WNDPROC>(GetWindowLongPtrW(ui.window, GWLP_WNDPROC)) == edpeWndProc) {
        SetWindowLongPtrW(ui.window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(ui.original_wndproc));
    }
    if (ui.imgui) {
        ImGuiContext* previous = ImGui::GetCurrentContext();
        ImGui::SetCurrentContext(ui.imgui);
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext(ui.imgui);
        ImGui::SetCurrentContext(previous == ui.imgui ? nullptr : previous);
    }
    releaseBackbuffer();
    releaseDepthSnapshot();
    releaseColorSnapshot();
    releaseEarlyColorSnapshot();
    releaseMotionSnapshot();
    releaseHudSnapshot();
    for (auto& req : ui.pending_captures) {
        if (req.staging) req.staging->Release();
    }
    ui.pending_captures.clear();
    if (ui.motion_preview_shader) ui.motion_preview_shader->Release();
    if (ui.depth_contrast_shader) ui.depth_contrast_shader->Release();
    if (ui.context) ui.context->Release();
    if (ui.device) ui.device->Release();
    edpe::FgRuntime::instance().shutdown();
    edpe::FrameLimiter::instance().reset();
    edpe::UpscalerManager::instance().shutdown();
    edpe::PerfTracker::instance().shutdown();
    s_base_style_initialized = false;
    ui = {};
    std::lock_guard lock(input_mutex);
    pending_input.clear();
    render_input.clear();
}

bool initializeUi(IDXGISwapChain* swap_chain) {
    edpe::PerfTracker::instance().initNvml();
    edpe::RenderDocBridge::instance().refresh();
    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(swap_chain->GetDesc(&desc)) || !desc.OutputWindow ||
        FAILED(swap_chain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&ui.device)))) return false;
    ui.device->GetImmediateContext(&ui.context);
    if (!ui.context) return false;
    ui.window = desc.OutputWindow;
    edpe::RenderDocBridge::instance().setActiveWindow(ui.device, ui.window);
    ImGuiContext* previous = ImGui::GetCurrentContext();
    ui.imgui = ImGui::CreateContext();
    if (!ui.imgui) return false;
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.MouseDrawCursor = false;
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    ui.font_proggy_forever = io.Fonts->AddFontDefaultVector();
    io.FontDefault = ui.font_proggy_forever;
    io.FontGlobalScale = 1.0f;
    s_base_imgui_style = ImGui::GetStyle();
    s_base_imgui_style.FontScaleMain = 1.0f;
    s_base_style_initialized = true;
    const bool win32_ready = ImGui_ImplWin32_Init(ui.window);
    const bool dx11_ready = win32_ready && ImGui_ImplDX11_Init(ui.device, ui.context);
    ImGui::SetCurrentContext(previous);
    if (!dx11_ready) {
        if (win32_ready) {
            ImGui::SetCurrentContext(ui.imgui);
            ImGui_ImplWin32_Shutdown();
            ImGui::SetCurrentContext(previous);
        }
        ImGui::DestroyContext(ui.imgui);
        ui.imgui = nullptr;
        return false;
    }
    SetLastError(0);
    ui.original_wndproc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(ui.window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(edpeWndProc)));
    if (!ui.original_wndproc) return false;
    ui.swap_chain = swap_chain;
    ID3D11Device1* device1 = nullptr;
    ID3D11DeviceContext1* context1 = nullptr;
    ID3DDeviceContextState* motion_state = nullptr;
    HRESULT state_result = ui.device->QueryInterface(__uuidof(ID3D11Device1),
        reinterpret_cast<void**>(&device1));
    if (SUCCEEDED(state_result)) state_result = ui.context->QueryInterface(
        __uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&context1));
    if (SUCCEEDED(state_result)) {
        const auto level = ui.device->GetFeatureLevel();
        const UINT state_flags = ui.device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED
            ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED : 0;
        state_result = device1->CreateDeviceContextState(state_flags, &level, 1,
            D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr, &motion_state);
    }
    wchar_t state_message[120];
    swprintf_s(state_message, L"EDPE: D3D11 context state available=%u HRESULT=0x%08X",
        SUCCEEDED(state_result) && motion_state, static_cast<unsigned>(state_result));
    EdpeLog(state_message);
    if (motion_state) motion_state->Release();
    if (context1) context1->Release();
    if (device1) device1->Release();
    edpe::UpscalerManager::instance().initialize(ui.device, ui.context);
    if (edpe::isRunningInEliteProcess()) {
        edpe::installInputHooks();
    }
    {
        auto& cfg = edpe::Config::instance();
        cfg.load();
        edpe::FrameLimiter::instance().configure(cfg.gameFpsLimit);
        {
            auto& dancer = edpe::LoadingMeshReplacer::instance();
            dancer.setEnabled(cfg.loadingScreenDancer);
            dancer.setUseGameSpin(cfg.loadingScreenDancerSpin);
            dancer.setReplaceAllHolograms(cfg.loadingScreenDancerAllHolograms);
            dancer.setAnimSpeed(cfg.loadingScreenDancerSpeed);
        }
        applyUiScale(cfg.uiScale);
        ContextCensusSetSharpness(cfg.sharpness);
        edpe::NgxContext::set_preset(static_cast<uint32_t>(cfg.dlssPreset));
        if (cfg.upscalerBackend == 1 &&
            edpe::UpscalerManager::instance().isBackendAvailable(edpe::UpscalerBackend::NvidiaDlss)) {
            edpe::UpscalerManager::instance().setBackend(edpe::UpscalerBackend::NvidiaDlss);
            const int m = (cfg.upscaleMode >= 1 && cfg.upscaleMode <= 5) ? cfg.upscaleMode : 1;
            edpe::UpscalerManager::instance().setMode(static_cast<edpe::UpscaleMode>(m));
        } else if (cfg.upscalerBackend == 2 &&
            edpe::UpscalerManager::instance().isBackendAvailable(edpe::UpscalerBackend::AmdFsr)) {
            edpe::UpscalerManager::instance().setBackend(edpe::UpscalerBackend::AmdFsr);
            const int m = (cfg.upscaleMode >= 1 && cfg.upscaleMode <= 5) ? cfg.upscaleMode : 1;
            edpe::UpscalerManager::instance().setMode(static_cast<edpe::UpscaleMode>(m));
        } else if (cfg.upscalerBackend == 3 &&
            edpe::UpscalerManager::instance().isBackendAvailable(edpe::UpscalerBackend::Taa)) {
            edpe::UpscalerManager::instance().setBackend(edpe::UpscalerBackend::Taa);
            edpe::UpscalerManager::instance().setMode(edpe::UpscaleMode::NativeAA);
        } else if (cfg.upscalerBackend == 4 &&
            edpe::UpscalerManager::instance().isBackendAvailable(edpe::UpscalerBackend::BasicTaa)) {
            edpe::UpscalerManager::instance().setBackend(edpe::UpscalerBackend::BasicTaa);
            edpe::UpscalerManager::instance().setMode(edpe::UpscaleMode::NativeAA);
        }
        ContextCensusRefreshMipLodBias();
        edpe::FgRuntime::instance().startCapabilitiesProbeAsync(ui.device);
        if (ui.font_proggy_forever && ui.font_proggy_forever->OwnerAtlas &&
            ui.font_proggy_forever->OwnerAtlas->Builder) {
            ImGui::SetCurrentContext(ui.imgui);
            const float baseSize = ImGui::GetStyle().FontSizeBase > 0.0f
                ? ImGui::GetStyle().FontSizeBase
                : 13.0f;
            ui.font_proggy_forever->GetFontBaked(
                baseSize * std::clamp(cfg.perfOverlayScale, 0.5f, 2.5f), 1.0f);
            ui.font_proggy_forever->GetFontBaked(
                baseSize * std::clamp(cfg.uiScale, 0.5f, 2.5f), 1.0f);
            ImGui::SetCurrentContext(previous);
        }
    }
    if (ui.font_proggy_forever) {
        wchar_t fontMsg[128];
        swprintf_s(fontMsg, L"EDPE: ProggyForever vector font initialized (%hs)", ui.font_proggy_forever->GetDebugName());
        EdpeLog(fontMsg);
    }
    EdpeLog(L"EDPE: Dear ImGui ready; F5 toggles menu");
    return true;
}

bool createBackbufferView(IDXGISwapChain* swap_chain) {
    ID3D11Texture2D* backbuffer = nullptr;
    if (FAILED(swap_chain->GetBuffer(0, __uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(&backbuffer)))) return false;
    const HRESULT result = ui.device->CreateRenderTargetView(backbuffer, nullptr, &ui.backbuffer_rtv);
    backbuffer->Release();
    return SUCCEEDED(result);
}
} // namespace

void UiOnPresent(IDXGISwapChain* swap_chain, UINT flags) {
    if (flags & DXGI_PRESENT_TEST) return;
    if (!ContextCensusIsObservedSwapChain(swap_chain)) return;
    if (ui.swap_chain && ui.swap_chain != swap_chain) {
        EdpeLog(L"EDPE: active swapchain switched; rebinding Dear ImGui overlay");
        shutdownUi();
        ui.failed = false;
    }
    if (ui.failed) return;
    if (!ui.imgui && !initializeUi(swap_chain)) {
        shutdownUi();
        ui.failed = true;
        EdpeLog(L"EDPE: Dear ImGui unavailable; presenting original frame");
        return;
    }
    pollDepthSamples();
    pollFrameCapture();
    if (auto* motion = ContextCensusTakeMotionSnapshot(&ui.motion_width, &ui.motion_height)) {
        releaseMotionSnapshot();
        ui.motion_srv = motion;
        ui.motion_window_open = true;
        ui.snapshot_ready = true;
        ensureMotionPreviewShader();
        ui.motion_srv = cloneSrvToUiDevice(ui.motion_srv);
        EdpeLog(L"EDPE: motion snapshot handed to ImGui");
    }
    UINT motion_color_width = 0, motion_color_height = 0;
    if (auto* color = ContextCensusTakeMotionColorSnapshot(
            &motion_color_width, &motion_color_height)) {
        releaseColorSnapshot();
        ui.color_srv = color;
        ui.color_width = motion_color_width;
        ui.color_height = motion_color_height;
        ui.color_window_open = true;
        ui.color_srv = cloneSrvToUiDevice(ui.color_srv);
        EdpeLog(L"EDPE: same-frame HDR color handed to ImGui");
    }
    if (auto* early = ContextCensusTakeMotionEarlyColorSnapshot(
            &ui.early_color_width, &ui.early_color_height)) {
        releaseEarlyColorSnapshot();
        ui.early_color_srv = early;
        ui.early_color_window_open = true;
        ui.early_color_srv = cloneSrvToUiDevice(ui.early_color_srv);
        EdpeLog(L"EDPE: early HDR color handed to ImGui");
    }
    UINT motion_depth_width = 0, motion_depth_height = 0;
    unsigned motion_depth_idx = 0;
    if (auto* depth_view = ContextCensusTakeMotionDepthSnapshot(
            &motion_depth_width, &motion_depth_height, &motion_depth_idx)) {
        releaseDepthSnapshot();
        ui.depth_srv = depth_view;
        ui.depth_width = motion_depth_width;
        ui.depth_height = motion_depth_height;
        ui.depth_snapshot_index = static_cast<int>(motion_depth_idx);
        ui.depth_window_open = true;
        ui.snapshot_ready = true;
        ensureDepthContrastShader();
        ui.depth_srv = cloneSrvToUiDevice(ui.depth_srv);
        EdpeLog(L"EDPE: same-frame depth handed to ImGui");
    }
    if (auto* hud = ContextCensusTakeHudMaskSnapshot(&ui.hud_width, &ui.hud_height)) {
        releaseHudSnapshot();
        ui.hud_srv = hud;
        ui.hud_window_open = true;
        ui.snapshot_ready = true;
        ui.hud_srv = cloneSrvToUiDevice(ui.hud_srv);
        EdpeLog(L"EDPE: same-frame HUD mask handed to ImGui");
    }

    // Manual single depth snapshot (if triggered separately via menu button)
    unsigned captured_index = 0;
    ID3D11RenderTargetView* color = nullptr;
    if (auto* view = ContextCensusTakeDepthSnapshot(&captured_index, &color)) {
        captureDepthSnapshot(view, captured_index);
        view->Release();
    }
    if (color) {
        captureColorSnapshot(color, captured_index);
        color->Release();
    }

    // Clean backbuffer capture (captured before ImGui overlay is drawn)
    if (ui.pending_backbuffer_capture) {
        ui.pending_backbuffer_capture = false;
        ID3D11Texture2D* backbuffer = nullptr;
        if (SUCCEEDED(swap_chain->GetBuffer(0, IID_PPV_ARGS(&backbuffer)))) {
            queueTextureCapture(backbuffer, UiState::CaptureKind::Backbuffer);
            backbuffer->Release();
            EdpeLog(L"EDPE: clean game frame backbuffer queued for capture");
        }
    }

    auto& cfg = edpe::Config::instance();
    const bool comparison_pending = ContextCensusIsComparisonCapturePending();
    const bool show_menu = menu_visible.load();
    const bool overlay_capture_pending = !ui.overlay_items.empty();
    const bool show_perf = cfg.showPerfOverlay || overlay_capture_pending;
    const bool show_debug_view = false;

    if (!show_menu && !show_perf && !show_debug_view) {
        std::lock_guard lock(input_mutex);
        pending_input.clear();
        return;
    }
    if (!ui.backbuffer_rtv && !createBackbufferView(swap_chain)) {
        EdpeLog(L"EDPE: overlay backbuffer view unavailable; presenting original frame");
        flushOverlayCaptures(false);
        return;
    }

    ImGuiContext* previous = ImGui::GetCurrentContext();
    ImGui::SetCurrentContext(ui.imgui);

    const bool draw_menu = show_menu && !overlay_capture_pending;
    ImGuiIO& io = ImGui::GetIO();
    io.MouseDrawCursor = draw_menu;
    if (draw_menu) {
        io.ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
    } else {
        io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    }
    if (draw_menu) {
        std::lock_guard lock(input_mutex);
        pending_input.swap(render_input);
        if (!render_input.empty() && !ui.input_logged) {
            EdpeLog(L"EDPE: queued input routed to Dear ImGui");
            ui.input_logged = true;
        }
        for (const auto& input : render_input) {
            ImGui_ImplWin32_WndProcHandler(input.window, input.message, input.wparam, input.lparam);
        }
        render_input.clear();
    } else {
        std::lock_guard lock(input_mutex);
        pending_input.clear();
    }

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    if (!s_base_style_initialized) {
        s_base_imgui_style = ImGui::GetStyle();
        s_base_style_initialized = true;
    }

    if (show_perf) {
        const float hudScale = std::clamp(cfg.perfOverlayScale, 0.5f, 2.5f);
        ImGui::GetStyle() = s_base_imgui_style;
        ImGui::GetStyle().ScaleAllSizes(hudScale);
        ImGui::GetStyle().FontScaleMain = hudScale;
        ImGui::GetIO().FontGlobalScale = 1.0f;
        edpe::PerfTracker::instance().renderOverlay(draw_menu, cfg.perfOverlayCorner, hudScale);
    }

    const float uiScale = std::clamp(cfg.uiScale, 0.5f, 2.5f);
    ImGui::GetStyle() = s_base_imgui_style;
    ImGui::GetStyle().ScaleAllSizes(uiScale);
    ImGui::GetStyle().FontScaleMain = uiScale;
    ImGui::GetIO().FontGlobalScale = 1.0f;

    bool window_open = true;
    if (draw_menu) {
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        const float defW = (std::min)(540.0f * uiScale, display.x > 0.0f ? display.x - 40.0f : 540.0f);
        const float maxH = (display.y > 100.0f) ? (display.y - 40.0f) : 1080.0f;
        ImGui::SetNextWindowSizeConstraints(ImVec2(300.0f * uiScale, 80.0f), ImVec2(display.x > 0.0f ? display.x : 3840.0f, maxH));

        if (s_reset_menu_layout) {
            const float defX = (display.x > defW) ? (display.x - defW) * 0.5f : 20.0f;
            const float defY = 20.0f;
            ImGui::SetNextWindowPos(ImVec2(defX, defY), ImGuiCond_Always);
            ImGui::SetNextWindowSize(ImVec2(defW, 0.0f), ImGuiCond_Always);
            s_reset_menu_layout = false;
        } else {
            if (cfg.menuPosX >= 0.0f && cfg.menuPosY >= 0.0f) {
                float posX = cfg.menuPosX;
                float posY = cfg.menuPosY;
                if (display.x > 100.0f && display.y > 100.0f) {
                    posX = (std::min)(posX, display.x - 60.0f);
                    posY = (std::min)(posY, display.y - 40.0f);
                    posX = (std::max)(0.0f, posX);
                    posY = (std::max)(0.0f, posY);
                }
                ImGui::SetNextWindowPos(ImVec2(posX, posY), ImGuiCond_FirstUseEver);
            } else {
                const float defX = (display.x > defW) ? (display.x - defW) * 0.5f : 20.0f;
                ImGui::SetNextWindowPos(ImVec2(defX, 20.0f), ImGuiCond_FirstUseEver);
            }

            // Target width scales directly with uiScale so elements and window scale in sync
            const float targetW = defW;
            // Height is ALWAYS 0.0f (auto-fit to elements by default)
            ImGui::SetNextWindowSize(ImVec2(targetW, 0.0f), ImGuiCond_Always);
        }

        ImGui::Begin("EDPE | Elite Dangerous Performance Enhanced", &window_open, ImGuiWindowFlags_AlwaysAutoResize);
        const char* edpeRepoUrl = "https://github.com/filispeen/EDPE";
        ImGui::Text("Version: %s", edpe::kVersion);
        if (ImGui::IsItemHovered()) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            const ImVec2 pMin = ImGui::GetItemRectMin();
            const ImVec2 pMax = ImGui::GetItemRectMax();
            ImGui::GetWindowDrawList()->AddLine(ImVec2(pMin.x, pMax.y), ImVec2(pMax.x, pMax.y), IM_COL32(100, 190, 255, 255));
            ImGui::SetTooltip("Open %s", edpeRepoUrl);
        }
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
            ShellExecuteA(nullptr, "open", edpeRepoUrl, nullptr, nullptr, SW_SHOWNORMAL);
        }
        auto& upscaler = edpe::UpscalerManager::instance();
        const bool nvidia_available = upscaler.isBackendAvailable(edpe::UpscalerBackend::NvidiaDlss);
        const bool amd_available = upscaler.isBackendAvailable(edpe::UpscalerBackend::AmdFsr);

        // 1. HUD & UI Scaling (Open by default)
        if (ImGui::CollapsingHeader("HUD & UI Scaling", ImGuiTreeNodeFlags_DefaultOpen)) {
            if (ImGui::Checkbox("Show Performance HUD (FPS, Frametimes, GPU, VRAM)", &cfg.showPerfOverlay)) {
                cfg.save();
            }

            static const char* const s_pos_tooltips[8] = {
                "Top-Left", "Top", "Top-Right",
                "Left",            "Right",
                "Bottom-Left", "Bottom", "Bottom-Right"
            };
            static const char* const s_button_ids[8] = {
                "##hud_pos_tl", "##hud_pos_t", "##hud_pos_tr",
                "##hud_pos_l",                 "##hud_pos_r",
                "##hud_pos_bl", "##hud_pos_b", "##hud_pos_br"
            };
            static const int s_grid_to_index[3][3] = {
                { 0, 1, 2 },
                { 3, -1, 4 },
                { 5, 6, 7 }
            };

            const bool is_dragged = (cfg.perfOverlayPosX >= 0.0f && cfg.perfOverlayPosY >= 0.0f);
            if (is_dragged) {
                ImGui::TextUnformatted("HUD Position: Custom (Dragged)");
                ImGui::SameLine();
                if (ImGui::SmallButton("Reset Position")) {
                    cfg.perfOverlayPosX = -1.0f;
                    cfg.perfOverlayPosY = -1.0f;
                    cfg.save();
                }
            } else {
                const int c = (cfg.perfOverlayCorner >= 0 && cfg.perfOverlayCorner < 8) ? cfg.perfOverlayCorner : 0;
                ImGui::Text("HUD Position: %s", s_pos_tooltips[c]);
            }

            const float btn_size = std::floor(22.0f * (cfg.uiScale >= 0.5f ? cfg.uiScale : 1.0f));
            const ImVec2 square_size(btn_size, btn_size);
            const float grid_spacing = std::floor(4.0f * (cfg.uiScale >= 0.5f ? cfg.uiScale : 1.0f));

            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(grid_spacing, grid_spacing));
            for (int row = 0; row < 3; ++row) {
                for (int col = 0; col < 3; ++col) {
                    if (col > 0) {
                        ImGui::SameLine();
                    }
                    const int idx = s_grid_to_index[row][col];
                    if (idx < 0) {
                        ImGui::Dummy(square_size);
                        continue;
                    }

                    const bool is_selected = (!is_dragged && cfg.perfOverlayCorner == idx);
                    if (is_selected) {
                        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20f, 0.55f, 0.90f, 0.90f));
                        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.28f, 0.65f, 1.00f, 1.00f));
                        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.15f, 0.45f, 0.80f, 1.00f));
                    }
                    if (ImGui::Button(s_button_ids[idx], square_size)) {
                        cfg.perfOverlayCorner = idx;
                        cfg.perfOverlayPosX = -1.0f;
                        cfg.perfOverlayPosY = -1.0f;
                        cfg.save();
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("%s", s_pos_tooltips[idx]);
                    }
                    if (is_selected) {
                        ImGui::PopStyleColor(3);
                    }
                }
            }
            ImGui::PopStyleVar(); // ItemSpacing
            ImGui::Spacing();
            ImGui::SliderFloat("HUD Scale", &cfg.perfOverlayScale, 0.5f, 2.5f, "%.2fx");
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                cfg.save();
            }
            ImGui::SliderFloat("UI Scale", &cfg.uiScale, 0.5f, 2.5f, "%.2fx");
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                cfg.save();
            }

            const bool menu_customized = (cfg.menuPosX >= 0.0f || cfg.menuPosY >= 0.0f);
            if (menu_customized) {
                if (ImGui::Button("Reset Menu Position")) {
                    cfg.menuPosX = -1.0f;
                    cfg.menuPosY = -1.0f;
                    s_reset_menu_layout = true;
                    cfg.save();
                }
            }
        }

        // 2. Upscaler & Image Quality (Open by default)
        bool backend_active = (upscaler.getBackend() != edpe::UpscalerBackend::None);
        bool nvidia_active = (upscaler.getBackend() == edpe::UpscalerBackend::NvidiaDlss);
        bool amd_active = (upscaler.getBackend() == edpe::UpscalerBackend::AmdFsr);
        bool taa_active = (upscaler.getBackend() == edpe::UpscalerBackend::Taa);
        bool basic_taa_active = (upscaler.getBackend() == edpe::UpscalerBackend::BasicTaa);

        if (ImGui::CollapsingHeader("Upscaler & Image Quality", ImGuiTreeNodeFlags_DefaultOpen)) {
            const auto& cached_tel = edpe::PerfTracker::instance().getCachedTelemetry();
            ImGui::PushStyleColor(ImGuiCol_Text, cached_tel.reconStatusColor);
            ImGui::TextUnformatted(cached_tel.reconStatusLine);
            ImGui::PopStyleColor();
            ImGui::TextUnformatted(cached_tel.resLine);
            TextDisabledWrapped("Upscaling quality ratios are controlled via in-game Graphics > Supersampling (< 1.0x enables upscaling, 1.0x uses Native AA).");

            ImGui::Spacing();

            // Upscaler backend selector
            const char* upscaler_items[] = {
                "Native (Bypass)",
                nvidia_available ? "NVIDIA DLSS / DLAA" : "NVIDIA DLSS / DLAA (unavailable)",
                amd_available ? "AMD FSR (Native AA / SR)" : "AMD FSR (unavailable)",
                "TAA",
                "Modded TAA"
            };
            int current_backend_idx = (upscaler.getBackend() == edpe::UpscalerBackend::NvidiaDlss) ? 1 :
                                      (upscaler.getBackend() == edpe::UpscalerBackend::AmdFsr) ? 2 :
                                      (upscaler.getBackend() == edpe::UpscalerBackend::BasicTaa) ? 3 :
                                      (upscaler.getBackend() == edpe::UpscalerBackend::Taa) ? 4 : 0;

            if (ImGui::Combo("Upscaler Backend", &current_backend_idx, upscaler_items, IM_ARRAYSIZE(upscaler_items))) {
                if (current_backend_idx == 1) {
                    if (nvidia_available) {
                        upscaler.setBackend(edpe::UpscalerBackend::NvidiaDlss);
                        upscaler.setMode(edpe::UpscaleMode::NativeAA);
                        cfg.upscalerBackend = 1;
                        cfg.save();
                    }
                } else if (current_backend_idx == 2) {
                    if (amd_available) {
                        upscaler.setBackend(edpe::UpscalerBackend::AmdFsr);
                        upscaler.setMode(edpe::UpscaleMode::NativeAA);
                        cfg.upscalerBackend = 2;
                        cfg.save();
                    }
                } else if (current_backend_idx == 3) {
                    upscaler.setBackend(edpe::UpscalerBackend::BasicTaa);
                    upscaler.setMode(edpe::UpscaleMode::NativeAA);
                    cfg.upscalerBackend = 4;
                    cfg.save();
                } else if (current_backend_idx == 4) {
                    upscaler.setBackend(edpe::UpscalerBackend::Taa);
                    upscaler.setMode(edpe::UpscaleMode::NativeAA);
                    cfg.upscalerBackend = 3;
                    cfg.save();
                } else {
                    upscaler.setBackend(edpe::UpscalerBackend::None);
                    upscaler.setMode(edpe::UpscaleMode::Native);
                    cfg.upscalerBackend = 0;
                    cfg.save();
                }
                backend_active = (upscaler.getBackend() != edpe::UpscalerBackend::None);
                nvidia_active = (upscaler.getBackend() == edpe::UpscalerBackend::NvidiaDlss);
                amd_active = (upscaler.getBackend() == edpe::UpscalerBackend::AmdFsr);
                taa_active = (upscaler.getBackend() == edpe::UpscalerBackend::Taa);
                basic_taa_active = (upscaler.getBackend() == edpe::UpscalerBackend::BasicTaa);
                ContextCensusRefreshMipLodBias();
                edpe::PerfTracker::instance().updateCachedStats();
            }

            if (!nvidia_active) ImGui::BeginDisabled();

            // NVIDIA DLSS Preset selector
            const char* preset_items[] = {
                "Auto (Preset K)",
                "Preset J (Transformer)",
                "Preset K (Transformer)",
                "Preset L",
                "Preset M",
                "Preset E (CNN Fast)"
            };
            const uint32_t curPreset = edpe::NgxContext::get_preset();
            int preset_idx = 0;
            if (curPreset == 5u) preset_idx = 5;
            else if (curPreset >= 10u && curPreset <= 13u) preset_idx = static_cast<int>(curPreset - 9u);
            if (ImGui::Combo("NVIDIA DLSS Preset", &preset_idx, preset_items, IM_ARRAYSIZE(preset_items))) {
                uint32_t newPreset = 0u;
                if (preset_idx == 5) newPreset = 5u;
                else if (preset_idx >= 1 && preset_idx <= 4) newPreset = static_cast<uint32_t>(preset_idx + 9);
                edpe::NgxContext::set_preset(newPreset);
                cfg.dlssPreset = static_cast<int>(newPreset);
                cfg.save();
                edpe::PerfTracker::instance().updateCachedStats();
            }
            if (!nvidia_active) ImGui::EndDisabled();

            if (nvidia_active) {
                const edpe::NgxOverrideInfo ov = edpe::NgxContext::get_override_info();
                if (ov.presetOverrideApplied && ov.overriddenPresetValue != 0u) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.72f, 0.25f, 1.0f));
                    ImGui::TextWrapped("NVIDIA App Override active: Preset %s%s (disable 'DLSS Override - Model Presets' in NVIDIA App to use EDPE preset).",
                        edpe::ngxPresetDisplayNameA(ov.overriddenPresetValue),
                        ov.presetOverrideIsLatest ? " / Latest" : "");
                    ImGui::PopStyleColor();
                } else if (ov.dlssVersion[0] != '\0') {
                    ImGui::TextDisabled("DLSS v%s | Active: Preset %s",
                        ov.dlssVersion,
                        edpe::ngxPresetDisplayNameA(edpe::NgxContext::get_effective_runtime_preset()));
                }
            }

            if (!amd_active) ImGui::BeginDisabled();
            float curFsrVel = upscaler.getFsrVelocityFactor();
            if (ImGui::SliderFloat("AMD FSR Velocity Factor", &curFsrVel, 0.0f, 1.0f, "%.2f")) {
                upscaler.setFsrVelocityFactor(curFsrVel);
                cfg.fsrVelocityFactor = upscaler.getFsrVelocityFactor();
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                cfg.save();
            }
            if (amd_active && std::fabs(curFsrVel - edpe::AmdUpscalerBackend::kDefaultVelocityFactor) > 0.005f) {
                ImGui::SameLine();
                if (ImGui::SmallButton("Reset##FsrVel")) {
                    upscaler.setFsrVelocityFactor(edpe::AmdUpscalerBackend::kDefaultVelocityFactor);
                    cfg.fsrVelocityFactor = upscaler.getFsrVelocityFactor();
                    cfg.save();
                }
            }
            if (!amd_active) ImGui::EndDisabled();
            ImGui::SetItemTooltip("Controls FSR history weight drop during camera motion. 0.50 (default) balances stability and foliage anti-ghosting; 0.00 keeps maximum history, 1.00 = FSR SDK default.");

            // Sharpening
            if (!backend_active) ImGui::BeginDisabled();
            if (taa_active) {
                float curRcas = cfg.taaRcasSharpness;
                if (ImGui::SliderFloat("Modded TAA RCAS Sharpness", &curRcas, 0.0f, 1.0f, "%.2f")) {
                    cfg.taaRcasSharpness = std::clamp(curRcas, 0.0f, 1.0f);
                    ContextCensusApplyTaaSettings();
                }
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    cfg.save();
                }
                if (std::fabs(cfg.taaRcasSharpness - 0.30f) > 0.005f) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Reset##TaaRcas")) {
                        cfg.taaRcasSharpness = 0.30f;
                        ContextCensusApplyTaaSettings();
                        cfg.save();
                    }
                }
            } else {
                float curSharpness = ContextCensusGetSharpness();
                if (ImGui::SliderFloat("Sharpening", &curSharpness, 0.0f, 1.0f, "%.2f")) {
                    ContextCensusSetSharpness(curSharpness);
                }
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    cfg.save();
                }
                if (backend_active && curSharpness > 0.0f) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Reset##Sharpness")) {
                        ContextCensusSetSharpness(0.0f);
                        cfg.save();
                    }
                }
            }
            if (!backend_active) {
                ImGui::EndDisabled();
                ImGui::TextDisabled("Sharpening requires an active upscaler backend");
            } else if (basic_taa_active) {
                TextDisabledWrapped("(Classic single-pass TAA: 8-phase jitter, bilinear history, 3x3 YCoCg variance clamp, no thin-feature lock or PostRCAS)");
            } else if (taa_active) {
                TextDisabledWrapped("(Modded TAA / TAAv2: 16-phase jitter, 5-tap Catmull-Rom, plane-predicted disocclusion, thin-feature & star lock, PostRCAS outside history)");
                const auto gfxWarn = edpe::Config::readEliteGraphicsWarnings();
                if (!cfg.hdrInput && gfxWarn.aaMode > 0) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.80f, 0.25f, 1.0f));
                    ImGui::TextWrapped("Warning: Elite in-game FXAA/SMAA (AAMode=%d) is active on the LDR route. Disable in-game AA to prevent TAA shimmering.", gfxWarn.aaMode);
                    ImGui::PopStyleColor();
                }
                if (gfxWarn.terrainCheckerboard) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.80f, 0.25f, 1.0f));
                    ImGui::TextWrapped("Warning: TerrainCheckerboardRenderingEnabled is on in Elite's graphics config. Disable it to prevent planetary terrain shimmer.");
                    ImGui::PopStyleColor();
                }
            }

            if (!backend_active) ImGui::BeginDisabled();
            {
                bool rflow = ContextCensusGetResidualFlowEnabled();
                if (ImGui::Checkbox("Object Motion Anti-Smearing (Residual Flow)", &rflow)) {
                    ContextCensusSetResidualFlowEnabled(rflow);
                    cfg.save();
                }
                ImGui::SetItemTooltip("Refines camera motion vectors with sparse GPU residual optical flow to prevent smearing on moving ships, NPCs, and station rings across TAA/DLSS/FSR.");
            }
            if (!backend_active) ImGui::EndDisabled();

            if (!backend_active) ImGui::BeginDisabled();
            float curMipOffset = cfg.mipLodBiasOffset;
            if (ImGui::SliderFloat("Texture MIP Bias Offset", &curMipOffset, -2.0f, 2.0f, "%.2f")) {
                cfg.mipLodBiasOffset = curMipOffset;
                ContextCensusRefreshMipLodBias();
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                cfg.save();
            }
            if (backend_active && std::fabs(cfg.mipLodBiasOffset) > 0.005f) {
                ImGui::SameLine();
                if (ImGui::SmallButton("Reset##MipBias")) {
                    cfg.mipLodBiasOffset = 0.0f;
                    ContextCensusRefreshMipLodBias();
                    cfg.save();
                }
            }
            if (!backend_active) ImGui::EndDisabled();
            ImGui::SetItemTooltip("Offsets sampler MipLODBias live at runtime (base = log2(render/output)). Positive (+0.25..+0.75) reduces specular shimmer on rough floors; negative sharpens textures.");
            if (backend_active) {
                ImGui::TextDisabled("Active MipLODBias: %.2f (live)", edpe::SamplerBiasManager::instance().getTargetBias());
            }

            if (!nvidia_available) {
                ImGui::TextDisabled("NVIDIA DLSS/DLAA reason: %ls",
                    upscaler.getBackendUnavailableReason(edpe::UpscalerBackend::NvidiaDlss));
            }
            if (!amd_available) {
                ImGui::TextDisabled("AMD FSR reason: %ls",
                    upscaler.getBackendUnavailableReason(edpe::UpscalerBackend::AmdFsr));
            }

            bool preserve_ui = ContextCensusGetPreserveNativeUi();
            if (ImGui::Checkbox("Preserve Native UI (Composite in Super Resolution)", &preserve_ui)) {
                ContextCensusSetPreserveNativeUi(preserve_ui);
                edpe::Config::instance().save();
            }
            TextDisabledWrapped("Composites native-resolution cockpit HUD & UI over reconstructed scene");

            ImGui::Indent(16.0f);
            if (!preserve_ui) ImGui::BeginDisabled();
            bool preserve_cockpit_hud = ContextCensusGetPreserveCockpitHud();
            if (ImGui::Checkbox("Cockpit HUD Preservation", &preserve_cockpit_hud)) {
                ContextCensusSetPreserveCockpitHud(preserve_cockpit_hud);
                edpe::Config::instance().save();
            }
            TextDisabledWrapped("Separates Pass 35 ship cockpit holographic HUD from the upscaled scene");
            if (!preserve_ui) ImGui::EndDisabled();
            ImGui::Unindent(16.0f);
        }

        // 2b. Frame Generation (Independent subsystem: Phases 13-15)
        if (ImGui::CollapsingHeader("Frame Generation", ImGuiTreeNodeFlags_DefaultOpen)) {
            auto& fgRt = edpe::FgRuntime::instance();
            fgRt.startCapabilitiesProbeAsync(ui.device);
            if (fgRt.isCapabilitiesProbeInProgress()) {
                ImGui::TextDisabled("Probing FG capabilities...");
            }

            const bool amdFgAvail = fgRt.isBackendAvailable(edpe::FrameGenerationBackend::AmdFsrFg);
            const bool nvFgAvail = fgRt.isBackendAvailable(edpe::FrameGenerationBackend::NvidiaDlssG);
            const auto fgTel = fgRt.telemetry();

            const char* fgItems[] = {
                "Off",
                amdFgAvail ? "AMD FSR Frame Generation" : "AMD FSR Frame Generation (unavailable)",
                nvFgAvail ? "NVIDIA DLSS Frame Generation" : "NVIDIA DLSS Frame Generation (unavailable)"
            };
            int fgIdx = cfg.frameGenBackend;
            if (fgIdx < 0 || fgIdx > 2) fgIdx = 0;

            if (ImGui::Combo("Frame Gen Backend", &fgIdx, fgItems, IM_ARRAYSIZE(fgItems))) {
                const bool canSelect =
                    (fgIdx == 0) ||
                    (fgIdx == 1 && amdFgAvail) ||
                    (fgIdx == 2 && nvFgAvail);
                if (canSelect) {
                    cfg.frameGenBackend = fgIdx;
                    fgRt.applyConfig(cfg.frameGenBackend, cfg.frameGenMultiplier,
                                     cfg.frameGenDynamicMfg, cfg.frameGenDynamicTargetFps,
                                     cfg.frameGenReflexBoost);
                    cfg.save();
                    edpe::PerfTracker::instance().updateCachedStats();
                }
            }

            if (!amdFgAvail) {
                ImGui::TextDisabled("AMD FSR FG reason: %ls",
                    fgRt.backendUnavailableReason(edpe::FrameGenerationBackend::AmdFsrFg));
            }
            if (!nvFgAvail) {
                ImGui::TextDisabled("NVIDIA DLSS-G reason: %ls",
                    fgRt.backendUnavailableReason(edpe::FrameGenerationBackend::NvidiaDlssG));
            }

            if (cfg.frameGenBackend == 2) {
                const uint32_t maxExtra = fgTel.maxFramesToGenerate > 0 ? fgTel.maxFramesToGenerate : 1u;
                if (maxExtra > 1) {
                    int maxMult = static_cast<int>((std::min)(4u, 1u + maxExtra));
                    if (ImGui::SliderInt("Frame Multiplier", &cfg.frameGenMultiplier, 2, maxMult, "%dx")) {
                        fgRt.applyConfig(cfg.frameGenBackend, cfg.frameGenMultiplier,
                                         cfg.frameGenDynamicMfg, cfg.frameGenDynamicTargetFps,
                                         cfg.frameGenReflexBoost);
                        cfg.save();
                    }
                } else {
                    ImGui::BeginDisabled();
                    int twoX = 2;
                    ImGui::SliderInt("Frame Multiplier", &twoX, 2, 2, "2x (GPU max)");
                    ImGui::EndDisabled();
                }

                if (!fgTel.dynamicMfgSupported) ImGui::BeginDisabled();
                if (ImGui::Checkbox("Dynamic MFG", &cfg.frameGenDynamicMfg)) {
                    fgRt.applyConfig(cfg.frameGenBackend, cfg.frameGenMultiplier,
                                     cfg.frameGenDynamicMfg, cfg.frameGenDynamicTargetFps,
                                     cfg.frameGenReflexBoost);
                    cfg.save();
                }
                if (cfg.frameGenDynamicMfg && fgTel.dynamicMfgSupported) {
                    if (ImGui::InputFloat("Dynamic Target FPS (0=Auto)", &cfg.frameGenDynamicTargetFps, 10.0f, 30.0f, "%.0f")) {
                        if (cfg.frameGenDynamicTargetFps < 0.0f) cfg.frameGenDynamicTargetFps = 0.0f;
                        fgRt.applyConfig(cfg.frameGenBackend, cfg.frameGenMultiplier,
                                         cfg.frameGenDynamicMfg, cfg.frameGenDynamicTargetFps,
                                         cfg.frameGenReflexBoost);
                        cfg.save();
                    }
                }
                if (!fgTel.dynamicMfgSupported) ImGui::EndDisabled();

                if (ImGui::Checkbox("NVIDIA Reflex + Boost (Streamline)", &cfg.frameGenReflexBoost)) {
                    fgRt.applyConfig(cfg.frameGenBackend, cfg.frameGenMultiplier,
                                     cfg.frameGenDynamicMfg, cfg.frameGenDynamicTargetFps,
                                     cfg.frameGenReflexBoost);
                    cfg.save();
                }
            }

            if (fgTel.active) {
                const auto& cached_tel = edpe::PerfTracker::instance().getCachedTelemetry();
                const ImVec4 col = fgTel.pausedForMenu ? ImVec4(1.0f, 0.85f, 0.2f, 1.0f)
                                                       : ImVec4(0.35f, 0.95f, 0.45f, 1.0f);
                ImGui::TextColored(col, "Status: %ls", fgTel.statusMessage);
                ImGui::Text("Rendered FPS: %.1f | Presented FPS: %.1f (+%u/cycle)",
                            fgTel.renderedFps > 0.0f ? fgTel.renderedFps : cached_tel.fps,
                            fgTel.presentedFps > 0.0f ? fgTel.presentedFps : cached_tel.fps,
                            fgTel.generatedFramesThisCycle);
                ImGui::Text("Total Generated: %llu | D3D12 Copy: %.2f ms",
                            static_cast<unsigned long long>(fgTel.totalGeneratedFrames),
                            fgTel.d3d12CopyMs);
            } else if (fgTel.statusMessage[0] != L'\0' && wcscmp(fgTel.statusMessage, L"Off") != 0) {
                ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.25f, 1.0f), "FG Notice: %ls", fgTel.statusMessage);
            }
        }

        // 2c. Asynchronous Game FPS Limiter
        if (ImGui::CollapsingHeader("Game FPS Limiter", ImGuiTreeNodeFlags_DefaultOpen)) {
            auto& limiter = edpe::FrameLimiter::instance();
            int fpsInt = (cfg.gameFpsLimit >= edpe::FrameLimiter::kMinTargetFps)
                ? static_cast<int>(std::lround(cfg.gameFpsLimit))
                : 0;
            if (ImGui::SliderInt("Game FPS Limit", &fpsInt, 0, 300, fpsInt == 0 ? "Off" : "%d FPS")) {
                cfg.gameFpsLimit = (fpsInt <= 0)
                    ? 0.0f
                    : static_cast<float>(std::clamp(fpsInt,
                        static_cast<int>(edpe::FrameLimiter::kMinTargetFps),
                        static_cast<int>(edpe::FrameLimiter::kMaxTargetFps)));
                limiter.configure(cfg.gameFpsLimit);
                edpe::PerfTracker::instance().updateCachedStats();
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                cfg.save();
            }
            ImGui::SetItemTooltip("Asynchronous CPU-side limiter after Present() using a high-resolution waitable timer with zero GPU stall. Set 0 = Off. Ctrl+Click to type 0 or 10..500 FPS. When Frame Generation is active, Presented FPS scales by the FG multiplier.");

            ImGui::TextDisabled("Presets:");
            static constexpr int kFpsPresets[] = { 0, 30, 45, 60, 72, 90, 120, 144 };
            for (int i = 0; i < IM_ARRAYSIZE(kFpsPresets); ++i) {
                ImGui::SameLine();
                char btnLabel[24]{};
                if (kFpsPresets[i] == 0) {
                    std::snprintf(btnLabel, sizeof(btnLabel), "Off##FpsLimit");
                } else {
                    std::snprintf(btnLabel, sizeof(btnLabel), "%d##FpsLimit", kFpsPresets[i]);
                }
                if (ImGui::SmallButton(btnLabel)) {
                    cfg.gameFpsLimit = static_cast<float>(kFpsPresets[i]);
                    limiter.configure(cfg.gameFpsLimit);
                    cfg.save();
                    edpe::PerfTracker::instance().updateCachedStats();
                }
            }

            if (cfg.gameFpsLimit > 0.0f) {
                const auto stats = limiter.getStats();
                if (stats.lastFrameOverrun) {
                    ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.2f, 1.0f),
                        "Active: %.1f Game FPS | Below target (GPU/CPU bound)",
                        stats.targetFps);
                } else {
                    ImGui::TextColored(ImVec4(0.35f, 0.95f, 0.45f, 1.0f),
                        "Active: %.1f Game FPS (%.2f ms) | Wait: %.2f ms | %s Timer",
                        stats.targetFps,
                        stats.targetFrameTimeMs,
                        stats.lastWaitMs,
                        stats.highResTimer ? "High-Res" : "Standard");
                }
                const auto fgNow = edpe::FgRuntime::instance().telemetry();
                if (fgNow.active && !fgNow.pausedForMenu && fgNow.generatedFramesThisCycle > 0) {
                    const uint32_t mult = (fgNow.presentedFramesThisCycle > 0)
                                              ? fgNow.presentedFramesThisCycle
                                              : (1u + fgNow.generatedFramesThisCycle);
                    ImGui::TextDisabled("Target Presented (+FG x%u): ~%.1f FPS",
                        mult, stats.targetFps * static_cast<float>(mult));
                }
            } else {
                TextDisabledWrapped("Off: game submits frames uncapped (subject to VSync / FG / driver caps).");
            }
        }

        if (ImGui::CollapsingHeader("HUD Tonemapping Tuning")) {
            auto tuning = edpe::UiLayer::instance().getTonemapTuning();
            bool changed = false;
            changed |= ImGui::SliderFloat("UI Brightness", &tuning.uiBrightness, 0.50f, 1.50f, "%.2f");
            changed |= ImGui::SliderFloat("UI Contrast (Gamma)", &tuning.uiGamma, 0.60f, 1.60f, "%.2f");
            changed |= ImGui::SliderFloat("Backdrop Brightness", &tuning.bgBrightness, 0.20f, 1.50f, "%.2f");
            changed |= ImGui::SliderFloat("Backdrop Contrast (Gamma)", &tuning.bgGamma, 0.50f, 2.00f, "%.2f");
            changed |= ImGui::SliderFloat("Backdrop Atten Gamma", &tuning.bgAttenGamma, 0.10f, 3.00f, "%.2f");
            if (ImGui::Button("Reset HUD Tonemap Defaults")) {
                tuning = edpe::UiLayer::TonemapTuning{};
                changed = true;
            }
            if (changed) {
                edpe::UiLayer::instance().setTonemapTuning(tuning);
            }
        }

        // Dev Mode Collapsible Sections (Collapsed by default)
        if (cfg.devMode) {
            // Section 1: Reconstruction Screenshot Comparison
            if (ImGui::CollapsingHeader("Reconstruction Screenshot Comparison")) {
                const bool can_compare = backend_active && upscaler.isReconstructionActive();
                const bool compare_running = ContextCensusIsComparisonCapturePending();
                if (!can_compare || compare_running) ImGui::BeginDisabled();
                if (ImGui::Button("Capture All Upscaling Backends")) {
                    ContextCensusRequestComparisonCapture();
                }
                if (ImGui::Checkbox("Include Performance HUD in comparison images", &cfg.captureOverlayInComparison)) {
                    cfg.save();
                }
                if (!can_compare || compare_running) ImGui::EndDisabled();
                if (!can_compare) {
                    ImGui::TextDisabled("Enable DLSS, DLAA, FSR or TAA to capture comparison");
                } else if (compare_running) {
                    ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.2f, 1.0f), "%ls", ContextCensusComparisonProgress()[0] ?
                        ContextCensusComparisonProgress() : L"Comparison capture starting...");
                } else if (ui.last_comparison_saved[0] != L'\0') {
                    ImGui::TextColored(ImVec4(0.2f, 1.0f, 0.2f, 1.0f), "%ls", ui.last_comparison_saved);
                }

                ImGui::Separator();
                const bool sequence_available = ContextCensusBindSequenceAvailable();
                if (!sequence_available) ImGui::BeginDisabled();
                if (ImGui::Button("Capture DSV bind order (one frame)")) ContextCensusRequestBindSequence();
                if (!sequence_available) ImGui::EndDisabled();
                if (!sequence_available) ImGui::TextDisabled("Waiting for DSV observer or capture completion");
                ImGui::InputInt("Depth candidate index", &ui.depth_candidate);
                const bool depth_available = ui.depth_candidate >= 0 &&
                    ContextCensusDepthSnapshotAvailable(static_cast<unsigned>(ui.depth_candidate));
                if (!depth_available) ImGui::BeginDisabled();
                if (ImGui::Button("Capture depth candidate (one frame)"))
                    ContextCensusRequestDepthSnapshot(static_cast<unsigned>(ui.depth_candidate));
                if (!depth_available) ImGui::EndDisabled();
                if (!depth_available) ImGui::TextDisabled("Choose a bound R32G8X24/R24G8 single-sample DSV, or wait");
                const int scene_candidate = ContextCensusSceneDepthCandidate();
                if (scene_candidate < 0) ImGui::BeginDisabled();
                if (ImGui::Button("Capture scene candidate (experimental)")) {
                    ui.depth_candidate = scene_candidate;
                    ContextCensusRequestDepthSnapshot(static_cast<unsigned>(scene_candidate));
                }
                if (ImGui::Button("Capture adjacent camera frames (experimental)"))
                    ContextCensusRequestCameraPair(static_cast<unsigned>(scene_candidate));
                if (ImGui::Button("Capture motion candidate (experimental)") &&
                    ContextCensusRequestMotionPair(static_cast<unsigned>(scene_candidate))) {
                    releaseMotionSnapshot();
    releaseHudSnapshot();
                    releaseColorSnapshot();
                    releaseEarlyColorSnapshot();
                }
                if (scene_candidate < 0) ImGui::EndDisabled();
                if (scene_candidate < 0) ImGui::TextDisabled("No unique recent scene MRT/HDR signature; use manual index");
                if (ui.depth_srv) {
                    ImGui::Text("Depth snapshot: DSV #%d (%ux%u)",
                        ui.depth_snapshot_index, ui.depth_width, ui.depth_height);
                    if (!ui.depth_window_open && ImGui::Button("Show depth snapshot")) ui.depth_window_open = true;
                }
                if (ui.color_srv) {
                    ImGui::Text("Scene color candidate: DSV #%d (%ux%u)",
                        ui.color_snapshot_index, ui.color_width, ui.color_height);
                    if (!ui.color_window_open && ImGui::Button("Show scene color snapshot")) ui.color_window_open = true;
                }
                if (ui.early_color_srv) {
                    ImGui::Text("Emissive (Early HDR) candidate: %ux%u", ui.early_color_width,
                        ui.early_color_height);
                    if (!ui.early_color_window_open && ImGui::Button("Show emissive / glow snapshot"))
                        ui.early_color_window_open = true;
                }
                if (ui.motion_srv) {
                    ImGui::Text("Motion candidate: %ux%u, current to previous pixels",
                        ui.motion_width, ui.motion_height);
                    if (!ui.motion_window_open && ImGui::Button("Show motion snapshot"))
                        ui.motion_window_open = true;
                }
                if (ui.hud_srv) {
                    ImGui::Text("Cockpit HUD mask candidate: %ux%u",
                        ui.hud_width, ui.hud_height);
                    if (!ui.hud_window_open && ImGui::Button("Show HUD snapshot"))
                        ui.hud_window_open = true;
                }
            }

            // Section 1b: TAAv2 Tuning & Debug
            if (ImGui::CollapsingHeader("TAAv2 Tuning & Debug")) {
                bool taaChanged = false;
                bool taaSaveNow = false;
                taaChanged |= ImGui::SliderFloat("Min Alpha", &cfg.taaMinAlpha, 0.01f, 0.25f, "%.3f");
                if (ImGui::IsItemDeactivatedAfterEdit()) taaSaveNow = true;
                taaChanged |= ImGui::SliderFloat("Max Alpha", &cfg.taaMaxAlpha, 0.05f, 0.60f, "%.2f");
                if (ImGui::IsItemDeactivatedAfterEdit()) taaSaveNow = true;
                taaChanged |= ImGui::SliderFloat("Base Gamma", &cfg.taaBaseGamma, 0.50f, 2.50f, "%.2f");
                if (ImGui::IsItemDeactivatedAfterEdit()) taaSaveNow = true;
                taaChanged |= ImGui::SliderFloat("Lock Max Gamma", &cfg.taaLockMaxGamma, 1.00f, 3.50f, "%.2f");
                if (ImGui::IsItemDeactivatedAfterEdit()) taaSaveNow = true;
                taaChanged |= ImGui::SliderFloat("RCAS Sharpness", &cfg.taaRcasSharpness, 0.0f, 1.0f, "%.2f");
                if (ImGui::IsItemDeactivatedAfterEdit()) taaSaveNow = true;

                if (ImGui::Checkbox("Force 16x Anisotropic Filtering (TAA)", &cfg.taaForceAniso16x)) {
                    taaChanged = true;
                    taaSaveNow = true;
                }
                const char* taaDebugItems[] = {
                    "0: Off",
                    "1: Disocclusion",
                    "2: ThinFeatureLock",
                    "3: LumaInstability",
                    "4: SampleCount"
                };
                if (ImGui::Combo("TAA Debug View", &cfg.taaDebugView, taaDebugItems, IM_ARRAYSIZE(taaDebugItems))) {
                    taaChanged = true;
                    taaSaveNow = true;
                }
                if (ImGui::Button("Reset TAAv2 Defaults")) {
                    cfg.taaMinAlpha = 0.045f;
                    cfg.taaMaxAlpha = 0.25f;
                    cfg.taaBaseGamma = 1.25f;
                    cfg.taaLockMaxGamma = 2.25f;
                    cfg.taaRcasSharpness = 0.30f;
                    cfg.taaForceAniso16x = true;
                    cfg.taaDebugView = 0;
                    taaChanged = true;
                    taaSaveNow = true;
                }
                if (taaChanged) {
                    cfg.taaMinAlpha = std::clamp(cfg.taaMinAlpha, 0.01f, 0.25f);
                    cfg.taaMaxAlpha = std::clamp(cfg.taaMaxAlpha, cfg.taaMinAlpha, 0.60f);
                    cfg.taaBaseGamma = std::clamp(cfg.taaBaseGamma, 0.50f, 2.50f);
                    cfg.taaLockMaxGamma = std::clamp(cfg.taaLockMaxGamma, cfg.taaBaseGamma, 3.50f);
                    cfg.taaRcasSharpness = std::clamp(cfg.taaRcasSharpness, 0.0f, 1.0f);
                    cfg.taaDebugView = std::clamp(cfg.taaDebugView, 0, 4);
                    ContextCensusApplyTaaSettings();
                }
                if (taaSaveNow) {
                    cfg.save();
                }
            }

            // Section 2: Jitter & Motion Tuning (DLAA Stability)
            if (ImGui::CollapsingHeader("Jitter & Motion Tuning (DLAA Stability)")) {
                bool jitter_enabled = ContextCensusGetJitterEnabled();
                if (ImGui::Checkbox("Enable Projection Jitter (Halton 2,3)", &jitter_enabled)) {
                    ContextCensusSetJitterEnabled(jitter_enabled);
                    edpe::Config::instance().jitterEnabled = jitter_enabled;
                    edpe::Config::instance().save();
                }
                bool jitter_override = ContextCensusGetJitterTestOverride();
                if (ImGui::Checkbox("Force Jitter test override (subpixel vibration test)", &jitter_override)) {
                    ContextCensusSetJitterTestOverride(jitter_override);
                }

                bool j_inv_x = ContextCensusGetJitterInvertX();
                if (ImGui::Checkbox("Invert Jitter X (pass -JitterX to DLSS)", &j_inv_x)) {
                    ContextCensusSetJitterInvertX(j_inv_x);
                    edpe::Config::instance().save();
                }
                ImGui::SameLine();
                bool j_inv_y = ContextCensusGetJitterInvertY();
                if (ImGui::Checkbox("Invert Jitter Y (pass -JitterY to DLSS)", &j_inv_y)) {
                    ContextCensusSetJitterInvertY(j_inv_y);
                    edpe::Config::instance().save();
                }

                bool j_swap = ContextCensusGetJitterSwapXY();
                if (ImGui::Checkbox("Swap Jitter X/Y", &j_swap)) {
                    ContextCensusSetJitterSwapXY(j_swap);
                    edpe::Config::instance().save();
                }

                float j_scale = ContextCensusGetJitterScale();
                if (ImGui::SliderFloat("Jitter Scale", &j_scale, 0.0f, 2.0f, "%.2f")) {
                    ContextCensusSetJitterScale(j_scale);
                }
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    edpe::Config::instance().save();
                }
                ImGui::SetItemTooltip("1.0 = standard, 0.0 = disable");

                int j_phases = static_cast<int>(ContextCensusGetJitterPhaseCount());
                if (ImGui::SliderInt("Jitter Phase Cycle", &j_phases, 0, 128)) {
                    ContextCensusSetJitterPhaseCount(static_cast<unsigned>(j_phases));
                }
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    edpe::Config::instance().save();
                }
                ImGui::SetItemTooltip("Base Halton (2,3) cycle (effective phases = clamp(max(base, ceil(8*scale^2)), 8, max(64, min))). AMD FSR automatically uses ffxFsr3UpscalerGetJitterPhaseCount (8*scale^2) to match FSR 3.1.2's internal sequence length.");
                ImGui::TextDisabled("Active jitter cycle: %u phases", ContextCensusGetActiveJitterPhaseCount());

                const char* jitter_mode_items[] = { "Auto (Upstream -> D3D11)", "D3D11 CB Only", "Upstream Cobra Hook" };
                int j_mode = ContextCensusGetJitterMode();
                if (ImGui::Combo("Jitter Route", &j_mode, jitter_mode_items, 3)) {
                    ContextCensusSetJitterMode(j_mode);
                    edpe::Config::instance().jitterMode = j_mode;
                    edpe::Config::instance().save();
                }
                unsigned long long auditChecked = 0, auditMismatched = 0;
                float auditErrNdc = 0.0f;
                ContextCensusGetPhaseAuditStats(&auditChecked, &auditMismatched, &auditErrNdc);
                ImGui::TextDisabled("Active route: %s | Phase audit: %llu checked, %llu mismatched (err=%.2e)",
                    ContextCensusGetActiveJitterRouteName(), auditChecked, auditMismatched, auditErrNdc);

                ImGui::Separator();
                ImGui::Text("Jitter Telemetry (jitter.log)");
                auto& jlogger = edpe::JitterLogger::instance();
                bool jlog_enabled = jlogger.isLoggingEnabled();
                if (ImGui::Checkbox("Enable jitter.log Recording", &jlog_enabled)) {
                    cfg.jitterLogEnabled = jlog_enabled;
                    jlogger.setLoggingEnabled(jlog_enabled);
                    cfg.save();
                }
                ImGui::SetItemTooltip("Records subpixel jitter and camera telemetry to jitter.log in the game directory.");

                int jlog_interval = static_cast<int>(jlogger.getSampleInterval());
                if (ImGui::SliderInt("Log Every N Frames", &jlog_interval, 1, 120, "%d frames")) {
                    const uint32_t clamped_interval = static_cast<uint32_t>(std::clamp(jlog_interval, 1, 600));
                    cfg.jitterLogInterval = clamped_interval;
                    jlogger.setSampleInterval(clamped_interval);
                }
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    cfg.save();
                }
                ImGui::SetItemTooltip("Higher values reduce telemetry overhead (e.g. 10 = log every 10th frame; scene cuts are always logged).");

                ImGui::TextDisabled("Presets:");
                ImGui::SameLine();
                const int presets[] = { 1, 5, 10, 30, 60 };
                for (int i = 0; i < 5; ++i) {
                    if (i > 0) ImGui::SameLine();
                    char label[16];
                    std::snprintf(label, sizeof(label), "%df", presets[i]);
                    if (ImGui::SmallButton(label)) {
                        cfg.jitterLogInterval = static_cast<unsigned>(presets[i]);
                        jlogger.setSampleInterval(cfg.jitterLogInterval);
                        cfg.save();
                    }
                }

                int jlog_flush_ms = static_cast<int>(jlogger.getFlushIntervalMs());
                if (ImGui::SliderInt("Disk Flush Interval", &jlog_flush_ms, 250, 5000, "%d ms")) {
                    const uint32_t clamped_flush = static_cast<uint32_t>(std::clamp(jlog_flush_ms, 100, 10000));
                    cfg.jitterLogFlushMs = clamped_flush;
                    jlogger.setFlushIntervalMs(clamped_flush);
                }
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    cfg.save();
                }
                ImGui::SetItemTooltip("How often the background writer flushes buffered telemetry rows to disk.");

                ImGui::TextDisabled("Rows written: %u", jlogger.getWrittenRowCount());
                ImGui::SameLine();
                if (ImGui::SmallButton("Flush Now")) {
                    jlogger.flush();
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("Clear jitter.log")) {
                    jlogger.clearFile();
                }
            }

            // Section 3: Motion Vectors Tuning
            if (ImGui::CollapsingHeader("Motion Vectors Tuning")) {
                bool zero_mv = ContextCensusGetZeroMotion();
                if (ImGui::Checkbox("Zero Motion Vectors (Force stationary 0,0)", &zero_mv)) {
                    ContextCensusSetZeroMotion(zero_mv);
                    edpe::Config::instance().save();
                }
                bool m_inv_x = ContextCensusGetMotionInvertX();
                if (ImGui::Checkbox("Invert Motion X", &m_inv_x)) {
                    ContextCensusSetMotionInvertX(m_inv_x);
                    edpe::Config::instance().save();
                }
                ImGui::SameLine();
                bool m_inv_y = ContextCensusGetMotionInvertY();
                if (ImGui::Checkbox("Invert Motion Y", &m_inv_y)) {
                    ContextCensusSetMotionInvertY(m_inv_y);
                    edpe::Config::instance().save();
                }
                float m_scale = ContextCensusGetMotionScale();
                if (ImGui::SliderFloat("Motion Scale", &m_scale, 0.0f, 2.0f, "%.2f")) {
                    ContextCensusSetMotionScale(m_scale);
                }
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    edpe::Config::instance().save();
                }

                ImGui::Separator();
                bool rflow_en = ContextCensusGetResidualFlowEnabled();
                if (ImGui::Checkbox("Residual Optical Flow (Unvectored Objects)", &rflow_en)) {
                    ContextCensusSetResidualFlowEnabled(rflow_en);
                    edpe::Config::instance().save();
                }
                bool rtv3_en = ContextCensusGetEmissiveReactiveEnabled();
                if (ImGui::Checkbox("RTV3 Emissive Reactive Mask (Thrusters/Lasers)", &rtv3_en)) {
                    ContextCensusSetEmissiveReactiveEnabled(rtv3_en);
                    edpe::Config::instance().save();
                }
                if (!rtv3_en) ImGui::BeginDisabled();
                float rtv3_scale = ContextCensusGetEmissiveReactiveScale();
                if (ImGui::SliderFloat("Emissive Reactive Strength", &rtv3_scale, 0.0f, 1.0f, "%.2f")) {
                    ContextCensusSetEmissiveReactiveScale(rtv3_scale);
                }
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    edpe::Config::instance().save();
                }
                if (!rtv3_en) ImGui::EndDisabled();

                bool flowRan = false;
                bool rtv3Active = false;
                uint32_t celCount = 0;
                ContextCensusGetMotionEnhancementStatus(&flowRan, &rtv3Active, &celCount);
                if (edpe::Profiler::instance().isEnabled()) {
                    const float flowMs = edpe::Profiler::instance().getGpuAvgMs(edpe::GpuProfileZone::ResidualFlow);
                    ImGui::TextDisabled("Active: Flow=%s (%.3f ms) | RTV3=%s | Celestial=%u",
                        flowRan ? "ON" : "OFF", flowMs, rtv3Active ? "ON" : "OFF", celCount);
                } else {
                    ImGui::TextDisabled("Active: Flow=%s | RTV3=%s | Celestial=%u",
                        flowRan ? "ON" : "OFF", rtv3Active ? "ON" : "OFF", celCount);
                }

                if (ImGui::Button("Save Tuning to edpe.ini")) {
                    edpe::Config::instance().save();
                }
                ImGui::SameLine();
                ImGui::TextDisabled("(Settings auto-saved)");
            }

        } // if (cfg.devMode)

        auto& rdoc = edpe::RenderDocBridge::instance();
        rdoc.refresh();
        if (rdoc.isAvailable() || rdoc.isVulkanLayerActive() || cfg.devMode) {
            if (ImGui::CollapsingHeader("RenderDoc")) {
                if (rdoc.isAvailable()) {
                    ImGui::TextColored(ImVec4(0.35f, 1.0f, 0.45f, 1.0f),
                        "RenderDoc attached (API v%d.%d.%d)",
                        rdoc.apiMajor(), rdoc.apiMinor(), rdoc.apiPatch());
                    const uint32_t captureCount = rdoc.getNumCaptures();
                    ImGui::Text("Captures: %u | Target Control: %s%s",
                        captureCount,
                        rdoc.isTargetControlConnected() ? "Connected" : "Standby",
                        rdoc.isFrameCapturing() ? " | CAPTURING" : "");
                    if (ImGui::Button("Capture Next Frame")) {
                        rdoc.triggerCapture(1);
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Capture 3 Frames")) {
                        rdoc.triggerCapture(3);
                    }
                    ImGui::SameLine();
                    if (ImGui::Button(rdoc.isTargetControlConnected() ? "Show Replay UI" : "Launch Replay UI")) {
                        rdoc.launchOrShowReplayUI();
                    }
                    bool rdocAnnotations = cfg.renderDocAnnotations;
                    if (ImGui::Checkbox("GPU Debug Annotations & Resource Names", &rdocAnnotations)) {
                        cfg.renderDocAnnotations = rdocAnnotations;
                        rdoc.setAnnotationsEnabled(rdocAnnotations);
                        cfg.save();
                    }
                    bool rdocOverlay = rdoc.isOverlayVisible();
                    if (ImGui::Checkbox("Show RenderDoc Corner Overlay", &rdocOverlay)) {
                        rdoc.setOverlayVisible(rdocOverlay);
                    }
                    if (captureCount > 0) {
                        std::string lastPath;
                        if (rdoc.getCapturePath(captureCount - 1, lastPath) && !lastPath.empty()) {
                            ImGui::TextDisabled("Last capture: %s", lastPath.c_str());
                        }
                    }
                } else if (rdoc.isVulkanLayerActive()) {
                    ImGui::TextColored(ImVec4(0.35f, 1.0f, 0.45f, 1.0f),
                        "RenderDoc / Vulkan Markers Active (Wine/Proton layer)");
                    bool rdocAnnotations = cfg.renderDocAnnotations;
                    if (ImGui::Checkbox("GPU Debug Annotations & Resource Names", &rdocAnnotations)) {
                        cfg.renderDocAnnotations = rdocAnnotations;
                        rdoc.setAnnotationsEnabled(rdocAnnotations);
                        cfg.save();
                    }
                    ImGui::TextWrapped("Capture via host RenderDoc hotkey (F12/PrintScreen) with DXVK_DEBUG=markers.");
                } else {
                    ImGui::TextDisabled("RenderDoc: Not attached (launch via RenderDoc or ENABLE_VULKAN_RENDERDOC_CAPTURE=1)");
                    bool forceAnn = cfg.renderDocForceAnnotations;
                    if (ImGui::Checkbox("Force GPU Debug Annotations (Proton / PIX / Vulkan)", &forceAnn)) {
                        cfg.renderDocForceAnnotations = forceAnn;
                        rdoc.setForceAnnotations(forceAnn);
                        cfg.save();
                    }
                }
            }
        }

        if (ImGui::CollapsingHeader("Debug View")) {
            const auto fgTelemetry = edpe::FgRuntime::instance().telemetry();
            const edpe::FrameGenerationBackend fgBackendForDebug =
                (fgTelemetry.activeBackend != edpe::FrameGenerationBackend::Off)
                    ? fgTelemetry.activeBackend
                    : fgTelemetry.configuredBackend;
            const char* fg_debug_label = "FG Debug View (DEV)";
            if (fgBackendForDebug == edpe::FrameGenerationBackend::AmdFsrFg) {
                fg_debug_label = "FSR FG Debug View (DEV)";
            } else if (fgBackendForDebug == edpe::FrameGenerationBackend::NvidiaDlssG) {
                fg_debug_label = "DLSS-G Debug View (DEV)";
            }
            const char* debug_view_items_dev[] = {
                "None",
                "Subpixel Jitter",
                "Motion Class (DEV)",
                fg_debug_label,
                "Feet pictures" // will not be implemented, you can check thoose in google
            };
            const char* debug_view_items_user[] = {
                "None",
                "Subpixel Jitter",
                "Feet pictures" // will not be implemented, you can check thoose in google
            };
            int current_debug_view = 0;
            if (ContextCensusGetJitterDebugView()) current_debug_view = 1;
            else if (cfg.devMode && ContextCensusGetMotionClassDebugView()) current_debug_view = 2;
            else if (cfg.devMode && edpe::FgRuntime::instance().fgDebugView()) current_debug_view = 3;

            const char* const* items = cfg.devMode ? debug_view_items_dev : debug_view_items_user;
            const int item_count = cfg.devMode ? IM_ARRAYSIZE(debug_view_items_dev) : IM_ARRAYSIZE(debug_view_items_user);
            if (ImGui::Combo("Debug view", &current_debug_view, items, item_count)) {
                const bool enable_jitter_debug = (current_debug_view == 1);
                const bool enable_mc_debug = cfg.devMode && (current_debug_view == 2);
                const bool enable_fg_debug = cfg.devMode && (current_debug_view == 3);
                ContextCensusSetHudDebugView(false);
                ContextCensusSetJitterDebugView(enable_jitter_debug);
                ContextCensusSetMotionClassDebugView(enable_mc_debug);
                edpe::FgRuntime::instance().setFgDebugView(enable_fg_debug);
            }
            if (cfg.devMode && edpe::FgRuntime::instance().fgDebugView()) {
                if (fgBackendForDebug == edpe::FrameGenerationBackend::NvidiaDlssG) {
                    TextDisabledWrapped("Displays NVIDIA DLSS-G debug view (eShowOnlyInterpolatedFrame: presents only AI-interpolated frames to isolate Frame Generation artifacts).");
                } else if (fgBackendForDebug == edpe::FrameGenerationBackend::AmdFsrFg) {
                    TextDisabledWrapped("Displays AMD FSR Frame Generation internal 4-quadrant debug view (Dilated Game MVs, Optical Flow, Disocclusion/Inpainting Mask, Interpolated Output).");
                } else {
                    TextDisabledWrapped("FG Debug View is selected, but Frame Generation is Off. Enable AMD FSR FG or NVIDIA DLSS-G to display its debug view.");
                }
            } else if (cfg.devMode && ContextCensusGetMotionClassDebugView()) {
                TextDisabledWrapped("Color-codes MotionPass OutClass: Sky (blue), World (green), CockpitStatic (amber), Disoccluded (red), Weapon (cyan), Celestial (violet), OffscreenFG (magenta), Reset (white).");
                uint32_t counts[8]{};
                uint32_t total = 0;
                if (ContextCensusGetMotionClassStats(counts, &total) && total > 0) {
                    static const char* const kClassNames[8] = {
                        "Sky", "World", "CockpitStatic", "Disoccluded",
                        "Weapon", "Celestial", "OffscreenFG", "Reset"
                    };
                    const float inv = 100.0f / static_cast<float>(total);
                    for (int i = 0; i < 8; ++i) {
                        ImGui::Text("%s: %.1f%% (%u)", kClassNames[i], counts[i] * inv, counts[i]);
                    }
                    const uint32_t refusals = counts[2] + counts[3] + counts[7];
                    ImGui::TextDisabled("Refusals (CockpitStatic+Disoccluded+Reset): %.1f%%", refusals * inv);
                }
            } else {
                TextDisabledWrapped("Dims and desaturates the game view while highlighting subpixel jitter pixels in green.");
            }
        }

        if (ImGui::CollapsingHeader("Loading Screen Dancer")) {
            auto& dancer = edpe::LoadingMeshReplacer::instance();
            bool dancerEnabled = cfg.loadingScreenDancer;
            if (ImGui::Checkbox("Enable Gangnam Style Loading Character", &dancerEnabled)) {
                cfg.loadingScreenDancer = dancerEnabled;
                dancer.setEnabled(dancerEnabled);
                cfg.save();
            }
            bool dancerSpin = cfg.loadingScreenDancerSpin;
            if (ImGui::Checkbox("Keep Native Turntable Spin", &dancerSpin)) {
                cfg.loadingScreenDancerSpin = dancerSpin;
                dancer.setUseGameSpin(dancerSpin);
                cfg.save();
            }
            bool allHolo = cfg.loadingScreenDancerAllHolograms;
            if (ImGui::Checkbox("Replace All Holograms (Ships / Suits)", &allHolo)) {
                cfg.loadingScreenDancerAllHolograms = allHolo;
                dancer.setReplaceAllHolograms(allHolo);
                cfg.save();
            }
            float speed = cfg.loadingScreenDancerSpeed;
            if (ImGui::SliderFloat("Animation Speed", &speed, 0.25f, 2.50f, "%.2fx")) {
                cfg.loadingScreenDancerSpeed = speed;
                dancer.setAnimSpeed(speed);
                cfg.save();
            }
            ImGui::TextDisabled("Replaced draws: %llu (asset: %s)",
                static_cast<unsigned long long>(dancer.replacedDrawCount()),
                dancer.isAssetReady() ? "loaded" : "idle");
        }

        ImGui::Spacing();

        ImGui::Separator();

        static const char* const s_devBinds[] = {
            "F5: menu", "F7: perf HUD"
        };
        static const char* const s_userBinds[] = {
            "F5: menu", "F7: perf HUD"
        };

        const char* const* binds = cfg.devMode ? s_devBinds : s_userBinds;
        const int bindCount = cfg.devMode ? IM_ARRAYSIZE(s_devBinds) : IM_ARRAYSIZE(s_userBinds);
        const float sepWidth = ImGui::CalcTextSize(" | ").x;

        for (int i = 0; i < bindCount; ++i) {
            const float itemWidth = ImGui::CalcTextSize(binds[i]).x;
            if (i > 0) {
                const float lastRight = ImGui::GetItemRectMax().x;
                const float windowRight = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
                const float remaining = windowRight - lastRight;

                if (remaining >= (sepWidth + itemWidth)) {
                    ImGui::SameLine(0.0f, 0.0f);
                    ImGui::TextDisabled(" | ");
                    ImGui::SameLine(0.0f, 0.0f);
                }
            }
            ImGui::TextUnformatted(binds[i]);
        }

        ImGui::TextDisabled("(Settings auto-saved)");
        ImGui::SameLine();

        const char* authorLabel = "by FILISPEEN";
        const char* authorUrl = "https://github.com/filispeen";
        const float authorWidth = ImGui::CalcTextSize(authorLabel).x;
        if (ImGui::GetContentRegionAvail().x > authorWidth + 8.0f) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - authorWidth);
        }
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.40f, 0.75f, 1.0f, 1.0f));
        ImGui::TextUnformatted(authorLabel);
        ImGui::PopStyleColor();

        if (ImGui::IsItemHovered()) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            const ImVec2 pMin = ImGui::GetItemRectMin();
            const ImVec2 pMax = ImGui::GetItemRectMax();
            ImGui::GetWindowDrawList()->AddLine(ImVec2(pMin.x, pMax.y), ImVec2(pMax.x, pMax.y), IM_COL32(100, 190, 255, 255));
            ImGui::SetTooltip("Open %s", authorUrl);
        }
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
            ShellExecuteA(nullptr, "open", authorUrl, nullptr, nullptr, SW_SHOWNORMAL);
        }

        static bool s_is_interacting_menu = false;
        if ((ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows) || ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) &&
            ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            s_is_interacting_menu = true;
        }

        if (s_is_interacting_menu && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
            const ImVec2 curPos = ImGui::GetWindowPos();
            bool changed = false;

            if (std::fabs(curPos.x - cfg.menuPosX) > 1.0f || std::fabs(curPos.y - cfg.menuPosY) > 1.0f) {
                cfg.menuPosX = curPos.x;
                cfg.menuPosY = curPos.y;
                changed = true;
            }

            if (changed) {
                cfg.save();
            }
            s_is_interacting_menu = false;
        }


        ImGui::End();
        if (!window_open) {
            menu_visible.store(false);
            io.ClearInputKeys();
            io.ClearInputMouse();
            edpe::restoreCursorAfterMenu(ui.window);
        }

        if (ui.depth_srv && ui.depth_window_open) {
            placeSnapshotWindow(0, 0);
            if (ImGui::Begin("EDPE Depth Snapshot", &ui.depth_window_open)) {
                const ImVec2 avail = ImGui::GetContentRegionAvail();
                const ImVec2 imgSize(std::max(avail.x, 64.0f), std::max(avail.y - 28.0f, 64.0f));
                if (ui.depth_contrast && ui.depth_contrast_shader) {
                    ImGui::GetWindowDrawList()->AddCallback(bindDepthContrastShader, nullptr);
                }
                ImGui::Image(reinterpret_cast<ImTextureID>(ui.depth_srv), imgSize);
                if (ui.depth_contrast && ui.depth_contrast_shader) {
                    ImGui::GetWindowDrawList()->AddCallback(ImDrawCallback_ResetRenderState, nullptr);
                }
                if (!ui.depth_image_logged) {
                    EdpeLog(L"EDPE: depth snapshot image submitted to ImGui");
                    ui.depth_image_logged = true;
                }
                ImGui::Checkbox("Contrast preview", &ui.depth_contrast);
            }
            ImGui::End();
        }
        if (ui.color_srv && ui.color_window_open) {
            placeSnapshotWindow(1, 0);
            if (ImGui::Begin("EDPE Scene Color Snapshot", &ui.color_window_open)) {
                const ImVec2 avail = ImGui::GetContentRegionAvail();
                const ImVec2 imgSize(std::max(avail.x, 64.0f), std::max(avail.y, 64.0f));
                ImGui::Image(reinterpret_cast<ImTextureID>(ui.color_srv), imgSize);
                if (!ui.color_image_logged) {
                    EdpeLog(L"EDPE: scene color snapshot image submitted to ImGui");
                    ui.color_image_logged = true;
                }
            }
            ImGui::End();
        }
        if (ui.early_color_srv && ui.early_color_window_open) {
            placeSnapshotWindow(2, 0);
            if (ImGui::Begin("EDPE Emissive Snapshot", &ui.early_color_window_open)) {
                const ImVec2 avail = ImGui::GetContentRegionAvail();
                const ImVec2 imgSize(std::max(avail.x, 64.0f), std::max(avail.y, 64.0f));
                ImGui::Image(reinterpret_cast<ImTextureID>(ui.early_color_srv), imgSize);
            }
            ImGui::End();
        }
        if (ui.motion_srv && ui.motion_window_open) {
            placeSnapshotWindow(0, 1);
            if (ImGui::Begin("EDPE Motion Snapshot", &ui.motion_window_open)) {
                const ImVec2 avail = ImGui::GetContentRegionAvail();
                const ImVec2 imgSize(std::max(avail.x, 64.0f), std::max(avail.y, 64.0f));
                if (ui.motion_preview_shader) {
                    ImGui::GetWindowDrawList()->AddCallback(bindMotionPreviewShader, nullptr);
                }
                ImGui::Image(reinterpret_cast<ImTextureID>(ui.motion_srv), imgSize);
                if (ui.motion_preview_shader) {
                    ImGui::GetWindowDrawList()->AddCallback(ImDrawCallback_ResetRenderState, nullptr);
                }
            }
            ImGui::End();
        }
        if (ui.hud_srv && ui.hud_window_open) {
            placeSnapshotWindow(1, 1);
            if (ImGui::Begin("EDPE HUD Snapshot", &ui.hud_window_open)) {
                const ImVec2 avail = ImGui::GetContentRegionAvail();
                const ImVec2 imgSize(std::max(avail.x, 64.0f), std::max(avail.y, 64.0f));
                ImGui::Image(reinterpret_cast<ImTextureID>(ui.hud_srv), imgSize);
                if (!ui.hud_image_logged) {
                    EdpeLog(L"EDPE: HUD snapshot image submitted to ImGui");
                    ui.hud_image_logged = true;
                }
            }
            ImGui::End();
        }
    } // if (draw_menu)


    ImGui::Render();

    ID3D11RenderTargetView* previous_rtv = nullptr;
    ID3D11DepthStencilView* previous_dsv = nullptr;
    ui.context->OMGetRenderTargets(1, &previous_rtv, &previous_dsv);

    ID3D11Texture2D* copy_tex = ContextCensusGetBackbufferCopyTexture();
    ui.context->OMSetRenderTargets(1, &ui.backbuffer_rtv, nullptr);
    {
        edpe::ScopedRenderDocEvent rdocImGuiEvent(ui.context, L"EDPE: ImGuiOverlay");
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    }
    flushOverlayCaptures(true);

    ui.context->OMSetRenderTargets(1, &previous_rtv, previous_dsv);
    if (previous_rtv) previous_rtv->Release();
    if (previous_dsv) previous_dsv->Release();
    ui.snapshot_ready = false;
    ImGui::SetCurrentContext(previous);
}

void UiOnResize(IDXGISwapChain* swap_chain) {
    if (ui.swap_chain == swap_chain) {
        EdpeLog(L"EDPE: releasing overlay backbuffer for resize");
        releaseBackbuffer();
    }
}

void UiOnRelease(IUnknown* object) {
    if (ui.swap_chain == object) {
        EdpeLog(L"EDPE: swap chain destroyed; shutting overlay down");
        shutdownUi();
    }
}

bool UiMenuVisible() { return menu_visible.load(); }

void UiQueueComparisonItem(ID3D11DeviceContext* context, const wchar_t* name, ID3D11Texture2D* texture, const SYSTEMTIME* customTime, int backendId) {
    queueComparisonItemInternal(context, name, texture, customTime, backendId);
}

void UiQueueComparisonCapture(ID3D11DeviceContext* context, ID3D11Texture2D* beforeTex, ID3D11Texture2D* afterTex) {
    queueComparisonCaptureInternal(context, beforeTex, afterTex);
}
