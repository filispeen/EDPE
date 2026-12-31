#include "ui.h"
#ifdef EDPE_TEST_EXPORTS
#include "debug_hook.h"  // developer test module host hook (EDPE_BUILD_TEST_MODULE=ON)
#endif
#include "log.h"
#include "context_census.h"
#include "gbuffer_inputs.h"
#include "dlss_nr_ui_logic.h"
#include "nvidia_dlss_nr_backend.h"
#include "ui_layer.h"
#include "upscaler_backend.h"
#include "d3d11_flip_model.h"
#include "d3d11_proxy.h"
#include "fg_integration.h"
#include "frame_limiter.h"
#include "latency_manager.h"
#include "loading_mesh.h"
#include "max_frame_latency.h"
#include "ngx_context.h"
#include "capture_format.h"
#include "config.h"
#include "dev_mode.h"
#include "system_info.h"
#include "discord_rpc.h"
#include "update_checker.h"
#include "shader_opt.h"
#include "shadow_atlas_upgrade.h"
#include "station_opt.h"
#include "cobra_render_scale_hook.h"
#include "drs_controller.h"
#include "perf_overlay.h"
#include "input_hook.h"
#include "jitter_logger.h"
#include "jitter_view_recorder.h"
#include "renderdoc_support.h"
#include "sampler_bias_manager.h"
#include "profiler.h"
#include "ui_theme.h"
#include "ui_blur_pass.h"
#include "mod_compat.h"
#include "thread_affinity.h"


#include <d3d11_1.h>
#include "d3d_compile_flags.h"
#include <d3dcompiler.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <windows.h>
#include <shellapi.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace {
struct UiBlurCallbackState {
    edpe::UiBlurPass* pass = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11Texture2D* backbuffer = nullptr;
    ID3D11RenderTargetView* backbufferRtv = nullptr;
    float radius = 0.0f;
    D3D11_RECT rect{};
    bool hasRect = false;
};

void runUiBlurCallback(const ImDrawList* /*parentList*/, const ImDrawCmd* cmd) {
    const auto* st = cmd ? static_cast<const UiBlurCallbackState*>(cmd->UserCallbackData) : nullptr;
    if (!st || !st->pass || !st->ctx || !st->backbuffer) return;
    EvaluatingUpscalerGuard blurOwnDrawGuard;
    st->pass->executeBlur(st->ctx, st->backbuffer, st->radius,
                          st->hasRect ? &st->rect : nullptr, /*preserveState=*/false);
    if (st->backbufferRtv) {
        st->ctx->OMSetRenderTargets(1, &st->backbufferRtv, nullptr);
    }
}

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
    edpe::ui_theme::FontSet fonts{};
    edpe::UiBlurPass blur_pass{};
    int active_tab = edpe::kUiTabUpscaling; // 0=Upscaling & FPS, 1=HUD & Visuals, 2=Appearance, 4=Debug (DEV=1 only), 5=Neural Rendering
    char drawer_filter[128]{};
    int builder_scope = 0; // 0=Both, 1=Menu, 2=HUD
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
edpe::KeybindInputController s_keybind_input;

void TextDisabledWrapped(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

void TextDisabledWrappedFmt(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    ImGui::TextWrappedV(fmt, args);
    ImGui::PopStyleColor();
    va_end(args);
}

void TextColoredWrapped(const ImVec4& col, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    ImGui::PushStyleColor(ImGuiCol_Text, col);
    ImGui::TextWrappedV(fmt, args);
    ImGui::PopStyleColor();
    va_end(args);
}

void setItemTooltipAllowDisabled(const char* text) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("%s", text);
    }
}

void setItemTooltipWrappedAllowDisabled(const char* text) {
    if (text && text[0] != '\0' && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 28.0f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

bool isInputMessage(UINT message) {
    if (message >= WM_MOUSEFIRST && message <= WM_MOUSELAST) return true;
    if (message >= WM_KEYFIRST && message <= WM_KEYLAST) return true;
    return message == WM_INPUT;
}
} // namespace

bool UiProcessInput(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_KILLFOCUS || (message == WM_ACTIVATE && LOWORD(wparam) == WA_INACTIVE)) {
        s_keybind_input.onFocusLost();
        return false;
    }

    auto& cfg = edpe::Config::instance();

    if (message == WM_KEYDOWN || message == WM_SYSKEYDOWN) {
        uint8_t activeMods = edpe::queryActiveModifiers();
        if ((lparam & (1LL << 29)) != 0) {
            activeMods = static_cast<uint8_t>(activeMods | edpe::KeyMod::Alt);
        }
        const bool isRepeat = (lparam & (1LL << 30)) != 0;
        const bool isMenuVisible = menu_visible.load();
        const bool updatePopupVisible = edpe::UpdateChecker::instance().isPopupVisible();

        const auto res = s_keybind_input.handleKeyDown(
            cfg.keybinds,
            isMenuVisible,
            cfg.isDevModeEnabled(),
            static_cast<uint32_t>(wparam),
            activeMods,
            isRepeat,
            updatePopupVisible);

        if (res.configChanged) {
            cfg.save();
        }

        if (res.triggeredAction.has_value()) {
            switch (*res.triggeredAction) {
            case edpe::KeybindAction::ToggleMenu: {
                const bool new_visible = !menu_visible.load();
                menu_visible.store(new_visible);
                if (new_visible) {
                    edpe::releaseCursorForMenu();
                } else {
                    s_keybind_input.onMenuClosed();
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
                break;
            }
            case edpe::KeybindAction::TogglePerfHud: {
                cfg.showPerfOverlay = !cfg.showPerfOverlay;
                cfg.save();
                const std::wstring keyLabel = edpe::formatKeybindW(
                    cfg.keybinds.get(edpe::KeybindAction::TogglePerfHud));
                const std::wstring logMsg = L"EDPE: " + keyLabel +
                    (cfg.showPerfOverlay ? L" pressed - Performance HUD enabled"
                                         : L" pressed - Performance HUD disabled");
                EdpeLog(logMsg.c_str());
                break;
            }
            case edpe::KeybindAction::OpenUpdatePage: {
                edpe::UpdateChecker::instance().handleF1KeyDown();
                break;
            }
            case edpe::KeybindAction::ToggleJitterRecord: {
                auto& recorder = edpe::JitterViewRecorder::instance();
                const std::wstring keyLabel = edpe::formatKeybindW(
                    cfg.keybinds.get(edpe::KeybindAction::ToggleJitterRecord));
                if (recorder.isSaving()) {
                    EdpeLog(L"EDPE: jitter recorder is still flushing previous capture to disk");
                } else if (recorder.isIdle()) {
                    const std::wstring logMsg = L"EDPE: " + keyLabel + L" pressed - Jitter View recording started";
                    EdpeLog(logMsg.c_str());
                    recorder.startRecording();
                } else if (recorder.isRecording()) {
                    const std::wstring logMsg = L"EDPE: " + keyLabel + L" pressed - stopping Jitter View recording";
                    EdpeLog(logMsg.c_str());
                    recorder.stopRecording();
                }
                break;
            }
            default:
                break;
            }
        }

        if (res.consumed) return true;
    }

    if (message == WM_KEYUP || message == WM_SYSKEYUP) {
        if (s_keybind_input.handleKeyUp(static_cast<uint32_t>(wparam))) {
            return true;
        }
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
    if (message == WM_DISPLAYCHANGE || message == WM_DPICHANGED || message == WM_EXITSIZEMOVE) {
        edpe::FrameLimiter::instance().invalidateDisplayRefresh();
    }
    if (message == WM_LBUTTONDOWN && !menu_visible.load(std::memory_order_acquire)) {
        const auto& cfg = edpe::Config::instance();
        if (cfg.isLatencyFlashIndicatorEnabled()) {
            edpe::LatencyManager::instance().triggerFlashIndicator();
        }
    }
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
    edpe::FgRuntime::forwardInputToOverlay(window, message, wparam, lparam);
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
    if (edpe::Config::instance().isCaptureOverlayInComparisonEnabled() && ui.overlay_items.size() < 8) {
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
                                         (backendId == 4) ? edpe::UpscalerBackend::BasicTaa :
                                         (backendId == 6) ? edpe::UpscalerBackend::DittoSr :
                                         (backendId == 7) ? edpe::UpscalerBackend::IntelXess : edpe::UpscalerBackend::Taa;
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
            const auto app = edpe::ui_theme::resolveAppearance(cfg);
            edpe::ui_theme::applyImGuiStyle(ImGui::GetStyle(), s_base_imgui_style, app.hud, hudScale);
            ImGui::GetIO().FontGlobalScale = 1.0f;
            edpe::PerfTracker::instance().renderOverlay(false, cfg.perfOverlayCorner, hudScale,
                item.backendId >= 0 ? &ov : nullptr, 0, &ui.fonts);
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
    s_keybind_input.onMenuClosed();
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
    ui.blur_pass.shutdown();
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
    ui.fonts.proggy = ui.font_proggy_forever;

    auto tryLoadWinFont = [&](const wchar_t* filename, float sizePx) -> ImFont* {
        wchar_t winDir[MAX_PATH]{};
        const UINT wLen = GetWindowsDirectoryW(winDir, MAX_PATH);
        if (!wLen || wLen >= MAX_PATH) return nullptr;
        std::filesystem::path fontPath = std::filesystem::path(winDir) / L"Fonts" / filename;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(fontPath, ec)) return nullptr;
        const std::string utf8Path = fontPath.string();
        return io.Fonts->AddFontFromFileTTF(utf8Path.c_str(), sizePx);
    };
    ui.fonts.sans = tryLoadWinFont(L"segoeui.ttf", 15.0f);
    if (!ui.fonts.sans) ui.fonts.sans = ui.font_proggy_forever;
    ui.fonts.tactical = tryLoadWinFont(L"bahnschrift.ttf", 15.0f);
    if (!ui.fonts.tactical) ui.fonts.tactical = ui.fonts.sans;
    ui.fonts.mono = tryLoadWinFont(L"consola.ttf", 14.0f);
    if (!ui.fonts.mono) ui.fonts.mono = ui.font_proggy_forever;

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
        } else if ((cfg.upscalerBackend == 2 || cfg.upscalerBackend == 5) &&
            edpe::UpscalerManager::instance().isBackendAvailable(edpe::UpscalerBackend::AmdFsr)) {
            // Backend=5 is "AMD FSR 4.1.2"; Backend=2 is "AMD FSR 3.1.2".
            edpe::UpscalerManager::instance().setFsr4Selected(cfg.upscalerBackend == 5);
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
        } else if (cfg.upscalerBackend == 6 &&
            edpe::UpscalerManager::instance().isBackendAvailable(edpe::UpscalerBackend::DittoSr)) {
            edpe::UpscalerManager::instance().setBackend(edpe::UpscalerBackend::DittoSr);
            const int m = (cfg.upscaleMode >= 1 && cfg.upscaleMode <= 5) ? cfg.upscaleMode : 1;
            edpe::UpscalerManager::instance().setMode(static_cast<edpe::UpscaleMode>(m));
        } else if (cfg.upscalerBackend == 7 &&
            edpe::UpscalerManager::instance().isBackendAvailable(edpe::UpscalerBackend::IntelXess)) {
            edpe::UpscalerManager::instance().setBackend(edpe::UpscalerBackend::IntelXess);
            const int m = (cfg.upscaleMode >= 1 && cfg.upscaleMode <= 5) ? cfg.upscaleMode : 1;
            edpe::UpscalerManager::instance().setMode(static_cast<edpe::UpscaleMode>(m));
        }
        ContextCensusApplyDittoSrSettings();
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
    {
        const std::wstring toggleKey = edpe::formatKeybindW(
            edpe::Config::instance().keybinds.get(edpe::KeybindAction::ToggleMenu));
        const std::wstring readyMsg = L"EDPE: Dear ImGui ready; " + toggleKey + L" toggles menu";
        EdpeLog(readyMsg.c_str());
    }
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

    std::string pendingUpdateUrl;
    if (edpe::UpdateChecker::instance().consumePendingOpenUrl(pendingUpdateUrl)) {
        const std::wstring updateKey = edpe::formatKeybindW(
            edpe::Config::instance().keybinds.get(edpe::KeybindAction::OpenUpdatePage));
        const std::wstring updMsg = L"EDPE: " + updateKey + L" pressed on update notification - opening download page";
        EdpeLog(updMsg.c_str());
        ShellExecuteA(nullptr, "open", pendingUpdateUrl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    auto& cfg = edpe::Config::instance();
    const bool comparison_pending = ContextCensusIsComparisonCapturePending();
    const bool show_menu = menu_visible.load();
    const bool overlay_capture_pending = !ui.overlay_items.empty();
    const bool show_perf = cfg.showPerfOverlay || overlay_capture_pending;
    const bool show_flash_box = cfg.isLatencyFlashIndicatorEnabled();

    auto& updateChecker = edpe::UpdateChecker::instance();
    const bool depthFound = updateChecker.needsDepthCheck() && (ContextCensusSceneDepthCandidate() >= 0);
    updateChecker.tickOnPresent(depthFound);
    const bool show_update_popup = updateChecker.isPopupVisible() && !overlay_capture_pending;

#ifdef EDPE_TEST_EXPORTS
    EdpeDebugTick(cfg.isDevModeEnabled(), show_menu);
    // The module wants the frame while a capture banner / self-test is live, even with menu and perf overlay closed.
    const bool debug_wants_frame = EdpeDebugWantsFrame(cfg.isDevModeEnabled());
#else
    const bool debug_wants_frame = false;
#endif

    if (!show_menu && !show_perf && !show_update_popup && !show_flash_box && !debug_wants_frame) {
        ui.blur_pass.releaseTargets();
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

    const auto app = edpe::ui_theme::resolveAppearance(cfg);
    ImTextureID blurTex = 0;
    float blurRadius = 0.0f;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> blurBackbuffer;
    D3D11_RECT blurDirtyRect{};
    bool hasBlurDirtyRect = false;
    auto unionBlurRect = [&](float minX, float minY, float maxX, float maxY) {
        const LONG l = static_cast<LONG>(std::floor(minX));
        const LONG t = static_cast<LONG>(std::floor(minY));
        const LONG r = static_cast<LONG>(std::ceil(maxX));
        const LONG b = static_cast<LONG>(std::ceil(maxY));
        if (l >= r || t >= b) return;
        if (!hasBlurDirtyRect) {
            blurDirtyRect = {l, t, r, b};
            hasBlurDirtyRect = true;
        } else {
            blurDirtyRect.left = (std::min)(blurDirtyRect.left, l);
            blurDirtyRect.top = (std::min)(blurDirtyRect.top, t);
            blurDirtyRect.right = (std::max)(blurDirtyRect.right, r);
            blurDirtyRect.bottom = (std::max)(blurDirtyRect.bottom, b);
        }
    };
    const bool wantMenuBlur  = draw_menu && app.menu.frostEnabled && app.menu.frostRadius > 0;
    const bool wantHudBlur   = show_perf && !overlay_capture_pending && app.hud.frostEnabled && app.hud.frostRadius > 0;
    const bool wantPopupBlur = show_update_popup && app.menu.frostEnabled && app.menu.frostRadius > 0;
    if (wantMenuBlur || wantHudBlur || wantPopupBlur) {
        blurRadius = static_cast<float>((std::max)({
            wantMenuBlur  ? app.menu.frostRadius : 0,
            wantHudBlur   ? app.hud.frostRadius  : 0,
            wantPopupBlur ? app.menu.frostRadius : 0}));
        if (SUCCEEDED(swap_chain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                            reinterpret_cast<void**>(blurBackbuffer.GetAddressOf()))) && blurBackbuffer) {
            if (auto* blurredSrv = ui.blur_pass.prepare(ui.device, blurBackbuffer.Get(), blurRadius)) {
                blurTex = reinterpret_cast<ImTextureID>(blurredSrv);
            }
        }
    } else {
        ui.blur_pass.releaseTargets();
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
        edpe::ui_theme::applyImGuiStyle(ImGui::GetStyle(), s_base_imgui_style, app.hud, hudScale);
        ImGui::GetIO().FontGlobalScale = 1.0f;
        edpe::PerfTracker::instance().renderOverlay(
            draw_menu, cfg.perfOverlayCorner, hudScale, nullptr,
            wantHudBlur ? blurTex : 0, &ui.fonts);
        if (wantHudBlur && blurTex != 0) {
            float hudRect[4]{};
            if (edpe::PerfTracker::instance().lastOverlayRect(hudRect)) {
                unionBlurRect(hudRect[0], hudRect[1], hudRect[2], hudRect[3]);
            }
        }
    }

    const float uiScale = std::clamp(cfg.uiScale, 0.5f, 2.5f);
    edpe::ui_theme::applyImGuiStyle(ImGui::GetStyle(), s_base_imgui_style, app.menu, uiScale);
    ImGui::GetIO().FontGlobalScale = 1.0f;

    bool window_open = true;
    if (draw_menu) {
        using namespace edpe::ui_theme;
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        const float dispW = (display.x > 0.0f) ? display.x : 1920.0f;
        const float dispH = (display.y > 0.0f) ? display.y : 1080.0f;
        const auto& mStyle = app.menu;
        const auto& pal = mStyle.palette;

        float winW = (std::min)(mStyle.defaultMenuWidth * uiScale, dispW - 36.0f);
        float winH = (std::min)(mStyle.defaultMenuHeight * uiScale, dispH - 36.0f);
        if (mStyle.menuLayout == MenuLayout::BottomDeck) {
            winW = dispW - (mStyle.menuFixed ? 0.0f : 36.0f);
            winH = (std::min)(315.0f * uiScale, dispH - 36.0f);
        } else if (mStyle.menuFixed) {
            winH = dispH;
        }
        winW = (std::max)(winW, 300.0f * uiScale);
        winH = (std::max)(winH, 240.0f * uiScale);

        ImGui::SetNextWindowSizeConstraints(
            ImVec2(300.0f * uiScale, 180.0f * uiScale),
            ImVec2(dispW, dispH));

        if (mStyle.menuFixed) {
            if (mStyle.menuLayout == MenuLayout::BottomDeck) {
                ImGui::SetNextWindowPos(ImVec2(0.0f, dispH - winH), ImGuiCond_Always);
            } else if (mStyle.menuRightSide) {
                ImGui::SetNextWindowPos(ImVec2(dispW - winW, 0.0f), ImGuiCond_Always);
            } else {
                ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
            }
            ImGui::SetNextWindowSize(ImVec2(winW, winH), ImGuiCond_Always);
        } else if (s_reset_menu_layout) {
            const float defX = (dispW > winW) ? (dispW - winW) * 0.5f : 18.0f;
            const float defY = (mStyle.menuLayout == MenuLayout::BottomDeck) ? (std::max)(18.0f, dispH - winH - 18.0f) : 18.0f;
            ImGui::SetNextWindowPos(ImVec2(defX, defY), ImGuiCond_Always);
            ImGui::SetNextWindowSize(ImVec2(winW, winH), ImGuiCond_Always);
            s_reset_menu_layout = false;
        } else {
            if (cfg.menuPosX >= 0.0f && cfg.menuPosY >= 0.0f) {
                float posX = (std::clamp)(cfg.menuPosX, 0.0f, (std::max)(0.0f, dispW - 60.0f));
                float posY = (std::clamp)(cfg.menuPosY, 0.0f, (std::max)(0.0f, dispH - 40.0f));
                ImGui::SetNextWindowPos(ImVec2(posX, posY), ImGuiCond_FirstUseEver);
            } else {
                const float defX = (mStyle.menuLayout == MenuLayout::BottomDeck) ? 18.0f
                                   : ((dispW > winW) ? (dispW - winW) * 0.5f : 18.0f);
                const float defY = (mStyle.menuLayout == MenuLayout::BottomDeck) ? (std::max)(18.0f, dispH - winH - 18.0f) : 18.0f;
                ImGui::SetNextWindowPos(ImVec2(defX, defY), ImGuiCond_FirstUseEver);
            }
            const float initW = (cfg.menuWidth >= 300.0f) ? (std::min)(cfg.menuWidth, dispW - 18.0f) : winW;
            const float initH = (cfg.menuHeight >= 180.0f) ? (std::min)(cfg.menuHeight, dispH - 18.0f) : winH;
            ImGui::SetNextWindowSize(ImVec2(initW, initH), ImGuiCond_FirstUseEver);
        }

        ImFont* menuFont = selectFont(ui.fonts, mStyle.font);
        if (menuFont) {
            ImGui::PushFont(menuFont, 0.0f);
        }

        ImGuiWindowFlags menuFlags = ImGuiWindowFlags_NoTitleBar |
                                     ImGuiWindowFlags_NoBackground |
                                     ImGuiWindowFlags_NoCollapse |
                                     ImGuiWindowFlags_NoScrollbar |
                                     ImGuiWindowFlags_NoScrollWithMouse;
        if (mStyle.menuFixed) {
            menuFlags |= ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize;
        }

        if (ImGui::Begin("EDPE | Elite Dangerous Performance Enhanced", &window_open, menuFlags)) {
            ImDrawList* winDl = ImGui::GetWindowDrawList();
            winDl->ChannelsSplit(2);
            winDl->ChannelsSetCurrent(1);

            const ImVec2 winPos = ImGui::GetWindowPos();
            const ImVec2 winSize = ImGui::GetWindowSize();
            const ImVec2 winMax(winPos.x + winSize.x, winPos.y + winSize.y);

            auto& nrBackend = edpe::NvidiaDlssNrBackend::instance();
            if (!nrBackend.isAvailabilityCached()) {
                std::string nrReqPathUtf8;
                if (!cfg.neuralRenderingLibraryPath.empty()) {
                    const int n = WideCharToMultiByte(
                        CP_UTF8, 0, cfg.neuralRenderingLibraryPath.c_str(), -1, nullptr, 0, nullptr, nullptr);
                    if (n > 1) {
                        nrReqPathUtf8.resize(static_cast<size_t>(n - 1));
                        WideCharToMultiByte(
                            CP_UTF8, 0, cfg.neuralRenderingLibraryPath.c_str(), -1,
                            nrReqPathUtf8.data(), n, nullptr, nullptr);
                    }
                }
                nrBackend.ensureAvailabilityCached(nrReqPathUtf8, edpe::isRunningUnderWine());
            }
            const auto nrAvail = nrBackend.cachedAvailability();
            const auto nrTabState = edpe::evaluateDlssNrTabUiState(nrAvail);
            const bool devMode = cfg.isDevModeEnabled();
            ui.active_tab = edpe::sanitizeUiActiveTab(ui.active_tab, devMode);
            ui.active_tab = edpe::sanitizeActiveTabForNeuralRendering(ui.active_tab, nrTabState.clickable, edpe::kUiTabUpscaling);

            const float menuBaseFont = ImGui::GetStyle().FontSizeBase > 0.0f ? ImGui::GetStyle().FontSizeBase : 14.0f;

            // Custom Header Bar
            {
                const float headerPad = 8.0f * uiScale;
                const char* titleText = mStyle.uppercaseHeaders
                    ? "ELITE DANGEROUS PERFORMANCE ENHANCED"
                    : "Elite Dangerous Performance Enhanced";
                ImGui::PushFont(nullptr, menuBaseFont * 1.12f);
                ImGui::TextColored(pal.textPrimary, "%s", titleText);
                ImGui::PopFont();

                ImGui::SameLine(0.0f, 8.0f * uiScale);
                char verBuf[64]{};
                std::snprintf(verBuf, sizeof(verBuf), "%s", edpe::kVersion);
                const ImVec2 verSz = ImGui::CalcTextSize(verBuf);
                const float pillW = verSz.x + 12.0f * uiScale;
                const float pillH = verSz.y + 4.0f * uiScale;
                const ImVec2 pPos = ImGui::GetCursorScreenPos();
                winDl->AddRectFilled(pPos, ImVec2(pPos.x + pillW, pPos.y + pillH),
                                     ImGui::ColorConvertFloat4ToU32(pal.surfaceRaised), pillH * 0.5f);
                winDl->AddRect(pPos, ImVec2(pPos.x + pillW, pPos.y + pillH),
                               ImGui::ColorConvertFloat4ToU32(pal.borderSubtle), pillH * 0.5f);
                winDl->AddText(ImVec2(pPos.x + 6.0f * uiScale, pPos.y + 2.0f * uiScale),
                               ImGui::ColorConvertFloat4ToU32(pal.textSecondary), verBuf);
                ImGui::InvisibleButton("##edpe_ver_link", ImVec2(pillW, pillH));
                const char* edpeRepoUrl = "https://github.com/filispeen/EDPE";
                if (ImGui::IsItemHovered()) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    ImGui::SetTooltip("Open %s", edpeRepoUrl);
                }
                if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
                    ShellExecuteA(nullptr, "open", edpeRepoUrl, nullptr, nullptr, SW_SHOWNORMAL);
                }

                // Close button on the right
                const float closeSz = 22.0f * uiScale;
                const float availX = ImGui::GetContentRegionAvail().x;
                if (availX > closeSz) {
                    ImGui::SameLine();
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - closeSz);
                }
                ImGui::PushStyleColor(ImGuiCol_Button, pal.surfaceRecessed);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pal.statusCritBg);
                ImGui::PushStyleColor(ImGuiCol_Text, pal.textSecondary);
                if (ImGui::Button("X##close_f5", ImVec2(closeSz, closeSz))) {
                    window_open = false;
                }
                ImGui::PopStyleColor(3);
                if (ImGui::IsItemHovered()) {
                    const std::string closeKey = edpe::formatKeybind(cfg.keybinds.get(edpe::KeybindAction::ToggleMenu));
                    ImGui::SetTooltip("Close Menu (%s)", closeKey.c_str());
                }

                const float sepY = ImGui::GetCursorScreenPos().y + 2.0f;
                winDl->AddLine(ImVec2(winPos.x + headerPad, sepY),
                               ImVec2(winMax.x - headerPad, sepY),
                               ImGui::ColorConvertFloat4ToU32(pal.borderSubtle), 1.0f);
                ImGui::Dummy(ImVec2(0.0f, 4.0f * uiScale));
            }

            // Tab definitions (Debug strictly omitted when !devMode; Neural Rendering disabled when nvngx_dlssnr.dll is unavailable)
            struct TabItem { int id; const char* label; };
            static constexpr TabItem kTabsAll[5] = {
                { edpe::kUiTabUpscaling,       "Upscaling & FPS" },
                { edpe::kUiTabNeuralRendering, "Neural Rendering" },
                { edpe::kUiTabHudVisuals,      "HUD & Visuals" },
                { edpe::kUiTabAppearance,      "Appearance" },
                { edpe::kUiTabDebug,           "Debug" },
            };
            TabItem visibleTabs[5]{};
            int tabCount = 0;
            for (int i = 0; i < 5; ++i) {
                if (!edpe::isUiTabVisible(kTabsAll[i].id, devMode)) continue;
                visibleTabs[tabCount++] = kTabsAll[i];
            }

            const float iconSz = 13.0f * uiScale;
            const float padL = 10.0f * uiScale;
            const float iconGap = 8.0f * uiScale;
            const float padR = 14.0f * uiScale;

            auto renderNavTabs = [&](bool vertical, float navW) {
                if (vertical) {
                    ImGui::BeginChild("##f5_nav_rail", ImVec2(navW, 0.0f), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
                    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
                    for (int i = 0; i < tabCount; ++i) {
                        const bool isNrDisabled = (visibleTabs[i].id == edpe::kUiTabNeuralRendering && !nrTabState.clickable);
                        const bool sel = !isNrDisabled && (ui.active_tab == visibleTabs[i].id);
                        if (sel) {
                            ImGui::PushStyleColor(ImGuiCol_Button, pal.accentMuted);
                            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pal.accentMuted);
                            ImGui::PushStyleColor(ImGuiCol_Text, pal.accentPrimary);
                        } else {
                            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
                            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pal.surfaceHover);
                            ImGui::PushStyleColor(ImGuiCol_Text, pal.textSecondary);
                        }
                        char btnId[32]{};
                        std::snprintf(btnId, sizeof(btnId), "##nav_tab_%d", visibleTabs[i].id);
                        if (isNrDisabled) ImGui::BeginDisabled(true);
                        if (ImGui::Button(btnId, ImVec2(navW - 6.0f * uiScale, 30.0f * uiScale)) && !isNrDisabled) {
                            ui.active_tab = visibleTabs[i].id;
                        }
                        if (isNrDisabled) ImGui::EndDisabled();
                        if (isNrDisabled) {
                            setItemTooltipWrappedAllowDisabled(nrTabState.disabledTooltip);
                        }
                        const ImVec2 rMin = ImGui::GetItemRectMin();
                        const ImVec2 rMax = ImGui::GetItemRectMax();
                        ImDrawList* navDl = ImGui::GetWindowDrawList();
                        ImVec4 fgVec = sel ? pal.accentPrimary : pal.textSecondary;
                        if (isNrDisabled) fgVec.w *= ImGui::GetStyle().DisabledAlpha;
                        const ImU32 fgCol = ImGui::ColorConvertFloat4ToU32(fgVec);
                        if (sel) {
                            navDl->AddRectFilled(
                                rMin, ImVec2(rMin.x + 2.5f * uiScale, rMax.y),
                                ImGui::ColorConvertFloat4ToU32(pal.accentPrimary));
                        }
                        edpe::ui_theme::drawNavIcon(
                            navDl, visibleTabs[i].id,
                            ImVec2(rMin.x + padL + iconSz * 0.5f, (rMin.y + rMax.y) * 0.5f),
                            iconSz, fgCol);
                        navDl->AddText(
                            ImVec2(rMin.x + padL + iconSz + iconGap, (rMin.y + rMax.y - ImGui::GetTextLineHeight()) * 0.5f),
                            fgCol, visibleTabs[i].label);
                        ImGui::PopStyleColor(3);
                    }
                    ImGui::PopStyleVar();
                    ImGui::EndChild();
                } else {
                    const float availW = ImGui::GetContentRegionAvail().x;
                    const float gap = 4.0f * uiScale;
                    const bool pillStyle = mStyle.pillSegmentedTabs;
                    const bool mfdStyle = (mStyle.menuLayout == MenuLayout::MfdBottom);
                    const float btnW = (pillStyle || mfdStyle)
                        ? (std::max)(40.0f, (availW - gap * static_cast<float>(tabCount - 1)) / static_cast<float>(tabCount))
                        : 0.0f;

                    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, gap));
                    for (int i = 0; i < tabCount; ++i) {
                        if (i > 0) ImGui::SameLine();
                        const bool isNrDisabled = (visibleTabs[i].id == edpe::kUiTabNeuralRendering && !nrTabState.clickable);
                        const bool sel = !isNrDisabled && (ui.active_tab == visibleTabs[i].id);
                        const bool showBorder = mfdStyle || (pillStyle && sel);
                        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, showBorder ? 1.0f : 0.0f);
                        if (sel) {
                            ImGui::PushStyleColor(ImGuiCol_Button,
                                mfdStyle ? pal.accentPrimary : pal.accentMuted);
                            ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                                mfdStyle ? pal.accentHover : pal.accentMuted);
                            ImGui::PushStyleColor(ImGuiCol_Text,
                                mfdStyle ? pal.textOnAccent : pal.accentPrimary);
                            ImGui::PushStyleColor(ImGuiCol_Border,
                                pillStyle ? pal.accentBorder : pal.borderControl);
                        } else {
                            ImGui::PushStyleColor(ImGuiCol_Button, mfdStyle ? pal.surfaceRecessed : ImVec4(0, 0, 0, 0));
                            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pal.surfaceHover);
                            ImGui::PushStyleColor(ImGuiCol_Text, pal.textSecondary);
                            ImGui::PushStyleColor(ImGuiCol_Border, pal.borderControl);
                        }
                        if (isNrDisabled) ImGui::BeginDisabled(true);
                        if (ImGui::Button(visibleTabs[i].label, ImVec2(btnW, 26.0f * uiScale)) && !isNrDisabled) {
                            ui.active_tab = visibleTabs[i].id;
                        }
                        if (isNrDisabled) ImGui::EndDisabled();
                        if (isNrDisabled) {
                            setItemTooltipWrappedAllowDisabled(nrTabState.disabledTooltip);
                        }
                        if (sel && !pillStyle && !mfdStyle) {
                            const ImVec2 rMin = ImGui::GetItemRectMin();
                            const ImVec2 rMax = ImGui::GetItemRectMax();
                            ImGui::GetWindowDrawList()->AddRectFilled(
                                ImVec2(rMin.x + 4.0f * uiScale, rMax.y - 2.0f * uiScale),
                                ImVec2(rMax.x - 4.0f * uiScale, rMax.y),
                                ImGui::ColorConvertFloat4ToU32(pal.accentPrimary));
                        }
                        ImGui::PopStyleColor(4);
                        ImGui::PopStyleVar();
                    }
                    ImGui::PopStyleVar();
                    if (!mfdStyle) {
                        ImGui::Separator();
                    }
                }
            };

            const bool isSidebar = (mStyle.menuLayout == MenuLayout::Sidebar);
            const bool isDrawer  = (mStyle.menuLayout == MenuLayout::Drawer);
            const bool isMfdBot  = (mStyle.menuLayout == MenuLayout::MfdBottom);
            const float footerH  = 28.0f * uiScale;
            const float bottomNavH = isMfdBot ? (36.0f * uiScale) : 0.0f;

            if (!isSidebar && !isDrawer && !isMfdBot) {
                renderNavTabs(false, 0.0f);
            }
            if (isDrawer) {
                ImGui::SetNextItemWidth(-1.0f);
                const char* filterHint = devMode
                    ? "Filter settings (DLSS, FPS, Jitter, RenderDoc)..."
                    : "Filter settings (DLSS, FPS, HUD, Keybinds)...";
                ImGui::InputTextWithHint("##drawer_filter", filterHint,
                                         ui.drawer_filter, sizeof(ui.drawer_filter));
                ImGui::Separator();
            }

            auto matchesFilter = [&](const char* keywords) -> bool {
                if (!isDrawer || ui.drawer_filter[0] == '\0') return true;
                if (!keywords) return true;
                std::string needle(ui.drawer_filter);
                for (char& ch : needle) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                std::string hay(keywords);
                for (char& ch : hay) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                return hay.find(needle) != std::string::npos;
            };

            int drawerMatchedCards = 0;
            auto drawDrawerSection = [&](const char* title, bool anyMatch) {
                if (!isDrawer || !anyMatch) return;
                if (drawerMatchedCards > 0) ImGui::Spacing();
                ImGui::TextColored(pal.accentPrimary, "%s", title);
                ImGui::Separator();
            };

            const float bodyH = (std::max)(100.0f, ImGui::GetContentRegionAvail().y - footerH - bottomNavH);
            float maxLblW = 0.0f;
            for (int i = 0; i < tabCount; ++i) {
                maxLblW = (std::max)(maxLblW, ImGui::CalcTextSize(visibleTabs[i].label).x);
            }
            const float sidebarW = (std::max)(176.0f * uiScale, maxLblW + padL + iconSz + iconGap + padR + 8.0f * uiScale);

            if (isSidebar && !mStyle.menuRightSide) {
                ImGui::BeginChild("##sidebar_wrap", ImVec2(sidebarW, bodyH), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
                renderNavTabs(true, sidebarW);
                ImGui::EndChild();
                ImGui::SameLine(0.0f, 6.0f * uiScale);
            }

            const float bodyW = isSidebar ? (std::max)(180.0f, ImGui::GetContentRegionAvail().x - (mStyle.menuRightSide ? (sidebarW + 6.0f * uiScale) : 0.0f)) : 0.0f;
            ImGui::BeginChild("##f5_body", ImVec2(bodyW, bodyH), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);

            auto& upscaler = edpe::UpscalerManager::instance();
            const bool nvidia_available = upscaler.isBackendAvailable(edpe::UpscalerBackend::NvidiaDlss);
            const bool amd_available = upscaler.isBackendAvailable(edpe::UpscalerBackend::AmdFsr);
            const bool dittosr_available = upscaler.isBackendAvailable(edpe::UpscalerBackend::DittoSr);
            const bool intel_available = upscaler.isBackendAvailable(edpe::UpscalerBackend::IntelXess);
            bool backend_active = (upscaler.getBackend() != edpe::UpscalerBackend::None);
            bool nvidia_active = (upscaler.getBackend() == edpe::UpscalerBackend::NvidiaDlss);
            bool amd_active = (upscaler.getBackend() == edpe::UpscalerBackend::AmdFsr);
            bool taa_active = (upscaler.getBackend() == edpe::UpscalerBackend::Taa);
            bool basic_taa_active = (upscaler.getBackend() == edpe::UpscalerBackend::BasicTaa);
            bool dittosr_active = (upscaler.getBackend() == edpe::UpscalerBackend::DittoSr);
            bool intel_active = (upscaler.getBackend() == edpe::UpscalerBackend::IntelXess);
            const auto& cached_tel = edpe::PerfTracker::instance().getCachedTelemetry();

            static std::string s_ui_reset_conflict;
            auto drawKeybindRow = [&](edpe::KeybindAction action) {
                const auto capturing = s_keybind_input.captureAction();
                const auto& meta = edpe::keybindActionMeta(action);
                const bool isCap = capturing.has_value() && *capturing == action;
                const bool isDef = cfg.keybinds.isDefault(action);
                const std::string bindStr = isCap
                    ? "Press key..."
                    : edpe::formatKeybind(cfg.keybinds.get(action));

                ImGui::PushID(static_cast<int>(action));
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(meta.label);

                const float resetW = isDef ? 0.0f : (ImGui::CalcTextSize("Reset").x + 14.0f * uiScale);
                const float gap = isDef ? 0.0f : (4.0f * uiScale);
                const float avail = ImGui::GetContentRegionAvail().x;
                const float minBtnW = 96.0f * uiScale;
                const float textBtnW = ImGui::CalcTextSize(bindStr.c_str()).x + 18.0f * uiScale;
                const float maxBtnW = (std::max)(40.0f * uiScale, avail - gap - resetW);
                const float btnW = (std::min)(maxBtnW, (std::max)(minBtnW, textBtnW));
                const float rightGroupW = btnW + gap + resetW;
                const float labelW = ImGui::CalcTextSize(meta.label).x;
                if (avail > labelW + rightGroupW + 8.0f * uiScale) {
                    ImGui::SameLine(ImGui::GetCursorPosX() + avail - rightGroupW);
                }

                if (isCap) {
                    ImGui::PushStyleColor(ImGuiCol_Button, pal.accentPrimary);
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pal.accentPrimary);
                    ImGui::PushStyleColor(ImGuiCol_Text, pal.textOnAccent);
                }
                if (ImGui::Button((bindStr + "##kb_btn").c_str(), ImVec2(btnW, 0.0f))) {
                    s_ui_reset_conflict.clear();
                    if (isCap) {
                        s_keybind_input.cancelCapture();
                    } else {
                        s_keybind_input.startCapture(action);
                    }
                }
                if (isCap) {
                    ImGui::PopStyleColor(3);
                }

                if (!isDef) {
                    ImGui::SameLine(0.0f, gap);
                    if (ImGui::Button("Reset##kb_rst", ImVec2(resetW, 0.0f))) {
                        s_ui_reset_conflict.clear();
                        if (isCap) s_keybind_input.cancelCapture();
                        if (const auto conflict = cfg.keybinds.findConflict(action, meta.defaultBind);
                            conflict.has_value()) {
                            s_ui_reset_conflict = edpe::formatKeybind(meta.defaultBind) +
                                " is already bound to " + edpe::keybindActionMeta(*conflict).label;
                        } else {
                            cfg.keybinds.reset(action);
                            s_keybind_input.clearStatus();
                            cfg.save();
                        }
                    }
                }
                ImGui::PopID();
            };

            // =========================================================================
            // TAB 1: UPSCALING & FPS
            // =========================================================================
            if ((isDrawer || ui.active_tab == 0)) {
                const bool showUpCard = matchesFilter("upscaler dlss dlaa fsr xess intel dittosr taa sharpening mip native ui cockpit drs dynamic resolution scale quality balanced performance ultra preset");
                const bool showFgCard = matchesFilter("frame generation fg dlss-g fsr reflex mfg");
                const bool showLimCard = matchesFilter("fps limiter cap async timer presets latency reflex antilag flip vrr frame");
                drawDrawerSection("UPSCALING & FPS", showUpCard || showFgCard || showLimCard);

                if (!isDrawer && (showUpCard || showFgCard || showLimCard)) {
                    auto reconKindColor = [&](edpe::ReconStatusKind kind) -> ImVec4 {
                        switch (kind) {
                        case edpe::ReconStatusKind::Active:        return pal.statusGood;
                        case edpe::ReconStatusKind::NoDepth:       return pal.statusWarn;
                        case edpe::ReconStatusKind::FallbackError: return pal.statusCrit;
                        case edpe::ReconStatusKind::Standby:       return pal.textMuted;
                        case edpe::ReconStatusKind::Inactive:
                        default:                                   return pal.textSecondary;
                        }
                    };
                    const ImVec4 reconCol = reconKindColor(cached_tel.reconStatusKind);

                    if (mStyle.menuLayout == MenuLayout::Bento) {
                        const float tileGap = 8.0f * uiScale;
                        const float tileW = (std::max)(80.0f, (ImGui::GetContentRegionAvail().x - tileGap * 2.0f) / 3.0f);
                        char resTile[48]{};
                        const uint32_t rw = cached_tel.renderWidth ? cached_tel.renderWidth : cached_tel.outputWidth;
                        const uint32_t rh = cached_tel.renderHeight ? cached_tel.renderHeight : cached_tel.outputHeight;
                        const float pct = (cached_tel.outputWidth > 0) ? (100.0f * rw / cached_tel.outputWidth) : 100.0f;
                        std::snprintf(resTile, sizeof(resTile), "%ux%u (%.0f%%)", rw, rh, pct);
                        char fpsTile[48]{};
                        if (cfg.gameFpsLimit > 0.0f) {
                            std::snprintf(fpsTile, sizeof(fpsTile), "%.0f FPS (%.1fms)", cfg.gameFpsLimit, 1000.0f / cfg.gameFpsLimit);
                        } else {
                            std::snprintf(fpsTile, sizeof(fpsTile), "Uncapped");
                        }
                        drawBentoTile("Reconstruction", cached_tel.upscalerInfoLine, reconCol, mStyle, uiScale, tileW);
                        ImGui::SameLine(0.0f, tileGap);
                        drawBentoTile("Scene -> Output", resTile, pal.textPrimary, mStyle, uiScale, tileW);
                        ImGui::SameLine(0.0f, tileGap);
                        drawBentoTile("FPS Target", fpsTile, pal.textPrimary, mStyle, uiScale, tileW);
                        ImGui::Spacing();
                    } else if (mStyle.menuLayout != MenuLayout::BottomDeck) {
                        char rightVer[64]{};
                        if (nvidia_active) {
                            const edpe::NgxOverrideInfo ov = edpe::NgxContext::get_override_info();
                            if (ov.dlssVersion[0] != '\0') {
                                std::snprintf(rightVer, sizeof(rightVer), "DLSS v%s", ov.dlssVersion);
                            }
                        }
                        drawStatusStrip(cached_tel.reconStatusLine, cached_tel.resLine, rightVer,
                                        reconCol, mStyle, uiScale);
                    }
                }

                auto renderUpscalerCard = [&]() {
                    if (!showUpCard) return;
                    if (isDrawer) ++drawerMatchedCards;
                    auto& liveScale = edpe::cobra_render_scale::LiveRenderScaleHook::instance();
                    const auto snap = liveScale.snapshot();
                    const bool liveReady = (snap.active && snap.layoutValidated);
                    const auto drsDiag = edpe::DrsRuntime::instance().diagnostics();
                    char upBadge[48]{};
                    ImVec4 upBadgeCol = pal.textMuted;
                    if (cfg.drsEnabled && drsDiag.active) {
                        std::snprintf(upBadge, sizeof(upBadge), "DRS %.0f%%", drsDiag.currentScale * 100.0f);
                        upBadgeCol = drsDiag.cpuBoundHold ? pal.statusWarn : pal.statusGood;
                    } else if (cfg.drsEnabled) {
                        std::snprintf(upBadge, sizeof(upBadge), "DRS Paused");
                        upBadgeCol = pal.statusWarn;
                    } else if (liveReady) {
                        switch (snap.preset) {
                        case edpe::RenderScalePreset::kNativeAA:
                            std::snprintf(upBadge, sizeof(upBadge), "%s 100%%", nvidia_active ? "DLAA" : "Native AA");
                            break;
                        case edpe::RenderScalePreset::kQuality:
                            std::snprintf(upBadge, sizeof(upBadge), "Quality 67%%");
                            break;
                        case edpe::RenderScalePreset::kBalanced:
                            std::snprintf(upBadge, sizeof(upBadge), "Balanced 58%%");
                            break;
                        case edpe::RenderScalePreset::kPerformance:
                            std::snprintf(upBadge, sizeof(upBadge), "Perf 50%%");
                            break;
                        case edpe::RenderScalePreset::kUltraPerformance:
                            std::snprintf(upBadge, sizeof(upBadge), "Ultra Perf 33%%");
                            break;
                        case edpe::RenderScalePreset::kCustom:
                        default:
                            std::snprintf(upBadge, sizeof(upBadge), "Custom %.0f%%", snap.activeScale * 100.0f);
                            break;
                        }
                        upBadgeCol = backend_active ? pal.accentPrimary : pal.textSecondary;
                    }
                    const char* idxPrefix = (mStyle.cardStyle == CardStyle::Wireframe) ? "01" : nullptr;
                    if (beginCard("card_upscaler", "Upscaler & Image Quality", mStyle, uiScale,
                                  upBadge[0] ? upBadge : nullptr, upBadgeCol, idxPrefix)) {
                        const bool fsr4_available = upscaler.isFsr4Available();
                        const char* upscaler_items[] = {
                            "Native (Bypass)",
                            nvidia_available ? "NVIDIA DLSS / DLAA" : "NVIDIA DLSS / DLAA (unavailable)",
                            amd_available ? "AMD FSR 3.1.2 (Native AA / SR)" : "AMD FSR 3.1.2 (unavailable)",
                            fsr4_available ? "AMD FSR 4.1.2 (Native AA / SR, D3D12 bridge)" : "AMD FSR 4.1.2 (unavailable)",
                            intel_available ? "Intel XeSS (Native AA / SR, D3D12 bridge)" : "Intel XeSS (unavailable)",
                            dittosr_available ? "DittoSR (Native AA / SR, D3D11)" : "DittoSR (unavailable)",
                            "TAA",
                            "Modded TAA"
                        };
                        const bool upscaler_avail[] = { true, nvidia_available, amd_available, fsr4_available, intel_available, dittosr_available, true, true };
                        int current_backend_idx = (upscaler.getBackend() == edpe::UpscalerBackend::NvidiaDlss) ? 1 :
                                                  (upscaler.getBackend() == edpe::UpscalerBackend::AmdFsr)
                                                      ? (upscaler.isFsr4Selected() ? 3 : 2) :
                                                  (upscaler.getBackend() == edpe::UpscalerBackend::IntelXess) ? 4 :
                                                  (upscaler.getBackend() == edpe::UpscalerBackend::DittoSr) ? 5 :
                                                  (upscaler.getBackend() == edpe::UpscalerBackend::BasicTaa) ? 6 :
                                                  (upscaler.getBackend() == edpe::UpscalerBackend::Taa) ? 7 : 0;

                        bool backendChanged = false;
                        if (ImGui::BeginCombo("Upscaler Backend", upscaler_items[current_backend_idx])) {
                            for (int i = 0; i < IM_ARRAYSIZE(upscaler_items); ++i) {
                                const bool isSelected = (current_backend_idx == i);
                                const bool isAvail = upscaler_avail[i];
                                ImGuiSelectableFlags sFlags = isAvail ? ImGuiSelectableFlags_None : ImGuiSelectableFlags_Disabled;
                                if (ImGui::Selectable(upscaler_items[i], isSelected, sFlags) && isAvail) {
                                    current_backend_idx = i;
                                    backendChanged = true;
                                }
                                if (!isAvail) {
                                    const wchar_t* reasonW = (i == 1)
                                        ? upscaler.getBackendUnavailableReason(edpe::UpscalerBackend::NvidiaDlss)
                                        : (i == 3)
                                            ? upscaler.getFsr4UnavailableReason()
                                            : (i == 4)
                                                ? upscaler.getBackendUnavailableReason(edpe::UpscalerBackend::IntelXess)
                                                : (i == 5)
                                                    ? upscaler.getBackendUnavailableReason(edpe::UpscalerBackend::DittoSr)
                                                    : upscaler.getBackendUnavailableReason(edpe::UpscalerBackend::AmdFsr);
                                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                                        ImGui::SetTooltip("%ls", reasonW);
                                    }
                                } else if (isSelected) {
                                    ImGui::SetItemDefaultFocus();
                                }
                            }
                            ImGui::EndCombo();
                        }
                        if (backendChanged) {
                            // When the backend really changes, frame generation goes off first (waiting for its GPU work) and
                            // starts again on the next frame, the same as turning it off, switching and turning it back on by
                            // hand. Choosing a backend that is unavailable changes nothing and leaves frame generation running.
                            auto restartFgForSwitch = [] { edpe::FgRuntime::instance().restartForUpscalerChange(); };
                            if (current_backend_idx == 1 && nvidia_available) {
                                restartFgForSwitch();
                                upscaler.setFsr4Selected(false);
                                upscaler.setBackend(edpe::UpscalerBackend::NvidiaDlss);
                                upscaler.setMode(edpe::UpscaleMode::NativeAA);
                                cfg.upscalerBackend = 1;
                                cfg.save();
                            } else if (current_backend_idx == 2 && amd_available) {
                                restartFgForSwitch();
                                const bool was_fsr = (upscaler.getBackend() == edpe::UpscalerBackend::AmdFsr);
                                upscaler.setFsr4Selected(false);
                                upscaler.setBackend(edpe::UpscalerBackend::AmdFsr);
                                if (!was_fsr) upscaler.setMode(edpe::UpscaleMode::NativeAA);
                                cfg.upscalerBackend = 2;
                                cfg.save();
                            } else if (current_backend_idx == 3 && fsr4_available) {
                                restartFgForSwitch();
                                const bool was_fsr = (upscaler.getBackend() == edpe::UpscalerBackend::AmdFsr);
                                upscaler.setFsr4Selected(true);
                                // Reselecting FSR 4 while it is selected but not running retries its initialization.
                                if (was_fsr) upscaler.retryFsr4();
                                upscaler.setBackend(edpe::UpscalerBackend::AmdFsr);
                                if (!was_fsr) upscaler.setMode(edpe::UpscaleMode::NativeAA);
                                cfg.upscalerBackend = 5;
                                cfg.save();
                            } else if (current_backend_idx == 4 && intel_available) {
                                restartFgForSwitch();
                                if (upscaler.setBackend(edpe::UpscalerBackend::IntelXess)) {
                                    upscaler.setFsr4Selected(false);
                                    upscaler.setMode(edpe::UpscaleMode::NativeAA);
                                    cfg.upscalerBackend = 7;
                                    cfg.save();
                                }
                            } else if (current_backend_idx == 5 && dittosr_available) {
                                restartFgForSwitch();
                                upscaler.setFsr4Selected(false);
                                upscaler.setBackend(edpe::UpscalerBackend::DittoSr);
                                upscaler.setMode(edpe::UpscaleMode::NativeAA);
                                cfg.upscalerBackend = 6;
                                cfg.save();
                            } else if (current_backend_idx == 6) {
                                restartFgForSwitch();
                                upscaler.setFsr4Selected(false);
                                upscaler.setBackend(edpe::UpscalerBackend::BasicTaa);
                                upscaler.setMode(edpe::UpscaleMode::NativeAA);
                                cfg.upscalerBackend = 4;
                                cfg.save();
                            } else if (current_backend_idx == 7) {
                                restartFgForSwitch();
                                upscaler.setFsr4Selected(false);
                                upscaler.setBackend(edpe::UpscalerBackend::Taa);
                                upscaler.setMode(edpe::UpscaleMode::NativeAA);
                                cfg.upscalerBackend = 3;
                                cfg.save();
                            } else if (current_backend_idx == 0) {
                                restartFgForSwitch();
                                upscaler.setFsr4Selected(false);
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
                            dittosr_active = (upscaler.getBackend() == edpe::UpscalerBackend::DittoSr);
                            intel_active = (upscaler.getBackend() == edpe::UpscalerBackend::IntelXess);
                            ContextCensusRefreshMipLodBias();
                            edpe::PerfTracker::instance().updateCachedStats();
                        }
                        if (!nvidia_available) {
                            TextDisabledWrappedFmt("NVIDIA DLSS/DLAA reason: %ls",
                                upscaler.getBackendUnavailableReason(edpe::UpscalerBackend::NvidiaDlss));
                        }
                        if (!amd_available) {
                            // Both AMD entries depend on the same backend, so they share one reason line.
                            TextDisabledWrappedFmt("AMD FSR 3.1.2 / 4.1.2 reason: %ls",
                                upscaler.getBackendUnavailableReason(edpe::UpscalerBackend::AmdFsr));
                        } else {
                            if (upscaler.getBackend() == edpe::UpscalerBackend::AmdFsr) {
                                TextDisabledWrappedFmt("Active AMD provider: %s", upscaler.describeAmdProvider().c_str());
                            }
                            // One FSR 4.1.2 line: it cannot be selected, or it is selected but not running (its initialization
                            // failed or failures disabled it).
                            const wchar_t* fsr4_reason = upscaler.getFsr4UnavailableReason();
                            if ((!fsr4_available || (upscaler.isFsr4Selected() && !upscaler.isFsr4Running())) && fsr4_reason[0]) {
                                TextDisabledWrappedFmt("AMD FSR 4.1.2 reason: %ls", fsr4_reason);
                            }
                            if (upscaler.isFsr4Selected() && edpe::getSystemInfo().dxvkAmdVendorSpoofed) {
                                const bool fsr4Running = upscaler.isFsr4Running();
                                static std::atomic<bool> s_loggedFsr4DxvkSpoof{false};
                                if (!s_loggedFsr4DxvkSpoof.exchange(true, std::memory_order_acq_rel)) {
                                    EdpeLog(fsr4Running
                                            ? L"EDPE: [PLAT-04] AMD FSR 4.1.2 selected under Wine/Proton with DXVK AMD vendor spoof (0x10DE) "
                                              L"(FSR 4 active via D3D12, but D3D11 vendor is spoofed). "
                                              L"Set launch option: DXVK_CONFIG=\"dxgi.customVendorId=-1;dxgi.hideAmdGpu=False\""
                                            : L"EDPE: [PLAT-04] AMD FSR 4.1.2 selected under Wine/Proton with DXVK AMD vendor spoof (0x10DE). "
                                              L"Set launch option: DXVK_CONFIG=\"dxgi.customVendorId=-1;dxgi.hideAmdGpu=False\"");
                                }
                                if (fsr4Running) {
                                    TextDisabledWrapped("Note: DXVK AMD vendor spoof detected (0x10DE). FSR 4 is active, but disabling the spoof avoids AMD vendor detection issues (e.g. Anti-Lag 2).");
                                } else {
                                    TextColoredWrapped(pal.statusWarn, "DXVK AMD vendor spoof detected (0x10DE) - FSR 4 requires real AMD vendor ID.");
                                }
                                TextDisabledWrapped("Launch option: DXVK_CONFIG=\"dxgi.customVendorId=-1;dxgi.hideAmdGpu=False\"");
                            }
                        }
                        if (!intel_available) {
                            TextDisabledWrappedFmt("Intel XeSS reason: %ls",
                                upscaler.getBackendUnavailableReason(edpe::UpscalerBackend::IntelXess));
                        } else if (intel_active) {
                            TextDisabledWrappedFmt("Active Intel provider: %s", upscaler.describeIntelProvider().c_str());
                        }

                        ImGui::Spacing();
                        ImGui::Separator();
                        ImGui::Spacing();

                        {
                            const bool srBackendSupported = (nvidia_active || amd_active || intel_active || dittosr_active);
                            const bool manualScaleLocked = (cfg.drsEnabled && liveReady && srBackendSupported);

                            ImGui::TextColored(pal.textSecondary, "Quality Preset & Render Scale");
                            if (liveReady && snap.windowW > 0u && snap.windowH > 0u) {
                                char resReadout[64]{};
                                std::snprintf(resReadout, sizeof(resReadout), "%ux%u -> %ux%u (%.0f%%)",
                                    snap.renderW, snap.renderH,
                                    snap.windowW, snap.windowH,
                                    snap.activeScale * 100.0f);
                                const float textW = ImGui::CalcTextSize(resReadout).x;
                                const float availX = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
                                const float prevMaxX = ImGui::GetItemRectMax().x;
                                if (prevMaxX + 12.0f * uiScale + textW <= availX) {
                                    ImGui::SameLine(0.0f, 0.0f);
                                    ImGui::SetCursorScreenPos(ImVec2(availX - textW, ImGui::GetItemRectMin().y));
                                }
                                ImGui::TextDisabled("%s", resReadout);
                            }

                            if (liveReady) {
                                static constexpr float kPresetScales[5] = {
                                    1.000000f, 0.666667f, 0.580000f, 0.500000f, 0.333333f
                                };
                                const char* fullNames[5] = {
                                    nvidia_active ? "DLAA" : "Native AA",
                                    "Quality",
                                    "Balanced",
                                    "Performance",
                                    "Ultra Performance"
                                };
                                const char* tileTitles[5] = {
                                    nvidia_active ? "DLAA" : "Native AA",
                                    "Quality",
                                    "Balanced",
                                    "Performance",
                                    "Ultra Perf"
                                };
                                const char* tileCompact[5] = {
                                    nvidia_active ? "DLAA" : "Native",
                                    "Qual",
                                    "Bal",
                                    "Perf",
                                    "Ultra"
                                };
                                const char* tileSubs[5] = { "100%", "67%", "58%", "50%", "33%" };
                                char tipBuf[5][192]{};
                                edpe::ui_theme::PresetTileItem tiles[5]{};
                                for (int i = 0; i < 5; ++i) {
                                    const auto sz = edpe::computeCobraRenderSize(snap.windowW, snap.windowH, kPresetScales[i]);
                                    if (manualScaleLocked) {
                                        std::snprintf(tipBuf[i], sizeof(tipBuf[i]),
                                            "%s (%s)\n%ux%u -> %ux%u\nLive switch (no restart)\nControlled by DRS (disable DRS to pick a fixed preset).",
                                            fullNames[i], tileSubs[i],
                                            sz.width, sz.height, snap.windowW, snap.windowH);
                                    } else {
                                        std::snprintf(tipBuf[i], sizeof(tipBuf[i]),
                                            "%s (%s)\n%ux%u -> %ux%u\nLive switch (no restart)",
                                            fullNames[i], tileSubs[i],
                                            sz.width, sz.height, snap.windowW, snap.windowH);
                                    }
                                    tiles[i].title = tileTitles[i];
                                    tiles[i].compactTitle = tileCompact[i];
                                    tiles[i].subtitle = tileSubs[i];
                                    tiles[i].tooltip = tipBuf[i];
                                }

                                int selectedIdx = -1;
                                switch (snap.preset) {
                                case edpe::RenderScalePreset::kNativeAA:         selectedIdx = 0; break;
                                case edpe::RenderScalePreset::kQuality:          selectedIdx = 1; break;
                                case edpe::RenderScalePreset::kBalanced:         selectedIdx = 2; break;
                                case edpe::RenderScalePreset::kPerformance:      selectedIdx = 3; break;
                                case edpe::RenderScalePreset::kUltraPerformance: selectedIdx = 4; break;
                                case edpe::RenderScalePreset::kCustom:
                                default:                                         selectedIdx = -1; break;
                                }

                                ImGui::BeginDisabled(manualScaleLocked);
                                const int clickedTile = edpe::ui_theme::drawPresetTiles(
                                    "rs_presets", tiles, 5, selectedIdx, mStyle, uiScale);
                                if (clickedTile >= 0 && clickedTile < 5) {
                                    liveScale.requestScale(
                                        kPresetScales[clickedTile],
                                        edpe::RenderScaleSource::kEdpeUi);
                                }
                                ImGui::Spacing();

                                static float s_rsDragPct = 100.0f;
                                static bool s_rsDragActive = false;
                                if (!s_rsDragActive) {
                                    s_rsDragPct = std::clamp(snap.activeScale * 100.0f, 33.3333f, 200.0f);
                                }
                                const float previewScale = std::clamp(
                                    s_rsDragPct * 0.01f, edpe::kRenderScaleMin, edpe::kRenderScaleMax);
                                const auto previewSz = edpe::computeCobraRenderSize(
                                    snap.windowW, snap.windowH, previewScale);
                                char scaleFmt[48]{};
                                if (previewSz.width > 0u && previewSz.height > 0u) {
                                    std::snprintf(scaleFmt, sizeof(scaleFmt), "%%.0f%%%% (%ux%u)",
                                        previewSz.width, previewSz.height);
                                } else {
                                    std::snprintf(scaleFmt, sizeof(scaleFmt), "%%.0f%%%%");
                                }
                                sliderFloat("Custom Render Scale", &s_rsDragPct, 33.3333f, 100.0f, scaleFmt, mStyle, uiScale);
                                s_rsDragActive = ImGui::IsItemActive();
                                if (ImGui::IsItemDeactivatedAfterEdit()) {
                                    liveScale.requestScale(
                                        std::clamp(s_rsDragPct * 0.01f, edpe::kRenderScaleMin, edpe::kRenderScaleMax),
                                        edpe::RenderScaleSource::kEdpeUi);
                                    s_rsDragActive = false;
                                }
                                setItemTooltipAllowDisabled(manualScaleLocked
                                    ? "Controlled by DRS (disable DRS to pick a fixed render scale)."
                                    : "Fine-tune render scale (33%-100%, Ctrl+Click up to 200%). Applied live on release.");
                                ImGui::EndDisabled();

                                if (!manualScaleLocked && std::fabs(snap.activeScale - 1.0f) > 0.005f) {
                                    ImGui::SameLine();
                                    if (ImGui::SmallButton("100%##RsReset")) {
                                        liveScale.requestScale(1.0f, edpe::RenderScaleSource::kEdpeUi);
                                    }
                                }

                                if (!srBackendSupported && snap.activeScale < 0.995f) {
                                    TextColoredWrapped(pal.statusWarn,
                                        "Sub-native render scale active without an SR upscaler - select DLSS, FSR, XeSS, or DittoSR for temporal upscaling.");
                                } else {
                                    const char* srcLabel = "Synced";
                                    switch (snap.lastSource) {
                                    case edpe::RenderScaleSource::kGameMenu: srcLabel = "Game Menu"; break;
                                    case edpe::RenderScaleSource::kEdpeUi:   srcLabel = "EDPE"; break;
                                    case edpe::RenderScaleSource::kDrs:      srcLabel = "DRS"; break;
                                    case edpe::RenderScaleSource::kNone:
                                    default:                                 srcLabel = "Synced"; break;
                                    }
                                    TextDisabledWrappedFmt("Synced with in-game Supersampling (%s)", srcLabel);
                                }
                            } else if (snap.failed) {
                                TextColoredWrapped(pal.statusWarn,
                                    "Live Render Scale unavailable - adjust Graphics > Supersampling in Elite's menu (fallback active).");
                            } else {
                                TextDisabledWrapped(
                                    "Live Render Scale armed - awaiting first scene frame (or use in-game Graphics > Supersampling).");
                            }

                            ImGui::Spacing();
                            ImGui::Separator();
                            ImGui::Spacing();

                            const bool canUseDrs = (liveReady && srBackendSupported);
                            ImGui::BeginDisabled(!canUseDrs);
                            bool drsOn = cfg.drsEnabled;
                            if (toggleSwitch("Dynamic Resolution Scaling (DRS)", &drsOn, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.drsEnabled = drsOn;
                                if (!drsOn) {
                                    edpe::DrsRuntime::instance().reset();
                                }
                                cfg.save();
                            }
                            if (!canUseDrs) {
                                setItemTooltipAllowDisabled(!liveReady
                                    ? "Requires active Live Render Scale hook (awaiting first scene frame or fallback active)."
                                    : "DRS requires an active Super Resolution upscaler (DLSS, FSR, XeSS, or DittoSR).");
                            } else {
                                setItemTooltipAllowDisabled("Automatically steps render scale along a discrete ladder to maintain the target rendered FPS (pre-FG).");
                            }
                            ImGui::EndDisabled();

                            if (cfg.drsEnabled) {
                                if (drsDiag.active) {
                                    const float budgetMs = (std::max)(1.0f, drsDiag.budgetMs);
                                    const float loadFrac = std::clamp(drsDiag.emaWorkMs / budgetMs, 0.0f, 1.0f);
                                    const ImVec4 loadCol = drsDiag.cpuBoundHold
                                        ? pal.statusWarn
                                        : (drsDiag.emaWorkMs > budgetMs * edpe::kDrsDownTriggerRatio
                                            ? pal.statusWarn
                                            : (drsDiag.emaWorkMs < budgetMs * edpe::kDrsUpTriggerRatio
                                                ? pal.statusGood
                                                : pal.accentPrimary));
                                    ImGui::TextColored(drsDiag.cpuBoundHold ? pal.statusWarn : pal.statusGood,
                                        "Target %.0f FPS (%.1f ms) | Work %.1f ms | Scale %.0f%%%s",
                                        drsDiag.effectiveTargetFps,
                                        drsDiag.budgetMs,
                                        drsDiag.emaWorkMs,
                                        drsDiag.currentScale * 100.0f,
                                        drsDiag.cpuBoundHold ? " | CPU-bound hold" : "");
                                    drawLoadBar(loadFrac, ImGui::ColorConvertFloat4ToU32(loadCol), mStyle, uiScale);
                                } else {
                                    ImGui::TextColored(pal.statusWarn, "DRS Paused: %s",
                                        edpe::drsPauseReasonName(drsDiag.pauseReason));
                                }

                                ImGui::Spacing();

                                int drsTargetMode = (cfg.drsTargetFps <= 0.0f) ? 0 : 1;
                                static const char* const kDrsModeLabels[2] = {
                                    "Auto Target (Cap / Hz)",
                                    "Custom Target FPS"
                                };
                                if (drawSegmented("drs_target_mode", kDrsModeLabels, 2, drsTargetMode, mStyle, uiScale)) {
                                    cfg.drsTargetFps = (drsTargetMode == 0) ? 0.0f : 60.0f;
                                    cfg.save();
                                }

                                if (drsTargetMode == 0) {
                                    TextDisabledWrappedFmt(
                                        "Auto targets %.0f rendered FPS (%.1f ms budget, pre-FG; follows Frame Limiter / VRR cap or display Hz).",
                                        drsDiag.effectiveTargetFps, drsDiag.budgetMs);
                                } else {
                                    static float s_drsDragTargetFps = 60.0f;
                                    static bool s_drsDragTargetActive = false;
                                    if (!s_drsDragTargetActive) {
                                        s_drsDragTargetFps = std::clamp(cfg.drsTargetFps, 30.0f, 360.0f);
                                    }
                                    sliderFloat("DRS Target Rendered FPS", &s_drsDragTargetFps, 30.0f, 240.0f, "%.0f FPS", mStyle, uiScale);
                                    s_drsDragTargetActive = ImGui::IsItemActive();
                                    if (ImGui::IsItemDeactivatedAfterEdit()) {
                                        cfg.drsTargetFps = std::clamp(s_drsDragTargetFps, 30.0f, 360.0f);
                                        s_drsDragTargetActive = false;
                                        cfg.save();
                                    }
                                    setItemTooltipAllowDisabled("Target rendered (pre-FG) FPS, not Frame Generation presented FPS. Applied on release.");

                                    static constexpr int kDrsFpsPresets[] = { 60, 72, 90, 120, 144 };
                                    const float winRight = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
                                    const float framePadX = ImGui::GetStyle().FramePadding.x;
                                    const float itemGapX = ImGui::GetStyle().ItemSpacing.x;
                                    const int curTargetInt = static_cast<int>(std::lround(cfg.drsTargetFps));
                                    for (int i = 0; i < IM_ARRAYSIZE(kDrsFpsPresets); ++i) {
                                        char dispBuf[16]{};
                                        char btnLabel[24]{};
                                        std::snprintf(dispBuf, sizeof(dispBuf), "%d", kDrsFpsPresets[i]);
                                        std::snprintf(btnLabel, sizeof(btnLabel), "%d##DrsFps", kDrsFpsPresets[i]);
                                        const float nextBtnW = ImGui::CalcTextSize(dispBuf).x + framePadX * 2.0f;
                                        if (i > 0 && (ImGui::GetItemRectMax().x + itemGapX + nextBtnW) <= winRight) {
                                            ImGui::SameLine();
                                        }
                                        const bool active = (curTargetInt == kDrsFpsPresets[i]);
                                        if (active) {
                                            ImGui::PushStyleColor(ImGuiCol_Button, pal.accentPrimary);
                                            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pal.accentHover);
                                            ImGui::PushStyleColor(ImGuiCol_Text, pal.textOnAccent);
                                        }
                                        if (ImGui::SmallButton(btnLabel)) {
                                            cfg.drsTargetFps = static_cast<float>(kDrsFpsPresets[i]);
                                            s_drsDragTargetFps = cfg.drsTargetFps;
                                            s_drsDragTargetActive = false;
                                            cfg.save();
                                        }
                                        if (active) ImGui::PopStyleColor(3);
                                    }
                                }

                                static float s_drsDragMinPct = 50.0f;
                                static bool s_drsDragMinActive = false;
                                static float s_drsDragMaxPct = 100.0f;
                                static bool s_drsDragMaxActive = false;
                                if (!s_drsDragMinActive) {
                                    s_drsDragMinPct = std::clamp(cfg.drsMinScale, edpe::kDrsScaleMin, 1.0f) * 100.0f;
                                }
                                if (!s_drsDragMaxActive) {
                                    s_drsDragMaxPct = std::clamp(cfg.drsMaxScale, cfg.drsMinScale, 1.0f) * 100.0f;
                                }

                                const auto minPrevSz = edpe::computeCobraRenderSize(
                                    snap.windowW, snap.windowH,
                                    std::clamp(s_drsDragMinPct * 0.01f, edpe::kDrsScaleMin, 1.0f));
                                char minFmt[48]{};
                                if (minPrevSz.width > 0u && minPrevSz.height > 0u) {
                                    std::snprintf(minFmt, sizeof(minFmt), "%%.0f%%%% (%ux%u)",
                                        minPrevSz.width, minPrevSz.height);
                                } else {
                                    std::snprintf(minFmt, sizeof(minFmt), "%%.0f%%%%");
                                }
                                sliderFloat("DRS Min Scale", &s_drsDragMinPct, 33.3333f, 100.0f, minFmt, mStyle, uiScale);
                                s_drsDragMinActive = ImGui::IsItemActive();
                                if (ImGui::IsItemDeactivatedAfterEdit()) {
                                    cfg.drsMinScale = std::clamp(s_drsDragMinPct * 0.01f, edpe::kDrsScaleMin, 1.0f);
                                    if (cfg.drsMaxScale < cfg.drsMinScale) {
                                        cfg.drsMaxScale = cfg.drsMinScale;
                                        s_drsDragMaxPct = cfg.drsMaxScale * 100.0f;
                                    }
                                    s_drsDragMinActive = false;
                                    cfg.save();
                                }

                                const auto maxPrevSz = edpe::computeCobraRenderSize(
                                    snap.windowW, snap.windowH,
                                    std::clamp(s_drsDragMaxPct * 0.01f, cfg.drsMinScale, 1.0f));
                                char maxFmt[48]{};
                                if (maxPrevSz.width > 0u && maxPrevSz.height > 0u) {
                                    std::snprintf(maxFmt, sizeof(maxFmt), "%%.0f%%%% (%ux%u)",
                                        maxPrevSz.width, maxPrevSz.height);
                                } else {
                                    std::snprintf(maxFmt, sizeof(maxFmt), "%%.0f%%%%");
                                }
                                sliderFloat("DRS Max Scale", &s_drsDragMaxPct, cfg.drsMinScale * 100.0f, 100.0f, maxFmt, mStyle, uiScale);
                                s_drsDragMaxActive = ImGui::IsItemActive();
                                if (ImGui::IsItemDeactivatedAfterEdit()) {
                                    cfg.drsMaxScale = std::clamp(s_drsDragMaxPct * 0.01f, cfg.drsMinScale, 1.0f);
                                    s_drsDragMaxActive = false;
                                    cfg.save();
                                }

                                if (std::fabs(cfg.drsMinScale - 0.50f) > 0.005f ||
                                    std::fabs(cfg.drsMaxScale - 1.00f) > 0.005f) {
                                    if (ImGui::SmallButton("Reset (50%-100%)##DrsRange")) {
                                        cfg.drsMinScale = 0.50f;
                                        cfg.drsMaxScale = 1.00f;
                                        s_drsDragMinPct = 50.0f;
                                        s_drsDragMaxPct = 100.0f;
                                        s_drsDragMinActive = false;
                                        s_drsDragMaxActive = false;
                                        cfg.save();
                                    }
                                }
                            }
                        }

                        ImGui::Spacing();
                        ImGui::Separator();
                        ImGui::Spacing();

                        if (nvidia_active) {
                            const char* preset_items[] = {
                                "Auto (Recommended: K / M / L)",
                                "Preset J (Transformer v1)",
                                "Preset K (Transformer v1)",
                                "Preset L (Transformer v2 - Ultra Perf)",
                                "Preset M (Transformer v2 - Perf)",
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
                            setItemTooltipAllowDisabled("Auto follows NVIDIA DLSS 4.5 defaults (K for DLAA/Quality/Balanced, M for Performance, L for Ultra Performance). Explicit presets apply to all scaling modes.");

                            const edpe::NgxOverrideInfo ov = edpe::NgxContext::get_override_info();
                            const uint32_t effPreset = edpe::NgxContext::get_effective_runtime_preset();
                            const edpe::UpscaleMode activeMode = edpe::NgxContext::get_active_upscale_mode();
                            if (ov.presetOverrideApplied && ov.overriddenPresetValue != 0u) {
                                ImGui::PushStyleColor(ImGuiCol_Text, pal.statusWarn);
                                ImGui::TextWrapped("NVIDIA App Override active: Preset %s%s (disable 'DLSS Override - Model Presets' in NVIDIA App to use EDPE preset).",
                                    edpe::ngxPresetDisplayNameA(ov.overriddenPresetValue),
                                    ov.presetOverrideIsLatest ? " / Latest" : "");
                                ImGui::PopStyleColor();
                            } else if (edpe::NgxContext::is_preset_fallback()) {
                                const char* fbFrom = edpe::ngxPresetDisplayNameA(edpe::NgxContext::get_fallback_requested_preset());
                                ImGui::PushStyleColor(ImGuiCol_Text, pal.statusWarn);
                                if (ov.dlssVersion[0] != '\0') {
                                    ImGui::TextWrapped("DLSS v%s | Active: Preset %s (fallback from Preset %s: unsupported by loaded DLSS DLL)",
                                        ov.dlssVersion,
                                        edpe::ngxPresetDisplayNameA(effPreset),
                                        fbFrom);
                                } else {
                                    ImGui::TextWrapped("Active: Preset %s (fallback from Preset %s: unsupported by loaded DLSS DLL)",
                                        edpe::ngxPresetDisplayNameA(effPreset),
                                        fbFrom);
                                }
                                ImGui::PopStyleColor();
                            } else {
                                const char* autoTag = (curPreset == 0u) ? " (Auto)" : "";
                                if (ov.dlssVersion[0] != '\0') {
                                    ImGui::TextDisabled("DLSS v%s | Active: Preset %s%s",
                                        ov.dlssVersion,
                                        edpe::ngxPresetDisplayNameA(effPreset),
                                        autoTag);
                                } else {
                                    ImGui::TextDisabled("Active: Preset %s%s",
                                        edpe::ngxPresetDisplayNameA(effPreset),
                                        autoTag);
                                }
                                if ((curPreset == 12u || curPreset == 13u) &&
                                    (activeMode == edpe::UpscaleMode::NativeAA || activeMode == edpe::UpscaleMode::Quality)) {
                                    TextDisabledWrapped("Note: Preset L/M is tuned for Performance / Ultra Performance (higher GPU cost on RTX 20/30; may increase edge sharpness at Quality/DLAA).");
                                }
                            }
                        }

                        if (amd_active) {
                            float curFsrVel = upscaler.getFsrVelocityFactor();
                            if (sliderFloat("AMD FSR Velocity Factor", &curFsrVel, 0.0f, 1.0f, "%.2f", mStyle, uiScale)) {
                                upscaler.setFsrVelocityFactor(curFsrVel);
                                cfg.fsrVelocityFactor = upscaler.getFsrVelocityFactor();
                            }
                            if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();
                            if (std::fabs(curFsrVel - edpe::AmdUpscalerBackend::kDefaultVelocityFactor) > 0.005f) {
                                ImGui::SameLine();
                                if (ImGui::SmallButton("Reset##FsrVel")) {
                                    upscaler.setFsrVelocityFactor(edpe::AmdUpscalerBackend::kDefaultVelocityFactor);
                                    cfg.fsrVelocityFactor = upscaler.getFsrVelocityFactor();
                                    cfg.save();
                                }
                            }
                            setItemTooltipAllowDisabled("Controls FSR history weight drop during camera motion. 0.50 (default) balances stability and foliage anti-ghosting; 0.00 keeps maximum history, 1.00 = FSR SDK default.");
                        }

                        if (dittosr_active) {
                            const char* ditto_presets[] = {
                                "Stability (Recommended - Thin-Line Lock)",
                                "Default (DittoSR 0.7.0)",
                                "Motion (Crisp / Fast Response)"
                            };
                            int curPreset = std::clamp(cfg.dittoSrPreset, 0, 2);
                            if (ImGui::Combo("DittoSR Preset", &curPreset, ditto_presets, IM_ARRAYSIZE(ditto_presets))) {
                                cfg.dittoSrPreset = curPreset;
                                cfg.dittoSrFrameWeight = (curPreset == 0) ? 1.00f : (curPreset == 1) ? 2.00f : 3.00f;
                                ContextCensusApplyDittoSrSettings();
                                cfg.save();
                            }
                            setItemTooltipAllowDisabled("Stability protects 1-2px lines and reduces static jitter shimmer. Default uses upstream DittoSR 0.7.0 tuning. Motion prioritizes fast response.");

                            const float presetDefaultFw = (cfg.dittoSrPreset == 0) ? 1.00f : (cfg.dittoSrPreset == 1) ? 2.00f : 3.00f;
                            float curFw = cfg.dittoSrFrameWeight;
                            if (sliderFloat("DittoSR Frame Weight", &curFw, 0.25f, 4.00f, "%.2f", mStyle, uiScale)) {
                                cfg.dittoSrFrameWeight = std::clamp(curFw, 0.25f, 4.00f);
                                ContextCensusApplyDittoSrSettings();
                            }
                            if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();
                            if (std::fabs(curFw - presetDefaultFw) > 0.01f) {
                                ImGui::SameLine();
                                if (ImGui::SmallButton("Reset##DittoFw")) {
                                    cfg.dittoSrFrameWeight = presetDefaultFw;
                                    ContextCensusApplyDittoSrSettings();
                                    cfg.save();
                                }
                            }
                            setItemTooltipAllowDisabled("New frame share multiplier (0.25..4.00). Lower is steadier on 1-2px details; higher is crisper in motion.");

                            const char* sharpen_modes[] = { "CAS (Default)", "RCAS (Robust)", "Off" };
                            int curSm = std::clamp(cfg.dittoSrSharpenMode, 0, 2);
                            if (ImGui::Combo("DittoSR Sharpen Filter", &curSm, sharpen_modes, IM_ARRAYSIZE(sharpen_modes))) {
                                cfg.dittoSrSharpenMode = curSm;
                                ContextCensusApplyDittoSrSettings();
                                cfg.save();
                            }

                            bool autoAs = (cfg.dittoSrAntiShimmer < 0.0f);
                            if (toggleSwitch("DittoSR Anti-Shimmer Auto", &autoAs, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.dittoSrAntiShimmer = autoAs ? -1.0f : 0.60f;
                                ContextCensusApplyDittoSrSettings();
                                cfg.save();
                            }
                            if (!autoAs) {
                                float curAs = std::clamp(cfg.dittoSrAntiShimmer, 0.0f, 0.90f);
                                if (sliderFloat("DittoSR Anti-Shimmer", &curAs, 0.0f, 0.90f, "%.2f", mStyle, uiScale)) {
                                    cfg.dittoSrAntiShimmer = std::clamp(curAs, 0.0f, 0.90f);
                                    ContextCensusApplyDittoSrSettings();
                                }
                                if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();
                            }

                            bool hist10 = cfg.dittoSrHistory10Bit;
                            if (toggleSwitch("DittoSR 10-bit History (RGB10A2)", &hist10, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.dittoSrHistory10Bit = hist10;
                                ContextCensusApplyDittoSrSettings();
                                cfg.save();
                            }
                            setItemTooltipAllowDisabled("Stores temporal history in RGB10A2 (half bandwidth) instead of RGBA16F.");

                        }

                        if (!backend_active) ImGui::BeginDisabled();
                        if (dittosr_active) {
                            float curDSharp = cfg.dittoSrSharpness;
                            if (sliderFloat("DittoSR Sharpness", &curDSharp, 0.0f, 1.0f, "%.2f", mStyle, uiScale)) {
                                cfg.dittoSrSharpness = std::clamp(curDSharp, 0.0f, 1.0f);
                                ContextCensusApplyDittoSrSettings();
                            }
                            if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();
                            if (std::fabs(curDSharp - 0.60f) > 0.005f) {
                                ImGui::SameLine();
                                if (ImGui::SmallButton("Reset##DittoSharp")) {
                                    cfg.dittoSrSharpness = 0.60f;
                                    ContextCensusApplyDittoSrSettings();
                                    cfg.save();
                                }
                            }
                            setItemTooltipAllowDisabled("0.00 = soft, 0.60 = as reconstructed (default, skips CAS pass), 1.00 = sharpened.");
                        } else if (taa_active) {
                            float curRcas = cfg.taaRcasSharpness;
                            if (sliderFloat("Modded TAA RCAS Sharpness", &curRcas, 0.0f, 1.0f, "%.2f", mStyle, uiScale)) {
                                cfg.taaRcasSharpness = std::clamp(curRcas, 0.0f, 1.0f);
                                ContextCensusApplyTaaSettings();
                            }
                            if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();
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
                            if (sliderFloat("Sharpening", &curSharpness, 0.0f, 1.0f, "%.2f", mStyle, uiScale)) {
                                ContextCensusSetSharpness(curSharpness);
                            }
                            if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();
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
                        }
                        if (backend_active) {
                            const auto gfxWarn = edpe::Config::readEliteGraphicsWarnings();
                            if (taa_active) {
                                if (!cfg.hdrInput && gfxWarn.aaMode > 0) {
                                    ImGui::PushStyleColor(ImGuiCol_Text, pal.statusWarn);
                                    ImGui::TextWrapped("Warning: Elite in-game FXAA/SMAA (AAMode=%d) is active on the LDR route. Disable in-game AA to prevent TAA shimmering.", gfxWarn.aaMode);
                                    ImGui::PopStyleColor();
                                }
                                if (gfxWarn.terrainCheckerboard) {
                                    ImGui::PushStyleColor(ImGuiCol_Text, pal.statusWarn);
                                    ImGui::TextWrapped("Warning: TerrainCheckerboardRenderingEnabled is on in Elite's graphics config. Disable it to prevent planetary terrain shimmer.");
                                    ImGui::PopStyleColor();
                                }
                            }
                            const bool isDownscaled =
                                (cached_tel.renderWidth > 0 && cached_tel.outputWidth > 0 &&
                                 cached_tel.renderWidth < cached_tel.outputWidth) ||
                                (gfxWarn.ssaaMultiplier > 0.0f && gfxWarn.ssaaMultiplier < 0.99f);
                            if (isDownscaled && (gfxWarn.aoQuality == 1 || gfxWarn.aoQuality == 2)) {
                                const char* aoLabel = (gfxWarn.aoQuality == 1) ? "Low (0.25x)" : "Medium (0.5x)";
                                ImGui::PushStyleColor(ImGuiCol_Text, pal.statusWarn);
                                ImGui::TextWrapped("Warning: Elite Ambient Occlusion is set to %s while rendering below native resolution. Set in-game Ambient Occlusion to High or Off to avoid blocky shadows on ships and NPCs.", aoLabel);
                                ImGui::PopStyleColor();
                            }
                        }

                        const bool rflowSupported = (taa_active || amd_active);
                        if (!rflowSupported) ImGui::BeginDisabled();
                        {
                            bool rflow = ContextCensusGetResidualFlowEnabled();
                            if (toggleSwitch("Object Motion Anti-Smearing (Residual Flow)", &rflow, mStyle.useSwitches, mStyle, uiScale)) {
                                ContextCensusSetResidualFlowEnabled(rflow);
                                cfg.save();
                            }
                            setItemTooltipAllowDisabled(nvidia_active
                                ? "Bypassed on NVIDIA DLSS: DLSS Transformer resolves moving unvectored objects natively without GPU optical-flow overhead."
                                : (basic_taa_active
                                    ? "Not used by classic TAA. Available for Modded TAA and AMD FSR."
                                    : "Optional GPU optical flow pass for Modded TAA / AMD FSR to reduce smearing on unvectored moving ships/NPCs (adds GPU cost)."));
                        }
                        if (!rflowSupported) ImGui::EndDisabled();
                        if (nvidia_active) {
                            TextDisabledWrapped("Bypassed on NVIDIA DLSS (DLSS Transformer handles dynamic object motion natively).");
                        }

                        if (!backend_active) ImGui::BeginDisabled();
                        {
                            bool stMotion = ContextCensusGetStationMotionEnabled();
                            if (toggleSwitch("Rotating Station Motion Vectors", &stMotion, mStyle.useSwitches, mStyle, uiScale)) {
                                ContextCensusSetStationMotionEnabled(stMotion);
                                cfg.save();
                            }
                            setItemTooltipAllowDisabled(
                                "Tracks rotating Coriolis/Orbis/Ocellus exterior structures in normal space (automatically bypassed when docked, on foot, or in Supercruise).");
                        }
                        if (!backend_active) ImGui::EndDisabled();

                        {
                            bool optStations = cfg.optimizedStationsEnabled;
                            if (toggleSwitch("Optimized Stations (Hangar Culling)", &optStations, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.optimizedStationsEnabled = optStations;
                                edpe::station_opt::setEnabled(optStations);
                                cfg.save();
                            }
                            setItemTooltipAllowDisabled(
                                "Culls exterior geometry and skips the deferred sun lighting pass while docked inside a closed hangar (stations, outposts, fleet carriers).");

                            ImGui::Indent(14.0f * uiScale);
                            if (!cfg.optimizedStationsEnabled) ImGui::BeginDisabled();
                            bool optSunShadows = cfg.optimizedStationSunShadowsEnabled;
                            if (toggleSwitch("Skip Sun Shadow Cascade in Hangar", &optSunShadows, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.optimizedStationSunShadowsEnabled = optSunShadows;
                                edpe::station_opt::setSunShadowsEnabled(optSunShadows);
                                cfg.save();
                            }
                            setItemTooltipAllowDisabled(
                                "Skips the D16 sun shadow cascade draws while sealed inside a closed hangar by clearing the shadow map to occluded depth.");
                            if (!cfg.optimizedStationsEnabled) ImGui::EndDisabled();
                            ImGui::Unindent(14.0f * uiScale);
                        }

                        {
                            static const char* kShadowPrecItems[] = {
                                "Off (16-bit Vanilla)",
                                "24-bit (D24S8)",
                                "32-bit Float (D32F)",
                            };
                            int shadowPrecIdx = std::clamp(cfg.shadowAtlasPrecision, 0, 2);
                            if (ImGui::BeginCombo("Sun Shadow Precision", kShadowPrecItems[shadowPrecIdx])) {
                                for (int i = 0; i < 3; ++i) {
                                    const bool selected = (shadowPrecIdx == i);
                                    if (ImGui::Selectable(kShadowPrecItems[i], selected)) {
                                        if (cfg.shadowAtlasPrecision != i) {
                                            cfg.shadowAtlasPrecision = i;
                                            cfg.save();
                                        }
                                    }
                                    if (selected) {
                                        ImGui::SetItemDefaultFocus();
                                    }
                                }
                                ImGui::EndCombo();
                            }
                            setItemTooltipAllowDisabled(
                                "Upgrades the Pass 06 directional sun-shadow cascade atlas from 16-bit D16_UNORM to 24-bit D24_UNORM_S8_UINT or 32-bit D32_FLOAT to reduce shadow acne and peter-panning. Requires game restart.");
                            if (cfg.shadowAtlasPrecision != cfg.shadowAtlasPrecisionActive) {
                                ImGui::TextDisabled("Restart game to apply Sun Shadow Precision change.");
                            }

                        }

                        if (!backend_active) ImGui::BeginDisabled();
                        float curMipOffset = cfg.mipLodBiasOffset;
                        if (sliderFloat("Texture MIP Bias Offset", &curMipOffset, -2.0f, 2.0f, "%.2f", mStyle, uiScale)) {
                            cfg.mipLodBiasOffset = curMipOffset;
                            ContextCensusRefreshMipLodBias();
                        }
                        if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();
                        if (backend_active && std::fabs(cfg.mipLodBiasOffset) > 0.005f) {
                            ImGui::SameLine();
                            if (ImGui::SmallButton("Reset##MipBias")) {
                                cfg.mipLodBiasOffset = 0.0f;
                                ContextCensusRefreshMipLodBias();
                                cfg.save();
                            }
                        }
                        if (!backend_active) ImGui::EndDisabled();
                        setItemTooltipAllowDisabled("Offsets sampler MipLODBias live at runtime (base = log2(render/output)). Positive (+0.25..+0.75) reduces specular shimmer on rough floors; negative sharpens textures.");
                        if (backend_active) {
                            ImGui::TextDisabled("Active MipLODBias: %.2f (live)", edpe::SamplerBiasManager::instance().getTargetBias());
                        }

                        bool preserve_ui = ContextCensusGetPreserveNativeUi();
                        if (toggleSwitch("Preserve Native UI (Composite in Super Resolution)", &preserve_ui, mStyle.useSwitches, mStyle, uiScale)) {
                            ContextCensusSetPreserveNativeUi(preserve_ui);
                            cfg.save();
                        }
                        TextDisabledWrapped("Composites native-resolution cockpit HUD & UI over reconstructed scene");

                        ImGui::Indent(14.0f * uiScale);
                        if (!preserve_ui) ImGui::BeginDisabled();
                        bool preserve_cockpit_hud = ContextCensusGetPreserveCockpitHud();
                        if (toggleSwitch("Cockpit HUD Preservation", &preserve_cockpit_hud, mStyle.useSwitches, mStyle, uiScale)) {
                            ContextCensusSetPreserveCockpitHud(preserve_cockpit_hud);
                            cfg.save();
                        }
                        TextDisabledWrapped("Separates Pass 35 ship cockpit holographic HUD from the upscaled scene");
                        if (!preserve_ui) ImGui::EndDisabled();
                        ImGui::Unindent(14.0f * uiScale);

                        bool bloom_dither = ContextCensusGetBloomDither();
                        if (toggleSwitch("Smooth Bloom Gradients (Dither)", &bloom_dither, mStyle.useSwitches, mStyle, uiScale)) {
                            ContextCensusSetBloomDither(bloom_dither);
                            cfg.save();
                        }
                        TextDisabledWrapped("Applies temporal TPDF dither before 8-bit output to remove dark bloom banding");
                    }
                    endCard(mStyle, uiScale);
                };

                auto renderFgCard = [&]() {
                    if (!showFgCard) return;
                    if (isDrawer) ++drawerMatchedCards;
                    const char* idxPrefix = (mStyle.cardStyle == CardStyle::Wireframe) ? "02" : nullptr;
                    if (beginCard("card_fg", "Frame Generation", mStyle, uiScale, nullptr, ImVec4(), idxPrefix)) {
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
                        const bool fgAvail[] = { true, amdFgAvail, nvFgAvail };
                        int fgIdx = std::clamp(cfg.frameGenBackend, 0, 2);
                        bool fgChanged = false;
                        if (ImGui::BeginCombo("Frame Gen Backend", fgItems[fgIdx])) {
                            for (int i = 0; i < IM_ARRAYSIZE(fgItems); ++i) {
                                const bool isSelected = (fgIdx == i);
                                const bool isAvail = fgAvail[i];
                                ImGuiSelectableFlags sFlags = isAvail ? ImGuiSelectableFlags_None : ImGuiSelectableFlags_Disabled;
                                if (ImGui::Selectable(fgItems[i], isSelected, sFlags) && isAvail) {
                                    fgIdx = i;
                                    fgChanged = true;
                                }
                                if (!isAvail) {
                                    const wchar_t* reasonW = (i == 1)
                                        ? fgRt.backendUnavailableReason(edpe::FrameGenerationBackend::AmdFsrFg)
                                        : fgRt.backendUnavailableReason(edpe::FrameGenerationBackend::NvidiaDlssG);
                                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                                        ImGui::SetTooltip("%ls", reasonW);
                                    }
                                } else if (isSelected) {
                                    ImGui::SetItemDefaultFocus();
                                }
                            }
                            ImGui::EndCombo();
                        }
                        if (fgChanged) {
                            cfg.frameGenBackend = fgIdx;
                            fgRt.applyConfig(cfg.frameGenBackend, cfg.frameGenMultiplier,
                                             cfg.frameGenDynamicMfg, cfg.frameGenDynamicTargetFps,
                                             cfg.frameGenReflexBoost, cfg.frameGenDlssgPreset);
                            cfg.save();
                            edpe::PerfTracker::instance().updateCachedStats();
                        }

                        if (!amdFgAvail) {
                            TextDisabledWrappedFmt("AMD FSR FG reason: %ls",
                                fgRt.backendUnavailableReason(edpe::FrameGenerationBackend::AmdFsrFg));
                        }
                        if (!nvFgAvail) {
                            TextDisabledWrappedFmt("NVIDIA DLSS-G reason: %ls",
                                fgRt.backendUnavailableReason(edpe::FrameGenerationBackend::NvidiaDlssG));
                        }

                        if (cfg.frameGenBackend == 2) {
                            const char* dlssgPresetItems[] = {
                                "Preset A (Standard)",
                                "Preset B (UI Recomposition)",
                                "Preset C (FG Lite - Default)"
                            };
                            int dlssgPresetIdx = static_cast<int>(edpe::sanitizeDlssgPreset(cfg.frameGenDlssgPreset)) - 1;
                            if (ImGui::Combo("DLSS-G Preset", &dlssgPresetIdx, dlssgPresetItems, IM_ARRAYSIZE(dlssgPresetItems))) {
                                cfg.frameGenDlssgPreset = dlssgPresetIdx + 1;
                                fgRt.applyConfig(cfg.frameGenBackend, cfg.frameGenMultiplier,
                                                 cfg.frameGenDynamicMfg, cfg.frameGenDynamicTargetFps,
                                                 cfg.frameGenReflexBoost, cfg.frameGenDlssgPreset);
                                cfg.save();
                                edpe::PerfTracker::instance().updateCachedStats();
                            }
                            setItemTooltipAllowDisabled(
                                "Preset C (FG Lite - Default): Uses lighter candidate blending for faster Frame Generation and lower latency (disables UI Recomposition).\n"
                                "Preset B (UI Recomposition): Interpolates HUD and 3D scene separately for cleaner UI edges.\n"
                                "Preset A (Standard): Standard DLSS-G model without UI Recomposition or FG Lite.\n"
                                "Note: An explicit NVIDIA App Frame Generation Model Preset override takes priority over EDPE.");

                            const edpe::DlssgPreset activeDlssgPreset =
                                edpe::sanitizeDlssgPreset(static_cast<int>(fgTel.dlssgPreset));
                            if (fgTel.active && cfg.frameGenDlssgPreset == 3 && !fgTel.dlssgPresetHookInstalled) {
                                ImGui::PushStyleColor(ImGuiCol_Text, pal.statusWarn);
                                ImGui::TextWrapped("Preset C hook unavailable; running Preset A / driver default.");
                                ImGui::PopStyleColor();
                            } else {
                                ImGui::TextDisabled("Active DLSS-G Preset: Preset %s",
                                    edpe::dlssgPresetLetter(activeDlssgPreset));
                            }

                            const uint32_t maxExtra = fgTel.maxFramesToGenerate > 0 ? fgTel.maxFramesToGenerate : 1u;
                            if (maxExtra > 1) {
                                int maxMult = static_cast<int>((std::min)(4u, 1u + maxExtra));
                                if (sliderInt("Frame Multiplier", &cfg.frameGenMultiplier, 2, maxMult, "%dx", mStyle, uiScale)) {
                                    fgRt.applyConfig(cfg.frameGenBackend, cfg.frameGenMultiplier,
                                                     cfg.frameGenDynamicMfg, cfg.frameGenDynamicTargetFps,
                                                     cfg.frameGenReflexBoost, cfg.frameGenDlssgPreset);
                                    cfg.save();
                                }
                            } else {
                                ImGui::BeginDisabled();
                                int twoX = 2;
                                sliderInt("Frame Multiplier", &twoX, 2, 2, "2x (GPU max)", mStyle, uiScale);
                                ImGui::EndDisabled();
                            }

                            if (!fgTel.dynamicMfgSupported) ImGui::BeginDisabled();
                            if (toggleSwitch("Dynamic MFG", &cfg.frameGenDynamicMfg, mStyle.useSwitches, mStyle, uiScale)) {
                                fgRt.applyConfig(cfg.frameGenBackend, cfg.frameGenMultiplier,
                                                 cfg.frameGenDynamicMfg, cfg.frameGenDynamicTargetFps,
                                                 cfg.frameGenReflexBoost, cfg.frameGenDlssgPreset);
                                cfg.save();
                            }
                            if (cfg.frameGenDynamicMfg && fgTel.dynamicMfgSupported) {
                                if (ImGui::InputFloat("Dynamic Target FPS (0=Auto)", &cfg.frameGenDynamicTargetFps, 10.0f, 30.0f, "%.0f")) {
                                    if (cfg.frameGenDynamicTargetFps < 0.0f) cfg.frameGenDynamicTargetFps = 0.0f;
                                    fgRt.applyConfig(cfg.frameGenBackend, cfg.frameGenMultiplier,
                                                     cfg.frameGenDynamicMfg, cfg.frameGenDynamicTargetFps,
                                                     cfg.frameGenReflexBoost, cfg.frameGenDlssgPreset);
                                    cfg.save();
                                }
                            }
                            if (!fgTel.dynamicMfgSupported) ImGui::EndDisabled();

                            if (toggleSwitch("NVIDIA Reflex + Boost (Streamline)", &cfg.frameGenReflexBoost, mStyle.useSwitches, mStyle, uiScale)) {
                                fgRt.applyConfig(cfg.frameGenBackend, cfg.frameGenMultiplier,
                                                 cfg.frameGenDynamicMfg, cfg.frameGenDynamicTargetFps,
                                                 cfg.frameGenReflexBoost, cfg.frameGenDlssgPreset);
                                cfg.save();
                            }
                        }

                        if (fgTel.active) {
                            const ImVec4 col = fgTel.pausedForMenu ? pal.statusWarn : pal.statusGood;
                            TextColoredWrapped(col, "Status: %ls", fgTel.statusMessage);
                            ImGui::Text("Rendered FPS: %.1f | Presented FPS: %.1f (+%u/cycle)",
                                        fgTel.renderedFps > 0.0f ? fgTel.renderedFps : cached_tel.fps,
                                        fgTel.presentedFps > 0.0f ? fgTel.presentedFps : cached_tel.fps,
                                        fgTel.generatedFramesThisCycle);
                            ImGui::Text("Total Generated: %llu | D3D12 Copy: %.2f ms | FG Prep: %.2f ms",
                                        static_cast<unsigned long long>(fgTel.totalGeneratedFrames),
                                        fgTel.d3d12CopyMs,
                                        fgTel.d3d12PrepareMs);
                            if (fgTel.inGameVsyncActive) {
                                ImGui::PushStyleColor(ImGuiCol_Text, pal.statusWarn);
                                ImGui::TextWrapped("Warning: In-game Vertical Sync (VSync) is ON. Disable VSync in Elite's Graphics -> Display settings to avoid half-rate / 60 Hz locks with Frame Generation.");
                                ImGui::PopStyleColor();
                            }
                        } else if (fgTel.statusMessage[0] != L'\0' && wcscmp(fgTel.statusMessage, L"Off") != 0) {
                            TextColoredWrapped(pal.statusWarn, "FG Notice: %ls", fgTel.statusMessage);
                        }
                    }
                    endCard(mStyle, uiScale);
                };

                auto renderLimiterCard = [&]() {
                    if (!showLimCard) return;
                    if (isDrawer) ++drawerMatchedCards;
                    const auto pDec = edpe::LatencyManager::instance().lastDecision();
                    char limBadge[24]{};
                    if (pDec.effectiveGameFpsCap >= edpe::FrameLimiter::kMinTargetFps) {
                        if (pDec.vrrCapActive && cfg.gameFpsLimit < edpe::FrameLimiter::kMinTargetFps) {
                            std::snprintf(limBadge, sizeof(limBadge), "VRR %.0f", pDec.effectiveGameFpsCap);
                        } else {
                            std::snprintf(limBadge, sizeof(limBadge), "%.0f FPS", pDec.effectiveGameFpsCap);
                        }
                    } else if (cfg.gameFpsLimit >= edpe::FrameLimiter::kMinTargetFps) {
                        std::snprintf(limBadge, sizeof(limBadge), "%.0f FPS", cfg.gameFpsLimit);
                    } else {
                        std::snprintf(limBadge, sizeof(limBadge), "Off");
                    }
                    const bool badgeActive = (pDec.effectiveGameFpsCap >= edpe::FrameLimiter::kMinTargetFps) ||
                                             (cfg.gameFpsLimit >= edpe::FrameLimiter::kMinTargetFps);
                    const char* idxPrefix = (mStyle.cardStyle == CardStyle::Wireframe) ? "03" : nullptr;
                    if (beginCard("card_fps_lim", "Game FPS Limiter", mStyle, uiScale, limBadge,
                                  badgeActive ? pal.statusGood : pal.textMuted, idxPrefix)) {
                        auto& limiter = edpe::FrameLimiter::instance();
                        int fpsInt = (cfg.gameFpsLimit >= edpe::FrameLimiter::kMinTargetFps)
                            ? static_cast<int>(std::lround(cfg.gameFpsLimit))
                            : 0;
                        if (sliderInt("Game FPS Limit", &fpsInt, 0, 300, fpsInt == 0 ? "Off" : "%d FPS", mStyle, uiScale)) {
                            cfg.gameFpsLimit = (fpsInt <= 0)
                                ? 0.0f
                                : static_cast<float>(std::clamp(fpsInt,
                                    static_cast<int>(edpe::FrameLimiter::kMinTargetFps),
                                    static_cast<int>(edpe::FrameLimiter::kMaxTargetFps)));
                            if (!cfg.frameLimiterVrrAutoCap && cfg.latencyMode == 0 && cfg.frameGenBackend == 0) {
                                limiter.configure(cfg.gameFpsLimit);
                            }
                            edpe::PerfTracker::instance().updateCachedStats();
                        }
                        if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();
                        ImGui::SetItemTooltip("Asynchronous CPU-side limiter after Present() using a high-resolution waitable timer with zero GPU stall. Set 0 = Off. Ctrl+Click to type 0 or 10..500 FPS. When Frame Generation is active, Presented FPS scales by the FG multiplier.");

                        static constexpr int kFpsPresets[] = { 0, 30, 45, 60, 72, 90, 120, 144 };
                        const float winRight = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
                        const float framePadX = ImGui::GetStyle().FramePadding.x;
                        const float itemGapX = ImGui::GetStyle().ItemSpacing.x;
                        for (int i = 0; i < IM_ARRAYSIZE(kFpsPresets); ++i) {
                            char dispBuf[16]{};
                            char btnLabel[24]{};
                            if (kFpsPresets[i] == 0) {
                                std::snprintf(dispBuf, sizeof(dispBuf), "Off");
                                std::snprintf(btnLabel, sizeof(btnLabel), "Off##FpsLim");
                            } else {
                                std::snprintf(dispBuf, sizeof(dispBuf), "%d", kFpsPresets[i]);
                                std::snprintf(btnLabel, sizeof(btnLabel), "%d##FpsLim", kFpsPresets[i]);
                            }
                            const float nextBtnW = ImGui::CalcTextSize(dispBuf).x + framePadX * 2.0f;
                            if (i > 0 && (ImGui::GetItemRectMax().x + itemGapX + nextBtnW) <= winRight) {
                                ImGui::SameLine();
                            }
                            const bool active = (fpsInt == kFpsPresets[i]);
                            if (active) {
                                ImGui::PushStyleColor(ImGuiCol_Button, pal.accentPrimary);
                                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pal.accentHover);
                                ImGui::PushStyleColor(ImGuiCol_Text, pal.textOnAccent);
                            }
                            if (ImGui::SmallButton(btnLabel)) {
                                cfg.gameFpsLimit = static_cast<float>(kFpsPresets[i]);
                                if (!cfg.frameLimiterVrrAutoCap && cfg.latencyMode == 0 && cfg.frameGenBackend == 0) {
                                    limiter.configure(cfg.gameFpsLimit);
                                }
                                cfg.save();
                                edpe::PerfTracker::instance().updateCachedStats();
                            }
                            if (active) ImGui::PopStyleColor(3);
                        }

                        auto& latMgr = edpe::LatencyManager::instance();
                        const edpe::LatencyBackendKind latKind = latMgr.backendKind();
                        const char* latVendorName = (latKind == edpe::LatencyBackendKind::NvidiaReflexD3D11)
                            ? "NVIDIA Reflex"
                            : (latKind == edpe::LatencyBackendKind::AmdAntiLag2D3D11 ? "AMD Anti-Lag 2" : "Low Latency");
                        const auto stats = limiter.getStats();
                        const auto fgNow = edpe::FgRuntime::instance().telemetry();
                        if (pDec.standDown && (cfg.gameFpsLimit >= edpe::FrameLimiter::kMinTargetFps || cfg.frameLimiterVrrAutoCap)) {
                            ImGui::TextColored(pal.statusWarn, "Stand-Down (Loading / Menu / Watchdog)");
                        } else if (pDec.owner == edpe::PacingOwner::VendorD3D11Backend ||
                                   pDec.owner == edpe::PacingOwner::StreamlineReflex) {
                            if (pDec.effectiveGameFpsCap >= edpe::FrameLimiter::kMinTargetFps) {
                                const char* pacingName = (pDec.owner == edpe::PacingOwner::StreamlineReflex)
                                    ? "Streamline Reflex"
                                    : latVendorName;
                                ImGui::TextColored(pal.statusGood,
                                    "Active: %.1f Game FPS (Paced by %s)",
                                    pDec.effectiveGameFpsCap, pacingName);
                            } else {
                                TextDisabledWrapped("Off: game submits frames uncapped (subject to VSync / FG / driver caps).");
                            }
                        } else if (stats.enabled) {
                            if (stats.lastFrameOverrun) {
                                ImGui::TextColored(pal.statusWarn,
                                    "Active: %.1f Game FPS | Below target (GPU/CPU bound)",
                                    stats.targetFps);
                            } else {
                                ImGui::TextColored(pal.statusGood,
                                    "Active: %.1f Game FPS (%.2f ms) | Wait: %.2f ms | %s Timer",
                                    stats.targetFps, stats.targetFrameTimeMs, stats.lastWaitMs,
                                    stats.highResTimer ? "High-Res" : "Standard");
                            }
                        } else if (cfg.gameFpsLimit <= 0.0f && !cfg.frameLimiterVrrAutoCap) {
                            TextDisabledWrapped("Off: game submits frames uncapped (subject to VSync / FG / driver caps).");
                        }
                        const float shownCap = (pDec.effectiveGameFpsCap >= edpe::FrameLimiter::kMinTargetFps)
                            ? pDec.effectiveGameFpsCap
                            : stats.targetFps;
                        if (!pDec.standDown && shownCap >= edpe::FrameLimiter::kMinTargetFps &&
                            fgNow.active && !fgNow.pausedForMenu && fgNow.generatedFramesThisCycle > 0) {
                            const uint32_t mult = (fgNow.presentedFramesThisCycle > 0)
                                                      ? fgNow.presentedFramesThisCycle
                                                      : (1u + fgNow.generatedFramesThisCycle);
                            ImGui::TextDisabled("Target Presented (+FG x%u): ~%.1f FPS",
                                mult, shownCap * static_cast<float>(mult));
                        }

                        ImGui::Spacing();
                        ImGui::Separator();
                        ImGui::Spacing();

                        // --- VRR Auto-Cap & Stand-Down ---
                        if (toggleSwitch("VRR Auto-Cap (Below Display Hz)", &cfg.frameLimiterVrrAutoCap, mStyle.useSwitches, mStyle, uiScale)) {
                            cfg.save();
                            edpe::PerfTracker::instance().updateCachedStats();
                        }
                        if (cfg.frameLimiterVrrAutoCap) {
                            const float hz = limiter.cachedRefreshHz();
                            const uint32_t mult = (fgNow.presentedFramesThisCycle > 0) ? fgNow.presentedFramesThisCycle : 1u;
                            const auto vrrRes = edpe::FrameLimiter::computeEffectiveCap(
                                cfg.gameFpsLimit, true, hz, fgNow.active, mult, cfg.frameGenDynamicMfg);
                            if (vrrRes.vrrCapActive) {
                                if (fgNow.active && !cfg.frameGenDynamicMfg && mult > 1u) {
                                    ImGui::TextColored(pal.statusGood, "VRR Cap: %.0f Game -> %.0f FG @ %.0f Hz",
                                        vrrRes.effectiveGameFps,
                                        vrrRes.effectiveGameFps * static_cast<float>(mult),
                                        hz);
                                } else if (!fgNow.active &&
                                           cfg.gameFpsLimit >= edpe::FrameLimiter::kMinTargetFps &&
                                           cfg.gameFpsLimit < vrrRes.vrrPresentedCap) {
                                    ImGui::TextColored(pal.statusGood, "VRR Cap: %.0f FPS (manual cap < %.0f VRR) @ %.0f Hz",
                                        cfg.gameFpsLimit, vrrRes.vrrPresentedCap, hz);
                                } else {
                                    ImGui::TextColored(pal.statusGood, "VRR Cap: %.0f FPS @ %.0f Hz",
                                        vrrRes.vrrPresentedCap, hz);
                                }
                            } else {
                                ImGui::TextDisabled("VRR Auto-Cap: fallback to manual cap (refresh < 48 Hz or unknown)");
                            }
                        }
                        if (toggleSwitch("Stand-Down Pacing on Loading / Menus", &cfg.frameLimiterStandDownOnLoading, mStyle.useSwitches, mStyle, uiScale)) {
                            cfg.save();
                        }

                        ImGui::Spacing();
                        ImGui::Separator();
                        ImGui::Spacing();

                        // --- Vendor Low Latency (NVIDIA Reflex / AMD Anti-Lag 2 / Intel XeLL D3D12) ---
                        const bool latAvail = latMgr.isBackendAvailable();
                        const bool anyLatAvail = latAvail || fgNow.amdAntiLag2Dx12Available || fgNow.intelXeLLAvailable;
                        const char* displayLatVendor = latVendorName;
                        if (!latAvail) {
                            if (fgNow.amdAntiLag2Dx12Available) {
                                displayLatVendor = "AMD Anti-Lag 2 DX12";
                            } else if (fgNow.intelXeLLAvailable) {
                                displayLatVendor = "Intel XeLL DX12";
                            }
                        }
                        char latLabel[64]{};
                        std::snprintf(latLabel, sizeof(latLabel), "Low Latency (%s)", displayLatVendor);
                        const bool isTwoStateBackend = (latKind == edpe::LatencyBackendKind::AmdAntiLag2D3D11) ||
                                                       (!latAvail && (fgNow.amdAntiLag2Dx12Available || fgNow.intelXeLLAvailable));
                        if (!anyLatAvail) ImGui::BeginDisabled();
                        if (isTwoStateBackend) {
                            const char* amdModes[] = { "Off", "On" };
                            int latModeIdx = (cfg.latencyMode > 0) ? 1 : 0;
                            if (ImGui::Combo(latLabel, &latModeIdx, amdModes, IM_ARRAYSIZE(amdModes))) {
                                cfg.latencyMode = latModeIdx;
                                cfg.save();
                                edpe::PerfTracker::instance().updateCachedStats();
                            }
                        } else {
                            const char* latModes[] = { "Off", "On", "On + Boost" };
                            int latModeIdx = std::clamp(cfg.latencyMode, 0, 2);
                            if (ImGui::Combo(latLabel, &latModeIdx, latModes, IM_ARRAYSIZE(latModes))) {
                                cfg.latencyMode = latModeIdx;
                                if (cfg.latencyMode == 2 && !cfg.frameGenReflexBoost) {
                                    cfg.frameGenReflexBoost = true;
                                    edpe::FgRuntime::instance().applyConfig(
                                        cfg.frameGenBackend, cfg.frameGenMultiplier,
                                        cfg.frameGenDynamicMfg, cfg.frameGenDynamicTargetFps,
                                        cfg.frameGenReflexBoost, cfg.frameGenDlssgPreset);
                                }
                                cfg.save();
                                edpe::PerfTracker::instance().updateCachedStats();
                            }
                        }
                        if (!anyLatAvail) {
                            ImGui::EndDisabled();
                            char reasonUtf8[192]{};
                            WideCharToMultiByte(CP_UTF8, 0, latMgr.backendUnavailableReason(), -1,
                                reasonUtf8, sizeof(reasonUtf8), nullptr, nullptr);
                            setItemTooltipAllowDisabled(reasonUtf8[0] ? reasonUtf8 : "Low Latency backend unavailable on this GPU/runtime.");
                            TextDisabledWrapped(reasonUtf8[0] ? reasonUtf8 : "Low Latency unavailable.");
                        } else if (fgNow.intelXeLLActive) {
                            ImGui::TextColored(pal.statusGood, "Intel XeLL (D3D12): Active (FG-coupled)");
                        } else if (fgNow.intelXeLLAvailable) {
                            ImGui::TextDisabled("Intel XeLL (D3D12): Ready (requires Low Latency On + active D3D12 FG)");
                        }

                        // --- Windows-Only D3D11 Flip Model & Max Frame Latency ---
                        const bool isWineRuntime = edpe::isRunningUnderWine();
                        const bool rdocLoaded = (GetModuleHandleW(L"renderdoc.dll") != nullptr);
                        const bool winOnlyBlocked = isWineRuntime || rdocLoaded;
                        const bool flipSystemSupported = edpe::isCurrentSystemD3d11FlipSupported(isWineRuntime, rdocLoaded);
                        if (!flipSystemSupported) ImGui::BeginDisabled();
                        if (toggleSwitch("D3D11 Flip Model (Borderless) [Windows-Only]", &cfg.latencyD3d11FlipModel, mStyle.useSwitches, mStyle, uiScale)) {
                            cfg.save();
                        }
                        if (cfg.latencyD3d11FlipModel && flipSystemSupported) {
                            if (toggleSwitch("Waitable SwapChain (Borderless) [Windows-Only]", &cfg.latencyWaitableSwapChain, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.save();
                            }
                            setItemTooltipAllowDisabled(
                                "Opt-in DXGI waitable object backpressure (requires restart). "
                                "Borderless only: blocks Exclusive Fullscreen. Auto-stands down under FG, Reflex, Anti-Lag 2, XeLL, Wine, or RenderDoc.");
                            const char* bufItems[] = { "2 Buffers (Lowest Latency)", "3 Buffers (Smoother)" };
                            int bufIdx = (cfg.latencyFlipBufferCount >= 3u) ? 1 : 0;
                            if (ImGui::Combo("Flip Buffers", &bufIdx, bufItems, IM_ARRAYSIZE(bufItems))) {
                                cfg.latencyFlipBufferCount = (bufIdx == 1) ? 3u : 2u;
                                cfg.save();
                            }
                        }
                        if (flipSystemSupported) {
                            ImGui::TextDisabled("Restart required for D3D11 Flip Model swapchain changes.");
                        }
                        if (!flipSystemSupported) {
                            ImGui::EndDisabled();
                            TextDisabledWrapped(winOnlyBlocked
                                ? "D3D11 Flip Model bypassed under Wine/Proton or RenderDoc."
                                : "D3D11 Flip Model requires Windows 10 1607 (build 14393) or newer.");
                        }
                        if (winOnlyBlocked) ImGui::BeginDisabled();
                        const char* maxLatItems[] = { "Game Default", "1 (Min Queue)", "2", "3" };
                        int maxLatIdx = static_cast<int>(std::clamp(cfg.latencyMaxFrameLatency, 0u, 3u));
                        if (ImGui::Combo("Max Frame Latency [Windows-Only]", &maxLatIdx, maxLatItems, IM_ARRAYSIZE(maxLatItems))) {
                            cfg.latencyMaxFrameLatency = static_cast<unsigned>(maxLatIdx);
                            edpe::MaxFrameLatencyController::instance().setConfiguredLatency(cfg.latencyMaxFrameLatency);
                            cfg.save();
                            edpe::PerfTracker::instance().updateCachedStats();
                        }
                        if (winOnlyBlocked) {
                            ImGui::EndDisabled();
                            TextDisabledWrapped("Max Frame Latency bypassed under Wine/Proton or RenderDoc.");
                        }
                    }
                    endCard(mStyle, uiScale);
                };

                if (!isDrawer && mStyle.menuLayout == MenuLayout::BottomDeck &&
                    ImGui::BeginTable("##DeckCols", 3, ImGuiTableFlags_SizingStretchSame)) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0); renderUpscalerCard();
                    ImGui::TableSetColumnIndex(1); renderFgCard();
                    ImGui::TableSetColumnIndex(2); renderLimiterCard();
                    ImGui::EndTable();
                } else if (!isDrawer && mStyle.menuLayout == MenuLayout::Bento) {
                    renderUpscalerCard();
                    if (ImGui::BeginTable("##BentoCols", 2, ImGuiTableFlags_SizingStretchSame)) {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0); renderFgCard();
                        ImGui::TableSetColumnIndex(1); renderLimiterCard();
                        ImGui::EndTable();
                    }
                } else {
                    renderUpscalerCard();
                    renderFgCard();
                    renderLimiterCard();
                }
            }

            // =========================================================================
            // TAB: NEURAL RENDERING (DLSS 5 NR — clickable only when nvngx_dlssnr.dll is available)
            // =========================================================================
            if (nrTabState.clickable && (isDrawer || ui.active_tab == edpe::kUiTabNeuralRendering)) {
                const bool showNrSettingsCard = matchesFilter("neural rendering dlss 5 nr nvngx pipeline stage hook point detail stability style preset intensity local structure tone reset");
                const bool showNrStatusCard = matchesFilter("neural rendering dlss 5 nr status telemetry probe retry nvngx dll version");
                drawDrawerSection("NEURAL RENDERING", showNrSettingsCard || showNrStatusCard);

                auto renderNrSettingsCard = [&]() {
                    if (!showNrSettingsCard) return;
                    if (isDrawer) ++drawerMatchedCards;
                    if (beginCard("card_neural_rendering", "NVIDIA DLSS 5 Neural Rendering", mStyle, uiScale)) {
                        if (toggleSwitch("Enable DLSS 5 Neural Rendering", &cfg.neuralRenderingEnabled, mStyle.useSwitches, mStyle, uiScale)) {
                            if (cfg.neuralRenderingEnabled) {
                                edpe::NvidiaDlssNrBackend::instance().clearFaultAndRetry();
                            } else {
                                edpe::NvidiaDlssNrBackend::instance().deactivateFeature();
                            }
                            cfg.save();
                        }
                        setItemTooltipWrappedAllowDisabled(
                            "Applies user-staged NVIDIA DLSS 5 Neural Rendering (nvngx_dlssnr.dll) before HUD compositing. Opt-in and fail-open.");

                        const bool nrControlsDisabled = !cfg.neuralRenderingEnabled;
                        if (nrControlsDisabled) ImGui::BeginDisabled(true);

                        static const char* const kNrHookItems[] = {
                            "Pre-Upscale (Render Res - Faster)",
                            "Post-Upscale (Output Res - Sharper)"
                        };
                        if (ImGui::Combo("Pipeline Stage", &cfg.neuralRenderingHookPoint, kNrHookItems, IM_ARRAYSIZE(kNrHookItems))) {
                            cfg.neuralRenderingHookPoint = std::clamp(cfg.neuralRenderingHookPoint, 0, 1);
                            cfg.save();
                        }
                        setItemTooltipWrappedAllowDisabled(
                            "Pre-Upscale runs at internal render resolution for lower GPU cost; Post-Upscale runs at full output resolution before HUD.");

                        static const char* const kNrStabItems[] = { "Off", "Auto", "Always" };
                        if (ImGui::Combo("Detail Stability", &cfg.neuralRenderingDetailStability, kNrStabItems, IM_ARRAYSIZE(kNrStabItems))) {
                            cfg.neuralRenderingDetailStability = std::clamp(cfg.neuralRenderingDetailStability, 0, 2);
                            cfg.save();
                        }
                        setItemTooltipWrappedAllowDisabled(
                            "Temporal stabilization for fine textures and edges. Auto enables it on Post-Upscale; Always enables it on both stages.");

                        static const char* const kNrStyleItems[] = { "Default", "Natural", "Cinematic" };
                        if (ImGui::Combo("Style", &cfg.neuralRenderingStyle, kNrStyleItems, IM_ARRAYSIZE(kNrStyleItems))) {
                            cfg.neuralRenderingStyle = std::clamp(cfg.neuralRenderingStyle, 0, 2);
                            cfg.save();
                        }
                        setItemTooltipWrappedAllowDisabled(
                            "Selects the DLSS 5 Neural Rendering tonal and contrast profile (Default = strongest local contrast, Natural = balanced, Cinematic = softer highlights).");

                        static const char* const kNrPresetItems[] = { "Preset 0 (Default)", "Preset 1", "Preset 2", "Preset 3" };
                        if (ImGui::Combo("Preset", &cfg.neuralRenderingPreset, kNrPresetItems, IM_ARRAYSIZE(kNrPresetItems))) {
                            cfg.neuralRenderingPreset = std::clamp(cfg.neuralRenderingPreset, 0, 3);
                            cfg.save();
                        }
                        setItemTooltipWrappedAllowDisabled(
                            "Selects the internal NGX Neural Rendering model preset (0..3).");

                        static float s_nrIntensityEdit = -1.0f;
                        static float s_nrStructEdit = -1.0f;
                        static float s_nrToneEdit = -1.0f;
                        if (s_nrIntensityEdit < 0.0f) s_nrIntensityEdit = cfg.neuralRenderingIntensity;
                        if (s_nrStructEdit < 0.0f) s_nrStructEdit = cfg.neuralRenderingLocalStructure;
                        if (s_nrToneEdit < 0.0f) s_nrToneEdit = cfg.neuralRenderingLocalTone;

                        sliderFloat("Intensity", &s_nrIntensityEdit, 0.0f, 2.0f, "%.2f", mStyle, uiScale);
                        if (ImGui::IsItemDeactivatedAfterEdit()) {
                            s_nrIntensityEdit = std::clamp(s_nrIntensityEdit, 0.0f, 2.0f);
                            cfg.neuralRenderingIntensity = s_nrIntensityEdit;
                            cfg.save();
                        } else if (!ImGui::IsItemActive()) {
                            s_nrIntensityEdit = cfg.neuralRenderingIntensity;
                        }
                        setItemTooltipWrappedAllowDisabled(
                            "Overall strength of Neural Rendering enhancement (1.00 = default). Applied when you release the slider.");

                        sliderFloat("Local Structure", &s_nrStructEdit, 0.0f, 2.0f, "%.2f", mStyle, uiScale);
                        if (ImGui::IsItemDeactivatedAfterEdit()) {
                            s_nrStructEdit = std::clamp(s_nrStructEdit, 0.0f, 2.0f);
                            cfg.neuralRenderingLocalStructure = s_nrStructEdit;
                            cfg.save();
                        } else if (!ImGui::IsItemActive()) {
                            s_nrStructEdit = cfg.neuralRenderingLocalStructure;
                        }
                        setItemTooltipWrappedAllowDisabled(
                            "Controls micro-detail and surface texture emphasis (1.00 = default). Applied when you release the slider.");

                        sliderFloat("Local Tone", &s_nrToneEdit, 0.0f, 2.0f, "%.2f", mStyle, uiScale);
                        if (ImGui::IsItemDeactivatedAfterEdit()) {
                            s_nrToneEdit = std::clamp(s_nrToneEdit, 0.0f, 2.0f);
                            cfg.neuralRenderingLocalTone = s_nrToneEdit;
                            cfg.save();
                        } else if (!ImGui::IsItemActive()) {
                            s_nrToneEdit = cfg.neuralRenderingLocalTone;
                        }
                        setItemTooltipWrappedAllowDisabled(
                            "Controls local tonal contrast and lighting micro-balance (1.00 = default). Applied when you release the slider.");

                        ImGui::Spacing();
                        if (ImGui::Button("Reset Defaults")) {
                            cfg.neuralRenderingHookPoint = 0;
                            cfg.neuralRenderingDetailStability = 1;
                            cfg.neuralRenderingStyle = 0;
                            cfg.neuralRenderingPreset = 0;
                            cfg.neuralRenderingIntensity = 1.0f;
                            cfg.neuralRenderingLocalStructure = 1.0f;
                            cfg.neuralRenderingLocalTone = 1.0f;
                            s_nrIntensityEdit = 1.0f;
                            s_nrStructEdit = 1.0f;
                            s_nrToneEdit = 1.0f;
                            cfg.save();
                        }
                        setItemTooltipWrappedAllowDisabled(
                            "Restores all Neural Rendering stage, style, preset, and slider settings to their defaults.");

                        if (nrControlsDisabled) ImGui::EndDisabled();
                    }
                    endCard(mStyle, uiScale);
                };

                auto renderNrStatusCard = [&]() {
                    if (!showNrStatusCard) return;
                    if (isDrawer) ++drawerMatchedCards;
                    if (beginCard("card_neural_rendering_status", "Neural Rendering Status", mStyle, uiScale)) {
                        const auto nrSnap = edpe::NvidiaDlssNrBackend::instance().statusSnapshot();
                        const char* statusText = "Disabled";
                        ImVec4 statusCol = pal.textSecondary;
                        if (nrSnap.initialized) {
                            statusText = "Active";
                            statusCol = pal.statusGood;
                        } else if (nrSnap.faulted) {
                            statusText = "Faulted (Fail-Open)";
                            statusCol = pal.statusCrit;
                        } else if (cfg.neuralRenderingEnabled) {
                            statusText = "Standby (Waiting for Frame)";
                            statusCol = pal.statusWarn;
                        }

                        ImGui::TextUnformatted("Status:");
                        ImGui::SameLine();
                        ImGui::TextColored(statusCol, "%s", statusText);

                        if (nrSnap.initialized) {
                            ImGui::TextDisabled("Resolution: %ux%u  |  GPU: %.2f ms",
                                nrSnap.activeWidth,
                                nrSnap.activeHeight,
                                nrSnap.lastGpuTimeMs);
                        }

                        const char* dllVer = (nrSnap.detectedDllVersion[0] != '\0')
                            ? nrSnap.detectedDllVersion
                            : nrAvail.detectedDllVersion;
                        if (dllVer && dllVer[0] != '\0') {
                            ImGui::TextDisabled("Library: nvngx_dlssnr.dll (v%s)", dllVer);
                        } else {
                            ImGui::TextDisabled("Library: nvngx_dlssnr.dll (detected)");
                        }

                        if (nrSnap.faulted && nrSnap.unavailableReason[0] != '\0') {
                            ImGui::PushStyleColor(ImGuiCol_Text, pal.statusWarn);
                            ImGui::TextWrapped("%s", nrSnap.unavailableReason);
                            ImGui::PopStyleColor();
                        }

                        static std::string s_nrProbeSummary;
                        if (nrSnap.faulted || devMode) {
                            ImGui::Spacing();
                            const char* actionLabel = nrSnap.faulted ? "Retry Neural Rendering" : "Re-check DLL (DEV)";
                            if (ImGui::SmallButton(actionLabel)) {
                                std::string reqUtf8;
                                if (!cfg.neuralRenderingLibraryPath.empty()) {
                                    const int n = WideCharToMultiByte(
                                        CP_UTF8, 0, cfg.neuralRenderingLibraryPath.c_str(), -1, nullptr, 0, nullptr, nullptr);
                                    if (n > 1) {
                                        reqUtf8.resize(static_cast<size_t>(n - 1));
                                        WideCharToMultiByte(
                                            CP_UTF8, 0, cfg.neuralRenderingLibraryPath.c_str(), -1,
                                            reqUtf8.data(), n, nullptr, nullptr);
                                    }
                                }
                                const auto refreshed = edpe::NvidiaDlssNrBackend::instance().refreshAvailabilityCache(
                                    reqUtf8, edpe::isRunningUnderWine());
                                if (cfg.neuralRenderingEnabled && refreshed.available) {
                                    edpe::NvidiaDlssNrBackend::instance().clearFaultAndRetry();
                                }
                                if (refreshed.available) {
                                    const std::string verStr = refreshed.detectedDllVersion[0] != '\0'
                                        ? std::string(refreshed.detectedDllVersion)
                                        : std::string("unknown");
                                    s_nrProbeSummary = "Found (" + verStr + "): " + std::string(refreshed.resolvedPath);
                                } else {
                                    s_nrProbeSummary = refreshed.unavailableReason;
                                }
                            }
                        }

                        if (devMode) {
                            ImGui::Spacing();
                            ImGui::Separator();
                            ImGui::TextDisabled("DEV (%s): Eval=%llu | Skip=%llu",
                                nrSnap.usingDirectNgx ? "Direct NGX F18" : "C-ABI/Idle",
                                static_cast<unsigned long long>(nrSnap.evaluatedFrames),
                                static_cast<unsigned long long>(nrSnap.skippedInvalidFrames));
                            const char* resolvedPath = (nrSnap.resolvedPath[0] != '\0')
                                ? nrSnap.resolvedPath
                                : nrAvail.resolvedPath;
                            if (resolvedPath && resolvedPath[0] != '\0') {
                                TextDisabledWrapped(resolvedPath);
                            }
                            if (!s_nrProbeSummary.empty()) {
                                TextDisabledWrapped(s_nrProbeSummary.c_str());
                            }
                            if (!nrSnap.faulted && nrSnap.unavailableReason[0] != '\0') {
                                TextDisabledWrapped(nrSnap.unavailableReason);
                            }
                        }
                    }
                    endCard(mStyle, uiScale);
                };

                if (!isDrawer &&
                    (mStyle.menuLayout == MenuLayout::Bento || mStyle.menuLayout == MenuLayout::BottomDeck) &&
                    showNrSettingsCard && showNrStatusCard &&
                    ImGui::BeginTable("##NrCols", 2, ImGuiTableFlags_SizingStretchSame)) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0); renderNrSettingsCard();
                    ImGui::TableSetColumnIndex(1); renderNrStatusCard();
                    ImGui::EndTable();
                } else {
                    renderNrSettingsCard();
                    renderNrStatusCard();
                }
            }

            // =========================================================================
            // TAB 2: HUD & VISUALS
            // =========================================================================
            if ((isDrawer || ui.active_tab == 1)) {
                const bool showTonemapCard = matchesFilter("ingame cockpit hud tonemapping uilayer brightness contrast gamma backdrop atten");
                const bool showEdhmCompatCard = matchesFilter("edhm 3dmigoto hud compatibility fallback structural frosted custom shaders");
                const bool showDancerCard = matchesFilter("dancer gangnam loading screen hologram spin speed");
                const bool showDiscordCard = matchesFilter("discord rpc rich presence activity status details upscaler");
                const bool showUpdateCard = matchesFilter("update notification version github nexus download f1 check");
                drawDrawerSection("HUD & VISUALS", showTonemapCard || showEdhmCompatCard || showDancerCard || showDiscordCard || showUpdateCard);

                if (showTonemapCard) {
                    if (isDrawer) ++drawerMatchedCards;
                    if (beginCard("card_tonemap", "In-Game HUD Tonemapping (UiLayer)", mStyle, uiScale)) {
                        const bool preserveUiActive = ContextCensusGetPreserveNativeUi();
                        if (!preserveUiActive) {
                            ImGui::PushStyleColor(ImGuiCol_Text, pal.statusWarn);
                            ImGui::TextWrapped("Enable 'Preserve Native UI' in Upscaling & FPS for tonemapping to apply.");
                            ImGui::PopStyleColor();
                        } else {
                            TextDisabledWrapped("Tunes native Elite Dangerous UI & cockpit HUD compositing when Preserve Native UI is active.");
                        }
                        if (!preserveUiActive) ImGui::BeginDisabled();
                        auto tuning = edpe::UiLayer::instance().getTonemapTuning();
                        bool changed = false;
                        changed |= sliderFloat("UI Brightness", &tuning.uiBrightness, 0.50f, 1.50f, "%.2f", mStyle, uiScale);
                        changed |= sliderFloat("UI Contrast (Gamma)", &tuning.uiGamma, 0.60f, 1.60f, "%.2f", mStyle, uiScale);
                        changed |= sliderFloat("Backdrop Brightness", &tuning.bgBrightness, 0.20f, 1.50f, "%.2f", mStyle, uiScale);
                        changed |= sliderFloat("Backdrop Contrast (Gamma)", &tuning.bgGamma, 0.50f, 2.00f, "%.2f", mStyle, uiScale);
                        changed |= sliderFloat("Backdrop Atten Gamma", &tuning.bgAttenGamma, 0.10f, 3.00f, "%.2f", mStyle, uiScale);
                        if (ImGui::Button("Reset HUD Tonemap Defaults")) {
                            tuning = edpe::UiLayer::TonemapTuning{};
                            changed = true;
                        }
                        if (changed) {
                            edpe::UiLayer::instance().setTonemapTuning(tuning);
                        }
                        if (!preserveUiActive) ImGui::EndDisabled();
                    }
                    endCard(mStyle, uiScale);
                }

                if (showEdhmCompatCard) {
                    if (isDrawer) ++drawerMatchedCards;
                    if (beginCard("card_edhm_compat", "EDHM / Mod HUD Compatibility", mStyle, uiScale)) {
                        const auto ecoSnap = edpe::mod_compat::getSnapshot();
                        TextDisabledWrapped("Keeps Preserve Native UI crisp when EDHM / 3Dmigoto replaces cockpit HUD pixel shaders.");
                        static const char* const kEdhmModes[] = { "Auto (when EDHM detected)", "Force On", "Off (exact hashes only)" };
                        int edhmMode = std::clamp(cfg.edhmCompatMode, 0, 2);
                        if (ImGui::Combo("EDHM Tier-1 Fallback", &edhmMode, kEdhmModes, IM_ARRAYSIZE(kEdhmModes))) {
                            cfg.edhmCompatMode = edhmMode;
                            const bool tier1ActiveAfter =
                                (edhmMode != static_cast<int>(edpe::mod_compat::EdhmCompatMode::Off)) &&
                                ecoSnap.edhmTier1Active;
                            edpe::mod_compat::recordHudCompatState(
                                static_cast<edpe::mod_compat::EdhmCompatMode>(edhmMode),
                                tier1ActiveAfter,
                                cfg.structuralHudMatch);
                            cfg.save();
                        }
                        bool structMatch = cfg.structuralHudMatch;
                        if (toggleSwitch("VIS-04 Structural HUD Match & Blurred Backdrop Filter", &structMatch, mStyle.useSwitches, mStyle, uiScale)) {
                            cfg.structuralHudMatch = structMatch;
                            edpe::mod_compat::recordHudCompatState(
                                static_cast<edpe::mod_compat::EdhmCompatMode>(cfg.edhmCompatMode),
                                ecoSnap.edhmTier1Active,
                                structMatch);
                            cfg.save();
                        }
                        ImGui::TextDisabled("EDHM: %s | Tier-1 Fallback: %s",
                            ecoSnap.edhmDetected ? "detected" : "not detected",
                            ecoSnap.edhmTier1Active ? "active" : "idle");
                        if (!cfg.customHudAllowlist.empty()) {
                            ImGui::TextDisabled("Custom [HUD] allowlist: %zu PS, %zu VS",
                                cfg.customHudAllowlist.pixelShaders.size(),
                                cfg.customHudAllowlist.vertexShaders.size());
                        }
                    }
                    endCard(mStyle, uiScale);
                }

                if (showDancerCard) {
                    if (isDrawer) ++drawerMatchedCards;
                    if (beginCard("card_dancer", "Loading Screen Dancer", mStyle, uiScale)) {
                        auto& dancer = edpe::LoadingMeshReplacer::instance();
                        bool dancerEnabled = cfg.loadingScreenDancer;
                        if (toggleSwitch("Enable Gangnam Style Loading Character", &dancerEnabled, mStyle.useSwitches, mStyle, uiScale)) {
                            cfg.loadingScreenDancer = dancerEnabled;
                            dancer.setEnabled(dancerEnabled);
                            cfg.save();
                        }
                        if (!dancerEnabled) ImGui::BeginDisabled();
                        bool dancerSpin = cfg.loadingScreenDancerSpin;
                        if (toggleSwitch("Keep Native Turntable Spin", &dancerSpin, mStyle.useSwitches, mStyle, uiScale)) {
                            cfg.loadingScreenDancerSpin = dancerSpin;
                            dancer.setUseGameSpin(dancerSpin);
                            cfg.save();
                        }
                        bool allHolo = cfg.loadingScreenDancerAllHolograms;
                        if (toggleSwitch("Replace All Holograms (Ships / Suits)", &allHolo, mStyle.useSwitches, mStyle, uiScale)) {
                            cfg.loadingScreenDancerAllHolograms = allHolo;
                            dancer.setReplaceAllHolograms(allHolo);
                            cfg.save();
                        }
                        float speed = cfg.loadingScreenDancerSpeed;
                        if (sliderFloat("Animation Speed", &speed, 0.25f, 2.50f, "%.2fx", mStyle, uiScale)) {
                            cfg.loadingScreenDancerSpeed = speed;
                            dancer.setAnimSpeed(speed);
                        }
                        if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();
                        if (!dancerEnabled) ImGui::EndDisabled();
                        ImGui::TextDisabled("Replaced draws: %llu (asset: %s)",
                            static_cast<unsigned long long>(dancer.replacedDrawCount()),
                            dancer.isAssetReady() ? "loaded" : "idle");
                    }
                    endCard(mStyle, uiScale);
                }

                if (showDiscordCard) {
                    if (isDrawer) ++drawerMatchedCards;
                    auto& rpc = edpe::DiscordRpc::instance();
                    const edpe::DiscordRpcStatus rpcStatus = rpc.status();
                    const ImVec4 rpcBadgeCol =
                        (rpcStatus == edpe::DiscordRpcStatus::Connected) ? pal.statusGood :
                        (rpcStatus == edpe::DiscordRpcStatus::WaitingForDiscord) ? pal.statusWarn :
                        pal.textMuted;
                    if (beginCard("card_discord_rpc", "Discord Rich Presence", mStyle, uiScale, rpc.statusText(), rpcBadgeCol)) {
                        auto buildDiscordPresence = [&]() {
                            const auto& diag = upscaler.getDiagnostics();
                            const auto fgTel = edpe::FgRuntime::instance().telemetry();
                            edpe::DiscordPresenceInfo info;
                            info.enabled = cfg.discordRpcEnabled;
                            info.showDetails = cfg.discordRpcShowDetails;
                            info.backend = upscaler.getBackend();
                            info.mode = upscaler.getMode();
                            info.fsr4Active = upscaler.isFsr4Running();
                            info.fgBackend = fgTel.active ? fgTel.activeBackend : edpe::FrameGenerationBackend::Off;
                            info.fgMultiplier = fgTel.active ? fgTel.presentedFramesThisCycle : 1u;
                            info.renderWidth = diag.renderWidth;
                            info.renderHeight = diag.renderHeight;
                            info.outputWidth = diag.outputWidth;
                            info.outputHeight = diag.outputHeight;
                            if ((info.outputWidth == 0 || info.outputHeight == 0) && swap_chain) {
                                DXGI_SWAP_CHAIN_DESC scDesc{};
                                if (SUCCEEDED(swap_chain->GetDesc(&scDesc))) {
                                    info.outputWidth = scDesc.BufferDesc.Width;
                                    info.outputHeight = scDesc.BufferDesc.Height;
                                }
                            }
                            return info;
                        };

                        if (toggleSwitch("Enable Discord Rich Presence", &cfg.discordRpcEnabled, mStyle.useSwitches, mStyle, uiScale)) {
                            cfg.save();
                            rpc.update(buildDiscordPresence());
                        }
                        if (!cfg.discordRpcEnabled) ImGui::BeginDisabled();
                        if (toggleSwitch("Show Upscaler & Resolution Details", &cfg.discordRpcShowDetails, mStyle.useSwitches, mStyle, uiScale)) {
                            cfg.save();
                            rpc.update(buildDiscordPresence());
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                            ImGui::SetTooltip("Off (default): shows EDPE version, session timer, and download links.\nOn: also shows active upscaler, Frame Generation, and resolution.");
                        }
                        if (!cfg.discordRpcEnabled) ImGui::EndDisabled();

                        const edpe::DiscordPresenceInfo previewInfo = buildDiscordPresence();
                        const std::string previewState = edpe::formatDiscordState(edpe::kVersion);
                        const std::string previewDetails = edpe::formatDiscordDetails(previewInfo);
                        std::string previewLine = "Activity: ";
                        if (!previewDetails.empty()) {
                            previewLine += previewDetails;
                            previewLine += "  |  ";
                        }
                        previewLine += previewState;
                        TextDisabledWrapped(previewLine.c_str());
                    }
                    endCard(mStyle, uiScale);
                }

                if (showUpdateCard) {
                    if (isDrawer) ++drawerMatchedCards;
                    auto& upd = edpe::UpdateChecker::instance();
                    const auto updStatus = upd.status();
                    const ImVec4 updBadgeCol =
                        (updStatus == edpe::UpdateCheckStatus::UpdateAvailable) ? pal.statusWarn :
                        (updStatus == edpe::UpdateCheckStatus::UpToDate) ? pal.statusGood :
                        (updStatus == edpe::UpdateCheckStatus::Failed) ? pal.statusCrit :
                        pal.textMuted;
                    if (beginCard("card_updates", "Updates", mStyle, uiScale, upd.statusText(), updBadgeCol)) {
                        if (toggleSwitch("Check for Updates on Startup", &cfg.checkForUpdates, mStyle.useSwitches, mStyle, uiScale)) {
                            cfg.save();
                        }
                        const auto distSource = cfg.distributionNexus
                            ? edpe::DistributionSource::NexusMods
                            : edpe::DistributionSource::GitHub;
                        const std::string latestVer = upd.latestVersion();
                        if (!latestVer.empty()) {
                            ImGui::TextColored(pal.textSecondary, "Current: %s  |  Latest: %s (%s)",
                                edpe::kVersion, latestVer.c_str(), edpe::distributionSourceLabel(distSource));
                        } else {
                            ImGui::TextColored(pal.textSecondary, "Current: %s  |  Channel: %s",
                                edpe::kVersion, edpe::distributionSourceLabel(distSource));
                        }
                        if (updStatus == edpe::UpdateCheckStatus::UpdateAvailable) {
                            const std::string dlUrl = upd.downloadUrl();
                            char btnLabel[128]{};
                            std::snprintf(btnLabel, sizeof(btnLabel), "Download %s (%s)",
                                latestVer.c_str(), edpe::distributionSourceLabel(distSource));
                            if (ImGui::Button(btnLabel)) {
                                ShellExecuteA(nullptr, "open", dlUrl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                            }
                        }
                    }
                    endCard(mStyle, uiScale);
                }
            }

            // =========================================================================
            // TAB 3: APPEARANCE
            // =========================================================================
            if ((isDrawer || ui.active_tab == 2)) {
                const bool showPresetCard   = matchesFilter("preset theme slate amber high contrast sig hybrid minimal glass cockpit rtss sidebar");
                const bool showHudScaleCard = matchesFilter("performance hud overlay scaling position grid f7 scale");
                const bool showKeybindsCard = matchesFilter("keybinds hotkeys shortcuts rebind menu hud update f5 f7 f1");
                const bool showBuilderCard  = matchesFilter("appearance builder layout corners radius border blur font scanlines switches hud blocks");
                const bool showColorsCard   = matchesFilter("color accent background opacity overlay hud linked separate theme frost");
                drawDrawerSection("APPEARANCE", showPresetCard || showHudScaleCard || showKeybindsCard || showBuilderCard || showColorsCard);

                auto renderPresetCard = [&]() {
                    if (!showPresetCard) return;
                    if (isDrawer) ++drawerMatchedCards;
                    if (beginCard("card_ui_preset", "UI Preset & Color Theme", mStyle, uiScale)) {
                        const char* const kPresetLabels[5] = {
                            getPresetMeta(0).name,
                            getPresetMeta(1).name,
                            getPresetMeta(2).name,
                            getPresetMeta(3).name,
                            getPresetMeta(4).name
                        };
                        int presetIdx = std::clamp(cfg.uiPreset, 0, 4);
                        if (ImGui::Combo("UI Preset", &presetIdx, kPresetLabels, IM_ARRAYSIZE(kPresetLabels))) {
                            applyPresetToConfig(cfg, presetIdx, false);
                            cfg.menuWidth = -1.0f;
                            cfg.menuHeight = -1.0f;
                            s_reset_menu_layout = true;
                            cfg.save();
                        }
                        TextDisabledWrapped(getPresetMeta(presetIdx).description);

                        static const char* const kThemeLabels[3] = { "Slate", "ED Amber", "High Contrast" };
                        int themeIdx = std::clamp(cfg.uiColorTheme, 0, 2);
                        if (drawSegmented("theme_seg", kThemeLabels, 3, themeIdx, mStyle, uiScale)) {
                            cfg.uiColorTheme = themeIdx;
                            resetColorsToTheme(cfg);
                            cfg.save();
                        }
                    }
                    endCard(mStyle, uiScale);
                };

                auto renderHudScaleCard = [&]() {
                    if (!showHudScaleCard) return;
                    if (isDrawer) ++drawerMatchedCards;
                    if (beginCard("card_hud_scale", "Performance HUD & Overlay Scaling", mStyle, uiScale)) {
                        const auto hudBind = cfg.keybinds.get(edpe::KeybindAction::TogglePerfHud);
                        const std::string hudToggleLabel = hudBind.isBound()
                            ? ("Show Performance HUD (" + edpe::formatKeybind(hudBind) + ")##show_perf_hud")
                            : "Show Performance HUD##show_perf_hud";
                        if (toggleSwitch(hudToggleLabel.c_str(), &cfg.showPerfOverlay, mStyle.useSwitches, mStyle, uiScale)) {
                            cfg.save();
                        }
                        if (drawPosGrid(cfg, mStyle, uiScale)) {
                            edpe::PerfTracker::instance().requestReanchor();
                            cfg.save();
                        }

                        sliderFloat("HUD Scale", &cfg.perfOverlayScale, 0.50f, 2.50f, "%.2fx", mStyle, uiScale);
                        if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();

                        sliderFloat("UI Scale", &cfg.uiScale, 0.50f, 2.50f, "%.2fx", mStyle, uiScale);
                        if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();

                        if (cfg.menuPosX >= 0.0f || cfg.menuPosY >= 0.0f || cfg.menuWidth >= 300.0f || cfg.menuHeight >= 180.0f) {
                            if (ImGui::SmallButton("Reset Menu Position")) {
                                cfg.menuPosX = -1.0f;
                                cfg.menuPosY = -1.0f;
                                cfg.menuWidth = -1.0f;
                                cfg.menuHeight = -1.0f;
                                s_reset_menu_layout = true;
                                cfg.save();
                            }
                        }
                    }
                    endCard(mStyle, uiScale);
                };

                auto renderKeybindsCard = [&]() {
                    if (!showKeybindsCard) return;
                    if (isDrawer) ++drawerMatchedCards;
                    const bool allDefaults = cfg.keybinds.allDefaults();
                    if (beginCard("card_keybinds", "Keybinds", mStyle, uiScale,
                                  allDefaults ? "Default" : "Custom",
                                  allDefaults ? pal.textMuted : pal.accentPrimary)) {
                        const auto capturing = s_keybind_input.captureAction();
                        drawKeybindRow(edpe::KeybindAction::ToggleMenu);
                        drawKeybindRow(edpe::KeybindAction::TogglePerfHud);
                        drawKeybindRow(edpe::KeybindAction::OpenUpdatePage);

                        if (capturing.has_value()) {
                            ImGui::Spacing();
                            const auto& capMeta = edpe::keybindActionMeta(*capturing);
                            if (capMeta.allowUnbind) {
                                TextDisabledWrapped("Press any key combination (Esc to cancel, Delete to unbind).");
                            } else {
                                TextDisabledWrapped("Press any key combination (Esc to cancel).");
                            }
                        } else {
                            bool statusErr = false;
                            const std::string statusMsg = s_keybind_input.statusMessage(&statusErr);
                            const std::string& warnMsg = !statusMsg.empty() ? statusMsg : s_ui_reset_conflict;
                            if (!warnMsg.empty()) {
                                ImGui::Spacing();
                                TextColoredWrapped(statusErr || !s_ui_reset_conflict.empty() ? pal.statusWarn : pal.textSecondary,
                                                   "%s", warnMsg.c_str());
                            }
                        }

                        ImGui::Spacing();
                        if (allDefaults) ImGui::BeginDisabled();
                        if (ImGui::SmallButton("Reset All Keybinds")) {
                            s_ui_reset_conflict.clear();
                            s_keybind_input.cancelCapture();
                            s_keybind_input.clearStatus();
                            cfg.keybinds.resetToDefaults();
                            cfg.save();
                        }
                        if (allDefaults) ImGui::EndDisabled();
                    }
                    endCard(mStyle, uiScale);
                };

                auto renderBuilderCard = [&]() {
                    if (!showBuilderCard) return;
                    if (isDrawer) ++drawerMatchedCards;
                    const bool hasOverrides = hasBuilderOverrides(cfg);
                    if (beginCard("card_builder", "UI & HUD Appearance (Builder)", mStyle, uiScale,
                                  hasOverrides ? "Custom" : "Preset",
                                  hasOverrides ? pal.accentPrimary : pal.textMuted)) {
                        if (ImGui::CollapsingHeader("Customize Geometry, Layout & HUD Blocks")) {
                            if (!hasOverrides) ImGui::BeginDisabled();
                            if (ImGui::SmallButton("Reset Builder Overrides")) {
                                resetBuilderOverrides(cfg);
                                cfg.uiFrostEnabled = getPresetMeta(cfg.uiPreset).defaultFrostEnabled;
                                cfg.uiFrostBlurRadius = getPresetMeta(cfg.uiPreset).defaultFrostRadius;
                                cfg.save();
                            }
                            if (!hasOverrides) ImGui::EndDisabled();

                            static const char* const kScopeLabels[3] = { "Both Together", "Menu Only", "HUD Only" };
                            drawSegmented("bp_scope", kScopeLabels, 3, ui.builder_scope, mStyle, uiScale);

                            const bool editMenu = (ui.builder_scope == 0 || ui.builder_scope == 1);
                            const bool editHud  = (ui.builder_scope == 0 || ui.builder_scope == 2);
                            if (ui.builder_scope == 0 &&
                                (app.menu.shape != app.hud.shape || app.menu.border != app.hud.border ||
                                 app.menu.font != app.hud.font || app.menu.scanlines != app.hud.scanlines)) {
                                ImGui::TextDisabled("Note: Menu & HUD currently differ; edits below apply to both.");
                            }

                            ImGui::Spacing();
                            ImGui::TextColored(pal.textSecondary, "STRUCTURE & LAYOUT");
                            if (editMenu) {
                                static const char* const kMenuLayouts[] = {
                                    "Top Tabs", "Sidebar Rail", "Search Drawer",
                                    "Bento 2-Col Grid", "Bottom 3-Col Deck", "Bottom OSB Tabs (MFD)"
                                };
                                int mLayout = static_cast<int>(app.menu.menuLayout);
                                if (ImGui::Combo("Menu Layout", &mLayout, kMenuLayouts, IM_ARRAYSIZE(kMenuLayouts))) {
                                    cfg.uiMenuLayout = mLayout;
                                    cfg.uiMenuFixed = (mLayout == 2 || mLayout == 4) ? 1 : 0;
                                    cfg.menuPosX = -1.0f;
                                    cfg.menuPosY = -1.0f;
                                    s_reset_menu_layout = true;
                                    cfg.save();
                                }
                                bool mFixed = app.menu.menuFixed;
                                if (toggleSwitch("Fixed (Docked)", &mFixed, mStyle.useSwitches, mStyle, uiScale)) {
                                    cfg.uiMenuFixed = mFixed ? 1 : 0;
                                    if (!mFixed) cfg.uiMenuRightSide = 0;
                                    cfg.save();
                                }
                                if (!mFixed) ImGui::BeginDisabled();
                                bool mRight = app.menu.menuRightSide;
                                if (toggleSwitch("On Right Side", &mRight, mStyle.useSwitches, mStyle, uiScale)) {
                                    cfg.uiMenuRightSide = mRight ? 1 : 0;
                                    cfg.save();
                                }
                                if (!mFixed) ImGui::EndDisabled();
                            }

                            if (editHud) {
                                static const char* const kHudLayouts[] = {
                                    "Vertical Full Card", "Pill FPS Counter", "Horizontal Bar",
                                    "2-Column Split Card", "Micro Compact"
                                };
                                int hLayout = static_cast<int>(app.hud.hudLayout);
                                if (ImGui::Combo("HUD Layout", &hLayout, kHudLayouts, IM_ARRAYSIZE(kHudLayouts))) {
                                    cfg.uiHudLayout = hLayout;
                                    if (hLayout == 1) {
                                        cfg.uiHudModHeader = 0; cfg.uiHudModFt = 0; cfg.uiHudModGraph = 1; cfg.uiHudModSpecs = 0;
                                    } else if (hLayout == 2) {
                                        cfg.uiHudModHeader = 0; cfg.uiHudModFt = 1; cfg.uiHudModGraph = 1; cfg.uiHudModSpecs = 1;
                                    } else if (hLayout == 4) {
                                        cfg.uiHudModHeader = 0; cfg.uiHudModFt = 1; cfg.uiHudModGraph = 1; cfg.uiHudModSpecs = 0;
                                    } else {
                                        cfg.uiHudModHeader = 1; cfg.uiHudModFt = 1; cfg.uiHudModGraph = 1; cfg.uiHudModSpecs = 1;
                                    }
                                    cfg.save();
                                }
                            }

                            ImGui::Spacing();
                            ImGui::TextColored(pal.textSecondary, "GEOMETRY & SURFACE");
                            const auto& srcStyle = (ui.builder_scope == 2) ? app.hud : app.menu;
                            static const char* const kShapes[] = {
                                "Rounded", "Chamfered (45° Holo)", "Angled Cut (Cyber)", "Sharp (2px RTSS)", "Soft Pill (20px)"
                            };
                            int shapeIdx = static_cast<int>(srcStyle.shape);
                            if (ImGui::Combo("Corners", &shapeIdx, kShapes, IM_ARRAYSIZE(kShapes))) {
                                if (editMenu) cfg.uiMenuShape = shapeIdx;
                                if (editHud)  cfg.uiHudShape = shapeIdx;
                                cfg.save();
                            }

                            const bool roundedActive = (srcStyle.shape == CornerShape::Rounded);
                            if (!roundedActive) ImGui::BeginDisabled();
                            int rad = static_cast<int>(std::lround(srcStyle.radius));
                            if (sliderInt("Radius", &rad, 0, 20, "%d px", mStyle, uiScale)) {
                                if (editMenu) { cfg.uiMenuShape = 0; cfg.uiMenuRadius = rad; }
                                if (editHud)  { cfg.uiHudShape = 0;  cfg.uiHudRadius = rad; }
                            }
                            if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();
                            if (!roundedActive) ImGui::EndDisabled();
                            if (!roundedActive && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                                ImGui::SetTooltip("Switch Corners to 'Rounded' to adjust corner radius.");
                            }

                            static const char* const kBorders[] = {
                                "Subtle Hairline", "Accent Glow", "Thick Accent Spine", "Dashed Terminal", "Borderless"
                            };
                            int borderIdx = static_cast<int>(srcStyle.border);
                            if (ImGui::Combo("Border", &borderIdx, kBorders, IM_ARRAYSIZE(kBorders))) {
                                if (editMenu) cfg.uiMenuBorder = borderIdx;
                                if (editHud)  cfg.uiHudBorder = borderIdx;
                                cfg.save();
                            }

                            if (toggleSwitch("Frosted Glass Blur (Backdrop Filter)", &cfg.uiFrostEnabled, mStyle.useSwitches, mStyle, uiScale)) {
                                if (cfg.uiFrostEnabled && cfg.uiFrostBlurRadius <= 0) {
                                    cfg.uiFrostBlurRadius = getPresetMeta(cfg.uiPreset).defaultFrostRadius;
                                }
                                cfg.save();
                            }
                            if (!cfg.uiFrostEnabled) ImGui::BeginDisabled();
                            int blurPx = cfg.uiFrostEnabled ? cfg.uiFrostBlurRadius : 0;
                            if (sliderInt("Frost Blur", &blurPx, 0, 28, "%d px", mStyle, uiScale)) {
                                cfg.uiFrostBlurRadius = blurPx;
                                cfg.uiFrostEnabled = (blurPx > 0);
                            }
                            if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();
                            if (!cfg.uiFrostEnabled) ImGui::EndDisabled();

                            static const char* const kFonts[] = {
                                "Clean Sans (Segoe UI)", "ProggyForever (Retro)", "Tactical (Bahnschrift)", "Monospace (Consolas)"
                            };
                            int fontIdx = static_cast<int>(srcStyle.font);
                            if (ImGui::Combo("Font", &fontIdx, kFonts, IM_ARRAYSIZE(kFonts))) {
                                if (editMenu) cfg.uiMenuFont = fontIdx;
                                if (editHud)  cfg.uiHudFont = fontIdx;
                                cfg.save();
                            }

                            if (editMenu) {
                                static const char* const kCardStyles[] = {
                                    "Elevated Cards", "Left Accent Bar", "Hairline Flat", "Wireframe Box"
                                };
                                int cardIdx = static_cast<int>(app.menu.cardStyle);
                                if (ImGui::Combo("Menu Cards", &cardIdx, kCardStyles, IM_ARRAYSIZE(kCardStyles))) {
                                    cfg.uiMenuCardStyle = cardIdx;
                                    cfg.save();
                                }
                            }

                            bool sc = srcStyle.scanlines;
                            if (toggleSwitch("Holo Scanlines", &sc, mStyle.useSwitches, mStyle, uiScale)) {
                                if (editMenu) cfg.uiMenuScanlines = sc ? 1 : 0;
                                if (editHud)  cfg.uiHudScanlines = sc ? 1 : 0;
                                cfg.save();
                            }
                            if (editMenu) {
                                bool sw = app.menu.useSwitches;
                                if (toggleSwitch("Toggle Switches", &sw, mStyle.useSwitches, mStyle, uiScale)) {
                                    cfg.uiMenuSwitches = sw ? 1 : 0;
                                    cfg.save();
                                }
                            }

                            if (editHud) {
                                ImGui::Spacing();
                                ImGui::TextColored(pal.textSecondary, "HUD VISIBLE BLOCKS");
                                bool mHdr = app.hud.modHeader;
                                if (toggleSwitch("HUD Header", &mHdr, mStyle.useSwitches, mStyle, uiScale)) { cfg.uiHudModHeader = mHdr ? 1 : 0; cfg.save(); }
                                bool mFt = app.hud.modFt;
                                if (toggleSwitch("Frametimes", &mFt, mStyle.useSwitches, mStyle, uiScale)) { cfg.uiHudModFt = mFt ? 1 : 0; cfg.save(); }
                                bool mGr = app.hud.modGraph;
                                if (toggleSwitch("Graph", &mGr, mStyle.useSwitches, mStyle, uiScale)) { cfg.uiHudModGraph = mGr ? 1 : 0; cfg.save(); }
                                bool mSp = app.hud.modSpecs;
                                if (toggleSwitch("GPU/CPU/RAM", &mSp, mStyle.useSwitches, mStyle, uiScale)) { cfg.uiHudModSpecs = mSp ? 1 : 0; cfg.save(); }
                                bool mMt = app.hud.modMeters;
                                if (toggleSwitch("Load Bars", &mMt, mStyle.useSwitches, mStyle, uiScale)) { cfg.uiHudModMeters = mMt ? 1 : 0; cfg.save(); }
                            }
                        }
                    }
                    endCard(mStyle, uiScale);
                };

                auto renderColorsCard = [&]() {
                    if (!showColorsCard) return;
                    if (isDrawer) ++drawerMatchedCards;
                    if (beginCard("card_colors", "Overlay & HUD Colors", mStyle, uiScale)) {
                        const ImGuiTreeNodeFlags colHdrFlags = cfg.uiCustomColors ? ImGuiTreeNodeFlags_DefaultOpen : 0;
                        if (ImGui::CollapsingHeader("Customize Accent, Background & Opacity", colHdrFlags)) {
                            if (ImGui::SmallButton("Reset Colors to Theme")) {
                                resetColorsToTheme(cfg);
                                cfg.save();
                            }
                            static const char* const kColorModes[2] = { "Linked (Together)", "Separate (Menu / HUD)" };
                            if (drawSegmented("color_mode", kColorModes, 2, cfg.uiColorMode, mStyle, uiScale)) {
                                if (cfg.uiColorMode == 0 && cfg.uiCustomColors) {
                                    cfg.uiHudAccentRgb = cfg.uiMenuAccentRgb;
                                    cfg.uiHudBgRgb = cfg.uiMenuBgRgb;
                                    cfg.uiHudAlpha = cfg.uiMenuAlpha;
                                }
                                cfg.save();
                            }

                            auto drawColorGroup = [&](const char* groupId, const char* heading, uint32_t& accRgb, uint32_t& bgRgb, int& alphaPct) {
                                ImGui::PushID(groupId);
                                ImGui::Spacing();
                                ImGui::TextColored(pal.textSecondary, "%s", heading);
                                ImVec4 accV = rgbToImVec4(accRgb);
                                if (ImGui::ColorEdit3("Accent", &accV.x, ImGuiColorEditFlags_NoInputs)) {
                                    accRgb = imVec4ToRgb(accV);
                                    cfg.uiCustomColors = true;
                                    if (cfg.uiColorMode == 0) {
                                        cfg.uiHudAccentRgb = cfg.uiMenuAccentRgb;
                                    }
                                }
                                if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();

                                if (drawAccentSwatches(groupId, accRgb, mStyle, uiScale)) {
                                    cfg.uiCustomColors = true;
                                    if (cfg.uiColorMode == 0) {
                                        cfg.uiHudAccentRgb = cfg.uiMenuAccentRgb;
                                    }
                                    cfg.save();
                                }

                                ImVec4 bgV = rgbToImVec4(bgRgb);
                                if (ImGui::ColorEdit3("Background", &bgV.x, ImGuiColorEditFlags_NoInputs)) {
                                    bgRgb = imVec4ToRgb(bgV);
                                    cfg.uiCustomColors = true;
                                    if (cfg.uiColorMode == 0) {
                                        cfg.uiHudBgRgb = cfg.uiMenuBgRgb;
                                    }
                                }
                                if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();

                                if (sliderInt("Opacity", &alphaPct, 10, 100, "%d%%", mStyle, uiScale)) {
                                    cfg.uiCustomColors = true;
                                    if (cfg.uiColorMode == 0) {
                                        cfg.uiHudAlpha = cfg.uiMenuAlpha;
                                    }
                                }
                                if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();
                                ImGui::PopID();
                            };

                            drawColorGroup("menu_col", cfg.uiColorMode == 0 ? "Overlay & Performance HUD" : "Menu (Overlay)",
                                           cfg.uiMenuAccentRgb, cfg.uiMenuBgRgb, cfg.uiMenuAlpha);
                            if (cfg.uiColorMode == 1) {
                                drawColorGroup("hud_col", "Performance HUD (Independent)",
                                               cfg.uiHudAccentRgb, cfg.uiHudBgRgb, cfg.uiHudAlpha);
                            }
                        }
                    }
                    endCard(mStyle, uiScale);
                };

                if (!isDrawer && mStyle.menuLayout == MenuLayout::BottomDeck &&
                    ImGui::BeginTable("##AppDeckCols", 3, ImGuiTableFlags_SizingStretchSame)) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0); renderPresetCard(); renderHudScaleCard(); renderKeybindsCard();
                    ImGui::TableSetColumnIndex(1); renderBuilderCard();
                    ImGui::TableSetColumnIndex(2); renderColorsCard();
                    ImGui::EndTable();
                } else if (!isDrawer && mStyle.menuLayout == MenuLayout::Bento) {
                    if (ImGui::BeginTable("##AppBentoCols", 2, ImGuiTableFlags_SizingStretchSame)) {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0); renderPresetCard();
                        ImGui::TableSetColumnIndex(1); renderHudScaleCard();
                        ImGui::EndTable();
                    }
                    renderKeybindsCard();
                    renderBuilderCard();
                    renderColorsCard();
                } else {
                    renderPresetCard();
                    renderHudScaleCard();
                    renderKeybindsCard();
                    renderBuilderCard();
                    renderColorsCard();
                }
            }

            // =========================================================================
            // TAB 4: DEBUG (STRICTLY DEV=1 ONLY)
            // =========================================================================
            if (devMode && (isDrawer || ui.active_tab == edpe::kUiTabDebug)) {
                auto& rdoc = edpe::RenderDocBridge::instance();
                rdoc.refresh();
                const bool showDbgViewCard = matchesFilter("debug view subpixel jitter motion class gbuffer albedo normals roughness fg dlss-g dittosr diagnostics depth separation camerafar hudless lifecycle mvec scale proj fence");
                const bool showModEcoCard = matchesFilter("mod ecosystem proxy chain dxgi d3d11 edhm reshade specialk rtss nvapi overlay proton mangohud vkbasalt");
                const bool showPipelineCard = matchesFilter("pipeline shader optimizations sampler state filter tube light volumetric ssao ibl ring cockpit glass shadow cascade amortize skinned motion clone station opt drs render scale");
                const bool showTuningCard = matchesFilter("taav2 tuning alpha gamma rcas aniso jitter halton phase cycle route audit log motion vectors residual flow rtv3 emissive reactive scale gbuffer specular aa");
                const bool showDbgKeysCard = matchesFilter("profiler telemetry latency reflex flash pacing plat-03 d3d12 bridge keybinds shortcuts f5 f7 f9");
                const bool showRdocCard = matchesFilter("renderdoc capture annotations vulkan replay");
                const bool showCapturesCard = matchesFilter("screenshot comparison capture dsv depth motion hud snapshot");
                const bool showTestControlsCard = matchesFilter("test controls preview update popup keybinds jitter record jump trap f9");
                drawDrawerSection("DEBUG",
                    showDbgViewCard || showModEcoCard || showPipelineCard || showTuningCard ||
                    showDbgKeysCard || showRdocCard || showCapturesCard || showTestControlsCard);

                if (showDbgViewCard) {
                    if (isDrawer) ++drawerMatchedCards;
                    ImGui::PushID("dbg_views");
                    if (beginCard("card_dbg_view", "Debug Views & Visualizers", mStyle, uiScale)) {
                        if (ImGui::CollapsingHeader("Overlay & Upscaler Debug Views", ImGuiTreeNodeFlags_DefaultOpen)) {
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
                            const char* debug_view_items[] = {
                                "None", "Subpixel Jitter", "Motion Class (DEV)", fg_debug_label,
                                "G-Buffer Albedo (RTV1) (DEV)",
                                "G-Buffer Normals (RTV0) (DEV)",
                                "G-Buffer Rough/F0/AO (RTV0.r + RTV2) (DEV)",
                                "G-Buffer Normal |N| Error (RTV0) (DEV)"
                            };
                            int current_debug_view = 0;
                            if (ContextCensusGetJitterDebugView()) current_debug_view = 1;
                            else if (ContextCensusGetMotionClassDebugView()) current_debug_view = 2;
                            else if (edpe::FgRuntime::instance().fgDebugView()) current_debug_view = 3;
                            else if (ContextCensusGetGBufferDebugView()) {
                                current_debug_view = 3 + std::clamp(ContextCensusGetGBufferDebugMode(), 1, 4);
                            }

                            if (ImGui::Combo("Debug view", &current_debug_view, debug_view_items, IM_ARRAYSIZE(debug_view_items))) {
                                const bool enable_jitter_debug = (current_debug_view == 1);
                                const bool enable_mc_debug = (current_debug_view == 2);
                                const bool enable_fg_debug = (current_debug_view == 3);
                                const bool enable_gb_debug = (current_debug_view >= 4 && current_debug_view <= 7);
                                ContextCensusSetHudDebugView(false);
                                ContextCensusSetJitterDebugView(enable_jitter_debug);
                                ContextCensusSetMotionClassDebugView(enable_mc_debug);
                                ContextCensusSetGBufferDebugView(enable_gb_debug);
                                if (enable_gb_debug) {
                                    ContextCensusSetGBufferDebugMode(current_debug_view - 3);
                                }
                                edpe::FgRuntime::instance().setFgDebugView(enable_fg_debug);
                            }
                            if (edpe::FgRuntime::instance().fgDebugView()) {
                                if (fgBackendForDebug == edpe::FrameGenerationBackend::NvidiaDlssG) {
                                    TextDisabledWrapped("Displays NVIDIA DLSS-G debug view (eShowOnlyInterpolatedFrame: presents only AI-interpolated frames to isolate Frame Generation artifacts).");
                                } else if (fgBackendForDebug == edpe::FrameGenerationBackend::AmdFsrFg) {
                                    TextDisabledWrapped("Displays AMD FSR Frame Generation internal 4-quadrant debug view (Dilated Game MVs, Optical Flow, Disocclusion/Inpainting Mask, Interpolated Output).");
                                } else {
                                    TextDisabledWrapped("FG Debug View is selected, but Frame Generation is Off. Enable AMD FSR FG or NVIDIA DLSS-G to display its debug view.");
                                }
                            } else if (ContextCensusGetMotionClassDebugView()) {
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
                            } else if (ContextCensusGetGBufferDebugView()) {
                                TextDisabledWrapped("Phase 18.1 G-Buffer Audit (captured at Pass 10 exit before Pass 23 lighting / Pass 35 UiLayer). Normal |N| Error highlights |N| in [0.99, 1.01] in green and out-of-range in red.");
                                static const char* const kNormalEncItems[] = { "Lambert Azimuthal GB (DXBC Verified)", "Biased RGB (n*2-1)", "Octahedral RG", "Stereographic RG" };
                                int encIdx = ContextCensusGetGBufferNormalEncoding();
                                if (ImGui::Combo("RTV0 Normal Unpack (DEV)", &encIdx, kNormalEncItems, IM_ARRAYSIZE(kNormalEncItems))) {
                                    ContextCensusSetGBufferNormalEncoding(encIdx);
                                }
                                edpe::GBufferTrackerDiagnostics gbDiag{};
                                if (ContextCensusGetGBufferDiagnostics(&gbDiag)) {
                                    ImGui::TextDisabled("G-Buffer: %ux%u | RTV0=%u(UAV=%d) RTV1=%u RTV2=%u(UAV=%d) | Latches=%llu",
                                        gbDiag.width, gbDiag.height,
                                        gbDiag.rtv0Format, gbDiag.rtv0SupportsUav ? 1 : 0,
                                        gbDiag.rtv1Format,
                                        gbDiag.rtv2Format, gbDiag.rtv2SupportsUav ? 1 : 0,
                                        static_cast<unsigned long long>(gbDiag.latchCount));
                                } else {
                                    ImGui::TextDisabled("G-Buffer: waiting for primary 4-MRT Pass 10 exit latch...");
                                }
                            } else if (current_debug_view == 1) {
                                TextDisabledWrapped("Dims and desaturates the game view while highlighting subpixel jitter pixels in green.");
                            } else {
                                ImGui::TextDisabled("No debug view active.");
                            }

                            ImGui::Spacing();
                            ImGui::Separator();
                            ImGui::Spacing();

                            const char* ditto_dbg[] = { "Off", "Motion", "New Frame Share", "Stability", "Clip / Cut / Conf" };
                            int curDittoDbg = std::clamp(cfg.dittoSrDebugView, 0, 4);
                            if (ImGui::Combo("DittoSR Debug View (DEV)", &curDittoDbg, ditto_dbg, IM_ARRAYSIZE(ditto_dbg))) {
                                cfg.dittoSrDebugView = curDittoDbg;
                                ContextCensusApplyDittoSrSettings();
                                cfg.save();
                            }
                            if (!dittosr_active) {
                                ImGui::TextDisabled("Select DittoSR as the active upscaler to view DittoSR debug output.");
                            }
                        }
                    }
                    endCard(mStyle, uiScale);
                    ImGui::PopID();
                }

                if (showPipelineCard) {
                    if (isDrawer) ++drawerMatchedCards;
                    ImGui::PushID("dbg_pipeline");
                    if (beginCard("card_dbg_pipeline", "Pipeline, Shaders & Hooks", mStyle, uiScale)) {
                        if (ImGui::CollapsingHeader("Pipeline & Shader Optimizations")) {
                            ImGui::Indent(14.0f * uiScale);

                            bool stateFilter = cfg.stateFilterEnabled;
                            if (toggleSwitch("Redundant D3D11 State Filter", &stateFilter, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.stateFilterEnabled = stateFilter;
                                cfg.save();
                            }
                            setItemTooltipAllowDisabled(
                                "Filters redundant D3D11 VS/PS/CS Sampler, Constant Buffer, and SRV binds and trims oversized null-SRV clear storms on the immediate context (auto-disabled when a chained DXGI proxy or ReShade is detected).");
                            if (cfg.stateFilterEnabled) {
                                ImGui::Indent(14.0f * uiScale);
                                bool sfCb = cfg.stateFilterCbEnabled;
                                if (toggleSwitch("Filter Constant Buffers (VS/PS/CS)", &sfCb, mStyle.useSwitches, mStyle, uiScale)) {
                                    cfg.stateFilterCbEnabled = sfCb;
                                    cfg.save();
                                }
                                setItemTooltipAllowDisabled(
                                    "Skips redundant VS/PS/CS constant buffer binds on the primary immediate context (auto-disabled if CreateBuffer/CreateTexture2D hook is unavailable).");
                                bool sfSrv = cfg.stateFilterSrvEnabled;
                                if (toggleSwitch("Filter Shader Resources (VS/PS/CS)", &sfSrv, mStyle.useSwitches, mStyle, uiScale)) {
                                    cfg.stateFilterSrvEnabled = sfSrv;
                                    cfg.save();
                                }
                                setItemTooltipAllowDisabled(
                                    "Skips redundant VS/PS/CS shader resource view binds while invalidating non-null SRVs on RTV/DSV/UAV binds (auto-disabled if CreateShaderResourceView hook is unavailable).");
                                bool sfNullTrim = cfg.stateFilterNullSrvTrimEnabled;
                                if (toggleSwitch("Trim Null-SRV Clear Storms", &sfNullTrim, mStyle.useSwitches, mStyle, uiScale)) {
                                    cfg.stateFilterNullSrvTrimEnabled = sfNullTrim;
                                    cfg.save();
                                }
                                setItemTooltipAllowDisabled(
                                    "Clamps oversized all-null SRV unbind ranges down to the span of slots not already known-null, skipping redundant clear calls completely.");
                                ImGui::Unindent(14.0f * uiScale);
                            }

                            {
                                static const char* kAffinityItems[] = {
                                    "Off",
                                    "Auto (Hybrid / X3D)",
                                    "Prefer Single CCD",
                                };
                                int affMode = std::clamp(cfg.engineThreadAffinity, 0, 2);
                                if (ImGui::Combo("CPU Thread Affinity (ENG-05)", &affMode, kAffinityItems, 3)) {
                                    cfg.engineThreadAffinity = affMode;
                                    edpe::ThreadAffinityController::instance().setMode(
                                        edpe::sanitizeThreadAffinityMode(affMode));
                                    cfg.save();
                                }
                                setItemTooltipAllowDisabled(
                                    "Places Main and Render threads onto distinct physical P-cores (hybrid Intel) or the V-Cache CCD (AMD X3D). Auto is a no-op on symmetric CPUs and Wine/Proton.");
                                const auto affStatus = edpe::ThreadAffinityController::instance().status();
                                if (affStatus.applied) {
                                    ImGui::TextDisabled(
                                        "  Affinity: %s | %s | mask=0x%llX | render=%lu(c%u) main=%lu(c%u)",
                                        edpe::topologyKindName(affStatus.plan.topology),
                                        edpe::threadAffinityOutcomeName(affStatus.plan.outcome),
                                        static_cast<unsigned long long>(affStatus.plan.preferredAffinityMask),
                                        static_cast<unsigned long>(affStatus.renderTid),
                                        static_cast<unsigned>(affStatus.plan.renderIdealCpu),
                                        static_cast<unsigned long>(affStatus.mainTid),
                                        static_cast<unsigned>(affStatus.plan.mainIdealCpu));
                                } else {
                                    ImGui::TextDisabled(
                                        "  Affinity: %s | %s | mask=0x%llX",
                                        edpe::topologyKindName(affStatus.plan.topology),
                                        edpe::threadAffinityOutcomeName(affStatus.plan.outcome),
                                        static_cast<unsigned long long>(affStatus.plan.preferredAffinityMask));
                                }
                            }

                            auto syncShaderOpt = [&]() {
                                edpe::shader_opt::setEnabled(
                                    cfg.deferredLightCullingEnabled,
                                    cfg.fastVolumetricSpotsEnabled,
                                    cfg.fastSsaoEnabled,
                                    cfg.fastClusteredIblEnabled,
                                    cfg.fastRingVolumetricsEnabled,
                                    cfg.fastCockpitGlassEnabled);
                                cfg.save();
                            };

                            bool defLightCull = cfg.deferredLightCullingEnabled;
                            if (toggleSwitch("Deferred Tube Light Horizon Culling", &defLightCull, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.deferredLightCullingEnabled = defLightCull;
                                syncShaderOpt();
                            }
                            setItemTooltipAllowDisabled(
                                "Lossless early discard of back-facing pixels in deferred tube area light shading before capsule representative-point and GGX evaluation.");

                            bool fastVolSpots = cfg.fastVolumetricSpotsEnabled;
                            if (toggleSwitch("Fast Volumetric Spotlights (4-Step)", &fastVolSpots, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.fastVolumetricSpotsEnabled = fastVolSpots;
                                syncShaderOpt();
                            }
                            setItemTooltipAllowDisabled(
                                "Halves the inner raymarch step count (8 -> 4 midpoint steps) and simplifies axis projection in full-resolution volumetric spotlight fog.");

                            bool fastSsao = cfg.fastSsaoEnabled;
                            if (toggleSwitch("Fast SSAO (12-Tap Deinterleaved)", &fastSsao, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.fastSsaoEnabled = fastSsao;
                                syncShaderOpt();
                            }
                            setItemTooltipAllowDisabled(
                                "Reduces the deinterleaved SSAO compute kernel from 24 taps (3x4) to 12 midpoint taps (3x2) while preserving full radius and AO intensity.");

                            bool fastIbl = cfg.fastClusteredIblEnabled;
                            if (toggleSwitch("Fast Clustered IBL (Tetrahedral SH)", &fastIbl, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.fastClusteredIblEnabled = fastIbl;
                                syncShaderOpt();
                            }
                            setItemTooltipAllowDisabled(
                                "Replaces 8-corner trilinear SH irradiance probe interpolation with C0-continuous 4-corner tetrahedral interpolation in clustered deferred IBL, halving SH grid memory traffic.");

                            bool fastRingVol = cfg.fastRingVolumetricsEnabled;
                            if (toggleSwitch("Fast Ring Volumetrics", &fastRingVol, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.fastRingVolumetricsEnabled = fastRingVol;
                                syncShaderOpt();
                            }
                            setItemTooltipAllowDisabled(
                                "Optimizes quarter-res and full-res asteroid ring volumetric dust raymarchers with ray-miss early-out, zero-density shadow skip, 4-gather bilinear MSM, transmittance early termination, and a static Halton5 LUT.");

                            bool fastCockpitGlass = cfg.fastCockpitGlassEnabled;
                            if (toggleSwitch("Fast Cockpit Glass", &fastCockpitGlass, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.fastCockpitGlassEnabled = fastCockpitGlass;
                                syncShaderOpt();
                            }
                            setItemTooltipAllowDisabled(
                                "Replaces duplicated 16-gather bicubic B-spline MSM shadow lookups with a shared 4-gather bilinear MSM filter across up to 2 shadow cascades in cockpit canopy glass.");

                            bool amortizeC2 = cfg.amortizeSunShadowC2Enabled;
                            if (toggleSwitch("Amortize Far Sun Shadow (C2)", &amortizeC2, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.amortizeSunShadowC2Enabled = amortizeC2;
                                ContextCensusSetAmortizeSunShadowC2(cfg.amortizeSunShadowC2Enabled);
                                cfg.save();
                            }
                            setItemTooltipAllowDisabled(
                                "Adaptively caches and reuses the distant directional sun-shadow cascade (C2) via CopyResource + SV_Depth restore when near-stationary (1/4 rate), reverting immediately to full 1/1 updates during camera motion or turns. Near/mid cascades (C0/C1) always render every frame.");

                            bool disableScDust = cfg.disableSupercruiseDust;
                            if (toggleSwitch("Disable Supercruise Space Dust", &disableScDust, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.disableSupercruiseDust = disableScDust;
                                cfg.save();
                            }
                            setItemTooltipAllowDisabled(
                                "Opt-in toggle to skip verified supercruise space-dust particle draw calls (default off; fail-open on unknown hashes; never affects orbit lines or HUD).");

                            bool disableNsDust = cfg.disableNormalSpaceDust;
                            if (toggleSwitch("Disable Normal-Space Dust", &disableNsDust, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.disableNormalSpaceDust = disableNsDust;
                                cfg.save();
                            }
                            setItemTooltipAllowDisabled(
                                "Opt-in toggle to skip verified normal-space dust particle draw calls (default off; fail-open on unknown hashes; never affects orbit lines or HUD).");

                            bool skinClone = cfg.skinnedMotionCloneEnabled;
                            if (toggleSwitch("Skinned Motion VS Clone (Experimental)", &skinClone, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.skinnedMotionCloneEnabled = skinClone;
                                cfg.save();
                            }
                            setItemTooltipAllowDisabled(
                                "Clones skinned vertex shaders with bone palette SRV at t38 to evaluate previous-frame bone transforms at t108 (diagnostic/experimental; fail-open on unsupported shaders).");
                            if (cfg.skinnedMotionCloneEnabled) {
                                const auto smStats = ContextCensusGetSkinnedMotionStats();
                                TextDisabledWrappedFmt(
                                    "SkinnedMotion: vs=%u/%u (ok/rej) | active=%llu | hits=%llu misses=%llu | faults=%u%s",
                                    smStats.vsSupported,
                                    smStats.vsUnsupported,
                                    static_cast<unsigned long long>(smStats.drawsClonedActive),
                                    static_cast<unsigned long long>(smStats.ringHits),
                                    static_cast<unsigned long long>(smStats.ringMisses),
                                    smStats.faultCount,
                                    smStats.faultTripped ? " [TRIPPED]" : "");
                            }

                            const auto st = edpe::shader_opt::getStats();
                            ImGui::TextDisabled(
                                "ShaderOpt: compiled=0x%X failed=0x%X swaps=[tube=%llu vol=%llu ssao=%llu ibl=%llu]",
                                st.compiledMask,
                                st.failedMask,
                                static_cast<unsigned long long>(st.swaps[0]),
                                static_cast<unsigned long long>(st.swaps[1]),
                                static_cast<unsigned long long>(st.swaps[2]),
                                static_cast<unsigned long long>(st.swaps[3]));
                            ImGui::TextDisabled(
                                "  Phase2 swaps=[ringQ=%llu ringF=%llu glass=%llu]",
                                static_cast<unsigned long long>(st.swaps[4]),
                                static_cast<unsigned long long>(st.swaps[5]),
                                static_cast<unsigned long long>(st.swaps[6]));
                            const auto& visReg = edpe::vis02::ShadowAtlasUpgradeRegistry::instance();
                            ImGui::TextDisabled(
                                "ShadowAtlas: active=%s promoted=%zu companionRS=%zu copyMismatch=%d",
                                edpe::vis02::shadowAtlasPrecisionModeName(
                                    edpe::vis02::sanitizeShadowAtlasPrecisionMode(cfg.shadowAtlasPrecisionActive)),
                                visReg.promotedTextureCount(),
                                visReg.companionRsCount(),
                                visReg.copyMismatchDetected() ? 1 : 0);

                            ImGui::Unindent(14.0f * uiScale);
                        }

                        if (ImGui::CollapsingHeader("Hooks, StationOpt & Render Scale Telemetry")) {
                            const auto stOpt = edpe::station_opt::getDebugStatus();
                            ImGui::TextDisabled(
                                "StationOpt: %s (%s) hooks=%d pad=0x%llX shell=0x%llX rigVeto=%llu shadowSkip=%llu",
                                stOpt.sealed ? "Sealed" : "Unsealed",
                                edpe::station_opt::releaseReasonName(stOpt.lastReason),
                                stOpt.hooksInstalled ? 1 : 0,
                                static_cast<unsigned long long>(stOpt.ownPadAddr),
                                static_cast<unsigned long long>(stOpt.shellAddr),
                                static_cast<unsigned long long>(stOpt.rigVetoes),
                                static_cast<unsigned long long>(stOpt.shadowDrawsSkipped));

                            const auto rsSnap = edpe::cobra_render_scale::LiveRenderScaleHook::instance().snapshot();
                            if (rsSnap.active && rsSnap.layoutValidated) {
                                const char* srcLabel = "Synced";
                                switch (rsSnap.lastSource) {
                                case edpe::RenderScaleSource::kGameMenu: srcLabel = "Game Menu"; break;
                                case edpe::RenderScaleSource::kEdpeUi:   srcLabel = "EDPE"; break;
                                case edpe::RenderScaleSource::kDrs:      srcLabel = "DRS"; break;
                                case edpe::RenderScaleSource::kNone:
                                default:                                 srcLabel = "Synced"; break;
                                }
                                const char* presetLabel = (rsSnap.preset == edpe::RenderScalePreset::kCustom)
                                    ? "Custom"
                                    : edpe::renderScalePresetName(rsSnap.preset);
                                TextDisabledWrappedFmt("RenderScale: Synced (%s) | %s (%.2fx) | last switch %.1f ms",
                                    srcLabel, presetLabel, rsSnap.activeScale, rsSnap.lastSwitchMs);
                            } else {
                                ImGui::TextDisabled("RenderScale: hook %s", rsSnap.failed ? "failed (fallback)" : "standby");
                            }

                            const auto drsDiag = edpe::DrsRuntime::instance().diagnostics();
                            if (cfg.drsEnabled && drsDiag.active) {
                                TextDisabledWrappedFmt("DRS telemetry: %u down / %u up | range %.0f%%-%.0f%%",
                                    drsDiag.switchesDown,
                                    drsDiag.switchesUp,
                                    drsDiag.minScale * 100.0f,
                                    drsDiag.maxScale * 100.0f);
                            } else {
                                ImGui::TextDisabled("DRS telemetry: %s", cfg.drsEnabled ? "paused" : "disabled");
                            }
                        }
                    }
                    endCard(mStyle, uiScale);
                    ImGui::PopID();
                }

                if (showTuningCard) {
                    if (isDrawer) ++drawerMatchedCards;
                    ImGui::PushID("dbg_tuning");
                    if (beginCard("card_dbg_tuning", "TAA, Jitter & Motion Tuning", mStyle, uiScale)) {
                        ImGui::PushID("taav2");
                        if (ImGui::CollapsingHeader("TAAv2 Tuning & Debug")) {
                            bool taaChanged = false;
                            bool taaSaveNow = false;
                            taaChanged |= sliderFloat("Min Alpha", &cfg.taaMinAlpha, 0.01f, 0.25f, "%.3f", mStyle, uiScale);
                            if (ImGui::IsItemDeactivatedAfterEdit()) taaSaveNow = true;
                            taaChanged |= sliderFloat("Max Alpha", &cfg.taaMaxAlpha, 0.05f, 0.60f, "%.2f", mStyle, uiScale);
                            if (ImGui::IsItemDeactivatedAfterEdit()) taaSaveNow = true;
                            taaChanged |= sliderFloat("Base Gamma", &cfg.taaBaseGamma, 0.50f, 2.50f, "%.2f", mStyle, uiScale);
                            if (ImGui::IsItemDeactivatedAfterEdit()) taaSaveNow = true;
                            taaChanged |= sliderFloat("Lock Max Gamma", &cfg.taaLockMaxGamma, 1.00f, 3.50f, "%.2f", mStyle, uiScale);
                            if (ImGui::IsItemDeactivatedAfterEdit()) taaSaveNow = true;
                            taaChanged |= sliderFloat("RCAS Sharpness", &cfg.taaRcasSharpness, 0.0f, 1.0f, "%.2f", mStyle, uiScale);
                            if (ImGui::IsItemDeactivatedAfterEdit()) taaSaveNow = true;

                            if (toggleSwitch("Force 16x Anisotropic Filtering (TAA)", &cfg.taaForceAniso16x, mStyle.useSwitches, mStyle, uiScale)) {
                                taaChanged = true;
                                taaSaveNow = true;
                            }
                            const char* taaDebugItems[] = {
                                "0: Off", "1: Disocclusion", "2: ThinFeatureLock", "3: LumaInstability", "4: SampleCount"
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
                            if (taaSaveNow) cfg.save();
                        }
                        ImGui::PopID();

                        ImGui::PushID("jitter");
                        if (ImGui::CollapsingHeader("Jitter & Telemetry Tuning")) {
                            bool jitter_enabled = ContextCensusGetJitterEnabled();
                            if (toggleSwitch("Enable Projection Jitter (Halton 2,3)", &jitter_enabled, mStyle.useSwitches, mStyle, uiScale)) {
                                ContextCensusSetJitterEnabled(jitter_enabled);
                                cfg.jitterEnabled = jitter_enabled;
                                cfg.save();
                            }
                            bool jitter_override = ContextCensusGetJitterTestOverride();
                            if (toggleSwitch("Force Jitter test override (subpixel vibration test)", &jitter_override, mStyle.useSwitches, mStyle, uiScale)) {
                                ContextCensusSetJitterTestOverride(jitter_override);
                            }

                            bool j_inv_x = ContextCensusGetJitterInvertX();
                            if (toggleSwitch("Invert Jitter X (pass -JitterX to DLSS)", &j_inv_x, mStyle.useSwitches, mStyle, uiScale)) {
                                ContextCensusSetJitterInvertX(j_inv_x);
                                cfg.save();
                            }
                            bool j_inv_y = ContextCensusGetJitterInvertY();
                            if (toggleSwitch("Invert Jitter Y (pass -JitterY to DLSS)", &j_inv_y, mStyle.useSwitches, mStyle, uiScale)) {
                                ContextCensusSetJitterInvertY(j_inv_y);
                                cfg.save();
                            }

                            bool j_swap = ContextCensusGetJitterSwapXY();
                            if (toggleSwitch("Swap Jitter X/Y", &j_swap, mStyle.useSwitches, mStyle, uiScale)) {
                                ContextCensusSetJitterSwapXY(j_swap);
                                cfg.save();
                            }

                            float j_scale = ContextCensusGetJitterScale();
                            if (sliderFloat("Jitter Scale", &j_scale, 0.0f, 2.0f, "%.2f", mStyle, uiScale)) {
                                ContextCensusSetJitterScale(j_scale);
                            }
                            if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();
                            ImGui::SetItemTooltip("1.0 = standard, 0.0 = disable");

                            int j_phases = static_cast<int>(ContextCensusGetJitterPhaseCount());
                            if (sliderInt("Jitter Phase Cycle", &j_phases, 0, 128, "%d", mStyle, uiScale)) {
                                ContextCensusSetJitterPhaseCount(static_cast<unsigned>(j_phases));
                            }
                            if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();
                            ImGui::SetItemTooltip("Base Halton (2,3) cycle (effective phases = clamp(max(base, ceil(8*scale^2)), 8, max(64, min))). AMD FSR automatically uses ffxFsr3UpscalerGetJitterPhaseCount (8*scale^2) to match FSR 3.1.2's internal sequence length.");
                            ImGui::TextDisabled("Active jitter cycle: %u phases", ContextCensusGetActiveJitterPhaseCount());

                            const char* jitter_mode_items[] = { "Auto (Upstream -> D3D11)", "D3D11 CB Only", "Upstream Cobra Hook" };
                            int j_mode = ContextCensusGetJitterMode();
                            if (ImGui::Combo("Jitter Route", &j_mode, jitter_mode_items, 3)) {
                                ContextCensusSetJitterMode(j_mode);
                                cfg.jitterMode = j_mode;
                                cfg.save();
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
                            if (toggleSwitch("Enable jitter.log Recording", &jlog_enabled, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.jitterLogEnabled = jlog_enabled;
                                jlogger.setLoggingEnabled(jlog_enabled);
                                cfg.save();
                            }
                            ImGui::SetItemTooltip("Records subpixel jitter and camera telemetry to jitter.log in the game directory.");

                            int jlog_interval = static_cast<int>(jlogger.getSampleInterval());
                            if (sliderInt("Log Every N Frames", &jlog_interval, 1, 120, "%d frames", mStyle, uiScale)) {
                                const uint32_t clamped_interval = static_cast<uint32_t>(std::clamp(jlog_interval, 1, 600));
                                cfg.jitterLogInterval = clamped_interval;
                                jlogger.setSampleInterval(clamped_interval);
                            }
                            if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();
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
                            if (sliderInt("Disk Flush Interval", &jlog_flush_ms, 250, 5000, "%d ms", mStyle, uiScale)) {
                                const uint32_t clamped_flush = static_cast<uint32_t>(std::clamp(jlog_flush_ms, 100, 10000));
                                cfg.jitterLogFlushMs = clamped_flush;
                                jlogger.setFlushIntervalMs(clamped_flush);
                            }
                            if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();
                            ImGui::SetItemTooltip("How often the background writer flushes buffered telemetry rows to disk.");

                            ImGui::TextDisabled("Rows written: %u", jlogger.getWrittenRowCount());
                            ImGui::SameLine();
                            if (ImGui::SmallButton("Flush Now")) jlogger.flush();
                            ImGui::SameLine();
                            if (ImGui::SmallButton("Clear jitter.log")) jlogger.clearFile();
                        }
                        ImGui::PopID();

                        ImGui::PushID("motion");
                        if (ImGui::CollapsingHeader("Motion Vectors Tuning")) {
                            bool zero_mv = ContextCensusGetZeroMotion();
                            if (toggleSwitch("Zero Motion Vectors (Force stationary 0,0)", &zero_mv, mStyle.useSwitches, mStyle, uiScale)) {
                                ContextCensusSetZeroMotion(zero_mv);
                                cfg.save();
                            }
                            bool m_inv_x = ContextCensusGetMotionInvertX();
                            if (toggleSwitch("Invert Motion X", &m_inv_x, mStyle.useSwitches, mStyle, uiScale)) {
                                ContextCensusSetMotionInvertX(m_inv_x);
                                cfg.save();
                            }
                            if (ImGui::GetContentRegionAvail().x >= 160.0f * uiScale) {
                                ImGui::SameLine();
                            }
                            bool m_inv_y = ContextCensusGetMotionInvertY();
                            if (toggleSwitch("Invert Motion Y", &m_inv_y, mStyle.useSwitches, mStyle, uiScale)) {
                                ContextCensusSetMotionInvertY(m_inv_y);
                                cfg.save();
                            }
                            float m_scale = ContextCensusGetMotionScale();
                            if (sliderFloat("Motion Scale", &m_scale, 0.0f, 2.0f, "%.2f", mStyle, uiScale)) {
                                ContextCensusSetMotionScale(m_scale);
                            }
                            if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();

                            ImGui::Separator();
                            bool rflow_en = ContextCensusGetResidualFlowEnabled();
                            if (toggleSwitch("Residual Optical Flow (Unvectored Objects)", &rflow_en, mStyle.useSwitches, mStyle, uiScale)) {
                                ContextCensusSetResidualFlowEnabled(rflow_en);
                                cfg.save();
                            }
                            bool rtv3_en = ContextCensusGetEmissiveReactiveEnabled();
                            if (toggleSwitch("RTV3 Emissive Reactive Mask (Thrusters/Lasers)", &rtv3_en, mStyle.useSwitches, mStyle, uiScale)) {
                                ContextCensusSetEmissiveReactiveEnabled(rtv3_en);
                                cfg.save();
                            }
                            if (!rtv3_en) ImGui::BeginDisabled();
                            float rtv3_scale = ContextCensusGetEmissiveReactiveScale();
                            if (sliderFloat("Emissive Reactive Strength", &rtv3_scale, 0.0f, 1.0f, "%.2f", mStyle, uiScale)) {
                                ContextCensusSetEmissiveReactiveScale(rtv3_scale);
                            }
                            if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();
                            if (!rtv3_en) ImGui::EndDisabled();

                            if (toggleSwitch("G-Buffer Specular Reactive Mask (All Upscalers)", &cfg.gbufferReactiveMaskEnabled, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.save();
                            }
                            if (!cfg.gbufferReactiveMaskEnabled) ImGui::BeginDisabled();
                            if (sliderFloat("G-Buffer Reactive Strength", &cfg.gbufferReactiveMaskStrength, 0.0f, 1.0f, "%.2f", mStyle, uiScale)) {
                                cfg.gbufferReactiveMaskStrength = std::clamp(cfg.gbufferReactiveMaskStrength, 0.0f, 1.0f);
                            }
                            if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();
                            if (!cfg.gbufferReactiveMaskEnabled) ImGui::EndDisabled();

                            if (toggleSwitch("Geometric Specular AA (Pre-Lighting, Opt-In)", &cfg.gbufferSpecularAaEnabled, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.save();
                            }
                            if (!cfg.gbufferSpecularAaEnabled) ImGui::BeginDisabled();
                            if (sliderFloat("Specular AA Strength (sigma^2)", &cfg.gbufferSpecularAaStrength, 0.0f, 1.0f, "%.2f", mStyle, uiScale)) {
                                cfg.gbufferSpecularAaStrength = std::clamp(cfg.gbufferSpecularAaStrength, 0.0f, 1.0f);
                            }
                            if (ImGui::IsItemDeactivatedAfterEdit()) cfg.save();
                            if (!cfg.gbufferSpecularAaEnabled) ImGui::EndDisabled();

                            bool flowRan = false, rtv3Active = false;
                            uint32_t celCount = 0;
                            ContextCensusGetMotionEnhancementStatus(&flowRan, &rtv3Active, &celCount);
                            const char* flowStatus = flowRan ? "ON" :
                                (rflow_en && nvidia_active) ? "OFF (DLSS native)" :
                                (rflow_en && basic_taa_active) ? "OFF (Basic TAA)" : "OFF";
                            if (edpe::Profiler::instance().isEnabled()) {
                                const float flowMs = edpe::Profiler::instance().getGpuAvgMs(edpe::GpuProfileZone::ResidualFlow);
                                ImGui::TextDisabled("Active: Flow=%s (%.3f ms) | RTV3=%s | Celestial=%u",
                                    flowStatus, flowMs, rtv3Active ? "ON" : "OFF", celCount);
                            } else {
                                ImGui::TextDisabled("Active: Flow=%s | RTV3=%s | Celestial=%u",
                                    flowStatus, rtv3Active ? "ON" : "OFF", celCount);
                            }

                            ImGui::TextDisabled("All tuning settings auto-save to edpe.ini");
                        }
                        ImGui::PopID();
                    }
                    endCard(mStyle, uiScale);
                    ImGui::PopID();
                }

                if (showModEcoCard) {
                    if (isDrawer) ++drawerMatchedCards;
                    if (beginCard("card_mod_ecosystem", "Mod Ecosystem & Proxy Chain", mStyle, uiScale)) {
                        const auto eco = edpe::mod_compat::getSnapshot();
                        if (!eco.scanned) {
                            ImGui::TextDisabled("Ecosystem scan pending first frame...");
                        } else {
                            ImGui::Text("DXGI Chain: %s%s",
                                (eco.dxgiChained && !eco.dxgiChainTarget.empty()) ? eco.dxgiChainTarget.c_str() : "System32\\dxgi.dll (none)",
                                eco.dxgiAutoDiscovered ? " [auto]" : "");
                            if (eco.d3d11Chained && !eco.d3d11ChainTarget.empty()) {
                                if (eco.edhmDetected || eco.d3dxIniPresent) {
                                    ImGui::Text("D3D11 Chain: %s (EDHM/3Dmigoto, overrides=%u)",
                                        eco.d3d11ChainTarget.c_str(),
                                        static_cast<unsigned>(eco.d3dxShaderOverrideCount));
                                } else {
                                    ImGui::Text("D3D11 Chain: %s", eco.d3d11ChainTarget.c_str());
                                }
                            } else if (eco.d3d11FallbackTriggered) {
                                ImGui::TextColored(pal.statusWarn, "D3D11 Chain: System32\\d3d11.dll (fail-open fallback)");
                            } else {
                                ImGui::Text("D3D11 Chain: System32\\d3d11.dll (%s)",
                                    eco.edhmDetected ? "local detected, bypassed" : "none");
                            }
                            ImGui::Text("HUD Compat: %s%s | VIS-04 Structural: %s",
                                edpe::mod_compat::edhmCompatModeToString(eco.edhmCompatMode),
                                eco.edhmTier1Active ? " (Tier-1 active)" : "",
                                eco.structuralHudMatchEnabled ? "On" : "Off");
                            if (eco.localNvapiDetected) {
                                ImGui::Text("Local NVAPI: detected (System32\\nvapi64.dll isolated)");
                            }
                            std::string ovList;
                            auto addOv = [&](const char* name) {
                                if (!ovList.empty()) ovList += ", ";
                                ovList += name;
                            };
                            if (eco.reShadeDetected) addOv("ReShade");
                            if (eco.specialKDetected) addOv("Special K");
                            if (eco.rtssDetected) addOv("RTSS");
                            if (eco.steamOverlayDetected) addOv("Steam");
                            if (eco.discordOverlayDetected) addOv("Discord");
                            if (eco.nvidiaOverlayDetected) addOv("NVIDIA");
                            if (eco.amdOverlayDetected) addOv("AMD");
                            if (eco.renderDocDetected) addOv("RenderDoc");
                            ImGui::Text("Overlays / Injectors: %s", ovList.empty() ? "None" : ovList.c_str());
                            if (eco.isWineOrProton || eco.mangoHudActive || eco.vkBasaltActive || eco.gamescopeActive) {
                                ImGui::Text("Linux / Proton: MangoHud=%d, vkBasalt=%d, Gamescope=%d%s",
                                    eco.mangoHudActive ? 1 : 0,
                                    eco.vkBasaltActive ? 1 : 0,
                                    eco.gamescopeActive ? 1 : 0,
                                    eco.dxvkVendorSpoofDisabled ? ", VendorSpoof=Off" : "");
                            }
                            if (eco.d3dxIniProxyLoopRisk) {
                                ImGui::PushStyleColor(ImGuiCol_Text, pal.statusWarn);
                                ImGui::TextWrapped("Warning: d3dx.ini [System] proxy_d3d11 points to a proxy/EDPE DLL (loop risk). Comment it out when using EDPE cooperative D3D11 chaining.");
                                ImGui::PopStyleColor();
                            }
                            if (eco.specialKDetected) {
                                ImGui::PushStyleColor(ImGuiCol_Text, pal.statusWarn);
                                ImGui::TextWrapped("Warning: Special K detected. Disable Special K Flip Model / FPS cap, and avoid using Special K with Frame Generation.");
                                ImGui::PopStyleColor();
                            }
                            if (eco.rtssDetected) {
                                ImGui::PushStyleColor(ImGuiCol_Text, pal.statusWarn);
                                ImGui::TextWrapped("Note: RTSS detected. Set RTSS FPS cap to 0 when using EDPE Frame Limiter or Frame Generation.");
                                ImGui::PopStyleColor();
                            }
                        }
                    }
                    endCard(mStyle, uiScale);
                }

                if (showDbgKeysCard) {
                    if (isDrawer) ++drawerMatchedCards;
                    ImGui::PushID("dbg_telemetry");
                    if (beginCard("card_dbg_keys", "Profiler & Telemetry", mStyle, uiScale)) {
                        if (ImGui::CollapsingHeader("Profiler, Pacing & Bridge Diagnostics", ImGuiTreeNodeFlags_DefaultOpen)) {
                            const auto dbgHudBind = cfg.keybinds.get(edpe::KeybindAction::TogglePerfHud);
                            const std::string profLabel = dbgHudBind.isBound()
                                ? ("Enable CPU/GPU Profiler (shows in " + edpe::formatKeybind(dbgHudBind) + " HUD)##enable_profiler")
                                : "Enable CPU/GPU Profiler (shows in Performance HUD)##enable_profiler";
                            if (toggleSwitch(profLabel.c_str(), &cfg.enableProfiler, mStyle.useSwitches, mStyle, uiScale)) {
                                edpe::Profiler::instance().setEnabled(cfg.isProfilerEnabled());
                                cfg.save();
                            }
                            if (toggleSwitch("Reflex Flash Indicator (DEV)", &cfg.latencyFlashIndicator, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.save();
                            }
                            const auto pDec = edpe::LatencyManager::instance().lastDecision();
                            const auto scInfo = GetObservedSwapChainPresentInfo();
                            const auto platDiag = edpe::MaxFrameLatencyController::instance().diagnostics();
                            ImGui::TextDisabled("Pacing Owner: %s | Present: %s (Buf=%u, Tear=%d)",
                                edpe::pacingOwnerName(pDec.owner),
                                (scInfo.flipUpgraded || scInfo.nativeFlipModel)
                                    ? (scInfo.exclusiveFullscreen ? "Flip (FS)" : "Flip/MPO")
                                    : "BitBlt",
                                scInfo.bufferCount,
                                scInfo.tearingEnabled ? 1 : 0);
                            ImGui::TextDisabled("PLAT-03: attached=%d cobra=%u applied=%u suppressed=%d",
                                platDiag.attached ? 1 : 0, platDiag.cobraLatency,
                                platDiag.appliedLatency, platDiag.suppressed ? 1 : 0);
                            const auto fgDbgTel = edpe::FgRuntime::instance().telemetry();
                            ImGui::TextDisabled("D3D12 Bridge: cpuWaits=%llu | Copy=%.2f ms | Prepare=%.2f ms",
                                static_cast<unsigned long long>(fgDbgTel.bridgeCpuWaitCount),
                                fgDbgTel.d3d12CopyMs,
                                fgDbgTel.d3d12PrepareMs);
                            if (cfg.isProfilerEnabled() && (app.hud.hudLayout == HudLayout::Pill || app.hud.hudLayout == HudLayout::BarBottom)) {
                                TextDisabledWrapped("Profiler overlay is shown in Vertical, Split 2-Col, and Micro HUD layouts.");
                            }
                            ImGui::Spacing();
                            std::vector<std::string> activeBindItems;
                            activeBindItems.reserve(edpe::kKeybindActionCount);
                            auto pushBindItem = [&](edpe::KeybindAction act, const char* shortDesc) {
                                const auto b = cfg.keybinds.get(act);
                                if (b.isBound()) {
                                    activeBindItems.push_back(edpe::formatKeybind(b) + ": " + shortDesc);
                                }
                            };
                            pushBindItem(edpe::KeybindAction::ToggleMenu, "menu");
                            pushBindItem(edpe::KeybindAction::TogglePerfHud, "perf HUD");
                            pushBindItem(edpe::KeybindAction::OpenUpdatePage, "update");
                            pushBindItem(edpe::KeybindAction::ToggleJitterRecord, "record jitter");
                            pushBindItem(edpe::KeybindAction::JumpTrapManualDump, "jump trap");
                            const float sepWidth = ImGui::CalcTextSize(" | ").x;
                            for (size_t i = 0; i < activeBindItems.size(); ++i) {
                                const float itemWidth = ImGui::CalcTextSize(activeBindItems[i].c_str()).x;
                                if (i > 0) {
                                    const float lastRight = ImGui::GetItemRectMax().x;
                                    const float windowRight = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
                                    if ((windowRight - lastRight) >= (sepWidth + itemWidth)) {
                                        ImGui::SameLine(0.0f, 0.0f);
                                        ImGui::TextDisabled(" | ");
                                        ImGui::SameLine(0.0f, 0.0f);
                                    }
                                }
                                ImGui::TextUnformatted(activeBindItems[i].c_str());
                            }
                        }
                    }
                    endCard(mStyle, uiScale);
                    ImGui::PopID();
                }

                if (showRdocCard) {
                    if (isDrawer) ++drawerMatchedCards;
                    ImGui::PushID("dbg_renderdoc");
                    if (beginCard("card_renderdoc", "RenderDoc", mStyle, uiScale)) {
                        if (ImGui::CollapsingHeader("RenderDoc & GPU Debug Annotations")) {
                            if (rdoc.isAvailable()) {
                                ImGui::TextColored(pal.statusGood,
                                    "RenderDoc attached (API v%d.%d.%d)",
                                    rdoc.apiMajor(), rdoc.apiMinor(), rdoc.apiPatch());
                                const uint32_t captureCount = rdoc.getNumCaptures();
                                ImGui::Text("Captures: %u | Target Control: %s%s",
                                    captureCount,
                                    rdoc.isTargetControlConnected() ? "Connected" : "Standby",
                                    rdoc.isFrameCapturing() ? " | CAPTURING" : "");
                                if (ImGui::Button("Capture Next Frame")) rdoc.triggerCapture(1);
                                ImGui::SameLine();
                                if (ImGui::Button("Capture 3 Frames")) rdoc.triggerCapture(3);
                                ImGui::SameLine();
                                if (ImGui::Button(rdoc.isTargetControlConnected() ? "Show Replay UI" : "Launch Replay UI")) {
                                    rdoc.launchOrShowReplayUI();
                                }
                                bool rdocAnnotations = cfg.renderDocAnnotations;
                                if (toggleSwitch("GPU Debug Annotations & Resource Names", &rdocAnnotations, mStyle.useSwitches, mStyle, uiScale)) {
                                    cfg.renderDocAnnotations = rdocAnnotations;
                                    rdoc.setAnnotationsEnabled(rdocAnnotations);
                                    cfg.save();
                                }
                                bool rdocOverlay = rdoc.isOverlayVisible();
                                if (toggleSwitch("Show RenderDoc Corner Overlay", &rdocOverlay, mStyle.useSwitches, mStyle, uiScale)) {
                                    rdoc.setOverlayVisible(rdocOverlay);
                                }
                                if (captureCount > 0) {
                                    std::string lastPath;
                                    if (rdoc.getCapturePath(captureCount - 1, lastPath) && !lastPath.empty()) {
                                        ImGui::TextDisabled("Last capture: %s", lastPath.c_str());
                                    }
                                }
                            } else if (rdoc.isVulkanLayerActive()) {
                                ImGui::TextColored(pal.statusGood, "RenderDoc / Vulkan Markers Active (Wine/Proton layer)");
                                bool rdocAnnotations = cfg.renderDocAnnotations;
                                if (toggleSwitch("GPU Debug Annotations & Resource Names", &rdocAnnotations, mStyle.useSwitches, mStyle, uiScale)) {
                                    cfg.renderDocAnnotations = rdocAnnotations;
                                    rdoc.setAnnotationsEnabled(rdocAnnotations);
                                    cfg.save();
                                }
                                ImGui::TextWrapped("Capture via host RenderDoc hotkey (F12/PrintScreen) with DXVK_DEBUG=markers.");
                            } else {
                                ImGui::TextDisabled("RenderDoc: Not attached (launch via RenderDoc or ENABLE_VULKAN_RENDERDOC_CAPTURE=1)");
                                bool forceAnn = cfg.renderDocForceAnnotations;
                                if (toggleSwitch("Force GPU Debug Annotations (Proton / PIX / Vulkan)", &forceAnn, mStyle.useSwitches, mStyle, uiScale)) {
                                    cfg.renderDocForceAnnotations = forceAnn;
                                    rdoc.setForceAnnotations(forceAnn);
                                    cfg.save();
                                }
                            }
                        }
                    }
                    endCard(mStyle, uiScale);
                    ImGui::PopID();
                }

                if (showCapturesCard) {
                    if (isDrawer) ++drawerMatchedCards;
                    ImGui::PushID("dbg_captures");
                    if (beginCard("card_captures", "Diagnostics & Captures", mStyle, uiScale)) {
                        if (ImGui::CollapsingHeader("Comparison & Buffer Snapshots")) {
                            const bool can_compare = backend_active && upscaler.isReconstructionActive();
                            const bool compare_running = ContextCensusIsComparisonCapturePending();
                            if (!can_compare || compare_running) ImGui::BeginDisabled();
                            if (ImGui::Button("Capture All Upscaling Backends")) {
                                ContextCensusRequestComparisonCapture();
                            }
                            if (toggleSwitch("Include Performance HUD in comparison images", &cfg.captureOverlayInComparison, mStyle.useSwitches, mStyle, uiScale)) {
                                cfg.save();
                            }
                            if (!can_compare || compare_running) ImGui::EndDisabled();
                            if (!can_compare) {
                                ImGui::TextDisabled("Enable DLSS, DLAA, FSR or TAA to capture comparison");
                            } else if (compare_running) {
                                ImGui::TextColored(pal.statusWarn, "%ls", ContextCensusComparisonProgress()[0] ?
                                    ContextCensusComparisonProgress() : L"Comparison capture starting...");
                            } else if (ui.last_comparison_saved[0] != L'\0') {
                                ImGui::TextColored(pal.statusGood, "%ls", ui.last_comparison_saved);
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
                                ImGui::Text("Depth snapshot: DSV #%d (%ux%u)", ui.depth_snapshot_index, ui.depth_width, ui.depth_height);
                                if (!ui.depth_window_open && ImGui::Button("Show depth snapshot")) ui.depth_window_open = true;
                            }
                            if (ui.color_srv) {
                                ImGui::Text("Scene color candidate: DSV #%d (%ux%u)", ui.color_snapshot_index, ui.color_width, ui.color_height);
                                if (!ui.color_window_open && ImGui::Button("Show scene color snapshot")) ui.color_window_open = true;
                            }
                            if (ui.early_color_srv) {
                                ImGui::Text("Emissive (Early HDR) candidate: %ux%u", ui.early_color_width, ui.early_color_height);
                                if (!ui.early_color_window_open && ImGui::Button("Show emissive / glow snapshot"))
                                    ui.early_color_window_open = true;
                            }
                            if (ui.motion_srv) {
                                ImGui::Text("Motion candidate: %ux%u, current to previous pixels", ui.motion_width, ui.motion_height);
                                if (!ui.motion_window_open && ImGui::Button("Show motion snapshot"))
                                    ui.motion_window_open = true;
                            }
                            if (ui.hud_srv) {
                                ImGui::Text("Cockpit HUD mask candidate: %ux%u", ui.hud_width, ui.hud_height);
                                if (!ui.hud_window_open && ImGui::Button("Show HUD snapshot"))
                                    ui.hud_window_open = true;
                            }
                        }
                    }
                    endCard(mStyle, uiScale);
                    ImGui::PopID();
                }

                if (showTestControlsCard) {
                    if (isDrawer) ++drawerMatchedCards;
                    ImGui::PushID("dbg_test_controls");
                    if (beginCard("card_dbg_test_controls", "Test Controls & Dev Keybinds", mStyle, uiScale)) {
                        if (ImGui::CollapsingHeader("Dev Keybinds & UI Test Triggers")) {
                            drawKeybindRow(edpe::KeybindAction::ToggleJitterRecord);
                            drawKeybindRow(edpe::KeybindAction::JumpTrapManualDump);

                            const auto capturing = s_keybind_input.captureAction();
                            if (capturing.has_value() &&
                                (*capturing == edpe::KeybindAction::ToggleJitterRecord ||
                                 *capturing == edpe::KeybindAction::JumpTrapManualDump)) {
                                ImGui::Spacing();
                                const auto& capMeta = edpe::keybindActionMeta(*capturing);
                                if (capMeta.allowUnbind) {
                                    TextDisabledWrapped("Press any key combination (Esc to cancel, Delete to unbind).");
                                } else {
                                    TextDisabledWrapped("Press any key combination (Esc to cancel).");
                                }
                            } else {
                                bool statusErr = false;
                                const std::string statusMsg = s_keybind_input.statusMessage(&statusErr);
                                const std::string& warnMsg = !statusMsg.empty() ? statusMsg : s_ui_reset_conflict;
                                if (!warnMsg.empty()) {
                                    ImGui::Spacing();
                                    TextColoredWrapped(statusErr || !s_ui_reset_conflict.empty() ? pal.statusWarn : pal.textSecondary,
                                                       "%s", warnMsg.c_str());
                                }
                            }

                            ImGui::Spacing();
                            ImGui::Separator();
                            ImGui::Spacing();

                            const auto distSource = cfg.distributionNexus
                                ? edpe::DistributionSource::NexusMods
                                : edpe::DistributionSource::GitHub;
                            if (ImGui::Button("Preview Update Popup (7s)")) {
                                edpe::UpdateChecker::instance().triggerPreviewPopup(distSource);
                            }
                        }
                    }
                    endCard(mStyle, uiScale);
                    ImGui::PopID();
                }
            }

            if (isDrawer && ui.drawer_filter[0] != '\0' && drawerMatchedCards == 0) {
                ImGui::Spacing();
                ImGui::TextColored(pal.textSecondary, "No settings match \"%s\".", ui.drawer_filter);
                if (ImGui::SmallButton("Clear Filter")) {
                    ui.drawer_filter[0] = '\0';
                }
            }

            if (ImGui::GetScrollY() < ImGui::GetScrollMaxY() - 2.0f) {
                const ImVec2 bPos = ImGui::GetWindowPos();
                const ImVec2 bSz  = ImGui::GetWindowSize();
                const float fadeH = 14.0f * uiScale;
                const ImU32 fadeTop = ImGui::ColorConvertFloat4ToU32(ImVec4(pal.surfaceBase.x, pal.surfaceBase.y, pal.surfaceBase.z, 0.0f));
                const ImU32 fadeBot = ImGui::ColorConvertFloat4ToU32(ImVec4(pal.surfaceBase.x, pal.surfaceBase.y, pal.surfaceBase.z, 0.96f));
                ImGui::GetWindowDrawList()->AddRectFilledMultiColor(
                    ImVec2(bPos.x, bPos.y + bSz.y - fadeH),
                    ImVec2(bPos.x + bSz.x, bPos.y + bSz.y),
                    fadeTop, fadeTop, fadeBot, fadeBot);
            }

            ImGui::EndChild(); // ##f5_body

            if (isSidebar && mStyle.menuRightSide) {
                ImGui::SameLine(0.0f, 6.0f * uiScale);
                ImGui::BeginChild("##sidebar_wrap_r", ImVec2(sidebarW, bodyH), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
                renderNavTabs(true, sidebarW);
                ImGui::EndChild();
            }

            if (isMfdBot) {
                renderNavTabs(false, 0.0f);
            }

            // Footer Bar
            {
                const float fPad = 8.0f * uiScale;
                const float fSepY = ImGui::GetCursorScreenPos().y;
                winDl->AddLine(ImVec2(winPos.x + fPad, fSepY),
                               ImVec2(winMax.x - fPad, fSepY),
                               ImGui::ColorConvertFloat4ToU32(pal.borderSubtle), 1.0f);
                ImGui::Dummy(ImVec2(0.0f, 3.0f * uiScale));

                ImGui::PushFont(nullptr, menuBaseFont * 0.90f);
                const auto footerMenuBind = cfg.keybinds.get(edpe::KeybindAction::ToggleMenu);
                const auto footerHudBind = cfg.keybinds.get(edpe::KeybindAction::TogglePerfHud);
                std::string footerLeft = edpe::formatKeybind(footerMenuBind) + ": menu";
                if (footerHudBind.isBound()) {
                    footerLeft += "  |  " + edpe::formatKeybind(footerHudBind) + ": HUD";
                }
                footerLeft += "  |  Auto-saved";
                const float footerAvailW = ImGui::GetContentRegionAvail().x;
                const float footerLeftW = ImGui::CalcTextSize(footerLeft.c_str()).x;
                ImGui::TextColored(pal.textMuted, "%s", footerLeft.c_str());

                const char* donateLabel = "Donate";
                const char* donateUrl = "https://donatr.ee/filispeen";
                const char* authorLabel = "by FILISPEEN";
                const char* authorUrl = "https://github.com/filispeen/EDPE";
                const float donateWidth = ImGui::CalcTextSize(donateLabel).x;
                const float authorWidth = ImGui::CalcTextSize(authorLabel).x;
                const float dotR = 1.6f * uiScale;
                const float sepPad = 6.0f * uiScale;
                const float dotSpan = sepPad * 2.0f + dotR * 2.0f;
                const float rightBlockWidth = donateWidth + dotSpan + authorWidth;
                if (footerAvailW > footerLeftW + rightBlockWidth + 12.0f * uiScale) {
                    ImGui::SameLine();
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - rightBlockWidth);
                }

                auto drawFooterLink = [&](const char* label, const char* url) {
                    ImGui::TextColored(pal.accentPrimary, "%s", label);
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                        const ImVec2 pMin = ImGui::GetItemRectMin();
                        const ImVec2 pMax = ImGui::GetItemRectMax();
                        winDl->AddLine(ImVec2(pMin.x, pMax.y), ImVec2(pMax.x, pMax.y),
                                       ImGui::ColorConvertFloat4ToU32(pal.accentHover));
                        ImGui::SetTooltip("Open %s", url);
                    }
                    if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
                        ShellExecuteA(nullptr, "open", url, nullptr, nullptr, SW_SHOWNORMAL);
                    }
                };

                drawFooterLink(donateLabel, donateUrl);
                ImGui::SameLine(0.0f, 0.0f);
                const ImVec2 dotPos = ImGui::GetCursorScreenPos();
                const float lineH = ImGui::GetTextLineHeight();
                winDl->AddCircleFilled(
                    ImVec2(dotPos.x + sepPad + dotR, dotPos.y + lineH * 0.5f),
                    dotR, ImGui::ColorConvertFloat4ToU32(pal.textMuted));
                ImGui::Dummy(ImVec2(dotSpan, lineH));
                ImGui::SameLine(0.0f, 0.0f);
                drawFooterLink(authorLabel, authorUrl);
                ImGui::PopFont();
            }

            // Persist dragged position & resized dimensions on mouse release
            if (!mStyle.menuFixed) {
                static bool s_is_interacting_menu = false;
                if ((ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows) ||
                     ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) &&
                    ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    s_is_interacting_menu = true;
                }
                if (s_is_interacting_menu && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
                    const ImVec2 curPos = ImGui::GetWindowPos();
                    const ImVec2 curSz = ImGui::GetWindowSize();
                    bool changed = false;
                    if (std::fabs(curPos.x - cfg.menuPosX) > 1.0f || std::fabs(curPos.y - cfg.menuPosY) > 1.0f) {
                        cfg.menuPosX = curPos.x;
                        cfg.menuPosY = curPos.y;
                        changed = true;
                    }
                    if (std::fabs(curSz.x - cfg.menuWidth) > 1.0f || std::fabs(curSz.y - cfg.menuHeight) > 1.0f) {
                        cfg.menuWidth = curSz.x;
                        cfg.menuHeight = curSz.y;
                        changed = true;
                    }
                    if (changed) {
                        cfg.save();
                    }
                    s_is_interacting_menu = false;
                }
            }

            // Draw window backdrop, optional frosted blur, scanlines, and chamfered/rounded chrome behind content
            winDl->ChannelsSetCurrent(0);
            drawWindowBackdropAndChrome(winDl, winPos, winMax, mStyle, uiScale,
                                        wantMenuBlur ? blurTex : 0, display);
            winDl->ChannelsMerge();
            if (wantMenuBlur && blurTex != 0) {
                unionBlurRect(winPos.x, winPos.y, winMax.x, winMax.y);
            }
        }
        ImGui::End();

        if (menuFont) {
            ImGui::PopFont();
        }

        if (!window_open) {
            menu_visible.store(false);
            s_keybind_input.onMenuClosed();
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
                edpe::ui_theme::toggleSwitch("Contrast preview", &ui.depth_contrast, mStyle.useSwitches, mStyle, uiScale);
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

#ifdef EDPE_TEST_EXPORTS
    EdpeDebugFrame(cfg.isDevModeEnabled(), draw_menu);
#endif

    if (show_update_popup) {
        const auto snap = updateChecker.getPopupSnapshot();
        if (snap.visible && snap.fadeAlpha > 0.001f) {
            using namespace edpe::ui_theme;
            const ImVec2 display = ImGui::GetIO().DisplaySize;
            const float dispW = (display.x > 0.0f) ? display.x : 1920.0f;
            const float dispH = (display.y > 0.0f) ? display.y : 1080.0f;
            const float a = snap.fadeAlpha;

            ResolvedSurfaceStyle popupStyle = app.menu;
            popupStyle.chamferSize = (std::min)(popupStyle.chamferSize, 10.0f);
            if (popupStyle.shape == CornerShape::Pill) {
                popupStyle.shape = CornerShape::Rounded;
                popupStyle.radius = 12.0f;
            }
            auto& pp = popupStyle.palette;
            pp.surfaceBase.w *= a;
            pp.surfaceRaised.w *= a;
            pp.borderSubtle.w *= a;
            pp.borderStrong.w *= a;
            pp.accentBorder.w *= a;
            pp.accentPrimary.w *= a;
            pp.scanlineCol.w *= a;
            pp.trackBg.w *= a;
            pp.textPrimary.w *= a;
            pp.textSecondary.w *= a;
            pp.textMuted.w *= a;
            pp.textOnAccent.w *= a;

            applyImGuiStyle(ImGui::GetStyle(), s_base_imgui_style, popupStyle, uiScale);
            ImGui::GetIO().FontGlobalScale = 1.0f;
            ImFont* popupFont = selectFont(ui.fonts, popupStyle.font);
            if (popupFont) {
                ImGui::PushFont(popupFont, 0.0f);
            }

            const float margin = 18.0f * uiScale;
            const float popupW = std::clamp(340.0f * uiScale, 260.0f, (std::max)(260.0f, dispW - 2.0f * margin));
            float posY = margin;
            if (show_perf) {
                float hudRect[4]{};
                if (edpe::PerfTracker::instance().lastOverlayRect(hudRect) &&
                    hudRect[2] > dispW - popupW - 2.0f * margin &&
                    hudRect[1] < 180.0f * uiScale) {
                    posY = (std::min)(dispH - 120.0f * uiScale, hudRect[3] + 10.0f * uiScale);
                }
            }

            ImGui::SetNextWindowPos(ImVec2(dispW - margin, posY), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
            ImGui::SetNextWindowSizeConstraints(ImVec2(popupW, 0.0f), ImVec2(popupW, dispH * 0.5f));
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, a);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * uiScale, 11.0f * uiScale));

            constexpr ImGuiWindowFlags kPopupFlags =
                ImGuiWindowFlags_NoDecoration |
                ImGuiWindowFlags_NoInputs |
                ImGuiWindowFlags_NoNav |
                ImGuiWindowFlags_NoMove |
                ImGuiWindowFlags_NoSavedSettings |
                ImGuiWindowFlags_NoFocusOnAppearing |
                ImGuiWindowFlags_AlwaysAutoResize |
                ImGuiWindowFlags_NoBackground;

            if (ImGui::Begin("##edpe_update_notification", nullptr, kPopupFlags)) {
                ImDrawList* popDl = ImGui::GetWindowDrawList();
                popDl->ChannelsSplit(2);
                popDl->ChannelsSetCurrent(1);

                const ImVec2 winPos = ImGui::GetWindowPos();
                const float contentRight = winPos.x + popupW - 14.0f * uiScale;

                // Header row: accent dot + title + version pill
                const float lineH = ImGui::GetTextLineHeight();
                const ImVec2 rowStart = ImGui::GetCursorScreenPos();
                const float dotR = 4.0f * uiScale;
                popDl->AddCircleFilled(
                    ImVec2(rowStart.x + dotR, rowStart.y + lineH * 0.5f),
                    dotR, ImGui::ColorConvertFloat4ToU32(pp.accentPrimary));
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + dotR * 2.0f + 7.0f * uiScale);
                const char* titleText = popupStyle.uppercaseHeaders
                    ? "EDPE UPDATE AVAILABLE"
                    : "EDPE Update Available";
                ImGui::TextColored(pp.textPrimary, "%s", titleText);

                if (!snap.latestVersion.empty()) {
                    const ImVec2 verSz = ImGui::CalcTextSize(snap.latestVersion.c_str());
                    const float pillPadX = 7.0f * uiScale;
                    const float pillPadY = 2.0f * uiScale;
                    const float pillW = verSz.x + pillPadX * 2.0f;
                    const float pillH = verSz.y + pillPadY * 2.0f;
                    const ImVec2 pillMin(contentRight - pillW, rowStart.y + (lineH - pillH) * 0.5f);
                    const ImVec2 pillMax(contentRight, pillMin.y + pillH);
                    popDl->AddRectFilled(pillMin, pillMax, ImGui::ColorConvertFloat4ToU32(pp.surfaceRaised), pillH * 0.5f);
                    popDl->AddRect(pillMin, pillMax, ImGui::ColorConvertFloat4ToU32(pp.accentBorder), pillH * 0.5f);
                    popDl->AddText(ImVec2(pillMin.x + pillPadX, pillMin.y + pillPadY),
                                   ImGui::ColorConvertFloat4ToU32(pp.accentPrimary),
                                   snap.latestVersion.c_str());
                }

                ImGui::Dummy(ImVec2(0.0f, 3.0f * uiScale));
                ImGui::TextColored(pp.textSecondary, "Current: %s  ->  Latest: %s",
                    snap.currentVersion.c_str(), snap.latestVersion.c_str());

                ImGui::Dummy(ImVec2(0.0f, 4.0f * uiScale));
                const auto updBind = cfg.keybinds.get(edpe::KeybindAction::OpenUpdatePage);
                if (updBind.isBound()) {
                    const std::string updKeyStr = edpe::formatKeybind(updBind);
                    const ImVec2 keyPos = ImGui::GetCursorScreenPos();
                    const ImVec2 keyTextSz = ImGui::CalcTextSize(updKeyStr.c_str());
                    const float keyPadX = 6.0f * uiScale;
                    const float keyPadY = 2.0f * uiScale;
                    const float keyW = keyTextSz.x + keyPadX * 2.0f;
                    const float keyH = keyTextSz.y + keyPadY * 2.0f;
                    popDl->AddRectFilled(keyPos, ImVec2(keyPos.x + keyW, keyPos.y + keyH),
                                         ImGui::ColorConvertFloat4ToU32(pp.accentPrimary), 4.0f * uiScale);
                    popDl->AddText(ImVec2(keyPos.x + keyPadX, keyPos.y + keyPadY),
                                   ImGui::ColorConvertFloat4ToU32(pp.textOnAccent), updKeyStr.c_str());
                    ImGui::Dummy(ImVec2(keyW, keyH));
                    ImGui::SameLine(0.0f, 7.0f * uiScale);
                    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + keyPadY);
                    ImGui::PushStyleColor(ImGuiCol_Text, pp.textPrimary);
                    ImGui::TextWrapped("Press %s to open the mod download page (%s)",
                        updKeyStr.c_str(), edpe::distributionSourceLabel(snap.source));
                    ImGui::PopStyleColor();
                } else {
                    ImGui::PushStyleColor(ImGuiCol_Text, pp.textPrimary);
                    ImGui::TextWrapped("Update available on %s (download hotkey unbound).",
                        edpe::distributionSourceLabel(snap.source));
                    ImGui::PopStyleColor();
                }

                ImGui::Dummy(ImVec2(0.0f, 6.0f * uiScale));
                const ImVec2 barPos = ImGui::GetCursorScreenPos();
                const float barW = (std::max)(40.0f, ImGui::GetContentRegionAvail().x);
                const float barH = 3.0f * uiScale;
                const float fillW = barW * std::clamp(snap.remainingFraction, 0.0f, 1.0f);
                popDl->AddRectFilled(barPos, ImVec2(barPos.x + barW, barPos.y + barH),
                                     ImGui::ColorConvertFloat4ToU32(pp.trackBg), barH * 0.5f);
                if (fillW > 0.5f) {
                    popDl->AddRectFilled(barPos, ImVec2(barPos.x + fillW, barPos.y + barH),
                                         ImGui::ColorConvertFloat4ToU32(pp.accentPrimary), barH * 0.5f);
                }
                ImGui::Dummy(ImVec2(barW, barH));

                ImGuiWindow* curPopWin = ImGui::GetCurrentWindow();
                const ImVec2 popPad = ImGui::GetStyle().WindowPadding;
                const ImVec2 winMax(
                    winPos.x + popupW,
                    (std::max)(winPos.y + 40.0f * uiScale, curPopWin->DC.CursorMaxPos.y + popPad.y));

                popDl->ChannelsSetCurrent(0);
                drawWindowBackdropAndChrome(popDl, winPos, winMax, popupStyle, uiScale,
                                            wantPopupBlur ? blurTex : 0, display);
                popDl->ChannelsMerge();
                if (wantPopupBlur && blurTex != 0) {
                    unionBlurRect(winPos.x, winPos.y, winMax.x, winMax.y);
                }
            }
            ImGui::End();
            ImGui::PopStyleVar(2);
            if (popupFont) {
                ImGui::PopFont();
            }
        }
    }


    static UiBlurCallbackState s_blurCbState{};
    if (blurTex != 0 && blurBackbuffer) {
        s_blurCbState = UiBlurCallbackState{
            &ui.blur_pass,
            ui.context,
            blurBackbuffer.Get(),
            ui.backbuffer_rtv,
            blurRadius,
            blurDirtyRect,
            hasBlurDirtyRect
        };
        ImDrawList* bgDl = ImGui::GetBackgroundDrawList();
        bgDl->AddCallback(runUiBlurCallback, &s_blurCbState);
        bgDl->AddCallback(ImDrawCallback_ResetRenderState, nullptr);
    }

    if (show_flash_box) {
        const ImVec2 disp = ImGui::GetIO().DisplaySize;
        const float boxY = ((disp.y > 0.0f) ? disp.y * 0.5f : 540.0f) - 8.0f;
        const bool flashOn = edpe::LatencyManager::instance().consumeFlashBoxActive();
        const ImU32 col = flashOn ? IM_COL32(255, 255, 255, 255) : IM_COL32(0, 0, 0, 255);
        ImGui::GetForegroundDrawList()->AddRectFilled(ImVec2(0.0f, boxY), ImVec2(16.0f, boxY + 16.0f), col);
    }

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
        ui.blur_pass.onResize();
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
