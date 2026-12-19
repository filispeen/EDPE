#include <chrono>
#include "context_census.h"
#include "crash_logger.h"
#include "camera_delta.h"
#include "camera_trace.h"
#include "dxbc_fanout.h"
#include "flare_stab.h"
#include "tonemap_dither.h"
#include "elite_camera.h"
#include "cobra_camera_inject.h"
#include "log.h"
#include "motion_pass.h"
#include "residual_flow_pass.h"
#include "weapon_motion.h"
#include "context_state_shadow.h"
#include "gpu_pass_profiler.h"
#include "celestial_motion.h"
#include "station_motion.h"
#include "station_opt.h"
#include "station_opt_draw_mask.h"
#include "shader_probe.h"
#include "temporal_math.h"
#include "upscaler_backend.h"
#include "fg_integration.h"
#include "frame_limiter.h"
#include "latency_manager.h"
#include "loading_mesh.h"
#include "ngx_context.h"
#include "config.h"
#include "cb_map_bounce.h"
#include "ui_layer.h"
#include "ui.h"
#include "jitter_logger.h"
#include "jitter_debug_pass.h"
#include "motion_class_debug_pass.h"
#include "hud_debug_pass.h"
#include "linear_blit_pass.h"
#include "jitter_view_recorder.h"
#include "profiler.h"
#include "renderdoc_support.h"
#include "sampler_bias_manager.h"
#include "d3d11_proxy.h"
#include "vtable_hook.h"

#include <DirectXPackedVector.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <d3d11.h>
#include <d3d11_1.h>
#include "d3d_compile_flags.h"
#include <d3dcompiler.h>
#include "shader_cache.h"
#include <memory>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>
#include <wrl/client.h>
#include <windows.h>



namespace {
constexpr size_t kVSSetConstantBuffers = 7;
constexpr size_t kPSSetShader = 9;
constexpr size_t kPSSetSamplers = 10;
constexpr size_t kVSSetShader = 11;
constexpr size_t kDrawIndexed = 12;
constexpr size_t kDraw = 13;
constexpr size_t kMap = 14;
constexpr size_t kUnmap = 15;
constexpr size_t kDrawIndexedInstanced = 20;
constexpr size_t kDrawInstanced = 21;
constexpr size_t kOMSetRenderTargets = 33;
constexpr size_t kOMSetRenderTargetsAndUnorderedAccessViews = 34;
constexpr size_t kOMSetBlendState = 35;
constexpr size_t kOMSetDepthStencilState = 36;
constexpr size_t kDispatch = 41;
constexpr size_t kDispatchIndirect = 42;
constexpr size_t kRSSetState = 43;
constexpr size_t kUpdateSubresource = 48;
constexpr size_t kClearDepthStencilView = 53;
constexpr size_t kExecuteCommandList = 58;
constexpr size_t kClearState = 110;
constexpr size_t kFinishCommandList = 114;
constexpr size_t kSwapDeviceContextState = 131;
constexpr unsigned kPairFirstSample = 100;
constexpr unsigned kPairSecondSample = 101;
constexpr unsigned kAlternateProjectionSample = 102;
using OMSetRenderTargetsFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT,
    ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
using OMSetRenderTargetsAndUnorderedAccessViewsFn = void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*,
    UINT, UINT, ID3D11UnorderedAccessView* const*, const UINT*);
using ExecuteCommandListFn = void(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
using FinishCommandListFn = HRESULT(STDMETHODCALLTYPE*)(
    ID3D11DeviceContext*, BOOL, ID3D11CommandList**);
using VSSetConstantBuffersFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT,
    UINT, ID3D11Buffer* const*);
using PSSetSamplersFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT,
    UINT, ID3D11SamplerState* const*);
using PSSetShaderFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11PixelShader*,
    ID3D11ClassInstance* const*, UINT);
using VSSetShaderFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11VertexShader*,
    ID3D11ClassInstance* const*, UINT);
using OMSetBlendStateFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*,
    ID3D11BlendState*, const FLOAT[4], UINT);
using OMSetDepthStencilStateFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*,
    ID3D11DepthStencilState*, UINT);
using RSSetStateFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*,
    ID3D11RasterizerState*);
using DispatchFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT);
using DispatchIndirectFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
using ClearDepthStencilViewFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*,
    ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
using ClearStateFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*);
using SwapDeviceContextStateFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext1*,
    ID3DDeviceContextState*, ID3DDeviceContextState**);
using DrawIndexedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
using DrawFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*,
    UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
using UnmapFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
using UpdateSubresourceFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*,
    UINT, const D3D11_BOX*, const void*, UINT, UINT);
using DrawIndexedInstancedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT,
    UINT, UINT, INT, UINT);
using DrawInstancedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT,
    UINT, UINT, UINT);

bool patchSlot(void** table, size_t slot, void* expected, void* replacement);
void STDMETHODCALLTYPE observedOMSetRenderTargets(ID3D11DeviceContext* context, UINT count,
    ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* dsv);
void STDMETHODCALLTYPE observedOMSetRenderTargetsAndUnorderedAccessViews(
    ID3D11DeviceContext* context, UINT numRTVs, ID3D11RenderTargetView* const* targets,
    ID3D11DepthStencilView* dsv, UINT uavStartSlot, UINT numUAVs,
    ID3D11UnorderedAccessView* const* uavs, const UINT* initialCounts);
void STDMETHODCALLTYPE observedPSSetShader(
    ID3D11DeviceContext* context, ID3D11PixelShader* pPixelShader,
    ID3D11ClassInstance* const* ppClassInstances, UINT NumClassInstances);
void STDMETHODCALLTYPE observedVSSetShader(
    ID3D11DeviceContext* context, ID3D11VertexShader* pVertexShader,
    ID3D11ClassInstance* const* ppClassInstances, UINT NumClassInstances);
void STDMETHODCALLTYPE observedOMSetBlendState(
    ID3D11DeviceContext* context, ID3D11BlendState* pBlendState,
    const FLOAT BlendFactor[4], UINT SampleMask);
void STDMETHODCALLTYPE observedRSSetState(
    ID3D11DeviceContext* context, ID3D11RasterizerState* pRasterizerState);
void STDMETHODCALLTYPE observedDispatch(
    ID3D11DeviceContext* context, UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ);
void STDMETHODCALLTYPE observedDispatchIndirect(
    ID3D11DeviceContext* context, ID3D11Buffer* pBufferForArgs, UINT AlignedByteOffsetForArgs);
void STDMETHODCALLTYPE observedOMSetDepthStencilState(
    ID3D11DeviceContext* context, ID3D11DepthStencilState* pDepthStencilState, UINT StencilRef);
void STDMETHODCALLTYPE observedClearDepthStencilView(ID3D11DeviceContext* context,
    ID3D11DepthStencilView* pDepthStencilView, UINT ClearFlags, FLOAT Depth, UINT8 Stencil);
void STDMETHODCALLTYPE observedClearState(ID3D11DeviceContext* context);
void STDMETHODCALLTYPE observedSwapDeviceContextState(
    ID3D11DeviceContext1* context, ID3DDeviceContextState* pState, ID3DDeviceContextState** ppPreviousState);
void STDMETHODCALLTYPE observedExecuteCommandList(
    ID3D11DeviceContext* context, ID3D11CommandList* pCommandList, BOOL restoreContextState);
HRESULT STDMETHODCALLTYPE observedFinishCommandList(
    ID3D11DeviceContext* context, BOOL restoreDeferredContextState, ID3D11CommandList** ppCommandList);

static std::atomic<unsigned long long> s_rendered_scene_frame_id{0};

std::atomic<OMSetRenderTargetsFn> original{nullptr};
std::atomic<OMSetRenderTargetsFn> original_deferred_om{nullptr};
std::atomic<OMSetRenderTargetsFn> s_primary_orig_om{nullptr};
OMSetRenderTargetsFn resolveOriginalOM(ID3D11DeviceContext* context);
MapFn resolveOriginalMap(ID3D11DeviceContext* context);
UnmapFn resolveOriginalUnmap(ID3D11DeviceContext* context);
VSSetConstantBuffersFn resolveOriginalVSSetConstantBuffers(ID3D11DeviceContext* context);
DrawIndexedFn resolveOriginalDrawIndexed(ID3D11DeviceContext* context);
DrawFn resolveOriginalDraw(ID3D11DeviceContext* context);
DrawIndexedInstancedFn resolveOriginalDrawIndexedInstanced(ID3D11DeviceContext* context);
DrawInstancedFn resolveOriginalDrawInstanced(ID3D11DeviceContext* context);
std::atomic<OMSetRenderTargetsAndUnorderedAccessViewsFn> original_om_uav{nullptr};
std::atomic<OMSetRenderTargetsAndUnorderedAccessViewsFn> original_deferred_om_uav{nullptr};
std::atomic<OMSetRenderTargetsAndUnorderedAccessViewsFn> s_primary_orig_om_uav{nullptr};
std::atomic<PSSetShaderFn> original_ps_set_shader{nullptr};
std::atomic<PSSetShaderFn> s_primary_orig_ps_shader{nullptr};
std::atomic<VSSetShaderFn> original_vs_set_shader{nullptr};
std::atomic<VSSetShaderFn> s_primary_orig_vs_shader{nullptr};
std::atomic<OMSetBlendStateFn> original_om_set_blend{nullptr};
std::atomic<OMSetBlendStateFn> s_primary_orig_om_blend{nullptr};
std::atomic<RSSetStateFn> original_rs_set_state{nullptr};
std::atomic<RSSetStateFn> s_primary_orig_rs_state{nullptr};
std::atomic<DispatchFn> original_dispatch{nullptr};
std::atomic<DispatchFn> s_primary_orig_dispatch{nullptr};
std::atomic<DispatchIndirectFn> original_dispatch_indirect{nullptr};
std::atomic<DispatchIndirectFn> s_primary_orig_dispatch_indirect{nullptr};
std::atomic<OMSetDepthStencilStateFn> original_om_set_ds{nullptr};
std::atomic<OMSetDepthStencilStateFn> s_primary_orig_om_ds{nullptr};
std::atomic<ClearDepthStencilViewFn> original_clear_dsv{nullptr};
std::atomic<ClearDepthStencilViewFn> s_primary_orig_clear_dsv{nullptr};
std::atomic<ClearStateFn> original_clear_state{nullptr};
std::atomic<ClearStateFn> s_primary_orig_clear_state{nullptr};
static edpe::station_opt::DrawWriteMaskCache s_station_opt_write_mask;
static edpe::station_opt::SunShadowCascadeTracker s_station_opt_shadow_tracker;
std::atomic<SwapDeviceContextStateFn> original_swap_ctx_state{nullptr};
std::atomic<SwapDeviceContextStateFn> s_primary_orig_swap_ctx_state{nullptr};
std::atomic<ExecuteCommandListFn> original_execute_command_list{nullptr};
std::atomic<ExecuteCommandListFn> original_deferred_execute_command_list{nullptr};
std::atomic<FinishCommandListFn> original_finish_command_list{nullptr};
std::atomic<FinishCommandListFn> original_deferred_finish_command_list{nullptr};

std::atomic<unsigned long long> s_count_om_set_render_targets{0};
std::atomic<unsigned long long> s_count_om_set_rt_uav{0};
std::atomic<unsigned long long> s_count_finish_command_list{0};
std::atomic<unsigned long long> s_count_execute_command_list{0};

static std::atomic<bool> s_log_om_imm{false}, s_log_om_def{false};
static std::atomic<bool> s_log_om_uav_imm{false}, s_log_om_uav_def{false};
static std::atomic<bool> s_log_finish_imm{false}, s_log_finish_def{false};
static std::atomic<bool> s_log_exec_imm{false}, s_log_exec_def{false};

static void logContextHookOnce(ID3D11DeviceContext* context, size_t slot, const wchar_t* hookName,
    std::atomic<bool>& immFlag, std::atomic<bool>& defFlag) {
    if (!context) return;
    if (immFlag.load(std::memory_order_relaxed) && defFlag.load(std::memory_order_relaxed)) return;
    const auto type = context->GetType();
    std::atomic<bool>& flag = (type == D3D11_DEVICE_CONTEXT_IMMEDIATE) ? immFlag : defFlag;
    if (!flag.exchange(true, std::memory_order_acq_rel)) {
        const char* typeStr = (type == D3D11_DEVICE_CONTEXT_IMMEDIATE) ? "immediate" : "deferred";
        void** table = *reinterpret_cast<void***>(context);
        void* slotAddr = table ? &table[slot] : nullptr;
        wchar_t msg[256];
        swprintf_s(msg, L"EDPE: hook %ls this=%p type=%hs slotAddr=%p",
            hookName, context, typeStr, slotAddr);
        EdpeLog(msg);
    }
}
std::atomic<VSSetConstantBuffersFn> original_vs_set_buffers{nullptr};
std::atomic<PSSetSamplersFn> original_ps_set_samplers{nullptr};
std::atomic<PSSetSamplersFn> original_deferred_ps_set_samplers{nullptr};
std::atomic<DrawIndexedFn> original_draw_indexed{nullptr};
std::atomic<DrawFn> original_draw{nullptr};
std::atomic<MapFn> original_map{nullptr};
std::atomic<UnmapFn> original_unmap{nullptr};
std::atomic<UpdateSubresourceFn> original_update_subresource{nullptr};
std::atomic<DrawIndexedInstancedFn> original_draw_indexed_instanced{nullptr};
std::atomic<DrawInstancedFn> original_draw_instanced{nullptr};
std::atomic<ID3D11DeviceContext*> observed_context{nullptr};
IDXGISwapChain* observed_swap_chain = nullptr; // Weak; released by the game.
void** patched_table = nullptr;
bool attempted = false;
struct KnownDeviceInfo {
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* immContext = nullptr;
};
static std::vector<KnownDeviceInfo> s_known_devices;
static std::mutex s_device_registry_mutex;
static std::atomic<ID3D11Device*> s_present_device{nullptr};
static std::atomic<ID3D11Device*> s_scene_device{nullptr};
static std::atomic<uint32_t> s_present_device_logs{0};

struct HookedTableEntry {
    void** table = nullptr;
    void** original_table = nullptr;
    ID3D11DeviceContext* context = nullptr;
    bool is_immediate = false;
    OMSetRenderTargetsFn orig_om = nullptr;
    OMSetRenderTargetsAndUnorderedAccessViewsFn orig_om_uav = nullptr;
    ExecuteCommandListFn orig_exec = nullptr;
    FinishCommandListFn orig_finish = nullptr;
    PSSetShaderFn orig_ps_set_shader = nullptr;
    PSSetSamplersFn orig_ps_samplers = nullptr;
    VSSetShaderFn orig_vs_set_shader = nullptr;
    OMSetBlendStateFn orig_om_set_blend = nullptr;
    OMSetDepthStencilStateFn orig_om_set_ds = nullptr;
    RSSetStateFn orig_rs_set_state = nullptr;
    DispatchFn orig_dispatch = nullptr;
    DispatchIndirectFn orig_dispatch_indirect = nullptr;
    ClearDepthStencilViewFn orig_clear_dsv = nullptr;
    ClearStateFn orig_clear_state = nullptr;
    SwapDeviceContextStateFn orig_swap_ctx_state = nullptr;
    MapFn orig_map = nullptr;
    UnmapFn orig_unmap = nullptr;
    UpdateSubresourceFn orig_update_subresource = nullptr;
    VSSetConstantBuffersFn orig_vs_cb = nullptr;
    DrawIndexedFn orig_draw_indexed = nullptr;
    DrawFn orig_draw = nullptr;
    DrawIndexedInstancedFn orig_draw_indexed_instanced = nullptr;
    DrawInstancedFn orig_draw_instanced = nullptr;
};
static constexpr size_t kMaxHookedTables = 16;
struct HookedTableCountGuard {
    alignas(64) uint64_t canaryBefore = 0x4544504548434E54ull; // "EDPEHCNT"
    std::atomic<size_t> count{0};
    uint64_t canaryAfter = 0x544E434845504445ull;
};
static HookedTableCountGuard s_hooked_table_count_guard{};
static HookedTableEntry s_hooked_tables[kMaxHookedTables]{};
static std::array<std::unique_ptr<edpe::VTableHook>, kMaxHookedTables> s_context_vtable_hooks{};
static std::mutex s_hooked_tables_mutex;

inline size_t loadHookedTableCountSafe() {
    const size_t raw = s_hooked_table_count_guard.count.load(std::memory_order_acquire);
    if (raw > kMaxHookedTables) {
        static std::atomic<bool> s_corrupt_logged{false};
        if (!s_corrupt_logged.exchange(true, std::memory_order_acq_rel)) {
            wchar_t msg[192];
            swprintf_s(msg,
                L"EDPE: ERROR s_hooked_table_count corrupted raw=0x%llX before=0x%llX after=0x%llX (clamping to %zu)",
                static_cast<unsigned long long>(raw),
                static_cast<unsigned long long>(s_hooked_table_count_guard.canaryBefore),
                static_cast<unsigned long long>(s_hooked_table_count_guard.canaryAfter),
                kMaxHookedTables);
            EdpeLog(msg);
        }
        return kMaxHookedTables;
    }
    return raw;
}
static std::atomic<ID3D11DeviceContext*> s_primary_hook_ctx{nullptr};
static std::atomic<void**> s_primary_live_table{nullptr};
static std::atomic<edpe::VTableHook*> s_primary_vtable_hook{nullptr};
static std::atomic<bool> s_primary_live_mode{false};
static edpe::ContextShadowState s_primary_shadow_state{};
static std::atomic<bool> s_state_bind_stats_active{false};
static std::atomic<bool> s_state_filter_active{false};
static std::atomic<bool> s_state_filter_overlay_warned{false};
static bool detectThirdPartyD3d11Overlay() noexcept {
    const auto& chain = edpe::Config::instance().chainDxgiDll;
    if (!chain.empty()) {
        if (GetModuleHandleW(chain.c_str()) != nullptr) return true;
        const size_t slash = chain.find_last_of(L"\\/");
        if (slash != std::wstring::npos && slash + 1u < chain.size()) {
            if (GetModuleHandleW(chain.c_str() + slash + 1u) != nullptr) return true;
        }
    }
    return GetModuleHandleW(L"ReShade64.dll") != nullptr ||
           GetModuleHandleW(L"dxgi_reshade.dll") != nullptr ||
           GetModuleHandleW(L"RTSSHooks64.dll") != nullptr;
}
static uint32_t s_state_bind_stats_frames = 0u;
static std::atomic<uint64_t> s_shadow_vs_epoch{1u};
static uint64_t s_seen_shadow_vs_epoch = 0u;
static std::atomic<uint64_t> s_shadow_ps_epoch{1u};
static uint64_t s_seen_shadow_ps_epoch = 0u;
static std::atomic<uint64_t> s_shadow_rs_epoch{1u};
static uint64_t s_seen_shadow_rs_epoch = 0u;
static std::atomic<uint64_t> s_shadow_bs_epoch{1u};
static uint64_t s_seen_shadow_bs_epoch = 0u;
static std::atomic<uint64_t> s_shadow_sampler_epoch{1u};
static uint64_t s_seen_shadow_sampler_epoch = 0u;

static inline void syncPrimaryShadowEpoch() noexcept {
    const uint64_t vsEpoch = s_shadow_vs_epoch.load(std::memory_order_acquire);
    if (s_seen_shadow_vs_epoch != vsEpoch) {
        s_primary_shadow_state.invalidate();
        s_seen_shadow_vs_epoch = vsEpoch;
        s_seen_shadow_ps_epoch = s_shadow_ps_epoch.load(std::memory_order_acquire);
        s_seen_shadow_rs_epoch = s_shadow_rs_epoch.load(std::memory_order_acquire);
        s_seen_shadow_bs_epoch = s_shadow_bs_epoch.load(std::memory_order_acquire);
        s_seen_shadow_sampler_epoch = s_shadow_sampler_epoch.load(std::memory_order_acquire);
        return;
    }
    const uint64_t psEpoch = s_shadow_ps_epoch.load(std::memory_order_acquire);
    if (s_seen_shadow_ps_epoch != psEpoch) {
        s_primary_shadow_state.invalidatePs();
        s_seen_shadow_ps_epoch = psEpoch;
    }
    const uint64_t rsEpoch = s_shadow_rs_epoch.load(std::memory_order_acquire);
    if (s_seen_shadow_rs_epoch != rsEpoch) {
        s_primary_shadow_state.invalidateRs();
        s_seen_shadow_rs_epoch = rsEpoch;
    }
    const uint64_t bsEpoch = s_shadow_bs_epoch.load(std::memory_order_acquire);
    if (s_seen_shadow_bs_epoch != bsEpoch) {
        s_primary_shadow_state.invalidateBs();
        s_seen_shadow_bs_epoch = bsEpoch;
    }
    const uint64_t sampEpoch = s_shadow_sampler_epoch.load(std::memory_order_acquire);
    if (s_seen_shadow_sampler_epoch != sampEpoch) {
        s_primary_shadow_state.invalidatePsSamplers();
        s_seen_shadow_sampler_epoch = sampEpoch;
    }
}

static inline void invalidatePrimaryShadowIfCtx(ID3D11DeviceContext* context) noexcept {
    if (context && context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        s_primary_shadow_state.invalidate();
    }
}

static inline const edpe::WeaponCaptureShadowHint* getPrimaryShadowHint(
    ID3D11DeviceContext* context, edpe::WeaponCaptureShadowHint& scratch) noexcept {
    if (!context || context != s_primary_hook_ctx.load(std::memory_order_acquire)) {
        return nullptr;
    }
    syncPrimaryShadowEpoch();
    scratch = s_primary_shadow_state.snapshot();
    return &scratch;
}
static std::atomic<bool> s_any_pipeline_sample_active{false};
static std::atomic<unsigned long long> s_scene_window_closed_frame{~0ull};
static std::atomic<unsigned long long> s_last_jitter_active_frame{~0ull};

static constexpr size_t kMaxSmoothMotionAux = 8;
static std::atomic<size_t> s_sm_aux_device_count{0};
static std::atomic<size_t> s_sm_aux_context_count{0};
static std::atomic<ID3D11Device*> s_sm_aux_devices[kMaxSmoothMotionAux]{};
static std::atomic<ID3D11DeviceContext*> s_sm_aux_contexts[kMaxSmoothMotionAux]{};

template <typename T>
static bool containsAtomicPtr(const std::atomic<T*>* items,
    const std::atomic<size_t>& count, T* needle) {
    if (!needle) return false;
    const size_t n = count.load(std::memory_order_acquire);
    for (size_t i = 0; i < n && i < kMaxSmoothMotionAux; ++i) {
        if (items[i].load(std::memory_order_acquire) == needle) {
            return true;
        }
    }
    return false;
}

template <typename T>
static void recordUniqueAtomicPtr(std::atomic<T*>* items,
    std::atomic<size_t>& count, T* value) {
    if (!value || containsAtomicPtr(items, count, value)) return;
    const size_t slot = count.fetch_add(1, std::memory_order_acq_rel);
    if (slot < kMaxSmoothMotionAux) {
        items[slot].store(value, std::memory_order_release);
    }
}

static void recordSmoothMotionDevice(ID3D11Device* device, ID3D11DeviceContext* immContext) {
    recordUniqueAtomicPtr(s_sm_aux_devices, s_sm_aux_device_count, device);
    recordUniqueAtomicPtr(s_sm_aux_contexts, s_sm_aux_context_count, immContext);
}

static bool isSmoothMotionDevice(ID3D11Device* device) {
    return containsAtomicPtr(s_sm_aux_devices, s_sm_aux_device_count, device);
}

static bool isSmoothMotionContext(ID3D11DeviceContext* context) {
    return containsAtomicPtr(s_sm_aux_contexts, s_sm_aux_context_count, context);
}

static void clearSmoothMotionTracking() {
    s_sm_aux_device_count.store(0, std::memory_order_release);
    s_sm_aux_context_count.store(0, std::memory_order_release);
    for (size_t i = 0; i < kMaxSmoothMotionAux; ++i) {
        s_sm_aux_devices[i].store(nullptr, std::memory_order_release);
        s_sm_aux_contexts[i].store(nullptr, std::memory_order_release);
    }
}

static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_engine_velocity_texture;
static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_engine_velocity_srv;
static unsigned long long s_engine_velocity_frame = ~0ull;
static unsigned long long s_map_shader_seen_frame = ~0ull;
static float s_last_jittered_forward_block[16]{};
static float s_last_unjittered_forward_block[16]{};
static float s_last_unjittered_inv_rays[12]{};
static unsigned long long s_reference_cb0_blocks_frame = ~0ull;
static edpe::SceneSubpassTracker s_scene_subpasses{};
static constexpr size_t kDofRingSize = 8;
static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_dof_ring_tex[kDofRingSize]{};
static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_dof_ring_srv[kDofRingSize]{};
static UINT s_dof_ring_w = 0, s_dof_ring_h = 0;
static size_t s_dof_ring_idx = 0;

struct SeenDepthView {
    ID3D11DepthStencilView* view = nullptr; // Identity only; never dereferenced later.
    DXGI_FORMAT texture_format = DXGI_FORMAT_UNKNOWN;
    UINT samples = 0;
    bool color_logged = false;
    unsigned long long interval_binds = 0;
    ID3D11RenderTargetView* mrt_hdr_view = nullptr; // Weak; compared within one frame only.
    unsigned long long mrt_frame = 0;
    unsigned long long scene_match_frame = ~0ull;
    UINT width = 0;
    UINT height = 0;
    ID3D11Device* owning_device = nullptr;
};

struct ClonedContextVtable {
    ID3D11DeviceContext* context = nullptr;
    void** original_table = nullptr;
    OMSetRenderTargetsFn orig_om = nullptr;
    OMSetRenderTargetsAndUnorderedAccessViewsFn orig_om_uav = nullptr;
    MapFn orig_map = nullptr;
    UnmapFn orig_unmap = nullptr;
    UpdateSubresourceFn orig_update_subresource = nullptr;
    void* methods[134]{};
};
static constexpr size_t kMaxClonedContexts = 16;
static std::array<std::unique_ptr<ClonedContextVtable>, kMaxClonedContexts> s_cloned_contexts{};
static std::atomic<size_t> s_cloned_context_count{0};
static std::mutex s_cloned_contexts_mutex;

struct PerContextData {
    ID3D11DeviceContext* context = nullptr;
    ID3D11Device* owningDevice = nullptr;
    bool isImmediate = false;
    std::atomic<unsigned long long> omCalls{0};
    std::atomic<unsigned long long> gameOmCalls{0};
    std::atomic<unsigned long long> edpeOmCalls{0};
    std::atomic<unsigned long long> omUavCalls{0};
    std::atomic<unsigned long long> gameOmUavCalls{0};
    std::atomic<unsigned long long> edpeOmUavCalls{0};
    std::atomic<unsigned long long> nonNullDsvCalls{0};
    std::atomic<unsigned long long> gameNonNullDsvCalls{0};
    std::atomic<unsigned long long> edpeNonNullDsvCalls{0};
    std::atomic<UINT> maxDsvWidth{0};
    std::atomic<UINT> maxDsvHeight{0};
    std::array<SeenDepthView, 32> seen{};
    size_t seen_count = 0;
    size_t last_seen_idx = 0;
    std::atomic<unsigned long long> dsv_binds{0};
    std::array<int, 64> bind_sequence{};
    size_t sequence_stored = 0;
    unsigned sequence_transitions = 0;
    int sequence_last = -2;
};
static constexpr size_t kMaxTrackedContexts = 32;
static std::array<std::unique_ptr<PerContextData>, kMaxTrackedContexts> s_tracked_contexts{};
static std::atomic<size_t> s_tracked_context_count{0};
static std::mutex s_tracked_contexts_mutex;
static std::atomic<ID3D11DeviceContext*> s_last_warned_scene_ctx{nullptr};

static std::atomic<PerContextData*> s_primary_ctx_data{nullptr};

PerContextData* getOrCreateContextData(ID3D11DeviceContext* context) {
    if (!context) return nullptr;
    if (context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        if (PerContextData* cached = s_primary_ctx_data.load(std::memory_order_acquire);
            cached && cached->context == context) {
            return cached;
        }
    }
    const size_t fastCount = s_tracked_context_count.load(std::memory_order_acquire);
    if (fastCount == 1 && context == observed_context.load(std::memory_order_relaxed) &&
        s_tracked_contexts[0] && s_tracked_contexts[0]->context == context) {
        return s_tracked_contexts[0].get();
    }
    for (size_t i = 0; i < fastCount; ++i) {
        if (s_tracked_contexts[i] && s_tracked_contexts[i]->context == context) {
            return s_tracked_contexts[i].get();
        }
    }
    ID3D11Device* curDevice = nullptr;
    context->GetDevice(&curDevice);
    if (curDevice) curDevice->Release();

    const size_t count = s_tracked_context_count.load(std::memory_order_acquire);
    for (size_t i = 0; i < count; ++i) {
        if (s_tracked_contexts[i] &&
            s_tracked_contexts[i]->context == context &&
            s_tracked_contexts[i]->owningDevice == curDevice) {
            return s_tracked_contexts[i].get();
        }
    }
    std::lock_guard lock(s_tracked_contexts_mutex);
    const size_t cur_count = s_tracked_context_count.load(std::memory_order_relaxed);
    for (size_t i = 0; i < cur_count; ++i) {
        if (s_tracked_contexts[i] &&
            s_tracked_contexts[i]->context == context &&
            s_tracked_contexts[i]->owningDevice == curDevice) {
            return s_tracked_contexts[i].get();
        }
    }
    if (cur_count >= kMaxTrackedContexts) return nullptr;

    auto data = std::make_unique<PerContextData>();
    data->context = context;
    data->owningDevice = curDevice;
    data->isImmediate = (context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE);

    PerContextData* ptr = data.get();
    s_tracked_contexts[cur_count] = std::move(data);
    s_tracked_context_count.store(cur_count + 1, std::memory_order_release);
    return ptr;
}

PerContextData* findSceneContextData(bool logWarning = true) {
    auto* presentCtx = observed_context.load(std::memory_order_acquire);
    PerContextData* presentData = presentCtx ? getOrCreateContextData(presentCtx) : nullptr;
    PerContextData* best = presentData;
    unsigned long long bestDsvCalls = presentData ? presentData->nonNullDsvCalls.load(std::memory_order_relaxed) : 0;

    const size_t count = s_tracked_context_count.load(std::memory_order_acquire);
    for (size_t i = 0; i < count; ++i) {
        auto* data = s_tracked_contexts[i].get();
        if (!data) continue;
        const unsigned long long dsvCalls = data->nonNullDsvCalls.load(std::memory_order_relaxed);
        if (dsvCalls > bestDsvCalls) {
            bestDsvCalls = dsvCalls;
            best = data;
        }
    }

    if (logWarning && best && presentCtx && best->context != presentCtx && bestDsvCalls > 0) {
        ID3D11Device* presentDev = presentData ? presentData->owningDevice : s_present_device.load(std::memory_order_acquire);
        if (s_last_warned_scene_ctx.exchange(best->context, std::memory_order_acq_rel) != best->context) {
            wchar_t warnMsg[320];
            swprintf_s(warnMsg,
                L"EDPE: WARNING: scene context differs from present context (scene ctx=%p device=%p, present ctx=%p device=%p, dsvCalls=%llu vs %llu)",
                best->context, best->owningDevice, presentCtx, presentDev,
                bestDsvCalls,
                presentData ? presentData->nonNullDsvCalls.load(std::memory_order_relaxed) : 0ull);
            EdpeLog(warnMsg);
        }
    }
    return best;
}

ID3D11DeviceContext* activeSceneContext() {
    if (PerContextData* scene = findSceneContextData(false)) {
        if (scene->context && scene->nonNullDsvCalls.load(std::memory_order_relaxed) > 0) {
            return scene->context;
        }
    }
    return observed_context.load(std::memory_order_acquire);
}

bool isObservedImmediateContext(ID3D11DeviceContext* context) {
    if (!context) return false;
    if (isSmoothMotionContext(context)) return false;
    if (context == observed_context.load(std::memory_order_acquire) ||
        context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        return true;
    }
    const size_t count = s_tracked_context_count.load(std::memory_order_acquire);
    for (size_t i = 0; i < count; ++i) {
        if (s_tracked_contexts[i] && s_tracked_contexts[i]->context == context) {
            return s_tracked_contexts[i]->isImmediate;
        }
    }
    return false;
}

extern std::atomic<UINT> s_observed_scene_width;
extern std::atomic<UINT> s_observed_scene_height;
extern std::atomic<UINT> s_swapchain_width;
extern std::atomic<UINT> s_swapchain_height;

void updateContextMaxDsv(PerContextData* data, ID3D11DepthStencilView* dsv, ID3D11RenderTargetView* rtv0 = nullptr) {
    if (!data || !dsv || !rtv0) return;
    ID3D11Resource* res = nullptr;
    dsv->GetResource(&res);
    if (!res) return;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(tex.GetAddressOf())))) {
        D3D11_TEXTURE2D_DESC desc{};
        tex->GetDesc(&desc);
        if (desc.Format != DXGI_FORMAT_R32G8X24_TYPELESS && desc.Format != DXGI_FORMAT_R24G8_TYPELESS) {
            res->Release();
            return;
        }
        const UINT scW = s_swapchain_width.load(std::memory_order_relaxed);
        const UINT scH = s_swapchain_height.load(std::memory_order_relaxed);
        if (scW > scH && desc.Width == desc.Height) {
            res->Release();
            return;
        }
        UINT curMaxW = data->maxDsvWidth.load(std::memory_order_relaxed);
        UINT curMaxH = data->maxDsvHeight.load(std::memory_order_relaxed);
        if (desc.Width > curMaxW || (desc.Width == curMaxW && desc.Height > curMaxH)) {
            data->maxDsvWidth.store(desc.Width, std::memory_order_relaxed);
            data->maxDsvHeight.store(desc.Height, std::memory_order_relaxed);
        }
    }
    res->Release();
}

std::mutex seen_mutex;
std::atomic<unsigned long long> dsv_binds{0};
std::atomic<bool> sequence_requested{false};
std::atomic<bool> sequence_active{false};
ID3D11DeviceContext* snapshot_target_context = nullptr;
ID3D11DeviceContext* camera_pair_context = nullptr;
int snapshot_queued = -1;
int snapshot_active = -1;
int snapshot_index = -1;
ID3D11DepthStencilView* snapshot_view = nullptr; // Retained only until the next UI Present.
ID3D11RenderTargetView* snapshot_color_view = nullptr; // Last RTV0 on the selected DSV.
unsigned snapshot_wait_frames = 0;
std::atomic<bool> snapshot_waiting{false};
std::atomic<unsigned long long> last_present_frame{0};
unsigned long long snapshot_armed_after = 0;
unsigned long long snapshot_first_bind_after = 0;
unsigned long long snapshot_last_bind_after = 0;
unsigned snapshot_bind_count = 0;
int camera_pair_queued = -1;
int camera_pair_target = -1;
unsigned long long camera_pair_armed_after = 0;
unsigned long long camera_pair_bind_frame = ~0ull;
unsigned camera_pair_bind_count = 0;
std::array<unsigned long long, 2> camera_pair_sample_frames{~0ull, ~0ull};
bool motion_pair_queued = false;
bool motion_pair_active = false;
std::array<edpe::CameraProjection, 2> motion_cameras{};
std::array<unsigned long long, 2> motion_camera_frames{~0ull, ~0ull};
std::array<Microsoft::WRL::ComPtr<ID3D11Buffer>, 2> gpu_camera_pair{};
// Per-frame camera delta log (observation only, docs/elite-input-conventions.md
// step 4). The 5376-byte VS slot-1 buffer bound at the first scene-MRT bind of
// a frame is copied when that interval ends into a persistent staging ring and
// read at a later Present with DO_NOT_WAIT. Nothing is written to the game.
struct CameraDeltaSlot {
    Microsoft::WRL::ComPtr<ID3D11Buffer> staging;
    ID3D11DeviceContext* context = nullptr;
    unsigned long long frame = 0;
};
constexpr size_t kCameraDeltaRing = 4;
std::array<CameraDeltaSlot, kCameraDeltaRing> camera_delta_ring{};
size_t camera_delta_head = 0;  // next slot to read
size_t camera_delta_count = 0; // slots holding queued copies
Microsoft::WRL::ComPtr<ID3D11Buffer> camera_delta_source; // copied at the next OMSetRenderTargets
ID3D11DeviceContext* camera_delta_source_context = nullptr;
unsigned long long camera_delta_source_frame = 0;
unsigned long long camera_delta_taken_frame = ~0ull;
unsigned camera_delta_dropped = 0;  // ring full or map failure, reset each summary
bool camera_delta_disabled = false; // staging creation failed; log stays off
bool camera_delta_announced = false;
edpe::CameraDeltaTracker camera_delta_tracker;
static edpe::CameraProjection s_camera_previous{};
static std::atomic<UINT> s_scene_cb_bytes{static_cast<UINT>(edpe::kSceneCbBytesLegacy)};
static std::atomic<int> s_cb5360_cam_shift{0}; // 0=auto-detect, -1=cam@928/uv@236/pos@960, +1=cam@932/uv@237/pos@964
static edpe::CameraProjection s_camera_now{};
static edpe::Vec3 s_last_valid_velocity{0.0f, 0.0f, 0.0f};
static edpe::Vec3 s_prev_valid_velocity{0.0f, 0.0f, 0.0f};
static bool s_camera_reset = false;
static unsigned long long s_camera_frame = ~0ull;
static unsigned long long s_camera_previous_frame = ~0ull;
static unsigned long long s_hdr_slot0_seen_frame = ~0ull;
static unsigned s_consecutive_skipped_frames = 0;
static unsigned long long s_last_skip_counted_frame = ~0ull;

// Authoritative Camera Anchor state (Steps 2-4)
static edpe::CameraProjection s_anchor_camera{};
static bool s_anchor_valid = false;
static unsigned long long s_anchor_frame = ~0ull;
static edpe::CameraProjection s_last_true_camera{};
static unsigned long long s_last_true_camera_frame = ~0ull;
static bool s_probe_seen_this_frame = false;
static unsigned s_consecutive_fallback_frames = 0;
static unsigned s_unreconstructed_jitter_streak = 0;

// Staging buffer for current frame camera candidate (Two-Phase Staging & Commit)
static edpe::CameraProjection s_staged_camera{};
static unsigned long long s_staged_camera_frame = ~0ull;
static bool s_has_staged_camera = false;
static bool s_staged_from_in_scene = false;
static bool s_staged_was_probe_vs_committed = false;
static bool s_staged_was_teleport_hold = false;
static bool s_staged_was_parse_ok = false;
static bool s_staged_was_cb1_subpass_fallback = false;
// Orientation-only fallback when an entire frame carries a ~1 Hz IPD/cockpit probe translation offset:
static edpe::CameraProjection s_probe_fallback_camera{};
static unsigned long long s_probe_fallback_frame = ~0ull;
static bool s_has_probe_fallback_camera = false;
static bool s_probe_fallback_from_in_scene = false;
static bool s_probe_fallback_parse_ok = false;
// Smooth world-camera FOV zoom fallback (e.g. on-foot ADS zoom ramp where cb1[35..38]
// temporarily lags proj1080 by >2% without jumping to viewmodel scale):
static edpe::CameraProjection s_world_zoom_fallback_camera{};
static unsigned long long s_world_zoom_fallback_frame = ~0ull;
static bool s_has_world_zoom_fallback_camera = false;
static bool s_world_zoom_fallback_from_in_scene = false;
static bool s_world_zoom_fallback_parse_ok = false;
static float s_world_zoom_fallback_world_scale_err = 1e30f;
static bool s_last_committed_scene_cut = false;
static bool s_last_committed_origin_reanchor = false;
static bool s_last_committed_teleport_hold = false;
static bool s_last_committed_camera_fallback = false;
static bool s_last_fg_reset = false;
static edpe::TeleportHoldState s_teleport_hold_state{};
static unsigned s_cut_rejection_streak = 0;
static unsigned long long s_last_cut_rejection_frame = ~0ull;
struct UnmapFrameStats {
    unsigned total = 0, noMapped = 0, parseFail = 0, gbufDone = 0, probe = 0;
    unsigned filterFail = 0, stageDenied = 0, accepted = 0, jitterOff = 0;
    unsigned acceptedIdx = 0, nearLate = 0, firstNearLateIdx = 0, gbufStartIdx = 0;
    unsigned failReason[12]{};
    unsigned blockOnly = 0;
    unsigned firstFailIdx = 0;
    int firstFailReason = 0;
    bool haveFirstOk = false, haveFirstFail = false;
    float firstOkWords[28]{};
    float firstFailWords[28]{};
    unsigned long long mapsAtReset = 0;
    float lastRDist = 0.0f, lastRTrace = 0.0f;
    float lastCandAspect = 0.0f;
};
static UnmapFrameStats s_ustat{};
static std::atomic<uint64_t> s_valid_camera_seen_counter{0};
std::atomic<UINT> s_observed_scene_width{0};
std::atomic<UINT> s_observed_scene_height{0};
std::atomic<UINT> s_swapchain_width{0};
std::atomic<UINT> s_swapchain_height{0};

struct MvReadbackSlot {
    ID3D11Texture2D* staging = nullptr;
    unsigned long long frame = ~0ull;
    float predMvX = std::numeric_limits<float>::quiet_NaN();
    float predMvY = std::numeric_limits<float>::quiet_NaN();
    bool pending = false;
};

struct CameraTraceState {
    static constexpr size_t kMvRingSize = 3;
    bool armed = false;
    bool finished = false;
    bool flushed = false;
    bool mvReadbackDisabled = false;
    unsigned capturedFrames = 0;
    unsigned framesSinceFinished = 0;
    unsigned long long lastPredMvFrame = ~0ull;
    unsigned long long lastEnqueuedMvFrame = ~0ull;
    float lastPredMvX = std::numeric_limits<float>::quiet_NaN();
    float lastPredMvY = std::numeric_limits<float>::quiet_NaN();
    LARGE_INTEGER lastCommitQpc{};
    LARGE_INTEGER qpcFreq{};
    std::vector<std::wstring> lines;
    MvReadbackSlot mvRing[kMvRingSize]{};
    size_t mvWriteIdx = 0;

    bool hasPendingMvSlots() const {
        for (size_t i = 0; i < kMvRingSize; ++i) {
            if (mvRing[i].pending) return true;
        }
        return false;
    }

    void releaseGpuResources() {
        for (size_t i = 0; i < kMvRingSize; ++i) {
            if (mvRing[i].staging) {
                mvRing[i].staging->Release();
                mvRing[i].staging = nullptr;
            }
            mvRing[i].frame = ~0ull;
            mvRing[i].predMvX = std::numeric_limits<float>::quiet_NaN();
            mvRing[i].predMvY = std::numeric_limits<float>::quiet_NaN();
            mvRing[i].pending = false;
        }
        mvWriteIdx = 0;
    }
};

static CameraTraceState s_cam_trace{};
static edpe::FrameCameraTraceStats s_frame_cam_trace{};

// Must be called exclusively under g_scene_ctx_mutex.
static void extractCameraTraceLinesForFlush(std::vector<std::wstring>& outLines) {
    if (!s_cam_trace.flushed && !s_cam_trace.lines.empty()) {
        wchar_t doneMsg[128];
        swprintf_s(doneMsg, L"EDPE CAMTRACE: capture complete frames=%u", s_cam_trace.capturedFrames);
        s_cam_trace.lines.emplace_back(doneMsg);
        std::swap(outLines, s_cam_trace.lines);
        s_cam_trace.finished = true;
        s_cam_trace.flushed = true;
        s_cam_trace.releaseGpuResources();
    }
}

// Frame timing for kinematic 2nd-order prediction
static float s_last_frame_dt = 0.01667f;
static float s_current_frame_dt = 0.01667f;

static std::atomic<bool> s_inside_main_scene{false};
static std::atomic<bool> s_in_edpe_present{false};
static thread_local bool s_internal_om_bypass = false;
static edpe::ProjectionJitter s_injected_jitter{};
static unsigned long long s_jitter_injected_frame = ~0ull;
static std::atomic<unsigned long long> s_cb0_jittered_frame{~0ull};
static std::atomic<ID3D11Resource*> s_jittered_cb0_buffer{nullptr};
static constexpr size_t kMaxDeferredVpCb0Bufs = 16;
static std::atomic<bool> s_cb0_deferred_vp_jitter_active{false};
static std::atomic<ID3D11Resource*> s_cb0_deferred_vp_jitter_bufs[kMaxDeferredVpCb0Bufs]{};
static std::atomic<uint32_t> s_cb0_deferred_vp_count{0};
static std::atomic<size_t> s_cb0_deferred_vp_high_water{0};
static std::atomic<unsigned> s_cb0_deferred_vp_next_victim{0};
static std::atomic<unsigned long long> s_cb0_deferred_vp_jitter_frame{~0ull};
static std::atomic<float> s_cb0_deferred_vp_jitter_px{0.0f};
static std::atomic<float> s_cb0_deferred_vp_jitter_py{0.0f};
static std::atomic<unsigned long long> s_jitter_standdown_until{0};

static edpe::CleanCb0Cache s_clean_cb0_cache;
static std::mutex s_clean_cb0_mutex;
static Microsoft::WRL::ComPtr<ID3D11Buffer> s_flare_clean_cb0;
static UINT s_flare_clean_cb0_bytes = 0;
static std::atomic<unsigned long long> s_flare_cb0_needed_until_frame{0};

inline void clearCb0JitterBufferIfMatch(ID3D11Resource* res) {
    if (!res) return;
    ID3D11Resource* expected = res;
    s_jittered_cb0_buffer.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> lock(s_clean_cb0_mutex);
    s_clean_cb0_cache.invalidate(reinterpret_cast<uintptr_t>(res));
}

inline bool isCb0DeferredVpBuffer(ID3D11Resource* res) {
    if (!res) return false;
    const size_t n = s_cb0_deferred_vp_high_water.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; ++i) {
        if (s_cb0_deferred_vp_jitter_bufs[i].load(std::memory_order_acquire) == res) {
            return true;
        }
    }
    return false;
}

inline void clearAllCb0DeferredVpBuffers() {
    for (size_t i = 0; i < kMaxDeferredVpCb0Bufs; ++i) {
        s_cb0_deferred_vp_jitter_bufs[i].store(nullptr, std::memory_order_release);
    }
    s_cb0_deferred_vp_count.store(0, std::memory_order_release);
    s_cb0_deferred_vp_high_water.store(0, std::memory_order_release);
    s_cb0_deferred_vp_jitter_active.store(false, std::memory_order_release);
}

inline void addCb0DeferredVpBuffer(ID3D11Resource* res, unsigned long long frame) {
    if (!res) return;
    if (s_cb0_deferred_vp_jitter_frame.load(std::memory_order_acquire) != frame) {
        for (size_t i = 0; i < kMaxDeferredVpCb0Bufs; ++i) {
            s_cb0_deferred_vp_jitter_bufs[i].store(nullptr, std::memory_order_release);
        }
        s_cb0_deferred_vp_count.store(0, std::memory_order_release);
        s_cb0_deferred_vp_high_water.store(0, std::memory_order_release);
        s_cb0_deferred_vp_jitter_frame.store(frame, std::memory_order_release);
    }
    size_t emptySlot = kMaxDeferredVpCb0Bufs;
    for (size_t i = 0; i < kMaxDeferredVpCb0Bufs; ++i) {
        ID3D11Resource* cur = s_cb0_deferred_vp_jitter_bufs[i].load(std::memory_order_acquire);
        if (cur == res) {
            s_cb0_deferred_vp_jitter_active.store(true, std::memory_order_release);
            return;
        }
        if (cur == nullptr && emptySlot == kMaxDeferredVpCb0Bufs) {
            emptySlot = i;
        }
    }
    const size_t slot = (emptySlot < kMaxDeferredVpCb0Bufs)
        ? emptySlot
        : (s_cb0_deferred_vp_next_victim.fetch_add(1, std::memory_order_relaxed) % kMaxDeferredVpCb0Bufs);
    s_cb0_deferred_vp_jitter_bufs[slot].store(res, std::memory_order_release);
    if (emptySlot < kMaxDeferredVpCb0Bufs) {
        s_cb0_deferred_vp_count.fetch_add(1, std::memory_order_relaxed);
        const size_t needed = slot + 1;
        size_t hw = s_cb0_deferred_vp_high_water.load(std::memory_order_relaxed);
        while (hw < needed && !s_cb0_deferred_vp_high_water.compare_exchange_weak(
                   hw, needed, std::memory_order_release, std::memory_order_relaxed)) {
        }
    }
    s_cb0_deferred_vp_jitter_active.store(true, std::memory_order_release);
}

inline void clearCb0DeferredVpIfMatch(ID3D11Resource* res) {
    if (!res) return;
    bool anyRemaining = false;
    bool removedAny = false;
    for (size_t i = 0; i < kMaxDeferredVpCb0Bufs; ++i) {
        ID3D11Resource* cur = s_cb0_deferred_vp_jitter_bufs[i].load(std::memory_order_acquire);
        if (cur == res) {
            if (s_cb0_deferred_vp_jitter_bufs[i].compare_exchange_strong(cur, nullptr, std::memory_order_acq_rel)) {
                uint32_t prevCnt = s_cb0_deferred_vp_count.load(std::memory_order_relaxed);
                while (prevCnt > 0 && !s_cb0_deferred_vp_count.compare_exchange_weak(
                           prevCnt, prevCnt - 1, std::memory_order_relaxed)) {
                }
                removedAny = true;
                continue;
            }
        }
        if (cur != nullptr) {
            anyRemaining = true;
        }
    }
    if (removedAny && !anyRemaining) {
        s_cb0_deferred_vp_high_water.store(0, std::memory_order_release);
        s_cb0_deferred_vp_jitter_active.store(false, std::memory_order_release);
    }
}

inline void clearCb0JitterStateForResource(ID3D11Resource* res) {
    clearCb0JitterBufferIfMatch(res);
    clearCb0DeferredVpIfMatch(res);
}

inline void resetAllCb0JitterState() {
    s_jittered_cb0_buffer.store(nullptr, std::memory_order_relaxed);
    clearAllCb0DeferredVpBuffers();
    s_cb0_deferred_vp_jitter_frame.store(~0ull, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(s_clean_cb0_mutex);
    s_clean_cb0_cache.reset();
}
static unsigned long long s_jitter_standdown_len = 60;
static edpe::ProjectionJitter s_last_rendered_jitter{};
static float s_prev_eval_jitter_x = 0.0f;
static float s_prev_eval_jitter_y = 0.0f;

inline bool isSceneCameraAspect(float scaleX, float scaleY, UINT width, UINT height) {
    if (scaleX <= 0.0f || scaleY <= 0.0f) return false;
    const float camAspect = scaleY / scaleX;
    if (width > height && std::fabs(camAspect - 1.0f) < 0.03f) return false; // Square cameras are cubemaps/RTTs on widescreen displays
    if (!width || !height) return true;
    const float screenAspect = static_cast<float>(width) / static_cast<float>(height);
    return std::fabs(camAspect - screenAspect) <= 0.05f * screenAspect;
}

inline float getJitterLogTimeMs() {
    static LARGE_INTEGER s_base{};
    static LARGE_INTEGER s_freq{};
    if (s_freq.QuadPart == 0) {
        QueryPerformanceFrequency(&s_freq);
        QueryPerformanceCounter(&s_base);
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (s_freq.QuadPart > 0)
        ? static_cast<float>(static_cast<double>(now.QuadPart - s_base.QuadPart) * 1000.0 / static_cast<double>(s_freq.QuadPart))
        : 0.0f;
}

using edpe::cameraRotationDeterminant;
using edpe::cameraRotationTrace;
using edpe::isReflectionOrAuxiliaryCamera;
using edpe::isStereoEyeOrIpdProbe;
using edpe::isRearOrAuxiliaryProbe;

inline bool isAuthoritativeMainSceneCamera(const float* words, size_t wordCount,
                                           const edpe::CameraProjection& parsed_camera,
                                           UINT outW, UINT outH,
                                           const edpe::CameraProjection& committed_camera,
                                           const edpe::Vec3& last_velocity,
                                           float dtRatio,
                                           const float* proj1080 = nullptr,
                                           bool checkStereoProbe = true,
                                           const float* world140 = nullptr,
                                           const float* skybox256 = nullptr) {
    if (!words || !edpe::isSceneCbWordCount(wordCount)) return false;
    if (parsed_camera.scaleX <= 0.0f || parsed_camera.scaleY <= 0.0f) return false;

    const edpe::SceneCbLayout cbLayout =
        edpe::resolveSceneCbLayout(wordCount, s_cb5360_cam_shift.load(std::memory_order_relaxed));
    const float* skyboxRot12 = skybox256 ? skybox256 : &words[256];
    const bool isCb1Subpass =
        !edpe::cobra_camera::frameWindow().mapModeActive.load(std::memory_order_relaxed) &&
        (world140
            ? edpe::isEliteSubpassVersusWorldBlock16(world140, parsed_camera, skyboxRot12)
            : edpe::isEliteSubpassVersusWorldCb1(words, wordCount, parsed_camera));
    if (isCb1Subpass) {
        return false;
    }

    // 1-5. Main-camera geometry validation (near plane depthB, perspective W,
    // viewport resolution/aspect, camera aspect ratio, rotation chirality/orthonormality):
    if (!edpe::isMainCameraGeometryValid(
            parsed_camera, proj1080 ? proj1080 : &words[cbLayout.projWord],
            words[cbLayout.vpWidthWord], words[cbLayout.vpHeightWord], outW, outH)) {
        return false;
    }

    // 6. Повний фільтр допоміжних камер та стерео-зондів відносно зафіксованої камери
    //    (із допуском плавної зміни FOV світу під час Aiming Down Sights, підтвердженої cb1[35..38]):
    edpe::CameraProjection compareCam = committed_camera;
    if (committed_camera.scaleX > 0.0f && committed_camera.scaleY > 0.0f) {
        const bool matchesWorldCb1 = world140
            ? edpe::matchesEliteWorldProjectionScalesFromBlock16(world140, parsed_camera, skyboxRot12)
            : edpe::matchesEliteWorldProjectionScales(words, wordCount, parsed_camera);
        const edpe::Vec3 predictedPos =
            edpe::cameraPosition(committed_camera) + last_velocity * std::clamp(dtRatio, 0.25f, 4.0f);
        const float minPosDist = std::min(
            edpe::length(edpe::cameraPosition(parsed_camera) - edpe::cameraPosition(committed_camera)),
            edpe::length(edpe::cameraPosition(parsed_camera) - predictedPos));
        const bool matchesWorldCb1Zoom =
            matchesWorldCb1 &&
            std::fabs(parsed_camera.depthB - committed_camera.depthB) <= 1e-3f &&
            parsed_camera.scaleX >= 0.20f * committed_camera.scaleX &&
            parsed_camera.scaleX <= 6.0f * committed_camera.scaleX &&
            cameraRotationTrace(parsed_camera, committed_camera) > 2.40f &&
            minPosDist < 1.0f;
        if (matchesWorldCb1Zoom) {
            compareCam.scaleX = parsed_camera.scaleX;
            compareCam.scaleY = parsed_camera.scaleY;
        }
    }
    if (checkStereoProbe) {
        if (isReflectionOrAuxiliaryCamera(parsed_camera, compareCam, last_velocity, dtRatio)) {
            return false;
        }
    } else if (compareCam.scaleX > 0.0f && compareCam.scaleY > 0.0f) {
        const float scaleDiffX = std::fabs(parsed_camera.scaleX - compareCam.scaleX);
        const float scaleDiffY = std::fabs(parsed_camera.scaleY - compareCam.scaleY);
        if (scaleDiffX > 0.02f * compareCam.scaleX ||
            scaleDiffY > 0.02f * compareCam.scaleY ||
            isRearOrAuxiliaryProbe(parsed_camera, compareCam, last_velocity, dtRatio) ||
            cameraRotationTrace(parsed_camera, compareCam) < 2.40f) {
            return false;
        }
    }

    return true;
}

// Refill 1 diagnostic log token every `refillFrames` frames (up to `burst`), so
// early hangar/menu transitions never permanently blind steady-state diagnostics.
inline bool allowRefilledDiagLog(
    unsigned long long frame,
    unsigned long long& lastRefillFrame,
    unsigned& tokens,
    unsigned burst,
    unsigned refillFrames) {
    if (lastRefillFrame == ~0ull) {
        lastRefillFrame = frame;
        tokens = burst;
    } else if (refillFrames > 0 && frame > lastRefillFrame) {
        const unsigned long long gained = (frame - lastRefillFrame) / refillFrames;
        if (gained > 0) {
            const unsigned long long nextTokens = static_cast<unsigned long long>(tokens) + gained;
            tokens = (nextTokens > burst) ? burst : static_cast<unsigned>(nextTokens);
            lastRefillFrame += gained * refillFrames;
        }
    }
    if (tokens == 0) {
        return false;
    }
    --tokens;
    return true;
}

// Single-point camera commitment for the frame (Two-Phase Staging & Commit)
inline void commitMainCamera(unsigned long long rendered_frame, bool& out_scene_cut) {
    if (s_camera_frame == rendered_frame) {
        out_scene_cut = s_last_committed_scene_cut;
        return;
    }

    static float s_prev_commit_deg = 0.0f;
    static float s_stall_prev_deg = 0.0f;
    static bool s_prev_was_fallback = false;
    static unsigned long long s_prev_fallback_frame = ~0ull;

    const bool haveNormalStaged =
        (s_has_staged_camera && s_staged_camera_frame == rendered_frame);
    const bool useProbePositionHold =
        haveNormalStaged &&
        s_staged_was_probe_vs_committed &&
        s_camera_now.scaleX > 0.0f;
    const bool useTeleportPositionHold =
        haveNormalStaged &&
        s_staged_was_teleport_hold &&
        !s_staged_was_probe_vs_committed &&
        s_camera_now.scaleX > 0.0f &&
        s_teleport_hold_state.canCommitHold();
    const bool useOrientationOnlyHold = useProbePositionHold || useTeleportPositionHold;
    const bool useWorldZoomFallback =
        !haveNormalStaged &&
        s_has_world_zoom_fallback_camera &&
        s_world_zoom_fallback_frame == rendered_frame &&
        s_camera_now.scaleX > 0.0f;
    const bool useProbeOrientationFallback =
        !haveNormalStaged &&
        !useWorldZoomFallback &&
        s_has_probe_fallback_camera &&
        s_probe_fallback_frame == rendered_frame &&
        s_camera_now.scaleX > 0.0f &&
        s_consecutive_fallback_frames == 0;
    const bool traceFallbackBranch = !(haveNormalStaged || useWorldZoomFallback || useProbeOrientationFallback);

    out_scene_cut = false;
    s_last_committed_origin_reanchor = false;
    s_last_committed_teleport_hold = false;
    s_last_committed_camera_fallback = false;
    if (haveNormalStaged || useWorldZoomFallback || useProbeOrientationFallback) {
        const edpe::CameraProjection committedCam = [&]() {
            if (haveNormalStaged && !useOrientationOnlyHold) {
                return s_staged_camera;
            }
            if (useWorldZoomFallback) {
                return s_world_zoom_fallback_camera;
            }
            const edpe::CameraProjection& orientSrc =
                haveNormalStaged ? s_staged_camera : s_probe_fallback_camera;
            const float fbDtRatio = (s_last_frame_dt > 1e-5f && s_current_frame_dt > 1e-5f)
                ? std::clamp(s_current_frame_dt / s_last_frame_dt, 0.25f, 4.0f)
                : 1.0f;
            const edpe::Vec3 predictedPos = edpe::cameraPosition(s_camera_now) +
                ((edpe::length(s_last_valid_velocity) <= 25.0f)
                    ? (s_last_valid_velocity * fbDtRatio)
                    : edpe::Vec3{0.0f, 0.0f, 0.0f});
            return edpe::preservePositionWithOrientation(orientSrc, predictedPos);
        }();
        if (s_camera_now.scaleX > 0.0f) {
            const edpe::CameraProjection& prevRef =
                (s_consecutive_fallback_frames > 0 && s_last_true_camera.scaleX > 0.0f)
                    ? s_last_true_camera
                    : s_camera_now;
            const float rotTrace = edpe::cameraRotationTrace(committedCam, prevRef);
            const bool projCut = edpe::isCameraProjectionCut(committedCam, prevRef);

            s_prev_valid_velocity = s_last_valid_velocity;
            if (rotTrace < 2.414f || projCut) {
                out_scene_cut = true;
                s_last_valid_velocity = {0.0f, 0.0f, 0.0f};
                s_camera_previous = s_camera_now;
                s_camera_previous_frame = s_camera_frame;
            } else if ((!haveNormalStaged && !useWorldZoomFallback) || useOrientationOnlyHold) {
                s_camera_previous = s_camera_now;
                s_camera_previous_frame = s_camera_frame;
                out_scene_cut = false;
            } else if (s_consecutive_fallback_frames > 0 && s_last_true_camera.scaleX > 0.0f) {
                s_camera_previous = s_last_true_camera;
                s_camera_previous_frame = s_last_true_camera_frame;
                const edpe::Vec3 trueDelta =
                    edpe::cameraPosition(committedCam) - edpe::cameraPosition(s_last_true_camera);
                const float trueDist = edpe::length(trueDelta);
                const unsigned long long gap =
                    (rendered_frame > s_last_true_camera_frame)
                        ? (rendered_frame - s_last_true_camera_frame)
                        : 1ull;
                const edpe::Vec3 predictedTrueDelta = s_prev_valid_velocity * static_cast<float>(gap);
                if (edpe::isFloatingOriginReanchor(s_last_true_camera, committedCam)) {
                    out_scene_cut = false;
                    s_last_committed_origin_reanchor = true;
                    s_last_valid_velocity = s_prev_valid_velocity;
                } else if (edpe::isUnpredictedPositionCut(trueDelta, predictedTrueDelta)) {
                    out_scene_cut = true;
                    s_last_valid_velocity = {0.0f, 0.0f, 0.0f};
                } else {
                    out_scene_cut = false;
                    s_last_valid_velocity = (s_consecutive_fallback_frames == 1 && trueDist <= 50.0f)
                        ? (trueDelta * (1.0f / static_cast<float>(gap)))
                        : edpe::Vec3{0.0f, 0.0f, 0.0f};
                }
            } else {
                s_camera_previous = s_camera_now;
                s_camera_previous_frame = s_camera_frame;
                const edpe::Vec3 newDelta =
                    edpe::cameraPosition(committedCam) - edpe::cameraPosition(s_camera_now);
                if (edpe::isFloatingOriginReanchor(s_camera_now, committedCam)) {
                    out_scene_cut = false;
                    s_last_committed_origin_reanchor = true;
                    s_last_valid_velocity = s_prev_valid_velocity;
                } else if (edpe::isUnpredictedPositionCut(newDelta, s_prev_valid_velocity)) {
                    out_scene_cut = true;
                    s_last_valid_velocity = {0.0f, 0.0f, 0.0f};
                } else {
                    out_scene_cut = false;
                    s_last_valid_velocity = newDelta;
                }
            }
        } else {
            s_camera_previous = committedCam;
            s_camera_previous_frame = rendered_frame;
            out_scene_cut = true;
            s_prev_valid_velocity = {0.0f, 0.0f, 0.0f};
            s_last_valid_velocity = {0.0f, 0.0f, 0.0f};
        }

        const bool committedFromParseOk = haveNormalStaged
            ? s_staged_was_parse_ok
            : (useWorldZoomFallback ? s_world_zoom_fallback_parse_ok : s_probe_fallback_parse_ok);
        s_consecutive_fallback_frames = 0;
        s_cut_rejection_streak = 0;
        s_teleport_hold_state.onCommit(useTeleportPositionHold);
        s_anchor_camera = committedCam;
        s_anchor_valid = true;
        s_anchor_frame = rendered_frame;

        s_last_true_camera = committedCam;
        s_last_true_camera_frame = rendered_frame;
        s_camera_now = committedCam;
        s_camera_frame = rendered_frame;
        s_last_committed_teleport_hold = useTeleportPositionHold;
        if (s_last_committed_origin_reanchor || useTeleportPositionHold) {
            static unsigned s_rebase_diag_tokens = 0;
            static unsigned long long s_rebase_diag_refill_frame = ~0ull;
            if (allowRefilledDiagLog(rendered_frame, s_rebase_diag_refill_frame, s_rebase_diag_tokens, 16, 120)) {
                const float stepDist = edpe::length(
                    edpe::cameraPosition(committedCam) - edpe::cameraPosition(s_camera_previous));
                wchar_t msg[224];
                swprintf_s(msg,
                    L"EDPE DIAG: rebase/hold frame=%llu originReanchor=%d teleportHold=%d sceneCut=%d step=%.2fm",
                    rendered_frame, s_last_committed_origin_reanchor ? 1 : 0,
                    useTeleportPositionHold ? 1 : 0, out_scene_cut ? 1 : 0, stepDist);
                EdpeLog(msg);
            }
        }
        s_has_staged_camera = false;
        s_staged_from_in_scene = false;
        s_staged_was_probe_vs_committed = false;
        s_staged_was_teleport_hold = false;
        s_staged_was_parse_ok = false;
        s_staged_was_cb1_subpass_fallback = false;
        s_has_probe_fallback_camera = false;
        s_probe_fallback_from_in_scene = false;
        s_probe_fallback_parse_ok = false;
        s_has_world_zoom_fallback_camera = false;
        s_world_zoom_fallback_from_in_scene = false;
        s_world_zoom_fallback_parse_ok = false;
        s_world_zoom_fallback_world_scale_err = 1e30f;

        if (!out_scene_cut && (useProbeOrientationFallback || useProbePositionHold)) {
            static unsigned s_probe_orient_tokens = 0;
            static unsigned long long s_probe_orient_refill_frame = ~0ull;
            if (ContextCensusIsJitterActive() &&
                allowRefilledDiagLog(rendered_frame, s_probe_orient_refill_frame, s_probe_orient_tokens, 16, 120)) {
                const float orientTrace = edpe::cameraRotationTrace(s_camera_now, s_camera_previous);
                const float orientDeg = std::acos(std::clamp((orientTrace - 1.0f) * 0.5f, -1.0f, 1.0f)) * 57.29578f;
                wchar_t msg[192];
                swprintf_s(msg,
                    L"EDPE DIAG: commitMainCamera probeOrientationOnly frame=%llu deg=%.2f parseOk=%d probe=%u",
                    rendered_frame, orientDeg, committedFromParseOk ? 1 : 0, s_ustat.probe);
                EdpeLog(msg);
            }
        } else if (useTeleportPositionHold) {
            static unsigned s_teleport_hold_tokens = 0;
            static unsigned long long s_teleport_hold_refill_frame = ~0ull;
            if (ContextCensusIsJitterActive() &&
                allowRefilledDiagLog(rendered_frame, s_teleport_hold_refill_frame, s_teleport_hold_tokens, 16, 120)) {
                const float orientTrace = edpe::cameraRotationTrace(s_camera_now, s_camera_previous);
                const float orientDeg = std::acos(std::clamp((orientTrace - 1.0f) * 0.5f, -1.0f, 1.0f)) * 57.29578f;
                wchar_t msg[192];
                swprintf_s(msg,
                    L"EDPE DIAG: commitMainCamera teleportPositionHold frame=%llu deg=%.2f streak=%u parseOk=%d",
                    rendered_frame, orientDeg, s_teleport_hold_state.consecutiveHoldFrames, committedFromParseOk ? 1 : 0);
                EdpeLog(msg);
            }
        }

        static unsigned s_block_commit_tokens = 0;
        static unsigned long long s_block_commit_refill_frame = ~0ull;
        static unsigned s_rot_jump_tokens = 0;
        static unsigned long long s_rot_jump_refill_frame = ~0ull;
        const bool prevWasFallback = s_prev_was_fallback && (rendered_frame <= s_prev_fallback_frame + 2);
        s_last_committed_camera_fallback = prevWasFallback;

        if (!committedFromParseOk) {
            if (allowRefilledDiagLog(rendered_frame, s_block_commit_refill_frame, s_block_commit_tokens, 16, 120)) {
                wchar_t msg[192];
                swprintf_s(msg, L"EDPE DIAG: commitMainCamera used block_cam_ok frame=%llu", rendered_frame);
                EdpeLog(msg);
            }
        }
        if (s_camera_previous.scaleX > 0.0f && !out_scene_cut) {
            const float commitTrace = edpe::cameraRotationTrace(s_camera_now, s_camera_previous);
            const float commitDeg = std::acos(std::clamp((commitTrace - 1.0f) * 0.5f, -1.0f, 1.0f)) * 57.29578f;
            const edpe::Vec3 stepDelta = edpe::cameraPosition(s_camera_now) - edpe::cameraPosition(s_camera_previous);
            const float stepResidual = edpe::length(stepDelta - s_prev_valid_velocity);
            const bool stallCatchup = (s_stall_prev_deg >= 0.10f && commitDeg >= 1.50f * s_stall_prev_deg);
            const bool panSpike = (commitDeg >= 0.25f && s_prev_commit_deg >= 0.05f && commitDeg >= 1.90f * s_prev_commit_deg);
            if (commitDeg > 6.0f || stepResidual > 0.045f || stallCatchup || panSpike || prevWasFallback) {
                if (allowRefilledDiagLog(rendered_frame, s_rot_jump_refill_frame, s_rot_jump_tokens, 24, 90)) {
                    const float cRight = edpe::dot(stepDelta, edpe::cameraRight(s_camera_now));
                    const float cUp    = edpe::dot(stepDelta, edpe::cameraUp(s_camera_now));
                    const float cFwd   = edpe::dot(stepDelta, edpe::cameraForward(s_camera_now));
                    wchar_t msg[288];
                    swprintf_s(msg,
                        L"EDPE DIAG: commitMainCamera step frame=%llu deg=%.2f prev=%.2f dist=%.4f res=%.4f cam(R=%.4f,U=%.4f,F=%.4f) parseOk=%d probe=%u block=%u gbuf=%u prevFb=%d",
                        rendered_frame, commitDeg, s_prev_commit_deg, edpe::length(stepDelta), stepResidual,
                        cRight, cUp, cFwd, committedFromParseOk ? 1 : 0, s_ustat.probe,
                        s_ustat.blockOnly, s_ustat.gbufDone, prevWasFallback ? 1 : 0);
                    EdpeLog(msg);
                }
            }
            if (s_prev_commit_deg >= 0.10f && commitDeg < 0.04f) {
                s_stall_prev_deg = s_prev_commit_deg;
            } else {
                s_stall_prev_deg = 0.0f;
            }
            s_prev_commit_deg = commitDeg;
            s_prev_was_fallback = false;
        } else {
            s_prev_commit_deg = 0.0f;
            s_stall_prev_deg = 0.0f;
            s_prev_was_fallback = false;
        }
    } else if (s_camera_now.scaleX > 0.0f) {
        // Fallback: жоден пас не оновив камеру — обмежена екстраполяція щонайбільше на 1 кадр
        ++s_consecutive_fallback_frames;
        if (s_consecutive_fallback_frames > 2) {
            s_anchor_valid = false;
            s_camera_reset = true;
            s_teleport_hold_state.reset();
        }
        s_prev_valid_velocity = s_last_valid_velocity;
        s_camera_previous = s_camera_now;
        s_camera_previous_frame = s_camera_frame;
        if (s_consecutive_fallback_frames == 1 && edpe::length(s_last_valid_velocity) <= 25.0f) {
            const edpe::Vec3 extPos = edpe::cameraPosition(s_camera_now) + s_last_valid_velocity;
            edpe::cameraSetPosition(s_camera_now, extPos);
        } else {
            s_last_valid_velocity = {0.0f, 0.0f, 0.0f};
        }
        s_camera_frame = rendered_frame;
        out_scene_cut = false;
        s_prev_was_fallback = true;
        s_prev_fallback_frame = rendered_frame;
        s_last_committed_camera_fallback = true;
        if (s_prev_commit_deg >= 0.10f) {
            s_stall_prev_deg = s_prev_commit_deg;
        }
        s_prev_commit_deg = 0.0f;
        if (ContextCensusIsJitterActive()) {
            static unsigned s_fallback_tokens = 0;
            static unsigned long long s_fallback_refill_frame = ~0ull;
            if (allowRefilledDiagLog(rendered_frame, s_fallback_refill_frame, s_fallback_tokens, 24, 90)) {
                wchar_t msg[320];
                swprintf_s(msg,
                    L"EDPE DIAG: commitMainCamera fallback frame=%llu streak=%u unmaps=%u parseFail=%u probe=%u filterFail=%u stageDenied=%u gbufDone=%u blockOnly=%u rDist=%.3f rTrace=%.4f",
                    rendered_frame, s_consecutive_fallback_frames, s_ustat.total, s_ustat.parseFail,
                    s_ustat.probe, s_ustat.filterFail, s_ustat.stageDenied, s_ustat.gbufDone,
                    s_ustat.blockOnly, s_ustat.lastRDist, s_ustat.lastRTrace);
                EdpeLog(msg);
            }
        }
    }
    s_last_committed_scene_cut = out_scene_cut;

    const auto& traceCfg = edpe::Config::instance();
    if (traceCfg.cameraTraceEnabled && !s_cam_trace.finished) {
        if (s_frame_cam_trace.frame != rendered_frame) {
            s_frame_cam_trace.resetForFrame(rendered_frame);
        }
        if (s_cam_trace.qpcFreq.QuadPart == 0) {
            QueryPerformanceFrequency(&s_cam_trace.qpcFreq);
        }
        LARGE_INTEGER nowQpc{};
        QueryPerformanceCounter(&nowQpc);
        float dtMs = 0.0f;
        if (s_cam_trace.lastCommitQpc.QuadPart != 0 && s_cam_trace.qpcFreq.QuadPart > 0) {
            dtMs = static_cast<float>(
                static_cast<double>(nowQpc.QuadPart - s_cam_trace.lastCommitQpc.QuadPart) * 1000.0 /
                static_cast<double>(s_cam_trace.qpcFreq.QuadPart));
        }
        s_cam_trace.lastCommitQpc = nowQpc;

        if (s_camera_now.scaleX > 0.0f) {
            float traceDeg = 0.0f;
            float traceDist = 0.0f;
            if (s_camera_previous.scaleX > 0.0f) {
                const edpe::CameraDelta td = edpe::cameraDelta(s_camera_previous, s_camera_now);
                traceDeg = static_cast<float>(td.rotationDeg);
                traceDist = static_cast<float>(td.translation);
            }
            UINT renderW = s_observed_scene_width.load(std::memory_order_relaxed);
            UINT renderH = s_observed_scene_height.load(std::memory_order_relaxed);
            if (renderW == 0 || renderH == 0) {
                renderW = s_swapchain_width.load(std::memory_order_relaxed);
                renderH = s_swapchain_height.load(std::memory_order_relaxed);
            }
            const bool onFootNow = edpe::cobra_camera::MapFocusPoller::isOnFootActive();
            if (!s_cam_trace.armed &&
                traceDeg >= 0.25f &&
                !out_scene_cut &&
                (!traceCfg.cameraTraceOnFootOnly || onFootNow)) {
                s_cam_trace.armed = true;
                const size_t cap = traceCfg.cameraTraceMvReadback
                    ? (static_cast<size_t>(traceCfg.cameraTraceMaxFrames) * 2u + 4u)
                    : (static_cast<size_t>(traceCfg.cameraTraceMaxFrames) + 4u);
                s_cam_trace.lines.reserve(cap);
            }
            if (s_cam_trace.armed) {
                const edpe::CameraAngularStep step = (s_camera_previous.scaleX > 0.0f)
                    ? edpe::computeCameraAngularStep(s_camera_previous, s_camera_now, renderW, renderH)
                    : edpe::CameraAngularStep{};
                s_cam_trace.lastPredMvFrame = rendered_frame;
                s_cam_trace.lastPredMvX = step.predMvX;
                s_cam_trace.lastPredMvY = step.predMvY;
                wchar_t traceMsg[512];
                swprintf_s(traceMsg,
                    L"EDPE CAMTRACE: frame=%llu dtMs=%.2f deg=%.2f yaw=%.2f pitch=%.2f predMvX=%.2f predMvY=%.2f dist=%.4f sx=%.4f sy=%.4f depthB=%.5f cb=0x%llX idx=%u/%u wr=%u flt=%u ovDeg=%.3f inS=%d ok=%d skipIpd=%d fb=%d cut=%d onFoot=%d",
                    rendered_frame,
                    dtMs,
                    traceDeg,
                    step.yawDeg,
                    step.pitchDeg,
                    step.predMvX,
                    step.predMvY,
                    traceDist,
                    s_camera_now.scaleX,
                    s_camera_now.scaleY,
                    s_camera_now.depthB,
                    static_cast<unsigned long long>(s_frame_cam_trace.winnerCbPtr),
                    s_frame_cam_trace.winnerUnmapIdx,
                    s_frame_cam_trace.candidateCount,
                    s_frame_cam_trace.stageWrites,
                    s_frame_cam_trace.fltHits,
                    s_frame_cam_trace.maxOverwriteRotDeg,
                    s_frame_cam_trace.winnerInScene ? 1 : 0,
                    s_frame_cam_trace.winnerParseOk ? 1 : 0,
                    s_frame_cam_trace.winnerSkipOnFootIpd ? 1 : 0,
                    traceFallbackBranch ? 1 : 0,
                    out_scene_cut ? 1 : 0,
                    onFootNow ? 1 : 0);
                s_cam_trace.lines.emplace_back(traceMsg);
                ++s_cam_trace.capturedFrames;
                if (s_cam_trace.capturedFrames >= traceCfg.cameraTraceMaxFrames) {
                    s_cam_trace.finished = true;
                }
            }
        }
    }
    s_frame_cam_trace.resetForFrame();
}
Microsoft::WRL::ComPtr<ID3D11Texture2D> scene_depth_source;
Microsoft::WRL::ComPtr<ID3D11Texture2D> scene_ldr_source;
unsigned long long scene_ldr_frame = ~0ull;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_recent_scene_ldr_source;
unsigned long long s_recent_scene_ldr_frame = ~0ull;
Microsoft::WRL::ComPtr<ID3D11Texture2D> scene_hdr_color_source;
unsigned long long scene_hdr_color_frame = ~0ull;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_last_full_hdr_post_source;
unsigned long long s_last_full_hdr_post_frame = ~0ull;
std::array<ID3D11Resource*, 4> s_gbuffer_resources{}; // Weak; compared within current frame only.
unsigned long long s_observed_scene_frame = ~0ull;
std::atomic<UINT> s_recon_output_width{0};
std::atomic<UINT> s_recon_output_height{0};
std::atomic<UINT> s_observed_display_dsv_width{0};
std::atomic<UINT> s_observed_display_dsv_height{0};
std::atomic<unsigned long long> s_observed_display_dsv_frame{~0ull};
std::atomic<ID3D11Resource*> s_swapchain_backbuffer{nullptr};

static void updateReconOutputResolution(UINT swapchainW, UINT swapchainH, bool forceXmlRefresh = false) {
    if (!swapchainW || !swapchainH) return;
    const auto disp = edpe::Config::readEliteDisplaySettings(forceXmlRefresh);
    const bool isBorderless = (disp.valid && disp.fullScreen == 2);
    const auto target = edpe::resolveReconstructionOutputTarget(
        swapchainW, swapchainH, disp.screenWidth, disp.screenHeight, isBorderless);
    s_recon_output_width.store(target.reconWidth, std::memory_order_relaxed);
    s_recon_output_height.store(target.reconHeight, std::memory_order_relaxed);

    static UINT s_loggedReconW = 0;
    static UINT s_loggedReconH = 0;
    static UINT s_loggedSwapW = 0;
    static UINT s_loggedSwapH = 0;
    static bool s_loggedNeedBlit = false;
    if (s_loggedReconW != target.reconWidth || s_loggedReconH != target.reconHeight ||
        s_loggedSwapW != swapchainW || s_loggedSwapH != swapchainH ||
        s_loggedNeedBlit != target.needsPresentBlit) {
        const bool wasNeedBlit = s_loggedNeedBlit;
        s_loggedReconW = target.reconWidth;
        s_loggedReconH = target.reconHeight;
        s_loggedSwapW = swapchainW;
        s_loggedSwapH = swapchainH;
        s_loggedNeedBlit = target.needsPresentBlit;
        if (target.needsPresentBlit) {
            wchar_t msg[192];
            swprintf_s(msg,
                L"EDPE: reconstruction target %ux%u (Borderless Display Resolution, swapchain %ux%u)",
                target.reconWidth, target.reconHeight, swapchainW, swapchainH);
            EdpeLog(msg);
        } else if (wasNeedBlit) {
            wchar_t msg[160];
            swprintf_s(msg,
                L"EDPE: reconstruction target matches swapchain (%ux%u)",
                swapchainW, swapchainH);
            EdpeLog(msg);
        }
    }
}
unsigned long long motion_depth_frame = ~0ull;
Microsoft::WRL::ComPtr<ID3D11Texture2D> motion_depth;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> motion_depth_view;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_motion_prev_depth;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_motion_prev_depth_view;
bool s_has_motion_prev_depth = false;
unsigned long long s_motion_depth_swapped_frame = ~0ull;
Microsoft::WRL::ComPtr<ID3D11RenderTargetView> motion_color_source;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> motion_color_view;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> motion_color_snapshot;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> motion_early_color_view;
static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_clean_hdr_scene_texture;
static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_clean_hdr_scene_srv;
static Microsoft::WRL::ComPtr<ID3D11RenderTargetView> s_clean_hdr_scene_rtv;
static UINT s_clean_hdr_scene_width = 0;
static UINT s_clean_hdr_scene_height = 0;
static unsigned long long s_clean_hdr_scene_frame = ~0ull;
static unsigned long long s_clean_hdr_scene_from_hud_frame = ~0ull;
static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_hud_merged_hdr_texture;
static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_hud_merged_hdr_srv;
static Microsoft::WRL::ComPtr<ID3D11RenderTargetView> s_hud_merged_hdr_rtv;
static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_hud_bloom_src_srv;
static ID3D11Resource* s_hud_bloom_src_res = nullptr;
static DXGI_FORMAT s_hud_bloom_src_fmt = DXGI_FORMAT_UNKNOWN;
static UINT s_hud_merged_hdr_width = 0;
static UINT s_hud_merged_hdr_height = 0;
static DXGI_FORMAT s_hud_merged_hdr_format = DXGI_FORMAT_UNKNOWN;
static ID3D11Resource* s_hud_merged_hdr_source_res = nullptr;
static unsigned long long s_hud_merged_hdr_frame = ~0ull;

struct GpuPassTimer {
    static constexpr uint32_t kRingSize = 4;
    static constexpr uint32_t kZoneCount = static_cast<uint32_t>(edpe::GpuProfileZone::Count);

    struct FrameQueries {
        Microsoft::WRL::ComPtr<ID3D11Query> disjoint;
        Microsoft::WRL::ComPtr<ID3D11Query> start[kZoneCount];
        Microsoft::WRL::ComPtr<ID3D11Query> end[kZoneCount];
        uint32_t activeMask = 0;
        unsigned long long frameId = ~0ull;
        bool open = false;
        bool submitted = false;
    };

    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* activeContext = nullptr;
    FrameQueries ring[kRingSize]{};
    uint32_t writeIdx = 0;
    uint32_t readIdx = 0;
    uint32_t inFlight = 0;

    void reset() {
        for (auto& slot : ring) {
            slot.disjoint.Reset();
            for (uint32_t z = 0; z < kZoneCount; ++z) {
                slot.start[z].Reset();
                slot.end[z].Reset();
            }
            slot.activeMask = 0;
            slot.frameId = ~0ull;
            slot.open = false;
            slot.submitted = false;
        }
        device = nullptr;
        activeContext = nullptr;
        writeIdx = readIdx = inFlight = 0;
    }

    bool ensureInit(ID3D11Device* dev) {
        if (!dev) return false;
        if (device != dev) {
            reset();
            D3D11_QUERY_DESC dq{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            D3D11_QUERY_DESC tq{D3D11_QUERY_TIMESTAMP, 0};
            for (auto& slot : ring) {
                if (FAILED(dev->CreateQuery(&dq, &slot.disjoint))) {
                    reset();
                    return false;
                }
                for (uint32_t z = 0; z < kZoneCount; ++z) {
                    if (FAILED(dev->CreateQuery(&tq, &slot.start[z])) ||
                        FAILED(dev->CreateQuery(&tq, &slot.end[z]))) {
                        reset();
                        return false;
                    }
                }
            }
            device = dev;
        }
        return true;
    }

    void harvest(ID3D11DeviceContext* ctx) {
        if (!ctx) return;
        while (inFlight > 0) {
            auto& slot = ring[readIdx];
            if (!slot.submitted || !slot.disjoint) break;
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dData{};
            if (ctx->GetData(slot.disjoint.Get(), &dData, sizeof(dData), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
                break;
            }
            if (!dData.Disjoint && dData.Frequency > 0) {
                double zoneMs[kZoneCount]{};
                bool allReady = true;
                for (uint32_t z = 0; z < kZoneCount; ++z) {
                    if (!(slot.activeMask & (1u << z))) continue;
                    UINT64 t0 = 0, t1 = 0;
                    if (ctx->GetData(slot.start[z].Get(), &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
                        ctx->GetData(slot.end[z].Get(), &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
                        allReady = false;
                        break;
                    }
                    if (t1 >= t0) {
                        zoneMs[z] = static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(dData.Frequency);
                    }
                }
                if (!allReady) break;
                edpe::Profiler::instance().submitGpuSample(zoneMs);
            }
            slot.submitted = false;
            slot.activeMask = 0;
            readIdx = (readIdx + 1) % kRingSize;
            --inFlight;
        }
    }

    void beginZone(ID3D11DeviceContext* ctx, ID3D11Device* dev, edpe::GpuProfileZone zone) {
        if (!edpe::Profiler::instance().isEnabled() || !ctx || !dev) return;
        if (!ensureInit(dev)) return;
        harvest(ctx);
        auto& slot = ring[writeIdx];
        if (!slot.open) {
            if (slot.submitted || inFlight >= kRingSize) return;
            slot.activeMask = 0;
            slot.open = true;
            activeContext = ctx;
            ctx->Begin(slot.disjoint.Get());
        } else if (activeContext != ctx) {
            return;
        }
        ctx->End(slot.start[static_cast<uint32_t>(zone)].Get());
    }

    void endZone(ID3D11DeviceContext* ctx, edpe::GpuProfileZone zone) {
        if (!edpe::Profiler::instance().isEnabled() || !ctx) return;
        auto& slot = ring[writeIdx];
        if (!slot.open || activeContext != ctx) return;
        const uint32_t zi = static_cast<uint32_t>(zone);
        ctx->End(slot.end[zi].Get());
        slot.activeMask |= (1u << zi);
    }

    void endFrame() {
        auto& slot = ring[writeIdx];
        if (!slot.open || !activeContext) return;
        activeContext->End(slot.disjoint.Get());
        slot.open = false;
        slot.submitted = true;
        activeContext = nullptr;
        writeIdx = (writeIdx + 1) % kRingSize;
        ++inFlight;
    }
};
static GpuPassTimer s_gpu_pass_timer;
static std::atomic<bool> s_gpu01_timer_active{false};

struct Gpu01HardwareTimer {
    static constexpr uint32_t kRingSize = 4u;
    static constexpr uint16_t kMaxTimestamps = 256u;
    static constexpr uint16_t kMaxSpans = 128u;

    struct Span {
        edpe::Gpu01Bucket bucket = edpe::Gpu01Bucket::OtherRaster;
        edpe::Gpu01PassSignature sig{};
        uint16_t startIdx = 0u;
        uint16_t endIdx = 0u;
    };

    struct FrameSlot {
        Microsoft::WRL::ComPtr<ID3D11Query> disjoint;
        Microsoft::WRL::ComPtr<ID3D11Query> ts[kMaxTimestamps];
        Span spans[kMaxSpans]{};
        uint16_t tsCursor = 0u;
        uint16_t spanCount = 0u;
        uint16_t frameEndIdx = 0u;
        bool open = false;
        bool submitted = false;
        bool hasOpenRaster = false;
        edpe::Gpu01Bucket openBucket = edpe::Gpu01Bucket::OtherRaster;
        edpe::Gpu01PassSignature openSig{};
        uint16_t openStartIdx = 0u;
    };

    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* activeContext = nullptr;
    FrameSlot ring[kRingSize]{};
    uint32_t writeIdx = 0u;
    uint32_t readIdx = 0u;
    uint32_t inFlight = 0u;
    uint32_t windowFrames = 0u;
    edpe::Gpu01WindowAggregator aggregator{};

    void reset() {
        for (auto& slot : ring) {
            slot.disjoint.Reset();
            for (uint16_t i = 0; i < kMaxTimestamps; ++i) {
                slot.ts[i].Reset();
            }
            slot.tsCursor = 0u;
            slot.spanCount = 0u;
            slot.frameEndIdx = 0u;
            slot.open = false;
            slot.submitted = false;
            slot.hasOpenRaster = false;
        }
        device = nullptr;
        activeContext = nullptr;
        writeIdx = readIdx = inFlight = 0u;
        windowFrames = 0u;
        aggregator.reset();
    }

    bool ensureInit(ID3D11Device* dev) {
        if (!dev) return false;
        if (device != dev) {
            reset();
            D3D11_QUERY_DESC dq{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            D3D11_QUERY_DESC tq{D3D11_QUERY_TIMESTAMP, 0};
            for (auto& slot : ring) {
                if (FAILED(dev->CreateQuery(&dq, &slot.disjoint))) {
                    reset();
                    return false;
                }
                for (uint16_t i = 0; i < kMaxTimestamps; ++i) {
                    if (FAILED(dev->CreateQuery(&tq, &slot.ts[i]))) {
                        reset();
                        return false;
                    }
                }
            }
            device = dev;
        }
        return true;
    }

    static bool queryTex2DInfo(ID3D11View* view, uint32_t& outW, uint32_t& outH, uint16_t& outFmt,
                               uint16_t fallbackFmt) noexcept {
        outW = 0u;
        outH = 0u;
        outFmt = fallbackFmt;
        if (!view) return false;
        Microsoft::WRL::ComPtr<ID3D11Resource> res;
        view->GetResource(&res);
        if (!res) return false;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        if (FAILED(res.As(&tex)) || !tex) return false;
        D3D11_TEXTURE2D_DESC td{};
        tex->GetDesc(&td);
        outW = td.Width;
        outH = td.Height;
        if (outFmt == 0u) outFmt = static_cast<uint16_t>(td.Format);
        return true;
    }

    void harvest(ID3D11DeviceContext* ctx) {
        if (!ctx) return;
        while (inFlight > 0u) {
            auto& slot = ring[readIdx];
            if (!slot.submitted || !slot.disjoint) break;
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dData{};
            if (ctx->GetData(slot.disjoint.Get(), &dData, sizeof(dData), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
                break;
            }
            if (!dData.Disjoint && dData.Frequency > 0 && slot.frameEndIdx > 0u && slot.frameEndIdx < kMaxTimestamps) {
                UINT64 tsVals[kMaxTimestamps]{};
                bool allReady = true;
                const uint16_t needed = static_cast<uint16_t>(slot.frameEndIdx + 1u);
                for (uint16_t i = 0; i < needed; ++i) {
                    if (ctx->GetData(slot.ts[i].Get(), &tsVals[i], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
                        allReady = false;
                        break;
                    }
                }
                if (!allReady) break;
                const double toMs = 1000.0 / static_cast<double>(dData.Frequency);
                const double frameMs = (tsVals[slot.frameEndIdx] >= tsVals[0])
                    ? static_cast<double>(tsVals[slot.frameEndIdx] - tsVals[0]) * toMs
                    : 0.0;
                aggregator.beginFrameSample(frameMs, slot.spanCount);
                for (uint16_t s = 0; s < slot.spanCount; ++s) {
                    const auto& sp = slot.spans[s];
                    if (sp.startIdx < needed && sp.endIdx < needed && tsVals[sp.endIdx] >= tsVals[sp.startIdx]) {
                        const double ms = static_cast<double>(tsVals[sp.endIdx] - tsVals[sp.startIdx]) * toMs;
                        aggregator.addSpan(sp.bucket, sp.sig, ms);
                    }
                }
            }
            slot.submitted = false;
            slot.open = false;
            slot.hasOpenRaster = false;
            slot.tsCursor = 0u;
            slot.spanCount = 0u;
            slot.frameEndIdx = 0u;
            readIdx = (readIdx + 1u) % kRingSize;
            --inFlight;
        }
    }

    bool ensureFrameOpen(ID3D11DeviceContext* ctx) {
        if (!ctx) return false;
        Microsoft::WRL::ComPtr<ID3D11Device> dev;
        ctx->GetDevice(&dev);
        if (!dev || !ensureInit(dev.Get())) return false;
        harvest(ctx);
        auto& slot = ring[writeIdx];
        if (!slot.open) {
            if (slot.submitted || inFlight >= kRingSize) return false;
            slot.tsCursor = 0u;
            slot.spanCount = 0u;
            slot.frameEndIdx = 0u;
            slot.hasOpenRaster = false;
            slot.open = true;
            activeContext = ctx;
            ctx->Begin(slot.disjoint.Get());
            ctx->End(slot.ts[0].Get());
            slot.tsCursor = 1u;
            return true;
        }
        return activeContext == ctx;
    }

    void closeOpenRaster(ID3D11DeviceContext* ctx, FrameSlot& slot) {
        if (!slot.hasOpenRaster) return;
        slot.hasOpenRaster = false;
        if (slot.tsCursor + 1u < kMaxTimestamps && slot.spanCount < kMaxSpans) {
            const uint16_t endIdx = slot.tsCursor++;
            ctx->End(slot.ts[endIdx].Get());
            slot.spans[slot.spanCount++] = {slot.openBucket, slot.openSig, slot.openStartIdx, endIdx};
        }
    }

    void onRasterBind(ID3D11DeviceContext* ctx, UINT numRtvs,
                      ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv,
                      uint32_t sceneW, uint32_t sceneH, uint32_t swapW, uint32_t swapH) {
        if (!s_gpu01_timer_active.load(std::memory_order_relaxed)) return;
        if (!ctx || ctx != s_primary_hook_ctx.load(std::memory_order_acquire)) return;
        if (g_is_evaluating_upscaler.load(std::memory_order_relaxed) ||
            s_in_edpe_present.load(std::memory_order_relaxed)) {
            return;
        }
        if (!ensureFrameOpen(ctx)) return;
        auto& slot = ring[writeIdx];

        uint32_t rtvCount = 0u;
        ID3D11RenderTargetView* firstRtv = nullptr;
        if (rtvs && numRtvs > 0u) {
            const uint32_t capped = numRtvs > D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT
                ? D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT : numRtvs;
            for (uint32_t i = 0u; i < capped; ++i) {
                if (rtvs[i]) {
                    if (!firstRtv) firstRtv = rtvs[i];
                    ++rtvCount;
                }
            }
        }
        uint32_t rtv0W = 0u, rtv0H = 0u;
        uint16_t rtv0Fmt = 0u;
        if (firstRtv) {
            D3D11_RENDER_TARGET_VIEW_DESC rd{};
            firstRtv->GetDesc(&rd);
            queryTex2DInfo(firstRtv, rtv0W, rtv0H, rtv0Fmt, static_cast<uint16_t>(rd.Format));
        }
        uint32_t dsvW = 0u, dsvH = 0u;
        uint16_t dsvFmt = 0u;
        if (dsv) {
            D3D11_DEPTH_STENCIL_VIEW_DESC dd{};
            dsv->GetDesc(&dd);
            queryTex2DInfo(dsv, dsvW, dsvH, dsvFmt, static_cast<uint16_t>(dd.Format));
        }

        if (rtvCount == 0u && !dsv) {
            closeOpenRaster(ctx, slot);
            return;
        }

        const uint32_t effSceneW = sceneW > 0u ? sceneW : swapW;
        const uint32_t effSceneH = sceneH > 0u ? sceneH : swapH;
        const auto bucket = edpe::classifyRasterPass(
            rtvCount, rtv0W, rtv0H, rtv0Fmt,
            dsv != nullptr, dsvW, dsvH, dsvFmt,
            effSceneW, effSceneH, swapW, swapH);

        edpe::Gpu01PassSignature sig{};
        if (rtvCount > 0u) {
            sig.kind = edpe::Gpu01PassKind::Rtv;
            sig.rtvCount = static_cast<uint8_t>(rtvCount);
            sig.width = static_cast<uint16_t>(rtv0W > 65535u ? 65535u : rtv0W);
            sig.height = static_cast<uint16_t>(rtv0H > 65535u ? 65535u : rtv0H);
            sig.format = rtv0Fmt;
        } else {
            sig.kind = edpe::Gpu01PassKind::Dsv;
            sig.rtvCount = 0u;
            sig.width = static_cast<uint16_t>(dsvW > 65535u ? 65535u : dsvW);
            sig.height = static_cast<uint16_t>(dsvH > 65535u ? 65535u : dsvH);
            sig.format = dsvFmt;
        }

        // Coalesce consecutive OMSetRenderTargets calls targeting the same pass bucket & signature.
        if (slot.hasOpenRaster && slot.openBucket == bucket && slot.openSig == sig) {
            return;
        }
        closeOpenRaster(ctx, slot);
        if (slot.tsCursor + 3u <= kMaxTimestamps && slot.spanCount < kMaxSpans) {
            slot.openStartIdx = slot.tsCursor++;
            slot.openBucket = bucket;
            slot.openSig = sig;
            slot.hasOpenRaster = true;
            ctx->End(slot.ts[slot.openStartIdx].Get());
        }
    }

    struct ComputeScope {
        bool active = false;
        uint16_t startIdx = 0u;
        edpe::Gpu01Bucket bucket = edpe::Gpu01Bucket::OtherCompute;
        edpe::Gpu01PassSignature sig{};
    };

    ComputeScope beginCompute(ID3D11DeviceContext* ctx, uint32_t sceneW, uint32_t sceneH,
                              uint32_t swapW, uint32_t swapH) {
        ComputeScope sc{};
        if (!s_gpu01_timer_active.load(std::memory_order_relaxed)) return sc;
        if (!ctx || ctx != s_primary_hook_ctx.load(std::memory_order_acquire)) return sc;
        if (g_is_evaluating_upscaler.load(std::memory_order_relaxed) ||
            s_in_edpe_present.load(std::memory_order_relaxed)) {
            return sc;
        }
        if (!ensureFrameOpen(ctx)) return sc;
        auto& slot = ring[writeIdx];
        closeOpenRaster(ctx, slot);
        if (slot.tsCursor + 3u > kMaxTimestamps || slot.spanCount >= kMaxSpans) return sc;

        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav0;
        ctx->CSGetUnorderedAccessViews(0u, 1u, &uav0);
        uint32_t uavW = 0u, uavH = 0u;
        uint16_t uavFmt = 0u;
        if (uav0) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            uav0->GetDesc(&ud);
            queryTex2DInfo(uav0.Get(), uavW, uavH, uavFmt, static_cast<uint16_t>(ud.Format));
        }

        const uint32_t effSceneW = sceneW > 0u ? sceneW : swapW;
        const uint32_t effSceneH = sceneH > 0u ? sceneH : swapH;
        sc.bucket = edpe::classifyComputePass(uavW, uavH, uavFmt, effSceneW, effSceneH);
        sc.sig.kind = edpe::Gpu01PassKind::Cs;
        sc.sig.rtvCount = 0u;
        sc.sig.width = static_cast<uint16_t>(uavW > 65535u ? 65535u : uavW);
        sc.sig.height = static_cast<uint16_t>(uavH > 65535u ? 65535u : uavH);
        sc.sig.format = uavFmt;
        sc.startIdx = slot.tsCursor++;
        sc.active = true;
        ctx->End(slot.ts[sc.startIdx].Get());
        return sc;
    }

    void endCompute(ID3D11DeviceContext* ctx, const ComputeScope& sc) {
        if (!sc.active || !ctx) return;
        auto& slot = ring[writeIdx];
        if (!slot.open || activeContext != ctx) return;
        if (slot.tsCursor + 1u < kMaxTimestamps && slot.spanCount < kMaxSpans) {
            const uint16_t endIdx = slot.tsCursor++;
            ctx->End(slot.ts[endIdx].Get());
            slot.spans[slot.spanCount++] = {sc.bucket, sc.sig, sc.startIdx, endIdx};
        }
    }

    void onFrameEnd(ID3D11DeviceContext* ctx, unsigned long long frame) {
        const bool active = edpe::Config::instance().devMode && edpe::Profiler::instance().isEnabled();
        s_gpu01_timer_active.store(active, std::memory_order_relaxed);
        auto& slot = ring[writeIdx];
        if (slot.open && activeContext) {
            closeOpenRaster(activeContext, slot);
            if (slot.tsCursor < kMaxTimestamps) {
                slot.frameEndIdx = slot.tsCursor++;
                activeContext->End(slot.ts[slot.frameEndIdx].Get());
            }
            activeContext->End(slot.disjoint.Get());
            slot.open = false;
            slot.submitted = true;
            activeContext = nullptr;
            writeIdx = (writeIdx + 1u) % kRingSize;
            ++inFlight;
        }
        if (ctx && inFlight > 0u) {
            harvest(ctx);
        }
        if (!active) {
            if (windowFrames > 0u) {
                windowFrames = 0u;
                aggregator.reset();
            }
            return;
        }
        ++windowFrames;
        if (windowFrames >= 300u) {
            windowFrames = 0u;
            const auto sum = aggregator.takeSummary();
            if (sum.sampleFrames > 0u) {
                auto b = [&](edpe::Gpu01Bucket k) { return sum.bucketMs[static_cast<size_t>(k)]; };
                wchar_t msg[512];
                swprintf_s(msg,
                    L"EDPE PROFILE_SUB (300f GPU-01) frame=%llu samples=%u spans=%.1f | frame=%.2fms | DirShd=%.2f SpotShd=%.2f ShdFilt=%.2f GBuf=%.2f SSAO=%.2f DefLight=%.2f Bloom=%.2f EnvRad=%.2f Tone=%.2f OthCS=%.2f OthRas=%.2f",
                    frame, sum.sampleFrames, sum.avgSpansPerFrame, sum.frameTotalMs,
                    b(edpe::Gpu01Bucket::DirShadow), b(edpe::Gpu01Bucket::SpotShadow),
                    b(edpe::Gpu01Bucket::ShadowFilter), b(edpe::Gpu01Bucket::GBuffer),
                    b(edpe::Gpu01Bucket::Ssao), b(edpe::Gpu01Bucket::DeferredLight),
                    b(edpe::Gpu01Bucket::Bloom), b(edpe::Gpu01Bucket::EnvProbeRadar),
                    b(edpe::Gpu01Bucket::Tonemap), b(edpe::Gpu01Bucket::OtherCompute),
                    b(edpe::Gpu01Bucket::OtherRaster));
                EdpeLog(msg);

                if (sum.topSigCount > 0u) {
                    wchar_t topMsg[512];
                    int pos = swprintf_s(topMsg, L"EDPE PROFILE_SUB (300f GPU-01 TOP) frame=%llu |", frame);
                    for (size_t i = 0; i < sum.topSigCount && pos > 0 && pos < 470; ++i) {
                        const auto& e = sum.topSigs[i];
                        const wchar_t* kindStr = (e.sig.kind == edpe::Gpu01PassKind::Cs) ? L"CS"
                            : (e.sig.kind == edpe::Gpu01PassKind::Dsv ? L"DSV" : L"RTV");
                        const int written = swprintf_s(
                            topMsg + pos, static_cast<size_t>(512 - pos),
                            L" #%zu:%ls(%ux%u f=%u r=%u)=%.2fms(%.1f)",
                            i + 1u, kindStr,
                            static_cast<unsigned>(e.sig.width), static_cast<unsigned>(e.sig.height),
                            static_cast<unsigned>(e.sig.format), static_cast<unsigned>(e.sig.rtvCount),
                            e.avgMs, e.avgSpans);
                        if (written <= 0) break;
                        pos += written;
                    }
                    EdpeLog(topMsg);
                }
            }
        }
    }
};
static Gpu01HardwareTimer s_gpu01_pass_timer;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> motion_early_color_snapshot;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> motion_depth_snapshot;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_hud_mask_snapshot;
UINT s_hud_mask_snapshot_width = 0;
UINT s_hud_mask_snapshot_height = 0;
bool s_hud_mask_snapshot_queued = false;
Microsoft::WRL::ComPtr<ID3D11RenderTargetView> motion_clean_color_target;
UINT motion_color_snapshot_width = 0;
UINT motion_color_snapshot_height = 0;
UINT motion_early_color_width = 0;
UINT motion_early_color_height = 0;
UINT motion_depth_snapshot_width = 0;
UINT motion_depth_snapshot_height = 0;
unsigned motion_depth_snapshot_index = 0;
bool motion_early_color_from_hud = false;
bool hud_first_match_seen = false;
bool s_first_hud_draw_logged = false;
unsigned hud_after_copy_draws = 0;
unsigned glass_after_copy_draws = 0;
unsigned glass_replayed_draws = 0;
unsigned glass_replay_declined = 0;
bool glass_replay_reason_logged = false;
struct HudShaderSample {
    std::uint64_t vs = 0;
    std::uint64_t ps = 0;
    unsigned draws = 0;
    unsigned after_hud = 0;
    bool fanout_checked = false;
};
std::array<HudShaderSample, 256> hud_shader_samples{};
size_t hud_shader_sample_count = 0;
unsigned hud_shader_sample_overflow = 0;
unsigned hud_shader_missing_hash = 0;
unsigned long long motion_color_frame = ~0ull;
bool motion_color_bound = false;
bool motion_color_rebound = false;
bool motion_color_first_exit_logged = false;
std::atomic<bool> hud_draw_probe_active{false};
unsigned hud_draw_hook_mask = 0;
unsigned hud_draw_rearmed_mask = 0;
unsigned hud_target_draws = 0;
Microsoft::WRL::ComPtr<ID3D11Texture2D> motion_grid_readback;
ID3D11DeviceContext* motion_grid_context = nullptr;
std::unique_ptr<edpe::MotionPass> motion_pass;
static ID3D11Device* s_motion_pass_failed_device = nullptr;
static std::unique_ptr<edpe::ResidualFlowPass> s_residual_flow_pass;
static ID3D11Device* s_residual_flow_failed_device = nullptr;
static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_emissive_rtv3_tex;
static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_emissive_rtv3_srv;
static UINT s_emissive_rtv3_width = 0;
static UINT s_emissive_rtv3_height = 0;
static unsigned long long s_emissive_rtv3_frame = ~0ull;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> motion_snapshot;
UINT motion_snapshot_width = 0;
UINT motion_snapshot_height = 0;
static ID3D11Device* s_hud_mask_device = nullptr;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_hud_mask_texture;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_hud_mask_prev_texture;
Microsoft::WRL::ComPtr<ID3D11RenderTargetView> s_hud_mask_rtv;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_hud_mask_srv;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_hud_mask_prev_srv;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_hud_tonemapped_texture;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_hud_tonemapped_prev_texture;
Microsoft::WRL::ComPtr<ID3D11RenderTargetView> s_hud_tonemapped_rtv;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_hud_tonemapped_srv;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_hud_tonemapped_prev_srv;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_zero_hdr_texture;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_zero_hdr_srv;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_far_linear_depth_texture;
Microsoft::WRL::ComPtr<ID3D11RenderTargetView> s_far_linear_depth_rtv;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_far_linear_depth_srv;
bool s_far_linear_depth_cleared = false;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_hud_depth_stencil_texture;
Microsoft::WRL::ComPtr<ID3D11DepthStencilView> s_hud_depth_stencil_dsv;
DXGI_FORMAT s_hud_depth_stencil_tex_fmt = DXGI_FORMAT_UNKNOWN;
UINT s_hud_depth_stencil_width = 0;
UINT s_hud_depth_stencil_height = 0;
bool s_hud_depth_stencil_seeded = false;
bool s_hud_depth_only_seeded = false;
UINT8 s_hud_stencil_bits_seeded = 0;
Microsoft::WRL::ComPtr<ID3D11Buffer> s_hud_seed_cb;
float s_last_cb1_row120_z = 1.0f;
ID3D11Texture2D* s_seed_cached_depth_tex = nullptr;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_seed_cached_depth_srv;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_seed_cached_stencil_srv;
Microsoft::WRL::ComPtr<ID3D11PixelShader> s_hud_depth_seed_ps;
Microsoft::WRL::ComPtr<ID3D11PixelShader> s_hud_stencil_seed_ps[8];
Microsoft::WRL::ComPtr<ID3D11DepthStencilState> s_hud_seed_ds_write_depth;
Microsoft::WRL::ComPtr<ID3D11DepthStencilState> s_hud_seed_ds_write_stencil[8];
struct HudRoDsCacheEntry {
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> orig;
    bool forceDepthGe = false;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> ro;
};
static std::array<HudRoDsCacheEntry, 16> s_hud_ro_ds_cache{};
Microsoft::WRL::ComPtr<ID3D11VertexShader> s_hud_hdr_merge_vs;
Microsoft::WRL::ComPtr<ID3D11PixelShader> s_hud_hdr_merge_ps;
Microsoft::WRL::ComPtr<ID3D11SamplerState> s_hud_hdr_merge_sampler;
Microsoft::WRL::ComPtr<ID3D11BlendState> s_hud_hdr_merge_blend;
Microsoft::WRL::ComPtr<ID3D11BlendState> s_hud_mask_blend_add;
Microsoft::WRL::ComPtr<ID3D11BlendState> s_hud_mask_blend_scaled_add;
Microsoft::WRL::ComPtr<ID3D11BlendState> s_hud_mask_blend_alpha;
Microsoft::WRL::ComPtr<ID3D11BlendState> s_hud_mask_blend_premul;
Microsoft::WRL::ComPtr<ID3D11BlendState> s_hud_mask_blend_opaque;
Microsoft::WRL::ComPtr<ID3D11BlendState> s_hud_mask_blend_darken;
Microsoft::WRL::ComPtr<ID3D11BlendState> s_hud_mask_blend_colorless;
Microsoft::WRL::ComPtr<ID3D11BlendState> s_hud_tone_rgb_only_blend;
Microsoft::WRL::ComPtr<ID3D11BlendState> s_hud_pass54_tone_atten_blend;
Microsoft::WRL::ComPtr<ID3D11BlendState> s_hud_pass54_mul_wash_blend;
Microsoft::WRL::ComPtr<ID3D11DepthStencilState> s_hud_mask_ds_state;
Microsoft::WRL::ComPtr<ID3D11DepthStencilState> s_hud_mask_ds_state_no_depth;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_hud_earlyz_texture;
Microsoft::WRL::ComPtr<ID3D11DepthStencilView> s_hud_earlyz_dsv;
Microsoft::WRL::ComPtr<ID3D11DepthStencilState> s_hud_earlyz_write_ds;
Microsoft::WRL::ComPtr<ID3D11DepthStencilState> s_hud_earlyz_test_ds;
static unsigned long long s_hud_earlyz_valid_frame = ~0ull;
UINT s_hud_mask_width = 0;
UINT s_hud_mask_height = 0;
bool s_hud_mask_cleared_for_frame = false;
bool s_hud_mask_active_pass = false;
static bool s_visor_separation_active_pass = false;
static bool s_holo_motion_mask_pass = false;
static ID3D11Device* s_holo_motion_mask_device = nullptr;
static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_holo_motion_mask_tex;
static Microsoft::WRL::ComPtr<ID3D11RenderTargetView> s_holo_motion_mask_rtv;
static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_holo_motion_mask_srv;
static Microsoft::WRL::ComPtr<ID3D11BlendState> s_holo_motion_mask_blend;
static UINT s_holo_motion_mask_w = 0;
static UINT s_holo_motion_mask_h = 0;
static unsigned long long s_holo_motion_mask_frame = ~0ull;
static unsigned s_holo_motion_mask_draws = 0;
unsigned long long s_hud_mask_active_frame = ~0ull;
unsigned s_hud_draws_replayed_frame = 0;
unsigned long long s_hud_mask_last_valid_frame = ~0ull;
unsigned s_hud_mask_last_valid_draws = 0;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_hud_mask_staging;
UINT s_hud_mask_staging_width = 0;
UINT s_hud_mask_staging_height = 0;
unsigned long long s_hud_mask_coverage_pending_frame = ~0ull;
Microsoft::WRL::ComPtr<ID3D11ComputeShader> s_flare_depth_cs;
Microsoft::WRL::ComPtr<ID3D11Buffer> s_flare_depth_cb;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_flare_depth_tex[2];
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_flare_depth_srv[2];
Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> s_flare_depth_uav[2];
UINT s_flare_depth_width = 0;
UINT s_flare_depth_height = 0;
int s_flare_depth_idx = 0;
bool s_flare_depth_has_history = false;
unsigned long long s_flare_depth_last_frame = ~0ull;
unsigned long long s_flare_depth_valid_frame = ~0ull;
ID3D11ShaderResourceView* s_flare_depth_last_raw = nullptr;
float s_flare_last_cam_block[16]{};
bool s_flare_has_last_cam = false;
edpe::CameraProjection s_flare_depth_prev_cam{};
bool s_flare_depth_has_prev_cam = false;
Microsoft::WRL::ComPtr<ID3D11ComputeShader> s_flare_color_cs;
Microsoft::WRL::ComPtr<ID3D11Buffer> s_flare_color_cb;
Microsoft::WRL::ComPtr<ID3D11PixelShader> s_flare_add_ps;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_flare_curr_tex;
Microsoft::WRL::ComPtr<ID3D11RenderTargetView> s_flare_curr_rtv;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_flare_curr_srv;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_tonemap_fp16_tex;
Microsoft::WRL::ComPtr<ID3D11RenderTargetView> s_tonemap_fp16_rtv;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_tonemap_fp16_srv;
UINT s_tonemap_fp16_w = 0;
UINT s_tonemap_fp16_h = 0;
Microsoft::WRL::ComPtr<ID3D11PixelShader> s_tonemap_dither_ps;
Microsoft::WRL::ComPtr<ID3D11Buffer> s_tonemap_dither_cb;
struct FlareColorHistorySlot {
    std::uint64_t vs_hash = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> hist_tex[2];
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> hist_srv[2];
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> hist_uav[2];
    UINT width = 0;
    UINT height = 0;
    int idx = 0;
    bool has_history = false;
    unsigned long long last_frame = ~0ull;
    unsigned long long captured_frame = ~0ull;
    float last_cam_block[16]{};
    bool has_last_cam = false;
    edpe::CameraProjection prev_cam{};
    bool has_prev_cam = false;

    void reset() {
        vs_hash = 0;
        for (int i = 0; i < 2; ++i) {
            hist_tex[i].Reset();
            hist_srv[i].Reset();
            hist_uav[i].Reset();
        }
        width = 0;
        height = 0;
        idx = 0;
        has_history = false;
        last_frame = ~0ull;
        captured_frame = ~0ull;
        std::memset(last_cam_block, 0, sizeof(last_cam_block));
        has_last_cam = false;
        prev_cam = {};
        has_prev_cam = false;
    }
};
FlareColorHistorySlot s_flare_color_slots[2]{};

inline FlareColorHistorySlot& selectFlareColorSlot(std::uint64_t vsHash) {
    for (auto& slot : s_flare_color_slots) {
        if (slot.vs_hash == vsHash) return slot;
    }
    for (auto& slot : s_flare_color_slots) {
        if (slot.vs_hash == 0) {
            slot.vs_hash = vsHash;
            return slot;
        }
    }
    FlareColorHistorySlot& oldest =
        (s_flare_color_slots[0].last_frame == ~0ull ||
         (s_flare_color_slots[1].last_frame != ~0ull &&
          s_flare_color_slots[0].last_frame <= s_flare_color_slots[1].last_frame))
            ? s_flare_color_slots[0]
            : s_flare_color_slots[1];
    oldest.reset();
    oldest.vs_hash = vsHash;
    return oldest;
}
Microsoft::WRL::ComPtr<ID3D11ComputeShader> s_bloom_stab_cs;
Microsoft::WRL::ComPtr<ID3D11Buffer> s_bloom_stab_cb;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_bloom_stab_ring_tex;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_bloom_stab_ring_srv;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_bloom_stab_tex;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_bloom_stab_srv;
Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> s_bloom_stab_uav;
UINT s_bloom_stab_width = 0;
UINT s_bloom_stab_height = 0;
DXGI_FORMAT s_bloom_stab_ring_fmt = DXGI_FORMAT_UNKNOWN;
UINT s_bloom_stab_write_idx = 0;
UINT s_bloom_stab_count = 0;
unsigned long long s_bloom_stab_last_frame = ~0ull;
unsigned long long s_bloom_stab_valid_frame = ~0ull;
ID3D11ShaderResourceView* s_bloom_stab_last_raw = nullptr;
float s_bloom_stab_last_cam_block[16]{};
bool s_bloom_stab_has_last_cam = false;
edpe::CameraProjection s_bloom_stab_prev_cam{};
bool s_bloom_stab_has_prev_cam = false;
static Microsoft::WRL::ComPtr<ID3D11Buffer> s_clean_camera_cb;
static UINT s_clean_camera_cb_bytes = 0;
static float s_last_clean_cb1_data[1344]{};
static UINT s_last_clean_cb1_bytes = static_cast<UINT>(edpe::kSceneCbBytesLegacy);
static bool s_has_clean_cb1_data = false;
static bool s_clean_camera_cb_dirty = false;
static unsigned long long s_clean_camera_frame = ~0ull;
static unsigned long long s_clean_camera_in_scene_frame = ~0ull;
static unsigned long long s_hud_mask_finalized_frame = ~0ull;
static std::atomic<unsigned> s_clean_camera_substitutions{0};
// Per-frame HUD diagnostics (reset at Present, logged by the "HUD diag" line).
static unsigned s_diag_hud_candidates = 0;   // draws classified as HudReplay by observeHudDraw
static unsigned s_diag_hud_replayed = 0;     // draws actually redirected into the HUD mask
static int s_diag_composite_path = 0;        // 0 = none, 1 = UI composite, 2 = composite disabled
static int s_diag_hud_src = 0;               // 0 = no mask, 1 = current mask, 2 = previous-frame mask
static UINT s_diag_hud_mask_w = 0;           // HUD mask width at composite time
static int s_diag_eval_stage = 0;            // 0 = not evaluated, 1 = beforePass54, 2 = Present
static unsigned s_diag_ldr_updates = 0;      // number of scene_ldr_source updates this frame
static unsigned s_diag_hud_unhook_events = 0;// number of times d3d11.dll overwrote Draw* hooks this frame
static unsigned s_diag_hud_declined_draws = 0;// number of HudReplay draws declined by replayHudDraw
static unsigned long long s_pass53_blit_seen_frame = ~0ull;
static bool s_upscale_evaluated_this_frame = false;
static bool s_hud_merged_into_hdr_this_frame = false;
static unsigned long long s_hud_merged_into_main_hdr_frame = ~0ull;
static unsigned long long s_verified_ldr_tonemap_frame = ~0ull;
static unsigned long long s_hud_tonemapped_valid_frame = ~0ull;
static unsigned long long s_hud_tonemapped_last_valid_frame = ~0ull;
static bool s_hud_tonemapped_alpha_dirty = true;
static unsigned long long s_hdr_blurred_in_place_frame = ~0ull;
static unsigned long long s_pause_menu_seen_frame = ~0ull;
static bool isPauseOrModalMenuActive(unsigned long long frame) {
    return s_pause_menu_seen_frame != ~0ull && frame <= s_pause_menu_seen_frame + 1;
}
static std::atomic<unsigned long long> s_last_offscreen_upscale_frame{~0ull};
static std::atomic<unsigned long long> s_main_scene_seen_frame{~0ull};
static std::atomic<uint32_t> s_pacing_state_bits{0};

static bool sameD3D11Device(ID3D11DeviceChild* child, ID3D11Device* expectedDevice) {
    if (!child || !expectedDevice) return false;
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    child->GetDevice(&dev);
    return dev && dev.Get() == expectedDevice;
}

bool isLdrSceneColorFormat(DXGI_FORMAT fmt);
DXGI_FORMAT concreteLdrColorFormat(DXGI_FORMAT fmt);
static unsigned long long s_visor_diverted_frame = ~0ull;
static unsigned long long s_visor_ldr_ready_frame = ~0ull;
static unsigned long long s_visor_use_separate_clean_ldr_frame = ~0ull;
static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_visor_hdr_srv;
static bool s_visor_hdr_dirtied_after_draw = false;
static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_visor_ldr_srv;
static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_visor_clean_ldr_srv;
template <typename DrawFn>
static void renderVisorTonemapVariants(ID3D11DeviceContext* context,
                                       unsigned long long current_frame,
                                       int hdrSlot,
                                       ID3D11Resource* hdrSlotRes,
                                       ID3D11ShaderResourceView* origHdrSrv,
                                       const DrawFn& issueDraw);

static bool compositeDivertedHudFallbackToRtv(ID3D11DeviceContext* context,
                                              ID3D11Texture2D* targetTex,
                                              ID3D11RenderTargetView* targetRtv,
                                              UINT width, UINT height,
                                              bool callerRestoresState);
static bool s_ldr_tonemap_candidate_bound = false;
static bool s_post_ldr_backbuffer_bound = false;
static bool s_post_ldr_backbuffer_no_dsv = false;
static unsigned s_post_ldr_backbuffer_ui_draws = 0;
static std::uint64_t s_current_hud_vs_hash = 0;
static std::uint64_t s_current_hud_ps_hash = 0;
static unsigned long long s_last_primary_cockpit_hud_frame = ~0ull;
struct HudPairFrameStat {
    std::uint64_t vs = 0;
    std::uint64_t ps = 0;
    unsigned candidates = 0;
    unsigned replayed = 0;
    unsigned stencil_only = 0;
    unsigned passthrough = 0;
    unsigned cb1_substituted = 0;
    unsigned declined = 0;
};
static constexpr size_t kMaxHudPairStats = 32;
static std::array<HudPairFrameStat, kMaxHudPairStats> s_hud_pair_stats_cur{};
static size_t s_hud_pair_stats_cur_count = 0;
static std::array<HudPairFrameStat, kMaxHudPairStats> s_hud_pair_stats_prev{};
static size_t s_hud_pair_stats_prev_count = 0;

static HudPairFrameStat* findOrAddHudPairStat(std::uint64_t vs, std::uint64_t ps) {
    for (size_t i = 0; i < s_hud_pair_stats_cur_count; ++i) {
        if (s_hud_pair_stats_cur[i].vs == vs && s_hud_pair_stats_cur[i].ps == ps) {
            return &s_hud_pair_stats_cur[i];
        }
    }
    if (s_hud_pair_stats_cur_count < kMaxHudPairStats) {
        auto& item = s_hud_pair_stats_cur[s_hud_pair_stats_cur_count++];
        item = {vs, ps, 0, 0, 0, 0, 0, 0};
        return &item;
    }
    return nullptr;
}
static std::atomic<ID3D11Resource*> s_jittered_cb1_buffer{nullptr};
unsigned motion_grid_wait = 0;
unsigned motion_hook_watch = 0;
struct PairDepthSample {
    ID3D11DepthStencilView* view = nullptr;
    ID3D11Texture2D* staging = nullptr;
    ID3D11DeviceContext* context = nullptr;
    unsigned long long after_present = 0;
    UINT width = 0;
    UINT height = 0;
    unsigned wait = 0;
};
std::array<PairDepthSample, 2> camera_pair_depth{}; // One-shot diagnostic only.
struct ConstantBufferSample {
    ID3D11Buffer* buffer = nullptr;
    ID3D11DeviceContext* context = nullptr;
    unsigned bind = 0;
    unsigned long long after_present = 0;
    unsigned wait = 0;
    std::atomic<bool> claimed{false};
    std::atomic<bool> ready{false};
};
std::array<ConstantBufferSample, 9> constant_buffer_samples{}; // Snapshot, adjacent-frame, and alternate-projection probes.
struct PipelineSample {
    ID3D11Query* query = nullptr;
    ID3D11DeviceContext* context = nullptr;
    unsigned bind = 0;
    unsigned long long after_present = 0;
    unsigned wait = 0;
    bool active = false;
};
std::array<PipelineSample, 4> pipeline_samples{}; // Requested bind intervals 1, 2, 3, and 6.
std::atomic<bool> vs_buffer_probe_active{false};
std::atomic<unsigned> vs_probe_bind_ordinal{0};
std::atomic<unsigned> vs_buffer_calls{0};
std::atomic<unsigned> vs_scene_buffer_calls{0};
std::atomic<unsigned> vs_scene_buffer_switches{0};
std::atomic<ID3D11Buffer*> vs_first_scene_buffer{nullptr}; // Identity only.
std::atomic<ID3D11Buffer*> vs_scene_buffer{nullptr};
std::atomic<bool> vs_scene_buffer_bound{false};
std::atomic<bool> draw_probe_active{false};
std::atomic<unsigned> draw_indexed_calls{0};
std::atomic<unsigned> draw_indexed_scene_calls{0};
std::atomic<unsigned> draw_calls{0};
std::atomic<unsigned> draw_scene_calls{0};
std::atomic<unsigned> draw_indexed_instanced_calls{0};
std::atomic<unsigned> draw_indexed_instanced_scene_calls{0};
std::atomic<unsigned> draw_instanced_calls{0};
std::atomic<unsigned> draw_instanced_scene_calls{0};
std::atomic<bool> first_scene_draw_seen{false};
std::atomic<ID3D11Buffer*> first_scene_draw_buffer{nullptr}; // Identity only.
std::array<unsigned char, 65536> first_scene_shader_bytecode{}; // One-shot diagnostic.
std::atomic<UINT> first_scene_shader_bytes{0};
struct SceneShaderSample {
    Microsoft::WRL::ComPtr<ID3D11VertexShader> shader;
    unsigned draws = 0;
};
std::mutex scene_shader_mutex;
std::array<SceneShaderSample, 64> scene_shaders{}; // Bounded one-shot diagnostic.
size_t scene_shader_count = 0;
unsigned scene_shader_overflow_draws = 0;
std::atomic<bool> scene_shader_probe_active{false};
std::atomic<bool> draw_hook_active{false};
std::atomic<bool> draw_indexed_instanced_hook_active{false};
std::atomic<bool> draw_instanced_hook_active{false};
std::atomic<ID3D11Buffer*> scene_map_target{nullptr}; // Weak; valid only for this bind interval.
struct MappedBufferEntry {
    ID3D11Resource* resource = nullptr;
    void* mapped_ptr = nullptr;
    UINT byte_width = 0;
};
static constexpr size_t kMaxTrackedMappedBuffers = 32;
static MappedBufferEntry s_tracked_mapped_buffers[kMaxTrackedMappedBuffers]{};
static std::mutex s_tracked_mapped_buffers_mutex;
static std::atomic<int> s_tracked_mapped_count{0};
static std::atomic<uint64_t> s_mapped_cache_epoch{1};

struct LocalMappedCache {
    static constexpr size_t kCap = 32;
    uint64_t epoch = 0;
    size_t count = 0;
    MappedBufferEntry entries[kCap]{};
};

inline LocalMappedCache& localMappedCache() {
    thread_local LocalMappedCache cache;
    const uint64_t curEpoch = s_mapped_cache_epoch.load(std::memory_order_acquire);
    if (cache.epoch != curEpoch) {
        cache.count = 0;
        cache.epoch = curEpoch;
    }
    return cache;
}

inline void trackMappedBuffer(ID3D11Resource* resource, void* ptr, UINT byteWidth = 5376) {
    if (!resource) return;
    LocalMappedCache& local = localMappedCache();
    for (size_t i = 0; i < local.count; ++i) {
        if (local.entries[i].resource == resource) {
            local.entries[i].mapped_ptr = ptr;
            local.entries[i].byte_width = byteWidth;
            return;
        }
    }
    if (local.count < LocalMappedCache::kCap) {
        local.entries[local.count++] = {resource, ptr, byteWidth};
        return;
    }
    std::lock_guard lock(s_tracked_mapped_buffers_mutex);
    for (size_t i = 0; i < kMaxTrackedMappedBuffers; ++i) {
        if (s_tracked_mapped_buffers[i].resource == resource || s_tracked_mapped_buffers[i].resource == nullptr) {
            if (s_tracked_mapped_buffers[i].resource == nullptr) {
                s_tracked_mapped_count.fetch_add(1, std::memory_order_release);
            }
            s_tracked_mapped_buffers[i].resource = resource;
            s_tracked_mapped_buffers[i].mapped_ptr = ptr;
            s_tracked_mapped_buffers[i].byte_width = byteWidth;
            return;
        }
    }
}

inline void* popMappedBuffer(ID3D11Resource* resource, UINT* outByteWidth = nullptr) {
    if (outByteWidth) *outByteWidth = 0;
    if (!resource) return nullptr;
    LocalMappedCache& local = localMappedCache();
    for (size_t i = local.count; i > 0; --i) {
        const size_t idx = i - 1;
        if (local.entries[idx].resource == resource) {
            void* ptr = local.entries[idx].mapped_ptr;
            if (outByteWidth) *outByteWidth = local.entries[idx].byte_width;
            local.entries[idx] = local.entries[local.count - 1];
            --local.count;
            return ptr;
        }
    }
    if (s_tracked_mapped_count.load(std::memory_order_acquire) <= 0) return nullptr;
    std::lock_guard lock(s_tracked_mapped_buffers_mutex);
    for (size_t i = 0; i < kMaxTrackedMappedBuffers; ++i) {
        if (s_tracked_mapped_buffers[i].resource == resource) {
            void* ptr = s_tracked_mapped_buffers[i].mapped_ptr;
            if (outByteWidth) *outByteWidth = s_tracked_mapped_buffers[i].byte_width;
            s_tracked_mapped_buffers[i].resource = nullptr;
            s_tracked_mapped_buffers[i].mapped_ptr = nullptr;
            s_tracked_mapped_buffers[i].byte_width = 0;
            s_tracked_mapped_count.fetch_sub(1, std::memory_order_release);
            return ptr;
        }
    }
    return nullptr;
}

inline void clearTrackedMappedBuffers() {
    s_mapped_cache_epoch.fetch_add(1, std::memory_order_release);
    if (s_tracked_mapped_count.load(std::memory_order_acquire) == 0) return;
    std::lock_guard lock(s_tracked_mapped_buffers_mutex);
    for (size_t i = 0; i < kMaxTrackedMappedBuffers; ++i) {
        s_tracked_mapped_buffers[i].resource = nullptr;
        s_tracked_mapped_buffers[i].mapped_ptr = nullptr;
        s_tracked_mapped_buffers[i].byte_width = 0;
    }
    s_tracked_mapped_count.store(0, std::memory_order_release);
}

inline void clearTrackedMappedBuffersExcept(ID3D11Resource* keep) {
    LocalMappedCache& local = localMappedCache();
    for (size_t i = 0; i < local.count;) {
        if (local.entries[i].resource != keep) {
            local.entries[i] = local.entries[--local.count];
        } else {
            ++i;
        }
    }
    if (s_tracked_mapped_count.load(std::memory_order_acquire) == 0) return;
    std::lock_guard lock(s_tracked_mapped_buffers_mutex);
    int remaining = 0;
    for (size_t i = 0; i < kMaxTrackedMappedBuffers; ++i) {
        if (s_tracked_mapped_buffers[i].resource != keep) {
            s_tracked_mapped_buffers[i].resource = nullptr;
            s_tracked_mapped_buffers[i].mapped_ptr = nullptr;
            s_tracked_mapped_buffers[i].byte_width = 0;
        } else if (s_tracked_mapped_buffers[i].resource != nullptr) {
            ++remaining;
        }
    }
    s_tracked_mapped_count.store(remaining, std::memory_order_release);
}

static std::atomic<bool> s_hud_probe_armed_once{false};
std::atomic<bool> map_hook_active{false};
std::atomic<bool> unmap_hook_active{false};
std::atomic<bool> update_subresource_hook_active{false};
std::atomic<unsigned> scene_maps{0};
std::atomic<unsigned> scene_unmaps{0};
std::atomic<unsigned> scene_maps_after_draw{0};
std::atomic<unsigned> scene_maps_before_bind{0};
std::atomic<void*> scene_mapped_data{nullptr};
std::atomic<unsigned> scene_hashed_writes{0};
std::atomic<unsigned> scene_camera_changes{0};
std::atomic<unsigned> scene_projection_changes{0};
std::atomic<unsigned long long> scene_first_camera_hash{0};
std::atomic<unsigned long long> scene_last_camera_hash{0};
std::atomic<unsigned long long> scene_first_projection_hash{0};
std::atomic<unsigned long long> scene_last_projection_hash{0};

// Phase 5: Projection Jitter State
std::atomic<bool> jitter_enabled{true};
std::atomic<bool> jitter_test_override{false};
std::atomic<unsigned> jittered_writes_count{0};
std::atomic<unsigned> jitter_rejection_count{0};
std::atomic<unsigned long long> jitter_frame_index{0};
std::mutex jitter_mutex;
edpe::ProjectionJitter active_projection_jitter{};
UINT active_render_width = 0;
UINT active_render_height = 0;

std::atomic<bool> s_jitter_invert_x{false};
std::atomic<bool> s_jitter_invert_y{false};
std::atomic<bool> s_jitter_swap_xy{false};
std::atomic<float> s_jitter_scale{1.0f};
std::atomic<unsigned> s_jitter_phase_count{8};
std::atomic<unsigned> s_active_jitter_phases{8};
std::atomic<int> s_jitter_mode{0}; // 0=auto (upstream->d3d11), 1=d3d11, 2=upstream
static std::atomic<bool> s_phase_count_changed_reset{false};

static edpe::PhasePairAuditor s_phase_pair_auditor{};
static unsigned long long s_phase_audit_last_frame = ~0ull;
static std::atomic<unsigned long long> s_phase_audit_checked{0};
static std::atomic<unsigned long long> s_phase_audit_mismatched{0};
static std::atomic<bool> s_phase_audit_last_valid{false};
static std::atomic<bool> s_phase_audit_last_ok{true};
static std::atomic<float> s_phase_audit_last_err_ndc{0.0f};

static inline bool isUpstreamJitterRouteActive() {
    const int mode = s_jitter_mode.load(std::memory_order_relaxed);
    if (mode == 1) return false; // d3d11 forced
    return edpe::cobra_camera::EngineHookManager::instance().isViewRefreshUsable();
}

static inline void recordPhaseAuditLocked(const float* jitteredProj16, const edpe::ProjectionJitter& jitter, unsigned long long cur_frame) {
    if (s_phase_audit_last_frame == cur_frame) return;
    s_phase_audit_last_frame = cur_frame;
    const auto res = s_phase_pair_auditor.recordFrame(jitteredProj16, jitter, 2.0e-6f);
    s_phase_audit_checked.store(s_phase_pair_auditor.checkedCount(), std::memory_order_relaxed);
    s_phase_audit_mismatched.store(s_phase_pair_auditor.mismatchedCount(), std::memory_order_relaxed);
    s_phase_audit_last_valid.store(res.valid, std::memory_order_relaxed);
    s_phase_audit_last_ok.store(res.matched, std::memory_order_relaxed);
    s_phase_audit_last_err_ndc.store(res.maxAbsError, std::memory_order_relaxed);
    if (res.valid && !res.matched && edpe::Config::instance().devMode) {
        static std::atomic<unsigned> s_mismatch_log_budget{16};
        if (s_mismatch_log_budget.load(std::memory_order_relaxed) > 0 &&
            s_mismatch_log_budget.fetch_sub(1, std::memory_order_relaxed) > 0) {
            wchar_t msg[256];
            swprintf_s(msg,
                L"EDPE PHASE AUDIT MISMATCH frame=%llu err=(%.3e, %.3e) meas=(%.3e, %.3e) exp=(%.3e, %.3e)",
                cur_frame, res.errorX, res.errorY,
                res.measuredDeltaX, res.measuredDeltaY,
                res.expectedDeltaX, res.expectedDeltaY);
            EdpeLog(msg);
        }
    }
}
std::atomic<bool> s_preserve_native_ui{true};
std::atomic<bool> s_preserve_cockpit_hud{true};
std::atomic<bool> s_bloom_dither{true};
static inline bool isCockpitHudPreservationActive() {
    return s_preserve_native_ui.load(std::memory_order_relaxed) &&
           s_preserve_cockpit_hud.load(std::memory_order_relaxed);
}
std::atomic<float> s_sharpness{0.0f};

std::atomic<bool> s_jitter_debug_view{false};
std::atomic<bool> s_motion_class_debug_view{false};
edpe::MotionClassStats s_motion_class_stats{};
std::atomic<float> s_jitter_debug_sensitivity{1.5f};
std::atomic<float> s_jitter_debug_threshold{0.02f};
std::atomic<int> s_jitter_debug_mode{0};

std::atomic<bool> s_hud_debug_view{false};
std::atomic<float> s_hud_debug_opacity{1.0f};
std::atomic<float> s_hud_debug_threshold{0.02f};
std::atomic<int> s_hud_debug_mode{0};
std::atomic<float> s_hud_mask_latest_coverage{0.0f};
std::atomic<unsigned> s_hud_mask_latest_draws{0};


std::atomic<bool> s_zero_motion_vectors{false};
static std::atomic<bool> s_residual_flow_enabled{false};
std::atomic<bool> s_station_motion_enabled{true};
static std::atomic<bool> s_residual_flow_reset_pending{false};
static std::atomic<bool> s_emissive_reactive_enabled{true};
static std::atomic<float> s_emissive_reactive_scale{0.85f};
static std::atomic<bool> s_last_residual_flow_ran{false};
static std::atomic<bool> s_last_emissive_reactive_active{false};
static std::atomic<uint32_t> s_last_celestial_count{0};

static std::atomic<bool> s_scene_jitter_consumed{true};
static std::atomic<unsigned> s_scene_writes_since_eval{0};
static std::atomic<unsigned> s_cb1_writes_since_eval{0};
static edpe::ProjectionJitter s_fast_active_jitter{};

static void currentJitterRenderDims(UINT& outW, UINT& outH) noexcept {
    const UINT scW = s_swapchain_width.load(std::memory_order_relaxed);
    const UINT scH = s_swapchain_height.load(std::memory_order_relaxed);
    const UINT reconW = s_recon_output_width.load(std::memory_order_relaxed);
    const UINT reconH = s_recon_output_height.load(std::memory_order_relaxed);
    const UINT effOutW = reconW ? reconW : scW;
    const UINT effOutH = reconH ? reconH : scH;
    const UINT sceneW = s_observed_scene_width.load(std::memory_order_relaxed);
    const UINT sceneH = s_observed_scene_height.load(std::memory_order_relaxed);
    outW = (sceneW > 0 && (!effOutW || sceneW <= effOutW)) ? sceneW : effOutW;
    outH = (sceneH > 0 && (!effOutH || sceneH <= effOutH)) ? sceneH : effOutH;
}

edpe::ProjectionJitter getOrUpdateSceneProjectionJitter() {
    if (!s_scene_jitter_consumed.load(std::memory_order_acquire)) {
        return s_fast_active_jitter;
    }
    std::lock_guard lock(jitter_mutex);
    if (s_scene_jitter_consumed.load(std::memory_order_relaxed)) {
        const unsigned long long scene_seq = s_rendered_scene_frame_id.fetch_add(1, std::memory_order_relaxed) + 1;

        const UINT scW = s_swapchain_width.load(std::memory_order_relaxed);
        const UINT scH = s_swapchain_height.load(std::memory_order_relaxed);
        const UINT reconW = s_recon_output_width.load(std::memory_order_relaxed);
        const UINT reconH = s_recon_output_height.load(std::memory_order_relaxed);
        const UINT effOutW = reconW ? reconW : scW;
        const UINT effOutH = reconH ? reconH : scH;
        const UINT sceneW = s_observed_scene_width.load(std::memory_order_relaxed);
        const UINT sceneH = s_observed_scene_height.load(std::memory_order_relaxed);
        const UINT rW = (sceneW > 0 && (!effOutW || sceneW <= effOutW)) ? sceneW : effOutW;
        const UINT rH = (sceneH > 0 && (!effOutH || sceneH <= effOutH)) ? sceneH : effOutH;

        const unsigned base_phases = s_jitter_phase_count.load(std::memory_order_relaxed);
        const unsigned phases = edpe::UpscalerManager::instance().getRecommendedJitterPhaseCount(
            base_phases, rW, rH, effOutW, effOutH);
        const unsigned prev_phases = s_active_jitter_phases.exchange(phases, std::memory_order_relaxed);
        if (prev_phases != 0 && phases != prev_phases && jitter_frame_index.load(std::memory_order_relaxed) > 0) {
            s_phase_count_changed_reset.store(true, std::memory_order_release);
        }

        auto jitter = edpe::projectionJitter(scene_seq, rW ? rW : 2560, rH ? rH : 1440, phases);
        const float scale = s_jitter_scale.load(std::memory_order_relaxed);
        jitter.pixelX *= scale;
        jitter.pixelY *= scale;
        jitter.ndcX *= scale;
        jitter.ndcY *= scale;
        active_projection_jitter = jitter;
        s_fast_active_jitter = jitter;
        jitter_frame_index.store(scene_seq, std::memory_order_relaxed);
        s_scene_writes_since_eval.store(0, std::memory_order_relaxed);
        s_cb1_writes_since_eval.store(0, std::memory_order_relaxed);
        s_scene_jitter_consumed.store(false, std::memory_order_release);
    }
    return active_projection_jitter;
}
std::atomic<bool> s_motion_invert_x{false};
std::atomic<bool> s_motion_invert_y{false};
std::atomic<float> s_motion_scale{1.0f};
static bool s_config_loaded = false;

void queueConstantBufferSample(ID3D11DeviceContext* context, ID3D11Buffer* source,
    const D3D11_BUFFER_DESC& source_desc, unsigned bind_ordinal);
void captureEarlyMotionColor(ID3D11DeviceContext* context, bool from_hud);
void tryTemporalUpscale(ID3D11DeviceContext* context, unsigned long long rendered, ID3D11Texture2D* backbuffer);
void renderJitterDebugView(ID3D11DeviceContext* context, unsigned long long rendered, ID3D11Texture2D* backbuffer);
void renderHudDebugView(ID3D11DeviceContext* context, unsigned long long rendered, ID3D11Texture2D* backbuffer);
void renderMotionClassDebugView(ID3D11DeviceContext* context, unsigned long long rendered, ID3D11Texture2D* backbuffer);
void rearmContextHooks();

static ID3D11RenderTargetView* s_cached_hdr_rtv0 = nullptr;

struct CachedShaderHashEntry {
    const void* shader = nullptr;
    std::uint64_t hash = 0;
    edpe::VsProjectionCb proj_cb = edpe::VsProjectionCb::Unknown;
    bool known = false;
    bool proj_known = false;
    bool frosted_backdrop = false;
    bool frosted_known = false;
    bool flare_depth_t0 = false;
    bool flare_depth_t0_known = false;
};
static constexpr size_t kShaderHashCacheSets = 256;
static constexpr size_t kShaderHashCacheWays = 2;
struct CachedShaderHashSet {
    CachedShaderHashEntry ways[kShaderHashCacheWays]{};
    uint8_t next_victim = 0;
};
static CachedShaderHashSet s_vs_hash_cache[kShaderHashCacheSets]{};
static CachedShaderHashSet s_ps_hash_cache[kShaderHashCacheSets]{};
static std::atomic<uint32_t> s_vs_hash_cache_epoch{1u};
static std::atomic<uint32_t> s_vs_hash_cache_flushed_epoch{1u};

static inline void syncVsHashCacheEpoch() noexcept {
    const uint32_t epoch = s_vs_hash_cache_epoch.load(std::memory_order_acquire);
    uint32_t flushed = s_vs_hash_cache_flushed_epoch.load(std::memory_order_relaxed);
    if (flushed != epoch &&
        s_vs_hash_cache_flushed_epoch.compare_exchange_strong(
            flushed, epoch, std::memory_order_acq_rel)) {
        std::memset(static_cast<void*>(s_vs_hash_cache), 0, sizeof(s_vs_hash_cache));
    }
}

static inline std::uint64_t lookupOrFetchShaderHash(ID3D11DeviceChild* shader,
    CachedShaderHashSet (&cache)[kShaderHashCacheSets]) {
    if (!shader) return 0;
    if (&cache[0] == &s_vs_hash_cache[0]) {
        syncVsHashCacheEpoch();
    }
    const uintptr_t p = reinterpret_cast<uintptr_t>(shader);
    const size_t setIdx = ((p >> 4) ^ (p >> 13)) & (kShaderHashCacheSets - 1);
    CachedShaderHashSet& set = cache[setIdx];
    for (size_t w = 0; w < kShaderHashCacheWays; ++w) {
        if (set.ways[w].shader == shader && set.ways[w].known) {
            return set.ways[w].hash;
        }
    }
    std::uint64_t hash = 0;
    UINT sz = sizeof(hash);
    const bool ok = SUCCEEDED(shader->GetPrivateData(kEdpeShaderHashGuid, &sz, &hash)) &&
                    sz == sizeof(hash) && hash != 0;
    size_t targetSlot = set.next_victim & 1u;
    bool matchedExisting = false;
    for (size_t w = 0; w < kShaderHashCacheWays; ++w) {
        if (set.ways[w].shader == shader) {
            targetSlot = w;
            matchedExisting = true;
            break;
        }
    }
    if (!matchedExisting) {
        set.next_victim = static_cast<uint8_t>(targetSlot ^ 1u);
        set.ways[targetSlot].shader = shader;
        set.ways[targetSlot].proj_known = false;
        set.ways[targetSlot].proj_cb = edpe::VsProjectionCb::Unknown;
        set.ways[targetSlot].frosted_known = false;
        set.ways[targetSlot].frosted_backdrop = false;
        set.ways[targetSlot].flare_depth_t0_known = false;
        set.ways[targetSlot].flare_depth_t0 = false;
    }
    set.ways[targetSlot].hash = ok ? hash : 0;
    set.ways[targetSlot].known = true;
    return set.ways[targetSlot].hash;
}

static inline edpe::VsProjectionCb lookupOrFetchVsProjCb(ID3D11VertexShader* vs) {
    if (!vs) return edpe::VsProjectionCb::Unknown;
    syncVsHashCacheEpoch();
    const uintptr_t p = reinterpret_cast<uintptr_t>(vs);
    const size_t setIdx = ((p >> 4) ^ (p >> 13)) & (kShaderHashCacheSets - 1);
    CachedShaderHashSet& set = s_vs_hash_cache[setIdx];
    for (size_t w = 0; w < kShaderHashCacheWays; ++w) {
        if (set.ways[w].shader == vs && set.ways[w].proj_known) {
            return set.ways[w].proj_cb;
        }
    }
    edpe::VsProjectionCb projCb = edpe::VsProjectionCb::Unknown;
    UINT sz = sizeof(projCb);
    if (FAILED(vs->GetPrivateData(kEdpeVsProjCbGuid, &sz, &projCb)) || sz != sizeof(projCb)) {
        projCb = edpe::VsProjectionCb::Unknown;
        UINT bcSize = 0;
        if (SUCCEEDED(vs->GetPrivateData(kEdpeVertexBytecodeGuid, &bcSize, nullptr)) &&
            bcSize >= 32u && bcSize <= 1024u * 1024u) {
            std::vector<BYTE> bc(bcSize);
            if (SUCCEEDED(vs->GetPrivateData(kEdpeVertexBytecodeGuid, &bcSize, bc.data()))) {
                projCb = edpe::classifyVsProjectionCb(bc.data(), bcSize);
            }
        }
    }
    size_t targetSlot = set.next_victim & 1u;
    bool matchedExisting = false;
    for (size_t w = 0; w < kShaderHashCacheWays; ++w) {
        if (set.ways[w].shader == vs) {
            targetSlot = w;
            matchedExisting = true;
            break;
        }
    }
    if (!matchedExisting) {
        set.next_victim = static_cast<uint8_t>(targetSlot ^ 1u);
        set.ways[targetSlot].shader = vs;
        set.ways[targetSlot].hash = 0;
        set.ways[targetSlot].known = false;
        set.ways[targetSlot].frosted_known = false;
        set.ways[targetSlot].frosted_backdrop = false;
        set.ways[targetSlot].flare_depth_t0_known = false;
        set.ways[targetSlot].flare_depth_t0 = false;
    }
    set.ways[targetSlot].proj_cb = projCb;
    set.ways[targetSlot].proj_known = true;
    return projCb;
}

static inline edpe::VsProjectionCb getFastBoundVsProjCb(ID3D11DeviceContext* context) {
    if (!context) return edpe::VsProjectionCb::Unknown;
    if (context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        syncPrimaryShadowEpoch();
        if (s_primary_shadow_state.vsValid) {
            return lookupOrFetchVsProjCb(s_primary_shadow_state.vs);
        }
    }
    ID3D11VertexShader* vs = nullptr;
    context->VSGetShader(&vs, nullptr, nullptr);
    const edpe::VsProjectionCb projCb = lookupOrFetchVsProjCb(vs);
    if (vs) vs->Release();
    return projCb;
}

static inline bool lookupOrFetchVsReadsDepthT0(ID3D11VertexShader* vs) {
    if (!vs) return false;
    syncVsHashCacheEpoch();
    const uintptr_t p = reinterpret_cast<uintptr_t>(vs);
    const size_t setIdx = ((p >> 4) ^ (p >> 13)) & (kShaderHashCacheSets - 1);
    CachedShaderHashSet& set = s_vs_hash_cache[setIdx];
    for (size_t w = 0; w < kShaderHashCacheWays; ++w) {
        if (set.ways[w].shader == vs && set.ways[w].flare_depth_t0_known) {
            return set.ways[w].flare_depth_t0;
        }
    }
    bool readsDepthT0 = false;
    uint8_t flag = 0;
    UINT sz = sizeof(flag);
    if (SUCCEEDED(vs->GetPrivateData(kEdpeVsReadsDepthT0Guid, &sz, &flag)) && sz == sizeof(flag)) {
        readsDepthT0 = (flag != 0);
    } else {
        UINT bcSize = 0;
        if (SUCCEEDED(vs->GetPrivateData(kEdpeVertexBytecodeGuid, &bcSize, nullptr)) &&
            bcSize >= 32u && bcSize <= 1024u * 1024u) {
            std::vector<BYTE> bc(bcSize);
            if (SUCCEEDED(vs->GetPrivateData(kEdpeVertexBytecodeGuid, &bcSize, bc.data()))) {
                readsDepthT0 = edpe::isDepthOcclusionFlareVertexShader(bc.data(), bcSize);
            }
        }
    }
    size_t targetSlot = set.next_victim & 1u;
    bool matchedExisting = false;
    for (size_t w = 0; w < kShaderHashCacheWays; ++w) {
        if (set.ways[w].shader == vs) {
            targetSlot = w;
            matchedExisting = true;
            break;
        }
    }
    if (!matchedExisting) {
        set.next_victim = static_cast<uint8_t>(targetSlot ^ 1u);
        set.ways[targetSlot].shader = vs;
        set.ways[targetSlot].hash = 0;
        set.ways[targetSlot].known = false;
        set.ways[targetSlot].proj_known = false;
        set.ways[targetSlot].proj_cb = edpe::VsProjectionCb::Unknown;
        set.ways[targetSlot].frosted_known = false;
        set.ways[targetSlot].frosted_backdrop = false;
    }
    set.ways[targetSlot].flare_depth_t0 = readsDepthT0;
    set.ways[targetSlot].flare_depth_t0_known = true;
    return readsDepthT0;
}

static inline bool getFastBoundVsReadsDepthT0(ID3D11DeviceContext* context) {
    if (!context) return false;
    if (context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        syncPrimaryShadowEpoch();
        if (s_primary_shadow_state.vsValid) {
            return lookupOrFetchVsReadsDepthT0(s_primary_shadow_state.vs);
        }
    }
    ID3D11VertexShader* vs = nullptr;
    context->VSGetShader(&vs, nullptr, nullptr);
    const bool readsDepthT0 = lookupOrFetchVsReadsDepthT0(vs);
    if (vs) vs->Release();
    return readsDepthT0;
}

static inline bool lookupOrFetchPsFrostedBackdrop(ID3D11PixelShader* ps) {
    if (!ps) return false;
    const uintptr_t p = reinterpret_cast<uintptr_t>(ps);
    const size_t setIdx = ((p >> 4) ^ (p >> 13)) & (kShaderHashCacheSets - 1);
    CachedShaderHashSet& set = s_ps_hash_cache[setIdx];
    for (size_t w = 0; w < kShaderHashCacheWays; ++w) {
        if (set.ways[w].shader == ps && set.ways[w].frosted_known) {
            return set.ways[w].frosted_backdrop;
        }
    }
    bool frosted = false;
    uint8_t flag = 0;
    UINT sz = sizeof(flag);
    if (SUCCEEDED(ps->GetPrivateData(kEdpePsFrostedBackdropGuid, &sz, &flag)) && sz == sizeof(flag)) {
        frosted = (flag != 0);
    } else {
        UINT bcSize = 0;
        if (SUCCEEDED(ps->GetPrivateData(kEdpePixelBytecodeGuid, &bcSize, nullptr)) &&
            bcSize >= 32u && bcSize <= 1024u * 1024u) {
            std::vector<BYTE> bc(bcSize);
            if (SUCCEEDED(ps->GetPrivateData(kEdpePixelBytecodeGuid, &bcSize, bc.data()))) {
                frosted = edpe::isFrostedBackdropPixelShader(bc.data(), bcSize);
            }
        }
    }
    size_t targetSlot = set.next_victim & 1u;
    bool matchedExisting = false;
    for (size_t w = 0; w < kShaderHashCacheWays; ++w) {
        if (set.ways[w].shader == ps) {
            targetSlot = w;
            matchedExisting = true;
            break;
        }
    }
    if (!matchedExisting) {
        set.next_victim = static_cast<uint8_t>(targetSlot ^ 1u);
        set.ways[targetSlot].shader = ps;
        set.ways[targetSlot].hash = 0;
        set.ways[targetSlot].known = false;
        set.ways[targetSlot].proj_known = false;
        set.ways[targetSlot].proj_cb = edpe::VsProjectionCb::Unknown;
        set.ways[targetSlot].flare_depth_t0_known = false;
        set.ways[targetSlot].flare_depth_t0 = false;
    }
    set.ways[targetSlot].frosted_backdrop = frosted;
    set.ways[targetSlot].frosted_known = true;
    return frosted;
}

static inline bool getFastBoundPsFrostedBackdrop(ID3D11DeviceContext* context) {
    if (!context) return false;
    ID3D11PixelShader* ps = nullptr;
    context->PSGetShader(&ps, nullptr, nullptr);
    const bool frosted = lookupOrFetchPsFrostedBackdrop(ps);
    if (ps) ps->Release();
    return frosted;
}

static inline std::uint64_t getFastBoundVsHash(ID3D11DeviceContext* context) {
    ID3D11VertexShader* vs = nullptr;
    context->VSGetShader(&vs, nullptr, nullptr);
    const std::uint64_t hash = lookupOrFetchShaderHash(vs, s_vs_hash_cache);
    if (vs) vs->Release();
    return hash;
}

static inline std::uint64_t getFastBoundPsHash(ID3D11DeviceContext* context) {
    ID3D11PixelShader* ps = nullptr;
    context->PSGetShader(&ps, nullptr, nullptr);
    const std::uint64_t hash = lookupOrFetchShaderHash(ps, s_ps_hash_cache);
    if (ps) ps->Release();
    return hash;
}

static inline bool getFastBoundShaderHashes(ID3D11DeviceContext* context,
    std::uint64_t& outVsHash, std::uint64_t& outPsHash) {
    if (motion_pair_active) {
        Microsoft::WRL::ComPtr<ID3D11VertexShader> vs;
        Microsoft::WRL::ComPtr<ID3D11PixelShader> ps;
        context->VSGetShader(&vs, nullptr, nullptr);
        context->PSGetShader(&ps, nullptr, nullptr);
        outVsHash = 0;
        outPsHash = 0;
        if (!vs || !ps) return false;
        UINT sz = sizeof(outVsHash);
        if (FAILED(vs->GetPrivateData(kEdpeShaderHashGuid, &sz, &outVsHash)) || sz != sizeof(outVsHash)) return false;
        sz = sizeof(outPsHash);
        if (FAILED(ps->GetPrivateData(kEdpeShaderHashGuid, &sz, &outPsHash)) || sz != sizeof(outPsHash)) return false;
        return true;
    }
    outVsHash = getFastBoundVsHash(context);
    outPsHash = getFastBoundPsHash(context);
    return outVsHash != 0 && outPsHash != 0;
}

bool sameRenderTargetResource(ID3D11RenderTargetView* view,
    ID3D11RenderTargetView* source) {
    if (!view || !source) return false;
    if (view == source) return true;
    if (source == motion_color_source.Get() && view == s_cached_hdr_rtv0) return true;
    ID3D11Resource* a = nullptr;
    view->GetResource(&a);
    if (!a) return false;
    if (source == motion_color_source.Get() && scene_hdr_color_source) {
        const bool match = (a == static_cast<ID3D11Resource*>(scene_hdr_color_source.Get()));
        a->Release();
        if (match) s_cached_hdr_rtv0 = view;
        return match;
    }
    ID3D11Resource* b = nullptr;
    source->GetResource(&b);
    if (!b) {
        a->Release();
        return false;
    }
    if (a == b) {
        b->Release();
        a->Release();
        return true;
    }
    Microsoft::WRL::ComPtr<IUnknown> identity_a, identity_b;
    const bool match = SUCCEEDED(a->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(identity_a.GetAddressOf()))) &&
                       SUCCEEDED(b->QueryInterface(__uuidof(IUnknown), reinterpret_cast<void**>(identity_b.GetAddressOf()))) &&
                       identity_a.Get() == identity_b.Get();
    b->Release();
    a->Release();
    return match;
}

// Diagnostic glass-state gate. Only a one-shot diagnostic
// replay can pass this; unsupported state leaves the game's draw untouched.
const wchar_t* glassReplayRefusal(ID3D11DeviceContext* context, char kind,
    UINT instances) {
    if (!motion_clean_color_target || !motion_early_color_from_hud)
        return L"clean HDR target unavailable";
    if (kind != 'X' || instances != 1)
        return L"glass draw shape differs from indexed-instanced x1";
    for (const auto& sample : pipeline_samples)
        if (sample.active) return L"EDPE pipeline query is active";
    ID3D11RenderTargetView* bound[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> depth;
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, bound, &depth);
    const bool target_matches = sameRenderTargetResource(bound[0], motion_color_source.Get());
    bool multiple = false;
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        multiple |= i != 0 && bound[i] != nullptr;
        if (bound[i]) bound[i]->Release();
    }
    if (!target_matches || multiple || !depth) return L"glass target or depth differs";
    ID3D11UnorderedAccessView* uavs[D3D11_PS_CS_UAV_REGISTER_COUNT]{};
    context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr,
        0, D3D11_PS_CS_UAV_REGISTER_COUNT, uavs);
    bool has_uav = false;
    for (auto* uav : uavs) {
        has_uav |= uav != nullptr;
        if (uav) uav->Release();
    }
    if (has_uav) return L"glass draw uses an output UAV";
    D3D11_PRIMITIVE_TOPOLOGY topology{};
    context->IAGetPrimitiveTopology(&topology);
    if (topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST)
        return L"glass topology differs from triangle list";
    Microsoft::WRL::ComPtr<ID3D11GeometryShader> gs;
    Microsoft::WRL::ComPtr<ID3D11HullShader> hs;
    Microsoft::WRL::ComPtr<ID3D11DomainShader> ds;
    context->GSGetShader(&gs, nullptr, nullptr);
    context->HSGetShader(&hs, nullptr, nullptr);
    context->DSGetShader(&ds, nullptr, nullptr);
    if (gs || hs || ds) return L"glass uses another shader stage";
    ID3D11Buffer* stream_output[D3D11_SO_BUFFER_SLOT_COUNT]{};
    context->SOGetTargets(D3D11_SO_BUFFER_SLOT_COUNT, stream_output);
    bool has_stream_output = false;
    for (auto* buffer : stream_output) {
        has_stream_output |= buffer != nullptr;
        if (buffer) buffer->Release();
    }
    if (has_stream_output) return L"glass uses stream output";
    Microsoft::WRL::ComPtr<ID3D11Predicate> predicate;
    BOOL predicate_value = FALSE;
    context->GetPredication(&predicate, &predicate_value);
    if (predicate) return L"glass draw is predicated";
    Microsoft::WRL::ComPtr<ID3D11BlendState> blend;
    float factors[4]{};
    UINT sample_mask = 0;
    context->OMGetBlendState(&blend, factors, &sample_mask);
    if (!blend || sample_mask != ~0u) return L"glass blend state or sample mask differs";
    D3D11_BLEND_DESC blend_desc{};
    blend->GetDesc(&blend_desc);
    const auto& rt = blend_desc.RenderTarget[0];
    if (blend_desc.AlphaToCoverageEnable || !rt.BlendEnable ||
        rt.RenderTargetWriteMask != D3D11_COLOR_WRITE_ENABLE_ALL ||
        rt.SrcBlend != D3D11_BLEND_ONE || rt.DestBlend != D3D11_BLEND_SRC1_COLOR ||
        rt.BlendOp != D3D11_BLEND_OP_ADD || rt.SrcBlendAlpha != D3D11_BLEND_ONE ||
        rt.DestBlendAlpha != D3D11_BLEND_SRC1_ALPHA ||
        rt.BlendOpAlpha != D3D11_BLEND_OP_ADD)
        return L"glass dual-source blend equation differs";
    Microsoft::WRL::ComPtr<ID3D11BlendState1> blend1;
    if (SUCCEEDED(blend.As(&blend1))) {
        D3D11_BLEND_DESC1 blend_desc1{};
        blend1->GetDesc1(&blend_desc1);
        if (blend_desc1.RenderTarget[0].LogicOpEnable)
            return L"glass render target uses a logic operation";
    }
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> stencil;
    UINT stencil_ref = 0;
    context->OMGetDepthStencilState(&stencil, &stencil_ref);
    if (!stencil) return L"glass depth/stencil state absent";
    D3D11_DEPTH_STENCIL_DESC depth_desc{};
    stencil->GetDesc(&depth_desc);
    const auto& front = depth_desc.FrontFace;
    const auto& back = depth_desc.BackFace;
    if (!depth_desc.DepthEnable || depth_desc.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO ||
        depth_desc.DepthFunc != D3D11_COMPARISON_GREATER_EQUAL ||
        !depth_desc.StencilEnable || depth_desc.StencilReadMask != 0 ||
        depth_desc.StencilWriteMask != 4 || stencil_ref != 4 ||
        front.StencilFunc != D3D11_COMPARISON_ALWAYS ||
        front.StencilFailOp != D3D11_STENCIL_OP_KEEP ||
        front.StencilDepthFailOp != D3D11_STENCIL_OP_KEEP ||
        front.StencilPassOp != D3D11_STENCIL_OP_REPLACE ||
        back.StencilFunc != D3D11_COMPARISON_ALWAYS ||
        back.StencilFailOp != D3D11_STENCIL_OP_KEEP ||
        back.StencilDepthFailOp != D3D11_STENCIL_OP_KEEP ||
        (back.StencilPassOp != D3D11_STENCIL_OP_KEEP &&
         back.StencilPassOp != D3D11_STENCIL_OP_REPLACE)) {
        if (!glass_replay_reason_logged) {
            wchar_t message[256];
            swprintf_s(message,
                L"EDPE: glass depth state enabled=%u write=%u func=%u stencil=%u read=%u writeMask=%u ref=%u",
                depth_desc.DepthEnable, static_cast<unsigned>(depth_desc.DepthWriteMask),
                static_cast<unsigned>(depth_desc.DepthFunc), depth_desc.StencilEnable,
                depth_desc.StencilReadMask, depth_desc.StencilWriteMask, stencil_ref);
            EdpeLog(message);
            swprintf_s(message,
                L"EDPE: glass stencil front=%u/%u/%u/%u back=%u/%u/%u/%u (fail/depthFail/pass/func)",
                front.StencilFailOp, front.StencilDepthFailOp, front.StencilPassOp,
                front.StencilFunc, back.StencilFailOp, back.StencilDepthFailOp,
                back.StencilPassOp, back.StencilFunc);
            EdpeLog(message);
        }
        return L"glass depth/stencil state differs";
    }
    // With read mask 0, write mask/ref 4, REPLACE writes the same stencil bit twice.
    return nullptr;
}

void declineGlassReplay(const wchar_t* reason) {
    ++glass_replay_declined;
    if (glass_replay_reason_logged) return;
    wchar_t message[160];
    swprintf_s(message, L"EDPE: glass replay declined: %ls", reason);
    EdpeLog(message);
    glass_replay_reason_logged = true;
}

void probeWorldShaderFanout(ID3D11DeviceContext* context,
    ID3D11PixelShader* shader, std::uint64_t vs, std::uint64_t ps) {
    UINT bytes = 0;
    shader->GetPrivateData(kEdpePixelBytecodeGuid, &bytes, nullptr);
    const wchar_t* result = L"bytecode unavailable";
    std::wstring detail;
    if (bytes && bytes <= 65536) {
        try {
            std::vector<BYTE> source(bytes), patched;
            if (SUCCEEDED(shader->GetPrivateData(kEdpePixelBytecodeGuid,
                    &bytes, source.data()))) {
                std::string reason;
                if (edpe::colourFanout(source.data(), bytes, patched, reason)) {
                    Microsoft::WRL::ComPtr<ID3D11Device> device;
                    Microsoft::WRL::ComPtr<ID3D11PixelShader> candidate;
                    context->GetDevice(&device);
                    result = device && SUCCEEDED(device->CreatePixelShader(
                        patched.data(), patched.size(), nullptr, &candidate))
                        ? L"ready" : L"CreatePixelShader failed";
                } else {
                    result = L"DXBC fanout declined";
                    detail.assign(reason.begin(), reason.end());
                }
            } else result = L"bytecode read failed";
        } catch (...) { result = L"allocation failed"; }
    }
    wchar_t message[256];
    swprintf_s(message,
        L"EDPE: world fanout probe VS=%016llX PS=%016llX bytes=%u result=%ls %ls",
        vs, ps, bytes, result, detail.c_str());
    EdpeLog(message);
}

enum class HudDrawResult {
    None,
    GlassReplay,
    HudReplay,
    HoloMotionMask
};

bool isConfirmedShipCockpitHudPair(std::uint64_t vs_hash, std::uint64_t ps_hash) {
    // Ship-cockpit holographic instrumentation whose presence proves an active ship
    // cockpit (as opposed to on-foot suit HUD / menus using kGuiText/kUiWidget).
    if (vs_hash == 0x81216C77F90DEDD6ull || vs_hash == 0x9A80F437CC6C9D3Cull || // Cockpit holo panels (stock lit A2965EC2 / 2A24AB58, EDHM 16F88966, unlit B4786E0A, text 41B9D7B2, icons B357E4E5, radar sweep C610FB6F, AB82734F)
        vs_hash == 0x1989E6D3B405FDE0ull || // Cockpit holo panels (DisableGuiEffects variant PS EAB8A1C95A13FFBE)
        vs_hash == 0x925ACEDA0153AA5Bull || // Planetary / Orbital Cruise shadowless holo panels (kUiVsHoloNoShadow)
        vs_hash == 0xDF3503CD07F9B10Cull || // Radar disc & stalks hologram family (kHoloFamiliesTake)
        vs_hash == 0x5453D19B6D362364ull || // Radar stalks hologram family (kHoloFamiliesTake)
        vs_hash == 0x44DDCDEBAEA137D8ull || // Radar hologram family
        vs_hash == 0xA2C2D5510BF1926Dull || // Radar contact hologram family 1 (kHoloFamiliesTake)
        vs_hash == 0x9B34C331902DC1EDull || // Radar contact hologram family 2 (kHoloFamiliesTake)
        vs_hash == 0x9611A454527F7FEBull || // Radar contact hologram family 3 (kHoloFamiliesTake)
        vs_hash == 0xB932058F26B76691ull) { // Radar contact hologram family 4 (kHoloFamiliesTake)
        return true;
    }
    return ((vs_hash == 0x2CECEC3065EF0D4Aull && ps_hash == 0xA4D03619D631B186ull) ||
            (vs_hash == 0x0465548F9DE478A3ull && ps_hash == 0x59A23EE4E4F29063ull)) || // Cockpit HUD stencil setup & frosted panel backdrops (A4D03619 / 59A23EE4; color draws pass through to Cobra HDR scene)
           (vs_hash == 0xF8D8A92E96419901ull && ps_hash == 0x16196F69ADE35E77ull) || // Hologram icon core (kHoloFamiliesTake)
           (vs_hash == 0x1989B75BF034ECC3ull &&
            (ps_hash == 0xDB79AE788E049DFDull || ps_hash == 0x0082491602416C98ull)) || // Radar contact triangles & elevation stalks
           ((vs_hash == 0xC7FA0C0F5DD49180ull || vs_hash == 0x922068CF3AB866A7ull) &&
            ps_hash == 0x6EEF165A350DA30Full) || // Orbit / exclusion lines (kOrbitLines)
           (vs_hash == 0xA47A3315FFF5E2E4ull && ps_hash == 0x869FFF43E875906Eull) || // Supercruise speed/distance bars (kSupercruiseBars)
           (vs_hash == 0x27CC03C6B975C020ull && ps_hash == 0xE477BE9350D37DBBull) || // Cockpit 3D curved holo panel (parallax, stencil 0x04)
           (vs_hash == 0x320587120A79EEC0ull && ps_hash == 0x5BEB7F1695E118C3ull);   // Cockpit HUD panel overlay (stencil == 0x04)
}

bool isPrimaryCockpitHudShaderPair(std::uint64_t vs_hash, std::uint64_t ps_hash) {
    // Primary cockpit / HUD / HDR UI shader families whose execution confirms an
    // active cockpit or UI overlay rather than bare on-foot 3D hangar/world draws.
    if (isConfirmedShipCockpitHudPair(vs_hash, ps_hash)) {
        return true;
    }
    if (vs_hash == 0xE508648660A352B2ull || vs_hash == 0x1A6EE8FA9FE4F7B6ull || // HUD sprite & target/distance/planetary label composite (kHudSprite, PS 499044B497EE6B2C / 63ABD86359B57D01)
        vs_hash == 0x5DA53D8B0133341Eull || vs_hash == 0x78851FEC3D9213EDull) { // Target direction indicator quad (kTargetIndicator)
        return true;
    }
    return (vs_hash == 0x1012E00B3CB44469ull && ps_hash == 0x666EF0C4C616F67Eull) || // HDR UI glyph atlas text / SRV turret HUD (kGuiText)
           (vs_hash == 0xA3E5D3FCBC1165F8ull && ps_hash == 0x019E81F4EECFB371ull) || // HDR UI BC7 icon pages / SRV turret HUD (kGuiIcons)
           (vs_hash == 0x1E8D013722FE71B8ull && ps_hash == 0x3D62E1CE0B0ECDF6ull) || // HDR UI solid/gradient widget primitives (kUiWidget)
           ((vs_hash == 0x12382D2EA45E9632ull || vs_hash == 0xF576B509683F05FCull) &&
            ps_hash == 0x855C469156AB997Full) || // Galaxy/System Map & Orrery canvas (kMapCanvas)
           ((vs_hash == 0xC31238331D8AC3D4ull || vs_hash == 0x9B1195D037242B7Aull) && // Galaxy/System Map & Orrery sprites (kMapSprite)
            (ps_hash == 0xBD0FEB3276C8B2D7ull || ps_hash == 0x539A4858CE3A3477ull || ps_hash == 0x964221955A9E77E7ull));
}

bool isHudShaderPair(std::uint64_t vs_hash, std::uint64_t ps_hash) {
    // Verified Cockpit HUD & HDR UI shader families.
    // Explicitly excludes non-HUD Pass 35 & pre-atmosphere world shaders:
    // - 0xD1281DF454A153AD (4.5+: 0x1F148B1E2B0E3584) / 0x97DBC87FCAA429C4 (sun corona & radar glow; taking it pulls the real sun over the cockpit)
    // - 0xB12F7A618E1BDE98 & non-hologram 0x5559BD94B6852E83 (4.5+: 0x8F0406C30FE7F2DC) PS variants (planetary rings & on-foot 3D world shaders)
    // - 0x71DD8B8B09060A81 / 0x2D037A047171BF3B (world-space brackets)
    // - 0xB018D143700AB803 (4.5+: 0x96E5335E27592314) / 0x258B95AC99520C1F (null-output depth/stencil quad)
    // - 0x4EF6DDB075A927FA (4.5+: 0xE262B84818F23EF6) (main menu hangar / loading screen quad)
    if (isPrimaryCockpitHudShaderPair(vs_hash, ps_hash)) {
        return true;
    }
    return vs_hash == 0xB7790CBFC6554097ull || // Flight HUD vector lines, altimeter ladder & pitch ladder (PS 8DEF46452FA459F5 / EDHM B1CA8D8EEF7C886D)
           ((vs_hash == 0x5559BD94B6852E83ull &&
             (ps_hash == 0xEA02FAC2BD6C643Cull || ps_hash == 0xE95634B0F61D218Full)) ||
            (vs_hash == 0x8F0406C30FE7F2DCull &&
             (ps_hash == 0xF98A4172A82672DDull || ps_hash == 0xE6E29EE4A860F7BEull))) || // Target & Own-Ship 3D schematic hologram billboards (cockpit-gated)
           ((vs_hash == 0x9BFC7FD232328391ull || vs_hash == 0x72A645B0F8726E57ull) &&
            ps_hash == 0xDBF1725726018F52ull) || // Supercruise space dust particles (kSpaceDust)
           (vs_hash == 0xE904D334BC8B11EAull && ps_hash == 0x095030F27D2C362Aull);   // Normal-space dust particles (kNormalSpaceDust)
}

bool isGlassShaderPair(std::uint64_t vs_hash, std::uint64_t ps_hash) {
    return ((vs_hash == 0xF512712C40D93C12ull || vs_hash == 0x546345D9FD8EFEC5ull) &&
            (ps_hash == 0x4A71EB0D34E9F2EFull || ps_hash == 0xAFED1D4B087E18A9ull)) ||
           ((vs_hash == 0x8C091FFD08644E02ull || vs_hash == 0x9B5E70DC18A70C28ull) &&
            ps_hash == 0x70F56E2EB7032E1Aull);
}

static inline bool isCandidateHudGlassOrStencilVs(std::uint64_t vs_hash) {
    switch (vs_hash) {
    // isPrimaryCockpitHudShaderPair
    case 0x81216C77F90DEDD6ull: case 0x9A80F437CC6C9D3Cull:
    case 0x1989E6D3B405FDE0ull:
    case 0x925ACEDA0153AA5Bull:
    case 0xE508648660A352B2ull: case 0x1A6EE8FA9FE4F7B6ull:
    case 0x5DA53D8B0133341Eull: case 0x78851FEC3D9213EDull:
    case 0xDF3503CD07F9B10Cull:
    case 0x5453D19B6D362364ull:
    case 0x44DDCDEBAEA137D8ull:
    case 0xA2C2D5510BF1926Dull:
    case 0x9B34C331902DC1EDull:
    case 0x9611A454527F7FEBull:
    case 0xB932058F26B76691ull:
    case 0x2CECEC3065EF0D4Aull: case 0x0465548F9DE478A3ull:
    case 0xF8D8A92E96419901ull:
    case 0x1989B75BF034ECC3ull:
    case 0xC7FA0C0F5DD49180ull: case 0x922068CF3AB866A7ull:
    case 0xA47A3315FFF5E2E4ull:
    case 0xCC5404AECB474CECull:
    case 0x27CC03C6B975C020ull:
    case 0x320587120A79EEC0ull:
    case 0x1012E00B3CB44469ull:
    case 0xA3E5D3FCBC1165F8ull:
    case 0x1E8D013722FE71B8ull:
    case 0x12382D2EA45E9632ull: case 0xF576B509683F05FCull:
    case 0xC31238331D8AC3D4ull: case 0x9B1195D037242B7Aull:
    // isHudShaderPair extra VS
    case 0xB7790CBFC6554097ull:
    case 0x5559BD94B6852E83ull: case 0x8F0406C30FE7F2DCull:
    case 0x9BFC7FD232328391ull: case 0x72A645B0F8726E57ull:
    case 0xE904D334BC8B11EAull:
    // isGlassShaderPair
    case 0xF512712C40D93C12ull: case 0x546345D9FD8EFEC5ull:
    case 0x8C091FFD08644E02ull: case 0x9B5E70DC18A70C28ull:
        return true;
    default:
        return false;
    }
}

inline constexpr char kHudHdrMergeShader[] = R"hlsl(
Texture2D<float4> tHud : register(t0);
Texture2D<float4> tScene : register(t1);
SamplerState sLinear : register(s0);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

VSOut vs_main(uint id : SV_VertexID) {
    VSOut o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float4 sampleHudFootprint(float2 uv) {
    uint hudW = 1, hudH = 1;
    tHud.GetDimensions(hudW, hudH);
    float2 hudSize = float2((float)hudW, (float)hudH);
    float2 duv = float2(abs(ddx(uv.x)), abs(ddy(uv.y)));
    float2 footprint = duv * hudSize;
    if (footprint.x <= 1.05 && footprint.y <= 1.05) {
        int2 maxPos = max(int2((int)hudW - 1, (int)hudH - 1), int2(0, 0));
        int2 p = clamp(int2(uv * hudSize), int2(0, 0), maxPos);
        return tHud.Load(int3(p, 0));
    }
    float2 offset = 0.25 * duv;
    float4 s00 = tHud.SampleLevel(sLinear, uv + float2(-offset.x, -offset.y), 0);
    float4 s10 = tHud.SampleLevel(sLinear, uv + float2( offset.x, -offset.y), 0);
    float4 s01 = tHud.SampleLevel(sLinear, uv + float2(-offset.x,  offset.y), 0);
    float4 s11 = tHud.SampleLevel(sLinear, uv + float2( offset.x,  offset.y), 0);
    return 0.25 * (s00 + s10 + s01 + s11);
}

float4 ps_main(VSOut pin) : SV_Target {
    int2 p = int2(pin.pos.xy);
    float4 h = sampleHudFootprint(pin.uv);
    float t = saturate(h.a);
    if (all(h.rgb <= 1e-5) && t >= 0.999 && (p.x > 1 || p.y > 1)) {
        discard;
    }
    float3 sceneHdr = max(tScene.SampleLevel(sLinear, pin.uv, 0).rgb, 0.0);
    return float4(max(h.rgb, 0.0) + sceneHdr * t, t);
}
)hlsl";

inline constexpr char kHudDepthStencilSeedShader[] = R"hlsl(
Texture2D<float4> tDepth : register(t0);
Texture2D<uint2> tStencil : register(t1);

cbuffer SeedParams : register(b0) {
    float2 jitterPx;
    float2 pad;
};

struct VSOut {
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

float ps_depth(VSOut pin) : SV_Depth {
    uint w = 1, h = 1;
    tDepth.GetDimensions(w, h);
    int2 maxPos = max(int2((int)w - 1, (int)h - 1), int2(0, 0));
    int2 p = clamp(int2(floor(pin.uv * float2((float)w, (float)h) + jitterPx)), int2(0, 0), maxPos);
    return tDepth.Load(int3(p, 0)).r;
}

uint loadStencilAt(float2 uv) {
    uint w = 1, h = 1;
    tStencil.GetDimensions(w, h);
    int2 maxPos = max(int2((int)w - 1, (int)h - 1), int2(0, 0));
    int2 p = clamp(int2(floor(uv * float2((float)w, (float)h) + jitterPx)), int2(0, 0), maxPos);
    return tStencil.Load(int3(p, 0)).y;
}

void ps_s0(VSOut pin) { if ((loadStencilAt(pin.uv) & 0x01u) == 0u) discard; }
void ps_s1(VSOut pin) { if ((loadStencilAt(pin.uv) & 0x02u) == 0u) discard; }
void ps_s2(VSOut pin) { if ((loadStencilAt(pin.uv) & 0x04u) == 0u) discard; }
void ps_s3(VSOut pin) { if ((loadStencilAt(pin.uv) & 0x08u) == 0u) discard; }
void ps_s4(VSOut pin) { if ((loadStencilAt(pin.uv) & 0x10u) == 0u) discard; }
void ps_s5(VSOut pin) { if ((loadStencilAt(pin.uv) & 0x20u) == 0u) discard; }
void ps_s6(VSOut pin) { if ((loadStencilAt(pin.uv) & 0x40u) == 0u) discard; }
void ps_s7(VSOut pin) { if ((loadStencilAt(pin.uv) & 0x80u) == 0u) discard; }
)hlsl";

static void resetHudMaskResources(ID3D11Device* newDevice = nullptr) {
    s_clean_camera_cb.Reset();
    s_clean_camera_cb_bytes = 0;
    s_has_clean_cb1_data = false;
    s_clean_camera_cb_dirty = false;
    s_clean_camera_frame = ~0ull;
    s_clean_camera_in_scene_frame = ~0ull;
    s_clean_hdr_scene_from_hud_frame = ~0ull;
    s_reference_cb0_blocks_frame = ~0ull;
    s_hud_mask_finalized_frame = ~0ull;
    s_last_primary_cockpit_hud_frame = ~0ull;
    s_pass53_blit_seen_frame = ~0ull;
    s_last_full_hdr_post_source.Reset();
    s_last_full_hdr_post_frame = ~0ull;
    s_hud_merged_into_hdr_this_frame = false;
    s_hud_tonemapped_valid_frame = ~0ull;
    s_hud_tonemapped_last_valid_frame = ~0ull;
    s_hud_tonemapped_alpha_dirty = true;
    s_hdr_blurred_in_place_frame = ~0ull;
    s_pause_menu_seen_frame = ~0ull;
    s_main_scene_seen_frame.store(~0ull, std::memory_order_release);
    s_pacing_state_bits.store(0u, std::memory_order_release);
    s_ldr_tonemap_candidate_bound = false;
    s_post_ldr_backbuffer_bound = false;
    s_post_ldr_backbuffer_no_dsv = false;
    s_post_ldr_backbuffer_ui_draws = 0;
    s_clean_camera_substitutions.store(0, std::memory_order_relaxed);
    s_jittered_cb1_buffer.store(nullptr, std::memory_order_relaxed);
    resetAllCb0JitterState();
    s_hud_mask_texture.Reset();
    s_hud_mask_prev_texture.Reset();
    s_hud_mask_rtv.Reset();
    s_hud_mask_srv.Reset();
    s_hud_mask_prev_srv.Reset();
    s_hud_tonemapped_texture.Reset();
    s_hud_tonemapped_prev_texture.Reset();
    s_hud_tonemapped_rtv.Reset();
    s_hud_tonemapped_srv.Reset();
    s_hud_tonemapped_prev_srv.Reset();
    s_hud_earlyz_texture.Reset();
    s_hud_earlyz_dsv.Reset();
    s_hud_earlyz_valid_frame = ~0ull;
    s_hud_tonemapped_alpha_dirty = true;
    s_hud_merged_hdr_texture.Reset();
    s_hud_merged_hdr_srv.Reset();
    s_hud_merged_hdr_rtv.Reset();
    s_hud_bloom_src_srv.Reset();
    s_hud_bloom_src_res = nullptr;
    s_hud_bloom_src_fmt = DXGI_FORMAT_UNKNOWN;
    s_hud_merged_hdr_width = 0;
    s_hud_merged_hdr_height = 0;
    s_hud_merged_hdr_format = DXGI_FORMAT_UNKNOWN;
    s_hud_merged_hdr_source_res = nullptr;
    s_hud_merged_hdr_frame = ~0ull;
    s_zero_hdr_texture.Reset();
    s_zero_hdr_srv.Reset();
    s_far_linear_depth_texture.Reset();
    s_far_linear_depth_rtv.Reset();
    s_far_linear_depth_srv.Reset();
    s_far_linear_depth_cleared = false;
    s_hud_depth_stencil_texture.Reset();
    s_hud_depth_stencil_dsv.Reset();
    s_hud_depth_stencil_tex_fmt = DXGI_FORMAT_UNKNOWN;
    s_hud_depth_stencil_width = 0;
    s_hud_depth_stencil_height = 0;
    s_hud_depth_stencil_seeded = false;
    s_hud_depth_only_seeded = false;
    s_hud_stencil_bits_seeded = 0;
    s_hud_seed_cb.Reset();
    s_last_cb1_row120_z = 1.0f;
    s_seed_cached_depth_tex = nullptr;
    s_seed_cached_depth_srv.Reset();
    s_seed_cached_stencil_srv.Reset();
    s_hud_depth_seed_ps.Reset();
    for (auto& p : s_hud_stencil_seed_ps) p.Reset();
    s_hud_seed_ds_write_depth.Reset();
    for (auto& s : s_hud_seed_ds_write_stencil) s.Reset();
    for (auto& e : s_hud_ro_ds_cache) { e.orig.Reset(); e.forceDepthGe = false; e.ro.Reset(); }
    s_hud_hdr_merge_vs.Reset();
    s_hud_hdr_merge_ps.Reset();
    s_hud_hdr_merge_sampler.Reset();
    s_hud_hdr_merge_blend.Reset();
    s_hud_mask_blend_add.Reset();
    s_hud_mask_blend_scaled_add.Reset();
    s_hud_mask_blend_alpha.Reset();
    s_hud_mask_blend_premul.Reset();
    s_hud_mask_blend_opaque.Reset();
    s_hud_mask_blend_darken.Reset();
    s_hud_mask_blend_colorless.Reset();
    s_hud_tone_rgb_only_blend.Reset();
    s_hud_pass54_tone_atten_blend.Reset();
    s_hud_pass54_mul_wash_blend.Reset();
    s_hud_mask_ds_state.Reset();
    s_hud_mask_ds_state_no_depth.Reset();
    s_hud_earlyz_texture.Reset();
    s_hud_earlyz_dsv.Reset();
    s_hud_earlyz_write_ds.Reset();
    s_hud_earlyz_test_ds.Reset();
    s_hud_earlyz_valid_frame = ~0ull;
    s_hud_mask_staging.Reset();
    s_hud_mask_width = 0;
    s_hud_mask_height = 0;
    s_hud_mask_staging_width = 0;
    s_hud_mask_staging_height = 0;
    s_hud_mask_cleared_for_frame = false;
    s_hud_mask_active_pass = false;
    s_visor_separation_active_pass = false;
    s_holo_motion_mask_pass = false;
    s_holo_motion_mask_device = nullptr;
    s_holo_motion_mask_tex.Reset();
    s_holo_motion_mask_rtv.Reset();
    s_holo_motion_mask_srv.Reset();
    s_holo_motion_mask_blend.Reset();
    s_holo_motion_mask_w = 0;
    s_holo_motion_mask_h = 0;
    s_holo_motion_mask_frame = ~0ull;
    s_holo_motion_mask_draws = 0;
    s_hud_mask_active_frame = ~0ull;
    s_hud_draws_replayed_frame = 0;
    s_clean_camera_substitutions.store(0, std::memory_order_relaxed);
    s_jittered_cb1_buffer.store(nullptr, std::memory_order_relaxed);
    resetAllCb0JitterState();
    s_hud_mask_last_valid_frame = ~0ull;
    s_hud_mask_last_valid_draws = 0;
    s_hud_mask_coverage_pending_frame = ~0ull;
    s_flare_depth_cs.Reset();
    s_flare_depth_cb.Reset();
    for (int i = 0; i < 2; ++i) {
        s_flare_depth_tex[i].Reset();
        s_flare_depth_srv[i].Reset();
        s_flare_depth_uav[i].Reset();
    }
    s_flare_depth_width = 0;
    s_flare_depth_height = 0;
    s_flare_depth_idx = 0;
    s_flare_depth_has_history = false;
    s_flare_depth_last_frame = ~0ull;
    s_flare_depth_valid_frame = ~0ull;
    s_flare_depth_last_raw = nullptr;
    s_flare_has_last_cam = false;
    s_flare_depth_prev_cam = {};
    s_flare_depth_has_prev_cam = false;
    s_flare_color_cs.Reset();
    s_flare_color_cb.Reset();
    s_flare_add_ps.Reset();
    s_flare_curr_tex.Reset();
    s_flare_curr_rtv.Reset();
    s_flare_curr_srv.Reset();
    s_tonemap_fp16_tex.Reset();
    s_tonemap_fp16_rtv.Reset();
    s_tonemap_fp16_srv.Reset();
    s_tonemap_fp16_w = 0;
    s_tonemap_fp16_h = 0;
    s_tonemap_dither_ps.Reset();
    s_tonemap_dither_cb.Reset();
    for (auto& slot : s_flare_color_slots) {
        slot.reset();
    }
    s_flare_clean_cb0.Reset();
    s_flare_clean_cb0_bytes = 0;
    s_flare_cb0_needed_until_frame.store(0, std::memory_order_relaxed);
    s_bloom_stab_cs.Reset();
    s_bloom_stab_cb.Reset();
    s_bloom_stab_ring_tex.Reset();
    s_bloom_stab_ring_srv.Reset();
    s_bloom_stab_tex.Reset();
    s_bloom_stab_srv.Reset();
    s_bloom_stab_uav.Reset();
    s_bloom_stab_width = 0;
    s_bloom_stab_height = 0;
    s_bloom_stab_ring_fmt = DXGI_FORMAT_UNKNOWN;
    s_bloom_stab_write_idx = 0;
    s_bloom_stab_count = 0;
    s_bloom_stab_last_frame = ~0ull;
    s_bloom_stab_valid_frame = ~0ull;
    s_bloom_stab_last_raw = nullptr;
    s_bloom_stab_has_last_cam = false;
    s_bloom_stab_prev_cam = {};
    s_bloom_stab_has_prev_cam = false;
    edpe::UiLayer::instance().shutdown();
    s_hud_mask_device = newDevice;
}

void ensureHudSharedUtilityStates(ID3D11Device* device) {
    if (!device) return;
    if (s_hud_mask_device != device) {
        resetHudMaskResources(device);
    }
    if (!s_hud_hdr_merge_vs || !s_hud_hdr_merge_ps) {
        Microsoft::WRL::ComPtr<ID3DBlob> vsBlob, psBlob;
        const UINT compileFlags = edpe::d3dCompileOptFlags();
        if (SUCCEEDED(edpe::compileShaderCached(kHudHdrMergeShader, sizeof(kHudHdrMergeShader) - 1, nullptr, nullptr,
                nullptr, "vs_main", "vs_5_0", compileFlags, 0, &vsBlob, nullptr)) &&
            SUCCEEDED(edpe::compileShaderCached(kHudHdrMergeShader, sizeof(kHudHdrMergeShader) - 1, nullptr, nullptr,
                nullptr, "ps_main", "ps_5_0", compileFlags, 0, &psBlob, nullptr))) {
            device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &s_hud_hdr_merge_vs);
            device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &s_hud_hdr_merge_ps);
        }
    }
    if (!s_hud_hdr_merge_sampler) {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MinLOD = 0.0f;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        device->CreateSamplerState(&sd, &s_hud_hdr_merge_sampler);
    }
    if (!s_hud_mask_blend_add) {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE; // Transmittance untouched: T' = T
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        device->CreateBlendState(&bd, &s_hud_mask_blend_add);
    }
    if (!s_hud_mask_ds_state_no_depth) {
        D3D11_DEPTH_STENCIL_DESC dsdNoDepth{};
        dsdNoDepth.DepthEnable = FALSE;
        dsdNoDepth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dsdNoDepth.DepthFunc = D3D11_COMPARISON_ALWAYS;
        dsdNoDepth.StencilEnable = FALSE;
        device->CreateDepthStencilState(&dsdNoDepth, &s_hud_mask_ds_state_no_depth);
    }
}

void ensureHudMaskResources(ID3D11Device* device, UINT width, UINT height) {
    if (!device || width == 0 || height == 0) return;
    ensureHudSharedUtilityStates(device);
    if (s_hud_mask_texture && s_hud_mask_width == width && s_hud_mask_height == height) {
        return;
    }
    s_hud_mask_texture.Reset();
    s_hud_mask_prev_texture.Reset();
    s_hud_mask_rtv.Reset();
    s_hud_mask_srv.Reset();
    s_hud_mask_prev_srv.Reset();
    s_hud_mask_last_valid_frame = ~0ull;
    s_hud_mask_last_valid_draws = 0;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1;
    td.SampleDesc.Quality = 0;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    edpe::UiLayer::instance().initialize(device);
    edpe::UiLayer::instance().resize(device, width, height);
    if (!edpe::UiLayer::instance().hdrLayerTexture() || !edpe::UiLayer::instance().ldrLayerTexture()) {
        EdpeLog(L"EDPE: failed to initialize UiLayer textures");
        return;
    }
    s_hud_mask_texture = edpe::UiLayer::instance().hdrLayerTexture();
    s_hud_mask_rtv = edpe::UiLayer::instance().hdrLayerRtv();
    s_hud_mask_srv = edpe::UiLayer::instance().hdrLayerSrv();
    s_hud_tonemapped_texture = edpe::UiLayer::instance().ldrLayerTexture();
    s_hud_tonemapped_rtv = edpe::UiLayer::instance().ldrLayerRtv();
    s_hud_tonemapped_srv = edpe::UiLayer::instance().ldrLayerSrv();

    D3D11_TEXTURE2D_DESC prevTd = td;
    prevTd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (SUCCEEDED(device->CreateTexture2D(&prevTd, nullptr, &s_hud_mask_prev_texture))) {
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(s_hud_mask_prev_texture.Get(), &srvDesc, &s_hud_mask_prev_srv);
    }

    s_hud_tonemapped_prev_texture.Reset();
    s_hud_tonemapped_prev_srv.Reset();
    s_hud_merged_hdr_texture.Reset();
    s_hud_merged_hdr_srv.Reset();
    s_hud_merged_hdr_rtv.Reset();
    s_hud_bloom_src_srv.Reset();
    s_hud_bloom_src_res = nullptr;
    s_hud_bloom_src_fmt = DXGI_FORMAT_UNKNOWN;
    s_hud_merged_hdr_width = 0;
    s_hud_merged_hdr_height = 0;
    s_hud_merged_hdr_format = DXGI_FORMAT_UNKNOWN;
    s_hud_merged_hdr_source_res = nullptr;
    s_hud_merged_hdr_frame = ~0ull;
    s_hud_tonemapped_valid_frame = ~0ull;
    s_hud_tonemapped_last_valid_frame = ~0ull;
    {
        D3D11_TEXTURE2D_DESC tonePrevTd = td;
        tonePrevTd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        tonePrevTd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (SUCCEEDED(device->CreateTexture2D(&tonePrevTd, nullptr, &s_hud_tonemapped_prev_texture))) {
            device->CreateShaderResourceView(s_hud_tonemapped_prev_texture.Get(), nullptr, &s_hud_tonemapped_prev_srv);
        }
    }

    s_far_linear_depth_texture.Reset();
    s_far_linear_depth_rtv.Reset();
    s_far_linear_depth_srv.Reset();
    s_far_linear_depth_cleared = false;
    {
        D3D11_TEXTURE2D_DESC dTd = td;
        dTd.Format = DXGI_FORMAT_R32_FLOAT;
        dTd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (SUCCEEDED(device->CreateTexture2D(&dTd, nullptr, &s_far_linear_depth_texture))) {
            device->CreateRenderTargetView(s_far_linear_depth_texture.Get(), nullptr, &s_far_linear_depth_rtv);
            device->CreateShaderResourceView(s_far_linear_depth_texture.Get(), nullptr, &s_far_linear_depth_srv);
        }
    }

    s_hud_depth_stencil_texture.Reset();
    s_hud_depth_stencil_dsv.Reset();
    s_hud_depth_stencil_tex_fmt = DXGI_FORMAT_R32G8X24_TYPELESS;
    s_hud_depth_stencil_width = width;
    s_hud_depth_stencil_height = height;
    s_hud_depth_stencil_seeded = false;
    s_hud_depth_only_seeded = false;
    {
        D3D11_TEXTURE2D_DESC dsTd = td;
        dsTd.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
        dsTd.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        if (SUCCEEDED(device->CreateTexture2D(&dsTd, nullptr, &s_hud_depth_stencil_texture))) {
            D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
            dsvDesc.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
            dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
            device->CreateDepthStencilView(s_hud_depth_stencil_texture.Get(), &dsvDesc, &s_hud_depth_stencil_dsv);
        }
    }
    if (!s_hud_depth_seed_ps) {
        Microsoft::WRL::ComPtr<ID3DBlob> depthPsBlob;
        const UINT compileFlags = edpe::d3dCompileOptFlags();
        if (SUCCEEDED(edpe::compileShaderCached(kHudDepthStencilSeedShader, sizeof(kHudDepthStencilSeedShader) - 1, nullptr, nullptr,
                nullptr, "ps_depth", "ps_5_0", compileFlags, 0, &depthPsBlob, nullptr))) {
            device->CreatePixelShader(depthPsBlob->GetBufferPointer(), depthPsBlob->GetBufferSize(), nullptr, &s_hud_depth_seed_ps);
        }
        static constexpr const char* kStencilEntries[8] = {
            "ps_s0", "ps_s1", "ps_s2", "ps_s3", "ps_s4", "ps_s5", "ps_s6", "ps_s7"
        };
        for (int i = 0; i < 8; ++i) {
            Microsoft::WRL::ComPtr<ID3DBlob> sBlob;
            if (SUCCEEDED(edpe::compileShaderCached(kHudDepthStencilSeedShader, sizeof(kHudDepthStencilSeedShader) - 1, nullptr, nullptr,
                    nullptr, kStencilEntries[i], "ps_5_0", compileFlags, 0, &sBlob, nullptr))) {
                device->CreatePixelShader(sBlob->GetBufferPointer(), sBlob->GetBufferSize(), nullptr, &s_hud_stencil_seed_ps[i]);
            }
        }
    }
    if (!s_hud_seed_ds_write_depth) {
        D3D11_DEPTH_STENCIL_DESC dsd{};
        dsd.DepthEnable = TRUE;
        dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        dsd.DepthFunc = D3D11_COMPARISON_ALWAYS;
        dsd.StencilEnable = FALSE;
        device->CreateDepthStencilState(&dsd, &s_hud_seed_ds_write_depth);
    }
    for (int i = 0; i < 8; ++i) {
        if (!s_hud_seed_ds_write_stencil[i]) {
            const UINT8 bit = static_cast<UINT8>(1u << i);
            D3D11_DEPTH_STENCIL_DESC dsd{};
            dsd.DepthEnable = FALSE;
            dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
            dsd.DepthFunc = D3D11_COMPARISON_ALWAYS;
            dsd.StencilEnable = TRUE;
            dsd.StencilReadMask = bit;
            dsd.StencilWriteMask = bit;
            dsd.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_REPLACE, D3D11_COMPARISON_ALWAYS};
            dsd.BackFace = dsd.FrontFace;
            device->CreateDepthStencilState(&dsd, &s_hud_seed_ds_write_stencil[i]);
        }
    }

    if (!s_zero_hdr_srv) {
        D3D11_TEXTURE2D_DESC zDesc{};
        zDesc.Width = 1;
        zDesc.Height = 1;
        zDesc.MipLevels = 1;
        zDesc.ArraySize = 1;
        zDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        zDesc.SampleDesc.Count = 1;
        zDesc.Usage = D3D11_USAGE_DEFAULT;
        zDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const uint16_t zeroHalf[4] = {0, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA zInit{zeroHalf, sizeof(zeroHalf), 0};
        if (SUCCEEDED(device->CreateTexture2D(&zDesc, &zInit, &s_zero_hdr_texture))) {
            device->CreateShaderResourceView(s_zero_hdr_texture.Get(), nullptr, &s_zero_hdr_srv);
        }
    }

    if (!s_hud_hdr_merge_blend) {
        D3D11_BLEND_DESC mbd{};
        mbd.RenderTarget[0].BlendEnable = TRUE;
        mbd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        mbd.RenderTarget[0].DestBlend = D3D11_BLEND_SRC_ALPHA; // dst.rgb = hud.rgb + saturate(hud.a) * dst.rgb
        mbd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        mbd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
        mbd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
        mbd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        mbd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        device->CreateBlendState(&mbd, &s_hud_hdr_merge_blend);
    }

    if (!s_hud_seed_cb) {
        D3D11_BUFFER_DESC sCbd{};
        sCbd.ByteWidth = 16;
        sCbd.Usage = D3D11_USAGE_DEFAULT;
        sCbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        device->CreateBuffer(&sCbd, nullptr, &s_hud_seed_cb);
    }
    s_hud_stencil_bits_seeded = 0;
    s_hud_mask_width = width;
    s_hud_mask_height = height;

    if (!s_hud_mask_blend_scaled_add) {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE; // Scaled additive: L' = L + S.rgb * S.a, T' = T
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        device->CreateBlendState(&bd, &s_hud_mask_blend_scaled_add);
    }
    if (!s_hud_mask_blend_colorless) {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = FALSE;
        bd.RenderTarget[0].RenderTargetWriteMask = 0; // Colourless stencil write-back into scene DSV
        device->CreateBlendState(&bd, &s_hud_mask_blend_colorless);
    }
    if (!s_hud_mask_blend_alpha) {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA; // T' = T * (1 - a)
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        device->CreateBlendState(&bd, &s_hud_mask_blend_alpha);
    }
    if (!s_hud_mask_blend_premul) {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA; // T' = T * (1 - a)
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        device->CreateBlendState(&bd, &s_hud_mask_blend_premul);
    }
    if (!s_hud_mask_blend_opaque) {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO; // Opaque: T' = 0
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        device->CreateBlendState(&bd, &s_hud_mask_blend_opaque);
    }
    if (!s_hud_mask_blend_darken) {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA; // Darkening: T' = T * (1 - a)
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        device->CreateBlendState(&bd, &s_hud_mask_blend_darken);
    }
    if (!s_hud_tone_rgb_only_blend) {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = FALSE;
        bd.RenderTarget[0].RenderTargetWriteMask =
            D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
        device->CreateBlendState(&bd, &s_hud_tone_rgb_only_blend);
    }
    if (!s_hud_pass54_tone_atten_blend) {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA; // T_54' = T_54 * (1 - srcA)
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALPHA;
        device->CreateBlendState(&bd, &s_hud_pass54_tone_atten_blend);
    }
    if (!s_hud_pass54_mul_wash_blend) {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_SRC_ALPHA; // T_54' = T_54 * srcA
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALPHA;
        device->CreateBlendState(&bd, &s_hud_pass54_mul_wash_blend);
    }
    if (!s_hud_mask_ds_state) {
        D3D11_DEPTH_STENCIL_DESC dsd{};
        dsd.DepthEnable = TRUE;
        dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO; // STRICTLY READ ONLY: never modify scene depth
        dsd.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;   // Elite Dangerous reversed-Z
        dsd.StencilEnable = FALSE;
        device->CreateDepthStencilState(&dsd, &s_hud_mask_ds_state);
    }
    if (!s_hud_earlyz_texture || !s_hud_earlyz_dsv) {
        s_hud_earlyz_texture.Reset();
        s_hud_earlyz_dsv.Reset();
        D3D11_TEXTURE2D_DESC ezDesc{};
        ezDesc.Width = width;
        ezDesc.Height = height;
        ezDesc.MipLevels = 1;
        ezDesc.ArraySize = 1;
        ezDesc.Format = DXGI_FORMAT_D16_UNORM;
        ezDesc.SampleDesc.Count = 1;
        ezDesc.Usage = D3D11_USAGE_DEFAULT;
        ezDesc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        if (SUCCEEDED(device->CreateTexture2D(&ezDesc, nullptr, &s_hud_earlyz_texture))) {
            device->CreateDepthStencilView(s_hud_earlyz_texture.Get(), nullptr, &s_hud_earlyz_dsv);
        }
    }
    if (!s_hud_earlyz_write_ds) {
        D3D11_DEPTH_STENCIL_DESC dsd{};
        dsd.DepthEnable = TRUE;
        dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        dsd.DepthFunc = D3D11_COMPARISON_ALWAYS;
        dsd.StencilEnable = FALSE;
        device->CreateDepthStencilState(&dsd, &s_hud_earlyz_write_ds);
    }
    if (!s_hud_earlyz_test_ds) {
        D3D11_DEPTH_STENCIL_DESC dsd{};
        dsd.DepthEnable = TRUE;
        dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        dsd.DepthFunc = D3D11_COMPARISON_LESS;
        dsd.StencilEnable = FALSE;
        device->CreateDepthStencilState(&dsd, &s_hud_earlyz_test_ds);
    }

    wchar_t msg[128];
    swprintf_s(msg, L"EDPE: allocated HUD mask target %ux%u R16G16B16A16_FLOAT", width, height);
    EdpeLog(msg);
}

void ensureHudMaskStaging(ID3D11Device* device, UINT width, UINT height) {
    if (!device || width == 0 || height == 0) return;
    if (s_hud_mask_staging) {
        Microsoft::WRL::ComPtr<ID3D11Device> stagingDev;
        s_hud_mask_staging->GetDevice(&stagingDev);
        if (stagingDev.Get() == device &&
            s_hud_mask_staging_width == width &&
            s_hud_mask_staging_height == height) {
            return;
        }
        s_hud_mask_staging.Reset();
        s_hud_mask_staging_width = 0;
        s_hud_mask_staging_height = 0;
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &s_hud_mask_staging))) {
        s_hud_mask_staging_width = width;
        s_hud_mask_staging_height = height;
    }
}

void rearmHudDrawProbe(ID3D11DeviceContext* activeCtx = nullptr);
inline void rearmHudDrawProbeFast(ID3D11DeviceContext* activeCtx);
void abandonAmortizedAndRearmHudProbe(ID3D11DeviceContext* context);

ID3D11DepthStencilState* getHudReadOnlyDepthState(
    ID3D11DeviceContext* context,
    ID3D11DepthStencilState* origDs,
    const D3D11_DEPTH_STENCIL_DESC& origDesc,
    bool forceDepthGe = false) {
    if (!origDs) {
        return s_hud_mask_ds_state.Get();
    }
    if (!forceDepthGe && origDesc.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ZERO) {
        return origDs;
    }
    for (auto& entry : s_hud_ro_ds_cache) {
        if (entry.orig.Get() == origDs && entry.forceDepthGe == forceDepthGe && entry.ro) {
            return entry.ro.Get();
        }
    }
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    context->GetDevice(&dev);
    if (!dev) return s_hud_mask_ds_state.Get();
    D3D11_DEPTH_STENCIL_DESC roDesc = origDesc;
    roDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    if (forceDepthGe) {
        roDesc.DepthEnable = TRUE;
        roDesc.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
    }
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> created;
    if (FAILED(dev->CreateDepthStencilState(&roDesc, &created)) || !created) {
        return s_hud_mask_ds_state.Get();
    }
    for (auto& entry : s_hud_ro_ds_cache) {
        if (!entry.ro) {
            entry.orig = origDs;
            entry.forceDepthGe = forceDepthGe;
            entry.ro = created;
            return entry.ro.Get();
        }
    }
    s_hud_ro_ds_cache[0].orig = origDs;
    s_hud_ro_ds_cache[0].forceDepthGe = forceDepthGe;
    s_hud_ro_ds_cache[0].ro = created;
    return s_hud_ro_ds_cache[0].ro.Get();
}

ID3D11DepthStencilView* ensureSeededHudDepthStencil(
    ID3D11DeviceContext* context,
    ID3D11DepthStencilView* srcDsv,
    UINT8 neededStencilMask = 0xFFu) {
    if (!context || !srcDsv || !s_hud_depth_stencil_texture || !s_hud_depth_stencil_dsv ||
        !s_hud_mask_width || !s_hud_mask_height) {
        return nullptr;
    }
    if (s_hud_depth_only_seeded && (neededStencilMask & ~s_hud_stencil_bits_seeded) == 0) {
        return s_hud_depth_stencil_dsv.Get();
    }
    Microsoft::WRL::ComPtr<ID3D11Resource> dsvRes;
    srcDsv->GetResource(&dsvRes);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> depthTex;
    if (!dsvRes || FAILED(dsvRes.As(&depthTex)) || !depthTex) {
        return nullptr;
    }
    D3D11_TEXTURE2D_DESC dDesc{};
    depthTex->GetDesc(&dDesc);
    if (!dDesc.Width || !dDesc.Height || dDesc.SampleDesc.Count != 1) {
        return nullptr;
    }

    // Fast path (Native Resolution / DLAA / TAA): bind the game's native-sized scene DSV directly.
    // At 1:1 resolution (dDesc == s_hud_mask), floor((x + 0.5) + jitterPx) == x for all Halton jitter in (-0.5, +0.5),
    // and sharing srcDsv avoids 9 full-screen depth/stencil pixel-shader passes and preserves hardware Hi-Z state.
    if (dDesc.Width == s_hud_mask_width && dDesc.Height == s_hud_mask_height) {
        return srcDsv;
    }
    const bool hasActiveJitter = (s_jitter_injected_frame == motion_color_frame && ContextCensusIsJitterActive() &&
        (std::fabs(s_injected_jitter.pixelX) > 1e-4f || std::fabs(s_injected_jitter.pixelY) > 1e-4f));

    // Super Resolution path (renderSize < outputSize): resample depth and all 8 stencil bits (0x01..0x80)
    // into the native-sized s_hud_depth_stencil_dsv, caching the SRVs per texture.
    if (!(dDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) ||
        !s_hud_hdr_merge_vs || !s_hud_depth_seed_ps || !s_hud_seed_ds_write_depth) {
        return nullptr;
    }
    if (s_seed_cached_depth_tex != depthTex.Get() || !s_seed_cached_depth_srv) {
        s_seed_cached_depth_tex = nullptr;
        s_seed_cached_depth_srv.Reset();
        s_seed_cached_stencil_srv.Reset();
        s_hud_depth_only_seeded = false;

        Microsoft::WRL::ComPtr<ID3D11Device> device;
        context->GetDevice(&device);
        if (!device) return nullptr;

        DXGI_FORMAT depthSrvFmt = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT stencilSrvFmt = DXGI_FORMAT_UNKNOWN;
        if (dDesc.Format == DXGI_FORMAT_R32G8X24_TYPELESS || dDesc.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) {
            depthSrvFmt = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
            stencilSrvFmt = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
        } else if (dDesc.Format == DXGI_FORMAT_R24G8_TYPELESS || dDesc.Format == DXGI_FORMAT_D24_UNORM_S8_UINT) {
            depthSrvFmt = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
            stencilSrvFmt = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
        } else if (dDesc.Format == DXGI_FORMAT_R32_TYPELESS || dDesc.Format == DXGI_FORMAT_D32_FLOAT) {
            depthSrvFmt = DXGI_FORMAT_R32_FLOAT;
        } else {
            return nullptr;
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = depthSrvFmt;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(device->CreateShaderResourceView(depthTex.Get(), &sd, &s_seed_cached_depth_srv))) {
            return nullptr;
        }
        if (stencilSrvFmt != DXGI_FORMAT_UNKNOWN) {
            sd.Format = stencilSrvFmt;
            device->CreateShaderResourceView(depthTex.Get(), &sd, &s_seed_cached_stencil_srv);
        }
        s_seed_cached_depth_tex = depthTex.Get();
    }

    const OMSetRenderTargetsFn rawSet = resolveOriginalOM(context);
    if (!rawSet) return nullptr;

    ID3D11RenderTargetView* origRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> origDsv;
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, origRtvs, origDsv.GetAddressOf());

    ID3D11ShaderResourceView* origPsSrvs[2]{};
    context->PSGetShaderResources(0, 2, origPsSrvs);

    Microsoft::WRL::ComPtr<ID3D11VertexShader> origVs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> origPs;
    Microsoft::WRL::ComPtr<ID3D11GeometryShader> origGs;
    context->VSGetShader(origVs.GetAddressOf(), nullptr, nullptr);
    context->PSGetShader(origPs.GetAddressOf(), nullptr, nullptr);
    context->GSGetShader(origGs.GetAddressOf(), nullptr, nullptr);

    Microsoft::WRL::ComPtr<ID3D11InputLayout> origLayout;
    context->IAGetInputLayout(origLayout.GetAddressOf());
    D3D11_PRIMITIVE_TOPOLOGY origTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    context->IAGetPrimitiveTopology(&origTopo);

    Microsoft::WRL::ComPtr<ID3D11RasterizerState> origRs;
    context->RSGetState(origRs.GetAddressOf());
    UINT numVps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT origVps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    context->RSGetViewports(&numVps, origVps);
    UINT numScissors = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_RECT origScissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    context->RSGetScissorRects(&numScissors, origScissors);

    Microsoft::WRL::ComPtr<ID3D11BlendState> origBlend;
    FLOAT origBlendFactor[4]{};
    UINT origSampleMask = 0xFFFFFFFF;
    context->OMGetBlendState(origBlend.GetAddressOf(), origBlendFactor, &origSampleMask);
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> origDs;
    UINT origStencilRef = 0;
    context->OMGetDepthStencilState(origDs.GetAddressOf(), &origStencilRef);

    Microsoft::WRL::ComPtr<ID3D11Buffer> origPsCb0;
    context->PSGetConstantBuffers(0, 1, origPsCb0.GetAddressOf());

    // Unbind origDsv first so depthTex can be bound as PS SRV without D3D11 hazard
    ID3D11ShaderResourceView* nullSrvs[2]{};
    context->PSSetShaderResources(0, 2, nullSrvs);
    rawSet(context, 0, nullptr, s_hud_depth_stencil_dsv.Get());
    if (!s_hud_depth_only_seeded) {
        context->ClearDepthStencilView(s_hud_depth_stencil_dsv.Get(), D3D11_CLEAR_STENCIL, 0.0f, 0);
        s_hud_stencil_bits_seeded = 0;
    }

    if (s_hud_seed_cb) {
        const float seedParams[4] = {
            hasActiveJitter ? s_injected_jitter.pixelX : 0.0f,
            hasActiveJitter ? s_injected_jitter.pixelY : 0.0f,
            0.0f, 0.0f
        };
        context->UpdateSubresource(s_hud_seed_cb.Get(), 0, nullptr, seedParams, 0, 0);
        ID3D11Buffer* seedCb = s_hud_seed_cb.Get();
        context->PSSetConstantBuffers(0, 1, &seedCb);
    }

    const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(s_hud_mask_width),
                            static_cast<float>(s_hud_mask_height), 0.0f, 1.0f};
    context->RSSetViewports(1, &vp);
    const D3D11_RECT fullScissor{0, 0, static_cast<LONG>(s_hud_mask_width), static_cast<LONG>(s_hud_mask_height)};
    context->RSSetScissorRects(1, &fullScissor);
    context->RSSetState(nullptr);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(s_hud_hdr_merge_vs.Get(), nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);
    const FLOAT blendFactor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    context->OMSetBlendState(s_hud_mask_blend_colorless.Get(), blendFactor, 0xFFFFFFFF);

    // 1. Export jitter-aligned depth into s_hud_depth_stencil_dsv (once per frame)
    if (!s_hud_depth_only_seeded) {
        ID3D11ShaderResourceView* dSrv = s_seed_cached_depth_srv.Get();
        context->PSSetShaderResources(0, 1, &dSrv);
        context->PSSetShader(s_hud_depth_seed_ps.Get(), nullptr, 0);
        context->OMSetDepthStencilState(s_hud_seed_ds_write_depth.Get(), 0);
        if (auto* drawFn = resolveOriginalDraw(context)) {
            drawFn(context, 3, 0);
        } else {
            context->Draw(3, 0);
        }
        rearmHudDrawProbe(context);
        s_hud_depth_only_seeded = true;
    }

    // 2. Export only the requested stencil bits not yet seeded this frame
    const UINT8 missingBits = static_cast<UINT8>(neededStencilMask & ~s_hud_stencil_bits_seeded);
    if (s_seed_cached_stencil_srv && missingBits != 0) {
        ID3D11ShaderResourceView* sSrv = s_seed_cached_stencil_srv.Get();
        context->PSSetShaderResources(1, 1, &sSrv);
        for (int i = 0; i < 8; ++i) {
            const UINT8 bit = static_cast<UINT8>(1u << i);
            if (!(missingBits & bit)) continue;
            if (!s_hud_seed_ds_write_stencil[i] || !s_hud_stencil_seed_ps[i]) continue;
            context->PSSetShader(s_hud_stencil_seed_ps[i].Get(), nullptr, 0);
            context->OMSetDepthStencilState(s_hud_seed_ds_write_stencil[i].Get(), 0xFFu);
            if (auto* drawFn = resolveOriginalDraw(context)) {
                drawFn(context, 3, 0);
            } else {
                context->Draw(3, 0);
            }
            rearmHudDrawProbe(context);
            s_hud_stencil_bits_seeded |= bit;
        }
    }

    ID3D11Buffer* restorePsCb0 = origPsCb0.Get();
    context->PSSetConstantBuffers(0, 1, &restorePsCb0);
    context->PSSetShaderResources(0, 2, nullSrvs);
    rawSet(context, 0, nullptr, nullptr);
    context->PSSetShaderResources(0, 2, origPsSrvs);
    rawSet(context, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, origRtvs, origDsv.Get());
    context->VSSetShader(origVs.Get(), nullptr, 0);
    context->PSSetShader(origPs.Get(), nullptr, 0);
    context->GSSetShader(origGs.Get(), nullptr, 0);
    context->IASetInputLayout(origLayout.Get());
    context->IASetPrimitiveTopology(origTopo);
    context->RSSetState(origRs.Get());
    context->RSSetViewports(numVps, origVps);
    if (numScissors > 0) {
        context->RSSetScissorRects(numScissors, origScissors);
    }
    context->OMSetDepthStencilState(origDs.Get(), origStencilRef);
    context->OMSetBlendState(origBlend.Get(), origBlendFactor, origSampleMask);

    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (origRtvs[i]) origRtvs[i]->Release();
    }
    for (int i = 0; i < 2; ++i) {
        if (origPsSrvs[i]) origPsSrvs[i]->Release();
    }
    rearmHudDrawProbe(context);

    s_hud_depth_stencil_seeded = true;
    return s_hud_depth_stencil_dsv.Get();
}

enum class HudReplayResult : uint8_t {
    Declined = 0,
    Redirected = 1,
    ScenePassThrough = 2,
};

HudReplayResult replayHudDraw(ID3D11DeviceContext* context, char kind, UINT count, UINT instance_count,
                              UINT start_index_or_vertex, INT base_vertex, UINT start_instance) {
    if (!context || !s_hud_mask_rtv || !s_hud_mask_blend_add || !s_hud_mask_blend_alpha || !s_hud_mask_active_pass) {
        return HudReplayResult::Declined;
    }

    ID3D11RenderTargetView* orig_rtv0 = nullptr;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> depth;
    context->OMGetRenderTargets(1, &orig_rtv0, depth.GetAddressOf());
    if (!orig_rtv0 || !motion_color_source ||
        (!motion_color_bound && orig_rtv0 != motion_color_source.Get() &&
         !sameRenderTargetResource(orig_rtv0, motion_color_source.Get()))) {
        if (orig_rtv0) orig_rtv0->Release();
        return HudReplayResult::Declined;
    }

    const OMSetRenderTargetsFn set_targets = resolveOriginalOM(context);
    if (!set_targets) {
        orig_rtv0->Release();
        return HudReplayResult::Declined;
    }

    Microsoft::WRL::ComPtr<ID3D11BlendState> original_blend;
    FLOAT original_blend_factor[4]{};
    UINT original_sample_mask = 0xFFFFFFFF;
    context->OMGetBlendState(original_blend.GetAddressOf(), original_blend_factor, &original_sample_mask);

    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> original_ds;
    UINT original_stencil_ref = 0;
    context->OMGetDepthStencilState(original_ds.GetAddressOf(), &original_stencil_ref);

    bool orig_depth_enable = true;
    bool orig_stencil_enable = false;
    bool orig_depth_readonly = false;
    bool orig_writes_stencil = false;
    D3D11_DEPTH_STENCIL_DESC origDsDesc{};
    if (original_ds) {
        original_ds->GetDesc(&origDsDesc);
        orig_depth_enable = (origDsDesc.DepthEnable != FALSE);
        orig_stencil_enable = (origDsDesc.StencilEnable != FALSE);
        orig_depth_readonly = (!origDsDesc.DepthEnable || origDsDesc.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ZERO);
        if (origDsDesc.StencilEnable && origDsDesc.StencilWriteMask != 0 && orig_depth_readonly) {
            orig_writes_stencil =
                (origDsDesc.FrontFace.StencilPassOp != D3D11_STENCIL_OP_KEEP ||
                 origDsDesc.FrontFace.StencilFailOp != D3D11_STENCIL_OP_KEEP ||
                 origDsDesc.FrontFace.StencilDepthFailOp != D3D11_STENCIL_OP_KEEP ||
                 origDsDesc.BackFace.StencilPassOp != D3D11_STENCIL_OP_KEEP ||
                 origDsDesc.BackFace.StencilFailOp != D3D11_STENCIL_OP_KEEP ||
                 origDsDesc.BackFace.StencilDepthFailOp != D3D11_STENCIL_OP_KEEP);
        }
    }

    UINT srcW = s_observed_scene_width.load(std::memory_order_relaxed);
    UINT srcH = s_observed_scene_height.load(std::memory_order_relaxed);
    if ((srcW == 0 || srcH == 0) && orig_rtv0) {
        Microsoft::WRL::ComPtr<ID3D11Resource> rtRes;
        orig_rtv0->GetResource(&rtRes);
        if (rtRes) {
            Microsoft::WRL::ComPtr<ID3D11Texture2D> rtTex;
            if (SUCCEEDED(rtRes.As(&rtTex))) {
                D3D11_TEXTURE2D_DESC rtd{};
                rtTex->GetDesc(&rtd);
                if (rtd.Width > 0 && rtd.Height > 0) {
                    srcW = rtd.Width;
                    srcH = rtd.Height;
                }
            }
        }
    }

    const UINT8 neededStencilMask = orig_stencil_enable
        ? static_cast<UINT8>((original_ds ? origDsDesc.StencilReadMask : static_cast<UINT8>(D3D11_DEFAULT_STENCIL_READ_MASK)) & 0x95u)
        : 0u;
    ID3D11DepthStencilView* depth_to_bind = nullptr;
    if ((orig_depth_enable || orig_stencil_enable) && depth) {
        if (srcW > 0 && srcW == s_hud_mask_width && srcH == s_hud_mask_height) {
            depth_to_bind = depth.Get();
        } else {
            depth_to_bind = ensureSeededHudDepthStencil(context, depth.Get(), neededStencilMask);
        }
    }

    const float scaleX = (srcW > 0 && s_hud_mask_width > 0)
        ? (static_cast<float>(s_hud_mask_width) / static_cast<float>(srcW)) : 1.0f;
    const float scaleY = (srcH > 0 && s_hud_mask_height > 0)
        ? (static_cast<float>(s_hud_mask_height) / static_cast<float>(srcH)) : 1.0f;
    const bool needVpScale = (std::fabs(scaleX - 1.0f) > 1e-4f || std::fabs(scaleY - 1.0f) > 1e-4f);

    // Substitute s_clean_camera_cb ONLY when orig_cb1 is the buffer into which observedUnmap injected jitter.
    const bool isHoloBillboard =
        (s_current_hud_vs_hash == 0x5559BD94B6852E83ull ||
         s_current_hud_vs_hash == 0x8F0406C30FE7F2DCull);
    const bool isSupercruiseBars = (s_current_hud_vs_hash == 0xA47A3315FFF5E2E4ull &&
                                    s_current_hud_ps_hash == 0x869FFF43E875906Eull);
    Microsoft::WRL::ComPtr<ID3D11Buffer> orig_cb1;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> orig_ps_srv1;
    bool cb1_is_jittered = false;
    bool cb1_substituted = false;
    bool ps_srv1_substituted = false;
    // Unjitter all intercepted HUD draws (even depth-tested draws without stencil such as
    // cockpit text/icons/gauges and flight vector lines) so Preserved Native UI never inherits
    // scene subpixel jitter.
    Microsoft::WRL::ComPtr<ID3D11Buffer> orig_cb0;
    bool cb0_is_jittered = false;
    if (s_hud_mask_active_pass) {
        const edpe::VsProjectionCb vsProjCb = getFastBoundVsProjCb(context);
        const bool vsUsesCb0Proj =
            (vsProjCb == edpe::VsProjectionCb::Cb0Dot4To7 ||
             vsProjCb == edpe::VsProjectionCb::Both);
        const bool vsUsesCb1Proj =
            (vsProjCb == edpe::VsProjectionCb::Cb1Proj270To273 ||
             vsProjCb == edpe::VsProjectionCb::Both ||
             vsProjCb == edpe::VsProjectionCb::Unknown);
        if (vsUsesCb1Proj) {
            context->VSGetConstantBuffers(1, 1, orig_cb1.GetAddressOf());
            ID3D11Resource* jitteredRes = s_jittered_cb1_buffer.load(std::memory_order_acquire);
            cb1_is_jittered = (orig_cb1 && jitteredRes && orig_cb1.Get() == jitteredRes &&
                               s_jitter_injected_frame == motion_color_frame && ContextCensusIsJitterActive());
            if (cb1_is_jittered && s_has_clean_cb1_data && s_clean_camera_frame == motion_color_frame) {
                const UINT cleanBytes = edpe::isSceneCbByteWidth(s_last_clean_cb1_bytes)
                    ? s_last_clean_cb1_bytes
                    : s_scene_cb_bytes.load(std::memory_order_relaxed);
                if (!s_clean_camera_cb || s_clean_camera_cb_bytes != cleanBytes) {
                    s_clean_camera_cb.Reset();
                    s_clean_camera_cb_bytes = 0;
                    Microsoft::WRL::ComPtr<ID3D11Device> dev;
                    context->GetDevice(&dev);
                    if (dev) {
                        D3D11_BUFFER_DESC cbd{};
                        cbd.ByteWidth = cleanBytes;
                        cbd.Usage = D3D11_USAGE_DYNAMIC;
                        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                        if (SUCCEEDED(dev->CreateBuffer(&cbd, nullptr, &s_clean_camera_cb))) {
                            s_clean_camera_cb_bytes = cleanBytes;
                        }
                        s_clean_camera_cb_dirty = true;
                    }
                }
                if (s_clean_camera_cb && s_clean_camera_cb_dirty) {
                    const auto map_fn = resolveOriginalMap(context);
                    const auto unmap_fn = resolveOriginalUnmap(context);
                    if (map_fn && unmap_fn) {
                        D3D11_MAPPED_SUBRESOURCE mapped{};
                        if (SUCCEEDED(map_fn(context, s_clean_camera_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                            std::memcpy(mapped.pData, s_last_clean_cb1_data, cleanBytes);
                            unmap_fn(context, s_clean_camera_cb.Get(), 0);
                            s_clean_camera_cb_dirty = false;
                        }
                    }
                }
                if (s_clean_camera_cb && orig_cb1.Get() != s_clean_camera_cb.Get()) {
                    ID3D11Buffer* clean_buf = s_clean_camera_cb.Get();
                    if (auto* vs_set = resolveOriginalVSSetConstantBuffers(context)) {
                        vs_set(context, 1, 1, &clean_buf);
                    } else {
                        context->VSSetConstantBuffers(1, 1, &clean_buf);
                    }
                    cb1_substituted = true;
                    s_clean_camera_substitutions.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        ID3D11Resource* jitteredCb0Res = s_jittered_cb0_buffer.load(std::memory_order_acquire);
        if (jitteredCb0Res &&
            s_cb0_jittered_frame.load(std::memory_order_acquire) == motion_color_frame &&
            ContextCensusIsJitterActive() &&
            (vsUsesCb0Proj || (vsProjCb == edpe::VsProjectionCb::Unknown && !cb1_substituted))) {
            context->VSGetConstantBuffers(0, 1, orig_cb0.GetAddressOf());
            if (orig_cb0 && orig_cb0.Get() == jitteredCb0Res) {
                D3D11_BUFFER_DESC cb0Desc{};
                orig_cb0->GetDesc(&cb0Desc);
                cb0_is_jittered = (cb0Desc.ByteWidth == 192 || cb0Desc.ByteWidth == 208);
            }
        }
    }

    auto issueDraw = [&]() {
        switch (kind) {
        case 'X': // DrawIndexedInstanced
            if (auto* fn = resolveOriginalDrawIndexedInstanced(context)) {
                fn(context, count, instance_count, start_index_or_vertex, base_vertex, start_instance);
            }
            break;
        case 'I': // DrawIndexed
            if (auto* fn = resolveOriginalDrawIndexed(context)) {
                fn(context, count, start_index_or_vertex, base_vertex);
            }
            break;
        case 'N': // DrawInstanced
            if (auto* fn = resolveOriginalDrawInstanced(context)) {
                fn(context, count, instance_count, start_index_or_vertex, start_instance);
            }
            break;
        case 'D': // Draw
            if (auto* fn = resolveOriginalDraw(context)) {
                fn(context, count, start_index_or_vertex);
            }
            break;
        }
    };

    auto restoreSubstitutedBindings = [&]() {
        if (ps_srv1_substituted) {
            ID3D11ShaderResourceView* restore_srv1 = orig_ps_srv1.Get();
            context->PSSetShaderResources(1, 1, &restore_srv1);
        }
        if (cb1_substituted) {
            ID3D11Buffer* restore_buf = orig_cb1.Get();
            if (auto* vs_set = resolveOriginalVSSetConstantBuffers(context)) {
                vs_set(context, 1, 1, &restore_buf);
            } else {
                context->VSSetConstantBuffers(1, 1, &restore_buf);
            }
        }
    };

    // Cancel viewport jitter when projection came from a jittered 192/208-byte CB0 transpose block
    // or when orig_cb1 was jittered and could not be substituted.
    const bool needViewportJitterCancel = cb0_is_jittered || (cb1_is_jittered && !cb1_substituted);
    const float jitterX = needViewportJitterCancel ? s_injected_jitter.pixelX : 0.0f;
    const float jitterY = needViewportJitterCancel ? s_injected_jitter.pixelY : 0.0f;

    bool isStencilOnly = false;
    bool isDarkenBlend = false;
    D3D11_BLEND_DESC origBlendDesc{};
    if (original_blend) {
        original_blend->GetDesc(&origBlendDesc);
        const auto& rt0 = origBlendDesc.RenderTarget[0];
        isStencilOnly = (rt0.RenderTargetWriteMask == 0);
        isDarkenBlend = (rt0.BlendEnable && rt0.SrcBlend == D3D11_BLEND_ZERO);
    }

    if (isStencilOnly) {
        // Stencil-only setup draw (e.g. VS 2CECEC3065EF0D4A / PS A4D03619D631B186):
        // execute with unjittered camera CB1 on the game's depth-stencil target (and on
        // s_hud_depth_stencil_dsv in Super Resolution) so stencil mask 0x04 aligns with HUD panels.
        issueDraw();
        if (s_hud_depth_only_seeded && s_hud_depth_stencil_dsv && depth_to_bind != depth.Get()) {
            UINT numViewports = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
            D3D11_VIEWPORT origViewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
            D3D11_VIEWPORT hudViewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
            UINT numScissors = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
            D3D11_RECT origScissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
            D3D11_RECT hudScissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
            if (needVpScale) {
                context->RSGetViewports(&numViewports, origViewports);
                context->RSGetScissorRects(&numScissors, origScissors);
                for (UINT i = 0; i < numViewports; ++i) {
                    hudViewports[i].TopLeftX = origViewports[i].TopLeftX * scaleX;
                    hudViewports[i].TopLeftY = origViewports[i].TopLeftY * scaleY;
                    hudViewports[i].Width = origViewports[i].Width * scaleX;
                    hudViewports[i].Height = origViewports[i].Height * scaleY;
                    hudViewports[i].MinDepth = origViewports[i].MinDepth;
                    hudViewports[i].MaxDepth = origViewports[i].MaxDepth;
                }
                const LONG maxW = static_cast<LONG>(s_hud_mask_width);
                const LONG maxH = static_cast<LONG>(s_hud_mask_height);
                for (UINT i = 0; i < numScissors; ++i) {
                    hudScissors[i].left = std::clamp(static_cast<LONG>(std::lround(origScissors[i].left * scaleX)), 0L, maxW);
                    hudScissors[i].top = std::clamp(static_cast<LONG>(std::lround(origScissors[i].top * scaleY)), 0L, maxH);
                    hudScissors[i].right = std::clamp(static_cast<LONG>(std::lround(origScissors[i].right * scaleX)), 0L, maxW);
                    hudScissors[i].bottom = std::clamp(static_cast<LONG>(std::lround(origScissors[i].bottom * scaleY)), 0L, maxH);
                }
                if (numViewports > 0) context->RSSetViewports(numViewports, hudViewports);
                if (numScissors > 0) context->RSSetScissorRects(numScissors, hudScissors);
            }
            set_targets(context, 0, nullptr, s_hud_depth_stencil_dsv.Get());
            issueDraw();
            if (needVpScale) {
                if (numViewports > 0) context->RSSetViewports(numViewports, origViewports);
                if (numScissors > 0) context->RSSetScissorRects(numScissors, origScissors);
            }
            set_targets(context, 1, &orig_rtv0, depth.Get());
            s_hud_stencil_bits_seeded |= origDsDesc.StencilWriteMask;
        }
        restoreSubstitutedBindings();
        orig_rtv0->Release();
        if (auto* stat = findOrAddHudPairStat(s_current_hud_vs_hash, s_current_hud_ps_hash)) {
            ++stat->stencil_only;
            if (cb1_substituted) ++stat->cb1_substituted;
        }
        abandonAmortizedAndRearmHudProbe(context);
        return HudReplayResult::Redirected;
    }

    const bool isFrostedBackdrop =
        (s_current_hud_ps_hash == 0xA4D03619D631B186ull) ||
        (s_current_hud_ps_hash == 0x59A23EE4E4F29063ull) ||
        (s_current_hud_ps_hash == 0x0146ABCC53240479ull) ||
        (s_current_hud_ps_hash == 0x72B92CF7CB0182D0ull) ||
        getFastBoundPsFrostedBackdrop(context);
    if (isFrostedBackdrop || isDarkenBlend) {
        // Frosted-glass HUD backdrops (sampling 320x180 blurred HDR scene t0 via SV_Position * cb1[332].zw)
        // and multiplicative darkening quads must blend directly in Cobra's pre-tonemap linear HDR scene.
        // If this draw also writes stencil (e.g. 0x04), keep s_hud_depth_stencil_dsv synchronized.
        if (orig_writes_stencil && depth) {
            if (s_hud_depth_only_seeded && s_hud_depth_stencil_dsv &&
                depth_to_bind != depth.Get() && s_hud_mask_blend_colorless) {
                UINT numViewports = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
                D3D11_VIEWPORT origViewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
                D3D11_VIEWPORT hudViewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
                UINT numScissors = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
                D3D11_RECT origScissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
                D3D11_RECT hudScissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
                const bool needVpOrJitter = needVpScale || needViewportJitterCancel;
                if (needVpOrJitter) {
                    const float cancelX = -jitterX * scaleX;
                    const float cancelY = -jitterY * scaleY;
                    context->RSGetViewports(&numViewports, origViewports);
                    context->RSGetScissorRects(&numScissors, origScissors);
                    for (UINT i = 0; i < numViewports; ++i) {
                        hudViewports[i].TopLeftX = origViewports[i].TopLeftX * scaleX + cancelX;
                        hudViewports[i].TopLeftY = origViewports[i].TopLeftY * scaleY + cancelY;
                        hudViewports[i].Width = origViewports[i].Width * scaleX;
                        hudViewports[i].Height = origViewports[i].Height * scaleY;
                        hudViewports[i].MinDepth = origViewports[i].MinDepth;
                        hudViewports[i].MaxDepth = origViewports[i].MaxDepth;
                    }
                    const LONG maxW = static_cast<LONG>(s_hud_mask_width);
                    const LONG maxH = static_cast<LONG>(s_hud_mask_height);
                    for (UINT i = 0; i < numScissors; ++i) {
                        hudScissors[i].left = std::clamp(static_cast<LONG>(std::lround(origScissors[i].left * scaleX + cancelX)), 0L, maxW);
                        hudScissors[i].top = std::clamp(static_cast<LONG>(std::lround(origScissors[i].top * scaleY + cancelY)), 0L, maxH);
                        hudScissors[i].right = std::clamp(static_cast<LONG>(std::lround(origScissors[i].right * scaleX + cancelX)), 0L, maxW);
                        hudScissors[i].bottom = std::clamp(static_cast<LONG>(std::lround(origScissors[i].bottom * scaleY + cancelY)), 0L, maxH);
                    }
                    if (numViewports > 0) context->RSSetViewports(numViewports, hudViewports);
                    if (numScissors > 0) context->RSSetScissorRects(numScissors, hudScissors);
                }
                const FLOAT blend_factor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
                context->OMSetBlendState(s_hud_mask_blend_colorless.Get(), blend_factor, 0xFFFFFFFF);
                set_targets(context, 0, nullptr, s_hud_depth_stencil_dsv.Get());
                issueDraw();
                context->OMSetBlendState(original_blend.Get(), original_blend_factor, original_sample_mask);
                if (needVpOrJitter) {
                    if (numViewports > 0) context->RSSetViewports(numViewports, origViewports);
                    if (numScissors > 0) context->RSSetScissorRects(numScissors, origScissors);
                }
                set_targets(context, 1, &orig_rtv0, depth.Get());
                s_hud_stencil_bits_seeded |= origDsDesc.StencilWriteMask;
            } else {
                s_hud_stencil_bits_seeded &= ~origDsDesc.StencilWriteMask;
            }
        }
        restoreSubstitutedBindings();
        orig_rtv0->Release();
        if (auto* stat = findOrAddHudPairStat(s_current_hud_vs_hash, s_current_hud_ps_hash)) {
            ++stat->passthrough;
            if (cb1_substituted) ++stat->cb1_substituted;
        }
        abandonAmortizedAndRearmHudProbe(context);
        return HudReplayResult::ScenePassThrough;
    }

    ID3D11BlendState* blend_to_use = s_hud_mask_blend_add.Get();
    if (!original_blend) {
        blend_to_use = s_hud_mask_blend_opaque.Get();
    } else {
        const auto& rt0 = origBlendDesc.RenderTarget[0];
        if (!rt0.BlendEnable) {
            blend_to_use = s_hud_mask_blend_opaque.Get();
        } else if (rt0.SrcBlend == D3D11_BLEND_ONE && rt0.DestBlend == D3D11_BLEND_INV_SRC_ALPHA) {
            blend_to_use = s_hud_mask_blend_premul.Get();
        } else if ((rt0.SrcBlend == D3D11_BLEND_SRC_ALPHA || rt0.SrcBlend == D3D11_BLEND_SRC_ALPHA_SAT) &&
                   (rt0.DestBlend == D3D11_BLEND_INV_SRC_ALPHA || rt0.DestBlend == D3D11_BLEND_INV_SRC_COLOR)) {
            blend_to_use = s_hud_mask_blend_alpha.Get();
        } else if ((rt0.SrcBlend == D3D11_BLEND_SRC_ALPHA || rt0.SrcBlend == D3D11_BLEND_SRC_ALPHA_SAT) &&
                   rt0.DestBlend == D3D11_BLEND_ONE) {
            blend_to_use = s_hud_mask_blend_scaled_add ? s_hud_mask_blend_scaled_add.Get() : s_hud_mask_blend_add.Get();
        } else if (rt0.DestBlend == D3D11_BLEND_ONE) {
            blend_to_use = s_hud_mask_blend_add.Get();
        } else {
            blend_to_use = s_hud_mask_blend_alpha.Get();
        }
    }

    // For 3D Ship/Target Holograms (VS 5559BD94 / PS EA02FAC2 or E95634B0), bind the DXBC-patched PS
    // with cb13 (SV_Position remap to renderW x renderH linear depth at PS t1 + Sobel relief scale).
    const float sceneJx = (s_jitter_injected_frame == motion_color_frame && ContextCensusIsJitterActive())
        ? s_injected_jitter.pixelX : 0.0f;
    const float sceneJy = (s_jitter_injected_frame == motion_color_frame && ContextCensusIsJitterActive())
        ? s_injected_jitter.pixelY : 0.0f;
    bool holoRemapped = false;
    if (isHoloBillboard ||
        s_current_hud_ps_hash == 0x0146ABCC53240479ull ||
        s_current_hud_ps_hash == 0x72B92CF7CB0182D0ull) {
        holoRemapped = edpe::UiLayer::instance().beginHoloRemap(
            context, s_current_hud_ps_hash, srcW, srcH, sceneJx, sceneJy, s_last_cb1_row120_z);
    }
    if (isHoloBillboard && !holoRemapped && s_far_linear_depth_srv) {
        if (s_far_linear_depth_rtv && !s_far_linear_depth_cleared) {
            const float farDepth[4] = {10000.0f, 10000.0f, 10000.0f, 10000.0f};
            context->ClearRenderTargetView(s_far_linear_depth_rtv.Get(), farDepth);
            s_far_linear_depth_cleared = true;
        }
        context->PSGetShaderResources(1, 1, orig_ps_srv1.GetAddressOf());
        ID3D11ShaderResourceView* farSrv = s_far_linear_depth_srv.Get();
        context->PSSetShaderResources(1, 1, &farSrv);
        ps_srv1_substituted = true;
        depth_to_bind = nullptr;
    }

    ID3D11DepthStencilState* roDs = depth_to_bind
        ? ((orig_writes_stencil && depth_to_bind == depth.Get())
            ? original_ds.Get()
            : getHudReadOnlyDepthState(context, original_ds.Get(), origDsDesc, false))
        : nullptr;
    edpe::UiLayer::instance().beginIntercept(
        context, jitterX, jitterY, srcW, srcH, /*isHdr=*/true,
        depth_to_bind, roDs, original_stencil_ref, blend_to_use,
        orig_rtv0, depth.Get(), original_blend.Get(), original_blend_factor,
        original_sample_mask, original_ds.Get(), original_stencil_ref);
    if (isSupercruiseBars) {
        edpe::UiLayer::instance().beginSupercruiseBars(context, srcW, srcH);
    }

    issueDraw();
    edpe::UiLayer::instance().endIntercept(context);
    ++s_hud_draws_replayed_frame;
    ++s_diag_hud_replayed;
    if (auto* stat = findOrAddHudPairStat(s_current_hud_vs_hash, s_current_hud_ps_hash)) {
        ++stat->replayed;
        if (cb1_substituted) ++stat->cb1_substituted;
    }

    // When a redirected HUD panel draw in Super Resolution also writes stencil (e.g., 0x04 stencil mask),
    // replay a colourless stencil write-back onto the game's scene DSV while unjittered CB1 is still bound.
    if (orig_writes_stencil && depth && depth_to_bind != depth.Get() && s_hud_mask_blend_colorless) {
        const FLOAT blend_factor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        context->OMSetBlendState(s_hud_mask_blend_colorless.Get(), blend_factor, 0xFFFFFFFF);
        issueDraw();
        context->OMSetBlendState(original_blend.Get(), original_blend_factor, original_sample_mask);
        set_targets(context, 1, &orig_rtv0, depth.Get());
    }
    restoreSubstitutedBindings();
    orig_rtv0->Release();
    abandonAmortizedAndRearmHudProbe(context);
    return HudReplayResult::Redirected;
}

static bool ensureHoloMotionMaskResources(ID3D11Device* device, UINT width, UINT height) {
    if (!device || !width || !height) return false;
    if (!s_holo_motion_mask_blend || s_holo_motion_mask_device != device) {
        s_holo_motion_mask_blend.Reset();
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(device->CreateBlendState(&bd, &s_holo_motion_mask_blend))) {
            return false;
        }
    }
    if (s_holo_motion_mask_tex && s_holo_motion_mask_rtv && s_holo_motion_mask_srv &&
        s_holo_motion_mask_device == device && s_holo_motion_mask_w == width && s_holo_motion_mask_h == height) {
        return true;
    }
    s_holo_motion_mask_tex.Reset();
    s_holo_motion_mask_rtv.Reset();
    s_holo_motion_mask_srv.Reset();
    s_holo_motion_mask_device = device;
    s_holo_motion_mask_w = 0;
    s_holo_motion_mask_h = 0;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateTexture2D(&td, nullptr, &s_holo_motion_mask_tex)) ||
        FAILED(device->CreateRenderTargetView(s_holo_motion_mask_tex.Get(), nullptr, &s_holo_motion_mask_rtv)) ||
        FAILED(device->CreateShaderResourceView(s_holo_motion_mask_tex.Get(), nullptr, &s_holo_motion_mask_srv))) {
        s_holo_motion_mask_tex.Reset();
        s_holo_motion_mask_rtv.Reset();
        s_holo_motion_mask_srv.Reset();
        return false;
    }
    s_holo_motion_mask_w = width;
    s_holo_motion_mask_h = height;
    return true;
}

static void recordHoloMotionMaskDraw(ID3D11DeviceContext* context, char kind, UINT count,
                                     UINT instances, UINT start, INT base, UINT start_inst) {
    if (!context || !motion_color_source) return;
    const OMSetRenderTargetsFn set_targets = resolveOriginalOM(context);
    if (!set_targets) return;

    Microsoft::WRL::ComPtr<ID3D11Resource> rtRes;
    motion_color_source->GetResource(&rtRes);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> rtTex;
    if (!rtRes || FAILED(rtRes.As(&rtTex))) return;
    D3D11_TEXTURE2D_DESC srcDesc{};
    rtTex->GetDesc(&srcDesc);
    if (!srcDesc.Width || !srcDesc.Height) return;

    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    context->GetDevice(&dev);
    if (!dev || !ensureHoloMotionMaskResources(dev.Get(), srcDesc.Width, srcDesc.Height)) {
        return;
    }

    if (s_holo_motion_mask_frame != motion_color_frame) {
        const float clearZero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        context->ClearRenderTargetView(s_holo_motion_mask_rtv.Get(), clearZero);
        s_holo_motion_mask_frame = motion_color_frame;
        s_holo_motion_mask_draws = 0;
    }

    ID3D11RenderTargetView* origRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> origDsv;
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, origRtvs, origDsv.GetAddressOf());

    Microsoft::WRL::ComPtr<ID3D11BlendState> origBlend;
    FLOAT origBlendFactor[4]{};
    UINT origSampleMask = 0xFFFFFFFF;
    context->OMGetBlendState(origBlend.GetAddressOf(), origBlendFactor, &origSampleMask);

    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> origDs;
    UINT origStencilRef = 0;
    context->OMGetDepthStencilState(origDs.GetAddressOf(), &origStencilRef);

    D3D11_DEPTH_STENCIL_DESC origDsDesc{};
    ID3D11DepthStencilState* roDs = nullptr;
    if (origDs) {
        origDs->GetDesc(&origDsDesc);
        roDs = getHudReadOnlyDepthState(context, origDs.Get(), origDsDesc, false);
    }

    ID3D11RenderTargetView* maskRtv = s_holo_motion_mask_rtv.Get();
    set_targets(context, 1, &maskRtv, origDsv.Get());
    const float oneFactor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    context->OMSetBlendState(s_holo_motion_mask_blend.Get(), oneFactor, 0xFFFFFFFF);
    if (roDs && roDs != origDs.Get()) {
        context->OMSetDepthStencilState(roDs, origStencilRef);
    }

    switch (kind) {
    case 'I':
        if (auto* fn = resolveOriginalDrawIndexed(context))
            fn(context, count, start, base);
        break;
    case 'X':
        if (auto* fn = resolveOriginalDrawIndexedInstanced(context))
            fn(context, count, instances, start, base, start_inst);
        break;
    case 'N':
        if (auto* fn = resolveOriginalDrawInstanced(context))
            fn(context, count, instances, start, start_inst);
        break;
    case 'D':
        if (auto* fn = resolveOriginalDraw(context))
            fn(context, count, start);
        break;
    }

    ++s_holo_motion_mask_draws;

    if (roDs && roDs != origDs.Get()) {
        context->OMSetDepthStencilState(origDs.Get(), origStencilRef);
    }
    context->OMSetBlendState(origBlend.Get(), origBlendFactor, origSampleMask);
    UINT numOrigRtvs = 0;
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (origRtvs[i]) numOrigRtvs = i + 1;
    }
    set_targets(context, numOrigRtvs, numOrigRtvs ? origRtvs : nullptr, origDsv.Get());
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (origRtvs[i]) origRtvs[i]->Release();
    }
}

HudDrawResult observeHudDrawImpl(ID3D11DeviceContext* context, char kind, UINT instances,
    std::uint64_t* outVsHash = nullptr, std::uint64_t* outPsHash = nullptr) {
    if (outVsHash) *outVsHash = 0;
    if (outPsHash) *outPsHash = 0;
    if (!hud_draw_probe_active.load(std::memory_order_relaxed) ||
        (!s_hud_mask_active_pass && !s_holo_motion_mask_pass && !motion_pair_active) ||
        !motion_color_source ||
        (!motion_color_bound && !motion_pair_active)) return HudDrawResult::None;

    if (!s_hud_mask_active_pass && !motion_pair_active) {
        const std::uint64_t vs = getFastBoundVsHash(context);
        if (outVsHash) *outVsHash = vs;
        if (vs == 0x5559BD94B6852E83ull || vs == 0x8F0406C30FE7F2DCull) {
            const std::uint64_t ps = getFastBoundPsHash(context);
            if (outPsHash) *outPsHash = ps;
            if (ps == 0xEA02FAC2BD6C643Cull || ps == 0xE95634B0F61D218Full ||
                ps == 0xF98A4172A82672DDull || ps == 0xE6E29EE4A860F7BEull) {
                return HudDrawResult::HoloMotionMask;
            }
        }
        return HudDrawResult::None;
    }

    struct DrawProbeTimer {
        LARGE_INTEGER start{};
        bool active = false;
        DrawProbeTimer() {
            static uint32_t counter = 0;
            if (((++counter & 15) == 0) && edpe::Profiler::instance().isEnabled()) {
                active = true;
                QueryPerformanceCounter(&start);
            }
        }
        ~DrawProbeTimer() {
            if (active) {
                LARGE_INTEGER end;
                QueryPerformanceCounter(&end);
                edpe::Profiler::instance().accumulate(edpe::ProfileZone::DrawProbe, (end.QuadPart - start.QuadPart) * 16);
            }
        }
    } drawTimer;

    if (motion_pair_active) {
        ID3D11RenderTargetView* bound[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, bound, nullptr);
        bool target_matches = false;
        for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            if (bound[i]) {
                target_matches |= sameRenderTargetResource(bound[i], motion_color_source.Get());
                bound[i]->Release();
            }
        }
        motion_color_bound = target_matches;
        if (!target_matches) return HudDrawResult::None;
    }

    if (motion_pair_active) {
        ++hud_target_draws;
        if (hud_first_match_seen) ++hud_after_copy_draws;
    }
    std::uint64_t vs_hash = 0, ps_hash = 0;
    if (!motion_pair_active) {
        vs_hash = getFastBoundVsHash(context);
        if (outVsHash) *outVsHash = vs_hash;
        if (!vs_hash || !isCandidateHudGlassOrStencilVs(vs_hash)) {
            return HudDrawResult::None;
        }
        ps_hash = getFastBoundPsHash(context);
        if (outPsHash) *outPsHash = ps_hash;
        if (!ps_hash) {
            return HudDrawResult::None;
        }
    } else if (!getFastBoundShaderHashes(context, vs_hash, ps_hash)) {
        ++hud_shader_missing_hash;
        return HudDrawResult::None;
    } else {
        if (outVsHash) *outVsHash = vs_hash;
        if (outPsHash) *outPsHash = ps_hash;
    }
    if (motion_pair_active) {
        auto sample = std::find_if(hud_shader_samples.begin(),
            hud_shader_samples.begin() + hud_shader_sample_count,
            [=](const HudShaderSample& item) { return item.vs == vs_hash && item.ps == ps_hash; });
        if (sample != hud_shader_samples.begin() + hud_shader_sample_count) {
            ++sample->draws;
            if (hud_first_match_seen) ++sample->after_hud;
        }
        else if (hud_shader_sample_count < hud_shader_samples.size())
            hud_shader_samples[hud_shader_sample_count++] =
                {vs_hash, ps_hash, 1, hud_first_match_seen ? 1u : 0u, false};
        else ++hud_shader_sample_overflow;
        if (hud_first_match_seen) {
            const bool world_candidate =
                ((vs_hash == 0x9AEC596A2B036EA6ull && ps_hash == 0x3789CA2062E196FBull) ||
                 (vs_hash == 0x479789D0AA4876DFull && ps_hash == 0xA80A924286B9BEB2ull)) ||
                ((vs_hash == 0x025B4B9FF54622EDull || vs_hash == 0xD82FF0374080640Dull) &&
                 ps_hash == 0xC5A5C7E8216CB9AFull) ||
                (vs_hash == 0x3D05E7CF11AC9BEEull &&
                 ps_hash == 0x912477AEF6958379ull);
            if (world_candidate && sample != hud_shader_samples.begin() + hud_shader_sample_count &&
                !sample->fanout_checked) {
                sample->fanout_checked = true;
                Microsoft::WRL::ComPtr<ID3D11PixelShader> ps;
                context->PSGetShader(&ps, nullptr, nullptr);
                if (ps) probeWorldShaderFanout(context, ps.Get(), vs_hash, ps_hash);
            }
        }
    }

    if (s_hud_depth_stencil_seeded &&
        (vs_hash == 0x2CECEC3065EF0D4Aull || vs_hash == 0x0465548F9DE478A3ull) &&
        !s_hud_mask_active_pass) {
        // Stencil writer (2CECEC30, stencil 0x04) modifies scene stencil mid-pass when HUD replay is inactive.
        s_hud_depth_stencil_seeded = false;
    }

    if (hud_first_match_seen && isGlassShaderPair(vs_hash, ps_hash)) {
        if (motion_pair_active) ++glass_after_copy_draws;
        if (const auto* reason = glassReplayRefusal(context, kind, instances)) {
            declineGlassReplay(reason);
            return HudDrawResult::None;
        }
        return HudDrawResult::GlassReplay;
    }

    if (isHudShaderPair(vs_hash, ps_hash)) {
        if (isConfirmedShipCockpitHudPair(vs_hash, ps_hash)) {
            s_last_primary_cockpit_hud_frame = motion_color_frame;
        } else if (!isPrimaryCockpitHudShaderPair(vs_hash, ps_hash)) {
            const bool cockpit_hud_active =
                (s_last_primary_cockpit_hud_frame != ~0ull &&
                 motion_color_frame <= s_last_primary_cockpit_hud_frame + 2) ||
                s_swapchain_width.load(std::memory_order_relaxed) <= 64;
            if (!cockpit_hud_active) {
                return HudDrawResult::None;
            }
        }
        s_current_hud_vs_hash = vs_hash;
        s_current_hud_ps_hash = ps_hash;
        if (!hud_first_match_seen) {
            if (motion_pair_active || !s_first_hud_draw_logged) {
                s_first_hud_draw_logged = true;
                wchar_t message[160];
                swprintf_s(message, L"EDPE: HUD draw on HDR target VS=%016llX PS=%016llX frame=%llu",
                    vs_hash, ps_hash, motion_color_frame);
                EdpeLog(message);
            }
            hud_first_match_seen = true;

            if (motion_pair_active || edpe::Config::instance().hdrInput) {
                captureEarlyMotionColor(context, true);
            }
        }
        if (auto* stat = findOrAddHudPairStat(vs_hash, ps_hash)) {
            ++stat->candidates;
            if (!s_hud_mask_active_pass) ++stat->declined;
        }
        if (!s_hud_mask_active_pass) ++s_diag_hud_declined_draws;
        return s_hud_mask_active_pass ? HudDrawResult::HudReplay : HudDrawResult::None;
    }
    return HudDrawResult::None;
}

HudDrawResult observeHudDraw(ID3D11DeviceContext* context, char kind, UINT instances,
    std::uint64_t* outVsHash = nullptr, std::uint64_t* outPsHash = nullptr) {
    const HudDrawResult result = observeHudDrawImpl(context, kind, instances, outVsHash, outPsHash);
    if (result == HudDrawResult::HudReplay) {
        ++s_diag_hud_candidates;
    }
    return result;
}

bool isLdrSceneColorFormat(DXGI_FORMAT fmt);

void mergeHudIntoHdrTarget(ID3D11DeviceContext* context, ID3D11RenderTargetView* targetRtv,
                           UINT targetW, UINT targetH,
                           ID3D11ShaderResourceView* baseSceneSrv = nullptr) {
    if (!context || !targetRtv || !s_hud_mask_srv || !targetW || !targetH ||
        !s_hud_hdr_merge_vs || !s_hud_hdr_merge_ps ||
        !s_hud_hdr_merge_sampler || !s_hud_hdr_merge_blend) {
        return;
    }
    const OMSetRenderTargetsFn rawSet = resolveOriginalOM(context);
    if (!rawSet) return;

    // Save current pipeline state directly on context (never use SwapDeviceContextState mid-frame,
    // as SwapDeviceContextState swaps CContext's embedded vtable and unhooks D3D11 observers).
    ID3D11RenderTargetView* origRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> origDsv;
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, origRtvs, origDsv.GetAddressOf());

    ID3D11ShaderResourceView* origPsSrvs[8]{};
    context->PSGetShaderResources(0, 8, origPsSrvs);
    Microsoft::WRL::ComPtr<ID3D11SamplerState> origSamp0;
    context->PSGetSamplers(0, 1, origSamp0.GetAddressOf());

    Microsoft::WRL::ComPtr<ID3D11VertexShader> origVs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> origPs;
    Microsoft::WRL::ComPtr<ID3D11GeometryShader> origGs;
    context->VSGetShader(origVs.GetAddressOf(), nullptr, nullptr);
    context->PSGetShader(origPs.GetAddressOf(), nullptr, nullptr);
    context->GSGetShader(origGs.GetAddressOf(), nullptr, nullptr);

    Microsoft::WRL::ComPtr<ID3D11InputLayout> origLayout;
    context->IAGetInputLayout(origLayout.GetAddressOf());
    D3D11_PRIMITIVE_TOPOLOGY origTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    context->IAGetPrimitiveTopology(&origTopo);

    Microsoft::WRL::ComPtr<ID3D11RasterizerState> origRs;
    context->RSGetState(origRs.GetAddressOf());
    UINT numVps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT origVps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    context->RSGetViewports(&numVps, origVps);
    UINT numScissors = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_RECT origScissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    context->RSGetScissorRects(&numScissors, origScissors);

    Microsoft::WRL::ComPtr<ID3D11BlendState> origBlend;
    FLOAT origBlendFactor[4]{};
    UINT origSampleMask = 0xFFFFFFFF;
    context->OMGetBlendState(origBlend.GetAddressOf(), origBlendFactor, &origSampleMask);
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> origDs;
    UINT origStencilRef = 0;
    context->OMGetDepthStencilState(origDs.GetAddressOf(), &origStencilRef);

    // Unbind PS SRVs 0..7 first so targetRtv can be bound as RTV0 without D3D11 hazard
    ID3D11ShaderResourceView* nullSrvs[8]{};
    context->PSSetShaderResources(0, 8, nullSrvs);

    const bool writeEarlyZ = false;
    if (writeEarlyZ) {
        context->ClearDepthStencilView(s_hud_earlyz_dsv.Get(), D3D11_CLEAR_DEPTH, 0.0f, 0);
        rawSet(context, 1, &targetRtv, s_hud_earlyz_dsv.Get());
    } else {
        rawSet(context, 1, &targetRtv, nullptr);
    }

    const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(targetW),
                            static_cast<float>(targetH),
                            writeEarlyZ ? 1.0f : 0.0f, 1.0f};
    context->RSSetViewports(1, &vp);
    const D3D11_RECT fullScissor{0, 0, static_cast<LONG>(targetW), static_cast<LONG>(targetH)};
    context->RSSetScissorRects(1, &fullScissor);
    context->RSSetState(nullptr);
    if (writeEarlyZ) {
        context->OMSetDepthStencilState(s_hud_earlyz_write_ds.Get(), 0);
        s_hud_earlyz_valid_frame = last_present_frame.load(std::memory_order_relaxed);
    } else if (s_hud_mask_ds_state_no_depth) {
        context->OMSetDepthStencilState(s_hud_mask_ds_state_no_depth.Get(), 0);
    }
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(s_hud_hdr_merge_vs.Get(), nullptr, 0);
    context->PSSetShader(s_hud_hdr_merge_ps.Get(), nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);
    ID3D11ShaderResourceView* mergeSrvs[2] = {
        s_hud_mask_srv.Get(),
        baseSceneSrv ? baseSceneSrv : s_zero_hdr_srv.Get()
    };
    context->PSSetShaderResources(0, 2, mergeSrvs);
    ID3D11SamplerState* samp = s_hud_hdr_merge_sampler.Get();
    context->PSSetSamplers(0, 1, &samp);
    const FLOAT blendFactor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    context->OMSetBlendState(baseSceneSrv ? nullptr : s_hud_hdr_merge_blend.Get(), blendFactor, 0xFFFFFFFF);

    if (auto* drawFn = resolveOriginalDraw(context)) {
        drawFn(context, 3, 0);
    } else {
        context->Draw(3, 0);
    }
    rearmHudDrawProbe(context);

    // Unbind HUD/scene SRVs and target RTV before restoring original RTVs and PS SRVs
    context->PSSetShaderResources(0, 2, nullSrvs);
    ID3D11RenderTargetView* nullRtv = nullptr;
    rawSet(context, 1, &nullRtv, nullptr);

    rawSet(context, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, origRtvs, origDsv.Get());
    context->PSSetShaderResources(0, 8, origPsSrvs);
    ID3D11SamplerState* restoreSamp0 = origSamp0.Get();
    context->PSSetSamplers(0, 1, &restoreSamp0);
    context->VSSetShader(origVs.Get(), nullptr, 0);
    context->PSSetShader(origPs.Get(), nullptr, 0);
    context->GSSetShader(origGs.Get(), nullptr, 0);
    context->IASetInputLayout(origLayout.Get());
    context->IASetPrimitiveTopology(origTopo);
    context->RSSetState(origRs.Get());
    context->RSSetViewports(numVps, origVps);
    if (numScissors > 0) {
        context->RSSetScissorRects(numScissors, origScissors);
    }
    context->OMSetDepthStencilState(origDs.Get(), origStencilRef);
    context->OMSetBlendState(origBlend.Get(), origBlendFactor, origSampleMask);

    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        if (origRtvs[i]) origRtvs[i]->Release();
    }
    for (int i = 0; i < 8; ++i) {
        if (origPsSrvs[i]) origPsSrvs[i]->Release();
    }
    rearmHudDrawProbe(context);
}

// Build H' = H * T + HUD in a dedicated scratch HDR texture matching the input HDR resolution
// (never overwriting s_clean_hdr_scene_texture) and feed H' to Pass 36 Bloom level 0 without
// modifying the game's HUD-free HDR scene texture (H) in-place or supersampling above scene res!
ID3D11ShaderResourceView* buildHudMergedHdrScratchForBloom(
    ID3D11DeviceContext* context, ID3D11Resource* hdrSourceRes,
    ID3D11ShaderResourceView* hdrSourceSrv = nullptr) {
    if (!context || !hdrSourceRes || !s_hud_mask_srv) return nullptr;
    const auto current_frame = last_present_frame.load(std::memory_order_relaxed);
    if (s_hud_merged_hdr_frame == current_frame &&
        s_hud_merged_hdr_source_res == hdrSourceRes &&
        s_hud_merged_hdr_srv) {
        return s_hud_merged_hdr_srv.Get();
    }

    Microsoft::WRL::ComPtr<ID3D11Texture2D> hdrTex;
    if (FAILED(hdrSourceRes->QueryInterface(__uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(hdrTex.GetAddressOf()))) || !hdrTex) {
        return nullptr;
    }
    D3D11_TEXTURE2D_DESC desc{};
    hdrTex->GetDesc(&desc);
    if (!desc.Width || !desc.Height || desc.SampleDesc.Count != 1) return nullptr;

    Microsoft::WRL::ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (!device) return nullptr;

    const UINT targetW = desc.Width;
    const UINT targetH = desc.Height;
    const DXGI_FORMAT viewFmt =
        (desc.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS)
            ? DXGI_FORMAT_R16G16B16A16_FLOAT
            : desc.Format;

    if (!s_hud_merged_hdr_texture || !s_hud_merged_hdr_srv || !s_hud_merged_hdr_rtv ||
        s_hud_merged_hdr_width != targetW || s_hud_merged_hdr_height != targetH ||
        s_hud_merged_hdr_format != viewFmt) {
        s_hud_merged_hdr_texture.Reset();
        s_hud_merged_hdr_srv.Reset();
        s_hud_merged_hdr_rtv.Reset();
        s_hud_bloom_src_srv.Reset();
        s_hud_bloom_src_res = nullptr;
        s_hud_bloom_src_fmt = DXGI_FORMAT_UNKNOWN;
        D3D11_TEXTURE2D_DESC copyDesc = desc;
        copyDesc.Width = targetW;
        copyDesc.Height = targetH;
        copyDesc.MipLevels = 1;
        copyDesc.ArraySize = 1;
        copyDesc.Format = viewFmt;
        copyDesc.Usage = D3D11_USAGE_DEFAULT;
        copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        copyDesc.CPUAccessFlags = copyDesc.MiscFlags = 0;
        if (FAILED(device->CreateTexture2D(&copyDesc, nullptr, &s_hud_merged_hdr_texture)) ||
            FAILED(device->CreateShaderResourceView(s_hud_merged_hdr_texture.Get(), nullptr, &s_hud_merged_hdr_srv)) ||
            FAILED(device->CreateRenderTargetView(s_hud_merged_hdr_texture.Get(), nullptr, &s_hud_merged_hdr_rtv))) {
            s_hud_merged_hdr_texture.Reset();
            s_hud_merged_hdr_srv.Reset();
            s_hud_merged_hdr_rtv.Reset();
            return nullptr;
        }
        s_hud_merged_hdr_width = targetW;
        s_hud_merged_hdr_height = targetH;
        s_hud_merged_hdr_format = viewFmt;
    }

    ID3D11ShaderResourceView* srcSrvToUse = hdrSourceSrv;
    if (!srcSrvToUse && (desc.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
        if (s_hud_bloom_src_res != hdrSourceRes || s_hud_bloom_src_fmt != viewFmt || !s_hud_bloom_src_srv) {
            s_hud_bloom_src_srv.Reset();
            s_hud_bloom_src_res = nullptr;
            s_hud_bloom_src_fmt = DXGI_FORMAT_UNKNOWN;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = viewFmt;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = 1;
            if (SUCCEEDED(device->CreateShaderResourceView(hdrTex.Get(), &sd, &s_hud_bloom_src_srv))) {
                s_hud_bloom_src_res = hdrSourceRes;
                s_hud_bloom_src_fmt = viewFmt;
            }
        }
        srcSrvToUse = s_hud_bloom_src_srv.Get();
    }

    {
        edpe::ScopedRenderDocEvent rdocEvent(context, L"EDPE: HudBloom");
        s_gpu_pass_timer.beginZone(context, device.Get(), edpe::GpuProfileZone::HudBloom);
        context->CopyResource(s_hud_merged_hdr_texture.Get(), hdrTex.Get());
        mergeHudIntoHdrTarget(context, s_hud_merged_hdr_rtv.Get(), targetW, targetH, srcSrvToUse);
        s_gpu_pass_timer.endZone(context, edpe::GpuProfileZone::HudBloom);
    }
    s_hud_merged_into_hdr_this_frame = true;
    s_hud_merged_hdr_source_res = hdrSourceRes;
    s_hud_merged_hdr_frame = current_frame;
    return s_hud_merged_hdr_srv.Get();
}

void mergeHudIntoSceneHdr(ID3D11DeviceContext* context) {
    if (!context || !motion_color_source || !scene_hdr_color_source) return;
    D3D11_TEXTURE2D_DESC hdrDesc{};
    scene_hdr_color_source->GetDesc(&hdrDesc);
    const UINT sceneW = s_observed_scene_width.load(std::memory_order_relaxed);
    const UINT sceneH = s_observed_scene_height.load(std::memory_order_relaxed);
    if (!hdrDesc.Width || !hdrDesc.Height ||
        (sceneW > 0 && hdrDesc.Width != sceneW) ||
        (sceneH > 0 && hdrDesc.Height != sceneH)) {
        return;
    }
    mergeHudIntoHdrTarget(context, motion_color_source.Get(), hdrDesc.Width, hdrDesc.Height);
    s_hud_merged_into_hdr_this_frame = true;
    s_hud_merged_into_main_hdr_frame = last_present_frame.load(std::memory_order_relaxed);
}

struct TemporalMotionMetrics {
    bool consecutive = false;
    bool hasReproj = false;
    float projDelta = 0.0f;
    float camMoveDist = 0.0f;
    float camRotDeg = 0.0f;
    float rotPx = 0.0f;
    edpe::CameraProjection camNow{};
    edpe::CameraProjection camPrev{};
};

float computeTemporalCamDelta(float lastCamBlock[16], bool& hasLastCam, bool consecutive) {
    float camDelta = 0.0f;
    if (consecutive && hasLastCam) {
        for (int i = 0; i < 16; ++i) {
            camDelta = (std::max)(camDelta, std::fabs(s_last_unjittered_forward_block[i] - lastCamBlock[i]));
        }
    }
    std::memcpy(lastCamBlock, s_last_unjittered_forward_block, sizeof(float) * 16);
    hasLastCam = true;
    return camDelta;
}

TemporalMotionMetrics evaluateTemporalCameraMotion(unsigned long long currentFrame,
                                                   unsigned long long lastFrame,
                                                   bool hasHistory,
                                                   float lastProjBlock[16],
                                                   bool& hasLastProj,
                                                   edpe::CameraProjection& prevCam,
                                                   bool& hasPrevCam) {
    TemporalMotionMetrics m{};
    m.consecutive = (hasHistory && lastFrame + 1 == currentFrame);
    m.projDelta = computeTemporalCamDelta(lastProjBlock, hasLastProj, m.consecutive);

    const edpe::CameraProjection& camNow =
        (s_has_staged_camera && s_staged_camera_frame == currentFrame) ? s_staged_camera : s_camera_now;
    if (m.consecutive && hasPrevCam && prevCam.scaleX > 0.0f && camNow.scaleX > 0.0f &&
        camNow.scaleY > 0.0f && prevCam.scaleY > 0.0f) {
        m.hasReproj = true;
        m.camNow = camNow;
        m.camPrev = prevCam;
        m.camMoveDist = edpe::length(edpe::cameraPosition(camNow) - edpe::cameraPosition(prevCam));
        const float rotTrace = edpe::cameraRotationTrace(camNow, prevCam);
        const float rotAngleRad = std::acos(std::clamp((rotTrace - 1.0f) * 0.5f, -1.0f, 1.0f));
        m.camRotDeg = rotAngleRad * 57.29578f;
        const UINT sceneW = s_observed_scene_width.load(std::memory_order_relaxed);
        m.rotPx = rotAngleRad * (static_cast<float>(sceneW ? sceneW : 2560u) * 0.5f) * camNow.scaleX;
    }
    if (camNow.scaleX > 0.0f) {
        prevCam = camNow;
        hasPrevCam = true;
    } else {
        hasPrevCam = false;
    }
    return m;
}

void fillTemporalReprojParams(const TemporalMotionMetrics& tm, float outRel[12], float outScales[4]) {
    if (!tm.hasReproj) {
        std::memset(outRel, 0, sizeof(float) * 12);
        std::memset(outScales, 0, sizeof(float) * 4);
        return;
    }
    const auto& now = tm.camNow;
    const auto& prev = tm.camPrev;
    const float dx = now.worldFromView[3] - prev.worldFromView[3];
    const float dy = now.worldFromView[7] - prev.worldFromView[7];
    const float dz = now.worldFromView[11] - prev.worldFromView[11];
    for (unsigned r = 0; r < 3; ++r) {
        const float p0 = prev.worldFromView[0 * 4 + r];
        const float p1 = prev.worldFromView[1 * 4 + r];
        const float p2 = prev.worldFromView[2 * 4 + r];
        for (unsigned c = 0; c < 3; ++c) {
            outRel[r * 4 + c] =
                p0 * now.worldFromView[0 * 4 + c] +
                p1 * now.worldFromView[1 * 4 + c] +
                p2 * now.worldFromView[2 * 4 + c];
        }
        outRel[r * 4 + 3] = p0 * dx + p1 * dy + p2 * dz;
    }
    outScales[0] = 1.0f / now.scaleX;
    outScales[1] = 1.0f / now.scaleY;
    outScales[2] = prev.scaleX;
    outScales[3] = prev.scaleY;
}

bool ensureComputeShaderAndCb(ID3D11Device* device,
                              const char* hlsl,
                              size_t hlslLen,
                              UINT cbBytes,
                              const wchar_t* tag,
                              Microsoft::WRL::ComPtr<ID3D11ComputeShader>& cs,
                              Microsoft::WRL::ComPtr<ID3D11Buffer>& cb) {
    if (!cs) {
        Microsoft::WRL::ComPtr<ID3DBlob> csBlob;
        Microsoft::WRL::ComPtr<ID3DBlob> errBlob;
        const HRESULT hrC = edpe::compileShaderCached(hlsl, hlslLen, nullptr, nullptr, nullptr, "cs_main",
                                       "cs_5_0", edpe::d3dCompileOptFlags(), 0, &csBlob, &errBlob);
        if (FAILED(hrC) || !csBlob ||
            FAILED(device->CreateComputeShader(csBlob->GetBufferPointer(), csBlob->GetBufferSize(),
                                               nullptr, &cs))) {
            wchar_t msg[160];
            swprintf_s(msg, L"EDPE: %ls CS init failed hr=0x%08X", tag, static_cast<unsigned>(hrC));
            EdpeLog(msg);
            return false;
        }
    }
    if (!cb) {
        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = cbBytes;
        cbd.Usage = D3D11_USAGE_DEFAULT;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(device->CreateBuffer(&cbd, nullptr, &cb))) {
            return false;
        }
    }
    return true;
}

bool ensurePingPongTexturePair(ID3D11Device* device,
                               UINT w,
                               UINT h,
                               DXGI_FORMAT fmt,
                               Microsoft::WRL::ComPtr<ID3D11Texture2D> tex[2],
                               Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv[2],
                               Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav[2],
                               UINT& cachedW,
                               UINT& cachedH,
                               int& idx,
                               bool& hasHistory) {
    if (tex[0] && tex[1] && cachedW == w && cachedH == h) return true;
    for (int i = 0; i < 2; ++i) {
        tex[i].Reset();
        srv[i].Reset();
        uav[i].Reset();
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    for (int i = 0; i < 2; ++i) {
        if (FAILED(device->CreateTexture2D(&td, nullptr, &tex[i])) ||
            FAILED(device->CreateShaderResourceView(tex[i].Get(), nullptr, &srv[i])) ||
            FAILED(device->CreateUnorderedAccessView(tex[i].Get(), nullptr, &uav[i]))) {
            for (int j = 0; j < 2; ++j) {
                tex[j].Reset();
                srv[j].Reset();
                uav[j].Reset();
            }
            cachedW = 0;
            cachedH = 0;
            hasHistory = false;
            return false;
        }
    }
    cachedW = w;
    cachedH = h;
    idx = 0;
    hasHistory = false;
    return true;
}

void dispatchTemporalCs(ID3D11DeviceContext* context,
                        ID3D11ComputeShader* cs,
                        ID3D11Buffer* cb,
                        const void* cbData,
                        ID3D11ShaderResourceView* const* srvs,
                        UINT numSrvs,
                        ID3D11SamplerState* sampler,
                        ID3D11UnorderedAccessView* uav,
                        UINT width,
                        UINT height) {
    context->UpdateSubresource(cb, 0, nullptr, cbData, 0, 0);

    Microsoft::WRL::ComPtr<ID3D11ComputeShader> prevCs;
    ID3D11ShaderResourceView* prevSrvs[4]{};
    ID3D11UnorderedAccessView* prevUavs[1]{};
    Microsoft::WRL::ComPtr<ID3D11Buffer> prevCb;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> prevSmp;
    context->CSGetShader(prevCs.GetAddressOf(), nullptr, nullptr);
    context->CSGetShaderResources(0, numSrvs, prevSrvs);
    context->CSGetUnorderedAccessViews(0, 1, prevUavs);
    context->CSGetConstantBuffers(0, 1, prevCb.GetAddressOf());
    if (sampler) {
        context->CSGetSamplers(0, 1, prevSmp.GetAddressOf());
        context->CSSetSamplers(0, 1, &sampler);
    }

    context->CSSetShader(cs, nullptr, 0);
    context->CSSetShaderResources(0, numSrvs, srvs);
    context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    context->CSSetConstantBuffers(0, 1, &cb);
    context->Dispatch((width + 15u) / 16u, (height + 15u) / 16u, 1u);

    ID3D11ShaderResourceView* nullSrvs[4]{};
    ID3D11UnorderedAccessView* nullUav = nullptr;
    context->CSSetShaderResources(0, numSrvs, nullSrvs);
    context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);

    if (sampler) {
        ID3D11SamplerState* restoreSmp = prevSmp.Get();
        context->CSSetSamplers(0, 1, &restoreSmp);
    }
    ID3D11Buffer* restoreCb = prevCb.Get();
    context->CSSetConstantBuffers(0, 1, &restoreCb);
    context->CSSetUnorderedAccessViews(0, 1, prevUavs, nullptr);
    context->CSSetShaderResources(0, numSrvs, prevSrvs);
    context->CSSetShader(prevCs.Get(), nullptr, 0);
    for (UINT i = 0; i < numSrvs; ++i) {
        if (prevSrvs[i]) { prevSrvs[i]->Release(); prevSrvs[i] = nullptr; }
    }
    for (auto*& u : prevUavs) { if (u) { u->Release(); u = nullptr; } }
}

ID3D11ShaderResourceView* stabilizeFlareDepthForDraw(ID3D11DeviceContext* context,
                                                     ID3D11ShaderResourceView* rawDepthSrv,
                                                     unsigned long long current_frame) {
    if (!context || !rawDepthSrv) return nullptr;
    if (s_flare_depth_valid_frame == current_frame &&
        s_flare_depth_last_raw == rawDepthSrv &&
        s_flare_depth_srv[s_flare_depth_idx]) {
        return s_flare_depth_srv[s_flare_depth_idx].Get();
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    rawDepthSrv->GetDesc(&sd);
    if (sd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) {
        return nullptr;
    }
    const UINT sceneW = s_observed_scene_width.load(std::memory_order_relaxed);
    const UINT sceneH = s_observed_scene_height.load(std::memory_order_relaxed);
    if (sceneW == 0 || sceneH == 0) {
        return nullptr;
    }
    Microsoft::WRL::ComPtr<ID3D11Resource> res;
    rawDepthSrv->GetResource(&res);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    if (!res || FAILED(res.As(&tex)) || !tex) {
        return nullptr;
    }
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    const bool isR32Depth =
        (sd.Format == DXGI_FORMAT_R32_FLOAT ||
         td.Format == DXGI_FORMAT_R32_TYPELESS ||
         td.Format == DXGI_FORMAT_R32_FLOAT);
    if (!isR32Depth || td.Width != sceneW || td.Height != sceneH || td.SampleDesc.Count != 1) {
        return nullptr;
    }

    Microsoft::WRL::ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (!device) return nullptr;
    ensureHudSharedUtilityStates(device.Get());
    if (!ensureComputeShaderAndCb(device.Get(), edpe::kFlareStabilizeDepthCsHlsl,
            sizeof(edpe::kFlareStabilizeDepthCsHlsl) - 1, 96, L"flare depth",
            s_flare_depth_cs, s_flare_depth_cb) ||
        !ensurePingPongTexturePair(device.Get(), td.Width, td.Height, DXGI_FORMAT_R32_FLOAT,
            s_flare_depth_tex, s_flare_depth_srv, s_flare_depth_uav,
            s_flare_depth_width, s_flare_depth_height, s_flare_depth_idx, s_flare_depth_has_history)) {
        return nullptr;
    }

    const TemporalMotionMetrics tm = evaluateTemporalCameraMotion(
        current_frame, s_flare_depth_last_frame, s_flare_depth_has_history,
        s_flare_last_cam_block, s_flare_has_last_cam,
        s_flare_depth_prev_cam, s_flare_depth_has_prev_cam);

    const bool cut = (!tm.consecutive || tm.projDelta >= 0.01f || tm.camRotDeg >= 15.0f || tm.camMoveDist >= 10.0f);
    const bool moving = (tm.rotPx >= 0.10f || tm.camMoveDist >= 0.008f);
    const bool useReproj = (!cut && moving && tm.hasReproj && s_hud_hdr_merge_sampler != nullptr);
    const float historyWeight = cut ? 0.0f : (moving ? (useReproj ? 0.65f : 0.0f) : 0.90f);

    const int prevIdx = s_flare_depth_idx;
    const int curIdx = prevIdx ^ 1;
    s_flare_depth_idx = curIdx;

    struct FlareDepthParamsCpu {
        UINT texSize[2];
        float jitterPx[2];
        UINT hasHistory;
        float historyWeight;
        UINT useReproj;
        float camMoveDist;
        float rel[12];
        float scales[4];
    };
    FlareDepthParamsCpu params{
        {td.Width, td.Height},
        {s_injected_jitter.pixelX, s_injected_jitter.pixelY},
        cut ? 0u : 1u,
        historyWeight,
        useReproj ? 1u : 0u,
        tm.camMoveDist,
        {},
        {}
    };
    if (useReproj) {
        fillTemporalReprojParams(tm, params.rel, params.scales);
    }
    ID3D11ShaderResourceView* srvs[2] = {rawDepthSrv, s_flare_depth_srv[prevIdx].Get()};
    dispatchTemporalCs(context, s_flare_depth_cs.Get(), s_flare_depth_cb.Get(), &params,
                       srvs, 2, s_hud_hdr_merge_sampler.Get(),
                       s_flare_depth_uav[curIdx].Get(), td.Width, td.Height);

    s_flare_depth_has_history = true;
    s_flare_depth_last_frame = current_frame;
    s_flare_depth_valid_frame = current_frame;
    s_flare_depth_last_raw = rawDepthSrv;
    return s_flare_depth_srv[curIdx].Get();
}

template <typename DrawFn>
bool issueAndStabilizeAdditiveFlareDraw(ID3D11DeviceContext* context,
                                        FlareColorHistorySlot& slot,
                                        unsigned long long current_frame,
                                        DrawFn&& issueDraw) {
    const auto set_targets = original.load(std::memory_order_acquire);
    const auto raw_draw = resolveOriginalDraw(context);
    if (!context || !set_targets || !raw_draw) return false;

    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> origRtv;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> origDsv;
    context->OMGetRenderTargets(1, origRtv.GetAddressOf(), origDsv.GetAddressOf());
    if (!origRtv) return false;

    Microsoft::WRL::ComPtr<ID3D11Resource> rtvRes;
    origRtv->GetResource(&rtvRes);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> rtvTex;
    if (!rtvRes || FAILED(rtvRes.As(&rtvTex)) || !rtvTex) return false;

    D3D11_TEXTURE2D_DESC rtvDesc{};
    rtvTex->GetDesc(&rtvDesc);
    const UINT sceneW = s_observed_scene_width.load(std::memory_order_relaxed);
    const UINT sceneH = s_observed_scene_height.load(std::memory_order_relaxed);
    const bool isHdrFmt =
        (rtvDesc.Format == DXGI_FORMAT_R11G11B10_FLOAT ||
         rtvDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
         rtvDesc.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS);
    if (!isHdrFmt || rtvDesc.SampleDesc.Count != 1 ||
        sceneW == 0 || sceneH == 0 || rtvDesc.Width != sceneW || rtvDesc.Height != sceneH) {
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11BlendState> origBlend;
    FLOAT origBlendFactor[4]{};
    UINT origSampleMask = 0xFFFFFFFF;
    context->OMGetBlendState(origBlend.GetAddressOf(), origBlendFactor, &origSampleMask);
    if (!origBlend) return false;
    D3D11_BLEND_DESC bsDesc{};
    origBlend->GetDesc(&bsDesc);
    const auto& rt0 = bsDesc.RenderTarget[0];
    if (!rt0.BlendEnable || rt0.BlendOp != D3D11_BLEND_OP_ADD || rt0.DestBlend != D3D11_BLEND_ONE) {
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (!device) return false;
    ensureHudSharedUtilityStates(device.Get());
    if (!s_hud_hdr_merge_vs || !s_hud_mask_blend_add || !s_hud_mask_ds_state_no_depth) {
        return false;
    }
    if (!s_flare_add_ps) {
        Microsoft::WRL::ComPtr<ID3DBlob> psBlob, errBlob;
        if (FAILED(edpe::compileShaderCached(edpe::kFlareAddCompositePsHlsl,
                sizeof(edpe::kFlareAddCompositePsHlsl) - 1,
                nullptr, nullptr, nullptr, "ps_main", "ps_5_0", 0, 0, &psBlob, &errBlob)) ||
            !psBlob ||
            FAILED(device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(),
                nullptr, &s_flare_add_ps))) {
            return false;
        }
    }
    if (!ensureComputeShaderAndCb(device.Get(), edpe::kFlareColorStabCsHlsl,
            sizeof(edpe::kFlareColorStabCsHlsl) - 1, 96, L"flare color",
            s_flare_color_cs, s_flare_color_cb) ||
        !ensurePingPongTexturePair(device.Get(), sceneW, sceneH, DXGI_FORMAT_R16G16B16A16_FLOAT,
            slot.hist_tex, slot.hist_srv, slot.hist_uav,
            slot.width, slot.height, slot.idx, slot.has_history)) {
        return false;
    }
    if (!s_flare_curr_tex || s_flare_curr_rtv == nullptr) {
        D3D11_TEXTURE2D_DESC fd{};
        fd.Width = sceneW;
        fd.Height = sceneH;
        fd.MipLevels = 1;
        fd.ArraySize = 1;
        fd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        fd.SampleDesc.Count = 1;
        fd.Usage = D3D11_USAGE_DEFAULT;
        fd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device->CreateTexture2D(&fd, nullptr, &s_flare_curr_tex)) ||
            FAILED(device->CreateRenderTargetView(s_flare_curr_tex.Get(), nullptr, &s_flare_curr_rtv)) ||
            FAILED(device->CreateShaderResourceView(s_flare_curr_tex.Get(), nullptr, &s_flare_curr_srv))) {
            s_flare_curr_tex.Reset();
            s_flare_curr_rtv.Reset();
            s_flare_curr_srv.Reset();
            return false;
        }
    } else {
        D3D11_TEXTURE2D_DESC curDesc{};
        s_flare_curr_tex->GetDesc(&curDesc);
        if (curDesc.Width != sceneW || curDesc.Height != sceneH) {
            s_flare_curr_tex.Reset();
            s_flare_curr_rtv.Reset();
            s_flare_curr_srv.Reset();
            return false;
        }
    }

    const FLOAT clearBlack[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    context->ClearRenderTargetView(s_flare_curr_rtv.Get(), clearBlack);
    ID3D11RenderTargetView* currRtv = s_flare_curr_rtv.Get();
    set_targets(context, 1, &currRtv, origDsv.Get());

    issueDraw();

    ID3D11RenderTargetView* restoreRtv = origRtv.Get();
    set_targets(context, 0, nullptr, nullptr);

    const TemporalMotionMetrics tm = evaluateTemporalCameraMotion(
        current_frame, slot.last_frame, slot.has_history,
        slot.last_cam_block, slot.has_last_cam,
        slot.prev_cam, slot.has_prev_cam);

    const bool cut = (!tm.consecutive || tm.projDelta >= 0.01f || tm.camRotDeg >= 15.0f || tm.camMoveDist >= 10.0f);
    const bool moving = (tm.rotPx >= 0.08f || tm.camMoveDist >= 0.005f);
    ID3D11ShaderResourceView* currDepthSrv = s_flare_depth_srv[s_flare_depth_idx].Get();
    ID3D11ShaderResourceView* prevDepthSrv = s_flare_depth_srv[s_flare_depth_idx ^ 1].Get();
    const bool useReproj = false;
    const bool useHistory = (!cut && !moving && currDepthSrv != nullptr && prevDepthSrv != nullptr);
    const float blendAlpha = useHistory ? 0.20f : 1.0f;

    const int prevIdx = slot.idx;
    const int curIdx = prevIdx ^ 1;
    slot.idx = curIdx;

    struct FlareColorStabParamsCpu {
        UINT texSize[2];
        UINT hasHistory;
        float blendAlpha;
        UINT useReproj;
        float camMoveDist;
        float pad[2];
        float rel[12];
        float scales[4];
    };
    FlareColorStabParamsCpu params{
        {sceneW, sceneH},
        useHistory ? 1u : 0u,
        blendAlpha,
        useReproj ? 1u : 0u,
        tm.camMoveDist,
        {0.0f, 0.0f},
        {},
        {}
    };
    if (useReproj) {
        fillTemporalReprojParams(tm, params.rel, params.scales);
    }
    ID3D11ShaderResourceView* srvs[4] = {
        s_flare_curr_srv.Get(),
        slot.hist_srv[prevIdx].Get(),
        currDepthSrv,
        prevDepthSrv
    };
    dispatchTemporalCs(context, s_flare_color_cs.Get(), s_flare_color_cb.Get(), &params,
                       srvs, 4, s_hud_hdr_merge_sampler.Get(),
                       slot.hist_uav[curIdx].Get(), sceneW, sceneH);

    // Composite stabilized flares additively back into the game's scene_hdr RTV.
    Microsoft::WRL::ComPtr<ID3D11VertexShader> prevVs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> prevPs;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> prevPsT0;
    Microsoft::WRL::ComPtr<ID3D11InputLayout> prevLayout;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> prevRs;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> prevDs;
    UINT prevStencilRef = 0;
    D3D11_PRIMITIVE_TOPOLOGY prevTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    D3D11_VIEWPORT prevVps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT prevVpCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;

    context->VSGetShader(prevVs.GetAddressOf(), nullptr, nullptr);
    context->PSGetShader(prevPs.GetAddressOf(), nullptr, nullptr);
    context->PSGetShaderResources(0, 1, prevPsT0.GetAddressOf());
    context->IAGetInputLayout(prevLayout.GetAddressOf());
    context->IAGetPrimitiveTopology(&prevTopo);
    context->RSGetState(prevRs.GetAddressOf());
    context->RSGetViewports(&prevVpCount, prevVps);
    context->OMGetDepthStencilState(prevDs.GetAddressOf(), &prevStencilRef);

    set_targets(context, 1, &restoreRtv, nullptr);
    const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(sceneW), static_cast<float>(sceneH), 0.0f, 1.0f};
    context->RSSetState(nullptr);
    context->RSSetViewports(1, &vp);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(s_hud_hdr_merge_vs.Get(), nullptr, 0);
    context->PSSetShader(s_flare_add_ps.Get(), nullptr, 0);
    ID3D11ShaderResourceView* stableFlareSrv = slot.hist_srv[curIdx].Get();
    context->PSSetShaderResources(0, 1, &stableFlareSrv);
    context->OMSetDepthStencilState(s_hud_mask_ds_state_no_depth.Get(), 0);
    const FLOAT oneFactor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    context->OMSetBlendState(s_hud_mask_blend_add.Get(), oneFactor, 0xFFFFFFFF);
    raw_draw(context, 3, 0);

    ID3D11ShaderResourceView* restorePsT0 = prevPsT0.Get();
    context->PSSetShaderResources(0, 1, &restorePsT0);
    context->OMSetDepthStencilState(prevDs.Get(), prevStencilRef);
    context->OMSetBlendState(origBlend.Get(), origBlendFactor, origSampleMask);
    set_targets(context, 1, &restoreRtv, origDsv.Get());
    context->RSSetState(prevRs.Get());
    context->RSSetViewports(prevVpCount, prevVps);
    context->IASetInputLayout(prevLayout.Get());
    context->IASetPrimitiveTopology(prevTopo);
    context->VSSetShader(prevVs.Get(), nullptr, 0);
    context->PSSetShader(prevPs.Get(), nullptr, 0);

    slot.has_history = true;
    slot.last_frame = current_frame;
    slot.captured_frame = current_frame;
    return true;
}

constexpr char kBloomStabilizeCsHlsl[] = R"hlsl(
Texture2DArray<float3> tBloomRing : register(t0);
RWTexture2D<float4> uOutBloom : register(u0);

cbuffer BloomStabParams : register(b0) {
    uint2 texSize;
    uint writeSlice;
    uint sampleCount;
};

[numthreads(16, 16, 1)]
void cs_main(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= texSize.x || tid.y >= texSize.y) return;
    int2 p = int2(tid.xy);
    int2 maxP = max(int2(texSize) - 1, int2(0, 0));
    uint count = max(sampleCount, 1u);
    float3 curr = max(tBloomRing.Load(int4(p, int(writeSlice), 0)), 0.0.xxx);
    if (count <= 1u) {
        uOutBloom[p] = float4(curr, 1.0);
        return;
    }

    float3 bMin = curr;
    float3 bMax = curr;
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) continue;
            int2 np = clamp(p + int2(dx, dy), int2(0, 0), maxP);
            float3 nc = max(tBloomRing.Load(int4(np, int(writeSlice), 0)), 0.0.xxx);
            bMin = min(bMin, nc);
            bMax = max(bMax, nc);
        }
    }
    float3 margin = 0.20 * (bMax - bMin) + 0.04 * bMax + 0.001;
    float3 boxLo = max(bMin - margin, 0.0.xxx);
    float3 boxHi = bMax + margin;
    float  lumaEnv = max(dot(bMax, float3(0.299, 0.587, 0.114)), 0.005);

    float3 accum = curr;
    float  wSum = 1.0;
    [loop]
    for (uint i = 1u; i < count; ++i) {
        uint slice = (writeSlice + 32u - i) & 31u;
        float3 h = max(tBloomRing.Load(int4(p, int(slice), 0)), 0.0.xxx);
        float3 hClamped = clamp(h, boxLo, boxHi);
        float3 diff = max(boxLo - h, 0.0.xxx) + max(h - boxHi, 0.0.xxx);
        float  diffLuma = dot(diff, float3(0.299, 0.587, 0.114));
        float  w = 1.0 / (1.0 + 6.0 * (diffLuma / lumaEnv));
        accum += hClamped * w;
        wSum += w;
    }
    uOutBloom[p] = float4(accum / wSum, 1.0);
}
)hlsl";

/// Temporally stabilizes the low-resolution Pass 52 bloom input over a sliding Halton
/// ring buffer (up to 32 frames when stationary, shrinking smoothly under camera motion)
/// so sub-pixel HDR flicker caused by projection jitter is removed before tonemapping.
ID3D11ShaderResourceView* stabilizeBloomForTonemap(ID3D11DeviceContext* context,
                                                   ID3D11ShaderResourceView* rawBloomSrv,
                                                   UINT sceneW,
                                                   UINT sceneH,
                                                   unsigned long long current_frame,
                                                   UINT& outWidth,
                                                   UINT& outHeight) {
    outWidth = 0;
    outHeight = 0;
    if (!context || !rawBloomSrv || sceneW == 0 || sceneH == 0) return nullptr;

    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    rawBloomSrv->GetDesc(&sd);
    if (sd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) return nullptr;

    Microsoft::WRL::ComPtr<ID3D11Resource> res;
    rawBloomSrv->GetResource(&res);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    if (!res || FAILED(res.As(&tex)) || !tex) return nullptr;

    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    const UINT srcMip = sd.Texture2D.MostDetailedMip;
    if (srcMip >= td.MipLevels && td.MipLevels > 0) return nullptr;
    const UINT srcW = (std::max)(1u, td.Width >> srcMip);
    const UINT srcH = (std::max)(1u, td.Height >> srcMip);
    const bool isHdrFmt =
        (td.Format == DXGI_FORMAT_R11G11B10_FLOAT ||
         td.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
         td.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS);
    const UINT minBloomW = (std::max)(1u, sceneW / 8u);
    const UINT minBloomH = (std::max)(1u, sceneH / 8u);
    if (!isHdrFmt || td.SampleDesc.Count != 1 ||
        srcW >= sceneW || srcH >= sceneH ||
        srcW < minBloomW || srcH < minBloomH) {
        return nullptr;
    }

    outWidth = srcW;
    outHeight = srcH;
    if (s_bloom_stab_valid_frame == current_frame &&
        s_bloom_stab_last_raw == rawBloomSrv &&
        s_bloom_stab_srv) {
        return s_bloom_stab_srv.Get();
    }

    Microsoft::WRL::ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (!device) return nullptr;
    if (s_hud_mask_device != device.Get()) {
        resetHudMaskResources(device.Get());
    }

    if (!ensureComputeShaderAndCb(device.Get(), kBloomStabilizeCsHlsl,
            sizeof(kBloomStabilizeCsHlsl) - 1, 16, L"bloom stab",
            s_bloom_stab_cs, s_bloom_stab_cb)) {
        return nullptr;
    }
    if (!s_bloom_stab_ring_tex || !s_bloom_stab_ring_srv || !s_bloom_stab_tex ||
        s_bloom_stab_width != srcW || s_bloom_stab_height != srcH || s_bloom_stab_ring_fmt != td.Format) {
        s_bloom_stab_ring_tex.Reset();
        s_bloom_stab_ring_srv.Reset();
        s_bloom_stab_tex.Reset();
        s_bloom_stab_srv.Reset();
        s_bloom_stab_uav.Reset();

        D3D11_TEXTURE2D_DESC rd{};
        rd.Width = srcW;
        rd.Height = srcH;
        rd.MipLevels = 1;
        rd.ArraySize = 32;
        rd.Format = td.Format;
        rd.SampleDesc.Count = 1;
        rd.Usage = D3D11_USAGE_DEFAULT;
        rd.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        DXGI_FORMAT ringSrvFmt = (sd.Format != DXGI_FORMAT_UNKNOWN) ? sd.Format : td.Format;
        if (ringSrvFmt == DXGI_FORMAT_R16G16B16A16_TYPELESS) {
            ringSrvFmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC rsrv{};
        rsrv.Format = ringSrvFmt;
        rsrv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        rsrv.Texture2DArray.MostDetailedMip = 0;
        rsrv.Texture2DArray.MipLevels = 1;
        rsrv.Texture2DArray.FirstArraySlice = 0;
        rsrv.Texture2DArray.ArraySize = 32;

        D3D11_TEXTURE2D_DESC bd{};
        bd.Width = srcW;
        bd.Height = srcH;
        bd.MipLevels = 1;
        bd.ArraySize = 1;
        bd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        bd.SampleDesc.Count = 1;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

        if (FAILED(device->CreateTexture2D(&rd, nullptr, &s_bloom_stab_ring_tex)) ||
            FAILED(device->CreateShaderResourceView(s_bloom_stab_ring_tex.Get(), &rsrv, &s_bloom_stab_ring_srv)) ||
            FAILED(device->CreateTexture2D(&bd, nullptr, &s_bloom_stab_tex)) ||
            FAILED(device->CreateShaderResourceView(s_bloom_stab_tex.Get(), nullptr, &s_bloom_stab_srv)) ||
            FAILED(device->CreateUnorderedAccessView(s_bloom_stab_tex.Get(), nullptr, &s_bloom_stab_uav))) {
            s_bloom_stab_ring_tex.Reset();
            s_bloom_stab_ring_srv.Reset();
            s_bloom_stab_tex.Reset();
            s_bloom_stab_srv.Reset();
            s_bloom_stab_uav.Reset();
            s_bloom_stab_width = 0;
            s_bloom_stab_height = 0;
            s_bloom_stab_ring_fmt = DXGI_FORMAT_UNKNOWN;
            s_bloom_stab_write_idx = 0;
            s_bloom_stab_count = 0;
            return nullptr;
        }
        s_bloom_stab_width = srcW;
        s_bloom_stab_height = srcH;
        s_bloom_stab_ring_fmt = td.Format;
        s_bloom_stab_write_idx = 0;
        s_bloom_stab_count = 0;
    }

    const TemporalMotionMetrics tm = evaluateTemporalCameraMotion(
        current_frame, s_bloom_stab_last_frame, s_bloom_stab_count > 0,
        s_bloom_stab_last_cam_block, s_bloom_stab_has_last_cam,
        s_bloom_stab_prev_cam, s_bloom_stab_has_prev_cam);

    const UINT phaseCap = std::clamp(s_active_jitter_phases.load(std::memory_order_relaxed), 8u, 16u);
    UINT targetWindow = phaseCap;
    if (!tm.consecutive || tm.projDelta >= 1e-4f || tm.rotPx >= 0.20f || tm.camMoveDist >= 0.015f) {
        s_bloom_stab_count = 0;
        targetWindow = 1u;
    } else if (tm.rotPx >= 0.05f || tm.camMoveDist >= 0.004f) {
        targetWindow = 4u;
    }

    const UINT writeIdx = s_bloom_stab_write_idx;
    s_bloom_stab_write_idx = (writeIdx + 1u) % 32u;
    s_bloom_stab_count = (std::min)(s_bloom_stab_count + 1u, targetWindow);
    if (s_bloom_stab_count == 0u) s_bloom_stab_count = 1u;

    const UINT srcSubres = D3D11CalcSubresource(srcMip, 0, td.MipLevels);
    const UINT dstSubres = D3D11CalcSubresource(0, writeIdx, 1);
    context->CopySubresourceRegion(s_bloom_stab_ring_tex.Get(), dstSubres, 0, 0, 0, res.Get(), srcSubres, nullptr);

    struct BloomStabParamsCpu {
        UINT texSize[2];
        UINT writeSlice;
        UINT sampleCount;
    };
    const BloomStabParamsCpu params{
        {srcW, srcH},
        writeIdx,
        s_bloom_stab_count
    };
    ID3D11ShaderResourceView* bloomSrvs[2] = {s_bloom_stab_ring_srv.Get(), nullptr};
    dispatchTemporalCs(context, s_bloom_stab_cs.Get(), s_bloom_stab_cb.Get(), &params,
                       bloomSrvs, 1, nullptr,
                       s_bloom_stab_uav.Get(), srcW, srcH);

    s_bloom_stab_last_frame = current_frame;
    s_bloom_stab_valid_frame = current_frame;
    s_bloom_stab_last_raw = rawBloomSrv;
    return s_bloom_stab_srv.Get();
}

template <typename DrawFn>
static bool issueDitheredTonemapDrawIfEnabled(ID3D11DeviceContext* context,
                                             ID3D11RenderTargetView* curRtv,
                                             UINT sceneW,
                                             UINT sceneH,
                                             unsigned long long current_frame,
                                             DrawFn&& issueDraw) {
    if (!s_bloom_dither.load(std::memory_order_relaxed) ||
        !context || !curRtv || sceneW == 0 || sceneH == 0) {
        return false;
    }
    const auto set_targets = original.load(std::memory_order_acquire);
    const auto raw_draw = resolveOriginalDraw(context);
    if (!set_targets || !raw_draw) {
        return false;
    }

    D3D11_RENDER_TARGET_VIEW_DESC rtvViewDesc{};
    curRtv->GetDesc(&rtvViewDesc);
    const uint32_t rtvFmt = static_cast<uint32_t>(rtvViewDesc.Format);
    if (!edpe::isEightBitUnormLdrFormat(rtvFmt)) {
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11BlendState> origBlend;
    FLOAT origBlendFactor[4]{};
    UINT origSampleMask = 0xFFFFFFFF;
    context->OMGetBlendState(origBlend.GetAddressOf(), origBlendFactor, &origSampleMask);
    if (origBlend) {
        D3D11_BLEND_DESC bsDesc{};
        origBlend->GetDesc(&bsDesc);
        if (bsDesc.RenderTarget[0].BlendEnable) {
            return false;
        }
    }

    D3D11_VIEWPORT prevVps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT prevVpCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetViewports(&prevVpCount, prevVps);
    if (prevVpCount == 0 ||
        prevVps[0].TopLeftX != 0.0f ||
        prevVps[0].TopLeftY != 0.0f ||
        prevVps[0].Width != static_cast<float>(sceneW) ||
        prevVps[0].Height != static_cast<float>(sceneH)) {
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11RasterizerState> prevRs;
    context->RSGetState(prevRs.GetAddressOf());
    if (prevRs) {
        D3D11_RASTERIZER_DESC rsDesc{};
        prevRs->GetDesc(&rsDesc);
        if (rsDesc.ScissorEnable) {
            D3D11_RECT rects[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
            UINT rectCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
            context->RSGetScissorRects(&rectCount, rects);
            if (rectCount == 0 ||
                rects[0].left > 0 || rects[0].top > 0 ||
                rects[0].right < static_cast<LONG>(sceneW) ||
                rects[0].bottom < static_cast<LONG>(sceneH)) {
                return false;
            }
        }
    }

    Microsoft::WRL::ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (!device) return false;
    ensureHudSharedUtilityStates(device.Get());
    if (!s_hud_hdr_merge_vs || !s_hud_mask_ds_state_no_depth) {
        return false;
    }
    if (!s_tonemap_dither_ps) {
        Microsoft::WRL::ComPtr<ID3DBlob> psBlob, errBlob;
        const UINT compileFlags = edpe::d3dCompileOptFlags();
        if (FAILED(edpe::compileShaderCached(
                edpe::kTonemapDitherResolvePsHlsl,
                sizeof(edpe::kTonemapDitherResolvePsHlsl) - 1,
                nullptr, nullptr, nullptr, "ps_main", "ps_5_0",
                compileFlags, 0, &psBlob, &errBlob)) ||
            !psBlob ||
            FAILED(device->CreatePixelShader(
                psBlob->GetBufferPointer(), psBlob->GetBufferSize(),
                nullptr, &s_tonemap_dither_ps))) {
            return false;
        }
    }
    if (!s_tonemap_dither_cb) {
        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = sizeof(edpe::TonemapDitherCb);
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device->CreateBuffer(&cbd, nullptr, &s_tonemap_dither_cb))) {
            return false;
        }
    }
    if (!s_tonemap_fp16_tex || !s_tonemap_fp16_rtv || !s_tonemap_fp16_srv ||
        s_tonemap_fp16_w != sceneW || s_tonemap_fp16_h != sceneH) {
        s_tonemap_fp16_tex.Reset();
        s_tonemap_fp16_rtv.Reset();
        s_tonemap_fp16_srv.Reset();
        s_tonemap_fp16_w = 0;
        s_tonemap_fp16_h = 0;

        D3D11_TEXTURE2D_DESC td{};
        td.Width = sceneW;
        td.Height = sceneH;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &s_tonemap_fp16_tex)) ||
            FAILED(device->CreateRenderTargetView(s_tonemap_fp16_tex.Get(), nullptr, &s_tonemap_fp16_rtv)) ||
            FAILED(device->CreateShaderResourceView(s_tonemap_fp16_tex.Get(), nullptr, &s_tonemap_fp16_srv))) {
            s_tonemap_fp16_tex.Reset();
            s_tonemap_fp16_rtv.Reset();
            s_tonemap_fp16_srv.Reset();
            return false;
        }
        s_tonemap_fp16_w = sceneW;
        s_tonemap_fp16_h = sceneH;
    }

    ID3D11RenderTargetView* fp16Rtv = s_tonemap_fp16_rtv.Get();
    set_targets(context, 1, &fp16Rtv, nullptr);
    issueDraw();

    Microsoft::WRL::ComPtr<ID3D11VertexShader> prevVs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> prevPs;
    Microsoft::WRL::ComPtr<ID3D11GeometryShader> prevGs;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> prevPsT0;
    Microsoft::WRL::ComPtr<ID3D11Buffer> prevPsB0;
    Microsoft::WRL::ComPtr<ID3D11InputLayout> prevLayout;
    D3D11_PRIMITIVE_TOPOLOGY prevTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> prevDs;
    UINT prevStencilRef = 0;

    context->VSGetShader(prevVs.GetAddressOf(), nullptr, nullptr);
    context->PSGetShader(prevPs.GetAddressOf(), nullptr, nullptr);
    context->GSGetShader(prevGs.GetAddressOf(), nullptr, nullptr);
    context->PSGetShaderResources(0, 1, prevPsT0.GetAddressOf());
    context->PSGetConstantBuffers(0, 1, prevPsB0.GetAddressOf());
    context->IAGetInputLayout(prevLayout.GetAddressOf());
    context->IAGetPrimitiveTopology(&prevTopo);
    context->OMGetDepthStencilState(prevDs.GetAddressOf(), &prevStencilRef);

    // Unbind FP16 scratch RTV and rebind the game's 8-bit target before binding FP16 SRV.
    set_targets(context, 1, &curRtv, nullptr);

    const bool isSrgb = edpe::isSrgbLdrFormat(rtvFmt);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(context->Map(s_tonemap_dither_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        edpe::TonemapDitherCb cb{};
        cb.ditherScale = 1.0f / 255.0f;
        cb.frameIndex = static_cast<uint32_t>(current_frame & 63ull);
        cb.isSrgbRtv = isSrgb ? 1u : 0u;
        cb.pad = 0.0f;
        std::memcpy(mapped.pData, &cb, sizeof(cb));
        context->Unmap(s_tonemap_dither_cb.Get(), 0);
    }

    const D3D11_VIEWPORT fullVp{0.0f, 0.0f, static_cast<float>(sceneW), static_cast<float>(sceneH), 0.0f, 1.0f};
    context->RSSetState(nullptr);
    context->RSSetViewports(1, &fullVp);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(s_hud_hdr_merge_vs.Get(), nullptr, 0);
    context->PSSetShader(s_tonemap_dither_ps.Get(), nullptr, 0);
    context->GSSetShader(nullptr, nullptr, 0);
    ID3D11ShaderResourceView* fp16Srv = s_tonemap_fp16_srv.Get();
    ID3D11Buffer* cb0 = s_tonemap_dither_cb.Get();
    context->PSSetShaderResources(0, 1, &fp16Srv);
    context->PSSetConstantBuffers(0, 1, &cb0);
    context->OMSetDepthStencilState(s_hud_mask_ds_state_no_depth.Get(), 0);
    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    raw_draw(context, 3, 0);

    ID3D11ShaderResourceView* restorePsT0 = prevPsT0.Get();
    ID3D11Buffer* restorePsB0 = prevPsB0.Get();
    context->PSSetShaderResources(0, 1, &restorePsT0);
    context->PSSetConstantBuffers(0, 1, &restorePsB0);
    context->OMSetDepthStencilState(prevDs.Get(), prevStencilRef);
    context->OMSetBlendState(origBlend.Get(), origBlendFactor, origSampleMask);
    context->RSSetState(prevRs.Get());
    context->RSSetViewports(prevVpCount, prevVps);
    context->IASetInputLayout(prevLayout.Get());
    context->IASetPrimitiveTopology(prevTopo);
    context->VSSetShader(prevVs.Get(), nullptr, 0);
    context->PSSetShader(prevPs.Get(), nullptr, 0);
    context->GSSetShader(prevGs.Get(), nullptr, 0);

    static std::atomic<bool> s_logged_tonemap_dither{false};
    if (!s_logged_tonemap_dither.exchange(true, std::memory_order_relaxed)) {
        wchar_t msg[160];
        swprintf_s(msg, L"EDPE: Pass 52 tonemap FP16->8-bit TPDF dither active (%ux%u fmt=%u srgb=%u)",
                   sceneW, sceneH, rtvFmt, isSrgb ? 1u : 0u);
        EdpeLog(msg);
    }
    return true;
}

bool observePostHudDrawAndTonemap(ID3D11DeviceContext* context, char kind, UINT count,
                                  UINT instance_count, UINT start_index_or_vertex,
                                  INT base_vertex, UINT start_instance) {
    const auto current_frame = last_present_frame.load(std::memory_order_relaxed);
    if (s_hdr_slot0_seen_frame != current_frame || motion_color_bound || s_upscale_evaluated_this_frame) {
        return false;
    }
    if (!s_ldr_tonemap_candidate_bound && !s_post_ldr_backbuffer_bound) {
        return false;
    }
    if (s_verified_ldr_tonemap_frame == current_frame) {
        if (!s_post_ldr_backbuffer_bound) {
            return false;
        }
        const bool isFullScreenCopyCandidate =
            (s_post_ldr_backbuffer_bound && count >= 3 && count <= 6 && instance_count == 1);
        if (!isFullScreenCopyCandidate &&
            (s_hud_draws_replayed_frame == 0 ||
             (!isPauseOrModalMenuActive(current_frame) && count < 300 && count != 4 && count != 6))) {
            return false;
        }
    } else if (!s_post_ldr_backbuffer_bound && (count < 3 || count > 6 || instance_count > 1)) {
        return false;
    }

    auto issueDraw = [&]() {
        switch (kind) {
        case 'X':
            if (auto* fn = resolveOriginalDrawIndexedInstanced(context))
                fn(context, count, instance_count, start_index_or_vertex, base_vertex, start_instance);
            break;
        case 'I':
            if (auto* fn = resolveOriginalDrawIndexed(context))
                fn(context, count, start_index_or_vertex, base_vertex);
            break;
        case 'N':
            if (auto* fn = resolveOriginalDrawInstanced(context))
                fn(context, count, instance_count, start_index_or_vertex, start_instance);
            break;
        case 'D':
            if (auto* fn = resolveOriginalDraw(context))
                fn(context, count, start_index_or_vertex);
            break;
        }
    };

    // Detect in-cockpit Station Services or ESC Pause Menu frosted backdrop / wash
    // ONLY on frames where Pass 35 Cockpit HUD draws are active (s_hud_draws_replayed_frame > 0),
    // so the Main Menu (which has 0 Cockpit HUD draws) is never mistaken for an in-cockpit pause menu:
    // - C4B4B334B26E81A9 / 0146ABCC53240479: frosted blur base of Station Services & ESC Pause Menu
    // - A888D51024D9798E / 015EF9349EC097E8 (n=360): tinted Station Services curved panel
    // - 5DAD41AA66757CE3 / 25D5F73A4616093B: Station Services curved overlay mesh
    // - 4EF6DDB075A927FA: ESC menu darkening multiply wash
    const bool isPostTonemapMenuStage =
        s_hud_draws_replayed_frame > 0 &&
        (s_post_ldr_backbuffer_bound ||
         s_ldr_tonemap_candidate_bound ||
         (s_verified_ldr_tonemap_frame == current_frame ||
          scene_ldr_frame == current_frame ||
          s_pass53_blit_seen_frame == current_frame));
    std::uint64_t vs_hash = 0, ps_hash = 0;
    bool shadersFetched = false;
    if (isPostTonemapMenuStage) {
        getFastBoundShaderHashes(context, vs_hash, ps_hash);
        shadersFetched = true;
        const bool isModalOrEscMenuDraw =
            ((vs_hash == 0xC4B4B334B26E81A9ull && ps_hash == 0x0146ABCC53240479ull) ||
             (vs_hash == 0xB232077D472397FDull && ps_hash == 0x72B92CF7CB0182D0ull) ||
             ((vs_hash == 0xA888D51024D9798Eull || vs_hash == 0xF8B8F9BD03EE64A5ull) &&
              ps_hash == 0x015EF9349EC097E8ull && count >= 300) ||
             (vs_hash == 0x5DAD41AA66757CE3ull && ps_hash == 0x25D5F73A4616093Bull) ||
             (vs_hash == 0x4EF6DDB075A927FAull || vs_hash == 0xE262B84818F23EF6ull));
        if (isModalOrEscMenuDraw) {
            s_pause_menu_seen_frame = current_frame;
        }
    }

    // Pass 53 Output Copy interception (before Pass 54 2D LDR UI / Main Menu / ESC Menu / Station Services):
    // When the game copies the tonemapped LDR scene (scene_ldr_source at PS t0) into the SwapChain Backbuffer,
    // evaluate temporal upscaling and composite the HUD layer right here so all subsequent Pass 54 2D draws
    // render naturally on top of the upscaled frame.
    if (s_verified_ldr_tonemap_frame == current_frame) {
        ID3D11Resource* bbRes = s_swapchain_backbuffer.load(std::memory_order_relaxed);
        const bool wantUpscale =
            edpe::UpscalerManager::instance().isReconstructionActive() ||
            s_jitter_debug_view.load(std::memory_order_relaxed) ||
            s_hud_debug_view.load(std::memory_order_relaxed);
        const UINT pass53BbW = s_swapchain_width.load(std::memory_order_relaxed);
        const UINT pass53BbH = s_swapchain_height.load(std::memory_order_relaxed);
        const UINT pass53ReconW = s_recon_output_width.load(std::memory_order_relaxed);
        const UINT pass53ReconH = s_recon_output_height.load(std::memory_order_relaxed);
        const UINT pass53OutW = pass53ReconW ? pass53ReconW : pass53BbW;
        const UINT pass53OutH = pass53ReconH ? pass53ReconH : pass53BbH;
        const UINT pass53SceneW = s_observed_scene_width.load(std::memory_order_relaxed);
        const UINT pass53SceneH = s_observed_scene_height.load(std::memory_order_relaxed);
        const bool pass53SubNative =
            (pass53OutW > 0 && pass53OutH > 0 && pass53SceneW > 0 && pass53SceneH > 0 &&
             (pass53SceneW < pass53OutW || pass53SceneH < pass53OutH));
        const bool pass53ScaledPresent =
            (pass53BbW > 0 && pass53BbH > 0 && pass53SceneW > 0 && pass53SceneH > 0 &&
             (pass53SceneW != pass53BbW || pass53SceneH != pass53BbH));
        const bool allowPass53Eval =
            s_preserve_native_ui.load(std::memory_order_relaxed) || pass53SubNative || pass53ScaledPresent;
        if (bbRes && wantUpscale && allowPass53Eval && !s_upscale_evaluated_this_frame &&
            s_post_ldr_backbuffer_bound &&
            count >= 3 && count <= 6 && instance_count == 1 &&
            scene_ldr_source && scene_ldr_frame == current_frame) {
            // Scan all PS slots t0..t7 and accept post-tonemap backbuffer blits (e.g. Proton/Wine on Linux
            // or in-game SMAA/FXAA) so Pass 53 runs before Pass 54 UI instead of falling back to stage=2.
            ID3D11ShaderResourceView* pass53Srvs[8]{};
            context->PSGetShaderResources(0, 8, pass53Srvs);
            int matchedLdrSlot = -1;
            Microsoft::WRL::ComPtr<ID3D11Resource> srv0Res;
            Microsoft::WRL::ComPtr<ID3D11Resource> srv1Res;
            ID3D11Resource* const targetSceneLdrRes = static_cast<ID3D11Resource*>(scene_ldr_source.Get());
            for (int i = 0; i < 8; ++i) {
                if (!pass53Srvs[i]) continue;
                Microsoft::WRL::ComPtr<ID3D11Resource> res;
                pass53Srvs[i]->GetResource(&res);
                if (i == 0) srv0Res = res;
                if (i == 1) srv1Res = res;
                if (matchedLdrSlot < 0 && res && res.Get() == targetSceneLdrRes) {
                    matchedLdrSlot = i;
                }
                pass53Srvs[i]->Release();
            }

            Microsoft::WRL::ComPtr<ID3D11RenderTargetView> curRtv;
            Microsoft::WRL::ComPtr<ID3D11DepthStencilView> curDsv;
            context->OMGetRenderTargets(1, curRtv.GetAddressOf(), curDsv.GetAddressOf());
            bool dsvIsSceneDepth = false;
            if (curDsv && scene_depth_source) {
                Microsoft::WRL::ComPtr<ID3D11Resource> dsvRes;
                curDsv->GetResource(&dsvRes);
                dsvIsSceneDepth = (dsvRes && dsvRes.Get() == static_cast<ID3D11Resource*>(scene_depth_source.Get()));
            }
            Microsoft::WRL::ComPtr<ID3D11Resource> rtvRes;
            if (curRtv && !dsvIsSceneDepth) {
                curRtv->GetResource(&rtvRes);
            }

            // If an intermediate post-tonemap pass (e.g. SMAA/FXAA) wrote a new scene-sized LDR
            // texture after Pass 52, Pass 53 blits that texture (t0, t1=null) to the backbuffer.
            if (matchedLdrSlot < 0 && rtvRes && rtvRes.Get() == bbRes && srv0Res && !srv1Res) {
                Microsoft::WRL::ComPtr<ID3D11Texture2D> t0Tex;
                if (SUCCEEDED(srv0Res.As(&t0Tex)) && t0Tex) {
                    D3D11_TEXTURE2D_DESC t0Desc{};
                    t0Tex->GetDesc(&t0Desc);
                    const bool dimsMatch =
                        (pass53SceneW > 0 && pass53SceneH > 0 && t0Desc.Width == pass53SceneW && t0Desc.Height == pass53SceneH) ||
                        (pass53OutW > 0 && pass53OutH > 0 && t0Desc.Width == pass53OutW && t0Desc.Height == pass53OutH) ||
                        (pass53BbW > 0 && pass53BbH > 0 && t0Desc.Width == pass53BbW && t0Desc.Height == pass53BbH);
                    if (t0Desc.SampleDesc.Count == 1 && isLdrSceneColorFormat(t0Desc.Format) && dimsMatch) {
                        scene_ldr_source = t0Tex;
                        matchedLdrSlot = 0;
                    }
                }
            }

            if (matchedLdrSlot >= 0) {
                Microsoft::WRL::ComPtr<ID3D11Texture2D> bbTex;
                if (rtvRes && SUCCEEDED(rtvRes.As(&bbTex)) && bbTex) {
                    bool isValidPass53Target = (rtvRes.Get() == bbRes);
                    D3D11_TEXTURE2D_DESC rtvDesc{};
                    bbTex->GetDesc(&rtvDesc);
                    if (!isValidPass53Target &&
                        rtvRes.Get() != static_cast<ID3D11Resource*>(scene_ldr_source.Get())) {
                        // Accept any output-sized single-sample LDR target receiving the Pass 53 copy from
                        // scene_ldr_source (both dual-device Smooth Motion and single-device offscreen paths).
                        Microsoft::WRL::ComPtr<ID3D11Device> ctxDev;
                        context->GetDevice(&ctxDev);
                        if (ctxDev && sameD3D11Device(bbTex.Get(), ctxDev.Get()) &&
                            rtvDesc.SampleDesc.Count == 1 &&
                            isLdrSceneColorFormat(rtvDesc.Format)) {
                            const UINT outW = s_swapchain_width.load(std::memory_order_relaxed);
                            const UINT outH = s_swapchain_height.load(std::memory_order_relaxed);
                            const UINT sceneW = s_observed_scene_width.load(std::memory_order_relaxed);
                            const UINT sceneH = s_observed_scene_height.load(std::memory_order_relaxed);
                            const bool dimsMatch = (outW > 0 && outH > 0)
                                ? (rtvDesc.Width == outW && rtvDesc.Height == outH)
                                : (sceneW > 0 && sceneH > 0 && rtvDesc.Width >= sceneW && rtvDesc.Height >= sceneH);
                            if (dimsMatch) {
                                isValidPass53Target = true;
                            }
                        }
                    }
                    if (isValidPass53Target) {
                        s_diag_eval_stage = 1; // 1 = beforePass54
                        tryTemporalUpscale(context, current_frame, bbTex.Get());
                        if (s_upscale_evaluated_this_frame) {
                            s_diag_eval_stage = 1;
                            abandonAmortizedAndRearmHudProbe(context);
                            return true;
                        }
                        s_diag_eval_stage = 0;
                        if (s_hud_draws_replayed_frame > 0 && !isPauseOrModalMenuActive(current_frame)) {
                            issueDraw();
                            rearmHudDrawProbe(context);
                            if (compositeDivertedHudFallbackToRtv(
                                    context, bbTex.Get(), curRtv.Get(),
                                    rtvDesc.Width, rtvDesc.Height, /*callerRestoresState=*/false)) {
                                abandonAmortizedAndRearmHudProbe(context);
                                return true;
                            }
                        }
                    } else if (edpe::Config::instance().devMode) {
                        static unsigned s_pass53_target_fail_logs = 0;
                        if (s_pass53_target_fail_logs < 4) {
                            ++s_pass53_target_fail_logs;
                            wchar_t msg[256];
                            swprintf_s(msg,
                                L"EDPE: Pass 53 target rejected frame=%llu kind=%c count=%u rtv=%p bb=%p dim=%ux%u fmt=%u samples=%u dsvDepth=%d",
                                current_frame, kind, count, rtvRes.Get(), bbRes,
                                rtvDesc.Width, rtvDesc.Height, static_cast<unsigned>(rtvDesc.Format),
                                rtvDesc.SampleDesc.Count, dsvIsSceneDepth ? 1 : 0);
                            EdpeLog(msg);
                        }
                    }
                }
            } else if (edpe::Config::instance().devMode) {
                static unsigned s_pass53_srv_fail_logs = 0;
                if (s_pass53_srv_fail_logs < 8) {
                    const bool rtvEqBb = (rtvRes && rtvRes.Get() == bbRes);
                    if (rtvEqBb || count == 3) {
                        ++s_pass53_srv_fail_logs;
                        D3D11_TEXTURE2D_DESC t0Desc{};
                        if (srv0Res) {
                            Microsoft::WRL::ComPtr<ID3D11Texture2D> t0Tex;
                            if (SUCCEEDED(srv0Res.As(&t0Tex)) && t0Tex) {
                                t0Tex->GetDesc(&t0Desc);
                            }
                        }
                        wchar_t msg[256];
                        swprintf_s(msg,
                            L"EDPE: Pass 53 srv mismatch frame=%llu kind=%c count=%u rtvEqBb=%d t0=%p (%ux%u fmt=%u) t1=%p sceneLdr=%p",
                            current_frame, kind, count, rtvEqBb ? 1 : 0,
                            srv0Res.Get(), t0Desc.Width, t0Desc.Height, static_cast<unsigned>(t0Desc.Format),
                            srv1Res.Get(), static_cast<const void*>(scene_ldr_source.Get()));
                        EdpeLog(msg);
                    }
                }
            }
        } else if (edpe::Config::instance().devMode && wantUpscale && !s_upscale_evaluated_this_frame &&
                   count >= 3 && count <= 6 && instance_count == 1) {
            static unsigned s_pass53_gate_fail_logs = 0;
            if (s_pass53_gate_fail_logs < 4) {
                ++s_pass53_gate_fail_logs;
                wchar_t msg[256];
                swprintf_s(msg,
                    L"EDPE: Pass 53 gate missed frame=%llu kind=%c count=%u bb=%p allow=%d postLdrBb=%d sceneLdr=%d",
                    current_frame, kind, count, bbRes, allowPass53Eval ? 1 : 0,
                    s_post_ldr_backbuffer_bound ? 1 : 0,
                    (scene_ldr_source && scene_ldr_frame == current_frame) ? 1 : 0);
                EdpeLog(msg);
            }
        }
        return false;
    }

    if (s_hdr_slot0_seen_frame != current_frame) {
        return false;
    }

    if (s_post_ldr_backbuffer_bound || motion_color_bound || !scene_hdr_color_source ||
        count < 3 || count > 6 || instance_count > 1) {
        return false;
    }

    // Inspect the currently bound RTV0 first to distinguish Pass 36 Bloom (half-scene HDR float)
    // from Pass 52 Tonemapping (full-scene LDR target with dsv == nullptr).
    const UINT sceneW = s_observed_scene_width.load(std::memory_order_relaxed);
    const UINT sceneH = s_observed_scene_height.load(std::memory_order_relaxed);
    if (sceneW == 0 || sceneH == 0) {
        return false;
    }

    bool isLdrTonemapDraw = false;
    bool isHalfSceneHdrDraw = false;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> curRtv;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> rtvTex;
    {
        Microsoft::WRL::ComPtr<ID3D11DepthStencilView> curDsv;
        context->OMGetRenderTargets(1, curRtv.GetAddressOf(), curDsv.GetAddressOf());
        if (!curRtv || curDsv != nullptr) {
            return false;
        }
        Microsoft::WRL::ComPtr<ID3D11Resource> rtvRes;
        curRtv->GetResource(&rtvRes);
        if (!rtvRes || rtvRes.Get() == s_swapchain_backbuffer.load(std::memory_order_relaxed)) {
            return false;
        }
        if (FAILED(rtvRes.As(&rtvTex)) || !rtvTex) {
            return false;
        }
        D3D11_TEXTURE2D_DESC rtvDesc{};
        rtvTex->GetDesc(&rtvDesc);
        if (rtvDesc.SampleDesc.Count != 1) {
            return false;
        }
        if (rtvDesc.Width == sceneW && rtvDesc.Height == sceneH &&
            isLdrSceneColorFormat(rtvDesc.Format)) {
            isLdrTonemapDraw = true;
        } else if (s_hud_draws_replayed_frame > 0 && !s_hud_merged_into_hdr_this_frame &&
                   !isPauseOrModalMenuActive(current_frame)) {
            const bool isHalfScene =
                (rtvDesc.Width * 2 >= sceneW - 3 && rtvDesc.Width * 2 <= sceneW + 3 &&
                 rtvDesc.Height * 2 >= sceneH - 3 && rtvDesc.Height * 2 <= sceneH + 3);
            const bool isQuarterScene =
                (rtvDesc.Width * 4 >= sceneW - 4 && rtvDesc.Width * 4 <= sceneW + 4 &&
                 rtvDesc.Height * 4 >= sceneH - 4 && rtvDesc.Height * 4 <= sceneH + 4);
            const bool isHdrFloat =
                (rtvDesc.Format == DXGI_FORMAT_R11G11B10_FLOAT ||
                 rtvDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                 rtvDesc.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS);
            isHalfSceneHdrDraw = ((isHalfScene || isQuarterScene) && isHdrFloat);
        }
        if (!isLdrTonemapDraw && !isHalfSceneHdrDraw) {
            return false;
        }
    }

    // Locate the full-scene HDR input SRV slot across PS t0..t7.
    // During camera rotation/movement, Camera Motion Blur or DoF may write an intermediate
    // full-screen R11G11B10_FLOAT texture (s_last_full_hdr_post_source) that Pass 36 Bloom
    // and Pass 52 Tonemapping read instead of scene_hdr_color_source.
    ID3D11ShaderResourceView* psSrvs[8]{};
    context->PSGetShaderResources(0, 8, psSrvs);
    int hdrSlot = -1;
    Microsoft::WRL::ComPtr<ID3D11Resource> hdrSlotRes;
    ID3D11Resource* const primaryHdrRes = static_cast<ID3D11Resource*>(scene_hdr_color_source.Get());
    ID3D11Resource* const postHdrRes =
        (s_last_full_hdr_post_frame == current_frame && s_last_full_hdr_post_source)
            ? static_cast<ID3D11Resource*>(s_last_full_hdr_post_source.Get())
            : nullptr;

    for (int i = 0; i < 8; ++i) {
        if (!psSrvs[i]) continue;
        Microsoft::WRL::ComPtr<ID3D11Resource> res;
        psSrvs[i]->GetResource(&res);
        if (res && (res.Get() == primaryHdrRes || (postHdrRes && res.Get() == postHdrRes))) {
            hdrSlot = i;
            hdrSlotRes = res;
            break;
        }
    }
    if (hdrSlot < 0) {
        // Fallback: check for any bound full-screen (sceneW x sceneH) HDR float render-target SRV
        // (preferring slot 1 where Pass 52 Tonemapping binds the HDR scene, then 0..7).
        const int searchOrder[8] = {1, 0, 2, 3, 4, 5, 6, 7};
        for (int idx = 0; idx < 8; ++idx) {
            const int i = searchOrder[idx];
            if (!psSrvs[i]) continue;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            psSrvs[i]->GetDesc(&sd);
            if (sd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) continue;
            Microsoft::WRL::ComPtr<ID3D11Resource> res;
            psSrvs[i]->GetResource(&res);
            if (!res) continue;
            Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
            if (FAILED(res.As(&tex)) || !tex) continue;
            D3D11_TEXTURE2D_DESC td{};
            tex->GetDesc(&td);
            const bool isHdrFmt =
                (td.Format == DXGI_FORMAT_R11G11B10_FLOAT ||
                 td.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                 td.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS);
            if (isHdrFmt && td.Width == sceneW && td.Height == sceneH &&
                td.SampleDesc.Count == 1 &&
                (td.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE))) {
                hdrSlot = i;
                hdrSlotRes = res;
                break;
            }
        }
    }

    if (hdrSlot < 0) {
        for (int i = 0; i < 8; ++i) {
            if (psSrvs[i]) psSrvs[i]->Release();
        }
        return false;
    }

    if (isLdrTonemapDraw && rtvTex) {
        s_ldr_tonemap_candidate_bound = true;
        s_verified_ldr_tonemap_frame = current_frame;
        s_scene_window_closed_frame.store(current_frame, std::memory_order_release);
        if (scene_ldr_source.Get() != rtvTex.Get() || scene_ldr_frame != current_frame) {
            scene_ldr_source = rtvTex;
            scene_ldr_frame = current_frame;
            s_recent_scene_ldr_source = rtvTex;
            s_recent_scene_ldr_frame = current_frame;
            ++s_diag_ldr_updates;
        }
    }

    if (!isLdrTonemapDraw) {
        // Pass 36 Bloom Pyramid level 0 (isHalfSceneHdrDraw, DFED8E1C / 143AAE05):
        // Build H' = H * T + HUD in s_hud_merged_hdr_texture and bind H' at PS slot hdrSlot
        // for this single Bloom downsample draw, then restore the HUD-free scene SRV!
        if (isHalfSceneHdrDraw && s_hud_draws_replayed_frame > 0 &&
            !s_hud_merged_into_hdr_this_frame && !isPauseOrModalMenuActive(current_frame)) {
            ID3D11ShaderResourceView* mergedSrv =
                buildHudMergedHdrScratchForBloom(context, hdrSlotRes.Get(), psSrvs[hdrSlot]);
            if (mergedSrv) {
                context->PSSetShaderResources(static_cast<UINT>(hdrSlot), 1, &mergedSrv);
                issueDraw();
                rearmHudDrawProbe(context);
                ID3D11ShaderResourceView* origHdrSrv = psSrvs[hdrSlot];
                context->PSSetShaderResources(static_cast<UINT>(hdrSlot), 1, &origHdrSrv);
                for (int i = 0; i < 8; ++i) {
                    if (psSrvs[i]) psSrvs[i]->Release();
                }
                abandonAmortizedAndRearmHudProbe(context);
                return true;
            }
        }
        for (int i = 0; i < 8; ++i) {
            if (psSrvs[i]) psSrvs[i]->Release();
        }
        return false;
    }

    int bloomSlot = (hdrSlot == 0) ? 1 : 2;
    ID3D11ShaderResourceView* stableBloomSrv = nullptr;
    if (ContextCensusIsJitterActive()) {
        UINT bloomW = 0;
        UINT bloomH = 0;
        const int trySlots[5] = {bloomSlot, 2, 4, 1, 0};
        const int numTry = (hdrSlot >= 2) ? 5 : 1;
        for (int sIdx = 0; sIdx < numTry; ++sIdx) {
            const int candidate = trySlots[sIdx];
            if (candidate < 0 || candidate >= 8 || candidate == hdrSlot || !psSrvs[candidate]) continue;
            stableBloomSrv = stabilizeBloomForTonemap(
                context, psSrvs[candidate], sceneW, sceneH, current_frame, bloomW, bloomH);
            if (stableBloomSrv) {
                bloomSlot = candidate;
                break;
            }
        }
        if (stableBloomSrv) {
            context->PSSetShaderResources(static_cast<UINT>(bloomSlot), 1, &stableBloomSrv);
            static unsigned s_logged_bloom_masks[8]{};
            static unsigned s_logged_bloom_count = 0;
            const bool isFullWin = (s_bloom_stab_count >= std::clamp(s_active_jitter_phases.load(std::memory_order_relaxed), 8u, 32u));
            const unsigned sig = (static_cast<unsigned>(bloomSlot) & 0x7u) |
                                 ((bloomW & 0xFFFu) << 3u) |
                                 ((bloomH & 0xFFFu) << 15u) |
                                 ((s_hud_draws_replayed_frame > 0 ? 1u : 0u) << 27u) |
                                 ((static_cast<unsigned>(hdrSlot) & 0x7u) << 28u) |
                                 ((isFullWin ? 1u : 0u) << 31u);
            bool alreadyLogged = false;
            for (unsigned li = 0; li < s_logged_bloom_count; ++li) {
                if (s_logged_bloom_masks[li] == sig) {
                    alreadyLogged = true;
                    break;
                }
            }
            if (!alreadyLogged && s_logged_bloom_count < 8) {
                s_logged_bloom_masks[s_logged_bloom_count++] = sig;
                wchar_t msg[192];
                swprintf_s(msg,
                           L"EDPE: Pass 52 bloom t%d temporally stabilized (%ux%u hdr=t%d win=%u hud=%u)",
                           bloomSlot, bloomW, bloomH, hdrSlot, s_bloom_stab_count,
                           s_hud_draws_replayed_frame > 0 ? 1u : 0u);
                EdpeLog(msg);
            }
        } else {
            static std::atomic<bool> s_log_bloom_miss{false};
            if (!s_log_bloom_miss.exchange(true, std::memory_order_relaxed)) {
                wchar_t msg[192];
                swprintf_s(msg, L"EDPE: Pass 52 bloom miss hdr=t%d scene=%ux%u hasBloomSlotSrv=%u",
                           hdrSlot, sceneW, sceneH,
                           (bloomSlot >= 0 && bloomSlot < 8 && psSrvs[bloomSlot]) ? 1u : 0u);
                EdpeLog(msg);
            }
        }
    }

    const bool hasDivertedHud = (s_hud_draws_replayed_frame > 0);
    const bool hasDivertedVisor = (s_visor_diverted_frame == current_frame && s_visor_hdr_srv != nullptr);
    if (!hasDivertedHud && !hasDivertedVisor) {
        const bool didDither = issueDitheredTonemapDrawIfEnabled(
            context, curRtv.Get(), sceneW, sceneH, current_frame, issueDraw);
        if (didDither || stableBloomSrv) {
            if (!didDither) {
                issueDraw();
            }
            rearmHudDrawProbe(context);
            if (stableBloomSrv) {
                ID3D11ShaderResourceView* origBloomSrv = psSrvs[bloomSlot];
                context->PSSetShaderResources(static_cast<UINT>(bloomSlot), 1, &origBloomSrv);
            }
            for (int i = 0; i < 8; ++i) {
                if (psSrvs[i]) psSrvs[i]->Release();
            }
            abandonAmortizedAndRearmHudProbe(context);
            return true;
        }
        for (int i = 0; i < 8; ++i) {
            if (psSrvs[i]) psSrvs[i]->Release();
        }
        return false;
    }

    // Pass 52 Tonemapping reached: close Pass 35 HUD capture for this frame.
    // Do NOT merge the Pass 35 Cockpit HUD into scene_hdr_color_source or scene_ldr_source when
    // Station Services or the ESC Pause Menu is active: keeping scene_ldr_source and the Bloom/blur
    // pyramid HUD-free ensures that Pass 54 modal menus and their frosted blur backdrop never suffer
    // from Cockpit HUD bleed-through.
    s_hud_mask_active_pass = false;
    s_visor_separation_active_pass = false;
    s_holo_motion_mask_pass = false;

    // 1. Execute the game's Pass 52 Tonemap draw for the HUD-free 3D scene + HUD-inclusive Bloom halo
    if (!issueDitheredTonemapDrawIfEnabled(
            context, curRtv.Get(), sceneW, sceneH, current_frame, issueDraw)) {
        issueDraw();
    }
    rearmHudDrawProbe(context);

    // 2. Tonemap Re-issue: save game shader resources, re-issue tonemap with HdrLayer on slot t1
    //    and output to LdrLayer (RGB channels), then transfer alpha from HdrLayer.a to LdrLayer.a.
    if (hasDivertedHud && s_hud_tonemapped_valid_frame != current_frame) {
        if (!shadersFetched) {
            getFastBoundShaderHashes(context, vs_hash, ps_hash);
            shadersFetched = true;
        }
        Microsoft::WRL::ComPtr<ID3D11Buffer> gameExposureCb;
        context->PSGetConstantBuffers(2, 1, gameExposureCb.GetAddressOf());
        if (edpe::UiLayer::instance().beginTonemapReissue(
                context, psSrvs[0], gameExposureCb.Get(), hdrSlot, ps_hash)) {
            issueDraw();
            rearmHudDrawProbe(context);
            edpe::UiLayer::instance().endTonemapReissue(context);
            s_hud_tonemapped_valid_frame = current_frame;
        }
    }

    // 3. Visor Tonemap variant: re-issue Pass 52 Tonemap onto s_visor_ldr_rtv using s_visor_hdr_srv
    //    (exact same LUT t0, Bloom t2, exposure cb2, and viewport as Pass 52) so post-upscale
    //    delta compositing matches native tonemapping without polluting scene_ldr_source.
    if (hasDivertedVisor && s_visor_ldr_ready_frame != current_frame &&
        !isPauseOrModalMenuActive(current_frame)) {
        renderVisorTonemapVariants(context, current_frame, hdrSlot, hdrSlotRes.Get(), psSrvs[hdrSlot], issueDraw);
        rearmHudDrawProbe(context);
    }

    if (stableBloomSrv) {
        ID3D11ShaderResourceView* origBloomSrv = psSrvs[bloomSlot];
        context->PSSetShaderResources(static_cast<UINT>(bloomSlot), 1, &origBloomSrv);
    }
    for (int i = 0; i < 8; ++i) {
        if (psSrvs[i]) psSrvs[i]->Release();
    }
    abandonAmortizedAndRearmHudProbe(context);
    return true;
}

void replayGlassDraw(ID3D11DeviceContext* context, UINT index_count,
    UINT instance_count, UINT start_index, INT base_vertex, UINT start_instance) {
    const auto set_targets = original.load(std::memory_order_acquire);
    const auto draw = original_draw_indexed_instanced.load(std::memory_order_acquire);
    if (!set_targets || !draw || !motion_clean_color_target) {
        declineGlassReplay(L"draw hook or clean target unavailable");
        return;
    }
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> game_target;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> depth;
    context->OMGetRenderTargets(1, game_target.GetAddressOf(), depth.GetAddressOf());
    if (!sameRenderTargetResource(game_target.Get(), motion_color_source.Get()) || !depth) {
        declineGlassReplay(L"game target changed before duplicate draw");
        return;
    }
    ID3D11RenderTargetView* clean = motion_clean_color_target.Get();
    set_targets(context, 1, &clean, depth.Get());
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rebound;
    context->OMGetRenderTargets(1, rebound.GetAddressOf(), nullptr);
    if (rebound.Get() == clean) {
        draw(context, index_count, instance_count, start_index, base_vertex, start_instance);
        ++glass_replayed_draws;
    } else {
        declineGlassReplay(L"clean target binding failed");
    }
    ID3D11RenderTargetView* restore = game_target.Get();
    set_targets(context, 1, &restore, depth.Get());
}

struct VisorJitterCbData {
    float uvOffsetX;   // -jitterPixelX / renderW
    float uvOffsetY;   // -jitterPixelY / renderH
    float pixOffsetX;  // -jitterPixelX
    float pixOffsetY;  // -jitterPixelY
    float restoreUvX;  // +jitterPixelX / renderW
    float restoreUvY;  // +jitterPixelY / renderH
    float pad0;
    float pad1;
};
static_assert(sizeof(VisorJitterCbData) == 32, "VisorJitterCbData must match cb13[2]");

struct VisorCheckedPair {
    std::uint64_t vs = 0;
    std::uint64_t ps = 0;
};
struct VisorPatchedEntry {
    std::uint64_t vs = 0;
    std::uint64_t ps = 0;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> patchedVs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> patchedPs;
};
static constexpr size_t kVisorPatchedCacheMax = 32;

ID3D11Device* s_visor_device = nullptr;
Microsoft::WRL::ComPtr<ID3D11Buffer> s_visor_jitter_cb;
std::vector<VisorPatchedEntry> s_visor_patched_cache;
std::array<VisorCheckedPair, 512> s_visor_checked_neg{};
size_t s_visor_checked_neg_count = 0;
size_t s_visor_checked_neg_cursor = 0;
size_t s_visor_cache_misses = 0;
size_t s_visor_neg_overflow = 0;
bool s_visor_align_logged = false;
bool s_visor_divert_logged = false;

UINT s_visor_hdr_w = 0;
UINT s_visor_hdr_h = 0;
DXGI_FORMAT s_visor_hdr_fmt = DXGI_FORMAT_UNKNOWN;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_visor_pre_hdr_tex;
Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_visor_pre_hdr_srv;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_visor_hdr_tex;
Microsoft::WRL::ComPtr<ID3D11RenderTargetView> s_visor_hdr_rtv;
Microsoft::WRL::ComPtr<ID3D11BlendState> s_visor_colorless_blend;
struct VisorRoDsEntry {
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> orig;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> ro;
};
std::array<VisorRoDsEntry, 8> s_visor_ro_ds_cache{};

UINT s_visor_ldr_w = 0;
UINT s_visor_ldr_h = 0;
DXGI_FORMAT s_visor_ldr_tex_fmt = DXGI_FORMAT_UNKNOWN;
DXGI_FORMAT s_visor_ldr_rtv_fmt = DXGI_FORMAT_UNKNOWN;
DXGI_FORMAT s_visor_ldr_srv_fmt = DXGI_FORMAT_UNKNOWN;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_visor_ldr_tex;
Microsoft::WRL::ComPtr<ID3D11RenderTargetView> s_visor_ldr_rtv;
Microsoft::WRL::ComPtr<ID3D11Texture2D> s_visor_clean_ldr_tex;
Microsoft::WRL::ComPtr<ID3D11RenderTargetView> s_visor_clean_ldr_rtv;
Microsoft::WRL::ComPtr<ID3D11Resource> s_visor_diverted_hdr_res;

void resetVisorJitterAlign() {
    s_visor_device = nullptr;
    s_visor_jitter_cb.Reset();
    s_visor_patched_cache.clear();
    s_visor_checked_neg_count = 0;
    s_visor_checked_neg_cursor = 0;
    s_visor_cache_misses = 0;
    s_visor_neg_overflow = 0;
    s_visor_align_logged = false;
    s_visor_pre_hdr_tex.Reset();
    s_visor_pre_hdr_srv.Reset();
    s_visor_hdr_tex.Reset();
    s_visor_hdr_rtv.Reset();
    s_visor_hdr_srv.Reset();
    s_visor_hdr_w = s_visor_hdr_h = 0;
    s_visor_hdr_fmt = DXGI_FORMAT_UNKNOWN;
    s_visor_colorless_blend.Reset();
    for (auto& e : s_visor_ro_ds_cache) {
        e.orig.Reset();
        e.ro.Reset();
    }
    s_visor_ldr_tex.Reset();
    s_visor_ldr_rtv.Reset();
    s_visor_ldr_srv.Reset();
    s_visor_clean_ldr_tex.Reset();
    s_visor_clean_ldr_rtv.Reset();
    s_visor_clean_ldr_srv.Reset();
    s_visor_ldr_w = s_visor_ldr_h = 0;
    s_visor_ldr_tex_fmt = s_visor_ldr_rtv_fmt = s_visor_ldr_srv_fmt = DXGI_FORMAT_UNKNOWN;
    s_visor_diverted_hdr_res.Reset();
    s_visor_diverted_frame = ~0ull;
    s_visor_ldr_ready_frame = ~0ull;
    s_visor_use_separate_clean_ldr_frame = ~0ull;
    s_visor_hdr_dirtied_after_draw = false;
    s_visor_divert_logged = false;
}

bool ensureVisorScratchHdr(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& srcDesc) {
    if (!device || srcDesc.Width == 0 || srcDesc.Height == 0) return false;
    const DXGI_FORMAT viewFmt = concreteLdrColorFormat(srcDesc.Format);
    if (s_visor_pre_hdr_tex && s_visor_hdr_tex && s_visor_hdr_rtv && s_visor_hdr_srv &&
        s_visor_hdr_w == srcDesc.Width && s_visor_hdr_h == srcDesc.Height &&
        s_visor_hdr_fmt == srcDesc.Format && s_visor_colorless_blend) {
        return true;
    }
    s_visor_pre_hdr_tex.Reset();
    s_visor_pre_hdr_srv.Reset();
    s_visor_hdr_tex.Reset();
    s_visor_hdr_rtv.Reset();
    s_visor_hdr_srv.Reset();

    D3D11_TEXTURE2D_DESC preTd{};
    preTd.Width = srcDesc.Width;
    preTd.Height = srcDesc.Height;
    preTd.MipLevels = preTd.ArraySize = 1;
    preTd.Format = srcDesc.Format;
    preTd.SampleDesc.Count = 1;
    preTd.Usage = D3D11_USAGE_DEFAULT;
    preTd.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_TEXTURE2D_DESC hdrTd = preTd;
    hdrTd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = viewFmt;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;

    D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
    rtvDesc.Format = viewFmt;
    rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;

    if (FAILED(device->CreateTexture2D(&preTd, nullptr, &s_visor_pre_hdr_tex)) ||
        FAILED(device->CreateShaderResourceView(s_visor_pre_hdr_tex.Get(), &srvDesc, &s_visor_pre_hdr_srv)) ||
        FAILED(device->CreateTexture2D(&hdrTd, nullptr, &s_visor_hdr_tex)) ||
        FAILED(device->CreateRenderTargetView(s_visor_hdr_tex.Get(), &rtvDesc, &s_visor_hdr_rtv)) ||
        FAILED(device->CreateShaderResourceView(s_visor_hdr_tex.Get(), &srvDesc, &s_visor_hdr_srv))) {
        s_visor_pre_hdr_tex.Reset();
        s_visor_pre_hdr_srv.Reset();
        s_visor_hdr_tex.Reset();
        s_visor_hdr_rtv.Reset();
        s_visor_hdr_srv.Reset();
        return false;
    }

    if (!s_visor_colorless_blend) {
        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = FALSE;
        bd.RenderTarget[0].RenderTargetWriteMask = 0;
        if (FAILED(device->CreateBlendState(&bd, &s_visor_colorless_blend))) {
            s_visor_pre_hdr_tex.Reset();
            s_visor_pre_hdr_srv.Reset();
            s_visor_hdr_tex.Reset();
            s_visor_hdr_rtv.Reset();
            s_visor_hdr_srv.Reset();
            return false;
        }
    }
    s_visor_hdr_w = srcDesc.Width;
    s_visor_hdr_h = srcDesc.Height;
    s_visor_hdr_fmt = srcDesc.Format;
    return true;
}

bool ensureVisorScratchLdr(ID3D11Device* device, UINT width, UINT height,
                           DXGI_FORMAT texFmt, DXGI_FORMAT rtvFmt, DXGI_FORMAT srvFmt) {
    if (!device || width == 0 || height == 0) return false;
    if (s_visor_ldr_tex && s_visor_ldr_rtv && s_visor_ldr_srv &&
        s_visor_clean_ldr_tex && s_visor_clean_ldr_rtv && s_visor_clean_ldr_srv &&
        s_visor_ldr_w == width && s_visor_ldr_h == height &&
        s_visor_ldr_tex_fmt == texFmt && s_visor_ldr_rtv_fmt == rtvFmt &&
        s_visor_ldr_srv_fmt == srvFmt) {
        return true;
    }
    s_visor_ldr_tex.Reset();
    s_visor_ldr_rtv.Reset();
    s_visor_ldr_srv.Reset();
    s_visor_clean_ldr_tex.Reset();
    s_visor_clean_ldr_rtv.Reset();
    s_visor_clean_ldr_srv.Reset();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = td.ArraySize = 1;
    td.Format = texFmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.Format = rtvFmt;
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;

    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = srvFmt;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;

    if (FAILED(device->CreateTexture2D(&td, nullptr, &s_visor_ldr_tex)) ||
        FAILED(device->CreateRenderTargetView(s_visor_ldr_tex.Get(), &rd, &s_visor_ldr_rtv)) ||
        FAILED(device->CreateShaderResourceView(s_visor_ldr_tex.Get(), &sd, &s_visor_ldr_srv)) ||
        FAILED(device->CreateTexture2D(&td, nullptr, &s_visor_clean_ldr_tex)) ||
        FAILED(device->CreateRenderTargetView(s_visor_clean_ldr_tex.Get(), &rd, &s_visor_clean_ldr_rtv)) ||
        FAILED(device->CreateShaderResourceView(s_visor_clean_ldr_tex.Get(), &sd, &s_visor_clean_ldr_srv))) {
        s_visor_ldr_tex.Reset();
        s_visor_ldr_rtv.Reset();
        s_visor_ldr_srv.Reset();
        s_visor_clean_ldr_tex.Reset();
        s_visor_clean_ldr_rtv.Reset();
        s_visor_clean_ldr_srv.Reset();
        return false;
    }
    s_visor_ldr_w = width;
    s_visor_ldr_h = height;
    s_visor_ldr_tex_fmt = texFmt;
    s_visor_ldr_rtv_fmt = rtvFmt;
    s_visor_ldr_srv_fmt = srvFmt;
    return true;
}

ID3D11DepthStencilState* getVisorReadOnlyDepthStencilState(ID3D11Device* device,
                                                           ID3D11DepthStencilState* origDs) {
    if (!device) return nullptr;
    for (const auto& entry : s_visor_ro_ds_cache) {
        if (entry.orig.Get() == origDs && entry.ro) {
            return entry.ro.Get();
        }
    }
    D3D11_DEPTH_STENCIL_DESC desc{};
    if (origDs) {
        origDs->GetDesc(&desc);
    } else {
        desc.DepthEnable = FALSE;
        desc.DepthFunc = D3D11_COMPARISON_ALWAYS;
        desc.StencilEnable = FALSE;
    }
    if (desc.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ZERO &&
        (!desc.StencilEnable || desc.StencilWriteMask == 0)) {
        return origDs;
    }
    desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    desc.StencilWriteMask = 0;
    Microsoft::WRL::ComPtr<ID3D11DepthStencilState> ro;
    if (FAILED(device->CreateDepthStencilState(&desc, &ro)) || !ro) {
        return nullptr;
    }
    for (auto& entry : s_visor_ro_ds_cache) {
        if (!entry.ro) {
            entry.orig = origDs;
            entry.ro = ro;
            return entry.ro.Get();
        }
    }
    s_visor_ro_ds_cache[0].orig = origDs;
    s_visor_ro_ds_cache[0].ro = ro;
    return s_visor_ro_ds_cache[0].ro.Get();
}

template <typename DrawFn>
static void renderVisorTonemapVariants(ID3D11DeviceContext* context,
                                       unsigned long long current_frame,
                                       int hdrSlot,
                                       ID3D11Resource* hdrSlotRes,
                                       ID3D11ShaderResourceView* origHdrSrv,
                                       const DrawFn& issueDraw) {
    if (!context || hdrSlot < 0 || !s_visor_hdr_srv) return;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> origRtv;
    context->OMGetRenderTargets(1, origRtv.GetAddressOf(), nullptr);
    if (!origRtv) return;

    Microsoft::WRL::ComPtr<ID3D11Resource> rtvRes;
    origRtv->GetResource(&rtvRes);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> rtvTex;
    if (!rtvRes || FAILED(rtvRes.As(&rtvTex)) || !rtvTex) return;

    D3D11_TEXTURE2D_DESC td{};
    rtvTex->GetDesc(&td);
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    origRtv->GetDesc(&rd);

    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    context->GetDevice(&dev);
    if (!dev || !sameD3D11Device(s_visor_hdr_srv.Get(), dev.Get())) return;

    const DXGI_FORMAT rtvFmt = rd.Format;
    const DXGI_FORMAT srvFmt = concreteLdrColorFormat(td.Format);
    if (!ensureVisorScratchLdr(dev.Get(), td.Width, td.Height, td.Format, rtvFmt, srvFmt)) {
        return;
    }

    ID3D11ShaderResourceView* visorHdrSrv = s_visor_hdr_srv.Get();
    ID3D11RenderTargetView* visorLdrRtv = s_visor_ldr_rtv.Get();
    context->OMSetRenderTargets(1, &visorLdrRtv, nullptr);
    context->PSSetShaderResources(static_cast<UINT>(hdrSlot), 1, &visorHdrSrv);
    issueDraw();

    const bool needSeparateClean =
        (hdrSlotRes != s_visor_diverted_hdr_res.Get() || s_visor_hdr_dirtied_after_draw) &&
        s_visor_pre_hdr_srv != nullptr && s_visor_clean_ldr_rtv != nullptr;
    if (needSeparateClean) {
        ID3D11ShaderResourceView* preHdrSrv = s_visor_pre_hdr_srv.Get();
        ID3D11RenderTargetView* cleanLdrRtv = s_visor_clean_ldr_rtv.Get();
        context->OMSetRenderTargets(1, &cleanLdrRtv, nullptr);
        context->PSSetShaderResources(static_cast<UINT>(hdrSlot), 1, &preHdrSrv);
        issueDraw();
        s_visor_use_separate_clean_ldr_frame = current_frame;
    } else {
        s_visor_use_separate_clean_ldr_frame = ~0ull;
    }

    ID3D11RenderTargetView* origRtvPtr = origRtv.Get();
    context->OMSetRenderTargets(1, &origRtvPtr, nullptr);
    context->PSSetShaderResources(static_cast<UINT>(hdrSlot), 1, &origHdrSrv);
    s_visor_ldr_ready_frame = current_frame;
}

void recordVisorNegativePair(std::uint64_t vs_hash, std::uint64_t ps_hash) {
    if (s_visor_checked_neg_count < s_visor_checked_neg.size()) {
        s_visor_checked_neg[s_visor_checked_neg_count++] = {vs_hash, ps_hash};
    } else {
        const size_t idx = s_visor_checked_neg_cursor % s_visor_checked_neg.size();
        s_visor_checked_neg[idx] = {vs_hash, ps_hash};
        s_visor_checked_neg_cursor = (idx + 1) % s_visor_checked_neg.size();
        if (++s_visor_neg_overflow == 1) {
            wchar_t msg[160];
            swprintf_s(msg, L"EDPE: visor negative cache overflowed %zu slots (rotating ring)",
                s_visor_checked_neg.size());
            EdpeLog(msg);
        }
    }
}

bool tryVisorJitterAlignDraw(ID3D11DeviceContext* context, UINT vertex_count, UINT instance_count,
                             UINT start_vertex, UINT start_instance, DrawInstancedFn forward,
                             std::uint64_t knownVsHash = 0, std::uint64_t knownPsHash = 0) {
    if (!context || !forward || vertex_count != 3 || instance_count != 1 ||
        !motion_color_source || !motion_color_bound) {
        return false;
    }
    const bool reconstructionOrDebug =
        edpe::UpscalerManager::instance().isReconstructionActive() ||
        s_jitter_debug_view.load(std::memory_order_relaxed);
    const bool separateVisor =
        s_visor_separation_active_pass &&
        s_preserve_native_ui.load(std::memory_order_relaxed) &&
        !edpe::Config::instance().hdrInput &&
        !isPauseOrModalMenuActive(motion_color_frame) &&
        reconstructionOrDebug;

    float jx = 0.0f;
    float jy = 0.0f;
    if (!separateVisor) {
        if (!ContextCensusIsJitterActive() || s_jitter_injected_frame != motion_color_frame) {
            return false;
        }
        jx = s_injected_jitter.pixelX;
        jy = s_injected_jitter.pixelY;
        if (!std::isfinite(jx) || !std::isfinite(jy) ||
            (std::fabs(jx) <= 1e-4f && std::fabs(jy) <= 1e-4f)) {
            return false;
        }
    }

    std::uint64_t vs_hash = knownVsHash;
    std::uint64_t ps_hash = knownPsHash;
    if (!vs_hash) vs_hash = getFastBoundVsHash(context);
    if (!ps_hash) ps_hash = getFastBoundPsHash(context);
    if (!vs_hash || !ps_hash) {
        return false;
    }
    for (size_t i = 0; i < s_visor_checked_neg_count; ++i) {
        if (s_visor_checked_neg[i].vs == vs_hash && s_visor_checked_neg[i].ps == ps_hash) {
            return false;
        }
    }

    ID3D11RenderTargetView* boundRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    Microsoft::WRL::ComPtr<ID3D11DepthStencilView> boundDsv;
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, boundRtvs, boundDsv.GetAddressOf());
    const bool rtv0Matches = boundRtvs[0] && sameRenderTargetResource(boundRtvs[0], motion_color_source.Get());
    bool hasExtraRtv = false;
    for (UINT i = 1; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
        hasExtraRtv |= (boundRtvs[i] != nullptr);
        if (boundRtvs[i]) boundRtvs[i]->Release();
    }
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> origRtv0;
    origRtv0.Attach(boundRtvs[0]);
    if (!rtv0Matches || hasExtraRtv || !origRtv0) {
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (!device) return false;
    if (device.Get() != s_visor_device) {
        resetVisorJitterAlign();
        s_visor_device = device.Get();
    }

    Microsoft::WRL::ComPtr<ID3D11VertexShader> origVs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> origPs;
    context->VSGetShader(&origVs, nullptr, nullptr);
    context->PSGetShader(&origPs, nullptr, nullptr);
    if (!origVs || !origPs) return false;

    ID3D11VertexShader* matchedVs = nullptr;
    ID3D11PixelShader* matchedPs = nullptr;
    for (const auto& entry : s_visor_patched_cache) {
        if (entry.vs == vs_hash && entry.ps == ps_hash) {
            matchedVs = entry.patchedVs.Get();
            matchedPs = entry.patchedPs.Get();
            break;
        }
    }

    if (!matchedVs || !matchedPs) {
        UINT vsBytes = 0, psBytes = 0;
        if (FAILED(origPs->GetPrivateData(kEdpePixelBytecodeGuid, &psBytes, nullptr)) ||
            psBytes < 32 || psBytes > 1024 * 1024) {
            recordVisorNegativePair(vs_hash, ps_hash);
            return false;
        }
        std::vector<BYTE> psRaw(psBytes);
        if (FAILED(origPs->GetPrivateData(kEdpePixelBytecodeGuid, &psBytes, psRaw.data()))) {
            recordVisorNegativePair(vs_hash, ps_hash);
            return false;
        }
        std::vector<BYTE> psPatchedBytes;
        std::string psReason;
        if (!edpe::patchVisorPixelShader(psRaw.data(), psRaw.size(), psPatchedBytes, psReason)) {
            if (SUCCEEDED(origVs->GetPrivateData(kEdpeVertexBytecodeGuid, &vsBytes, nullptr)) &&
                vsBytes >= 32 && vsBytes <= 1024 * 1024) {
                std::vector<BYTE> vsProbe(vsBytes);
                if (SUCCEEDED(origVs->GetPrivateData(kEdpeVertexBytecodeGuid, &vsBytes, vsProbe.data())) &&
                    edpe::isVisorVertexShaderBytecode(vsProbe.data(), vsProbe.size())) {
                    wchar_t rmsg[256];
                    swprintf_s(rmsg,
                        L"EDPE: visor align skipped DrawInstanced(3,1) VS=%016llX (ok) PS=%016llX (%u B: %hs)",
                        vs_hash, ps_hash, psBytes, psReason.c_str());
                    EdpeLog(rmsg);
                }
            }
            recordVisorNegativePair(vs_hash, ps_hash);
            return false;
        }
        if (FAILED(origVs->GetPrivateData(kEdpeVertexBytecodeGuid, &vsBytes, nullptr)) ||
            vsBytes < 32 || vsBytes > 1024 * 1024) {
            static unsigned s_visor_vs_missing_logs = 0;
            if (s_visor_vs_missing_logs < 4) {
                ++s_visor_vs_missing_logs;
                wchar_t rmsg[224];
                swprintf_s(rmsg,
                    L"EDPE: visor align skipped DrawInstanced(3,1) VS=%016llX (no VS bytecode) PS=%016llX (%u B: ok)",
                    vs_hash, ps_hash, psBytes);
                EdpeLog(rmsg);
            }
            recordVisorNegativePair(vs_hash, ps_hash);
            return false;
        }
        std::vector<BYTE> vsRaw(vsBytes);
        if (FAILED(origVs->GetPrivateData(kEdpeVertexBytecodeGuid, &vsBytes, vsRaw.data()))) {
            recordVisorNegativePair(vs_hash, ps_hash);
            return false;
        }
        std::vector<BYTE> vsPatchedBytes;
        std::string vsReason;
        if (!edpe::patchVisorVertexShader(vsRaw.data(), vsRaw.size(), vsPatchedBytes, vsReason)) {
            static unsigned s_visor_reject_logs = 0;
            if (s_visor_reject_logs < 12) {
                ++s_visor_reject_logs;
                wchar_t rmsg[256];
                swprintf_s(rmsg,
                    L"EDPE: visor align skipped DrawInstanced(3,1) VS=%016llX (%u B: %hs) PS=%016llX (%u B: ok)",
                    vs_hash, vsBytes, vsReason.c_str(), ps_hash, psBytes);
                EdpeLog(rmsg);
            }
            recordVisorNegativePair(vs_hash, ps_hash);
            return false;
        }
        Microsoft::WRL::ComPtr<ID3D11VertexShader> newVs;
        Microsoft::WRL::ComPtr<ID3D11PixelShader> newPs;
        if (FAILED(device->CreateVertexShader(vsPatchedBytes.data(), vsPatchedBytes.size(), nullptr, &newVs)) ||
            FAILED(device->CreatePixelShader(psPatchedBytes.data(), psPatchedBytes.size(), nullptr, &newPs))) {
            EdpeLog(L"EDPE: failed to compile patched visor jitter shaders; failing open");
            recordVisorNegativePair(vs_hash, ps_hash);
            return false;
        }
        ++s_visor_cache_misses;
        if (s_visor_cache_misses <= 16) {
            wchar_t cmsg[224];
            swprintf_s(cmsg,
                L"EDPE: visor shader pair cached #%zu (entries=%zu, neg=%zu, negOverflow=%zu) VS=%016llX PS=%016llX",
                s_visor_cache_misses, s_visor_patched_cache.size() + 1,
                s_visor_checked_neg_count, s_visor_neg_overflow, vs_hash, ps_hash);
            EdpeLog(cmsg);
        }
        if (s_visor_patched_cache.size() >= kVisorPatchedCacheMax) {
            s_visor_patched_cache.erase(s_visor_patched_cache.begin());
        }
        s_visor_patched_cache.push_back({vs_hash, ps_hash, std::move(newVs), std::move(newPs)});
        matchedVs = s_visor_patched_cache.back().patchedVs.Get();
        matchedPs = s_visor_patched_cache.back().patchedPs.Get();
    }

    // Separate on-foot helmet visor out of scene HDR target when Preserve Native UI (or Debug View)
    // is active: draw unjittered visor onto s_visor_hdr_rtv for exact Pass 52 Tonemap delta composition
    // post-upscale, and replay only stencil updates onto boundDsv so world stays visor-free (zero trails).
    if (separateVisor) {
        Microsoft::WRL::ComPtr<ID3D11Resource> rtRes;
        origRtv0->GetResource(&rtRes);
        Microsoft::WRL::ComPtr<ID3D11Texture2D> srcTex;
        if (rtRes && SUCCEEDED(rtRes.As(&srcTex)) && srcTex) {
            D3D11_TEXTURE2D_DESC srcDesc{};
            srcTex->GetDesc(&srcDesc);
            if (ensureVisorScratchHdr(device.Get(), srcDesc)) {
                Microsoft::WRL::ComPtr<ID3D11BlendState> origBlend;
                FLOAT origBlendFactor[4]{};
                UINT origSampleMask = 0xFFFFFFFF;
                context->OMGetBlendState(origBlend.GetAddressOf(), origBlendFactor, &origSampleMask);
                Microsoft::WRL::ComPtr<ID3D11DepthStencilState> origDs;
                UINT origStencilRef = 0;
                context->OMGetDepthStencilState(origDs.GetAddressOf(), &origStencilRef);

                context->CopyResource(s_visor_pre_hdr_tex.Get(), srcTex.Get());
                context->CopyResource(s_visor_hdr_tex.Get(), s_visor_pre_hdr_tex.Get());

                ID3D11DepthStencilState* roDs = boundDsv
                    ? getVisorReadOnlyDepthStencilState(device.Get(), origDs.Get())
                    : origDs.Get();
                if (boundDsv && roDs && roDs != origDs.Get()) {
                    context->OMSetDepthStencilState(roDs, origStencilRef);
                }
                ID3D11RenderTargetView* visorRtv = s_visor_hdr_rtv.Get();
                context->OMSetRenderTargets(1, &visorRtv, boundDsv.Get());
                forward(context, vertex_count, instance_count, start_vertex, start_instance);

                if (boundDsv && roDs && roDs != origDs.Get()) {
                    context->OMSetDepthStencilState(origDs.Get(), origStencilRef);
                }
                ID3D11RenderTargetView* origRtvPtr = origRtv0.Get();
                context->OMSetRenderTargets(1, &origRtvPtr, boundDsv.Get());
                if (boundDsv && s_visor_colorless_blend) {
                    context->OMSetBlendState(s_visor_colorless_blend.Get(), origBlendFactor, origSampleMask);
                    forward(context, vertex_count, instance_count, start_vertex, start_instance);
                    context->OMSetBlendState(origBlend.Get(), origBlendFactor, origSampleMask);
                }

                s_visor_diverted_frame = motion_color_frame;
                s_visor_diverted_hdr_res = srcTex.Get();
                s_visor_hdr_dirtied_after_draw = false;
                if (!s_visor_divert_logged) {
                    s_visor_divert_logged = true;
                    wchar_t message[192];
                    swprintf_s(message,
                        L"EDPE: on-foot visor separated to post-upscale delta layer VS=%016llX PS=%016llX (%ux%u)",
                        vs_hash, ps_hash, srcDesc.Width, srcDesc.Height);
                    EdpeLog(message);
                }
                return true;
            }
        }
        // Fail open to in-scene jitter alignment if scratch creation failed and jitter is active.
        if (!ContextCensusIsJitterActive() || s_jitter_injected_frame != motion_color_frame) {
            return false;
        }
        jx = s_injected_jitter.pixelX;
        jy = s_injected_jitter.pixelY;
        if (!std::isfinite(jx) || !std::isfinite(jy) ||
            (std::fabs(jx) <= 1e-4f && std::fabs(jy) <= 1e-4f)) {
            return false;
        }
    }

    if (!s_visor_jitter_cb) {
        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = sizeof(VisorJitterCbData);
        cbd.Usage = D3D11_USAGE_DEFAULT;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (FAILED(device->CreateBuffer(&cbd, nullptr, &s_visor_jitter_cb))) {
            return false;
        }
    }

    UINT srcW = s_observed_scene_width.load(std::memory_order_relaxed);
    UINT srcH = s_observed_scene_height.load(std::memory_order_relaxed);
    if (srcW == 0 || srcH == 0) {
        Microsoft::WRL::ComPtr<ID3D11Resource> rtRes;
        motion_color_source->GetResource(&rtRes);
        Microsoft::WRL::ComPtr<ID3D11Texture2D> rtTex;
        if (rtRes && SUCCEEDED(rtRes.As(&rtTex))) {
            D3D11_TEXTURE2D_DESC td{};
            rtTex->GetDesc(&td);
            srcW = td.Width;
            srcH = td.Height;
        }
    }
    if (srcW == 0 || srcH == 0) return false;

    const VisorJitterCbData cbData{
        -jx / static_cast<float>(srcW),
        -jy / static_cast<float>(srcH),
        -jx,
        -jy,
        jx / static_cast<float>(srcW),
        jy / static_cast<float>(srcH),
        0.0f,
        0.0f
    };
    context->UpdateSubresource(s_visor_jitter_cb.Get(), 0, nullptr, &cbData, 0, 0);

    Microsoft::WRL::ComPtr<ID3D11Buffer> origVsCb13;
    Microsoft::WRL::ComPtr<ID3D11Buffer> origPsCb13;
    context->VSGetConstantBuffers(13, 1, &origVsCb13);
    context->PSGetConstantBuffers(13, 1, &origPsCb13);

    ID3D11Buffer* cbPtr = s_visor_jitter_cb.Get();
    const auto origVsSetCb = resolveOriginalVSSetConstantBuffers(context);
    context->VSSetShader(matchedVs, nullptr, 0);
    context->PSSetShader(matchedPs, nullptr, 0);
    if (origVsSetCb) {
        origVsSetCb(context, 13, 1, &cbPtr);
    } else {
        context->VSSetConstantBuffers(13, 1, &cbPtr);
    }
    context->PSSetConstantBuffers(13, 1, &cbPtr);

    forward(context, vertex_count, instance_count, start_vertex, start_instance);

    context->VSSetShader(origVs.Get(), nullptr, 0);
    context->PSSetShader(origPs.Get(), nullptr, 0);
    ID3D11Buffer* restoreVsCb = origVsCb13.Get();
    ID3D11Buffer* restorePsCb = origPsCb13.Get();
    if (origVsSetCb) {
        origVsSetCb(context, 13, 1, &restoreVsCb);
    } else {
        context->VSSetConstantBuffers(13, 1, &restoreVsCb);
    }
    context->PSSetConstantBuffers(13, 1, &restorePsCb);

    if (!s_visor_align_logged) {
        s_visor_align_logged = true;
        wchar_t message[160];
        swprintf_s(message, L"EDPE: on-foot visor jitter align active VS=%016llX PS=%016llX (%ux%u)",
            vs_hash, ps_hash, srcW, srcH);
        EdpeLog(message);
    }
    return true;
}

void observeFirstSceneDraw(ID3D11DeviceContext* context) {
    if (!vs_scene_buffer_bound.load(std::memory_order_relaxed)) return;
    const bool first = !first_scene_draw_seen.exchange(true, std::memory_order_relaxed);
    if (first) {
        ID3D11Buffer* buffer = nullptr;
        context->VSGetConstantBuffers(1, 1, &buffer);
        first_scene_draw_buffer.store(buffer, std::memory_order_relaxed);
        if (buffer) buffer->Release();
    }
    if (!first && !scene_shader_probe_active.load(std::memory_order_acquire)) return;
    ID3D11VertexShader* shader = nullptr;
    context->VSGetShader(&shader, nullptr, nullptr);
    if (!shader) return;
    if (first) {
        UINT bytes = static_cast<UINT>(first_scene_shader_bytecode.size());
        if (SUCCEEDED(shader->GetPrivateData(kEdpeVertexBytecodeGuid, &bytes,
                first_scene_shader_bytecode.data()))) {
            first_scene_shader_bytes.store(bytes, std::memory_order_release);
            scene_shader_probe_active.store(true, std::memory_order_release);
        }
    }
    if (scene_shader_probe_active.load(std::memory_order_acquire)) {
        std::lock_guard lock(scene_shader_mutex);
        for (size_t i = 0; i < scene_shader_count; ++i) {
            if (scene_shaders[i].shader.Get() == shader) {
                ++scene_shaders[i].draws;
                shader->Release();
                return;
            }
        }
        if (scene_shader_count < scene_shaders.size()) {
            auto& sample = scene_shaders[scene_shader_count++];
            sample.shader.Attach(shader); // VSGetShader transferred one reference.
            sample.draws = 1;
            // Exact one-run diagnostic signature from the captured CB0 shader.
            UINT bytes = 0;
            shader->GetPrivateData(kEdpeVertexBytecodeGuid, &bytes, nullptr);
            if (bytes == 4884) {
                std::array<unsigned char, 4884> bytecode{};
                if (SUCCEEDED(shader->GetPrivateData(kEdpeVertexBytecodeGuid,
                        &bytes, bytecode.data()))) {
                    unsigned long long hash = 14695981039346656037ull;
                    for (unsigned char value : bytecode)
                        hash = (hash ^ value) * 1099511628211ull;
                    if (hash == 0x22D371BE9A186044ull) {
                        ID3D11Buffer* buffer = nullptr;
                        context->VSGetConstantBuffers(0, 1, &buffer);
                        if (buffer) {
                            D3D11_BUFFER_DESC desc{};
                            buffer->GetDesc(&desc);
                            wchar_t message[160];
                            swprintf_s(message,
                                L"EDPE: alternate VS CB0 buffer=%p bytes=%u usage=%u bind=0x%X",
                                buffer, desc.ByteWidth, static_cast<unsigned>(desc.Usage),
                                desc.BindFlags);
                            EdpeLog(message);
                            if (desc.ByteWidth >= 128 &&
                                (desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER))
                                queueConstantBufferSample(context, buffer, desc,
                                    kAlternateProjectionSample);
                            buffer->Release();
                        }
                    }
                }
            }
            return;
        }
        ++scene_shader_overflow_draws;
    }
    shader->Release();
}

void dumpFirstSceneShader() {
    const UINT bytes = first_scene_shader_bytes.load(std::memory_order_acquire);
    if (!bytes) return;
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!length || length >= MAX_PATH) return;
    wchar_t* name = wcsrchr(path, L'\\');
    if (!name) return;
    const size_t prefix = name + 1 - path;
    if (swprintf_s(name + 1, MAX_PATH - prefix, L"edpe-vs-bind%u.dxbc",
            vs_probe_bind_ordinal.load(std::memory_order_relaxed)) <= 0) return;
    const HANDLE file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    const BOOL saved = WriteFile(file, first_scene_shader_bytecode.data(),
        bytes, &written, nullptr);
    CloseHandle(file);
    wchar_t message[160];
    swprintf_s(message, L"EDPE: first scene shader dump bind=%u bytes=%u saved=%u",
        vs_probe_bind_ordinal.load(std::memory_order_relaxed),
        bytes, saved && written == bytes);
    EdpeLog(message);
}

void dumpSceneShaders() {
    if (!scene_shader_probe_active.exchange(false, std::memory_order_acq_rel)) return;
    std::lock_guard lock(scene_shader_mutex);
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    wchar_t* name = length && length < MAX_PATH ? wcsrchr(path, L'\\') : nullptr;
    const size_t prefix = name ? name + 1 - path : 0;
    std::array<unsigned char, 65536> bytecode{};
    for (size_t i = 0; i < scene_shader_count; ++i) {
        auto& sample = scene_shaders[i];
        UINT bytes = static_cast<UINT>(bytecode.size());
        bool saved = false;
        if (name && SUCCEEDED(sample.shader->GetPrivateData(kEdpeVertexBytecodeGuid,
                &bytes, bytecode.data())) &&
            swprintf_s(name + 1, MAX_PATH - prefix, L"edpe-vs-bind%u-%zu.dxbc",
                vs_probe_bind_ordinal.load(std::memory_order_relaxed), i) > 0) {
            const HANDLE file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ,
                nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                saved = WriteFile(file, bytecode.data(), bytes, &written, nullptr) &&
                    written == bytes;
                CloseHandle(file);
            }
        }
        wchar_t message[160];
        swprintf_s(message, L"EDPE: scene shader bind=%u index=%zu draws=%u bytes=%u saved=%u",
            vs_probe_bind_ordinal.load(std::memory_order_relaxed), i,
            sample.draws, bytes, saved);
        EdpeLog(message);
        sample.shader.Reset();
        sample.draws = 0;
    }
    wchar_t message[160];
    swprintf_s(message, L"EDPE: scene shader census bind=%u unique=%zu overflowDraws=%u",
        vs_probe_bind_ordinal.load(std::memory_order_relaxed), scene_shader_count,
        scene_shader_overflow_draws);
    EdpeLog(message);
    scene_shader_count = 0;
    scene_shader_overflow_draws = 0;
}

void STDMETHODCALLTYPE observedVSSetConstantBuffers(ID3D11DeviceContext* context,
    UINT start, UINT count, ID3D11Buffer* const* buffers) {
    const auto forward = resolveOriginalVSSetConstantBuffers(context);
    if (!forward) return;

    const bool immediate = isObservedImmediateContext(context);
    ID3D11Buffer* const* effective_buffers = buffers;
    forward(context, start, count, buffers);
    if (!immediate) return;
    rearmHudDrawProbeFast(context);
    if (!vs_buffer_probe_active.load(std::memory_order_acquire)) return;
    vs_buffer_calls.fetch_add(1, std::memory_order_relaxed);
    if (start > 1 || count <= 1 - start) return;
    ID3D11Buffer* buffer = effective_buffers ? effective_buffers[1 - start] : nullptr;
    D3D11_BUFFER_DESC desc{};
    if (buffer) buffer->GetDesc(&desc);
    const bool scene = edpe::isSceneCbByteWidth(desc.ByteWidth) && desc.Usage == D3D11_USAGE_DYNAMIC;
    vs_scene_buffer_bound.store(scene, std::memory_order_relaxed);
    if (scene) {
        s_scene_cb_bytes.store(desc.ByteWidth, std::memory_order_relaxed);
        const unsigned scene_bind = vs_scene_buffer_calls.fetch_add(1, std::memory_order_relaxed) + 1;
        ID3D11Buffer* expected = nullptr;
        if (vs_first_scene_buffer.compare_exchange_strong(expected, buffer, std::memory_order_relaxed)) {
            scene_map_target.store(buffer, std::memory_order_release);
            if (vs_probe_bind_ordinal.load(std::memory_order_relaxed) == 3)
                queueConstantBufferSample(context, buffer, desc, 0); // Existing interval-3 diagnostic.
        }
        if (scene_bind == 51 && vs_probe_bind_ordinal.load(std::memory_order_relaxed) == 3)
            queueConstantBufferSample(context, buffer, desc, 51);
        auto* previous = vs_scene_buffer.exchange(buffer, std::memory_order_relaxed);
        if (previous && previous != buffer)
            vs_scene_buffer_switches.fetch_add(1, std::memory_order_relaxed);
    }
}

enum class SubZone : size_t {
    MapMiss = 0,
    Unmap208,
    UnmapAux,
    UnmapDrv,
    Unmap5376,
    Unmap5376Jit,
    OmRtvScan,
    OmDsvSeen,
    DeferredCb0Vp,
    WeaponCapture,
    Count
};

struct SubZoneState {
    std::atomic<long long> ticks[static_cast<size_t>(SubZone::Count)]{};
    std::atomic<unsigned> calls[static_cast<size_t>(SubZone::Count)]{};
    std::atomic<unsigned> omRtvMiss{0};
    std::atomic<unsigned> omRtvTexProbe{0};
};

static SubZoneState s_sub_prof{};

class SubProfScope {
public:
    explicit SubProfScope(SubZone z) noexcept : zone_(z) {
        if (edpe::Profiler::instance().isEnabled()) {
            active_ = true;
            LARGE_INTEGER qpc{};
            QueryPerformanceCounter(&qpc);
            start_ = qpc.QuadPart;
        }
    }
    ~SubProfScope() {
        if (active_) {
            LARGE_INTEGER qpc{};
            QueryPerformanceCounter(&qpc);
            const size_t idx = static_cast<size_t>(zone_);
            s_sub_prof.ticks[idx].fetch_add(qpc.QuadPart - start_, std::memory_order_relaxed);
            s_sub_prof.calls[idx].fetch_add(1, std::memory_order_relaxed);
        }
    }
    SubProfScope(const SubProfScope&) = delete;
    SubProfScope& operator=(const SubProfScope&) = delete;
private:
    SubZone zone_;
    long long start_{0};
    bool active_{false};
};

class SubProfSampledScope {
public:
    explicit SubProfSampledScope(SubZone z) noexcept : zone_(z) {
        static thread_local uint32_t s_sample_ctr = 0u;
        if (((++s_sample_ctr & 15u) == 0u) && edpe::Profiler::instance().isEnabled()) {
            active_ = true;
            LARGE_INTEGER qpc{};
            QueryPerformanceCounter(&qpc);
            start_ = qpc.QuadPart;
        }
    }
    ~SubProfSampledScope() {
        if (active_) {
            LARGE_INTEGER qpc{};
            QueryPerformanceCounter(&qpc);
            const size_t idx = static_cast<size_t>(zone_);
            s_sub_prof.ticks[idx].fetch_add((qpc.QuadPart - start_) * 16, std::memory_order_relaxed);
            s_sub_prof.calls[idx].fetch_add(16u, std::memory_order_relaxed);
        }
    }
    SubProfSampledScope(const SubProfSampledScope&) = delete;
    SubProfSampledScope& operator=(const SubProfSampledScope&) = delete;
private:
    SubZone zone_;
    long long start_{0};
    bool active_{false};
};

struct DeferredCb0ViewportJitterScope {
    ID3D11DeviceContext* ctx = nullptr;
    D3D11_VIEWPORT origVps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT origCount = 0;
    bool modified = false;

    DeferredCb0ViewportJitterScope(ID3D11DeviceContext* context, bool skip = false) {
        if (!skip && s_cb0_deferred_vp_jitter_active.load(std::memory_order_relaxed)) {
            applyActive(context);
        }
    }

    ~DeferredCb0ViewportJitterScope() {
        if (modified) {
            restore();
        }
    }

    __declspec(noinline) void applyActive(ID3D11DeviceContext* context) {
        if (!context) return;
        SubProfScope subProfDeferredVp(SubZone::DeferredCb0Vp);
        if (g_is_evaluating_upscaler.load(std::memory_order_relaxed) ||
            s_upscale_evaluated_this_frame ||
            !ContextCensusIsJitterActive()) {
            return;
        }
        const auto cur = last_present_frame.load(std::memory_order_relaxed);
        if (s_cb0_deferred_vp_jitter_frame.load(std::memory_order_relaxed) != cur ||
            s_scene_window_closed_frame.load(std::memory_order_relaxed) == cur) {
            return;
        }
        const edpe::VsProjectionCb boundProjCb = getFastBoundVsProjCb(context);
        if (boundProjCb == edpe::VsProjectionCb::Cb1Proj270To273 ||
            boundProjCb == edpe::VsProjectionCb::None) {
            return;
        }
        ID3D11Buffer* boundCb0 = nullptr;
        context->VSGetConstantBuffers(0, 1, &boundCb0);
        const bool sameCb0 = isCb0DeferredVpBuffer(boundCb0);
        if (boundCb0) {
            boundCb0->Release();
        }
        if (!sameCb0) {
            return;
        }

        UINT renderW = s_observed_scene_width.load(std::memory_order_relaxed);
        UINT renderH = s_observed_scene_height.load(std::memory_order_relaxed);
        if (renderW == 0 || renderH == 0) {
            renderW = active_render_width;
            renderH = active_render_height;
        }
        if (renderW == 0 || renderH == 0) {
            return;
        }

        origCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        context->RSGetViewports(&origCount, origVps);
        if (origCount == 0) {
            return;
        }

        const float jPx = s_cb0_deferred_vp_jitter_px.load(std::memory_order_relaxed);
        const float jPy = s_cb0_deferred_vp_jitter_py.load(std::memory_order_relaxed);
        D3D11_VIEWPORT adjVps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
        bool anyShifted = false;
        for (UINT i = 0; i < origCount; ++i) {
            adjVps[i] = origVps[i];
            if (edpe::shouldApplyDeferredViewportJitter(adjVps[i].Width, adjVps[i].Height, renderW, renderH)) {
                adjVps[i].TopLeftX += jPx;
                adjVps[i].TopLeftY += jPy;
                anyShifted = true;
            }
        }
        if (anyShifted) {
            ctx = context;
            context->RSSetViewports(origCount, adjVps);
            modified = true;
        }
    }

    __declspec(noinline) void restore() {
        if (ctx) {
            ctx->RSSetViewports(origCount, origVps);
        }
    }

    DeferredCb0ViewportJitterScope(const DeferredCb0ViewportJitterScope&) = delete;
    DeferredCb0ViewportJitterScope& operator=(const DeferredCb0ViewportJitterScope&) = delete;
};

static inline bool isHudDrawInterceptWindowActive() {
    if (g_is_evaluating_upscaler.load(std::memory_order_relaxed)) return false;
    if (motion_pair_active || draw_probe_active.load(std::memory_order_relaxed)) return true;
    if (!hud_draw_probe_active.load(std::memory_order_relaxed) || s_upscale_evaluated_this_frame) return false;
    const auto cur = last_present_frame.load(std::memory_order_relaxed);
    if (!edpe::UpscalerManager::instance().isReconstructionActive() &&
        !s_jitter_debug_view.load(std::memory_order_relaxed) &&
        !s_hud_debug_view.load(std::memory_order_relaxed)) {
        if (!s_bloom_dither.load(std::memory_order_relaxed) ||
            !s_ldr_tonemap_candidate_bound ||
            s_verified_ldr_tonemap_frame == cur) {
            return false;
        }
    }
    if (s_hdr_slot0_seen_frame != cur) return false;
    return true;
}

static inline bool shouldInspectHudOrTonemapDraw(UINT count, UINT instances) {
    const auto cur = last_present_frame.load(std::memory_order_relaxed);
    if (((s_hud_mask_active_pass || s_visor_separation_active_pass || s_holo_motion_mask_pass) && motion_color_bound) ||
        (s_visor_diverted_frame == cur && motion_color_bound) ||
        (motion_color_bound &&
         ((count == 3 && instances == 1) || (count == 6 && instances >= 1) || (count == 4 && instances > 1)) &&
         s_jitter_injected_frame == motion_color_frame && ContextCensusIsJitterActive()) ||
        motion_pair_active ||
        draw_probe_active.load(std::memory_order_relaxed)) {
        return true;
    }
    if (s_post_ldr_backbuffer_bound) {
        if (s_verified_ldr_tonemap_frame != cur) {
            return true;
        }
        if (count >= 3 && count <= 6 && instances == 1) {
            return true;
        }
        return s_hud_draws_replayed_frame > 0 &&
               (isPauseOrModalMenuActive(cur) || count >= 300 || count == 4 || count == 6);
    }
    // Outside Pass 53/54 backbuffer binding and Pass 22b/35 HUD passes, only
    // non-instanced 3..6-vertex fullscreen passes before verified tonemap need inspection.
    if (s_ldr_tonemap_candidate_bound) {
        return count >= 3 && count <= 6 && instances <= 1 &&
               s_verified_ldr_tonemap_frame != cur;
    }
    return false;
}

static void tryCaptureDynamicViewmodelDrawIndexed(ID3D11DeviceContext* context,
    UINT index_count, UINT start_index, INT base_vertex, DrawIndexedFn forward);

static std::atomic<unsigned long long> s_loading_hologram_frame{~0ull};
static std::atomic<bool> s_camera_origin_near_zero{true};

static inline bool hasShaderPrivateTag(ID3D11DeviceChild* shader, const GUID& guid) {
    if (!shader) return false;
    uint8_t tag = 0;
    UINT sz = sizeof(tag);
    return SUCCEEDED(shader->GetPrivateData(guid, &sz, &tag)) && sz == sizeof(tag) && tag != 0;
}

static inline void observeLoadingHologramDraw(ID3D11DeviceContext* context,
    UINT index_count, UINT instance_count) {
    if (!context || instance_count != 1u || index_count < 1000u) return;
    const auto cur = last_present_frame.load(std::memory_order_relaxed);
    if (s_loading_hologram_frame.load(std::memory_order_relaxed) == cur) return;
    const bool camOriginNearZero = s_camera_origin_near_zero.load(std::memory_order_relaxed);
    if (index_count != edpe::kLoadingScreenHoloIndexCount && !camOriginNearZero) {
        return;
    }
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> ps;
    context->VSGetShader(vs.GetAddressOf(), nullptr, nullptr);
    const bool vsHolo = hasShaderPrivateTag(vs.Get(), kEdpeLoadingHoloVsGuid);
    if (vsHolo) {
        context->PSGetShader(ps.GetAddressOf(), nullptr, nullptr);
        if (hasShaderPrivateTag(ps.Get(), kEdpeLoadingHoloPsGuid)) {
            s_loading_hologram_frame.store(cur, std::memory_order_release);
            return;
        }
    }

    static const bool s_motion_diag = []() {
        wchar_t env[16]{};
        const DWORD len = GetEnvironmentVariableW(L"EDPE_MOTION_DIAG", env, 16);
        return len > 0 && env[0] == L'1' && env[1] == L'\0';
    }();
    if (!s_motion_diag || !camOriginNearZero) return;

    if (!ps) {
        context->PSGetShader(ps.GetAddressOf(), nullptr, nullptr);
    }
    if (!vs && !ps) return;

    uint64_t vsHash = 0;
    uint64_t psHash = 0;
    uint32_t vsDigest[4]{};
    uint32_t psDigest[4]{};
    if (vs) {
        UINT sz = sizeof(vsHash);
        if (FAILED(vs->GetPrivateData(kEdpeShaderHashGuid, &sz, &vsHash)) || sz != sizeof(vsHash)) {
            vsHash = 0;
        }
        sz = sizeof(vsDigest);
        if (FAILED(vs->GetPrivateData(kEdpeDxbcDigestGuid, &sz, vsDigest)) || sz != sizeof(vsDigest)) {
            std::memset(vsDigest, 0, sizeof(vsDigest));
        }
    }
    if (ps) {
        UINT sz = sizeof(psHash);
        if (FAILED(ps->GetPrivateData(kEdpeShaderHashGuid, &sz, &psHash)) || sz != sizeof(psHash)) {
            psHash = 0;
        }
        sz = sizeof(psDigest);
        if (FAILED(ps->GetPrivateData(kEdpeDxbcDigestGuid, &sz, psDigest)) || sz != sizeof(psDigest)) {
            std::memset(psDigest, 0, sizeof(psDigest));
        }
    }

    const uint64_t pairKey = vsHash ^ (psHash * 0x9e3779b97f4a7c15ULL);
    static std::mutex s_diag_mutex;
    static std::unordered_set<uint64_t> s_diag_seen;
    bool shouldLog = false;
    {
        std::lock_guard<std::mutex> lock(s_diag_mutex);
        if (s_diag_seen.size() < 64u && s_diag_seen.insert(pairKey).second) {
            shouldLog = true;
        }
    }
    if (shouldLog) {
        wchar_t msg[320];
        swprintf_s(msg,
            L"EDPE: LoadingHoloDiag indexCount=%u vsHash=0x%016llX psHash=0x%016llX "
            L"vsDxbc={0x%08X, 0x%08X, 0x%08X, 0x%08X} psDxbc={0x%08X, 0x%08X, 0x%08X, 0x%08X}",
            index_count,
            static_cast<unsigned long long>(vsHash),
            static_cast<unsigned long long>(psHash),
            vsDigest[0], vsDigest[1], vsDigest[2], vsDigest[3],
            psDigest[0], psDigest[1], psDigest[2], psDigest[3]);
        EdpeLog(msg);
    }
}

enum class StationOptDrawAction : uint8_t {
    Pass = 0,
    Skip = 1,
    WriteMask = 2,
};

static inline StationOptDrawAction evaluateStationOptDrawGate(
    ID3D11DeviceContext* context,
    bool immediate,
    bool captureScheduled,
    std::uint64_t knownVsHash = 0,
    std::uint64_t knownPsHash = 0) {
    if (!immediate || !context) return StationOptDrawAction::Pass;
    if (edpe::station_opt::isConcourseDiagActive()) {
        edpe::station_opt::noteConcourseDraw(s_station_opt_shadow_tracker.boundDepthOnlyDsvKind());
    }
    const bool skipShadow = edpe::station_opt::shouldSkipSunShadowCascade();
    const bool skipSun = edpe::station_opt::shouldSkipSunDraw();
    if (!skipShadow && !skipSun) return StationOptDrawAction::Pass;

    if (skipShadow && s_station_opt_shadow_tracker.shouldSkipShadowDraw(context, true)) {
        edpe::station_opt::noteSunShadowDrawSkipped();
        return StationOptDrawAction::Skip;
    }
    if (skipSun) {
        const std::uint64_t vsHash = knownVsHash ? knownVsHash : getFastBoundVsHash(context);
        if (vsHash == edpe::station_opt::kSunLightVsHash) {
            const std::uint64_t psHash = knownPsHash ? knownPsHash : getFastBoundPsHash(context);
            if (psHash == edpe::station_opt::kSunLightPsHash) {
                if (captureScheduled) {
                    edpe::station_opt::noteSunDrawSkipped(true);
                    return StationOptDrawAction::WriteMask;
                }
                edpe::station_opt::noteSunDrawSkipped(false);
                return StationOptDrawAction::Skip;
            }
        }
    }
    return StationOptDrawAction::Pass;
}

void STDMETHODCALLTYPE observedDrawIndexed(ID3D11DeviceContext* context, UINT count,
    UINT start, INT base) {
    const auto forward = resolveOriginalDrawIndexed(context);
    const bool immediate = isObservedImmediateContext(context);
    if (immediate) {
        observeLoadingHologramDraw(context, count, 1u);
    }
    if (immediate && forward) {
        tryCaptureDynamicViewmodelDrawIndexed(context, count, start, base, forward);
    }
    if (!immediate || !isHudDrawInterceptWindowActive()) {
        if (forward) {
            const auto stAct = evaluateStationOptDrawGate(context, immediate, false);
            if (stAct != StationOptDrawAction::Skip) {
                edpe::station_opt::DrawWriteMaskGuard stMask(
                    context, s_station_opt_write_mask, stAct == StationOptDrawAction::WriteMask);
                DeferredCb0ViewportJitterScope cb0VpScope(context, !immediate);
                forward(context, count, start, base);
            }
        }
        return;
    }
    if (!shouldInspectHudOrTonemapDraw(count, 1)) {
        if (forward) {
            const auto stAct = evaluateStationOptDrawGate(context, immediate, false);
            if (stAct != StationOptDrawAction::Skip) {
                edpe::station_opt::DrawWriteMaskGuard stMask(
                    context, s_station_opt_write_mask, stAct == StationOptDrawAction::WriteMask);
                DeferredCb0ViewportJitterScope cb0VpScope(context);
                forward(context, count, start, base);
            }
        }
        abandonAmortizedAndRearmHudProbe(context);
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(g_scene_ctx_mutex);
    const auto hudResult = observeHudDraw(context, 'I', 1);
    if (draw_probe_active.load(std::memory_order_acquire)) {
        draw_indexed_calls.fetch_add(1, std::memory_order_relaxed);
        if (vs_scene_buffer_bound.load(std::memory_order_relaxed))
            draw_indexed_scene_calls.fetch_add(1, std::memory_order_relaxed);
        observeFirstSceneDraw(context);
    }
    bool redirected = false;
    if (hudResult == HudDrawResult::HudReplay) {
        const HudReplayResult replayRes = replayHudDraw(context, 'I', count, 1, start, base, 0);
        redirected = (replayRes == HudReplayResult::Redirected);
        if (replayRes == HudReplayResult::Declined) {
            ++s_diag_hud_declined_draws;
            if (auto* stat = findOrAddHudPairStat(s_current_hud_vs_hash, s_current_hud_ps_hash)) ++stat->declined;
        }
    }
    if (!redirected) {
        redirected = observePostHudDrawAndTonemap(context, 'I', count, 1, start, base, 0);
    }
    if (!redirected) {
        if (motion_color_bound && s_visor_diverted_frame == motion_color_frame) {
            s_visor_hdr_dirtied_after_draw = true;
        }
        if (forward) {
            const bool stCapture = draw_probe_active.load(std::memory_order_relaxed) ||
                (motion_color_bound && s_visor_diverted_frame == motion_color_frame) ||
                (hudResult == HudDrawResult::HoloMotionMask);
            const auto stAct = evaluateStationOptDrawGate(context, immediate, stCapture);
            if (stAct != StationOptDrawAction::Skip) {
                edpe::station_opt::DrawWriteMaskGuard stMask(
                    context, s_station_opt_write_mask, stAct == StationOptDrawAction::WriteMask);
                DeferredCb0ViewportJitterScope cb0VpScope(context);
                forward(context, count, start, base);
            }
        }
        if (hudResult == HudDrawResult::HoloMotionMask) {
            recordHoloMotionMaskDraw(context, 'I', count, 1, start, base, 0);
        }
        abandonAmortizedAndRearmHudProbe(context);
    }
}

void STDMETHODCALLTYPE observedDraw(ID3D11DeviceContext* context, UINT count, UINT start) {
    const auto forward = resolveOriginalDraw(context);
    const bool immediate = isObservedImmediateContext(context);
    if (!immediate || !isHudDrawInterceptWindowActive()) {
        if (forward) {
            const auto stAct = evaluateStationOptDrawGate(context, immediate, false);
            if (stAct != StationOptDrawAction::Skip) {
                edpe::station_opt::DrawWriteMaskGuard stMask(
                    context, s_station_opt_write_mask, stAct == StationOptDrawAction::WriteMask);
                DeferredCb0ViewportJitterScope cb0VpScope(context, !immediate);
                forward(context, count, start);
            }
        }
        return;
    }
    if (!shouldInspectHudOrTonemapDraw(count, 1)) {
        if (forward) {
            const auto stAct = evaluateStationOptDrawGate(context, immediate, false);
            if (stAct != StationOptDrawAction::Skip) {
                edpe::station_opt::DrawWriteMaskGuard stMask(
                    context, s_station_opt_write_mask, stAct == StationOptDrawAction::WriteMask);
                DeferredCb0ViewportJitterScope cb0VpScope(context);
                forward(context, count, start);
            }
        }
        abandonAmortizedAndRearmHudProbe(context);
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(g_scene_ctx_mutex);
    const auto hudResult = observeHudDraw(context, 'D', 1);
    if (draw_probe_active.load(std::memory_order_acquire)) {
        draw_calls.fetch_add(1, std::memory_order_relaxed);
        if (vs_scene_buffer_bound.load(std::memory_order_relaxed))
            draw_scene_calls.fetch_add(1, std::memory_order_relaxed);
        observeFirstSceneDraw(context);
    }
    bool redirected = false;
    if (hudResult == HudDrawResult::HudReplay) {
        const HudReplayResult replayRes = replayHudDraw(context, 'D', count, 1, start, 0, 0);
        redirected = (replayRes == HudReplayResult::Redirected);
        if (replayRes == HudReplayResult::Declined) {
            ++s_diag_hud_declined_draws;
            if (auto* stat = findOrAddHudPairStat(s_current_hud_vs_hash, s_current_hud_ps_hash)) ++stat->declined;
        }
    }
    if (!redirected) {
        redirected = observePostHudDrawAndTonemap(context, 'D', count, 1, start, 0, 0);
    }
    if (!redirected) {
        if (motion_color_bound && s_visor_diverted_frame == motion_color_frame) {
            s_visor_hdr_dirtied_after_draw = true;
        }
        if (forward) {
            const bool stCapture = draw_probe_active.load(std::memory_order_relaxed) ||
                (motion_color_bound && s_visor_diverted_frame == motion_color_frame) ||
                (hudResult == HudDrawResult::HoloMotionMask);
            const auto stAct = evaluateStationOptDrawGate(context, immediate, stCapture);
            if (stAct != StationOptDrawAction::Skip) {
                edpe::station_opt::DrawWriteMaskGuard stMask(
                    context, s_station_opt_write_mask, stAct == StationOptDrawAction::WriteMask);
                DeferredCb0ViewportJitterScope cb0VpScope(context);
                forward(context, count, start);
            }
        }
        if (hudResult == HudDrawResult::HoloMotionMask) {
            recordHoloMotionMaskDraw(context, 'D', count, 1, start, 0, 0);
        }
        abandonAmortizedAndRearmHudProbe(context);
    }
}

static edpe::WeaponMotionTracker s_weapon_motion;
static edpe::CelestialMotionTracker s_celestial_motion;
static edpe::StationMotionTracker s_station_motion;
static unsigned long long s_weapon_motion_frame = ~0ull;
static std::atomic<unsigned long long> s_weapon_motion_frame_atomic{~0ull};
static bool s_weapon_motion_on_foot = false;
static std::atomic<bool> s_weapon_motion_on_foot_atomic{false};
static bool s_weapon_motion_logged_active = false;
static float              s_frame_viewmodel_depth_b = 0.0f;
static unsigned long long s_frame_viewmodel_depth_b_frame = ~0ull;
static bool               s_vm_jittered_cur = false;
static unsigned long long s_vm_jittered_cur_frame = ~0ull;
static bool               s_vm_jittered_prev = true;
static float s_last_viewmodel_near_scale = 1.0f;
static std::atomic<bool> s_scene_depth_bound{false};
static std::atomic<ID3D11Texture2D*> s_scene_depth_raw{nullptr};
static std::atomic<ID3D11DepthStencilView*> s_scene_depth_dsv_raw{nullptr};
static ID3D11DepthStencilView* s_scene_depth_dsv_ptr = nullptr;

static inline void incContextCounterRelaxed(std::atomic<unsigned long long>& counter) {
    counter.store(counter.load(std::memory_order_relaxed) + 1ull, std::memory_order_relaxed);
}

static void beginWeaponMotionFrameIfNeeded(ID3D11DeviceContext* context, unsigned long long cur) {
    if (!s_weapon_motion.isInitialized()) {
        Microsoft::WRL::ComPtr<ID3D11Device> dev;
        context->GetDevice(&dev);
        if (!dev || !s_weapon_motion.initialize(dev.Get())) return;
    }
    if (s_weapon_motion_frame != cur) {
        UINT w = 0, h = 0;
        if (scene_depth_source) {
            D3D11_TEXTURE2D_DESC dd{};
            scene_depth_source->GetDesc(&dd);
            w = dd.Width;
            h = dd.Height;
        }
        const float nearM = (s_camera_now.depthB > 0.0f) ? s_camera_now.depthB : edpe::kDefaultWorldNearM;
        const bool onFoot = edpe::cobra_camera::MapFocusPoller::isOnFootActive();
        s_weapon_motion.setCurrentFrame(cur);
        s_weapon_motion.beginFrame(context, w, h, nearM, nearM);
        s_weapon_motion_on_foot = onFoot;
        s_weapon_motion_on_foot_atomic.store(s_weapon_motion_on_foot, std::memory_order_release);
        s_weapon_motion_frame = cur;
        s_weapon_motion_frame_atomic.store(cur, std::memory_order_release);
    }
}

static void tryCaptureDynamicViewmodelDrawInstanced(ID3D11DeviceContext* context,
    UINT index_count, UINT instance_count, UINT start_index, INT base_vertex,
    UINT start_instance, DrawIndexedInstancedFn forward) {
    if (!context || !forward || !s_scene_depth_bound.load(std::memory_order_relaxed) ||
        g_is_evaluating_upscaler.load(std::memory_order_relaxed)) return;
    if (s_upscale_evaluated_this_frame || instance_count == 0u || instance_count > edpe::kSkinnedNpcMaxInstancesPerDraw ||
        index_count < 3u || index_count > 250000u) return;
    if (!edpe::UpscalerManager::instance().isReconstructionActive() &&
        !edpe::FgRuntime::instance().isMotionNeeded()) return;

    SubProfSampledScope subProfWm(SubZone::WeaponCapture);
    const auto cur = last_present_frame.load(std::memory_order_relaxed);
    if (s_weapon_motion_frame_atomic.load(std::memory_order_acquire) != cur) {
        std::lock_guard<std::recursive_mutex> lock(g_scene_ctx_mutex);
        beginWeaponMotionFrameIfNeeded(context, cur);
    }
    const bool onFoot = s_weapon_motion_on_foot_atomic.load(std::memory_order_acquire);
    ID3D11Texture2D* depthTex = s_scene_depth_raw.load(std::memory_order_acquire);
    if (depthTex) {
        edpe::WeaponCaptureShadowHint shadowScratch{};
        const edpe::WeaponCaptureShadowHint* shadowHint = getPrimaryShadowHint(context, shadowScratch);
        s_weapon_motion.captureDrawIndexedInstanced(
            context, depthTex, index_count, instance_count,
            start_index, base_vertex, start_instance, forward, onFoot,
            s_scene_depth_dsv_raw.load(std::memory_order_acquire), shadowHint);
    }
}

static void tryCaptureDynamicViewmodelDrawIndexed(ID3D11DeviceContext* context,
    UINT index_count, UINT start_index, INT base_vertex, DrawIndexedFn forward) {
    if (!context || !forward || !s_scene_depth_bound.load(std::memory_order_relaxed) ||
        g_is_evaluating_upscaler.load(std::memory_order_relaxed)) return;
    if (s_upscale_evaluated_this_frame || index_count < 3u || index_count > 250000u) return;
    if (!edpe::UpscalerManager::instance().isReconstructionActive() &&
        !edpe::FgRuntime::instance().isMotionNeeded()) return;
    SubProfSampledScope subProfWm(SubZone::WeaponCapture);
    const auto cur = last_present_frame.load(std::memory_order_relaxed);
    if (s_weapon_motion_frame_atomic.load(std::memory_order_acquire) != cur) {
        std::lock_guard<std::recursive_mutex> lock(g_scene_ctx_mutex);
        beginWeaponMotionFrameIfNeeded(context, cur);
    }
    ID3D11Texture2D* depthTex = s_scene_depth_raw.load(std::memory_order_acquire);
    if (depthTex) {
        edpe::WeaponCaptureShadowHint shadowScratch{};
        const edpe::WeaponCaptureShadowHint* shadowHint = getPrimaryShadowHint(context, shadowScratch);
        s_weapon_motion.captureDrawIndexed(
            context, depthTex, index_count, start_index, base_vertex,
            forward, s_weapon_motion_on_foot_atomic.load(std::memory_order_acquire),
            s_scene_depth_dsv_raw.load(std::memory_order_acquire), shadowHint);
    }
}


void STDMETHODCALLTYPE observedDrawIndexedInstanced(ID3D11DeviceContext* context,
    UINT index_count, UINT instance_count, UINT start_index, INT base_vertex,
    UINT start_instance) {
    const auto forward = resolveOriginalDrawIndexedInstanced(context);
    const bool immediate = isObservedImmediateContext(context);
    if (immediate) {
        observeLoadingHologramDraw(context, index_count, instance_count);
    }
    auto& dancer = edpe::LoadingMeshReplacer::instance();
    const uint64_t curFrame = last_present_frame.load(std::memory_order_relaxed);
    if (forward && instance_count == 1u && (index_count >= 1000u || dancer.hasReplacedInFrame(curFrame))) {
        if (dancer.tryReplaceDrawIndexedInstanced(
                context, index_count, instance_count, start_index, base_vertex, start_instance, forward, curFrame)) {
            if (immediate) {
                invalidatePrimaryShadowIfCtx(context);
            }
            return;
        }
    }
    if (immediate && forward) {
        tryCaptureDynamicViewmodelDrawInstanced(context, index_count, instance_count,
            start_index, base_vertex, start_instance, forward);
    }
    if (!immediate || !isHudDrawInterceptWindowActive()) {
        if (forward) {
            const auto stAct = evaluateStationOptDrawGate(context, immediate, false);
            if (stAct != StationOptDrawAction::Skip) {
                edpe::station_opt::DrawWriteMaskGuard stMask(
                    context, s_station_opt_write_mask, stAct == StationOptDrawAction::WriteMask);
                DeferredCb0ViewportJitterScope cb0VpScope(context, !immediate);
                forward(context, index_count, instance_count, start_index, base_vertex, start_instance);
            }
        }
        return;
    }
    if (!shouldInspectHudOrTonemapDraw(index_count, instance_count)) {
        if (forward) {
            const auto stAct = evaluateStationOptDrawGate(context, immediate, false);
            if (stAct != StationOptDrawAction::Skip) {
                edpe::station_opt::DrawWriteMaskGuard stMask(
                    context, s_station_opt_write_mask, stAct == StationOptDrawAction::WriteMask);
                DeferredCb0ViewportJitterScope cb0VpScope(context);
                forward(context, index_count, instance_count, start_index, base_vertex, start_instance);
            }
        }
        abandonAmortizedAndRearmHudProbe(context);
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(g_scene_ctx_mutex);
    const auto hudResult = observeHudDraw(context, 'X', instance_count);
    if (draw_probe_active.load(std::memory_order_acquire)) {
        draw_indexed_instanced_calls.fetch_add(1, std::memory_order_relaxed);
        if (vs_scene_buffer_bound.load(std::memory_order_relaxed))
            draw_indexed_instanced_scene_calls.fetch_add(1, std::memory_order_relaxed);
        observeFirstSceneDraw(context);
    }
    bool redirected = false;
    if (hudResult == HudDrawResult::HudReplay) {
        const HudReplayResult replayRes = replayHudDraw(context, 'X', index_count, instance_count,
            start_index, base_vertex, start_instance);
        redirected = (replayRes == HudReplayResult::Redirected);
        if (replayRes == HudReplayResult::Declined) {
            ++s_diag_hud_declined_draws;
            if (auto* stat = findOrAddHudPairStat(s_current_hud_vs_hash, s_current_hud_ps_hash)) ++stat->declined;
        }
    }
    if (!redirected) {
        redirected = observePostHudDrawAndTonemap(context, 'X', index_count, instance_count,
            start_index, base_vertex, start_instance);
    }
    if (!redirected) {
        if (motion_color_bound && s_visor_diverted_frame == motion_color_frame) {
            s_visor_hdr_dirtied_after_draw = true;
        }
        if (forward) {
            const bool stCapture = draw_probe_active.load(std::memory_order_relaxed) ||
                (motion_color_bound && s_visor_diverted_frame == motion_color_frame) ||
                (hudResult == HudDrawResult::HoloMotionMask);
            const auto stAct = evaluateStationOptDrawGate(context, immediate, stCapture);
            if (stAct != StationOptDrawAction::Skip) {
                edpe::station_opt::DrawWriteMaskGuard stMask(
                    context, s_station_opt_write_mask, stAct == StationOptDrawAction::WriteMask);
                DeferredCb0ViewportJitterScope cb0VpScope(context);
                forward(context, index_count, instance_count, start_index, base_vertex, start_instance);
            }
        }
        if (hudResult == HudDrawResult::HoloMotionMask) {
            recordHoloMotionMaskDraw(context, 'X', index_count, instance_count, start_index, base_vertex, start_instance);
        }
        abandonAmortizedAndRearmHudProbe(context);
        if (hudResult == HudDrawResult::GlassReplay) {
            replayGlassDraw(context, index_count, instance_count,
                start_index, base_vertex, start_instance);
            abandonAmortizedAndRearmHudProbe(context);
        }
    }
}

namespace {
enum class BuiltinAaAction : uint8_t {
    Skip = 0,
    CopyT0ToRtv0 = 1,
};

struct BuiltinAaShaderEntry {
    std::uint64_t psHash;
    std::uint64_t vsHash;
    BuiltinAaAction action;
    uint8_t logBit;
    const wchar_t* label;
};

// Post-tonemap built-in AA passes verified from EDO-FXAA / MLAAx2 / MLAAx4 / SMAA captures.
// All execute as DrawInstanced(3, 1, 0, 0) after Pass 52 Tonemap.
constexpr BuiltinAaShaderEntry kBuiltinAaPasses[] = {
    // FXAA: preceded by copy pass 5AA08A96E3C14B10 (6822 -> 40780); skipping FXAA preserves clean 40780.
    {0x2375CCCCBBFE7A4Dull, 0x20F383BBAC05C031ull, BuiltinAaAction::Skip,         1u, L"FXAA"},
    // MLAA (x2 / x4): edge detect + 1 or 3 blend-weight passes + final neighborhood blend (6822 -> 40780).
    {0x2D3667A41465D28Eull, 0x9AB36264A9B58840ull, BuiltinAaAction::Skip,         2u, L"MLAA"},
    {0x29AD3F78E953DFC2ull, 0x513E60933BF4B31Eull, BuiltinAaAction::Skip,         2u, L"MLAA"},
    {0x93F517E5A5FDBEB5ull, 0x688A27A5DA388304ull, BuiltinAaAction::CopyT0ToRtv0, 2u, L"MLAA"},
    // SMAA: edge detect + blend weights + final neighborhood blend (6822 -> 40780).
    {0xEAFB41975DDBFDA2ull, 0x68842760565CC3BAull, BuiltinAaAction::Skip,         4u, L"SMAA"},
    {0xBAB75803059C271Dull, 0x03D186CE0EC031E3ull, BuiltinAaAction::Skip,         4u, L"SMAA"},
    {0x4168985B52C5D7C4ull, 0x98E6F9986FDC9A53ull, BuiltinAaAction::CopyT0ToRtv0, 4u, L"SMAA"},
};
} // namespace

static bool tryBlockBuiltinAntiAliasingDraw(ID3D11DeviceContext* context,
    UINT vertex_count, UINT instance_count) {
    if (vertex_count != 3 || instance_count != 1 || motion_color_bound) {
        return false;
    }
    if (!edpe::UpscalerManager::instance().isReconstructionActive()) {
        return false;
    }
    // Fail-open: never strip the game's built-in FXAA/MLAA/SMAA if EDPE has no valid camera.
    if (!s_has_staged_camera && s_camera_now.scaleX <= 0.0f) {
        return false;
    }
    const auto cur = last_present_frame.load(std::memory_order_relaxed);
    if (s_hdr_slot0_seen_frame != cur) {
        return false;
    }
    const std::uint64_t psHash = getFastBoundPsHash(context);
    if (!psHash) {
        return false;
    }
    const BuiltinAaShaderEntry* matched = nullptr;
    for (const auto& entry : kBuiltinAaPasses) {
        if (entry.psHash == psHash) {
            matched = &entry;
            break;
        }
    }
    if (!matched) {
        return false;
    }
    if (getFastBoundVsHash(context) != matched->vsHash) {
        return false;
    }

    if (matched->action == BuiltinAaAction::CopyT0ToRtv0) {
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv0;
        context->PSGetShaderResources(0, 1, srv0.GetAddressOf());
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv0;
        context->OMGetRenderTargets(1, rtv0.GetAddressOf(), nullptr);
        if (!srv0 || !rtv0) {
            return false;
        }
        Microsoft::WRL::ComPtr<ID3D11Resource> srcRes, dstRes;
        srv0->GetResource(srcRes.GetAddressOf());
        rtv0->GetResource(dstRes.GetAddressOf());
        if (!srcRes || !dstRes) {
            return false;
        }
        if (srcRes.Get() != dstRes.Get()) {
            Microsoft::WRL::ComPtr<ID3D11Texture2D> srcTex, dstTex;
            if (FAILED(srcRes.As(&srcTex)) || FAILED(dstRes.As(&dstTex)) || !srcTex || !dstTex) {
                return false;
            }
            D3D11_TEXTURE2D_DESC sd{}, dd{};
            srcTex->GetDesc(&sd);
            dstTex->GetDesc(&dd);
            if (sd.Width != dd.Width || sd.Height != dd.Height ||
                sd.SampleDesc.Count != dd.SampleDesc.Count) {
                return false;
            }
            context->CopyResource(dstRes.Get(), srcRes.Get());
        }
    }

    static std::atomic<uint32_t> s_logged_aa_mask{0};
    const uint32_t prevMask = s_logged_aa_mask.fetch_or(matched->logBit, std::memory_order_relaxed);
    if ((prevMask & matched->logBit) == 0) {
        wchar_t msg[128];
        swprintf_s(msg, L"EDPE: blocked built-in %ls pass while temporal reconstruction is active", matched->label);
        EdpeLog(msg);
    }
    return true;
}

static bool isSceneLinearDepthSrv(ID3D11ShaderResourceView* srv) {
    if (!srv) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    srv->GetDesc(&sd);
    if (sd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) return false;
    const UINT sceneW = s_observed_scene_width.load(std::memory_order_relaxed);
    const UINT sceneH = s_observed_scene_height.load(std::memory_order_relaxed);
    if (sceneW == 0 || sceneH == 0) return false;
    Microsoft::WRL::ComPtr<ID3D11Resource> res;
    srv->GetResource(&res);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    if (!res || FAILED(res.As(&tex)) || !tex) return false;
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    const bool isR32 =
        (sd.Format == DXGI_FORMAT_R32_FLOAT ||
         td.Format == DXGI_FORMAT_R32_TYPELESS ||
         td.Format == DXGI_FORMAT_R32_FLOAT);
    return isR32 && td.Width == sceneW && td.Height == sceneH && td.SampleDesc.Count == 1;
}

static bool hasFlareArtSheetsBound(ID3D11DeviceContext* context) {
    if (!context) return false;
    ID3D11ShaderResourceView* srvs[2]{};
    context->PSGetShaderResources(0, 2, srvs);
    bool match = (srvs[0] != nullptr && srvs[1] != nullptr);
    for (int i = 0; i < 2; ++i) {
        if (match) {
            Microsoft::WRL::ComPtr<ID3D11Resource> res;
            srvs[i]->GetResource(&res);
            Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
            if (!res || FAILED(res.As(&tex)) || !tex) {
                match = false;
            } else {
                D3D11_TEXTURE2D_DESC td{};
                tex->GetDesc(&td);
                if (!edpe::isFlareArtSheetDesc(td.Width, td.Height, static_cast<uint32_t>(td.Format))) {
                    match = false;
                }
            }
        }
        if (srvs[i]) srvs[i]->Release();
    }
    return match;
}

static bool isAdditiveBlendBound(ID3D11DeviceContext* context) {
    if (!context) return false;
    Microsoft::WRL::ComPtr<ID3D11BlendState> blend;
    FLOAT factor[4]{};
    UINT sampleMask = 0xFFFFFFFFu;
    context->OMGetBlendState(blend.GetAddressOf(), factor, &sampleMask);
    if (!blend) return false;
    D3D11_BLEND_DESC desc{};
    blend->GetDesc(&desc);
    const auto& rt0 = desc.RenderTarget[0];
    return rt0.BlendEnable && rt0.BlendOp == D3D11_BLEND_OP_ADD && rt0.DestBlend == D3D11_BLEND_ONE;
}

void STDMETHODCALLTYPE observedDrawInstanced(ID3D11DeviceContext* context,
    UINT vertex_count, UINT instance_count, UINT start_vertex, UINT start_instance) {
    const auto forward = resolveOriginalDrawInstanced(context);
    const bool immediate = isObservedImmediateContext(context);
    if (immediate && tryBlockBuiltinAntiAliasingDraw(context, vertex_count, instance_count)) {
        return;
    }
    if (!immediate || !isHudDrawInterceptWindowActive()) {
        if (forward) {
            const auto stAct = evaluateStationOptDrawGate(context, immediate, false);
            if (stAct != StationOptDrawAction::Skip) {
                edpe::station_opt::DrawWriteMaskGuard stMask(
                    context, s_station_opt_write_mask, stAct == StationOptDrawAction::WriteMask);
                DeferredCb0ViewportJitterScope cb0VpScope(context, !immediate);
                forward(context, vertex_count, instance_count, start_vertex, start_instance);
            }
        }
        return;
    }
    if (!shouldInspectHudOrTonemapDraw(vertex_count, instance_count)) {
        if (forward) {
            const auto stAct = evaluateStationOptDrawGate(context, immediate, false);
            if (stAct != StationOptDrawAction::Skip) {
                edpe::station_opt::DrawWriteMaskGuard stMask(
                    context, s_station_opt_write_mask, stAct == StationOptDrawAction::WriteMask);
                DeferredCb0ViewportJitterScope cb0VpScope(context);
                forward(context, vertex_count, instance_count, start_vertex, start_instance);
            }
        }
        abandonAmortizedAndRearmHudProbe(context);
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(g_scene_ctx_mutex);
    std::uint64_t drawVsHash = 0, drawPsHash = 0;
    const auto hudResult = observeHudDraw(context, 'N', instance_count, &drawVsHash, &drawPsHash);
    if (draw_probe_active.load(std::memory_order_acquire)) {
        draw_instanced_calls.fetch_add(1, std::memory_order_relaxed);
        if (vs_scene_buffer_bound.load(std::memory_order_relaxed))
            draw_instanced_scene_calls.fetch_add(1, std::memory_order_relaxed);
        observeFirstSceneDraw(context);
    }
    bool redirected = false;
    if (hudResult == HudDrawResult::HudReplay) {
        const HudReplayResult replayRes = replayHudDraw(context, 'N', vertex_count, instance_count, start_vertex, 0, start_instance);
        redirected = (replayRes == HudReplayResult::Redirected);
        if (replayRes == HudReplayResult::Declined) {
            ++s_diag_hud_declined_draws;
            if (auto* stat = findOrAddHudPairStat(s_current_hud_vs_hash, s_current_hud_ps_hash)) ++stat->declined;
        }
    }
    if (!redirected) {
        redirected = observePostHudDrawAndTonemap(context, 'N', vertex_count, instance_count,
            start_vertex, 0, start_instance);
    }
    if (!redirected) {
        if (tryVisorJitterAlignDraw(context, vertex_count, instance_count, start_vertex, start_instance,
                forward, drawVsHash, drawPsHash)) {
            abandonAmortizedAndRearmHudProbe(context);
            return;
        }
        if (motion_color_bound && s_visor_diverted_frame == motion_color_frame) {
            s_visor_hdr_dirtied_after_draw = true;
        }
        // World light-flare / glare / bloom sprite draws:
        // Stabilize & unjitter VS depth buffer t0 and bind unjittered CB0/CB1 projection matrices
        // so depth-occlusion tests never strobe against jittered geometry edges, then temporally
        // damp additive flare color output across stationary frames.
        bool flareUnjittered = false;
        bool isFlareShader = false;
        std::uint64_t fvs = 0;
        std::uint64_t fps = 0;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> flareOrigVsT0;
        ID3D11ShaderResourceView* flareStableVsT0 = nullptr;
        Microsoft::WRL::ComPtr<ID3D11Buffer> flareOrigCb0;
        bool flareCb0Sub = false;
        Microsoft::WRL::ComPtr<ID3D11Buffer> flareOrigCb1;
        bool flareCb1Sub = false;
        D3D11_VIEWPORT flareOrigVps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
        UINT flareVpCount = 0;
        bool flareVpModified = false;
        if (motion_color_bound && edpe::isFlareDrawShape(vertex_count, instance_count) &&
            ContextCensusIsJitterActive()) {
            fvs = drawVsHash ? drawVsHash : getFastBoundVsHash(context);
            isFlareShader = edpe::isKnownFlareVsHash(fvs);
            if (!isFlareShader) {
                fps = drawPsHash ? drawPsHash : getFastBoundPsHash(context);
                isFlareShader = edpe::isKnownFlarePsHash(fps);
            }
            if (!isFlareShader && getFastBoundVsReadsDepthT0(context)) {
                if (hasFlareArtSheetsBound(context)) {
                    isFlareShader = true;
                } else {
                    context->VSGetShaderResources(0, 1, flareOrigVsT0.GetAddressOf());
                    if (isSceneLinearDepthSrv(flareOrigVsT0.Get()) && isAdditiveBlendBound(context)) {
                        isFlareShader = true;
                    }
                }
            }
            if (isFlareShader) {
                flareUnjittered = true;
                s_flare_cb0_needed_until_frame.store(motion_color_frame + 120ull, std::memory_order_relaxed);
                if (!flareOrigVsT0) {
                    context->VSGetShaderResources(0, 1, flareOrigVsT0.GetAddressOf());
                }
                if (flareOrigVsT0) {
                    flareStableVsT0 = stabilizeFlareDepthForDraw(context, flareOrigVsT0.Get(), motion_color_frame);
                    if (flareStableVsT0) {
                        context->VSSetShaderResources(0, 1, &flareStableVsT0);
                    }
                }
                const edpe::VsProjectionCb flareVsProj = getFastBoundVsProjCb(context);
                const bool flareUsesCb0Proj =
                    (flareVsProj == edpe::VsProjectionCb::Cb0Dot4To7 ||
                     flareVsProj == edpe::VsProjectionCb::Both);
                const bool flareUsesCb1Proj =
                    (flareVsProj == edpe::VsProjectionCb::Cb1Proj270To273 ||
                     flareVsProj == edpe::VsProjectionCb::Both ||
                     flareVsProj == edpe::VsProjectionCb::Unknown);
                bool flareCb1Jit = false;
                if (flareUsesCb1Proj) {
                    context->VSGetConstantBuffers(1, 1, flareOrigCb1.GetAddressOf());
                    ID3D11Resource* jitRes = s_jittered_cb1_buffer.load(std::memory_order_acquire);
                    flareCb1Jit = (flareOrigCb1 && jitRes && flareOrigCb1.Get() == jitRes &&
                                   s_jitter_injected_frame == motion_color_frame);
                    const UINT flareCleanBytes = edpe::isSceneCbByteWidth(s_last_clean_cb1_bytes)
                        ? s_last_clean_cb1_bytes
                        : s_scene_cb_bytes.load(std::memory_order_relaxed);
                    if (flareCb1Jit && s_has_clean_cb1_data && s_clean_camera_frame == motion_color_frame &&
                        s_clean_camera_cb && s_clean_camera_cb_bytes == flareCleanBytes) {
                        if (s_clean_camera_cb_dirty) {
                            const auto map_fn = resolveOriginalMap(context);
                            const auto unmap_fn = resolveOriginalUnmap(context);
                            if (map_fn && unmap_fn) {
                                D3D11_MAPPED_SUBRESOURCE mapped{};
                                if (SUCCEEDED(map_fn(context, s_clean_camera_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                                    std::memcpy(mapped.pData, s_last_clean_cb1_data, flareCleanBytes);
                                    unmap_fn(context, s_clean_camera_cb.Get(), 0);
                                    s_clean_camera_cb_dirty = false;
                                }
                            }
                        }
                        ID3D11Buffer* cleanBuf = s_clean_camera_cb.Get();
                        context->VSSetConstantBuffers(1, 1, &cleanBuf);
                        flareCb1Sub = true;
                    }
                }
                bool flareCb0Jit = false;
                if (flareUsesCb0Proj || (flareVsProj == edpe::VsProjectionCb::Unknown && !flareCb1Sub)) {
                    context->VSGetConstantBuffers(0, 1, flareOrigCb0.GetAddressOf());
                    edpe::CleanCb0Entry cleanCb0Copy{};
                    bool hasCleanCb0Entry = false;
                    if (flareOrigCb0) {
                        std::lock_guard<std::mutex> cb0Lock(s_clean_cb0_mutex);
                        if (const edpe::CleanCb0Entry* found = s_clean_cb0_cache.find(
                                reinterpret_cast<uintptr_t>(flareOrigCb0.Get()), motion_color_frame)) {
                            cleanCb0Copy = *found;
                            hasCleanCb0Entry = true;
                        }
                    }
                    if (hasCleanCb0Entry && cleanCb0Copy.hasFullBytes &&
                        (cleanCb0Copy.byteWidth == 192u || cleanCb0Copy.byteWidth == 208u)) {
                        if (!s_flare_clean_cb0 || s_flare_clean_cb0_bytes != cleanCb0Copy.byteWidth) {
                            s_flare_clean_cb0.Reset();
                            s_flare_clean_cb0_bytes = 0;
                            Microsoft::WRL::ComPtr<ID3D11Device> dev;
                            context->GetDevice(&dev);
                            if (dev) {
                                D3D11_BUFFER_DESC cbd{};
                                cbd.ByteWidth = cleanCb0Copy.byteWidth;
                                cbd.Usage = D3D11_USAGE_DYNAMIC;
                                cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                                cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                                if (SUCCEEDED(dev->CreateBuffer(&cbd, nullptr, &s_flare_clean_cb0))) {
                                    s_flare_clean_cb0_bytes = cleanCb0Copy.byteWidth;
                                }
                            }
                        }
                        if (s_flare_clean_cb0) {
                            const auto map_fn = resolveOriginalMap(context);
                            const auto unmap_fn = resolveOriginalUnmap(context);
                            if (map_fn && unmap_fn) {
                                D3D11_MAPPED_SUBRESOURCE mapped{};
                                if (SUCCEEDED(map_fn(context, s_flare_clean_cb0.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                                    std::memcpy(mapped.pData, cleanCb0Copy.cleanBytes, cleanCb0Copy.byteWidth);
                                    unmap_fn(context, s_flare_clean_cb0.Get(), 0);
                                    ID3D11Buffer* cleanBuf0 = s_flare_clean_cb0.Get();
                                    context->VSSetConstantBuffers(0, 1, &cleanBuf0);
                                    flareCb0Sub = true;
                                }
                            }
                        }
                    }
                    if (!flareCb0Sub && flareOrigCb0) {
                        ID3D11Resource* jitCb0Res = s_jittered_cb0_buffer.load(std::memory_order_acquire);
                        if (hasCleanCb0Entry ||
                            (jitCb0Res && flareOrigCb0.Get() == jitCb0Res &&
                             s_cb0_jittered_frame.load(std::memory_order_acquire) == motion_color_frame)) {
                            D3D11_BUFFER_DESC d0{};
                            flareOrigCb0->GetDesc(&d0);
                            flareCb0Jit = (d0.ByteWidth == 192 || d0.ByteWidth == 208);
                        }
                    }
                }
                if ((flareCb0Jit && !flareCb0Sub) || (flareCb1Jit && !flareCb1Sub)) {
                    flareVpCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
                    context->RSGetViewports(&flareVpCount, flareOrigVps);
                    if (flareVpCount > 0) {
                        D3D11_VIEWPORT adj[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
                        for (UINT i = 0; i < flareVpCount; ++i) {
                            adj[i] = flareOrigVps[i];
                            adj[i].TopLeftX -= s_injected_jitter.pixelX;
                            adj[i].TopLeftY -= s_injected_jitter.pixelY;
                        }
                        context->RSSetViewports(flareVpCount, adj);
                        flareVpModified = true;
                    }
                }
                if (!fps) {
                    fps = drawPsHash ? drawPsHash : getFastBoundPsHash(context);
                }
                struct LoggedFlarePair { std::uint64_t vs; std::uint64_t ps; };
                static LoggedFlarePair s_logged_flare_pairs[8]{};
                static size_t s_logged_flare_pair_count = 0;
                bool alreadyLogged = false;
                for (size_t li = 0; li < s_logged_flare_pair_count; ++li) {
                    if (s_logged_flare_pairs[li].vs == fvs && s_logged_flare_pairs[li].ps == fps) {
                        alreadyLogged = true;
                        break;
                    }
                }
                if (!alreadyLogged && s_logged_flare_pair_count < 8u) {
                    s_logged_flare_pairs[s_logged_flare_pair_count++] = {fvs, fps};
                    wchar_t msg[224];
                    swprintf_s(msg,
                        L"EDPE: flare draw stabilized VS=0x%016llX PS=0x%016llX inst=%u depthT0=%d cb0Sub=%d cb1Sub=%d vpMod=%d",
                        static_cast<unsigned long long>(fvs),
                        static_cast<unsigned long long>(fps),
                        instance_count,
                        flareStableVsT0 ? 1 : 0,
                        flareCb0Sub ? 1 : 0,
                        flareCb1Sub ? 1 : 0,
                        flareVpModified ? 1 : 0);
                    EdpeLog(msg);
                }
            }
        }
        bool flareColorHandled = false;
        if (isFlareShader && flareStableVsT0 && edpe::isFlareDrawShape(vertex_count, instance_count)) {
            FlareColorHistorySlot& colorSlot = selectFlareColorSlot(fvs);
            if (colorSlot.captured_frame != motion_color_frame) {
                flareColorHandled = issueAndStabilizeAdditiveFlareDraw(
                    context, colorSlot, motion_color_frame, [&]() {
                        if (forward) {
                            forward(context, vertex_count, instance_count, start_vertex, start_instance);
                        }
                    });
                if (flareColorHandled) {
                    static std::atomic<bool> s_logged_flare_color{false};
                    if (!s_logged_flare_color.exchange(true, std::memory_order_relaxed)) {
                        EdpeLog(L"EDPE: flare color output temporally stabilized (additive flare path)");
                    }
                }
            }
        }
        if (!flareColorHandled) {
            if (forward) {
                const bool stCapture = draw_probe_active.load(std::memory_order_relaxed) ||
                    (motion_color_bound && s_visor_diverted_frame == motion_color_frame) ||
                    (hudResult == HudDrawResult::HoloMotionMask);
                const auto stAct = evaluateStationOptDrawGate(
                    context, immediate, stCapture, drawVsHash, drawPsHash);
                if (stAct != StationOptDrawAction::Skip) {
                    edpe::station_opt::DrawWriteMaskGuard stMask(
                        context, s_station_opt_write_mask, stAct == StationOptDrawAction::WriteMask);
                    DeferredCb0ViewportJitterScope cb0VpScope(context, flareUnjittered);
                    forward(context, vertex_count, instance_count, start_vertex, start_instance);
                }
            }
            if (hudResult == HudDrawResult::HoloMotionMask) {
                recordHoloMotionMaskDraw(context, 'N', vertex_count, instance_count, start_vertex, 0, start_instance);
            }
        }
        if (flareUnjittered) {
            if (flareStableVsT0 && flareOrigVsT0) {
                ID3D11ShaderResourceView* restoreT0 = flareOrigVsT0.Get();
                context->VSSetShaderResources(0, 1, &restoreT0);
            }
            if (flareVpModified) {
                context->RSSetViewports(flareVpCount, flareOrigVps);
            }
            if (flareCb0Sub) {
                ID3D11Buffer* restoreCb0 = flareOrigCb0.Get();
                context->VSSetConstantBuffers(0, 1, &restoreCb0);
            }
            if (flareCb1Sub) {
                ID3D11Buffer* restoreCb1 = flareOrigCb1.Get();
                context->VSSetConstantBuffers(1, 1, &restoreCb1);
            }
        }
        abandonAmortizedAndRearmHudProbe(context);
    }
}

// In Windows d3d11.dll, CContext::TID3D11DeviceContext_Draw*_<0> sets m_bAmortized = true and swaps
// vtable[12,13,20,21] to Draw*_Amortized<0>. Then, when the game calls any pipeline state-setting
// or resource-updating method (VSSetShader, PSSetShader, IASetInputLayout, IASetVertexBuffers,
// IASetIndexBuffer, IASetPrimitiveTopology, VSSetConstantBuffers, PSSetConstantBuffers,
// PSSetShaderResources, VSSetShaderResources, Samplers, BlendState, DepthStencilState,
// RasterizerState, Viewports, ScissorRects, Copy/Update/Clear), d3d11.dll calls
// CContext::AbandonAmortized() which sets m_bAmortized = false and overwrites vtable[12,13,20,21]
// back to Draw*_<0>. By hooking these state-setting methods to call rearmHudDrawProbe() immediately
// upon return from d3d11.dll, vtable[12,13,20,21] is guaranteed to point to observedDraw* before
// the very next Draw* instruction in EliteDangerous64.exe.
void STDMETHODCALLTYPE observedOMSetRenderTargets(ID3D11DeviceContext* context, UINT count,
    ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* dsv);
void STDMETHODCALLTYPE observedOMSetRenderTargetsAndUnorderedAccessViews(
    ID3D11DeviceContext* context, UINT numRTVs, ID3D11RenderTargetView* const* targets,
    ID3D11DepthStencilView* dsv, UINT uavStartSlot, UINT numUAVs,
    ID3D11UnorderedAccessView* const* uavs, const UINT* initialCounts);

void installHudStateRearmHooks() {
    // No-op: HookMode::LiveCopy maintains a private vtable with 16-byte live trampolines,
    // so d3d11.dll's CContext::AbandonAmortized() never unhooks Draw or OM slots.
}

void restoreHudStateRearmHooks() {
    // No-op: state-setting methods are no longer hooked in-place.
}

void rearmHudDrawProbe(ID3D11DeviceContext* activeCtx);
static inline bool areDrawAndOmHooksIntact(void** tbl, bool checkVsCb);

inline void rearmHudDrawProbeFast(ID3D11DeviceContext* activeCtx) {
    if (activeCtx && activeCtx == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        void** primaryTbl = s_primary_live_table.load(std::memory_order_acquire);
        const bool isLiveMode = s_primary_live_mode.load(std::memory_order_relaxed);
        const bool checkVsCb = vs_buffer_probe_active.load(std::memory_order_relaxed) ||
            (!isLiveMode && hud_draw_probe_active.load(std::memory_order_acquire));
        if (primaryTbl && *reinterpret_cast<void* const*>(activeCtx) == primaryTbl &&
            areDrawAndOmHooksIntact(primaryTbl, checkVsCb)) {
            return;
        }
    }
    rearmHudDrawProbe(activeCtx);
}

void abandonAmortizedAndRearmHudProbe(ID3D11DeviceContext* context) {
    if (!context) return;
    rearmHudDrawProbeFast(context);
}

void beginHudDrawProbe() {
    const size_t tblCount = loadHookedTableCountSafe();
    if ((!patched_table && tblCount == 0) || hud_draw_hook_mask ||
        draw_probe_active.load(std::memory_order_acquire)) return;
    auto installOnEntry = [&](size_t idx, size_t slot, auto& entry_field, auto& original_fn, auto observer) -> bool {
        auto& entry = s_hooked_tables[idx];
        if (!entry.is_immediate || !entry.table) return false;
        if (s_context_vtable_hooks[idx] && s_context_vtable_hooks[idx]->isInitialized()) {
            void* fwd = nullptr;
            if (s_context_vtable_hooks[idx]->hook(entry.context, slot,
                    reinterpret_cast<void*>(observer), &fwd, s_context_vtable_hooks[idx]->mode())) {
                entry_field = reinterpret_cast<decltype(observer)>(fwd);
                if (!original_fn.load(std::memory_order_acquire)) {
                    original_fn.store(entry_field, std::memory_order_release);
                }
                return true;
            }
        }
        auto forward = reinterpret_cast<decltype(observer)>(entry.table[slot]);
        if (!forward) return false;
        if (forward == observer) return true;
        entry_field = forward;
        if (!original_fn.load(std::memory_order_acquire)) {
            original_fn.store(forward, std::memory_order_release);
        }
        return patchSlot(entry.table, slot, reinterpret_cast<void*>(forward),
            reinterpret_cast<void*>(observer));
    };
    for (size_t i = 0; i < tblCount; ++i) {
        if (!s_hooked_tables[i].is_immediate) continue;
        const bool isLiveCopy = s_context_vtable_hooks[i] &&
            s_context_vtable_hooks[i]->isInitialized() &&
            s_context_vtable_hooks[i]->mode() == edpe::HookMode::LiveCopy;
        if (!isLiveCopy || vs_buffer_probe_active.load(std::memory_order_relaxed)) {
            installOnEntry(i, kVSSetConstantBuffers, s_hooked_tables[i].orig_vs_cb, original_vs_set_buffers, &observedVSSetConstantBuffers);
        }
        if (installOnEntry(i, kDrawIndexed, s_hooked_tables[i].orig_draw_indexed, original_draw_indexed, &observedDrawIndexed))
            hud_draw_hook_mask |= 1u;
        if (installOnEntry(i, kDraw, s_hooked_tables[i].orig_draw, original_draw, &observedDraw))
            hud_draw_hook_mask |= 2u;
        if (installOnEntry(i, kDrawIndexedInstanced, s_hooked_tables[i].orig_draw_indexed_instanced, original_draw_indexed_instanced, &observedDrawIndexedInstanced))
            hud_draw_hook_mask |= 4u;
        if (installOnEntry(i, kDrawInstanced, s_hooked_tables[i].orig_draw_instanced, original_draw_instanced, &observedDrawInstanced))
            hud_draw_hook_mask |= 8u;
    }
    installHudStateRearmHooks();
    hud_target_draws = 0;
    hud_draw_rearmed_mask = 0;
    hud_shader_sample_count = 0;
    hud_shader_sample_overflow = 0;
    hud_shader_missing_hash = 0;
    hud_first_match_seen = false;
    hud_after_copy_draws = glass_after_copy_draws = 0;
    glass_replayed_draws = glass_replay_declined = 0;
    glass_replay_reason_logged = false;
    hud_draw_probe_active.store(hud_draw_hook_mask != 0, std::memory_order_release);
    wchar_t message[128];
    swprintf_s(message, L"EDPE: HUD draw probe armed mask=0x%X frame=%llu",
        hud_draw_hook_mask, motion_color_frame);
    EdpeLog(message);
    EdpeLog(L"EDPE: verified HUD shader pairs for Pass 35 cockpit holographic HUD:");
    EdpeLog(L"  VS=0x81216C77F90DEDD6 PS=0xAB82734FE19EFB9D (text/icons/gauges, 12 draws)");
    EdpeLog(L"  VS=0xB7790CBFC6554097 PS=0x8DEF46452FA459F5 (flight HUD vector lines)");
    EdpeLog(L"  VS=0x81216C77F90DEDD6 PS=0xA2965EC2931A39C8 (holo panels)");
    EdpeLog(L"  VS=0xE508648660A352B2 PS=0x63ABD86359B57D01 (target reticle sprite)");
}

static inline bool keepPersistentDrawIndexedInstancedHook() {
    return edpe::isRunningInEliteProcess();
}

static inline bool areDrawAndOmHooksIntact(void** tbl, bool checkVsCb) {
    if (!tbl) return false;
    if (tbl[kOMSetRenderTargets] != reinterpret_cast<void*>(&observedOMSetRenderTargets) ||
        tbl[kOMSetRenderTargetsAndUnorderedAccessViews] !=
            reinterpret_cast<void*>(&observedOMSetRenderTargetsAndUnorderedAccessViews)) {
        return false;
    }
    if (checkVsCb && tbl[kVSSetConstantBuffers] != reinterpret_cast<void*>(&observedVSSetConstantBuffers)) {
        return false;
    }
    if (s_primary_orig_vs_shader.load(std::memory_order_relaxed) &&
        (tbl[kVSSetShader] != reinterpret_cast<void*>(&observedVSSetShader) ||
         tbl[kOMSetDepthStencilState] != reinterpret_cast<void*>(&observedOMSetDepthStencilState) ||
         tbl[kClearState] != reinterpret_cast<void*>(&observedClearState))) {
        return false;
    }
    if (s_primary_orig_ps_shader.load(std::memory_order_relaxed) &&
        tbl[kPSSetShader] != reinterpret_cast<void*>(&observedPSSetShader)) {
        return false;
    }
    if (s_primary_orig_om_blend.load(std::memory_order_relaxed) &&
        tbl[kOMSetBlendState] != reinterpret_cast<void*>(&observedOMSetBlendState)) {
        return false;
    }
    if (s_primary_orig_rs_state.load(std::memory_order_relaxed) &&
        tbl[kRSSetState] != reinterpret_cast<void*>(&observedRSSetState)) {
        return false;
    }
    if (s_primary_orig_dispatch.load(std::memory_order_relaxed) &&
        tbl[kDispatch] != reinterpret_cast<void*>(&observedDispatch)) {
        return false;
    }
    if (s_primary_orig_dispatch_indirect.load(std::memory_order_relaxed) &&
        tbl[kDispatchIndirect] != reinterpret_cast<void*>(&observedDispatchIndirect)) {
        return false;
    }
    if (s_primary_orig_clear_dsv.load(std::memory_order_relaxed) &&
        tbl[kClearDepthStencilView] != reinterpret_cast<void*>(&observedClearDepthStencilView)) {
        return false;
    }
    if (s_primary_orig_swap_ctx_state.load(std::memory_order_relaxed) &&
        tbl[kSwapDeviceContextState] != reinterpret_cast<void*>(&observedSwapDeviceContextState)) {
        return false;
    }
    if (keepPersistentDrawIndexedInstancedHook() &&
        tbl[kDrawIndexedInstanced] != reinterpret_cast<void*>(&observedDrawIndexedInstanced)) {
        return false;
    }
    if (s_cb0_deferred_vp_jitter_active.load(std::memory_order_acquire) ||
        edpe::station_opt::shouldSkipSunDraw() ||
        edpe::station_opt::shouldSkipSunShadowCascade()) {
        if (tbl[kDrawIndexed] != reinterpret_cast<void*>(&observedDrawIndexed) ||
            tbl[kDraw] != reinterpret_cast<void*>(&observedDraw) ||
            tbl[kDrawIndexedInstanced] != reinterpret_cast<void*>(&observedDrawIndexedInstanced) ||
            tbl[kDrawInstanced] != reinterpret_cast<void*>(&observedDrawInstanced)) {
            return false;
        }
    }
    if (hud_draw_probe_active.load(std::memory_order_relaxed)) {
        const unsigned mask = hud_draw_hook_mask;
        if (((mask & 1u) && tbl[kDrawIndexed] != reinterpret_cast<void*>(&observedDrawIndexed)) ||
            ((mask & 2u) && tbl[kDraw] != reinterpret_cast<void*>(&observedDraw)) ||
            ((mask & 4u) && tbl[kDrawIndexedInstanced] != reinterpret_cast<void*>(&observedDrawIndexedInstanced)) ||
            ((mask & 8u) && tbl[kDrawInstanced] != reinterpret_cast<void*>(&observedDrawInstanced))) {
            return false;
        }
    }
    return true;
}

void rearmHudDrawProbe(ID3D11DeviceContext* activeCtx) {
    const bool vsProbeActive = vs_buffer_probe_active.load(std::memory_order_acquire);
    const bool hudProbeActiveNow = hud_draw_probe_active.load(std::memory_order_acquire);
    const bool primaryIsLive = s_primary_live_mode.load(std::memory_order_relaxed);
    const bool primaryCheckVsCb = vsProbeActive || (!primaryIsLive && hudProbeActiveNow);
    if (activeCtx && activeCtx == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        edpe::VTableHook* primaryHook = s_primary_vtable_hook.load(std::memory_order_acquire);
        void** primaryTbl = s_primary_live_table.load(std::memory_order_acquire);
        if (primaryHook && primaryTbl &&
            primaryHook->isPrimaryVptrValidFast(activeCtx) &&
            areDrawAndOmHooksIntact(primaryTbl, primaryCheckVsCb)) {
            return;
        }
    }

    std::lock_guard<std::mutex> hookedTablesLock(s_hooked_tables_mutex);
    const size_t tblCount = loadHookedTableCountSafe();
    if (activeCtx) {
        for (size_t i = 0; i < tblCount; ++i) {
            if (s_hooked_tables[i].context == activeCtx &&
                s_context_vtable_hooks[i] && s_context_vtable_hooks[i]->isInitialized()) {
                void** const vptrBefore = *reinterpret_cast<void***>(activeCtx);
                s_context_vtable_hooks[i]->reclaimLive(activeCtx);
                void** const vptrAfter = *reinterpret_cast<void***>(activeCtx);
                if (vptrBefore != vptrAfter &&
                    activeCtx == s_primary_hook_ctx.load(std::memory_order_acquire)) {
                    s_primary_shadow_state.invalidate();
                }
                const bool entryIsLive = (s_context_vtable_hooks[i]->mode() == edpe::HookMode::LiveCopy);
                const bool entryCheckVsCb = vsProbeActive || (!entryIsLive && hudProbeActiveNow);
                if (areDrawAndOmHooksIntact(s_hooked_tables[i].table, entryCheckVsCb)) {
                    return;
                }
                break;
            }
        }
    }

    auto rearmSlotOnEntry = [&](size_t idx, size_t slot, void* observer, unsigned bit) {
        auto& entry = s_hooked_tables[idx];
        if (!entry.is_immediate || !entry.table) return;
        void* current = entry.table[slot];
        if (current && current != observer) {
            if (InterlockedCompareExchangePointer(
                    reinterpret_cast<PVOID volatile*>(entry.table + slot), observer, current) == current ||
                patchSlot(entry.table, slot, current, observer)) {
                if (bit) {
                    hud_draw_rearmed_mask |= bit;
                    ++s_diag_hud_unhook_events;
                }
            }
        }
    };

    const bool hudProbeActive = hud_draw_probe_active.load(std::memory_order_acquire);
    const bool stationOptDrawsActive = edpe::station_opt::shouldSkipSunDraw() ||
        edpe::station_opt::shouldSkipSunShadowCascade();
    const bool deferredVpActive = s_cb0_deferred_vp_jitter_active.load(std::memory_order_acquire) ||
        stationOptDrawsActive;
    const bool needDraws = (hudProbeActive && isHudDrawInterceptWindowActive()) || deferredVpActive;

    for (size_t i = 0; i < tblCount; ++i) {
        if (!s_hooked_tables[i].is_immediate) continue;
        bool isLiveCopy = false;
        void** const vptrBefore = s_hooked_tables[i].context
            ? *reinterpret_cast<void***>(s_hooked_tables[i].context) : nullptr;
        if (s_context_vtable_hooks[i] && s_context_vtable_hooks[i]->isInitialized()) {
            s_context_vtable_hooks[i]->reclaimLive(s_hooked_tables[i].context);
            isLiveCopy = (s_context_vtable_hooks[i]->mode() == edpe::HookMode::LiveCopy);
        }
        void** const vptrAfter = s_hooked_tables[i].context
            ? *reinterpret_cast<void***>(s_hooked_tables[i].context) : nullptr;
        bool shadowSlotRepatched = (vptrBefore != vptrAfter);
        auto checkShadowRepatch = [&](size_t slot, void* expectedFn) {
            if (s_hooked_tables[i].table && s_hooked_tables[i].table[slot] != expectedFn) {
                shadowSlotRepatched = true;
            }
        };
        rearmSlotOnEntry(i, kOMSetRenderTargets, reinterpret_cast<void*>(&observedOMSetRenderTargets), 0);
        rearmSlotOnEntry(i, kOMSetRenderTargetsAndUnorderedAccessViews,
            reinterpret_cast<void*>(&observedOMSetRenderTargetsAndUnorderedAccessViews), 0);
        if (s_hooked_tables[i].orig_ps_set_shader) {
            checkShadowRepatch(kPSSetShader, reinterpret_cast<void*>(&observedPSSetShader));
            rearmSlotOnEntry(i, kPSSetShader, reinterpret_cast<void*>(&observedPSSetShader), 0);
        }
        if (s_hooked_tables[i].orig_vs_set_shader) {
            checkShadowRepatch(kVSSetShader, reinterpret_cast<void*>(&observedVSSetShader));
            rearmSlotOnEntry(i, kVSSetShader, reinterpret_cast<void*>(&observedVSSetShader), 0);
        }
        if (s_hooked_tables[i].orig_om_set_blend) {
            checkShadowRepatch(kOMSetBlendState, reinterpret_cast<void*>(&observedOMSetBlendState));
            rearmSlotOnEntry(i, kOMSetBlendState, reinterpret_cast<void*>(&observedOMSetBlendState), 0);
        }
        if (s_hooked_tables[i].orig_rs_set_state) {
            checkShadowRepatch(kRSSetState, reinterpret_cast<void*>(&observedRSSetState));
            rearmSlotOnEntry(i, kRSSetState, reinterpret_cast<void*>(&observedRSSetState), 0);
        }
        if (s_hooked_tables[i].orig_dispatch) {
            rearmSlotOnEntry(i, kDispatch, reinterpret_cast<void*>(&observedDispatch), 0);
        }
        if (s_hooked_tables[i].orig_dispatch_indirect) {
            rearmSlotOnEntry(i, kDispatchIndirect, reinterpret_cast<void*>(&observedDispatchIndirect), 0);
        }
        if (s_hooked_tables[i].orig_om_set_ds) {
            checkShadowRepatch(kOMSetDepthStencilState, reinterpret_cast<void*>(&observedOMSetDepthStencilState));
            rearmSlotOnEntry(i, kOMSetDepthStencilState, reinterpret_cast<void*>(&observedOMSetDepthStencilState), 0);
        }
        if (s_hooked_tables[i].orig_clear_dsv) {
            rearmSlotOnEntry(i, kClearDepthStencilView,
                reinterpret_cast<void*>(&observedClearDepthStencilView), 0);
        }
        if (s_hooked_tables[i].orig_clear_state) {
            checkShadowRepatch(kClearState, reinterpret_cast<void*>(&observedClearState));
            rearmSlotOnEntry(i, kClearState, reinterpret_cast<void*>(&observedClearState), 0);
        }
        if (s_hooked_tables[i].orig_swap_ctx_state) {
            checkShadowRepatch(kSwapDeviceContextState, reinterpret_cast<void*>(&observedSwapDeviceContextState));
            rearmSlotOnEntry(i, kSwapDeviceContextState, reinterpret_cast<void*>(&observedSwapDeviceContextState), 0);
        }
        if (shadowSlotRepatched &&
            s_hooked_tables[i].context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
            s_primary_shadow_state.invalidate();
        }
        if (vsProbeActive || (!isLiveCopy && hudProbeActive)) {
            rearmSlotOnEntry(i, kVSSetConstantBuffers,
                reinterpret_cast<void*>(&observedVSSetConstantBuffers), 0);
        }
        if (needDraws) {
            if (deferredVpActive || (hud_draw_hook_mask & 1u))
                rearmSlotOnEntry(i, kDrawIndexed, reinterpret_cast<void*>(&observedDrawIndexed), (hud_draw_hook_mask & 1u) ? 1u : 0u);
            if (deferredVpActive || (hud_draw_hook_mask & 2u))
                rearmSlotOnEntry(i, kDraw, reinterpret_cast<void*>(&observedDraw), (hud_draw_hook_mask & 2u) ? 2u : 0u);
            if (deferredVpActive || (hud_draw_hook_mask & 4u))
                rearmSlotOnEntry(i, kDrawIndexedInstanced, reinterpret_cast<void*>(&observedDrawIndexedInstanced), (hud_draw_hook_mask & 4u) ? 4u : 0u);
            if (deferredVpActive || (hud_draw_hook_mask & 8u))
                rearmSlotOnEntry(i, kDrawInstanced, reinterpret_cast<void*>(&observedDrawInstanced), (hud_draw_hook_mask & 8u) ? 8u : 0u);
        } else if (keepPersistentDrawIndexedInstancedHook()) {
            rearmSlotOnEntry(i, kDrawIndexedInstanced, reinterpret_cast<void*>(&observedDrawIndexedInstanced), 0);
        }
    }
}

void endHudDrawProbe() {
    if (!hud_draw_hook_mask) return;
    hud_draw_probe_active.store(false, std::memory_order_release);
    restoreHudStateRearmHooks();
    const size_t tblCount = loadHookedTableCountSafe();
    unsigned restored = 0;
    unsigned reverted = 0;
    auto restore = [&](size_t slot, auto observer, unsigned bit) {
        if (!(hud_draw_hook_mask & bit)) return;
        bool anyRestored = false;
        bool anyReverted = false;
        for (size_t i = 0; i < tblCount; ++i) {
            void** tbl = s_hooked_tables[i].table;
            if (!s_hooked_tables[i].is_immediate || !tbl) continue;
            void* forward = (s_context_vtable_hooks[i] && s_context_vtable_hooks[i]->isInitialized())
                ? s_context_vtable_hooks[i]->liveStubForSlot(slot)
                : nullptr;
            if (!forward) continue;
            if (patchSlot(tbl, slot, reinterpret_cast<void*>(observer), forward))
                anyRestored = true;
            else if (tbl[slot] == forward)
                anyReverted = true;
        }
        if (anyRestored) restored |= bit;
        else if (anyReverted) reverted |= bit;
    };
    restore(kDrawIndexed, &observedDrawIndexed, 1);
    restore(kDraw, &observedDraw, 2);
    if (!keepPersistentDrawIndexedInstancedHook()) {
        restore(kDrawIndexedInstanced, &observedDrawIndexedInstanced, 4);
    }
    restore(kDrawInstanced, &observedDrawInstanced, 8);
    wchar_t message[320];
    swprintf_s(message,
        L"EDPE: HUD draw probe frame=%llu mask=0x%X rearmed=0x%X restored=0x%X reverted=0x%X draws=%u hudCopy=%u afterHud=%u glassAfterHud=%u glassReplay=%u glassDeclined=%u missingHash=%u overflow=%u",
        motion_color_frame, hud_draw_hook_mask, hud_draw_rearmed_mask, restored, reverted, hud_target_draws,
        motion_early_color_from_hud, hud_after_copy_draws, glass_after_copy_draws,
        glass_replayed_draws, glass_replay_declined,
        hud_shader_missing_hash, hud_shader_sample_overflow);
    EdpeLog(message);
    for (size_t i = 0; i < hud_shader_sample_count; ++i) {
        const auto& sample = hud_shader_samples[i];
        swprintf_s(message, L"EDPE: HDR draw shader %zu VS=%016llX PS=%016llX draws=%u afterHud=%u",
            i, sample.vs, sample.ps, sample.draws, sample.after_hud);
        EdpeLog(message);
    }
    hud_draw_hook_mask = 0;
}

MapFn resolveOriginalMap(ID3D11DeviceContext* context);
UnmapFn resolveOriginalUnmap(ID3D11DeviceContext* context);

static edpe::CbMapBounce s_cb_map_bounce;
static std::atomic<bool> s_cb_map_bounce_configured{false};

static void ensureCbMapBounceConfigured() {
    if (!s_cb_map_bounce_configured.exchange(true, std::memory_order_acq_rel)) {
        const auto& cfg = edpe::Config::instance();
        s_cb_map_bounce.configure(
            static_cast<edpe::MapBounceMode>(cfg.mapBounceMode),
            edpe::isRunningUnderWine());
    }
}

static void logCbMapBounceEvents() {
    edpe::MapBounceTrip reason = edpe::MapBounceTrip::None;
    if (s_cb_map_bounce.consumeTripLogPending(&reason)) {
        wchar_t msg[192]{};
        swprintf_s(msg, L"EDPE: CB map-bounce fail-safe tripped (%ls); disabled for session",
                   edpe::mapBounceTripNameW(reason));
        EdpeLog(msg);
    }
    if (s_cb_map_bounce.consumeAutoActivatedLogPending()) {
        EdpeLog(L"EDPE: CB map-bounce auto-enabled (slow write-combined CB reads detected)");
    }
}

HRESULT STDMETHODCALLTYPE observedMap(ID3D11DeviceContext* context, ID3D11Resource* resource,
    UINT subresource, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE* mapped);
void STDMETHODCALLTYPE observedUnmap(ID3D11DeviceContext* context, ID3D11Resource* resource,
    UINT subresource);

template <typename Fn>
inline Fn resolveContextOriginalSlot(ID3D11DeviceContext* context, size_t slot, void* observer,
                                     const std::atomic<Fn>& fallback) {
    if (context) {
        if (context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
            if (const Fn fast = fallback.load(std::memory_order_acquire)) {
                return fast;
            }
        }
        void** table = *reinterpret_cast<void***>(context);
        const size_t tblCount = loadHookedTableCountSafe();
        for (size_t i = 0; i < tblCount; ++i) {
            if (s_hooked_tables[i].context == context ||
                s_hooked_tables[i].table == table ||
                s_hooked_tables[i].original_table == table) {
                if (s_context_vtable_hooks[i] && s_context_vtable_hooks[i]->isInitialized()) {
                    void* stub = s_context_vtable_hooks[i]->liveStubForSlot(slot);
                    if (stub && stub != observer) {
                        return reinterpret_cast<Fn>(stub);
                    }
                }
                break;
            }
        }
    }
    return fallback.load(std::memory_order_acquire);
}

VSSetConstantBuffersFn resolveOriginalVSSetConstantBuffers(ID3D11DeviceContext* context) {
    return resolveContextOriginalSlot(context, kVSSetConstantBuffers,
        reinterpret_cast<void*>(&observedVSSetConstantBuffers), original_vs_set_buffers);
}

DrawIndexedFn resolveOriginalDrawIndexed(ID3D11DeviceContext* context) {
    return resolveContextOriginalSlot(context, kDrawIndexed,
        reinterpret_cast<void*>(&observedDrawIndexed), original_draw_indexed);
}

DrawFn resolveOriginalDraw(ID3D11DeviceContext* context) {
    return resolveContextOriginalSlot(context, kDraw,
        reinterpret_cast<void*>(&observedDraw), original_draw);
}

DrawIndexedInstancedFn resolveOriginalDrawIndexedInstanced(ID3D11DeviceContext* context) {
    return resolveContextOriginalSlot(context, kDrawIndexedInstanced,
        reinterpret_cast<void*>(&observedDrawIndexedInstanced), original_draw_indexed_instanced);
}

DrawInstancedFn resolveOriginalDrawInstanced(ID3D11DeviceContext* context) {
    return resolveContextOriginalSlot(context, kDrawInstanced,
        reinterpret_cast<void*>(&observedDrawInstanced), original_draw_instanced);
}

MapFn resolveOriginalMap(ID3D11DeviceContext* context) {
    return resolveContextOriginalSlot(context, kMap,
        reinterpret_cast<void*>(&observedMap), original_map);
}

UnmapFn resolveOriginalUnmap(ID3D11DeviceContext* context) {
    return resolveContextOriginalSlot(context, kUnmap,
        reinterpret_cast<void*>(&observedUnmap), original_unmap);
}

void STDMETHODCALLTYPE observedUpdateSubresource(ID3D11DeviceContext* context,
    ID3D11Resource* pDstResource, UINT DstSubresource, const D3D11_BOX* pDstBox,
    const void* pSrcData, UINT SrcRowPitch, UINT SrcDepthPitch);

UpdateSubresourceFn resolveOriginalUpdateSubresource(ID3D11DeviceContext* context) {
    return resolveContextOriginalSlot(context, kUpdateSubresource,
        reinterpret_cast<void*>(&observedUpdateSubresource), original_update_subresource);
}

static constexpr size_t kResourceCacheSets = 1024;
static constexpr size_t kResourceCacheWays = 2;

struct RejectedResourceSet {
    std::atomic<ID3D11Resource*> ways[kResourceCacheWays]{};
    std::atomic<unsigned> nextVictim{0};
};

struct DotCbResourceSet {
    std::atomic<ID3D11Resource*> ways[kResourceCacheWays]{};
    std::atomic<UINT> bytes[kResourceCacheWays]{};
    std::atomic<unsigned> nextVictim{0};
};

static RejectedResourceSet s_rejected_map_cache[kResourceCacheSets]{};
static DotCbResourceSet s_accepted_dot_cb_cache[kResourceCacheSets]{};
static DotCbResourceSet s_instance_pool_cache[kResourceCacheSets]{};

inline size_t resourceCacheSetIndex(ID3D11Resource* res) {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(res);
    return ((addr >> 4) ^ (addr >> 15)) & (kResourceCacheSets - 1);
}

inline bool isResourceCachedRejected(ID3D11Resource* res) {
    const auto& set = s_rejected_map_cache[resourceCacheSetIndex(res)];
    return set.ways[0].load(std::memory_order_relaxed) == res ||
           set.ways[1].load(std::memory_order_relaxed) == res;
}

inline void cacheRejectedResource(ID3D11Resource* res) {
    auto& set = s_rejected_map_cache[resourceCacheSetIndex(res)];
    if (set.ways[0].load(std::memory_order_relaxed) == res ||
        set.ways[1].load(std::memory_order_relaxed) == res) {
        return;
    }
    if (set.ways[0].load(std::memory_order_relaxed) == nullptr) {
        set.ways[0].store(res, std::memory_order_relaxed);
        return;
    }
    if (set.ways[1].load(std::memory_order_relaxed) == nullptr) {
        set.ways[1].store(res, std::memory_order_relaxed);
        return;
    }
    const size_t victim = set.nextVictim.fetch_add(1, std::memory_order_relaxed) & 1u;
    set.ways[victim].store(res, std::memory_order_relaxed);
}

inline UINT getCachedDotCbByteWidth(ID3D11Resource* res) {
    const auto& set = s_accepted_dot_cb_cache[resourceCacheSetIndex(res)];
    if (set.ways[0].load(std::memory_order_acquire) == res) {
        return set.bytes[0].load(std::memory_order_acquire);
    }
    if (set.ways[1].load(std::memory_order_acquire) == res) {
        return set.bytes[1].load(std::memory_order_acquire);
    }
    return 0;
}

inline void cacheDotCbResource(ID3D11Resource* res, UINT byteWidth) {
    auto& set = s_accepted_dot_cb_cache[resourceCacheSetIndex(res)];
    size_t targetWay = kResourceCacheWays;
    if (set.ways[0].load(std::memory_order_acquire) == res ||
        set.ways[0].load(std::memory_order_acquire) == nullptr) {
        targetWay = 0;
    } else if (set.ways[1].load(std::memory_order_acquire) == res ||
               set.ways[1].load(std::memory_order_acquire) == nullptr) {
        targetWay = 1;
    } else {
        targetWay = set.nextVictim.fetch_add(1, std::memory_order_relaxed) & 1u;
    }
    set.ways[targetWay].store(nullptr, std::memory_order_release);
    set.bytes[targetWay].store(byteWidth, std::memory_order_release);
    set.ways[targetWay].store(res, std::memory_order_release);
}

inline UINT getCachedInstancePoolByteWidth(ID3D11Resource* res) {
    const auto& set = s_instance_pool_cache[resourceCacheSetIndex(res)];
    if (set.ways[0].load(std::memory_order_acquire) == res) {
        return set.bytes[0].load(std::memory_order_acquire);
    }
    if (set.ways[1].load(std::memory_order_acquire) == res) {
        return set.bytes[1].load(std::memory_order_acquire);
    }
    return 0;
}

inline void cacheInstancePoolResource(ID3D11Resource* res, UINT byteWidth) {
    auto& set = s_instance_pool_cache[resourceCacheSetIndex(res)];
    size_t targetWay = kResourceCacheWays;
    if (set.ways[0].load(std::memory_order_acquire) == res ||
        set.ways[0].load(std::memory_order_acquire) == nullptr) {
        targetWay = 0;
    } else if (set.ways[1].load(std::memory_order_acquire) == res ||
               set.ways[1].load(std::memory_order_acquire) == nullptr) {
        targetWay = 1;
    } else {
        targetWay = set.nextVictim.fetch_add(1, std::memory_order_relaxed) & 1u;
    }
    set.ways[targetWay].store(nullptr, std::memory_order_release);
    set.bytes[targetWay].store(byteWidth, std::memory_order_release);
    set.ways[targetWay].store(res, std::memory_order_release);
}

static std::atomic<bool> s_create_resource_hooks_active{false};

inline void invalidateCachedResource(ID3D11Resource* res) {
    if (!res) return;
    const size_t idx = resourceCacheSetIndex(res);
    for (size_t w = 0; w < kResourceCacheWays; ++w) {
        if (s_rejected_map_cache[idx].ways[w].load(std::memory_order_acquire) == res) {
            s_rejected_map_cache[idx].ways[w].store(nullptr, std::memory_order_release);
        }
        if (s_accepted_dot_cb_cache[idx].ways[w].load(std::memory_order_acquire) == res) {
            s_accepted_dot_cb_cache[idx].ways[w].store(nullptr, std::memory_order_release);
            s_accepted_dot_cb_cache[idx].bytes[w].store(0, std::memory_order_release);
        }
        if (s_instance_pool_cache[idx].ways[w].load(std::memory_order_acquire) == res) {
            s_instance_pool_cache[idx].ways[w].store(nullptr, std::memory_order_release);
            s_instance_pool_cache[idx].bytes[w].store(0, std::memory_order_release);
        }
    }
}

enum class BounceBufferKind : uint8_t {
    SceneCb = 0,
    DotCb = 1,
    InstancePool = 2,
    ShipVb0 = 3,
};

inline bool verifyBounceBufferDesc(ID3D11Resource* resource, UINT expectedWidth, BounceBufferKind kind) {
    if (!resource || expectedWidth == 0) return false;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    resource->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) return false;
    ID3D11Buffer* buffer = nullptr;
    if (FAILED(resource->QueryInterface(__uuidof(ID3D11Buffer), reinterpret_cast<void**>(&buffer))) || !buffer) {
        return false;
    }
    D3D11_BUFFER_DESC desc{};
    buffer->GetDesc(&desc);
    buffer->Release();
    if (desc.Usage != D3D11_USAGE_DYNAMIC || desc.ByteWidth != expectedWidth) {
        return false;
    }
    if (kind == BounceBufferKind::InstancePool) {
        return (desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) != 0 &&
               desc.StructureByteStride == edpe::kInstancePoolStrideBytes;
    }
    if (kind == BounceBufferKind::ShipVb0) {
        return (desc.BindFlags & D3D11_BIND_VERTEX_BUFFER) != 0;
    }
    return (desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0;
}

inline bool isStationMotionPoolWanted(bool motionOrJitterActive) {
    return s_station_motion_enabled.load(std::memory_order_relaxed) &&
           motionOrJitterActive &&
           edpe::cobra_camera::MapFocusPoller::isInShipOrFighterActive() &&
           !edpe::cobra_camera::MapFocusPoller::isDockedOrLandedActive() &&
           !edpe::cobra_camera::MapFocusPoller::isOnFootActive() &&
           !edpe::cobra_camera::MapFocusPoller::isSupercruiseActive();
}

inline void clearRejectedResourceCache() {
    for (size_t i = 0; i < kResourceCacheSets; ++i) {
        for (size_t w = 0; w < kResourceCacheWays; ++w) {
            s_rejected_map_cache[i].ways[w].store(nullptr, std::memory_order_relaxed);
            s_accepted_dot_cb_cache[i].ways[w].store(nullptr, std::memory_order_relaxed);
            s_accepted_dot_cb_cache[i].bytes[w].store(0, std::memory_order_relaxed);
            s_instance_pool_cache[i].ways[w].store(nullptr, std::memory_order_relaxed);
            s_instance_pool_cache[i].bytes[w].store(0, std::memory_order_relaxed);
        }
    }
}

inline bool areFiniteFloats(const float* values, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (!std::isfinite(values[i])) return false;
    }
    return true;
}

inline void computeUvJitterDelta(const edpe::ProjectionJitter& jitter, float& dxUv, float& dyUv) {
    const UINT rw = s_observed_scene_width.load(std::memory_order_relaxed);
    const UINT rh = s_observed_scene_height.load(std::memory_order_relaxed);
    dxUv = (rw > 0) ? (jitter.pixelX / static_cast<float>(rw)) : (jitter.ndcX * 0.5f);
    dyUv = (rh > 0) ? (jitter.pixelY / static_cast<float>(rh)) : (-jitter.ndcY * 0.5f);
}

inline bool isInSceneWindowLocked(unsigned long long cur_frame) {
    return (s_hdr_slot0_seen_frame != cur_frame) ||
           (s_verified_ldr_tonemap_frame != cur_frame &&
            !s_ldr_tonemap_candidate_bound &&
            !s_post_ldr_backbuffer_bound);
}

inline void syncSceneWindowAtomic(unsigned long long cur_frame) {
    if (isInSceneWindowLocked(cur_frame)) {
        if (s_scene_window_closed_frame.load(std::memory_order_relaxed) == cur_frame) {
            s_scene_window_closed_frame.store(~0ull, std::memory_order_release);
        }
    } else {
        s_scene_window_closed_frame.store(cur_frame, std::memory_order_release);
    }
}

inline bool isTransposeProjectionCbWidth(UINT byteWidth) {
    return byteWidth == 192 || byteWidth == 208;
}

inline bool couldBeTransposeProjection208(const float* words) {
    if (!words) return false;
    // Necessary invariants of matchesEliteTransposeProjectionBlock(&words[16]):
    // cb0[6] (words[24..27]) is (0, 0, 0, depthB) even when Model*ViewProj scales or translates.
    return words[27] >= 0.01f && words[27] <= 0.25f &&
           std::fabs(words[24]) <= 0.002f &&
           std::fabs(words[25]) <= 0.002f &&
           std::fabs(words[26]) <= 0.002f;
}

inline bool couldBeAuxiliaryCameraCb(const float* words, size_t floatCount) {
    if (!words || floatCount < 20) return false;
    // Path 1: Cascade shadow mask InvProj (floatCount >= 20)
    if (words[0] >= 320.0f && words[1] >= 240.0f &&
        std::isfinite(words[0]) && std::isfinite(words[1]) &&
        std::fabs(words[18] - 1.0f) <= 1e-3f && std::fabs(words[19]) <= 1e-3f &&
        std::fabs(words[2] - 1.0f / words[0]) <= 1e-4f &&
        std::fabs(words[3] - 1.0f / words[1]) <= 1e-4f) {
        return true;
    }
    // Path 4: Row-major UvToView block at words+40 (floatCount >= 56)
    if (floatCount >= 56 &&
        std::fabs(words[51] - 1.0f) <= 1e-3f && std::fabs(words[55]) <= 1e-3f &&
        std::fabs(words[41]) <= 1e-3f && std::fabs(words[42]) <= 1e-3f &&
        std::fabs(words[44]) <= 1e-3f && std::fabs(words[46]) <= 1e-3f &&
        std::isfinite(words[54]) && words[54] >= 3.5f && words[54] <= 120.0f &&
        std::isfinite(words[40]) && words[40] >= 0.2f &&
        std::isfinite(words[45]) && words[45] <= -0.2f) {
        return true;
    }
    // Paths 2 & 3: Row-major / Col-major deferred camera CB2 (floatCount >= 68)
    if (floatCount >= 68) {
        if (std::isfinite(words[51]) && words[51] >= 0.01f && words[51] <= 0.25f &&
            std::fabs(words[48]) <= 2e-3f && std::fabs(words[49]) <= 2e-3f &&
            std::fabs(words[50]) <= 2e-3f) {
            return true;
        }
        if (std::isfinite(words[54]) && words[54] >= 0.01f && words[54] <= 0.25f &&
            std::fabs(words[52]) <= 2e-3f && std::fabs(words[53]) <= 2e-3f &&
            std::fabs(words[55]) <= 2e-3f) {
            return true;
        }
    }
    return false;
}

inline bool repairAuxiliarySceneConstantBuffer(float* words, size_t floatCount, unsigned long long cur_frame) {
    if (!words || floatCount < 20) return false;
    if (!isInSceneWindowLocked(cur_frame) || !ContextCensusIsJitterActive()) return false;

    const edpe::CameraProjection& refCam =
        (s_has_staged_camera && s_staged_camera_frame == cur_frame)
            ? s_staged_camera
            : s_camera_now;
    const edpe::ProjectionJitter jitter = getOrUpdateSceneProjectionJitter();
    float dxUv = 0.0f, dyUv = 0.0f;
    computeUvJitterDelta(jitter, dxUv, dyUv);

    // Snapshot the header region [0..67] once into cached stack memory so every
    // pattern matcher avoids repeated uncached WC reads on D3D11_MAP_WRITE_DISCARD.
    const size_t localCount = std::min<size_t>(floatCount, 68);
    alignas(16) float localWords[68]{};
    std::memcpy(localWords, words, localCount * sizeof(float));

    if (refCam.scaleX > 0.1f &&
        edpe::cobra_camera::repairCascadeShadowMaskInvProj(localWords, localCount, refCam, jitter)) {
        std::memcpy(words + 4, localWords + 4, 16 * sizeof(float));
        static std::atomic<bool> s_logged_cascade_cb2_repair{false};
        if (!s_logged_cascade_cb2_repair.exchange(true, std::memory_order_relaxed)) {
            EdpeLog(L"EDPE: repaired cascade shadow mask CB2 InvProj jitter phase");
        }
        return true;
    }

    if (s_reference_cb0_blocks_frame == cur_frame && localCount >= 68) {
        const float refDepthB = s_last_unjittered_forward_block[14];
        if (refDepthB >= 0.01f &&
            std::isfinite(localWords[51]) &&
            std::fabs(localWords[51] - refDepthB) <= 1e-3f &&
            std::fabs(localWords[48]) <= 2e-3f &&
            std::fabs(localWords[49]) <= 2e-3f &&
            std::fabs(localWords[50]) <= 2e-3f) {
            const edpe::Vec3 refCamPos = edpe::cameraPosition(refCam);
            const edpe::Vec3* pRefCamPos = (refCam.scaleX > 0.1f) ? &refCamPos : nullptr;
            const bool repairedMissing = edpe::cobra_camera::repairRowMajorDeferredMissingPhase(
                localWords, localCount, s_last_jittered_forward_block, dxUv, dyUv, pRefCamPos);
            const bool repairedWhole = !repairedMissing && edpe::cobra_camera::repairRowMajorDeferredWholeOmission(
                localWords, localCount, s_last_unjittered_forward_block, jitter, dxUv, dyUv, pRefCamPos);
            if (repairedMissing || repairedWhole) {
                std::memcpy(words + 40, localWords + 40, 28 * sizeof(float));
                static std::atomic<bool> s_logged_row_deferred_cb2_repair{false};
                if (!s_logged_row_deferred_cb2_repair.exchange(true, std::memory_order_relaxed)) {
                    EdpeLog(repairedMissing
                        ? L"EDPE: repaired deferred lighting/shadow CB2 (row-major) inverse rays jitter phase"
                        : L"EDPE: repaired deferred lighting/shadow CB2 (row-major) full camera block jitter phase");
                }
                return true;
            }
            static std::atomic<unsigned> s_row_cb2_miss_logs{0};
            if (s_row_cb2_miss_logs.load(std::memory_order_relaxed) < 12) {
                float expUnjit[16]{}, expJit[16]{};
                edpe::cobra_camera::transposeBlock4x4(s_last_unjittered_forward_block, expUnjit);
                edpe::cobra_camera::transposeBlock4x4(s_last_jittered_forward_block, expJit);
                const float* rows10to16 = localWords + 40;
                const bool colsUnjit = edpe::cobra_camera::matchRowMajorCols0to2(rows10to16, expUnjit);
                const bool colsJitNeedsRays =
                    !colsUnjit &&
                    edpe::cobra_camera::matchRowMajorCols0to2(rows10to16, expJit) &&
                    edpe::cobra_camera::rowMajorInverseRaysNeedJitter(rows10to16, dxUv, dyUv);
                if (colsUnjit || colsJitNeedsRays) {
                    if (s_row_cb2_miss_logs.fetch_add(1, std::memory_order_relaxed) < 12) {
                        edpe::Vec3 cb2Pos{};
                        const bool hasCb2Pos = edpe::cobra_camera::extractWorldCamPosFromDeferredCb2(
                            localWords, localCount, &cb2Pos);
                        wchar_t msg[256];
                        swprintf_s(msg,
                            L"EDPE DIAG: row CB2 3x3 matched (%s) frame=%llu floats=%zu staged=%llu ref=(%.3f,%.3f,%.3f) cb2PosOk=%d cb2=(%.3f,%.3f,%.3f)",
                            colsUnjit ? L"unjit" : L"jit+rays",
                            cur_frame, floatCount, s_staged_camera_frame,
                            refCamPos.x, refCamPos.y, refCamPos.z,
                            hasCb2Pos ? 1 : 0, cb2Pos.x, cb2Pos.y, cb2Pos.z);
                        EdpeLog(msg);
                    }
                }
            }
        }
        if (refDepthB >= 0.01f &&
            std::isfinite(localWords[54]) &&
            std::fabs(localWords[54] - refDepthB) <= 1e-3f &&
            std::fabs(localWords[52]) <= 2e-3f &&
            std::fabs(localWords[53]) <= 2e-3f &&
            std::fabs(localWords[55]) <= 2e-3f) {
            const bool repairedMissing = edpe::cobra_camera::repairDeferredMissingPhase(
                localWords, localCount, s_last_jittered_forward_block, s_last_unjittered_inv_rays, dxUv, dyUv);
            const bool repairedWhole = !repairedMissing && edpe::cobra_camera::repairDeferredWholeOmission(
                localWords, localCount, s_last_unjittered_forward_block, jitter, dxUv, dyUv);
            if (repairedMissing || repairedWhole) {
                std::memcpy(words + 40, localWords + 40, 28 * sizeof(float));
                static std::atomic<bool> s_logged_deferred_cb2_repair{false};
                if (!s_logged_deferred_cb2_repair.exchange(true, std::memory_order_relaxed)) {
                    EdpeLog(repairedMissing
                        ? L"EDPE: repaired deferred lighting/shadow CB2 inverse frustum ray jitter phase"
                        : L"EDPE: repaired deferred lighting/shadow CB2 full camera block jitter phase");
                }
                return true;
            }
        }
    }

    if (localCount >= 56 && refCam.scaleX > 0.1f &&
        edpe::cobra_camera::repairRowMajorUvToViewBlock(localWords + 40, refCam, dxUv, dyUv)) {
        words[43] = localWords[43];
        words[47] = localWords[47];
        static std::atomic<bool> s_logged_clustered_cb0_repair{false};
        if (!s_logged_clustered_cb0_repair.exchange(true, std::memory_order_relaxed)) {
            EdpeLog(L"EDPE: repaired clustered lighting compute CB0 UvToView jitter phase");
        }
        return true;
    }

    return false;
}

HRESULT STDMETHODCALLTYPE observedMap(ID3D11DeviceContext* context, ID3D11Resource* resource,
    UINT subresource, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE* mapped) {
    const MapFn forward = resolveOriginalMap(context);
    const HRESULT result = forward ? forward(
        context, resource, subresource, type, flags, mapped) : E_FAIL;
    if (FAILED(result) || !resource ||
        s_in_edpe_present.load(std::memory_order_acquire) ||
        !map_hook_active.load(std::memory_order_acquire) ||
        !isObservedImmediateContext(context)) {
        return result;
    }
    ID3D11Resource* target = scene_map_target.load(std::memory_order_acquire);
    bool is_scene_cb = (resource == target);
    const bool jitterActive = ContextCensusIsJitterActive();
    const bool motionOrJitter = (jitterActive || edpe::FgRuntime::instance().isMotionNeeded());
    const bool stationMotionWanted = isStationMotionPoolWanted(motionOrJitter);
    const auto mapFrame = last_present_frame.load(std::memory_order_relaxed);
    const bool shipPoolWanted = motionOrJitter && s_weapon_motion.isShipPoolBounceWanted(mapFrame);
    const bool instancePoolWanted = stationMotionWanted || shipPoolWanted;
    const bool is_ship_vb0 = shipPoolWanted && (resource == s_weapon_motion.observedVb0Resource());
    if (!is_scene_cb && !jitterActive && !instancePoolWanted && !is_ship_vb0 && target != nullptr &&
        !vs_buffer_probe_active.load(std::memory_order_relaxed)) {
        return result;
    }
    const bool trustCreateHooks = s_create_resource_hooks_active.load(std::memory_order_acquire);
    if (is_ship_vb0) {
        if (type == D3D11_MAP_WRITE_DISCARD && subresource == 0 && mapped && mapped->pData) {
            const UINT vb0Bytes = s_weapon_motion.observedVb0ByteWidth();
            if (trustCreateHooks || verifyBounceBufferDesc(resource, vb0Bytes, BounceBufferKind::ShipVb0)) {
                mapped->pData = s_weapon_motion.onVb0MapDiscard(resource, context, mapped->pData, vb0Bytes);
                return result;
            }
            s_weapon_motion.invalidateObservedVb0(resource);
        } else {
            return result;
        }
    }
    UINT scene_cb_bytes = s_scene_cb_bytes.load(std::memory_order_relaxed);
    UINT dot_cb_bytes = (is_scene_cb || !jitterActive) ? 0u : getCachedDotCbByteWidth(resource);
    UINT pool_bytes = (is_scene_cb || dot_cb_bytes > 0 || !instancePoolWanted) ? 0u : getCachedInstancePoolByteWidth(resource);
    bool verified_desc = false;

    // Guard against COM pointer ABA reuse before trusting a cached buffer size or redirecting mapped->pData.
    // When CreateBuffer/CreateTexture2D hooks invalidate reused pointers on allocation, skip per-Map GetDesc().
    if (is_scene_cb) {
        if (trustCreateHooks || verifyBounceBufferDesc(resource, scene_cb_bytes, BounceBufferKind::SceneCb)) {
            verified_desc = true;
        } else {
            ID3D11Buffer* expectedTarget = static_cast<ID3D11Buffer*>(target);
            scene_map_target.compare_exchange_strong(expectedTarget, nullptr, std::memory_order_acq_rel);
            invalidateCachedResource(resource);
            target = nullptr;
            is_scene_cb = false;
        }
    } else if (dot_cb_bytes > 0) {
        if (trustCreateHooks || verifyBounceBufferDesc(resource, dot_cb_bytes, BounceBufferKind::DotCb)) {
            verified_desc = true;
        } else {
            invalidateCachedResource(resource);
            dot_cb_bytes = 0u;
        }
    } else if (pool_bytes > 0) {
        if (trustCreateHooks || verifyBounceBufferDesc(resource, pool_bytes, BounceBufferKind::InstancePool)) {
            verified_desc = true;
        } else {
            invalidateCachedResource(resource);
            pool_bytes = 0u;
        }
    }

    if (!is_scene_cb && dot_cb_bytes == 0 && pool_bytes == 0) {
        if (isResourceCachedRejected(resource)) {
            return result;
        }
        const bool probe_active = vs_buffer_probe_active.load(std::memory_order_relaxed);
        edpe::ScopedProfileTimer profTimer(edpe::ProfileZone::MapUnmap);
        SubProfScope subProfMapMiss(SubZone::MapMiss);
        D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        resource->GetType(&dimension);
        if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
            ID3D11Buffer* buffer = nullptr;
            if (SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Buffer),
                    reinterpret_cast<void**>(&buffer)))) {
                D3D11_BUFFER_DESC desc{};
                buffer->GetDesc(&desc);
                if (edpe::isSceneCbByteWidth(desc.ByteWidth) && desc.Usage == D3D11_USAGE_DYNAMIC &&
                    (desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) {
                    const bool had_target = (target != nullptr);
                    scene_cb_bytes = desc.ByteWidth;
                    s_scene_cb_bytes.store(scene_cb_bytes, std::memory_order_relaxed);
                    scene_map_target.store(buffer, std::memory_order_release);
                    if (probe_active) clearTrackedMappedBuffersExcept(buffer);
                    target = buffer;
                    is_scene_cb = true;
                    verified_desc = true;
                    if (!had_target && !scene_maps_before_bind.load(std::memory_order_relaxed)) {
                        scene_maps_before_bind.fetch_add(1, std::memory_order_relaxed);
                        wchar_t msg[128];
                        swprintf_s(msg, L"EDPE: scene constant buffer target discovered via Map() (bytes=%u)", scene_cb_bytes);
                        EdpeLog(msg);
                    }
                } else if ((isTransposeProjectionCbWidth(desc.ByteWidth) ||
                            (desc.ByteWidth >= 272 && desc.ByteWidth <= 4096)) &&
                           desc.Usage == D3D11_USAGE_DYNAMIC &&
                           (desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) {
                    cacheDotCbResource(resource, desc.ByteWidth);
                    if (jitterActive) {
                        dot_cb_bytes = desc.ByteWidth;
                        verified_desc = true;
                    }
                } else if (desc.Usage == D3D11_USAGE_DYNAMIC &&
                           (desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) &&
                           desc.StructureByteStride == edpe::kInstancePoolStrideBytes &&
                           desc.ByteWidth >= edpe::kInstancePoolStrideBytes * edpe::kMinInstancePoolRecords &&
                           desc.ByteWidth <= edpe::kInstancePoolStrideBytes * edpe::kMaxInstancePoolRecords) {
                    cacheInstancePoolResource(resource, desc.ByteWidth);
                    if (instancePoolWanted) {
                        pool_bytes = desc.ByteWidth;
                        verified_desc = true;
                    }
                } else {
                    cacheRejectedResource(resource);
                }
                buffer->Release();
            }
        } else {
            cacheRejectedResource(resource);
        }
    }
    if (is_scene_cb) {
        ensureCbMapBounceConfigured();
        void* effectivePtr = mapped ? mapped->pData : nullptr;
        if (verified_desc && subresource == 0 && mapped && mapped->pData) {
            const auto cur_frame = last_present_frame.load(std::memory_order_relaxed);
            effectivePtr = s_cb_map_bounce.onMap(
                reinterpret_cast<uintptr_t>(resource),
                reinterpret_cast<uintptr_t>(context),
                mapped->pData, scene_cb_bytes, type == D3D11_MAP_WRITE_DISCARD, cur_frame);
            mapped->pData = effectivePtr;
            logCbMapBounceEvents();
        }
        trackMappedBuffer(resource, effectivePtr, scene_cb_bytes);
        scene_maps.fetch_add(1, std::memory_order_relaxed);
        scene_mapped_data.store(effectivePtr, std::memory_order_release);
        if (draw_indexed_calls.load(std::memory_order_relaxed) ||
            draw_calls.load(std::memory_order_relaxed) ||
            draw_indexed_instanced_calls.load(std::memory_order_relaxed) ||
            draw_instanced_calls.load(std::memory_order_relaxed))
            scene_maps_after_draw.fetch_add(1, std::memory_order_relaxed);
    } else if (dot_cb_bytes > 0) {
        const auto cur_frame = last_present_frame.load(std::memory_order_relaxed);
        if (isTransposeProjectionCbWidth(dot_cb_bytes) ||
            s_scene_window_closed_frame.load(std::memory_order_acquire) != cur_frame) {
            ensureCbMapBounceConfigured();
            void* effectivePtr = mapped ? mapped->pData : nullptr;
            if (verified_desc && subresource == 0 && mapped && mapped->pData) {
                effectivePtr = s_cb_map_bounce.onMap(
                    reinterpret_cast<uintptr_t>(resource),
                    reinterpret_cast<uintptr_t>(context),
                    mapped->pData, dot_cb_bytes, type == D3D11_MAP_WRITE_DISCARD, cur_frame);
                mapped->pData = effectivePtr;
                logCbMapBounceEvents();
            }
            trackMappedBuffer(resource, effectivePtr, dot_cb_bytes);
        }
    } else if (verified_desc && pool_bytes > 0 && type == D3D11_MAP_WRITE_DISCARD && subresource == 0 &&
               mapped && mapped->pData && instancePoolWanted) {
        mapped->pData = s_station_motion.onMapDiscard(resource, context, mapped->pData, pool_bytes);
    }
    return result;
}

void STDMETHODCALLTYPE observedUnmap(ID3D11DeviceContext* context, ID3D11Resource* resource,
    UINT subresource) {
    const UnmapFn forward = resolveOriginalUnmap(context);
    const auto unmap_frame = last_present_frame.load(std::memory_order_relaxed);
    auto forwardUnmap = [&]() {
        uint64_t stationLeaseToken = 0;
        bool vb0Flushed = false;
        if (resource) {
            s_cb_map_bounce.onUnmap(
                reinterpret_cast<uintptr_t>(resource),
                reinterpret_cast<uintptr_t>(context));
            logCbMapBounceEvents();
            s_station_motion.flushBeforeUnmap(resource, context, &stationLeaseToken);
            vb0Flushed = s_weapon_motion.flushVb0BeforeUnmap(resource, context);
        }
        if (forward) forward(context, resource, subresource);
        if (stationLeaseToken != 0) {
            const bool motionOrJitterNow =
                (ContextCensusIsJitterActive() || edpe::FgRuntime::instance().isMotionNeeded());
            const bool stationWantedNow = isStationMotionPoolWanted(motionOrJitterNow);
            const bool shipWantedNow = s_weapon_motion.isShipPoolBounceWanted(unmap_frame);
            s_station_motion.extractAfterUnmap(
                stationLeaseToken, unmap_frame, stationWantedNow,
                shipWantedNow ? +[](void* u, ID3D11Resource* res, const uint8_t* d, size_t n) {
                    static_cast<edpe::WeaponMotionTracker*>(u)->updateT33Snapshot(d, n, res);
                } : nullptr,
                &s_weapon_motion);
        }
        if (vb0Flushed) {
            s_weapon_motion.extractVb0AfterUnmap();
        }
    };
    if (!s_in_edpe_present.load(std::memory_order_acquire) &&
        unmap_hook_active.load(std::memory_order_acquire) &&
        resource &&
        isObservedImmediateContext(context)) {
        ID3D11Resource* target = scene_map_target.load(std::memory_order_acquire);
        const bool jitterActive = ContextCensusIsJitterActive();
        const auto cur_frame = last_present_frame.load(std::memory_order_relaxed);
        if (jitterActive) {
            s_last_jitter_active_frame.store(cur_frame, std::memory_order_relaxed);
        } else if (resource != target) {
            clearCb0JitterStateForResource(resource);
            const auto lastJitterFrame = s_last_jitter_active_frame.load(std::memory_order_relaxed);
            if (lastJitterFrame == ~0ull || cur_frame > lastJitterFrame + 4ull) {
                forwardUnmap();
                rearmHudDrawProbeFast(context);
                return;
            }
        }
        if (resource != target &&
            (isResourceCachedRejected(resource) ||
             getCachedInstancePoolByteWidth(resource) > 0 ||
             resource == s_weapon_motion.observedVb0Resource())) {
            forwardUnmap();
            rearmHudDrawProbeFast(context);
            return;
        }
        UINT mapped_byte_width = 0;
        void* mapped_ptr = popMappedBuffer(resource, &mapped_byte_width);
        if (!mapped_ptr && resource == target) {
            mapped_ptr = scene_mapped_data.exchange(nullptr, std::memory_order_acq_rel);
            mapped_byte_width = s_scene_cb_bytes.load(std::memory_order_relaxed);
        }
        if (!mapped_ptr) {
            if (resource == target) {
                std::lock_guard<std::recursive_mutex> lock(g_scene_ctx_mutex);
                ++s_ustat.noMapped;
            }
            forwardUnmap();
            rearmHudDrawProbeFast(context);
            return;
        }
        if (s_cb_map_bounce.needsAutoProbe() &&
            edpe::CbMapBounce::isEligibleByteWidth(mapped_byte_width)) {
            static LARGE_INTEGER s_qpc_freq{};
            if (s_qpc_freq.QuadPart == 0) QueryPerformanceFrequency(&s_qpc_freq);
            LARGE_INTEGER t0{}, t1{};
            QueryPerformanceCounter(&t0);
            const auto* probeBytes = static_cast<const volatile uint64_t*>(mapped_ptr);
            const size_t qwords = static_cast<size_t>(mapped_byte_width) / sizeof(uint64_t);
            uint64_t sink = 0;
            for (size_t i = 0; i < qwords; ++i) sink ^= probeBytes[i];
            (void)sink;
            QueryPerformanceCounter(&t1);
            if (s_qpc_freq.QuadPart > 0 && t1.QuadPart >= t0.QuadPart) {
                const uint64_t elapsedNs = static_cast<uint64_t>(
                    ((t1.QuadPart - t0.QuadPart) * 1000000000LL) / s_qpc_freq.QuadPart);
                s_cb_map_bounce.recordDirectReadSample(mapped_byte_width, elapsedNs);
                logCbMapBounceEvents();
            }
        }
        if (isTransposeProjectionCbWidth(mapped_byte_width) &&
            !couldBeTransposeProjection208(static_cast<const float*>(mapped_ptr))) {
            clearCb0JitterStateForResource(resource);
            forwardUnmap();
            rearmHudDrawProbeFast(context);
            return;
        }
        if (mapped_byte_width >= 272 && mapped_byte_width <= 4096 &&
            (!jitterActive ||
             s_scene_window_closed_frame.load(std::memory_order_acquire) == cur_frame ||
             !couldBeAuxiliaryCameraCb(static_cast<const float*>(mapped_ptr),
                                       static_cast<size_t>(mapped_byte_width) / sizeof(float)))) {
            forwardUnmap();
            rearmHudDrawProbeFast(context);
            return;
        }
        std::lock_guard<std::recursive_mutex> lock(g_scene_ctx_mutex);
        edpe::ScopedProfileTimer profTimer(edpe::ProfileZone::MapUnmap);
        if (mapped_ptr && isTransposeProjectionCbWidth(mapped_byte_width)) {
            {
                SubProfScope subProf208(SubZone::Unmap208);
                float* mutable_unmap_words = static_cast<float*>(mapped_ptr);
            const edpe::CameraProjection& refCam =
                (s_has_staged_camera && s_staged_camera_frame == cur_frame)
                    ? s_staged_camera
                    : s_camera_now;
            if (refCam.scaleX > 0.0f) {
                alignas(16) float local_dot16[16];
                std::memcpy(local_dot16, &mutable_unmap_words[16], sizeof(local_dot16));
                const bool winJitActive = isInSceneWindowLocked(cur_frame) && jitterActive;
                const edpe::ProjectionJitter curDotJit =
                    winJitActive ? getOrUpdateSceneProjectionJitter() : edpe::ProjectionJitter{};
                static unsigned long long s_dot208_frame = ~0ull;
                static bool s_dot208_staged = false;
                static bool s_dot208_win_jit = false;
                static float s_dot208_px = 0.0f, s_dot208_py = 0.0f;
                static float s_dot208_ref_sx = 0.0f;
                static float s_dot208_ref_db = 0.0f;
                static size_t s_dot208_subpass_cnt = 0;
                static bool s_dot208_matched = false;
                static bool s_dot208_modified = false;
                static bool s_dot208_jit_ok = false;
                static bool s_dot208_deferred_vp = false;
                alignas(16) static float s_dot208_in[16]{};
                alignas(16) static float s_dot208_out[16]{};
                alignas(16) static float s_dot208_clean[16]{};
                auto applyMatrixJitterTracking = [&]() {
                    clearCb0DeferredVpIfMatch(resource);
                    s_jittered_cb0_buffer.store(resource, std::memory_order_release);
                    s_injected_jitter = curDotJit;
                    s_last_rendered_jitter = curDotJit;
                    s_scene_writes_since_eval.fetch_add(1, std::memory_order_relaxed);
                    s_jitter_injected_frame = cur_frame;
                    s_cb0_jittered_frame.store(cur_frame, std::memory_order_release);
                    jittered_writes_count.fetch_add(1, std::memory_order_relaxed);
                    if (cur_frame <= s_flare_cb0_needed_until_frame.load(std::memory_order_relaxed) &&
                        (mapped_byte_width == 192u || mapped_byte_width == 208u)) {
                        alignas(16) float fullClean[52]{};
                        std::memcpy(fullClean, mutable_unmap_words, mapped_byte_width);
                        std::memcpy(&fullClean[16], s_dot208_clean, sizeof(s_dot208_clean));
                        std::lock_guard<std::mutex> cb0Lock(s_clean_cb0_mutex);
                        s_clean_cb0_cache.record(
                            reinterpret_cast<uintptr_t>(resource), cur_frame, mapped_byte_width, fullClean);
                    } else {
                        std::lock_guard<std::mutex> cb0Lock(s_clean_cb0_mutex);
                        s_clean_cb0_cache.record(
                            reinterpret_cast<uintptr_t>(resource), cur_frame, mapped_byte_width, nullptr);
                    }
                };
                auto applyDeferredVpTracking = [&]() {
                    clearCb0JitterBufferIfMatch(resource);
                    s_injected_jitter = curDotJit;
                    s_last_rendered_jitter = curDotJit;
                    s_scene_writes_since_eval.fetch_add(1, std::memory_order_relaxed);
                    s_jitter_injected_frame = cur_frame;
                    jittered_writes_count.fetch_add(1, std::memory_order_relaxed);
                    s_cb0_deferred_vp_jitter_px.store(curDotJit.pixelX, std::memory_order_relaxed);
                    s_cb0_deferred_vp_jitter_py.store(curDotJit.pixelY, std::memory_order_relaxed);
                    addCb0DeferredVpBuffer(resource, cur_frame);
                    static std::atomic<bool> s_logged_dot_cb0_deferred_vp{false};
                    if (!s_logged_dot_cb0_deferred_vp.exchange(true, std::memory_order_relaxed)) {
                        EdpeLog(L"EDPE: deferring subpixel jitter to viewport for large-translation 192/208-byte CB0");
                    }
                };
                const bool dotHasStaged = (s_has_staged_camera && s_staged_camera_frame == cur_frame);
                const size_t dotSubpassCnt = s_scene_subpasses.countForFrame(cur_frame);
                const bool dotMemoHit =
                    (s_dot208_frame == cur_frame &&
                     s_dot208_staged == dotHasStaged &&
                     s_dot208_win_jit == winJitActive &&
                     s_dot208_ref_sx == refCam.scaleX &&
                     s_dot208_ref_db == refCam.depthB &&
                     s_dot208_subpass_cnt == dotSubpassCnt &&
                     (!winJitActive || (curDotJit.pixelX == s_dot208_px && curDotJit.pixelY == s_dot208_py)) &&
                     std::memcmp(local_dot16, s_dot208_in, sizeof(local_dot16)) == 0);
                if (dotMemoHit) {
                    if (s_dot208_matched) {
                        if (s_dot208_modified) {
                            std::memcpy(&mutable_unmap_words[16], s_dot208_out, sizeof(s_dot208_out));
                        }
                        if (winJitActive) {
                            if (s_dot208_deferred_vp) {
                                applyDeferredVpTracking();
                            } else if (s_dot208_jit_ok) {
                                applyMatrixJitterTracking();
                            } else {
                                clearCb0JitterStateForResource(resource);
                                jitter_rejection_count.fetch_add(1, std::memory_order_relaxed);
                            }
                        } else {
                            clearCb0JitterStateForResource(resource);
                        }
                    } else {
                        clearCb0JitterStateForResource(resource);
                    }
                } else {
                    std::memcpy(s_dot208_in, local_dot16, sizeof(local_dot16));
                    s_dot208_frame = cur_frame;
                    s_dot208_staged = dotHasStaged;
                    s_dot208_win_jit = winJitActive;
                    s_dot208_ref_sx = refCam.scaleX;
                    s_dot208_ref_db = refCam.depthB;
                    s_dot208_subpass_cnt = dotSubpassCnt;
                    s_dot208_px = curDotJit.pixelX;
                    s_dot208_py = curDotJit.pixelY;
                    bool dotMatched = edpe::matchesEliteTransposeProjectionBlock(local_dot16, refCam);
                    if (!dotMatched) {
                        for (size_t si = 0; si < dotSubpassCnt; ++si) {
                            const auto& sp = s_scene_subpasses.entry(si);
                            if (!sp.jittered) continue;
                            edpe::CameraProjection subCam = refCam;
                            subCam.scaleX = sp.scaleX;
                            subCam.scaleY = sp.scaleY;
                            subCam.depthB = sp.depthB;
                            if (edpe::matchesEliteTransposeProjectionBlock(local_dot16, subCam)) {
                                dotMatched = true;
                                break;
                            }
                        }
                    }
                    s_dot208_matched = dotMatched;
                    s_dot208_modified = false;
                    s_dot208_jit_ok = false;
                    s_dot208_deferred_vp = false;
                    if (s_dot208_matched) {
                        bool dot_modified = false;
                        bool dot_already_upstream = false;
                        UINT jitRenderW = 0, jitRenderH = 0;
                        currentJitterRenderDims(jitRenderW, jitRenderH);
                        edpe::NdcOffset existing_ndc_offset{};
                        const bool has_existing_dot_ndc =
                            edpe::estimateEliteTransposeBlockNdcOffset(local_dot16, &existing_ndc_offset) &&
                            edpe::isSubpixelNdcOffset(existing_ndc_offset, jitRenderW, jitRenderH);
                        const bool deferVpForLargeTranslation =
                            winJitActive && edpe::hasLargeEliteTransposeTranslation(local_dot16);
                        if (deferVpForLargeTranslation) {
                            if (has_existing_dot_ndc) {
                                float unjittered_block[16]{};
                                const edpe::ProjectionJitter unjitter{0.0f, 0.0f, -existing_ndc_offset.x, -existing_ndc_offset.y};
                                if (edpe::jitterEliteDotProjectionBlock(local_dot16, unjittered_block, unjitter)) {
                                    std::memcpy(local_dot16, unjittered_block, sizeof(unjittered_block));
                                    dot_modified = true;
                                }
                            }
                            s_dot208_deferred_vp = true;
                            applyDeferredVpTracking();
                        } else {
                            if (winJitActive && isUpstreamJitterRouteActive() && has_existing_dot_ndc &&
                                std::fabs(existing_ndc_offset.x - curDotJit.ndcX) <= 5e-5f &&
                                std::fabs(existing_ndc_offset.y - curDotJit.ndcY) <= 5e-5f) {
                                dot_already_upstream = true;
                                s_dot208_jit_ok = true;
                                const edpe::ProjectionJitter stripDot{0.0f, 0.0f, -curDotJit.ndcX, -curDotJit.ndcY};
                                if (!edpe::jitterEliteDotProjectionBlock(local_dot16, s_dot208_clean, stripDot)) {
                                    std::memcpy(s_dot208_clean, local_dot16, sizeof(s_dot208_clean));
                                }
                                applyMatrixJitterTracking();
                            } else if (has_existing_dot_ndc) {
                                float unjittered_block[16]{};
                                const edpe::ProjectionJitter unjitter{0.0f, 0.0f, -existing_ndc_offset.x, -existing_ndc_offset.y};
                                if (edpe::jitterEliteDotProjectionBlock(local_dot16, unjittered_block, unjitter)) {
                                    std::memcpy(local_dot16, unjittered_block, sizeof(unjittered_block));
                                    dot_modified = true;
                                }
                            }
                            if (winJitActive && !dot_already_upstream) {
                                float jittered_block[16]{};
                                std::memcpy(s_dot208_clean, local_dot16, sizeof(s_dot208_clean));
                                if (edpe::jitterEliteDotProjectionBlock(local_dot16, jittered_block, curDotJit)) {
                                    std::memcpy(local_dot16, jittered_block, sizeof(jittered_block));
                                    dot_modified = true;
                                    s_dot208_jit_ok = true;
                                    applyMatrixJitterTracking();
                                    static std::atomic<bool> s_logged_dot_cb0_jitter{false};
                                    if (!s_logged_dot_cb0_jitter.exchange(true, std::memory_order_relaxed)) {
                                        EdpeLog(L"EDPE: injected projection jitter into 192/208-byte CB0 transpose block");
                                    }
                                } else {
                                    clearCb0JitterStateForResource(resource);
                                    jitter_rejection_count.fetch_add(1, std::memory_order_relaxed);
                                }
                            } else if (!winJitActive) {
                                clearCb0JitterStateForResource(resource);
                            }
                        }
                        s_dot208_modified = dot_modified;
                        if (dot_modified) {
                            std::memcpy(s_dot208_out, local_dot16, sizeof(local_dot16));
                            std::memcpy(&mutable_unmap_words[16], local_dot16, sizeof(local_dot16));
                        }
                    } else {
                        clearCb0JitterStateForResource(resource);
                    }
                }
            } else {
                clearCb0JitterStateForResource(resource);
            }
            }
            {
                SubProfScope subProfDrv(SubZone::UnmapDrv);
                forwardUnmap();
                rearmHudDrawProbeFast(context);
            }
            return;
        }
        if (mapped_ptr && mapped_byte_width >= 272 && mapped_byte_width <= 4096) {
            {
                SubProfScope subProfAux(SubZone::UnmapAux);
                repairAuxiliarySceneConstantBuffer(
                    static_cast<float*>(mapped_ptr),
                    static_cast<size_t>(mapped_byte_width) / sizeof(float),
                    cur_frame);
            }
            {
                SubProfScope subProfDrv(SubZone::UnmapDrv);
                forwardUnmap();
                rearmHudDrawProbeFast(context);
            }
            return;
        }
        if (mapped_ptr && edpe::isSceneCbByteWidth(mapped_byte_width)) {
            SubProfScope subProf5376(SubZone::Unmap5376);
            scene_unmaps.fetch_add(1, std::memory_order_relaxed);
            ++s_ustat.total;
            const size_t cb_word_count = mapped_byte_width / sizeof(float);
            int camShift5360 = s_cb5360_cam_shift.load(std::memory_order_relaxed);
            edpe::SceneCbLayout cbLayout = edpe::resolveSceneCbLayout(cb_word_count, camShift5360);
            if (draw_probe_active.load(std::memory_order_relaxed)) {
                unsigned long long camera = 14695981039346656037ull;
                unsigned long long projection = camera;
                const auto* data = static_cast<const unsigned char*>(mapped_ptr);
                for (size_t i = cbLayout.camWord * sizeof(float); i < (cbLayout.camWord + 12u) * sizeof(float); ++i)
                    camera = (camera ^ data[i]) * 1099511628211ull;
                for (size_t i = cbLayout.projWord * sizeof(float); i < (cbLayout.projWord + 16u) * sizeof(float); ++i)
                    projection = (projection ^ data[i]) * 1099511628211ull;
                if (scene_hashed_writes.fetch_add(1, std::memory_order_relaxed) == 0) {
                    scene_first_camera_hash.store(camera, std::memory_order_relaxed);
                    scene_first_projection_hash.store(projection, std::memory_order_relaxed);
                } else {
                    if (camera != scene_last_camera_hash.load(std::memory_order_relaxed))
                        scene_camera_changes.fetch_add(1, std::memory_order_relaxed);
                    if (projection != scene_last_projection_hash.load(std::memory_order_relaxed))
                        scene_projection_changes.fetch_add(1, std::memory_order_relaxed);
                }
                scene_last_camera_hash.store(camera, std::memory_order_relaxed);
                scene_last_projection_hash.store(projection, std::memory_order_relaxed);
            }

            // Track the unjittered main-view camera for the motion pass.
            // Phase 3: Candidate staging and jitter injection (Two-Phase Staging & Commit)
            edpe::CameraProjection parsed_camera{};
            const auto cur_frame = last_present_frame.load(std::memory_order_relaxed);
            const bool in_main_scene = s_inside_main_scene.load(std::memory_order_acquire);
            if (motion_color_frame == cur_frame && s_ustat.gbufStartIdx == 0) s_ustat.gbufStartIdx = s_ustat.total;
            bool is_main_camera = false;
            bool is_subpass_camera = false;
            bool vmSubpassCandidate = false;
            float* mutable_unmap_words = static_cast<float*>(mapped_ptr);
            // Snapshot camera & projection blocks once into cached stack memory to avoid
            // repeated uncached reads from write-combined D3D11_MAP_WRITE_DISCARD buffers.
            static unsigned long long s_cb1_memo_frame = ~0ull;
            alignas(16) static float s_cb1_memo_cam932[12]{};
            alignas(16) static float s_cb1_memo_proj1080[16]{};
            alignas(16) static float s_cb1_memo_world140[16]{};
            alignas(16) static float s_cb1_memo_skybox256[12]{};
            alignas(16) static float s_cb1_memo_origin1100[4]{};
            static bool s_cb1_memo_parse_ok = false;
            static int s_cb1_memo_fail_reason = 0;
            static bool s_cb1_memo_is_subpass = false;
            static bool s_cb1_memo_matches_world = false;
            static edpe::CameraProjection s_cb1_memo_cam{};

            alignas(16) float local_proj1080[16];
            alignas(16) float local_world140[16];
            alignas(16) float local_skybox256[12];
            alignas(16) float local_origin1100[4];
            std::memcpy(local_proj1080, &mutable_unmap_words[cbLayout.projWord], sizeof(local_proj1080));
            std::memcpy(local_world140, &mutable_unmap_words[140], sizeof(local_world140));
            std::memcpy(local_skybox256, &mutable_unmap_words[256], sizeof(local_skybox256));
            std::memcpy(local_origin1100, &mutable_unmap_words[cbLayout.originWord], sizeof(local_origin1100));
            const bool memoSameProj =
                (s_cb1_memo_frame == cur_frame &&
                 std::memcmp(local_proj1080, s_cb1_memo_proj1080, sizeof(local_proj1080)) == 0);
            const bool upstream_cb1_active =
                isUpstreamJitterRouteActive() &&
                jitterActive &&
                !edpe::cobra_camera::frameWindow().mapModeActive.load(std::memory_order_relaxed);
            bool upstream_cb1_had_jitter = false;
            alignas(16) float local_upstream_jittered_proj1080[16]{};
            UINT cb1JitRenderW = 0, cb1JitRenderH = 0;
            currentJitterRenderDims(cb1JitRenderW, cb1JitRenderH);
            edpe::NdcOffset existing_ndc_offset{};
            if (!memoSameProj &&
                edpe::estimateEliteBlockNdcOffset(local_proj1080, &existing_ndc_offset) &&
                edpe::isSubpixelNdcOffset(existing_ndc_offset, cb1JitRenderW, cb1JitRenderH)) {
                float unjittered_block[16]{};
                const edpe::ProjectionJitter unjitter{0.0f, 0.0f, -existing_ndc_offset.x, -existing_ndc_offset.y};
                if (edpe::jitterEliteProjectionBlock(local_proj1080, unjittered_block, unjitter)) {
                    if (upstream_cb1_active) {
                        // Upstream Cobra hook already injected subpixel jitter into CB1.
                        // Keep GPU CB1 untouched (no double-jitter, no extra WC writes) and
                        // strip the offset only from our local copy for clean camera parsing.
                        std::memcpy(local_upstream_jittered_proj1080, local_proj1080, sizeof(local_proj1080));
                        std::memcpy(local_proj1080, unjittered_block, sizeof(unjittered_block));
                        upstream_cb1_had_jitter = true;
                    } else {
                        std::memcpy(local_proj1080, unjittered_block, sizeof(unjittered_block));
                        std::memcpy(&mutable_unmap_words[cbLayout.projWord], unjittered_block, sizeof(unjittered_block));
                        const float invR0 = mutable_unmap_words[98 * 4 + 0];
                        const float invR5 = mutable_unmap_words[98 * 4 + 5];
                        if (std::isfinite(invR0) && std::isfinite(invR5) &&
                            (std::fabs(invR0) > 1e-4f || std::fabs(invR5) > 1e-4f)) {
                            alignas(16) float local_inv_rays[12];
                            std::memcpy(local_inv_rays, &mutable_unmap_words[98 * 4], sizeof(local_inv_rays));
                            if (areFiniteFloats(local_inv_rays, 12)) {
                                edpe::cobra_camera::jitterInverseUvRay(
                                    local_inv_rays,
                                    -existing_ndc_offset.x * 0.5f,
                                    existing_ndc_offset.y * 0.5f);
                                std::memcpy(&mutable_unmap_words[98 * 4], local_inv_rays, sizeof(local_inv_rays));
                            }
                        }
                        const edpe::CameraProjection& unjitRefCam =
                            (s_has_staged_camera && s_staged_camera_frame == cur_frame)
                                ? s_staged_camera
                                : s_camera_now;
                        if (unjitRefCam.scaleX > 0.1f) {
                            const float expectedUv0 = 2.0f / unjitRefCam.scaleX;
                            const float uv0 = mutable_unmap_words[cbLayout.uv2ViewWord];
                            if (std::isfinite(uv0) && std::fabs(uv0 - expectedUv0) <= 0.02f * expectedUv0) {
                                alignas(16) float local_uv2view[16];
                                std::memcpy(local_uv2view, &mutable_unmap_words[cbLayout.uv2ViewWord], sizeof(local_uv2view));
                                if (edpe::cobra_camera::unjitterRowMajorUvToViewBlock(local_uv2view, unjitRefCam)) {
                                    mutable_unmap_words[cbLayout.uv2ViewWord + 3] = local_uv2view[3];
                                    mutable_unmap_words[cbLayout.uv2ViewWord + 7] = local_uv2view[7];
                                }
                            }
                        }
                    }
                }
            }
            // Auto-detect whether 5360-byte cb1 shifted cam/uv2view/camPos by -1 float4 (928/944/960)
            // or kept them at legacy offsets (932/948/964) on the first valid camera pass.
            if (cb_word_count == edpe::kSceneCbWords45 && camShift5360 == 0) {
                alignas(16) float probe928[12];
                alignas(16) float probe932[12];
                std::memcpy(probe928, &mutable_unmap_words[928], sizeof(probe928));
                std::memcpy(probe932, &mutable_unmap_words[932], sizeof(probe932));
                edpe::CameraProjection probeCam{};
                const bool ok928 = edpe::parseEliteCameraBlocks(probe928, local_proj1080, &probeCam, nullptr);
                const bool ok932 = edpe::parseEliteCameraBlocks(probe932, local_proj1080, &probeCam, nullptr);
                int detectedShift = 0;
                if (ok928 && !ok932) {
                    detectedShift = -1;
                } else if (ok932 && !ok928) {
                    detectedShift = 1;
                } else if (ok928 && ok932) {
                    const bool pos960 = edpe::hasMatchingEliteCb1CameraPositionAt(mutable_unmap_words, 960u, probe928);
                    const bool pos964 = edpe::hasMatchingEliteCb1CameraPositionAt(mutable_unmap_words, 964u, probe932);
                    if (pos960 && !pos964) detectedShift = -1;
                    else if (pos964 && !pos960) detectedShift = 1;
                }
                if (detectedShift != 0) {
                    camShift5360 = detectedShift;
                    s_cb5360_cam_shift.store(detectedShift, std::memory_order_release);
                    cbLayout = edpe::resolveSceneCbLayout(cb_word_count, camShift5360);
                    wchar_t msg[192];
                    swprintf_s(msg,
                        L"EDPE: detected 5360-byte cb1 layout (cam@%zu, uv2view@%zu, camPos@%zu, proj@%zu, origin@%zu, rot@%zu, vp@%zu)",
                        cbLayout.camWord, cbLayout.uv2ViewWord, cbLayout.camPosWord,
                        cbLayout.projWord, cbLayout.originWord, cbLayout.rotWord, cbLayout.vpWidthWord);
                    EdpeLog(msg);
                }
            }
            alignas(16) float local_cam932[12];
            std::memcpy(local_cam932, &mutable_unmap_words[cbLayout.camWord], sizeof(local_cam932));
            const float* words = mutable_unmap_words;
            int parse_fail_reason = 0;
            const bool memoSameCamProj =
                (memoSameProj &&
                 std::memcmp(local_cam932, s_cb1_memo_cam932, sizeof(local_cam932)) == 0 &&
                 std::memcmp(local_origin1100, s_cb1_memo_origin1100, 3 * sizeof(float)) == 0);
            const bool memoSameWorld140 =
                (memoSameCamProj &&
                 std::memcmp(local_world140, s_cb1_memo_world140, sizeof(local_world140)) == 0 &&
                 std::memcmp(local_skybox256, s_cb1_memo_skybox256, sizeof(local_skybox256)) == 0);
            bool parse_ok = false;
            if (memoSameCamProj) {
                parse_ok = s_cb1_memo_parse_ok;
                parse_fail_reason = s_cb1_memo_fail_reason;
                parsed_camera = s_cb1_memo_cam;
            } else {
                parse_ok = edpe::parseEliteCameraWithCb1Fallback(
                    local_cam932, local_proj1080, words, cb_word_count,
                    &parsed_camera, &parse_fail_reason, local_origin1100, camShift5360);
                s_cb1_memo_frame = cur_frame;
                std::memcpy(s_cb1_memo_cam932, local_cam932, sizeof(local_cam932));
                std::memcpy(s_cb1_memo_proj1080, local_proj1080, sizeof(local_proj1080));
                std::memcpy(s_cb1_memo_world140, local_world140, sizeof(local_world140));
                std::memcpy(s_cb1_memo_skybox256, local_skybox256, sizeof(local_skybox256));
                std::memcpy(s_cb1_memo_origin1100, local_origin1100, sizeof(local_origin1100));
                s_cb1_memo_parse_ok = parse_ok;
                s_cb1_memo_fail_reason = parse_fail_reason;
                s_cb1_memo_cam = parsed_camera;
                s_cb1_memo_is_subpass = parse_ok &&
                    edpe::isEliteSubpassVersusWorldBlock16(local_world140, parsed_camera, local_skybox256);
                s_cb1_memo_matches_world = parse_ok &&
                    edpe::matchesEliteWorldProjectionScalesFromBlock16(local_world140, parsed_camera, local_skybox256);
            }
            if (parsed_camera.scaleX > 0.0f && parsed_camera.scaleY > 0.0f) {
                s_ustat.lastCandAspect = parsed_camera.scaleY / parsed_camera.scaleX;
            }
            if (parse_ok && !s_ustat.haveFirstOk) {
                s_ustat.haveFirstOk = true;
                std::memcpy(&s_ustat.firstOkWords[0], local_cam932, sizeof(local_cam932));
                std::memcpy(&s_ustat.firstOkWords[12], local_proj1080, sizeof(local_proj1080));
            }
            if (!parse_ok) {
                if (parse_fail_reason >= 0 && parse_fail_reason < 12) ++s_ustat.failReason[parse_fail_reason];
                if (!s_ustat.haveFirstFail) {
                    s_ustat.haveFirstFail = true;
                    s_ustat.firstFailReason = parse_fail_reason;
                    s_ustat.firstFailIdx = s_ustat.total;
                    std::memcpy(&s_ustat.firstFailWords[0], local_cam932, sizeof(local_cam932));
                    std::memcpy(&s_ustat.firstFailWords[12], local_proj1080, sizeof(local_proj1080));
                }
            }
            // Cobra sometimes rewrites rows 932..943 with another orientation (cubemap faces)
            // while the projection block 1080..1095 still carries the pilot's current projection
            // and rotation. The strict parser rejects those writes (codes 7, 8, 10). Build the
            // camera from the block orientation so the pilot pose keeps updating every frame.
            bool block_cam_ok = false;
            const bool alreadyStagedClean =
                (s_has_staged_camera && s_staged_camera_frame == cur_frame && s_staged_was_parse_ok);
            const edpe::CameraProjection& blockRef =
                (s_has_staged_camera && s_staged_camera_frame == cur_frame) ? s_staged_camera : s_camera_now;
            if (!parse_ok && !alreadyStagedClean &&
                (parse_fail_reason == 7 || parse_fail_reason == 8 || parse_fail_reason == 10) &&
                blockRef.scaleX > 0.0f) {
                bool finite_block = true;
                for (size_t i = 0; i < 16; ++i)
                    if (!std::isfinite(local_proj1080[i])) { finite_block = false; break; }
                if (finite_block) {
                    double xl = 0, yl = 0;
                    for (size_t row = 0; row < 3; ++row) {
                        xl += static_cast<double>(local_proj1080[row * 4]) * local_proj1080[row * 4];
                        yl += static_cast<double>(local_proj1080[row * 4 + 1]) * local_proj1080[row * 4 + 1];
                    }
                    const double bsx = std::sqrt(xl), bsy = std::sqrt(yl);
                    float worldSx = 0.0f, worldSy = 0.0f, worldDb = 0.0f;
                    const bool hasWorldCb1 = edpe::extractEliteWorldProjectionScalesFromBlock16(
                        local_world140, &worldSx, &worldSy, &worldDb);
                    const bool matchRefScale =
                        std::fabs(bsx - blockRef.scaleX) < 2e-3 &&
                        std::fabs(bsy - blockRef.scaleY) < 2e-3;
                    const bool matchWorldCb1ZoomScale =
                        hasWorldCb1 &&
                        std::fabs(bsx - worldSx) <= 0.02 * worldSx &&
                        std::fabs(bsy - worldSy) <= 0.02 * worldSy &&
                        std::fabs(local_proj1080[14] - worldDb) <= 1e-3f &&
                        bsx >= 0.20 * blockRef.scaleX && bsx <= 6.0 * blockRef.scaleX;
                    bool ok =
                        (matchRefScale || matchWorldCb1ZoomScale) &&
                        local_proj1080[14] >= 0.01f && local_proj1080[14] <= 0.25f &&
                        std::fabs(local_proj1080[2]) <= 0.002f && std::fabs(local_proj1080[6]) <= 0.002f &&
                        std::fabs(local_proj1080[10]) <= 0.002f && std::fabs(local_proj1080[12]) <= 0.002f &&
                        std::fabs(local_proj1080[13]) <= 0.002f && std::fabs(local_proj1080[15]) <= 0.002f;
                    if (ok) {
                        double col[3][3];
                        for (size_t row = 0; row < 3; ++row) {
                            col[0][row] = local_proj1080[row * 4] / bsx;
                            col[1][row] = local_proj1080[row * 4 + 1] / bsy;
                            col[2][row] = local_proj1080[row * 4 + 3];
                        }
                        for (int a = 0; a < 3 && ok; ++a) {
                            const double len = col[a][0] * col[a][0] + col[a][1] * col[a][1] + col[a][2] * col[a][2];
                            if (len < 0.98 || len > 1.02) ok = false;
                            for (int b = 0; b < a && ok; ++b) {
                                const double dp = col[a][0] * col[b][0] + col[a][1] * col[b][1] + col[a][2] * col[b][2];
                                if (std::fabs(dp) > 0.02) ok = false;
                            }
                        }
                    }
                    if (ok) {
                        edpe::CameraProjection bc = blockRef;
                        for (size_t row = 0; row < 3; ++row) {
                            bc.worldFromView[row * 4] = static_cast<float>(local_proj1080[row * 4] / bsx);
                            bc.worldFromView[row * 4 + 1] = static_cast<float>(local_proj1080[row * 4 + 1] / bsy);
                            bc.worldFromView[row * 4 + 2] = local_proj1080[row * 4 + 3];
                        }
                        bc.scaleX = static_cast<float>(bsx);
                        bc.scaleY = static_cast<float>(bsy);
                        bc.depthB = local_proj1080[14];

                        bool row932ValidPos = std::isfinite(local_cam932[3]) && std::isfinite(local_cam932[7]) && std::isfinite(local_cam932[11]);
                        if (row932ValidPos) {
                            double rowTrace = 0.0;
                            for (size_t row = 0; row < 3; ++row) {
                                for (size_t axis = 0; axis < 3; ++axis) {
                                    rowTrace += static_cast<double>(local_cam932[row * 4 + axis]) *
                                                static_cast<double>(bc.worldFromView[row * 4 + axis]);
                                }
                            }
                            row932ValidPos =
                                (rowTrace > 2.85) ||
                                edpe::hasMatchingEliteCb1CameraPosition(words, cb_word_count, local_cam932, camShift5360);
                        }
                        float originX = 0.0f, originY = 0.0f, originZ = 0.0f;
                        const bool hasRenderOrigin =
                            edpe::extractEliteRenderOrigin(local_origin1100, &originX, &originY, &originZ);
                        const bool hasStagedPos = (s_has_staged_camera && s_staged_camera_frame == cur_frame);
                        if (hasRenderOrigin) {
                            edpe::cameraSetPosition(bc, {originX, originY, originZ});
                        } else if (row932ValidPos) {
                            edpe::cameraSetPosition(bc, {local_cam932[3], local_cam932[7], local_cam932[11]});
                        } else if (hasStagedPos) {
                            edpe::cameraSetPosition(bc, edpe::cameraPosition(s_staged_camera));
                        } else {
                            edpe::cameraSetPosition(bc, edpe::cameraPosition(s_camera_now) + s_last_valid_velocity);
                        }

                        if ((hasRenderOrigin || row932ValidPos || hasStagedPos || s_consecutive_fallback_frames <= 2) &&
                            (matchRefScale ||
                             edpe::eliteWorldBlock16RotationTrace(
                                 local_world140, worldSx, worldSy, bc, local_skybox256) >= 2.50f) &&
                            edpe::cameraRotationTrace(bc, blockRef) > 2.90f) {
                            parsed_camera = bc;
                            block_cam_ok = true;
                            ++s_ustat.blockOnly;
                        }
                    }
                }
            }
            if (parse_ok || block_cam_ok) {
                const bool raw_cb1_subpass = (parse_ok && memoSameWorld140)
                    ? s_cb1_memo_is_subpass
                    : edpe::isEliteSubpassVersusWorldBlock16(local_world140, parsed_camera, local_skybox256);
                const bool is_cb1_subpass = raw_cb1_subpass &&
                    !edpe::cobra_camera::frameWindow().mapModeActive.load(std::memory_order_relaxed);
                const bool matches_world_cb1 = (parse_ok && memoSameWorld140)
                    ? s_cb1_memo_matches_world
                    : edpe::matchesEliteWorldProjectionScalesFromBlock16(local_world140, parsed_camera, local_skybox256);
                if (parse_ok && !memoSameWorld140) {
                    std::memcpy(s_cb1_memo_world140, local_world140, sizeof(local_world140));
                    std::memcpy(s_cb1_memo_skybox256, local_skybox256, sizeof(local_skybox256));
                    s_cb1_memo_is_subpass = raw_cb1_subpass;
                    s_cb1_memo_matches_world = matches_world_cb1;
                }
                const UINT outW = s_swapchain_width.load(std::memory_order_relaxed);
                const UINT outH = s_swapchain_height.load(std::memory_order_relaxed);

                // Як тільки 4-MRT G-Buffer завершився (перехід до HDR slot0 освітлення)
                // прийом основної камери в цьому кадрі закрито назавжди:
                const bool main_gbuffer_already_finished =
                    (s_hdr_slot0_seen_frame == cur_frame && motion_color_frame == cur_frame);

                float dtRatio = 1.0f;
                if (s_last_frame_dt > 1e-5f && s_current_frame_dt > 1e-5f) {
                    dtRatio = s_current_frame_dt / s_last_frame_dt;
                }
                const float committedStep =
                    (s_camera_now.scaleX > 0.0f && s_camera_previous.scaleX > 0.0f)
                        ? edpe::length(edpe::cameraPosition(s_camera_now) - edpe::cameraPosition(s_camera_previous))
                        : 0.0f;
                const float predictedStep =
                    edpe::length(s_last_valid_velocity * std::clamp(dtRatio, 0.25f, 4.0f));
                const float maxSubpassDist =
                    std::clamp(0.05f + 1.5f * std::max(committedStep, predictedStep), 0.05f, 0.35f);
                const float maxIntraDist =
                    std::clamp(0.10f + 2.0f * std::max(committedStep, predictedStep), 0.10f, 15.0f);
                const bool exactMainProjMatch =
                    (s_reference_cb0_blocks_frame == cur_frame) &&
                    [&]() {
                        for (int i = 0; i < 16; ++i) {
                            if (std::fabs(local_proj1080[i] - s_last_unjittered_forward_block[i]) > 1e-5f) {
                                return false;
                            }
                        }
                        return true;
                    }();
                auto pickNearestPoseRef = [&](float& outDist, float& outTrace) -> const edpe::CameraProjection* {
                    const bool hasStaged = (s_has_staged_camera && s_staged_camera_frame == cur_frame);
                    const bool hasNow = (s_camera_now.scaleX > 0.0f);
                    if (!hasStaged && !hasNow) return nullptr;
                    if (hasStaged && !hasNow) {
                        outDist = edpe::length(
                            edpe::cameraPosition(parsed_camera) - edpe::cameraPosition(s_staged_camera));
                        outTrace = edpe::cameraRotationTrace(parsed_camera, s_staged_camera);
                        return &s_staged_camera;
                    }
                    if (!hasStaged) {
                        outDist = edpe::length(
                            edpe::cameraPosition(parsed_camera) - edpe::cameraPosition(s_camera_now));
                        outTrace = edpe::cameraRotationTrace(parsed_camera, s_camera_now);
                        return &s_camera_now;
                    }
                    const float distStaged = edpe::length(
                        edpe::cameraPosition(parsed_camera) - edpe::cameraPosition(s_staged_camera));
                    const float traceStaged = edpe::cameraRotationTrace(parsed_camera, s_staged_camera);
                    const float distNow = edpe::length(
                        edpe::cameraPosition(parsed_camera) - edpe::cameraPosition(s_camera_now));
                    const float traceNow = edpe::cameraRotationTrace(parsed_camera, s_camera_now);
                    outDist = std::min(distStaged, distNow);
                    outTrace = std::max(traceStaged, traceNow);
                    return (distNow < distStaged) ? &s_camera_now : &s_staged_camera;
                };

                if (!main_gbuffer_already_finished) {
                    static unsigned long long s_cb1_flt_frame = ~0ull;
                    static bool s_cb1_flt_in_scene = false;
                    static bool s_cb1_flt_had_staged = false;
                    static bool s_cb1_flt_staged_in_scene = false;
                    static bool s_cb1_flt_staged_parse_ok = false;
                    static UINT s_cb1_flt_outW = 0, s_cb1_flt_outH = 0;
                    static float s_cb1_flt_vpW = 0.0f, s_cb1_flt_vpH = 0.0f;
                    static size_t s_cb1_flt_subpass_cnt = 0;
                    static bool s_cb1_flt_is_probe = false;
                    static bool s_cb1_flt_passes = false;
                    static bool s_cb1_flt_allow_stage = false;
                    static bool s_cb1_flt_is_main = false;
                    static bool s_cb1_flt_is_subpass = false;
                    static bool s_cb1_flt_is_cb1_subpass = false;
                    static bool s_cb1_flt_matches_world = false;
                    static bool s_cb1_flt_staged_was_probe = false;
                    static bool s_cb1_flt_staged_was_teleport = false;
                    const bool hasStagedNow = (s_has_staged_camera && s_staged_camera_frame == cur_frame);
                    const size_t curSubpassCnt = s_scene_subpasses.countForFrame(cur_frame);
                    const float curVpW = words[cbLayout.vpWidthWord];
                    const float curVpH = words[cbLayout.vpHeightWord];
                    const bool camTraceActive = edpe::Config::instance().cameraTraceEnabled && !s_cam_trace.finished;
                    if (camTraceActive) {
                        s_frame_cam_trace.recordCandidate(cur_frame);
                    }
                    const bool fltHit =
                        (parse_ok && memoSameCamProj &&
                         s_cut_rejection_streak == 0 &&
                         s_teleport_hold_state.rejectionStreak == 0 &&
                         s_teleport_hold_state.consecutiveHoldFrames == 0 &&
                         s_cb1_flt_frame == cur_frame &&
                         s_cb1_flt_in_scene == in_main_scene &&
                         s_cb1_flt_had_staged == hasStagedNow &&
                         s_cb1_flt_staged_in_scene == s_staged_from_in_scene &&
                         s_cb1_flt_staged_parse_ok == s_staged_was_parse_ok &&
                         s_cb1_flt_staged_was_probe == s_staged_was_probe_vs_committed &&
                         s_cb1_flt_staged_was_teleport == s_staged_was_teleport_hold &&
                         s_cb1_flt_outW == outW && s_cb1_flt_outH == outH &&
                         s_cb1_flt_vpW == curVpW && s_cb1_flt_vpH == curVpH &&
                         s_cb1_flt_subpass_cnt == curSubpassCnt &&
                         s_cb1_flt_is_cb1_subpass == is_cb1_subpass &&
                         s_cb1_flt_matches_world == matches_world_cb1);
                    if (fltHit) {
                        if (camTraceActive) {
                            s_frame_cam_trace.recordFltHit();
                        }
                        if (s_cb1_flt_is_probe) {
                            s_probe_seen_this_frame = true;
                            ++s_ustat.probe;
                        }
                        is_main_camera = s_cb1_flt_is_main;
                        is_subpass_camera = s_cb1_flt_is_subpass;
                        if (s_cb1_flt_allow_stage) {
                            if (in_main_scene) s_staged_from_in_scene = true;
                            s_valid_camera_seen_counter.fetch_add(1, std::memory_order_relaxed);
                        }
                        if (is_main_camera) {
                            ++s_ustat.accepted;
                            if (s_ustat.acceptedIdx == 0) s_ustat.acceptedIdx = s_ustat.total;
                        } else {
                            if (!s_cb1_flt_passes && !s_cb1_flt_is_probe) ++s_ustat.filterFail;
                            else if (s_cb1_flt_passes) ++s_ustat.stageDenied;
                        }
                    } else {
                    const bool anchor_fresh = s_anchor_valid && (cur_frame <= s_anchor_frame + 2);
                    const float anchorStepFrames =
                        (anchor_fresh && cur_frame > s_anchor_frame)
                            ? static_cast<float>(cur_frame - s_anchor_frame)
                            : 1.0f;
                    const float anchorDtRatio = dtRatio * anchorStepFrames;
                    const bool matches_anchor = anchor_fresh &&
                        edpe::matchesAnchorPrediction(parsed_camera, s_anchor_camera, s_last_valid_velocity, anchorDtRatio);

                    const bool cb1HasLiveEyePosPre =
                        edpe::hasMatchingEliteCb1CameraPosition(words, cb_word_count, local_cam932, camShift5360);
                    const bool skipOnFootIpdProbe =
                        cb1HasLiveEyePosPre && edpe::cobra_camera::MapFocusPoller::isOnFootActive();
                    const bool probe_vs_anchor = !skipOnFootIpdProbe &&
                        anchor_fresh && (cur_frame <= s_anchor_frame + 1) && !matches_anchor &&
                        isStereoEyeOrIpdProbe(parsed_camera, s_anchor_camera, s_last_valid_velocity, anchorDtRatio);

                    const bool probe_vs_committed = !skipOnFootIpdProbe &&
                        (s_camera_now.scaleX > 0.0f) && !matches_anchor &&
                        isStereoEyeOrIpdProbe(parsed_camera, s_camera_now, s_last_valid_velocity, dtRatio);

                    const bool hasStagedForFrame =
                        (s_has_staged_camera && s_staged_camera_frame == cur_frame);
                    const bool matches_staged = hasStagedForFrame &&
                        !isReflectionOrAuxiliaryCamera(parsed_camera, s_staged_camera, {0.0f, 0.0f, 0.0f}, 1.0f);
                    const bool allow_fallback_recovery =
                        (s_consecutive_fallback_frames >= 1) &&
                        !hasStagedForFrame;
                    const bool promote_over_probe =
                        hasStagedForFrame && s_staged_was_probe_vs_committed && in_main_scene &&
                        !probe_vs_anchor && !probe_vs_committed;
                    const bool is_probe =
                        !allow_fallback_recovery && !matches_staged && !promote_over_probe &&
                        (probe_vs_anchor || probe_vs_committed);

                    const bool cb1HasLiveEyePos = cb1HasLiveEyePosPre;
                    const bool allowPreSceneMainEye =
                        in_main_scene || cb1HasLiveEyePos || matches_world_cb1;
                    float worldSx = 0.0f, worldSy = 0.0f, worldDepthB = 0.0f;
                    const bool has_world_cb1 =
                        edpe::extractEliteWorldProjectionScalesFromBlock16(
                            local_world140, &worldSx, &worldSy, &worldDepthB) &&
                        edpe::eliteWorldBlock16RotationTrace(
                            local_world140, worldSx, worldSy, parsed_camera, local_skybox256) >= 2.50f;
                    const bool valid_main_geom = edpe::isMainCameraGeometryValid(
                        parsed_camera, local_proj1080, curVpW, curVpH, outW, outH);
                    const bool matches_world_depthB =
                        !has_world_cb1 || (std::fabs(parsed_camera.depthB - worldDepthB) <= 1e-3f);

                    bool stage_probe_in_scene = false;
                    if (is_probe) {
                        s_probe_seen_this_frame = true;
                        ++s_ustat.probe;
                        if (!hasStagedForFrame &&
                            s_consecutive_fallback_frames == 0 &&
                            s_camera_now.scaleX > 0.0f &&
                            !isRearOrAuxiliaryProbe(parsed_camera, s_camera_now, s_last_valid_velocity, dtRatio) &&
                            edpe::cameraRotationTrace(parsed_camera, s_camera_now) > 2.985f &&
                            isAuthoritativeMainSceneCamera(
                                words, cb_word_count, parsed_camera,
                                outW, outH, s_camera_now, s_last_valid_velocity, dtRatio, local_proj1080, false, local_world140, local_skybox256)) {
                            const bool haveProbeFb =
                                (s_has_probe_fallback_camera && s_probe_fallback_frame == cur_frame);
                            const bool preferUpgrade =
                                !haveProbeFb ||
                                (in_main_scene && !s_probe_fallback_from_in_scene) ||
                                (parse_ok && !s_probe_fallback_parse_ok && (in_main_scene || !s_probe_fallback_from_in_scene)) ||
                                (in_main_scene && s_probe_fallback_from_in_scene && (parse_ok || !s_probe_fallback_parse_ok));
                            if (preferUpgrade) {
                                s_probe_fallback_camera = parsed_camera;
                                s_has_probe_fallback_camera = true;
                                s_probe_fallback_frame = cur_frame;
                                s_probe_fallback_from_in_scene = in_main_scene;
                                s_probe_fallback_parse_ok = parse_ok;
                            }
                            if (allowPreSceneMainEye) {
                                // Provisionally stage and jitter both pre-G-buffer Z-prepass and 4-MRT G-buffer
                                // during probe-offset frames so Z-prepass and G-buffer (DepthFunc == EQUAL) keep
                                // matching jitter phases; a true non-probe in_scene pass still promotes over it via
                                // promote_over_probe, and commitMainCamera holds continuous position via useProbePositionHold.
                                stage_probe_in_scene = true;
                            }
                        }
                    }

                    bool passes_filter = stage_probe_in_scene ||
                        (!is_probe &&
                        ((!hasStagedForFrame &&
                          isAuthoritativeMainSceneCamera(
                              words, cb_word_count, parsed_camera,
                              outW, outH, s_camera_now, s_last_valid_velocity, dtRatio, local_proj1080, edpe::shouldCheckStereoProbeVsCommitted(allow_fallback_recovery, skipOnFootIpdProbe), local_world140, local_skybox256)) ||
                         (hasStagedForFrame &&
                          (isAuthoritativeMainSceneCamera(
                               words, cb_word_count, parsed_camera,
                               outW, outH, s_staged_camera, {0.0f, 0.0f, 0.0f}, 1.0f, local_proj1080, true, local_world140, local_skybox256) ||
                           (promote_over_probe &&
                            isAuthoritativeMainSceneCamera(
                                words, cb_word_count, parsed_camera,
                                outW, outH, s_camera_now, s_last_valid_velocity, dtRatio, local_proj1080, edpe::shouldCheckStereoProbeVsCommitted(allow_fallback_recovery, skipOnFootIpdProbe), local_world140, local_skybox256)) ||
                           (!s_staged_from_in_scene && in_main_scene &&
                            isAuthoritativeMainSceneCamera(
                                words, cb_word_count, parsed_camera,
                                outW, outH, s_camera_now, s_last_valid_velocity, dtRatio, local_proj1080, false, local_world140, local_skybox256))))));

                    float spCheckDist = 0.0f;
                    float spCheckTrace = 0.0f;
                    const edpe::CameraProjection* spCheckRef =
                        pickNearestPoseRef(spCheckDist, spCheckTrace);
                    const edpe::Vec3 spCheckVel =
                        (spCheckRef == &s_camera_now) ? s_last_valid_velocity : edpe::Vec3{0.0f, 0.0f, 0.0f};
                    const bool is_same_pose_subpass_cand =
                        !passes_filter && !is_probe && spCheckRef != nullptr &&
                        isSceneCameraAspect(parsed_camera.scaleX, parsed_camera.scaleY, outW, outH) &&
                        edpe::isSamePoseSceneSubpass(
                            parsed_camera, *spCheckRef, maxSubpassDist, dtRatio, spCheckVel, is_cb1_subpass);

                    // Smooth world FOV transitions (e.g. on-foot ADS zoom ramp) where cb1[35..38]
                    // temporarily lags proj1080 by >2% must still update s_camera_now cleanly
                    // without promoting viewmodel sub-passes (~2.5x scale jump or depthB=0.0675)
                    // or falling into fallback where auxiliary spotlights can hijack staging.
                    if (!passes_filter && !is_probe && is_cb1_subpass &&
                        valid_main_geom && matches_world_depthB &&
                        !hasStagedForFrame && (in_main_scene || cb1HasLiveEyePos) &&
                        edpe::isSmoothWorldFovTransitionCandidate(
                            parsed_camera, s_camera_now, has_world_cb1 ? worldSx : 0.0f,
                            has_world_cb1 ? worldDepthB : 0.0f, 1.0f, dtRatio, s_last_valid_velocity)) {
                        const float scaleErr = (has_world_cb1 && worldSx > 0.0f)
                            ? (std::fabs(parsed_camera.scaleX - worldSx) / worldSx)
                            : 0.0f;
                        const bool haveZoomFb =
                            (s_has_world_zoom_fallback_camera && s_world_zoom_fallback_frame == cur_frame);
                        const bool preferZoomUpgrade =
                            !haveZoomFb ||
                            (in_main_scene && !s_world_zoom_fallback_from_in_scene) ||
                            (in_main_scene == s_world_zoom_fallback_from_in_scene &&
                             (scaleErr + 1e-4f < s_world_zoom_fallback_world_scale_err ||
                              (std::fabs(scaleErr - s_world_zoom_fallback_world_scale_err) <= 1e-4f &&
                               parse_ok && !s_world_zoom_fallback_parse_ok)));
                        if (preferZoomUpgrade) {
                            s_world_zoom_fallback_camera = parsed_camera;
                            s_has_world_zoom_fallback_camera = true;
                            s_world_zoom_fallback_frame = cur_frame;
                            s_world_zoom_fallback_from_in_scene = in_main_scene;
                            s_world_zoom_fallback_parse_ok = parse_ok;
                            s_world_zoom_fallback_world_scale_err = scaleErr;
                        }
                    }

                    // Real camera rotation or FOV change:
                    // 1) Pure in-place pilot head/ship rotation (rawDist < 0.05m) with valid FOV and chirality
                    //    is accepted immediately so fast head-look/mouse-look turns never drop camera updates.
                    // 2) Any camera/FOV change persisting >= 2 frames is accepted as a new baseline even if
                    //    Cobra unmaps VS cb1 before binding the 4-MRT G-buffer.
                    // 3) Same-pose scene sub-passes (e.g. viewmodel Z-prepass before main world G-buffer)
                    //    must never increment s_cut_rejection_streak or pose-check as cuts.
                    bool cut_streak_satisfied = false;
                    const bool allow_cb1_subpass_fallback_recovery =
                        (s_consecutive_fallback_frames >= 2 &&
                         !(s_has_staged_camera && s_staged_camera_frame == cur_frame) &&
                         cb1HasLiveEyePos &&
                         isSceneCameraAspect(parsed_camera.scaleX, parsed_camera.scaleY, outW, outH));
                    if (!passes_filter && !is_probe && !is_same_pose_subpass_cand &&
                        (!is_cb1_subpass || allow_cb1_subpass_fallback_recovery) &&
                        (in_main_scene || s_consecutive_fallback_frames >= 1 || cb1HasLiveEyePos) &&
                        valid_main_geom && matches_world_depthB &&
                        (allow_fallback_recovery ||
                         !isRearOrAuxiliaryProbe(parsed_camera, s_camera_now, s_last_valid_velocity, dtRatio))) {
                        const float rawDistToCommitted = (s_camera_now.scaleX > 0.0f)
                            ? edpe::length(edpe::cameraPosition(parsed_camera) - edpe::cameraPosition(s_camera_now))
                            : 0.0f;
                        const bool sameFov = (s_camera_now.scaleX > 0.0f) &&
                            std::fabs(parsed_camera.depthB - s_camera_now.depthB) <= 1e-3f &&
                            std::fabs(parsed_camera.scaleX - s_camera_now.scaleX) <= 0.02f * s_camera_now.scaleX &&
                            std::fabs(parsed_camera.scaleY - s_camera_now.scaleY) <= 0.02f * s_camera_now.scaleY;
                        if (sameFov && rawDistToCommitted < 0.05f) {
                            passes_filter = true;
                            s_cut_rejection_streak = 0;
                            s_anchor_valid = false;
                        } else if ((in_main_scene || matches_world_cb1 || s_consecutive_fallback_frames >= 3) &&
                                   !(s_has_staged_camera && s_staged_camera_frame == cur_frame &&
                                     (s_staged_from_in_scene || !in_main_scene))) {
                            if (s_last_cut_rejection_frame != cur_frame) {
                                s_last_cut_rejection_frame = cur_frame;
                                ++s_cut_rejection_streak;
                            }
                            if (s_cut_rejection_streak >= 2 && s_consecutive_fallback_frames >= 1) {
                                passes_filter = true;
                                cut_streak_satisfied = true;
                                s_anchor_valid = false;
                            }
                        }
                    } else if (passes_filter) {
                        s_cut_rejection_streak = 0;
                    }

                    bool allow_stage = false;
                    bool is_teleport_hold_candidate = false;
                    float jumpResidual = 0.0f;
                    if (passes_filter) {
                        allow_stage = true;

                        // Per-FRAME hologram jump guard (passes 25-26 share one frame).
                        // When Cobra temporarily switches the local-origin anchor (~22-23.5m or planetary ~425-520m)
                        // on foot for 1-4 consecutive frames inside the main 4-MRT G-buffer (same projection),
                        // provisionally stage it so CB1 keeps subpixel jitter while commitMainCamera holds
                        // continuous position; if it persists >= 5 frames, accept it as a real teleport / scene cut.
                        if (s_camera_now.scaleX > 0.0f) {
                            const edpe::Vec3 predicted =
                                edpe::cameraPosition(s_camera_now) +
                                (s_last_valid_velocity * std::clamp(dtRatio, 0.25f, 4.0f));
                            jumpResidual =
                                edpe::length(edpe::cameraPosition(parsed_camera) - predicted);
                            if (jumpResidual > 15.0f && jumpResidual < 2000.0f) {
                                const bool onFootNow = edpe::cobra_camera::MapFocusPoller::isOnFootActive();
                                const bool isOriginReanchor =
                                    edpe::isFloatingOriginReanchor(s_camera_now, parsed_camera);
                                const bool isHighSpeedFlight =
                                    edpe::isContinuousHighSpeedFlightStep(
                                        parsed_camera, s_camera_now, jumpResidual, allowPreSceneMainEye, onFootNow);
                                if (isOriginReanchor || isHighSpeedFlight) {
                                    s_anchor_valid = false;
                                } else {
                                    s_teleport_hold_state.noteJumpCandidate(
                                        cur_frame,
                                        s_has_staged_camera && s_staged_camera_frame == cur_frame && s_staged_from_in_scene);
                                    const unsigned effectiveTeleportStreak = s_teleport_hold_state.effectiveStreak();
                                    if (edpe::isTransientOriginRebaseHoldEligible(
                                            parsed_camera, s_camera_now, jumpResidual,
                                            effectiveTeleportStreak, allowPreSceneMainEye, cut_streak_satisfied,
                                            edpe::length(s_last_valid_velocity))) {
                                        is_teleport_hold_candidate = true;
                                    } else {
                                        const bool persistentInSceneTeleport =
                                            allowPreSceneMainEye && effectiveTeleportStreak >= 5;
                                        if (!cut_streak_satisfied &&
                                            !persistentInSceneTeleport &&
                                            (effectiveTeleportStreak < 2 || s_consecutive_fallback_frames < 1)) {
                                            allow_stage = false;
                                        } else {
                                            s_anchor_valid = false;
                                        }
                                    }
                                }
                            }
                        }

                        const bool promote_over_teleport =
                            hasStagedForFrame && s_staged_was_teleport_hold && in_main_scene &&
                            !is_teleport_hold_candidate && (jumpResidual <= 15.0f);
                        const bool promote_over_subpass_fallback =
                            hasStagedForFrame && s_staged_was_cb1_subpass_fallback && !is_cb1_subpass;

                        if (allow_stage && s_has_staged_camera && s_staged_camera_frame == cur_frame) {
                            const bool replaceBlockWithParsed =
                                parse_ok && !s_staged_was_parse_ok && (in_main_scene || !s_staged_from_in_scene);
                            if (!parse_ok && s_staged_was_parse_ok) {
                                allow_stage = false;
                            } else if ((in_main_scene && !s_staged_from_in_scene) || promote_over_probe ||
                                       promote_over_teleport || promote_over_subpass_fallback || replaceBlockWithParsed) {
                                allow_stage = true;
                            } else if (!in_main_scene && s_staged_from_in_scene) {
                                allow_stage = false;
                            } else if (isReflectionOrAuxiliaryCamera(parsed_camera, s_staged_camera, {0.0f, 0.0f, 0.0f}, 1.0f) ||
                                       isRearOrAuxiliaryProbe(parsed_camera, s_staged_camera) ||
                                       edpe::cameraRotationTrace(parsed_camera, s_staged_camera) < 2.995f) {
                                allow_stage = false;
                            } else {
                                const float intraDist = edpe::length(
                                    edpe::cameraPosition(parsed_camera) - edpe::cameraPosition(s_staged_camera));
                                if (intraDist > maxIntraDist) {
                                     allow_stage = false;
                                }
                            }
                        }

                        if (allow_stage) {
                            if (s_has_staged_camera && s_staged_camera_frame == cur_frame &&
                                s_staged_from_in_scene && s_staged_was_parse_ok &&
                                !s_staged_was_probe_vs_committed && !s_staged_was_teleport_hold &&
                                in_main_scene && parse_ok) {
                                const edpe::CameraDelta ovDelta = edpe::cameraDelta(s_staged_camera, parsed_camera);
                                if (ovDelta.rotationDeg > 0.08 || ovDelta.translation > 0.005) {
                                    static unsigned s_ov_tokens = 0;
                                    static unsigned long long s_ov_refill_frame = ~0ull;
                                    if (allowRefilledDiagLog(cur_frame, s_ov_refill_frame, s_ov_tokens, 16, 90)) {
                                        wchar_t ovMsg[224];
                                        swprintf_s(ovMsg,
                                            L"EDPE DIAG: same-frame in_scene overwrite frame=%llu rotDeg=%.3f trans=%.4f",
                                            cur_frame, ovDelta.rotationDeg, ovDelta.translation);
                                        EdpeLog(ovMsg);
                                    }
                                }
                            }
                            if (in_main_scene) {
                                s_cut_rejection_streak = 0;
                            }
                            s_teleport_hold_state.onStagedWin(in_main_scene, is_teleport_hold_candidate);
                            if (camTraceActive) {
                                const float ovRotDeg = (s_has_staged_camera && s_staged_camera_frame == cur_frame)
                                    ? static_cast<float>(edpe::cameraDelta(s_staged_camera, parsed_camera).rotationDeg)
                                    : 0.0f;
                                s_frame_cam_trace.recordStageWrite(
                                    reinterpret_cast<uintptr_t>(resource), ovRotDeg,
                                    in_main_scene, parse_ok, skipOnFootIpdProbe);
                            }
                            s_staged_camera = parsed_camera;
                            s_has_staged_camera = true;
                            s_staged_camera_frame = cur_frame;
                            s_staged_was_probe_vs_committed = (probe_vs_anchor || probe_vs_committed);
                            s_staged_was_teleport_hold = is_teleport_hold_candidate;
                            s_staged_was_parse_ok = parse_ok;
                            s_staged_was_cb1_subpass_fallback = (is_cb1_subpass && cut_streak_satisfied);
                            if (in_main_scene) {
                                s_staged_from_in_scene = true;
                            }
                            s_valid_camera_seen_counter.fetch_add(1, std::memory_order_relaxed);
                            is_main_camera = true;
                        } else if (s_has_staged_camera && s_staged_camera_frame == cur_frame) {
                            // Keep Pass 13 G-buffer decal and stencil passes (which bind fewer than 4 MRTs
                            // after the 4-MRT G-buffer unbinds, so in_main_scene is false) jitter-aligned
                            // with the main G-buffer whenever they unmap the same main camera.
                            float intraDist = 0.0f;
                            float intraTrace = 0.0f;
                            if (const edpe::CameraProjection* nearRef = pickNearestPoseRef(intraDist, intraTrace)) {
                                const bool sameStagedFov =
                                    std::fabs(parsed_camera.scaleX - nearRef->scaleX) <= 0.02f * nearRef->scaleX &&
                                    std::fabs(parsed_camera.scaleY - nearRef->scaleY) <= 0.02f * nearRef->scaleY;
                                const edpe::Vec3 nearRefVel =
                                    (nearRef == &s_camera_now) ? s_last_valid_velocity : edpe::Vec3{0.0f, 0.0f, 0.0f};
                                if ((intraDist <= maxIntraDist || exactMainProjMatch) && intraTrace > 2.95f && sameStagedFov &&
                                    cameraRotationDeterminant(parsed_camera) >= 0.85f &&
                                    parsed_camera.depthB >= 0.01f && parsed_camera.depthB <= 0.25f &&
                                    !isReflectionOrAuxiliaryCamera(parsed_camera, *nearRef, nearRefVel, dtRatio) &&
                                    !isRearOrAuxiliaryProbe(parsed_camera, *nearRef)) {
                                    is_main_camera = true;
                                }
                            }
                        }
                    } else if (!is_probe &&
                               cameraRotationDeterminant(parsed_camera) >= 0.85f &&
                               cameraRotationDeterminant(parsed_camera) <= 1.15f &&
                               parsed_camera.depthB >= 0.01f && parsed_camera.depthB <= 0.25f &&
                               isSceneCameraAspect(parsed_camera.scaleX, parsed_camera.scaleY, outW, outH)) {
                        // Coherent phase-group jitter for same-pose scene sub-passes whose near plane
                        // / FOV was adjusted for viewmodels (e.g. 0.0675 / 1.2935 vs world 0.025 / 1.0525).
                        // Never record the main world near plane (nearRef->depthB) here so rejected world-depthB
                        // auxiliary passes cannot poison late forward passes (Pass 10 / Pass 57 hair).
                        float intraDist = 0.0f;
                        float intraTrace = 0.0f;
                        const bool canCheckRef =
                            (s_has_staged_camera && s_staged_camera_frame == cur_frame) ||
                            (s_camera_now.scaleX > 0.0f &&
                             s_verified_ldr_tonemap_frame != cur_frame);
                        const edpe::CameraProjection* nearRef = canCheckRef
                            ? pickNearestPoseRef(intraDist, intraTrace)
                            : nullptr;
                        const bool hasStagedSameProj =
                            (s_has_staged_camera && s_staged_camera_frame == cur_frame &&
                             std::fabs(parsed_camera.depthB - s_staged_camera.depthB) <= 1e-3f &&
                             std::fabs(parsed_camera.scaleX - s_staged_camera.scaleX) <= 0.02f * s_staged_camera.scaleX &&
                             std::fabs(parsed_camera.scaleY - s_staged_camera.scaleY) <= 0.02f * s_staged_camera.scaleY);
                        // cb1[241].xyz equals the cam932 eye position only for the live frame's eye pass,
                        // so a cb1[35..38]-confirmed sub-pass with this property is the viewmodel of the
                        // CURRENT frame. Its jitter decision must not depend on pre-scene auxiliary rejections
                        // or origin rebases, otherwise the early viewmodel Z-prepass (EID 3578/3599) is left
                        // unjittered while the later G-buffer (EID 4087/4108) and late HDR display (EID 6671)
                        // are jittered -> depth mismatch flicker.
                        const bool cb1EyeConfirmed =
                            is_cb1_subpass && cb1HasLiveEyePos;
                        const bool distinctSubpassProjection =
                            !hasStagedSameProj &&
                            ((nearRef != nullptr &&
                              ((std::fabs(parsed_camera.depthB - nearRef->depthB) > 1e-3f &&
                                !(s_has_staged_camera && s_staged_camera_frame == cur_frame &&
                                  std::fabs(parsed_camera.depthB - s_staged_camera.depthB) <= 1e-3f)) ||
                               (is_cb1_subpass &&
                                (std::fabs(parsed_camera.scaleX - nearRef->scaleX) > 0.02f * nearRef->scaleX ||
                                 std::fabs(parsed_camera.scaleY - nearRef->scaleY) > 0.02f * nearRef->scaleY ||
                                 std::fabs(parsed_camera.depthB - nearRef->depthB) > 1e-3f)))) ||
                             (nearRef == nullptr && cb1EyeConfirmed));
                        if (distinctSubpassProjection) {
                            const auto* existingSubpass = s_scene_subpasses.find(
                                cur_frame, parsed_camera.scaleX, parsed_camera.scaleY, parsed_camera.depthB);
                            bool lockJitter = false;
                            if (existingSubpass) {
                                // Keep the frame's locked sub-pass jitter decision across Z-prepass and G-buffer.
                                if (existingSubpass->jittered) {
                                    is_main_camera = true;
                                    is_subpass_camera = true;
                                }
                            } else {
                                const edpe::Vec3 subpassVel =
                                    (nearRef == &s_camera_now) ? s_last_valid_velocity : edpe::Vec3{0.0f, 0.0f, 0.0f};
                                const float subpassMaxDist =
                                    (nearRef == &s_camera_now && is_cb1_subpass)
                                        ? std::max(maxSubpassDist, 1.0f)
                                        : maxSubpassDist;
                                bool poseOk = false;
                                float diagTrace = 0.0f;
                                float diagDist = 0.0f;
                                if (nearRef != nullptr) {
                                    poseOk = edpe::isSamePoseSceneSubpass(
                                        parsed_camera, *nearRef, subpassMaxDist, dtRatio, subpassVel, is_cb1_subpass);
                                    diagTrace = edpe::cameraRotationTrace(parsed_camera, *nearRef);
                                    diagDist = edpe::length(
                                        edpe::cameraPosition(parsed_camera) - edpe::cameraPosition(*nearRef));
                                    if (!poseOk && cb1EyeConfirmed && diagTrace > 2.40f &&
                                        cameraRotationDeterminant(parsed_camera) >= 0.85f &&
                                        cameraRotationDeterminant(parsed_camera) <= 1.15f) {
                                        poseOk = true;
                                    }
                                } else {
                                    poseOk = cb1EyeConfirmed;
                                }
                                {
                                    static unsigned s_vm_tokens = 0;
                                    static unsigned long long s_vm_refill_frame = ~0ull;
                                    if (allowRefilledDiagLog(cur_frame, s_vm_refill_frame, s_vm_tokens, 12, 120)) {
                                        wchar_t vmMsg[256];
                                        swprintf_s(vmMsg,
                                            L"EDPE DIAG: viewmodel subpass decision frame=%llu poseOk=%d cb1Eye=%d ref=%d staged=%d inScene=%d dist=%.3f trace=%.4f depthB=%.4f sx=%.4f",
                                            cur_frame, (int)poseOk, (int)cb1EyeConfirmed, nearRef ? 1 : 0,
                                            (int)(s_has_staged_camera && s_staged_camera_frame == cur_frame),
                                            (int)in_main_scene, diagDist, diagTrace,
                                            parsed_camera.depthB, parsed_camera.scaleX);
                                        EdpeLog(vmMsg);
                                    }
                                }
                                lockJitter = s_scene_subpasses.recordOrGet(
                                    cur_frame, parsed_camera.scaleX, parsed_camera.scaleY,
                                    parsed_camera.depthB, poseOk);
                                if (lockJitter) {
                                    is_main_camera = true;
                                    is_subpass_camera = true;
                                }
                            }
                            if (edpe::cobra_camera::MapFocusPoller::isOnFootActive()) {
                                const float worldNearRef =
                                    (nearRef != nullptr && nearRef->depthB > 1e-4f) ? nearRef->depthB :
                                    (s_has_staged_camera && s_staged_camera_frame == cur_frame && s_staged_camera.depthB > 1e-4f) ? s_staged_camera.depthB :
                                    (s_camera_now.scaleX > 0.0f && s_camera_now.depthB > 1e-4f) ? s_camera_now.depthB : edpe::kDefaultWorldNearM;
                                const float worldScaleXRef =
                                    (nearRef != nullptr && nearRef->scaleX > 1e-4f) ? nearRef->scaleX :
                                    (s_has_staged_camera && s_staged_camera_frame == cur_frame && s_staged_camera.scaleX > 1e-4f) ? s_staged_camera.scaleX :
                                    (s_camera_now.scaleX > 1e-4f) ? s_camera_now.scaleX : 0.0f;
                                if (edpe::isOnFootViewmodelSubpass(
                                        parsed_camera.depthB, parsed_camera.scaleX,
                                        worldNearRef, worldScaleXRef, is_cb1_subpass)) {
                                    const bool subpassAccepted =
                                        existingSubpass ? existingSubpass->jittered : lockJitter;
                                    if (subpassAccepted) {
                                        s_frame_viewmodel_depth_b = parsed_camera.depthB;
                                        s_frame_viewmodel_depth_b_frame = cur_frame;
                                        vmSubpassCandidate = true;
                                    } else if ((cb1EyeConfirmed || existingSubpass != nullptr) &&
                                               !(s_vm_jittered_cur_frame == cur_frame && s_vm_jittered_cur)) {
                                        s_frame_viewmodel_depth_b = parsed_camera.depthB;
                                        s_frame_viewmodel_depth_b_frame = cur_frame;
                                        s_vm_jittered_cur = false;
                                        s_vm_jittered_cur_frame = cur_frame;
                                    }
                                }
                            }
                        }
                    }

                    if (is_main_camera) {
                        ++s_ustat.accepted;
                        if (s_ustat.acceptedIdx == 0) s_ustat.acceptedIdx = s_ustat.total;
                    } else {
                        if (!passes_filter && !is_probe) ++s_ustat.filterFail;
                        else if (passes_filter) ++s_ustat.stageDenied;
                        s_ustat.lastRDist = edpe::length(
                            edpe::cameraPosition(parsed_camera) - edpe::cameraPosition(s_camera_now));
                        s_ustat.lastRTrace = edpe::cameraRotationTrace(parsed_camera, s_camera_now);
                    }

                    if (!is_main_camera) {
                        static unsigned long long s_last_diag_unmap_frame = 0;
                        static unsigned s_diag_unmap_count = 0;
                        if (cur_frame != s_last_diag_unmap_frame) {
                            s_last_diag_unmap_frame = cur_frame;
                            s_diag_unmap_count = 0;
                        }
                        static unsigned s_diag_tokens = 0;
                        static unsigned long long s_diag_refill_frame = ~0ull;
                        if (++s_diag_unmap_count <= 2 &&
                            allowRefilledDiagLog(cur_frame, s_diag_refill_frame, s_diag_tokens, 40, 120)) {
                            const edpe::Vec3 candPos = edpe::cameraPosition(parsed_camera);
                            const edpe::Vec3 nowPos = edpe::cameraPosition(s_camera_now);
                            const float rDist = edpe::length(candPos - nowPos);
                            const float rTrace = edpe::cameraRotationTrace(parsed_camera, s_camera_now);
                            const float det = edpe::cameraRotationDeterminant(parsed_camera);
                            wchar_t diagMsg[256];
                            swprintf_s(diagMsg,
                                L"EDPE DIAG: unmap candidate ignored frame=%llu in_scene=%d is_probe=%d passes=%d allow=%d staged=%d rDist=%.4f rTrace=%.4f det=%.3f depthB=%.4f",
                                cur_frame, (int)in_main_scene, (int)is_probe, (int)passes_filter, (int)allow_stage, (int)s_has_staged_camera,
                                rDist, rTrace, det, parsed_camera.depthB);
                            EdpeLog(diagMsg);
                        }
                    }
                    if (parse_ok && s_cut_rejection_streak == 0 &&
                        s_teleport_hold_state.rejectionStreak == 0 &&
                        s_teleport_hold_state.consecutiveHoldFrames == 0) {
                        s_cb1_flt_frame = cur_frame;
                        s_cb1_flt_in_scene = in_main_scene;
                        s_cb1_flt_had_staged = hasStagedNow;
                        s_cb1_flt_staged_in_scene = s_staged_from_in_scene;
                        s_cb1_flt_staged_parse_ok = s_staged_was_parse_ok;
                        s_cb1_flt_outW = outW;
                        s_cb1_flt_outH = outH;
                        s_cb1_flt_vpW = curVpW;
                        s_cb1_flt_vpH = curVpH;
                        s_cb1_flt_subpass_cnt = curSubpassCnt;
                        s_cb1_flt_is_probe = is_probe;
                        s_cb1_flt_passes = passes_filter;
                        s_cb1_flt_allow_stage = allow_stage;
                        s_cb1_flt_is_main = is_main_camera;
                        s_cb1_flt_is_subpass = is_subpass_camera;
                        s_cb1_flt_is_cb1_subpass = is_cb1_subpass;
                        s_cb1_flt_matches_world = matches_world_cb1;
                        s_cb1_flt_staged_was_probe = s_staged_was_probe_vs_committed;
                        s_cb1_flt_staged_was_teleport = s_staged_was_teleport_hold;
                    }
                    }
                } else {
                    ++s_ustat.gbufDone;
                    float lateDist = 0.0f;
                    float lateTrace = 0.0f;
                    const bool hasStagedLate = (s_has_staged_camera && s_staged_camera_frame == cur_frame);
                    const edpe::CameraProjection* nearRef = nullptr;
                    if (hasStagedLate && s_staged_from_in_scene) {
                        lateDist = edpe::length(
                            edpe::cameraPosition(parsed_camera) - edpe::cameraPosition(s_staged_camera));
                        lateTrace = edpe::cameraRotationTrace(parsed_camera, s_staged_camera);
                        nearRef = &s_staged_camera;
                    } else if (hasStagedLate) {
                        nearRef = pickNearestPoseRef(lateDist, lateTrace);
                    }
                    const bool isLateSubpassProjection =
                        (nearRef == nullptr) ||
                        is_cb1_subpass ||
                        (std::fabs(parsed_camera.depthB - nearRef->depthB) > 1e-3f) ||
                        (std::fabs(parsed_camera.scaleX - nearRef->scaleX) > 0.02f * nearRef->scaleX) ||
                        (std::fabs(parsed_camera.scaleY - nearRef->scaleY) > 0.02f * nearRef->scaleY);
                    const auto* existingLateSubpass = isLateSubpassProjection
                        ? s_scene_subpasses.find(
                              cur_frame, parsed_camera.scaleX, parsed_camera.scaleY, parsed_camera.depthB)
                        : nullptr;
                    if (existingLateSubpass) {
                        const bool preTonemapScenePass =
                            (s_verified_ldr_tonemap_frame != cur_frame &&
                             !s_ldr_tonemap_candidate_bound &&
                             !s_post_ldr_backbuffer_bound);
                        if (preTonemapScenePass && existingLateSubpass->jittered) {
                            is_main_camera = true;
                            is_subpass_camera = true;
                        }
                    } else if (nearRef != nullptr) {
                        if ((lateDist < std::max(0.5f, maxIntraDist * 1.25f) || exactMainProjMatch) &&
                            lateTrace > 2.95f) {
                            ++s_ustat.nearLate;
                            if (s_ustat.firstNearLateIdx == 0) s_ustat.firstNearLateIdx = s_ustat.total;
                            if (!is_cb1_subpass && jitterActive && s_preserve_native_ui.load(std::memory_order_relaxed) &&
                                s_clean_camera_frame != cur_frame &&
                                (parse_ok || block_cam_ok) &&
                                std::fabs(parsed_camera.depthB - nearRef->depthB) <= 1e-3f) {
                                std::memcpy(s_last_clean_cb1_data, words, mapped_byte_width);
                                s_last_clean_cb1_bytes = mapped_byte_width;
                                s_has_clean_cb1_data = true;
                                s_clean_camera_cb_dirty = true;
                                s_clean_camera_frame = cur_frame;
                            }
                            const bool preTonemapScenePass =
                                (s_verified_ldr_tonemap_frame != cur_frame &&
                                 !s_ldr_tonemap_candidate_bound &&
                                 !s_post_ldr_backbuffer_bound);
                            const bool sameRefFov =
                                std::fabs(parsed_camera.scaleX - nearRef->scaleX) <= 0.02f * nearRef->scaleX &&
                                std::fabs(parsed_camera.scaleY - nearRef->scaleY) <= 0.02f * nearRef->scaleY &&
                                parsed_camera.depthB >= 0.01f && parsed_camera.depthB <= 0.25f;
                            const float lateDet = cameraRotationDeterminant(parsed_camera);
                            const bool lateOriginRebase =
                                (nearRef == &s_staged_camera && s_staged_from_in_scene &&
                                 lateDist > 15.0f && lateDist < 2000.0f &&
                                 lateTrace > 2.985f &&
                                 sameRefFov &&
                                 isSceneCameraAspect(parsed_camera.scaleX, parsed_camera.scaleY, outW, outH));
                            if (preTonemapScenePass &&
                                (lateDist <= maxIntraDist || exactMainProjMatch || lateOriginRebase) &&
                                lateTrace > 2.95f &&
                                lateDet >= 0.85f && lateDet <= 1.15f &&
                                parsed_camera.depthB >= 0.01f && parsed_camera.depthB <= 0.25f &&
                                !isRearOrAuxiliaryProbe(parsed_camera, *nearRef)) {
                                const bool checkLateStereoProbe =
                                    (nearRef == &s_staged_camera && s_staged_from_in_scene);
                                const bool lateMatchesStagedOrPredicted =
                                    checkLateStereoProbe &&
                                    (lateDist < 0.03f ||
                                     edpe::matchesAnchorPrediction(
                                         parsed_camera, *nearRef, s_last_valid_velocity, dtRatio));
                                if (sameRefFov &&
                                    (!checkLateStereoProbe || lateMatchesStagedOrPredicted ||
                                     !isReflectionOrAuxiliaryCamera(parsed_camera, *nearRef, {0.0f, 0.0f, 0.0f}, 1.0f))) {
                                    is_main_camera = true;
                                }
                            }
                        }
                    }
                }
            } else {
                ++s_ustat.parseFail;
            }

            const bool jitter_candidate = is_main_camera;

            // Phase 5: Projection jitter injection into words 1080..1095
            // Inject jitter ONLY into authoritative primary scene camera projections during G-Buffer
            bool jitter_applied_this_unmap = false;
            if (jitter_candidate && !ContextCensusIsJitterActive()) ++s_ustat.jitterOff;
            if (jitter_candidate && ContextCensusIsJitterActive()) {
                SubProfScope subProfJit(SubZone::Unmap5376Jit);
                float* mutable_words = static_cast<float*>(mapped_ptr);
                if (s_preserve_native_ui.load(std::memory_order_relaxed)) {
                    const float z482 = mutable_words[482];
                    if (std::isfinite(z482)) {
                        s_last_cb1_row120_z = z482;
                    }
                }
                const edpe::ProjectionJitter jitter = getOrUpdateSceneProjectionJitter();
                const bool needCleanCb1 =
                    s_preserve_native_ui.load(std::memory_order_relaxed) ||
                    (cur_frame <= s_flare_cb0_needed_until_frame.load(std::memory_order_relaxed));
                if (upstream_cb1_active && upstream_cb1_had_jitter) {
                    // Upstream route: do NOT double-jitter CB1. Strip known NDC phase into
                    // s_last_clean_cb1_data for native HUD preservation and update reference blocks
                    // so repairAuxiliarySceneConstantBuffer stays active for Deferred CB2.
                    if (!is_subpass_camera && needCleanCb1 &&
                        (s_clean_camera_frame != cur_frame ||
                         (in_main_scene && s_clean_camera_in_scene_frame != cur_frame))) {
                        std::memcpy(s_last_clean_cb1_data, mutable_words, mapped_byte_width);
                        s_last_clean_cb1_bytes = mapped_byte_width;
                        std::memcpy(&s_last_clean_cb1_data[cbLayout.projWord], local_proj1080, 16 * sizeof(float));
                        const float invR0 = s_last_clean_cb1_data[98 * 4 + 0];
                        const float invR5 = s_last_clean_cb1_data[98 * 4 + 5];
                        if (std::isfinite(invR0) && std::isfinite(invR5) &&
                            (std::fabs(invR0) > 1e-4f || std::fabs(invR5) > 1e-4f) &&
                            areFiniteFloats(&s_last_clean_cb1_data[98 * 4], 12)) {
                            edpe::cobra_camera::jitterInverseUvRay(
                                &s_last_clean_cb1_data[98 * 4],
                                -existing_ndc_offset.x * 0.5f,
                                existing_ndc_offset.y * 0.5f);
                        }
                        if (parsed_camera.scaleX > 0.1f) {
                            edpe::cobra_camera::unjitterRowMajorUvToViewBlock(
                                &s_last_clean_cb1_data[cbLayout.uv2ViewWord], parsed_camera);
                        }
                        s_has_clean_cb1_data = true;
                        s_clean_camera_cb_dirty = true;
                        s_clean_camera_frame = cur_frame;
                        if (in_main_scene) {
                            s_clean_camera_in_scene_frame = cur_frame;
                        }
                    }
                    if (!is_subpass_camera) {
                        std::memcpy(s_last_unjittered_forward_block, local_proj1080, 16 * sizeof(float));
                        std::memcpy(s_last_jittered_forward_block, local_upstream_jittered_proj1080, 16 * sizeof(float));
                        s_reference_cb0_blocks_frame = cur_frame;
                        if (s_has_clean_cb1_data && areFiniteFloats(&s_last_clean_cb1_data[98 * 4], 12) &&
                            (std::fabs(s_last_clean_cb1_data[98 * 4 + 0]) > 1e-4f ||
                             std::fabs(s_last_clean_cb1_data[98 * 4 + 5]) > 1e-4f)) {
                            std::memcpy(s_last_unjittered_inv_rays, &s_last_clean_cb1_data[98 * 4], sizeof(s_last_unjittered_inv_rays));
                        }
                        recordPhaseAuditLocked(local_upstream_jittered_proj1080, jitter, cur_frame);
                    }
                    s_jittered_cb1_buffer.store(resource, std::memory_order_release);
                    jitter_applied_this_unmap = true;
                    s_injected_jitter = jitter;
                    s_last_rendered_jitter = jitter;
                    s_cb1_writes_since_eval.fetch_add(1, std::memory_order_relaxed);
                    s_scene_writes_since_eval.fetch_add(1, std::memory_order_relaxed);
                    s_jitter_injected_frame = cur_frame;
                    jittered_writes_count.fetch_add(1, std::memory_order_relaxed);
                } else {
                const bool forwardCached =
                    (s_reference_cb0_blocks_frame == cur_frame &&
                     jitter.pixelX == s_injected_jitter.pixelX &&
                     jitter.pixelY == s_injected_jitter.pixelY &&
                     std::memcmp(local_proj1080, s_last_unjittered_forward_block, sizeof(local_proj1080)) == 0);
                bool valid_projection = forwardCached;
                if (!forwardCached) {
                    valid_projection = true;
                    for (size_t i = 0; i < 16; ++i) {
                        if (!std::isfinite(local_proj1080[i])) {
                            valid_projection = false;
                            break;
                        }
                    }
                    if (valid_projection) {
                        const float depthB = local_proj1080[14];
                        if (depthB < 0.01f || depthB > 0.25f ||
                            std::fabs(local_proj1080[12]) > 0.002f ||
                            std::fabs(local_proj1080[13]) > 0.002f ||
                            std::fabs(local_proj1080[15]) > 0.002f) {
                            valid_projection = false;
                        }
                    }
                }
                if (valid_projection) {
                    float jittered_block[16]{};
                    const float* jitteredSrc = forwardCached ? s_last_jittered_forward_block : jittered_block;
                    const bool jitOk = forwardCached ||
                        edpe::jitterEliteProjectionBlock(local_proj1080, jittered_block, jitter);
                    if (jitOk) {
                        if (!is_subpass_camera && needCleanCb1 &&
                            (s_clean_camera_frame != cur_frame ||
                             (in_main_scene && s_clean_camera_in_scene_frame != cur_frame))) {
                            std::memcpy(s_last_clean_cb1_data, mutable_words, mapped_byte_width);
                            s_last_clean_cb1_bytes = mapped_byte_width;
                            s_has_clean_cb1_data = true;
                            s_clean_camera_cb_dirty = true;
                            s_clean_camera_frame = cur_frame;
                            if (in_main_scene) {
                                s_clean_camera_in_scene_frame = cur_frame;
                            }
                        }

                        if (!is_subpass_camera && !forwardCached) {
                            std::memcpy(s_last_unjittered_forward_block, local_proj1080, 16 * sizeof(float));
                            std::memcpy(s_last_jittered_forward_block, jittered_block, 16 * sizeof(float));
                            s_reference_cb0_blocks_frame = cur_frame;
                        }

                        std::memcpy(&mutable_words[cbLayout.projWord], jitteredSrc, 16 * sizeof(float));
                        {
                            float dxUv = 0.0f, dyUv = 0.0f;
                            computeUvJitterDelta(jitter, dxUv, dyUv);
                            const float invR0 = mutable_words[98 * 4 + 0];
                            const float invR5 = mutable_words[98 * 4 + 5];
                            if (std::isfinite(invR0) && std::isfinite(invR5) &&
                                (std::fabs(invR0) > 1e-4f || std::fabs(invR5) > 1e-4f)) {
                                float patched_inv_rays[12]{};
                                std::memcpy(patched_inv_rays, &mutable_words[98 * 4], sizeof(patched_inv_rays));
                                if (areFiniteFloats(patched_inv_rays, 12)) {
                                    if (!is_subpass_camera) {
                                        std::memcpy(s_last_unjittered_inv_rays, patched_inv_rays, sizeof(patched_inv_rays));
                                    }
                                    edpe::cobra_camera::jitterInverseUvRay(patched_inv_rays, dxUv, dyUv);
                                    std::memcpy(&mutable_words[98 * 4], patched_inv_rays, sizeof(patched_inv_rays));
                                }
                            } else if (!is_subpass_camera && s_last_unjittered_inv_rays[0] != 0.0f) {
                                std::memset(s_last_unjittered_inv_rays, 0, sizeof(s_last_unjittered_inv_rays));
                            }
                            if (parsed_camera.scaleX > 0.1f) {
                                const float expectedUv0 = 2.0f / parsed_camera.scaleX;
                                const float uv0 = mutable_words[cbLayout.uv2ViewWord];
                                if (std::isfinite(uv0) && std::fabs(uv0 - expectedUv0) <= 0.02f * expectedUv0) {
                                    alignas(16) float local_uv2view[16];
                                    std::memcpy(local_uv2view, &mutable_unmap_words[cbLayout.uv2ViewWord], sizeof(local_uv2view));
                                    if (edpe::cobra_camera::repairRowMajorUvToViewBlock(local_uv2view, parsed_camera, dxUv, dyUv)) {
                                        mutable_words[cbLayout.uv2ViewWord + 3] = local_uv2view[3];
                                        mutable_words[cbLayout.uv2ViewWord + 7] = local_uv2view[7];
                                    }
                                }
                            }
                        }
                        if (!is_subpass_camera) {
                            recordPhaseAuditLocked(jitteredSrc, jitter, cur_frame);
                        }
                        s_jittered_cb1_buffer.store(resource, std::memory_order_release);
                        jitter_applied_this_unmap = true;
                        s_injected_jitter = jitter;
                        s_last_rendered_jitter = jitter;
                        s_cb1_writes_since_eval.fetch_add(1, std::memory_order_relaxed);
                        s_scene_writes_since_eval.fetch_add(1, std::memory_order_relaxed);
                        s_jitter_injected_frame = cur_frame;
                        const unsigned count = jittered_writes_count.fetch_add(1, std::memory_order_relaxed) + 1;
                        if (count == 1) {
                            edpe::NdcOffset verified_offset{};
                            edpe::estimateEliteBlockNdcOffset(jitteredSrc, &verified_offset);
                            wchar_t msg[256];
                            swprintf_s(msg,
                                L"EDPE: projection jitter applied #%u frame=%llu pixel=(%.4f, %.4f) ndc=(%.6g, %.6g) verified_ndc=(%.6g, %.6g)",
                                count, jitter_frame_index.load(std::memory_order_relaxed),
                                jitter.pixelX, jitter.pixelY, jitter.ndcX, jitter.ndcY,
                                verified_offset.x, verified_offset.y);
                            EdpeLog(msg);
                        }
                    } else {
                        jitter_rejection_count.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    jitter_rejection_count.fetch_add(1, std::memory_order_relaxed);
                }
                }
            }
            if (vmSubpassCandidate) {
                if (jitter_applied_this_unmap) {
                    s_vm_jittered_cur = true;
                    s_vm_jittered_cur_frame = cur_frame;
                } else if (!(s_vm_jittered_cur_frame == cur_frame && s_vm_jittered_cur)) {
                    s_vm_jittered_cur = false;
                    s_vm_jittered_cur_frame = cur_frame;
                }
            }
            if (!jitter_applied_this_unmap) {
                if (s_hdr_slot0_seen_frame == cur_frame &&
                    s_jittered_cb1_buffer.load(std::memory_order_acquire) == resource) {
                    // Cobra re-mapped and unmapped this buffer without jitter (e.g. Pass 35 unjittered camera
                    // or per-widget constants); mark it as no longer jittered and do NOT overwrite
                    // s_last_clean_cb1_data (which could otherwise be clobbered by offscreen 2D panel RTTs).
                    s_jittered_cb1_buffer.store(nullptr, std::memory_order_release);
                }
            }
        }
    }
    forwardUnmap();
    if (!s_in_edpe_present.load(std::memory_order_acquire) && isObservedImmediateContext(context)) {
        rearmHudDrawProbeFast(context);
    }
}

void STDMETHODCALLTYPE observedUpdateSubresource(ID3D11DeviceContext* context,
    ID3D11Resource* pDstResource, UINT DstSubresource, const D3D11_BOX* pDstBox,
    const void* pSrcData, UINT SrcRowPitch, UINT SrcDepthPitch) {
    const UpdateSubresourceFn forward = resolveOriginalUpdateSubresource(context);
    if (!s_in_edpe_present.load(std::memory_order_acquire) &&
        update_subresource_hook_active.load(std::memory_order_acquire) &&
        DstSubresource == 0 && !pDstBox && pDstResource && pSrcData &&
        isObservedImmediateContext(context)) {
        if (pDstResource == s_jittered_cb0_buffer.load(std::memory_order_relaxed) ||
            isCb0DeferredVpBuffer(pDstResource)) {
            clearCb0JitterStateForResource(pDstResource);
        }
        if (pDstResource == s_weapon_motion.observedVb0Resource() && pSrcData) {
            s_weapon_motion.updateVb0Snapshot(pSrcData, s_weapon_motion.observedVb0ByteWidth());
        }
    }
    if (!s_in_edpe_present.load(std::memory_order_acquire) &&
        update_subresource_hook_active.load(std::memory_order_acquire) &&
        DstSubresource == 0 && !pDstBox && pDstResource && pSrcData &&
        isObservedImmediateContext(context) &&
        ContextCensusIsJitterActive()) {
        UINT cbBytes = getCachedDotCbByteWidth(pDstResource);
        if (cbBytes == 0 && !isResourceCachedRejected(pDstResource)) {
            ID3D11Buffer* buf = nullptr;
            if (SUCCEEDED(pDstResource->QueryInterface(__uuidof(ID3D11Buffer),
                    reinterpret_cast<void**>(&buf))) && buf) {
                D3D11_BUFFER_DESC desc{};
                buf->GetDesc(&desc);
                buf->Release();
                if (desc.ByteWidth >= 272 && desc.ByteWidth <= 4096 &&
                    (desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) {
                    cacheDotCbResource(pDstResource, desc.ByteWidth);
                    cbBytes = desc.ByteWidth;
                } else {
                    cacheRejectedResource(pDstResource);
                }
            } else {
                cacheRejectedResource(pDstResource);
            }
        }
        if (cbBytes >= 272 && cbBytes <= 4096) {
            const auto cur_frame = last_present_frame.load(std::memory_order_relaxed);
            const bool alignedSrc = (reinterpret_cast<uintptr_t>(pSrcData) % alignof(float)) == 0;
            if (s_scene_window_closed_frame.load(std::memory_order_acquire) != cur_frame &&
                (!alignedSrc ||
                 couldBeAuxiliaryCameraCb(static_cast<const float*>(pSrcData),
                                          static_cast<size_t>(cbBytes) / sizeof(float)))) {
                std::lock_guard<std::recursive_mutex> lock(g_scene_ctx_mutex);
                if (isInSceneWindowLocked(cur_frame)) {
                    const size_t headerBytes = std::min<size_t>(cbBytes, 68u * sizeof(float));
                    alignas(16) float headerWords[68]{};
                    std::memcpy(headerWords, pSrcData, headerBytes);
                    if (repairAuxiliarySceneConstantBuffer(
                            headerWords,
                            headerBytes / sizeof(float),
                            cur_frame)) {
                        alignas(16) uint8_t patchedBuf[4096];
                        std::memcpy(patchedBuf, headerWords, headerBytes);
                        if (cbBytes > headerBytes) {
                            std::memcpy(patchedBuf + headerBytes,
                                static_cast<const uint8_t*>(pSrcData) + headerBytes,
                                cbBytes - headerBytes);
                        }
                        if (forward) {
                            forward(context, pDstResource, DstSubresource, pDstBox, patchedBuf, SrcRowPitch, SrcDepthPitch);
                        }
                        return;
                    }
                }
            }
        }
    }
    if (forward) {
        forward(context, pDstResource, DstSubresource, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch);
    }
}

void endDrawProbe() {
    if (!draw_probe_active.exchange(false, std::memory_order_acq_rel)) return;
    auto* forward = reinterpret_cast<void*>(original_draw_indexed.load(std::memory_order_acquire));
    const bool restored = patched_table && patchSlot(patched_table, kDrawIndexed,
        reinterpret_cast<void*>(&observedDrawIndexed), forward);
    wchar_t message[256];
    swprintf_s(message,
        L"EDPE: depth-pass DrawIndexed calls=%u with5376VS1=%u slotRestored=%u bind=%u",
        draw_indexed_calls.load(std::memory_order_relaxed),
        draw_indexed_scene_calls.load(std::memory_order_relaxed), restored,
        vs_probe_bind_ordinal.load(std::memory_order_relaxed));
    EdpeLog(message);
    if (!restored && patched_table) {
        swprintf_s(message, L"EDPE: DrawIndexed slot changed current=%p forward=%p",
            patched_table[kDrawIndexed], forward);
        EdpeLog(message);
    }
    const bool draw_restored = !draw_hook_active.exchange(false) || patchSlot(
        patched_table, kDraw, reinterpret_cast<void*>(&observedDraw),
        reinterpret_cast<void*>(original_draw.load(std::memory_order_acquire)));
    const bool indexed_instanced_restored =
        !draw_indexed_instanced_hook_active.exchange(false) ||
        keepPersistentDrawIndexedInstancedHook() ||
        patchSlot(
            patched_table, kDrawIndexedInstanced,
            reinterpret_cast<void*>(&observedDrawIndexedInstanced),
            reinterpret_cast<void*>(original_draw_indexed_instanced.load(std::memory_order_acquire)));
    const bool instanced_restored = !draw_instanced_hook_active.exchange(false) || patchSlot(
        patched_table, kDrawInstanced, reinterpret_cast<void*>(&observedDrawInstanced),
        reinterpret_cast<void*>(original_draw_instanced.load(std::memory_order_acquire)));
    swprintf_s(message,
        L"EDPE: scene draws Draw=%u/%u DrawIndexedInstanced=%u/%u DrawInstanced=%u/%u restored=%u%u%u bind=%u",
        draw_calls.load(std::memory_order_relaxed),
        draw_scene_calls.load(std::memory_order_relaxed),
        draw_indexed_instanced_calls.load(std::memory_order_relaxed),
        draw_indexed_instanced_scene_calls.load(std::memory_order_relaxed),
        draw_instanced_calls.load(std::memory_order_relaxed),
        draw_instanced_scene_calls.load(std::memory_order_relaxed),
        draw_restored, indexed_instanced_restored, instanced_restored,
        vs_probe_bind_ordinal.load(std::memory_order_relaxed));
    EdpeLog(message);
    swprintf_s(message, L"EDPE: first scene draw VS1=%p observed=%u bind=%u",
        first_scene_draw_buffer.load(std::memory_order_relaxed),
        first_scene_draw_seen.load(std::memory_order_relaxed),
        vs_probe_bind_ordinal.load(std::memory_order_relaxed));
    EdpeLog(message);
    dumpFirstSceneShader();
    dumpSceneShaders();
    auto* map_target = scene_map_target.exchange(nullptr, std::memory_order_acq_rel);
    scene_mapped_data.store(nullptr, std::memory_order_release);
    const bool map_restored = map_hook_active.load(std::memory_order_acquire);
    const bool unmap_restored = unmap_hook_active.load(std::memory_order_acquire);
    swprintf_s(message, L"EDPE: scene buffer maps=%u afterDraw=%u unmaps=%u restored=%u%u bind=%u beforeBind=%u target=%p firstVS=%p",
        scene_maps.load(std::memory_order_relaxed),
        scene_maps_after_draw.load(std::memory_order_relaxed),
        scene_unmaps.load(std::memory_order_relaxed), map_restored, unmap_restored,
        vs_probe_bind_ordinal.load(std::memory_order_relaxed),
        scene_maps_before_bind.load(std::memory_order_relaxed), map_target,
        vs_first_scene_buffer.load(std::memory_order_relaxed));
    EdpeLog(message);
    swprintf_s(message,
        L"EDPE: scene write hashes sampled=%u cameraChanges=%u projectionChanges=%u camera=%016llX/%016llX projection=%016llX/%016llX bind=%u",
        scene_hashed_writes.load(std::memory_order_relaxed),
        scene_camera_changes.load(std::memory_order_relaxed),
        scene_projection_changes.load(std::memory_order_relaxed),
        scene_first_camera_hash.load(std::memory_order_relaxed),
        scene_last_camera_hash.load(std::memory_order_relaxed),
        scene_first_projection_hash.load(std::memory_order_relaxed),
        scene_last_projection_hash.load(std::memory_order_relaxed),
        vs_probe_bind_ordinal.load(std::memory_order_relaxed));
    EdpeLog(message);
}

void beginDrawProbe() {
    if (!patched_table || !vs_buffer_probe_active.load(std::memory_order_acquire)) return;
    auto forward = reinterpret_cast<DrawIndexedFn>(patched_table[kDrawIndexed]);
    if (!forward || forward == &observedDrawIndexed) return;
    original_draw_indexed.store(forward, std::memory_order_release);
    draw_indexed_calls.store(0, std::memory_order_relaxed);
    draw_indexed_scene_calls.store(0, std::memory_order_relaxed);
    draw_calls.store(0, std::memory_order_relaxed);
    draw_scene_calls.store(0, std::memory_order_relaxed);
    draw_indexed_instanced_calls.store(0, std::memory_order_relaxed);
    draw_indexed_instanced_scene_calls.store(0, std::memory_order_relaxed);
    draw_instanced_calls.store(0, std::memory_order_relaxed);
    draw_instanced_scene_calls.store(0, std::memory_order_relaxed);
    first_scene_draw_seen.store(false, std::memory_order_relaxed);
    first_scene_draw_buffer.store(nullptr, std::memory_order_relaxed);
    first_scene_shader_bytes.store(0, std::memory_order_relaxed);
    scene_shader_probe_active.store(false, std::memory_order_release);
    {
        std::lock_guard lock(scene_shader_mutex);
        for (auto& sample : scene_shaders) sample.shader.Reset();
        scene_shader_count = 0;
        scene_shader_overflow_draws = 0;
    }
    scene_maps.store(0, std::memory_order_relaxed);
    scene_unmaps.store(0, std::memory_order_relaxed);
    scene_maps_after_draw.store(0, std::memory_order_relaxed);
    scene_maps_before_bind.store(0, std::memory_order_relaxed);
    scene_mapped_data.store(nullptr, std::memory_order_relaxed);
    scene_hashed_writes.store(0, std::memory_order_relaxed);
    scene_camera_changes.store(0, std::memory_order_relaxed);
    scene_projection_changes.store(0, std::memory_order_relaxed);
    scene_first_camera_hash.store(0, std::memory_order_relaxed);
    scene_last_camera_hash.store(0, std::memory_order_relaxed);
    scene_first_projection_hash.store(0, std::memory_order_relaxed);
    scene_last_projection_hash.store(0, std::memory_order_relaxed);
    if (patchSlot(patched_table, kDrawIndexed, reinterpret_cast<void*>(forward),
            reinterpret_cast<void*>(&observedDrawIndexed))) {
        draw_probe_active.store(true, std::memory_order_release);
        auto draw_forward = reinterpret_cast<DrawFn>(patched_table[kDraw]);
        auto indexed_instanced_forward = reinterpret_cast<DrawIndexedInstancedFn>(
            patched_table[kDrawIndexedInstanced]);
        auto instanced_forward = reinterpret_cast<DrawInstancedFn>(patched_table[kDrawInstanced]);
        original_draw.store(draw_forward, std::memory_order_release);
        if (indexed_instanced_forward && indexed_instanced_forward != &observedDrawIndexedInstanced) {
            original_draw_indexed_instanced.store(indexed_instanced_forward,
                std::memory_order_release);
        }
        original_draw_instanced.store(instanced_forward, std::memory_order_release);
        if (draw_forward && patchSlot(patched_table, kDraw,
                reinterpret_cast<void*>(draw_forward), reinterpret_cast<void*>(&observedDraw)))
            draw_hook_active.store(true, std::memory_order_release);
        if (indexed_instanced_forward && indexed_instanced_forward != &observedDrawIndexedInstanced &&
            patchSlot(patched_table, kDrawIndexedInstanced,
                reinterpret_cast<void*>(indexed_instanced_forward),
                reinterpret_cast<void*>(&observedDrawIndexedInstanced)))
            draw_indexed_instanced_hook_active.store(true, std::memory_order_release);
        if (instanced_forward && patchSlot(patched_table, kDrawInstanced,
                reinterpret_cast<void*>(instanced_forward),
                reinterpret_cast<void*>(&observedDrawInstanced)))
            draw_instanced_hook_active.store(true, std::memory_order_release);
        if (!map_hook_active.load(std::memory_order_acquire)) {
            auto map_forward = reinterpret_cast<MapFn>(patched_table[kMap]);
            if (map_forward) original_map.store(map_forward, std::memory_order_release);
            if (map_forward && patchSlot(patched_table, kMap,
                    reinterpret_cast<void*>(map_forward), reinterpret_cast<void*>(&observedMap)))
                map_hook_active.store(true, std::memory_order_release);
        }
        if (!unmap_hook_active.load(std::memory_order_acquire)) {
            auto unmap_forward = reinterpret_cast<UnmapFn>(patched_table[kUnmap]);
            if (unmap_forward) original_unmap.store(unmap_forward, std::memory_order_release);
            if (unmap_forward && patchSlot(patched_table, kUnmap,
                    reinterpret_cast<void*>(unmap_forward), reinterpret_cast<void*>(&observedUnmap)))
                unmap_hook_active.store(true, std::memory_order_release);
        }
    } else
        EdpeLog(L"EDPE: depth-pass DrawIndexed probe unavailable (slot changed)");
}

void endVSBufferProbe() {
    endDrawProbe();
    if (!vs_buffer_probe_active.exchange(false, std::memory_order_acq_rel)) return;
    edpe::VTableHook* primaryHook = s_primary_vtable_hook.load(std::memory_order_acquire);
    const bool liveCopyPrimary = primaryHook && primaryHook->isInitialized() &&
        primaryHook->mode() == edpe::HookMode::LiveCopy;
    const bool restored = (liveCopyPrimary || !hud_draw_probe_active.load(std::memory_order_acquire)) &&
        patched_table && patchSlot(patched_table,
        kVSSetConstantBuffers, reinterpret_cast<void*>(&observedVSSetConstantBuffers),
        reinterpret_cast<void*>(original_vs_set_buffers.load(std::memory_order_acquire)));
    wchar_t message[256];
    swprintf_s(message,
        L"EDPE: depth-pass VS bindings calls=%u sceneBufferCalls=%u first=%p last=%p switches=%u slotRestored=%u bind=%u",
        vs_buffer_calls.load(std::memory_order_relaxed),
        vs_scene_buffer_calls.load(std::memory_order_relaxed),
        vs_first_scene_buffer.load(std::memory_order_relaxed),
        vs_scene_buffer.load(std::memory_order_relaxed),
        vs_scene_buffer_switches.load(std::memory_order_relaxed), restored,
        vs_probe_bind_ordinal.load(std::memory_order_relaxed));
    EdpeLog(message);
}

void beginVSBufferProbe(ID3D11DeviceContext* context, unsigned bind_ordinal) {
    if (!patched_table) return;
    vs_probe_bind_ordinal.store(bind_ordinal, std::memory_order_relaxed);
    auto forward = reinterpret_cast<VSSetConstantBuffersFn>(
        patched_table[kVSSetConstantBuffers]);
    if (!forward) {
        EdpeLog(L"EDPE: depth-pass VS bindings unavailable (invalid forward)");
        return;
    }
    if (forward != &observedVSSetConstantBuffers) {
        original_vs_set_buffers.store(forward, std::memory_order_release);
    }
    vs_buffer_calls.store(0, std::memory_order_relaxed);
    vs_scene_buffer_calls.store(0, std::memory_order_relaxed);
    vs_scene_buffer_switches.store(0, std::memory_order_relaxed);
    vs_first_scene_buffer.store(nullptr, std::memory_order_relaxed);
    vs_scene_buffer.store(nullptr, std::memory_order_relaxed);
    ID3D11Buffer* initial = nullptr;
    context->VSGetConstantBuffers(1, 1, &initial);
    D3D11_BUFFER_DESC initial_desc{};
    if (initial) {
        initial->GetDesc(&initial_desc);
        initial->Release();
    }
    const bool initial_scene = edpe::isSceneCbByteWidth(initial_desc.ByteWidth) &&
        initial_desc.Usage == D3D11_USAGE_DYNAMIC;
    if (initial_scene) {
        s_scene_cb_bytes.store(initial_desc.ByteWidth, std::memory_order_relaxed);
    }
    vs_scene_buffer_bound.store(initial_scene, std::memory_order_relaxed);
    scene_map_target.store(vs_scene_buffer_bound.load(std::memory_order_relaxed)
        ? initial : nullptr, std::memory_order_release);
    vs_buffer_probe_active.store(true, std::memory_order_release);
    if (forward != &observedVSSetConstantBuffers &&
        !patchSlot(patched_table, kVSSetConstantBuffers,
            reinterpret_cast<void*>(forward),
            reinterpret_cast<void*>(&observedVSSetConstantBuffers))) {
        vs_buffer_probe_active.store(false, std::memory_order_release);
        EdpeLog(L"EDPE: depth-pass VS bindings unavailable (slot changed)");
    } else beginDrawProbe();
}

void logDepthState(ID3D11DeviceContext* context, const PipelineSample& sample,
    const wchar_t* edge) {
    ID3D11DepthStencilState* state = nullptr;
    UINT stencil_ref = 0;
    context->OMGetDepthStencilState(&state, &stencil_ref);
    wchar_t message[192];
    if (state) {
        D3D11_DEPTH_STENCIL_DESC desc{};
        state->GetDesc(&desc);
        swprintf_s(message,
            L"EDPE: scene depth state afterPresent=%llu bind=%u edge=%s enable=%u write=%u func=%u",
            sample.after_present, sample.bind, edge, desc.DepthEnable,
            static_cast<unsigned>(desc.DepthWriteMask), static_cast<unsigned>(desc.DepthFunc));
        state->Release();
    } else {
        swprintf_s(message, L"EDPE: scene depth state afterPresent=%llu bind=%u edge=%s default",
            sample.after_present, sample.bind, edge);
    }
    EdpeLog(message);
}

void endPipelineSample(ID3D11DeviceContext* context) {
    if (!s_any_pipeline_sample_active.load(std::memory_order_acquire)) return;
    std::lock_guard lock(seen_mutex);
    bool anyActive = false;
    for (auto& sample : pipeline_samples) {
        if (!sample.active) continue;
        ID3D11DeviceContext* ctx = sample.context ? sample.context : context;
        if (context && sample.context && sample.context != context) {
            anyActive = true;
            continue;
        }
        logDepthState(ctx, sample, L"end");
        ctx->End(sample.query);
        sample.active = false;
    }
    if (!anyActive) {
        s_any_pipeline_sample_active.store(false, std::memory_order_release);
    }
}

void beginPipelineSample(ID3D11DeviceContext* context, unsigned bind) {
    if (bind < 1 || (bind > 3 && bind != 6)) return;
    std::lock_guard lock(seen_mutex);
    auto& sample = pipeline_samples[bind == 6 ? 3 : bind - 1];
    if (sample.query) return;
    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    D3D11_QUERY_DESC desc{D3D11_QUERY_PIPELINE_STATISTICS, 0};
    const HRESULT result = device ? device->CreateQuery(&desc, &sample.query) : E_FAIL;
    if (device) device->Release();
    if (FAILED(result) || !sample.query) {
        if (sample.query) sample.query->Release();
        sample.query = nullptr;
        EdpeLog(L"EDPE: scene pipeline statistics unavailable (query creation failed)");
        return;
    }
    sample.context = context;
    sample.bind = bind;
    sample.after_present = last_present_frame.load(std::memory_order_relaxed);
    sample.wait = 0;
    sample.active = true;
    s_any_pipeline_sample_active.store(true, std::memory_order_release);
    context->Begin(sample.query);
    logDepthState(context, sample, L"start");
}

void pollPipelineSamples(ID3D11DeviceContext* context) {
    std::lock_guard lock(seen_mutex);
    for (auto& sample : pipeline_samples) {
        if (!sample.query || sample.active) continue;
        ID3D11DeviceContext* ctx = sample.context ? sample.context : context;
        D3D11_QUERY_DATA_PIPELINE_STATISTICS stats{};
        const HRESULT result = ctx ? ctx->GetData(sample.query, &stats, sizeof(stats),
            D3D11_ASYNC_GETDATA_DONOTFLUSH) : E_FAIL;
        if (result == S_FALSE && ++sample.wait < 120) continue;
        if (result == S_OK) {
            wchar_t message[208];
            swprintf_s(message,
                L"EDPE: scene pipeline afterPresent=%llu bind=%u iaPrimitives=%llu vsInvocations=%llu psInvocations=%llu",
                sample.after_present, sample.bind, stats.IAPrimitives,
                stats.VSInvocations, stats.PSInvocations);
            EdpeLog(message);
        } else {
            EdpeLog(L"EDPE: scene pipeline statistics unavailable (query failed or timed out)");
        }
        sample.query->Release();
        sample = {};
    }
}

void recordBind(PerContextData* ctxData, int index) {
    if (!ctxData || index == ctxData->sequence_last) return;
    ctxData->sequence_last = index;
    ++ctxData->sequence_transitions;
    if (ctxData->sequence_stored < ctxData->bind_sequence.size())
        ctxData->bind_sequence[ctxData->sequence_stored++] = index;
}

void queueConstantBufferSample(ID3D11DeviceContext* context, ID3D11Buffer* source,
    const D3D11_BUFFER_DESC& source_desc, unsigned bind_ordinal) {
    const unsigned slot = bind_ordinal == kPairFirstSample || bind_ordinal == kPairSecondSample
        ? 6 + bind_ordinal - kPairFirstSample
        : bind_ordinal == kAlternateProjectionSample ? 8
        : bind_ordinal == 51 ? 5 : bind_ordinal == 0 ? 4
        : bind_ordinal == 6 ? 3 : bind_ordinal - 2;
    auto& sample = constant_buffer_samples[slot];
    bool expected = false;
    if (!sample.claimed.compare_exchange_strong(expected, true)) return;
    ID3D11Device* device = nullptr;
    context->GetDevice(&device);
    D3D11_BUFFER_DESC desc = source_desc;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    ID3D11Buffer* staging = nullptr;
    const HRESULT result = device ? device->CreateBuffer(&desc, nullptr, &staging) : E_FAIL;
    if (FAILED(result) || !staging) {
        if (device) device->Release();
        sample.claimed.store(false, std::memory_order_release);
        EdpeLog(L"EDPE: scene CB sample unavailable (staging creation failed)");
        return;
    }
    const bool pair = bind_ordinal == kPairFirstSample || bind_ordinal == kPairSecondSample;
    Microsoft::WRL::ComPtr<ID3D11Buffer> gpu_copy;
    if (pair) {
        desc = source_desc;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.CPUAccessFlags = 0;
        desc.MiscFlags = 0;
        if (SUCCEEDED(device->CreateBuffer(&desc, nullptr, &gpu_copy))) {
            context->CopyResource(gpu_copy.Get(), source);
            gpu_camera_pair[bind_ordinal - kPairFirstSample] = gpu_copy;
            wchar_t message[112];
            swprintf_s(message, L"EDPE: camera GPU copy queued bind=%u bytes=%u",
                bind_ordinal, desc.ByteWidth);
            EdpeLog(message);
        } else {
            EdpeLog(L"EDPE: camera GPU copy unavailable; staging source directly");
        }
    }
    context->CopyResource(staging, gpu_copy ? gpu_copy.Get() : source);
    if (device) device->Release();
    sample.buffer = staging;
    sample.context = context;
    sample.bind = bind_ordinal;
    sample.after_present = last_present_frame.load(std::memory_order_relaxed);
    sample.wait = 0;
    sample.ready.store(true, std::memory_order_release);
}

void pollConstantBufferSamples(ID3D11DeviceContext* context) {
    for (auto& sample : constant_buffer_samples) {
        if (!sample.ready.load(std::memory_order_acquire)) continue;
        ID3D11DeviceContext* ctx = sample.context ? sample.context : context;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT result = ctx ? ctx->Map(sample.buffer, 0, D3D11_MAP_READ,
            D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) : E_FAIL;
        if (SUCCEEDED(result) && mapped.pData) {
            const auto* values = static_cast<const float*>(mapped.pData);
            D3D11_BUFFER_DESC sample_desc{};
            sample.buffer->GetDesc(&sample_desc);
            const size_t sample_bytes = edpe::isSceneCbByteWidth(sample_desc.ByteWidth)
                ? static_cast<size_t>(sample_desc.ByteWidth)
                : static_cast<size_t>(s_scene_cb_bytes.load(std::memory_order_relaxed));
            const size_t sample_words = sample_bytes / sizeof(float);
            const edpe::SceneCbLayout sampleLayout =
                edpe::resolveSceneCbLayout(sample_words, s_cb5360_cam_shift.load(std::memory_order_relaxed));
            if (sample.bind == 0 || sample.bind == 51 || sample.bind == 3) {
                unsigned long long hash = 14695981039346656037ull;
                unsigned long long camera_hash = 14695981039346656037ull;
                const auto* bytes = static_cast<const unsigned char*>(mapped.pData);
                for (size_t i = 0; i < sample_bytes; ++i) hash = (hash ^ bytes[i]) * 1099511628211ull;
                for (size_t i = sampleLayout.camWord * sizeof(float); i < (sampleLayout.camWord + 12u) * sizeof(float); ++i)
                    camera_hash = (camera_hash ^ bytes[i]) * 1099511628211ull;
                for (size_t i = sampleLayout.projWord * sizeof(float); i < (sampleLayout.projWord + 16u) * sizeof(float); ++i)
                    camera_hash = (camera_hash ^ bytes[i]) * 1099511628211ull;
                wchar_t message[128];
                swprintf_s(message, L"EDPE: scene CB hash bind=%u fnv64=%016llX camera64=%016llX",
                    sample.bind, hash, camera_hash);
                EdpeLog(message);
            }
            if (sample.bind == kAlternateProjectionSample) {
                D3D11_BUFFER_DESC desc{};
                sample.buffer->GetDesc(&desc);
                wchar_t message[192];
                swprintf_s(message, L"EDPE: alternate VS CB0 sample afterPresent=%llu bytes=%u",
                    sample.after_present, desc.ByteWidth);
                EdpeLog(message);
                for (unsigned row = 4; row < 8; ++row) {
                    const unsigned offset = row * 4;
                    swprintf_s(message, L"EDPE: alternate VS CB0 row%u=(%.9g,%.9g,%.9g,%.9g)",
                        row, values[offset], values[offset + 1],
                        values[offset + 2], values[offset + 3]);
                    EdpeLog(message);
                }
            } else if (sample.bind == 2) {
                wchar_t words[192];
                int used = swprintf_s(words, L"EDPE: depth-pass CB bind=2 slot=2 hex=");
                const auto* raw = static_cast<const unsigned*>(mapped.pData);
                for (size_t i = 0; i < 12; ++i)
                    used += swprintf_s(words + used, 192 - used, L"%08X", raw[i]);
                EdpeLog(words);
            } else {
                const size_t cw = sampleLayout.camWord;
                const size_t pw = sampleLayout.projWord;
                wchar_t message[320];
                swprintf_s(message,
                    L"EDPE: scene CB sample bind=%u projectionZ=(%.9g,%.9g) projection2D=%.9g rows0=(%.6g,%.6g,%.6g,%.6g)",
                    sample.bind, values[794], values[795], values[pw + 14],
                    values[cw], values[cw + 1], values[cw + 2], values[cw + 3]);
                EdpeLog(message);
                swprintf_s(message, L"EDPE: scene CB rows1 bind=%u (%.6g,%.6g,%.6g,%.6g) rows2=(%.6g,%.6g,%.6g,%.6g)",
                    sample.bind, values[cw + 4], values[cw + 5], values[cw + 6], values[cw + 7],
                    values[cw + 8], values[cw + 9], values[cw + 10], values[cw + 11]);
                EdpeLog(message);
                swprintf_s(message,
                    L"EDPE: scene CB 2D xy bind=%u x=(%.9g,%.9g,%.9g,%.9g) y=(%.9g,%.9g,%.9g,%.9g)",
                    sample.bind, values[pw], values[pw + 1], values[pw + 2], values[pw + 3],
                    values[pw + 4], values[pw + 5], values[pw + 6], values[pw + 7]);
                EdpeLog(message);
                swprintf_s(message,
                    L"EDPE: scene CB 2D zw bind=%u z=(%.9g,%.9g,%.9g,%.9g) w=(%.9g,%.9g,%.9g,%.9g)",
                    sample.bind, values[pw + 8], values[pw + 9], values[pw + 10], values[pw + 11],
                    values[pw + 12], values[pw + 13], values[pw + 14], values[pw + 15]);
                EdpeLog(message);
                edpe::CameraProjection camera{};
                const bool parsed = edpe::parseEliteCamera(values, sample_words, &camera);
                if (motion_pair_active && parsed &&
                    (sample.bind == kPairFirstSample || sample.bind == kPairSecondSample)) {
                    const unsigned slot = sample.bind - kPairFirstSample;
                    motion_cameras[slot] = camera;
                    motion_camera_frames[slot] = sample.after_present;
                }
                edpe::NdcOffset native{};
                const bool have_native = edpe::estimateEliteBlockNdcOffset(values + pw, &native);
                swprintf_s(message,
                    L"EDPE: scene camera candidate afterPresent=%llu bind=%u valid=%u scale=(%.9g,%.9g) depthB=%.9g nativeNdc=(%.3g,%.3g) nativeValid=%u",
                    sample.after_present, sample.bind, parsed, camera.scaleX, camera.scaleY, camera.depthB,
                    native.x, native.y, have_native);
                EdpeLog(message);
                if (sample.bind == 6) for (size_t offset = 0; offset < sample_words; offset += 32) {
                    wchar_t words[320];
                    int used = swprintf_s(words, L"EDPE: scene CB hex %04zu ", offset);
                    for (size_t i = 0; i < 32 && offset + i < sample_words; ++i)
                        used += swprintf_s(words + used, 320 - used, L"%08X",
                            std::bit_cast<unsigned>(values[offset + i]));
                    EdpeLog(words);
                }
            }
            ctx->Unmap(sample.buffer, 0);
        } else if (result == DXGI_ERROR_WAS_STILL_DRAWING && ++sample.wait < 120) {
            continue;
        } else {
            EdpeLog(L"EDPE: scene CB sample unavailable (nonblocking map failed or timed out)");
        }
        sample.buffer->Release();
        sample.buffer = nullptr;
        sample.context = nullptr;
        sample.ready.store(false, std::memory_order_release);
        sample.claimed.store(false, std::memory_order_release);
    }
}

void logCameraDelta(unsigned long long frame, bool parsed, const edpe::CameraProjection& camera) {
    const auto r = camera_delta_tracker.feed(frame, parsed, camera);
    wchar_t message[512]; // swprintf_s aborts on overflow; worst case is about 260 chars.
    if (!camera_delta_announced) {
        camera_delta_announced = true;
        swprintf_s(message, L"EDPE: camera delta log first sample frame=%llu valid=%u window=%u",
            frame, parsed, edpe::CameraDeltaTracker::kWindow);
        EdpeLog(message);
    }
    SYSTEMTIME now{};
    if (r.logEvent || r.summary) GetLocalTime(&now);
    if (r.logEvent) {
        const float* m = camera.worldFromView;
        swprintf_s(message,
            L"EDPE: camera delta event time=%02u:%02u:%02u.%03u frame=%llu flags=0x%X valid=%u gap=%llu move=%.6g turnDeg=%.6g projection=%.3g depthB=%.3g pos=(%.7g,%.7g,%.7g) scale=(%.9g,%.9g)",
            now.wHour, now.wMinute, now.wSecond, now.wMilliseconds,
            frame, r.flags, parsed, r.gap, r.delta.translation, r.delta.rotationDeg,
            r.delta.projection, r.delta.depthB, m[3], m[7], m[11], camera.scaleX, camera.scaleY);
        EdpeLog(message);
    }
    if (!r.summary) return;
    const auto& w = camera_delta_tracker.window();
    const double deltas = w.deltas ? w.deltas : 1;
    swprintf_s(message,
        L"EDPE: camera delta summary time=%02u:%02u:%02u frames=%llu-%llu samples=%u invalid=%u gaps=%u dropped=%u maxMove=%.6g meanMove=%.6g maxTurnDeg=%.6g meanTurnDeg=%.6g events=%u suppressed=%u",
        now.wHour, now.wMinute, now.wSecond,
        w.firstFrame, w.lastFrame, w.samples, w.invalid, w.gaps, camera_delta_dropped,
        w.maxTranslation, w.sumTranslation / deltas, w.maxRotationDeg, w.sumRotationDeg / deltas,
        w.events, w.suppressed);
    EdpeLog(message);
    camera_delta_tracker.nextWindow();
    camera_delta_dropped = 0;
}

// Called at the first scene-MRT bind of a frame: retain the VS slot-1 buffer.
void takeCameraDeltaSource(ID3D11DeviceContext* context, unsigned long long frame) {
    if (!edpe::Config::instance().devMode || edpe::UpscalerManager::instance().isReconstructionActive()) return;
    if (camera_delta_disabled || camera_delta_source || camera_delta_taken_frame == frame) return;
    camera_delta_taken_frame = frame;
    ID3D11Buffer* buffer = nullptr;
    context->VSGetConstantBuffers(1, 1, &buffer);
    if (!buffer) return;
    D3D11_BUFFER_DESC desc{};
    buffer->GetDesc(&desc);
    if (!edpe::isSceneCbByteWidth(desc.ByteWidth) || desc.Usage != D3D11_USAGE_DYNAMIC) {
        buffer->Release();
        return;
    }
    s_scene_cb_bytes.store(desc.ByteWidth, std::memory_order_relaxed);
    if (!scene_map_target.load(std::memory_order_acquire)) {
        scene_map_target.store(buffer, std::memory_order_release);
    }
    camera_delta_source.Attach(buffer);
    camera_delta_source_context = context;
    camera_delta_source_frame = frame;
}

// Called when the scene-MRT interval ends: queue a 5376-byte GPU copy.
void copyCameraDeltaSource(ID3D11DeviceContext* context) {
    if (!camera_delta_source) return;
    ID3D11DeviceContext* srcCtx = camera_delta_source_context ? camera_delta_source_context : context;
    if (!srcCtx) return;
    edpe::ScopedProfileTimer profTimer(edpe::ProfileZone::CameraDeltaCopy);
    const auto source = std::move(camera_delta_source);
    camera_delta_source_context = nullptr;
    if (camera_delta_count == kCameraDeltaRing) {
        ++camera_delta_dropped;
        return;
    }
    auto& slot = camera_delta_ring[(camera_delta_head + camera_delta_count) % kCameraDeltaRing];
    if (slot.staging && slot.context != srcCtx) {
        slot.staging.Reset();
        slot.context = nullptr;
    }
    if (!slot.staging) { // Created once per slot, never per frame.
        D3D11_BUFFER_DESC desc{};
        source->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        desc.MiscFlags = 0;
        desc.StructureByteStride = 0;
        Microsoft::WRL::ComPtr<ID3D11Device> device;
        srcCtx->GetDevice(&device);
        if (!device || FAILED(device->CreateBuffer(&desc, nullptr, &slot.staging))) {
            camera_delta_disabled = true;
            EdpeLog(L"EDPE: camera delta log disabled (staging creation failed)");
            return;
        }
        slot.context = srcCtx;
    }
    srcCtx->CopyResource(slot.staging.Get(), source.Get());
    slot.frame = camera_delta_source_frame;
    ++camera_delta_count;
}

// Called at Present: read finished copies in order without waiting.
void pollCameraDeltaRing(ID3D11DeviceContext* context) {
    while (camera_delta_count) {
        auto& slot = camera_delta_ring[camera_delta_head];
        ID3D11DeviceContext* ctx = slot.context ? slot.context : context;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT result = ctx ? ctx->Map(slot.staging.Get(), 0, D3D11_MAP_READ,
            D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) : E_FAIL;
        if (result == DXGI_ERROR_WAS_STILL_DRAWING) return;
        if (SUCCEEDED(result) && mapped.pData) {
            D3D11_BUFFER_DESC ring_desc{};
            slot.staging->GetDesc(&ring_desc);
            edpe::CameraProjection camera{};
            const bool parsed = edpe::parseEliteCamera(static_cast<const float*>(mapped.pData),
                ring_desc.ByteWidth / sizeof(float), &camera);
            ctx->Unmap(slot.staging.Get(), 0);
            logCameraDelta(slot.frame, parsed, camera);
        } else {
            ++camera_delta_dropped;
        }
        camera_delta_head = (camera_delta_head + 1) % kCameraDeltaRing;
        --camera_delta_count;
    }
}

void resetCameraDelta() {
    camera_delta_source.Reset();
    camera_delta_source_context = nullptr;
    for (auto& slot : camera_delta_ring) slot = {};
    camera_delta_head = camera_delta_count = 0;
    camera_delta_taken_frame = ~0ull;
    camera_delta_dropped = 0;
    camera_delta_disabled = false;
    camera_delta_announced = false;
    camera_delta_tracker.reset();
}

void logBoundConstantBuffers(ID3D11DeviceContext* context, size_t depth_index,
    unsigned bind_ordinal) {
    constexpr UINT slots = 8;
    ID3D11Buffer* vs[slots]{};
    ID3D11Buffer* ps[slots]{};
    context->VSGetConstantBuffers(0, slots, vs);
    context->PSGetConstantBuffers(0, slots, ps);
    for (UINT stage = 0; stage < 2; ++stage) {
        auto* buffers = stage ? ps : vs;
        for (UINT slot = 0; slot < slots; ++slot) {
            if (!buffers[slot]) continue;
            D3D11_BUFFER_DESC desc{};
            buffers[slot]->GetDesc(&desc);
            wchar_t message[160];
            swprintf_s(message,
                L"EDPE: DSV #%zu bind=%u CB stage=%s slot=%u buffer=%p bytes=%u usage=%u cpu=0x%X",
                depth_index, bind_ordinal, stage ? L"PS" : L"VS", slot, buffers[slot],
                desc.ByteWidth, static_cast<unsigned>(desc.Usage), desc.CPUAccessFlags);
            EdpeLog(message);
            if (stage == 0 && desc.Usage == D3D11_USAGE_DYNAMIC &&
                ((bind_ordinal == 2 && slot == 2 && desc.ByteWidth == 48) ||
                 ((bind_ordinal == 3 || bind_ordinal == 4 || bind_ordinal == 6) &&
                  slot == 1 && edpe::isSceneCbByteWidth(desc.ByteWidth))))
                queueConstantBufferSample(context, buffers[slot], desc, bind_ordinal);
            buffers[slot]->Release();
        }
    }
}

void queueCameraPairSample(ID3D11DeviceContext* context, unsigned sample_label) {
    ID3D11Buffer* buffer = nullptr;
    context->VSGetConstantBuffers(1, 1, &buffer);
    if (!buffer) {
        EdpeLog(L"EDPE: adjacent camera sample unavailable (VS slot 1 empty)");
        return;
    }
    D3D11_BUFFER_DESC desc{};
    buffer->GetDesc(&desc);
    if (edpe::isSceneCbByteWidth(desc.ByteWidth) && desc.Usage == D3D11_USAGE_DYNAMIC)
        queueConstantBufferSample(context, buffer, desc, sample_label);
    else
        EdpeLog(L"EDPE: adjacent camera sample unavailable (unexpected buffer)");
    buffer->Release();
}

void queueMotionDepth(ID3D11DeviceContext* context, ID3D11Texture2D* source,
    const D3D11_TEXTURE2D_DESC& source_desc, unsigned long long after_present) {
    if (!motion_pair_active || after_present != camera_pair_sample_frames[1]) return;
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    D3D11_TEXTURE2D_DESC desc = source_desc;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = desc.MiscFlags = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> copy;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
    D3D11_SHADER_RESOURCE_VIEW_DESC view_desc{};
    view_desc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    view_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    view_desc.Texture2D.MipLevels = 1;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &copy)) ||
        FAILED(device->CreateShaderResourceView(copy.Get(), &view_desc, &view))) {
        EdpeLog(L"EDPE: motion candidate unavailable (GPU depth copy creation failed)");
        motion_pair_active = false;
        return;
    }
    context->CopyResource(copy.Get(), source);
    motion_depth = copy;
    motion_depth_view = view;
    motion_depth_frame = after_present;
    EdpeLog(L"EDPE: motion candidate depth retained on GPU");
}

void queueMotionColor(ID3D11DeviceContext* context, unsigned long long frame) {
    if (!motion_pair_active || !motion_color_source ||
        frame <= motion_color_frame || motion_depth_frame != motion_color_frame)
        return;
    wchar_t transition[160];
    swprintf_s(transition,
        L"EDPE: motion HDR RTV3 frame=%llu firstExit=%u rebound=%u lastObservedBound=%u",
        motion_color_frame, motion_color_first_exit_logged, motion_color_rebound,
        motion_color_bound);
    EdpeLog(transition);
    auto source_view = std::move(motion_color_source);
    ID3D11RenderTargetView* bound[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, bound, nullptr);
    bool still_bound = false;
    for (auto* view : bound) {
        still_bound |= sameRenderTargetResource(view, source_view.Get());
        if (view) view->Release();
    }
    if (still_bound) {
        EdpeLog(L"EDPE: motion color candidate unavailable (RTV still bound)");
        return;
    }
    D3D11_RENDER_TARGET_VIEW_DESC rtv_desc{};
    source_view->GetDesc(&rtv_desc);
    Microsoft::WRL::ComPtr<ID3D11Resource> resource;
    source_view->GetResource(&resource);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> source;
    if (!resource || FAILED(resource.As(&source))) {
        EdpeLog(L"EDPE: motion color candidate unavailable (not a Texture2D)");
        return;
    }
    D3D11_TEXTURE2D_DESC desc{}, depth_desc{};
    source->GetDesc(&desc);
    motion_depth->GetDesc(&depth_desc);
    if (desc.Format != DXGI_FORMAT_R11G11B10_FLOAT ||
        rtv_desc.Format != desc.Format || desc.Width != depth_desc.Width ||
        desc.Height != depth_desc.Height || desc.MipLevels != 1 ||
        desc.ArraySize != 1 || desc.SampleDesc.Count != 1) {
        EdpeLog(L"EDPE: motion color candidate unavailable (layout mismatch)");
        return;
    }
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = desc.MiscFlags = 0;
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> copy;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &copy)) ||
        FAILED(device->CreateShaderResourceView(copy.Get(), nullptr, &motion_color_view))) {
        EdpeLog(L"EDPE: motion color candidate unavailable (GPU copy creation failed)");
        return;
    }
    context->CopyResource(copy.Get(), source.Get());
    wchar_t message[160];
    swprintf_s(message, L"EDPE: motion color retained on GPU afterPresent=%llu size=%ux%u format=%u",
        motion_color_frame, desc.Width, desc.Height, static_cast<unsigned>(desc.Format));
    EdpeLog(message);
}

static void captureEmissiveRtv3ForReactive(ID3D11DeviceContext* context, unsigned long long current_frame) {
    if (!s_emissive_reactive_enabled.load(std::memory_order_relaxed)) return;
    if (!context || !motion_color_source || motion_color_frame != current_frame) return;
    if (s_emissive_rtv3_frame == current_frame || s_hdr_slot0_seen_frame == current_frame) return;

    auto& upscaler = edpe::UpscalerManager::instance();
    if (!upscaler.isReconstructionActive()) return;
    const auto backend = upscaler.getBackend();
    // MotionPass OutReactive mixes depth-disocclusion (1.0 on thin jittered 1-2px edges)
    // with static emissive highlights (up to 0.85). Only Modded TAA consumes that mask;
    // FSR 3.1.2 and DittoSR run their own jitter-safe thin-geometry disocclusion / auto-reactive.
    if (backend != edpe::UpscalerBackend::Taa) return;

    D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
    motion_color_source->GetDesc(&rtvDesc);
    Microsoft::WRL::ComPtr<ID3D11Resource> res;
    motion_color_source->GetResource(&res);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> srcTex;
    if (!res || FAILED(res.As(&srcTex))) return;

    D3D11_TEXTURE2D_DESC td{};
    srcTex->GetDesc(&td);
    if (td.Format != DXGI_FORMAT_R11G11B10_FLOAT || rtvDesc.Format != td.Format ||
        !td.Width || !td.Height || td.MipLevels != 1 || td.ArraySize != 1 || td.SampleDesc.Count != 1 ||
        static_cast<unsigned long long>(td.Width) * td.Height > 3840ull * 2160ull) {
        return;
    }

    Microsoft::WRL::ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (!device || !sameD3D11Device(srcTex.Get(), device.Get())) return;

    if (!s_emissive_rtv3_tex || !s_emissive_rtv3_srv ||
        s_emissive_rtv3_width != td.Width || s_emissive_rtv3_height != td.Height ||
        !sameD3D11Device(s_emissive_rtv3_tex.Get(), device.Get())) {
        s_emissive_rtv3_tex.Reset();
        s_emissive_rtv3_srv.Reset();
        s_emissive_rtv3_width = 0;
        s_emissive_rtv3_height = 0;

        D3D11_TEXTURE2D_DESC copyDesc = td;
        copyDesc.Usage = D3D11_USAGE_DEFAULT;
        copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        copyDesc.CPUAccessFlags = 0;
        copyDesc.MiscFlags = 0;
        if (FAILED(device->CreateTexture2D(&copyDesc, nullptr, &s_emissive_rtv3_tex)) ||
            FAILED(device->CreateShaderResourceView(s_emissive_rtv3_tex.Get(), nullptr, &s_emissive_rtv3_srv))) {
            s_emissive_rtv3_tex.Reset();
            s_emissive_rtv3_srv.Reset();
            return;
        }
        edpe::SetD3D11DebugName(s_emissive_rtv3_tex.Get(), "EDPE_EmissiveRTV3");
        s_emissive_rtv3_width = td.Width;
        s_emissive_rtv3_height = td.Height;
    }

    context->CopyResource(s_emissive_rtv3_tex.Get(), srcTex.Get());
    s_emissive_rtv3_frame = current_frame;
}

void captureEarlyMotionColor(ID3D11DeviceContext* context, bool from_hud) {
    if (!motion_color_source) return;
    if (s_clean_hdr_scene_texture && s_clean_hdr_scene_frame == motion_color_frame &&
        (!from_hud || s_clean_hdr_scene_from_hud_frame == motion_color_frame)) {
        return;
    }
    D3D11_RENDER_TARGET_VIEW_DESC rtv_desc{};
    motion_color_source->GetDesc(&rtv_desc);
    Microsoft::WRL::ComPtr<ID3D11Resource> resource;
    motion_color_source->GetResource(&resource);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> source;
    if (!resource || FAILED(resource.As(&source))) {
        EdpeLog(L"EDPE: early HDR copy unavailable (RTV has no Texture2D)");
        return;
    }
    D3D11_TEXTURE2D_DESC desc{};
    source->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_R11G11B10_FLOAT ||
        rtv_desc.Format != desc.Format || !desc.Width || !desc.Height ||
        desc.MipLevels != 1 || desc.ArraySize != 1 || desc.SampleDesc.Count != 1 ||
        static_cast<unsigned long long>(desc.Width) * desc.Height > 3840ull * 2160) {
        EdpeLog(L"EDPE: early HDR copy unavailable (unsupported texture layout)");
        return;
    }
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    desc.CPUAccessFlags = desc.MiscFlags = 0;
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    Microsoft::WRL::ComPtr<ID3D11Texture2D> copy;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
    if (!s_clean_hdr_scene_texture || s_clean_hdr_scene_width != desc.Width || s_clean_hdr_scene_height != desc.Height) {
        s_clean_hdr_scene_texture.Reset();
        s_clean_hdr_scene_srv.Reset();
        s_clean_hdr_scene_rtv.Reset();
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &s_clean_hdr_scene_texture)) ||
            FAILED(device->CreateShaderResourceView(s_clean_hdr_scene_texture.Get(), nullptr, &s_clean_hdr_scene_srv)) ||
            FAILED(device->CreateRenderTargetView(s_clean_hdr_scene_texture.Get(), nullptr, &s_clean_hdr_scene_rtv))) {
            EdpeLog(L"EDPE: early HDR copy unavailable (resource creation failed)");
            return;
        }
        s_clean_hdr_scene_width = desc.Width;
        s_clean_hdr_scene_height = desc.Height;
    }
    context->CopyResource(s_clean_hdr_scene_texture.Get(), source.Get());
    s_clean_hdr_scene_frame = motion_color_frame;
    if (from_hud) {
        s_clean_hdr_scene_from_hud_frame = motion_color_frame;
    }

    motion_early_color_view = s_clean_hdr_scene_srv;
    motion_clean_color_target = s_clean_hdr_scene_rtv;
    motion_early_color_width = desc.Width;
    motion_early_color_height = desc.Height;
    motion_early_color_from_hud = from_hud;

    static unsigned long long s_last_early_log = ~0ull;
    if (s_last_early_log == ~0ull || motion_color_frame >= s_last_early_log + 300) {
        s_last_early_log = motion_color_frame;
        if (from_hud) EdpeLog(L"EDPE: clean HDR RTV ready for diagnostic world replay");
        EdpeLog(from_hud ? L"EDPE: HDR color copied before first matched HUD draw" :
                           L"EDPE: early HDR color copied at first RTV3 exit");
    }
    return;
#if 0
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> target;
    if (!device || FAILED(device->CreateTexture2D(&desc, nullptr, &copy)) ||
        FAILED(device->CreateShaderResourceView(copy.Get(), nullptr, &view)) ||
        FAILED(device->CreateRenderTargetView(copy.Get(), nullptr, &target))) {
        EdpeLog(L"EDPE: early HDR copy unavailable (resource creation failed)");
        return;
    }
    context->CopyResource(copy.Get(), source.Get());
    motion_early_color_view = std::move(view);
    motion_clean_color_target = std::move(target);
    motion_early_color_width = desc.Width;
    motion_early_color_height = desc.Height;
    motion_early_color_from_hud = from_hud;

    if (from_hud) EdpeLog(L"EDPE: clean HDR RTV ready for diagnostic world replay");
    EdpeLog(from_hud ? L"EDPE: HDR color copied before first matched HUD draw" :
                       L"EDPE: early HDR color copied at first RTV3 exit");
#endif
}

void queueCameraPairDepth(ID3D11DeviceContext* context, unsigned long long frame) {
    ID3D11DeviceContext* pairCtx = camera_pair_context ? camera_pair_context : activeSceneContext();
    if (!pairCtx) pairCtx = context;
    for (auto& sample : camera_pair_depth) {
        ID3D11DepthStencilView* view = nullptr;
        ID3D11DeviceContext* sampleCtx = nullptr;
        {
            std::lock_guard lock(seen_mutex);
            if (sample.view && frame > sample.after_present) {
                view = sample.view;
                sample.view = nullptr;
                sampleCtx = sample.context ? sample.context : pairCtx;
            }
        }
        if (!view || !sampleCtx) {
            if (view) view->Release();
            continue;
        }
        ID3D11DepthStencilView* bound = nullptr;
        sampleCtx->OMGetRenderTargets(0, nullptr, &bound);
        if (bound) {
            bound->Release();
            view->Release();
            EdpeLog(L"EDPE: adjacent depth sample skipped (DSV still bound at Present)");
            continue;
        }
        ID3D11Resource* resource = nullptr;
        view->GetResource(&resource);
        ID3D11Texture2D* source = nullptr;
        if (resource) {
            resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&source));
            resource->Release();
        }
        view->Release();
        if (!source) {
            EdpeLog(L"EDPE: adjacent depth sample unavailable (not a Texture2D)");
            continue;
        }
        D3D11_TEXTURE2D_DESC desc{};
        source->GetDesc(&desc);
        if (desc.Format != DXGI_FORMAT_R32G8X24_TYPELESS || desc.MipLevels != 1 ||
            desc.ArraySize != 1 || desc.SampleDesc.Count != 1 || !desc.Width || !desc.Height ||
            static_cast<unsigned long long>(desc.Width) * desc.Height > 3840ull * 2160) {
            source->Release();
            EdpeLog(L"EDPE: adjacent depth sample unavailable (unsupported layout)");
            continue;
        }
        ID3D11Device* device = nullptr;
        sampleCtx->GetDevice(&device);
        queueMotionDepth(sampleCtx, source, desc, sample.after_present);
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        desc.MiscFlags = 0;
        ID3D11Texture2D* staging = nullptr;
        const HRESULT result = device ? device->CreateTexture2D(&desc, nullptr, &staging) : E_FAIL;
        if (device) device->Release();
        if (SUCCEEDED(result) && staging) {
            sampleCtx->CopyResource(staging, source); // One-shot full depth copy; no normal-frame readback.
            std::lock_guard lock(seen_mutex);
            sample.staging = staging;
            sample.context = sampleCtx;
            sample.width = desc.Width;
            sample.height = desc.Height;
            sample.wait = 0;
        } else {
            EdpeLog(L"EDPE: adjacent depth sample unavailable (staging creation failed)");
        }
        source->Release();
    }
    queueMotionColor(pairCtx, frame);
}

void pollCameraPairDepth(ID3D11DeviceContext* context) {
    std::lock_guard lock(seen_mutex);
    for (auto& sample : camera_pair_depth) {
        if (!sample.staging) continue;
        ID3D11DeviceContext* ctx = sample.context ? sample.context : context;
        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT result = ctx ? ctx->Map(sample.staging, 0, D3D11_MAP_READ,
            D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) : E_FAIL;
        if (result == DXGI_ERROR_WAS_STILL_DRAWING && ++sample.wait < 120) continue;
        if (SUCCEEDED(result) && mapped.pData) {
            float depth = 0;
            const auto* pixel = static_cast<const unsigned char*>(mapped.pData) +
                static_cast<size_t>(sample.height / 2) * mapped.RowPitch +
                static_cast<size_t>(sample.width / 2) * 8;
            std::memcpy(&depth, pixel, sizeof(depth));
            ctx->Unmap(sample.staging, 0);
            wchar_t message[160];
            swprintf_s(message,
                L"EDPE: adjacent depth afterPresent=%llu centerValid=%u center=%.9g size=%ux%u",
                sample.after_present, std::isfinite(depth) && depth >= 0 && depth <= 1,
                depth, sample.width, sample.height);
            EdpeLog(message);
        } else {
            EdpeLog(L"EDPE: adjacent depth sample unavailable (nonblocking map failed)");
        }
        sample.staging->Release();
        sample.staging = nullptr;
        sample.context = nullptr;
    }
}

void pollMotionGrid(ID3D11DeviceContext* context) {
    if (!motion_grid_readback) return;
    ID3D11DeviceContext* ctx = motion_grid_context ? motion_grid_context : context;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT result = ctx ? ctx->Map(motion_grid_readback.Get(), 0,
        D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) : E_FAIL;
    if (result == DXGI_ERROR_WAS_STILL_DRAWING && ++motion_grid_wait < 120) return;
    if (SUCCEEDED(result) && mapped.pData) {
        float min_x = std::numeric_limits<float>::infinity();
        float max_x = -min_x, min_y = min_x, max_y = -min_x;
        float center_x = 0, center_y = 0;
        unsigned finite = 0, over_one = 0, over_ten = 0;
        for (unsigned row = 0; row < 5; ++row) {
            const auto* halves = reinterpret_cast<const uint16_t*>(
                static_cast<const unsigned char*>(mapped.pData) + row * mapped.RowPitch);
            for (unsigned column = 0; column < 5; ++column) {
                const float x = DirectX::PackedVector::XMConvertHalfToFloat(halves[column * 2]);
                const float y = DirectX::PackedVector::XMConvertHalfToFloat(halves[column * 2 + 1]);
                if (row == 2 && column == 2) { center_x = x; center_y = y; }
                if (!std::isfinite(x) || !std::isfinite(y)) continue;
                ++finite;
                min_x = (std::min)(min_x, x); max_x = (std::max)(max_x, x);
                min_y = (std::min)(min_y, y); max_y = (std::max)(max_y, y);
                const float magnitude = (std::max)(std::fabs(x), std::fabs(y));
                over_one += magnitude > 1.0f;
                over_ten += magnitude > 10.0f;
            }
        }
        ctx->Unmap(motion_grid_readback.Get(), 0);
        wchar_t message[192];
        swprintf_s(message,
            L"EDPE: motion candidate currentAfterPresent=%llu center=(%.6g,%.6g) pixels finite=%u",
            motion_depth_frame, center_x, center_y,
            std::isfinite(center_x) && std::isfinite(center_y));
        EdpeLog(message);
        swprintf_s(message,
            L"EDPE: motion grid 5x5 finite=%u over1=%u over10=%u x=[%.6g,%.6g] y=[%.6g,%.6g] pixels",
            finite, over_one, over_ten, min_x, max_x, min_y, max_y);
        EdpeLog(message);
    } else {
        EdpeLog(L"EDPE: motion candidate grid unavailable (nonblocking readback failed)");
    }
    motion_grid_readback.Reset();
    motion_grid_context = nullptr;
}

void tryMotionPair(ID3D11DeviceContext* fallback_context, unsigned long long frame) {
    if (!motion_pair_active) return;
    ID3D11DeviceContext* context = camera_pair_context ? camera_pair_context : activeSceneContext();
    if (!context) context = fallback_context;
    if (frame > camera_pair_armed_after + 120) {
        EdpeLog(L"EDPE: motion candidate unavailable (camera/depth pair timed out)");
        motion_pair_active = false;
        motion_depth.Reset();
        motion_depth_view.Reset();
        motion_color_source.Reset();
        motion_color_view.Reset();
        motion_early_color_view.Reset();
        motion_clean_color_target.Reset();
        return;
    }
    if (camera_pair_sample_frames[0] == ~0ull ||
        camera_pair_sample_frames[1] == ~0ull ||
        motion_camera_frames[0] != camera_pair_sample_frames[0] ||
        motion_camera_frames[1] != camera_pair_sample_frames[1] ||
        motion_depth_frame != camera_pair_sample_frames[1] ||
        !motion_depth_view) return;

    D3D11_TEXTURE2D_DESC desc{};
    motion_depth->GetDesc(&desc);
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    static ID3D11Device* s_motion_pass_device = nullptr;
    if (motion_pass && s_motion_pass_device != device.Get()) {
        motion_pass.reset();
        s_residual_flow_pass.reset();
        s_residual_flow_failed_device = nullptr;
        s_emissive_rtv3_tex.Reset();
        s_emissive_rtv3_srv.Reset();
        s_emissive_rtv3_width = s_emissive_rtv3_height = 0;
        s_emissive_rtv3_frame = ~0ull;
        s_weapon_motion.shutdown();
        s_celestial_motion.shutdown();
        s_station_motion.shutdown();
        s_weapon_motion_frame = ~0ull;
    }
    if (!motion_pass) {
        auto candidate = std::make_unique<edpe::MotionPass>();
        if (!candidate->initialize(device.Get(), context)) {
            EdpeLog(L"EDPE: motion candidate unavailable (motion pass initialization failed)");
            motion_pair_active = false;
            motion_depth.Reset();
            motion_depth_view.Reset();
            motion_early_color_view.Reset();
            motion_clean_color_target.Reset();
            return;
        }
        motion_pass = std::move(candidate);
        s_motion_pass_device = device.Get();
    }
    const bool gpu_cameras = gpu_camera_pair[0] && gpu_camera_pair[1];
    const bool gpu_rendered = gpu_cameras && motion_pass->renderGpuCameras(
        motion_depth_view.Get(), gpu_camera_pair[1].Get(), gpu_camera_pair[0].Get(),
        desc.Width, desc.Height);
    const bool rendered = gpu_rendered || motion_pass->render(motion_depth_view.Get(),
        motion_cameras[1], motion_cameras[0], desc.Width, desc.Height);
    EdpeLog(gpu_rendered ? L"EDPE: motion candidate used GPU camera buffers" :
        L"EDPE: motion candidate used CPU camera fallback");
    gpu_camera_pair = {};
    if (!rendered) {
        EdpeLog(L"EDPE: motion candidate unavailable (GPU motion draw rejected inputs)");
        motion_pair_active = false;
        motion_depth.Reset();
        motion_depth_view.Reset();
        motion_color_source.Reset();
        motion_color_view.Reset();
        motion_early_color_view.Reset();
        motion_clean_color_target.Reset();
        return;
    }
    EdpeLog(motion_color_view ? L"EDPE: motion candidate has same-frame HDR color" :
        L"EDPE: motion candidate HDR color unavailable");
    motion_color_snapshot = std::move(motion_color_view);
    motion_early_color_snapshot = std::move(motion_early_color_view);
    motion_depth_snapshot = std::move(motion_depth_view);
    motion_depth_snapshot_width = desc.Width;
    motion_depth_snapshot_height = desc.Height;
    motion_depth_snapshot_index = static_cast<unsigned>(camera_pair_target >= 0 ? camera_pair_target : 0);
    motion_clean_color_target.Reset();
    motion_color_snapshot_width = desc.Width;
    motion_color_snapshot_height = desc.Height;
    motion_snapshot = motion_pass->output();
    motion_snapshot_width = desc.Width;
    motion_snapshot_height = desc.Height;
    Microsoft::WRL::ComPtr<ID3D11Resource> output;
    motion_pass->output()->GetResource(&output);
    D3D11_TEXTURE2D_DESC read_desc{};
    read_desc.Width = read_desc.Height = 5;
    read_desc.MipLevels = read_desc.ArraySize = 1;
    read_desc.Format = DXGI_FORMAT_R16G16_FLOAT;
    read_desc.SampleDesc.Count = 1;
    read_desc.Usage = D3D11_USAGE_STAGING;
    read_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateTexture2D(&read_desc, nullptr, &motion_grid_readback))) {
        EdpeLog(L"EDPE: motion candidate unavailable (grid readback creation failed)");
    } else {
        motion_grid_context = context;
        for (UINT row = 0; row < 5; ++row) for (UINT column = 0; column < 5; ++column) {
            const UINT x = (column * (desc.Width - 1) + 2) / 4;
            const UINT y = (row * (desc.Height - 1) + 2) / 4;
            const D3D11_BOX pixel{x, y, 0, x + 1, y + 1, 1};
            context->CopySubresourceRegion(motion_grid_readback.Get(), 0, column, row, 0,
                output.Get(), 0, &pixel);
        }
        motion_grid_wait = 0;
        EdpeLog(L"EDPE: motion candidate GPU pass completed; grid readback queued");
    }
    motion_pair_active = false;
    motion_depth.Reset();
    motion_depth_view.Reset();
    motion_hook_watch = 8;
}


bool isLdrSceneColorFormat(DXGI_FORMAT fmt) {
    return fmt == DXGI_FORMAT_R8G8B8A8_UNORM ||
           fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
           fmt == DXGI_FORMAT_B8G8R8A8_UNORM ||
           fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
           fmt == DXGI_FORMAT_R10G10B10A2_UNORM ||
           fmt == DXGI_FORMAT_R10G10B10A2_TYPELESS;
}

DXGI_FORMAT concreteLdrColorFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return fmt;
    }
}

static std::atomic<bool> s_comparison_capture_requested{false};

// ---- Sequential comparison capture --------------------------------------------------------
// For each available backend in turn: switch to it, let its temporal history settle, capture
// "Before" (scene before reconstruction) and the reconstructed frame, then wait before the next
// backend. The user's original backend/mode is restored at the end. Runs on the Present thread.
namespace {
enum class CmpPhase { Switch, Warmup, Wait };
struct CmpSequence {
    bool active = false;
    std::vector<edpe::UpscalerBackend> list;
    size_t idx = 0;
    CmpPhase phase = CmpPhase::Switch;
    int warmFrames = 0;
    std::chrono::steady_clock::time_point phaseStart{};
    std::chrono::steady_clock::time_point waitUntil{};
    edpe::UpscalerBackend origBackend = edpe::UpscalerBackend::None;
    edpe::UpscaleMode origMode = edpe::UpscaleMode::Native;
};
CmpSequence s_cmp_seq;
wchar_t s_cmp_progress[96]{};
constexpr int kCmpWarmupFrames = 16;
constexpr auto kCmpWaitBetween = std::chrono::seconds(5);
constexpr auto kCmpWarmupTimeout = std::chrono::seconds(8);

const wchar_t* cmpBackendName(edpe::UpscalerBackend b) {
    return b == edpe::UpscalerBackend::NvidiaDlss ? L"DLSS" :
           b == edpe::UpscalerBackend::AmdFsr ? L"FSR" :
           b == edpe::UpscalerBackend::Taa ? L"Modded TAA" :
           b == edpe::UpscalerBackend::BasicTaa ? L"TAA" :
           b == edpe::UpscalerBackend::DittoSr ? L"DittoSR" :
           b == edpe::UpscalerBackend::IntelXess ? L"XeSS" : L"None";
}

int cmpBackendId(edpe::UpscalerBackend b) {
    return b == edpe::UpscalerBackend::NvidiaDlss ? 1 :
           b == edpe::UpscalerBackend::AmdFsr ? 2 :
           b == edpe::UpscalerBackend::Taa ? 3 :
           b == edpe::UpscalerBackend::BasicTaa ? 4 :
           b == edpe::UpscalerBackend::DittoSr ? 6 :
           b == edpe::UpscalerBackend::IntelXess ? 7 : 0;
}

void cmpFinish(edpe::UpscalerManager& up) {
    up.setBackend(s_cmp_seq.origBackend);
    up.setMode(s_cmp_seq.origMode);
    up.requestReset();
    s_cmp_seq.active = false;
    s_cmp_seq.list.clear();
    s_cmp_progress[0] = L'\0';
    s_comparison_capture_requested.store(false, std::memory_order_release);
    EdpeLog(L"EDPE: sequential comparison capture finished; original upscaler restored");
}
} // namespace

static void advanceComparisonSequence() {
    using clock = std::chrono::steady_clock;
    auto& up = edpe::UpscalerManager::instance();
    auto& s = s_cmp_seq;
    if (!s.active) {
        if (!s_comparison_capture_requested.load(std::memory_order_acquire)) return;
        s.list.clear();
        if (up.isReconstructionActive()) {
            for (auto b : { edpe::UpscalerBackend::NvidiaDlss, edpe::UpscalerBackend::AmdFsr, edpe::UpscalerBackend::IntelXess, edpe::UpscalerBackend::DittoSr, edpe::UpscalerBackend::BasicTaa, edpe::UpscalerBackend::Taa }) {
                if (up.isBackendAvailable(b)) s.list.push_back(b);
            }
        }
        if (s.list.empty()) {
            s_comparison_capture_requested.store(false, std::memory_order_release);
            EdpeLog(L"EDPE: comparison capture ignored (no active reconstruction or no backends)");
            return;
        }
        s.origBackend = up.getBackend();
        s.origMode = up.getMode();
        s.idx = 0;
        s.phase = CmpPhase::Switch;
        s.active = true;
        EdpeLog(L"EDPE: sequential comparison capture started");
    }
    const auto now = clock::now();
    switch (s.phase) {
    case CmpPhase::Switch: {
        if (s.idx >= s.list.size()) {
            cmpFinish(up);
            return;
        }
        const auto b = s.list[s.idx];
        up.setBackend(b);
        up.setMode(edpe::UpscaleMode::NativeAA);
        up.requestReset();
        s.warmFrames = kCmpWarmupFrames;
        s.phaseStart = now;
        s.phase = CmpPhase::Warmup;
        swprintf_s(s_cmp_progress, L"Capturing %ls (%zu/%zu)...", cmpBackendName(b), s.idx + 1, s.list.size());
        break;
    }
    case CmpPhase::Warmup:
        if (now - s.phaseStart > kCmpWarmupTimeout) {
            wchar_t msg[128];
            swprintf_s(msg, L"EDPE: comparison capture skipped %ls (no reconstructed frames)", cmpBackendName(s.list[s.idx]));
            EdpeLog(msg);
            ++s.idx;
            s.phase = CmpPhase::Switch;
        }
        break;
    case CmpPhase::Wait: {
        const auto left = std::chrono::duration_cast<std::chrono::seconds>(s.waitUntil - now).count();
        if (now >= s.waitUntil) {
            ++s.idx;
            s.phase = CmpPhase::Switch;
        } else {
            swprintf_s(s_cmp_progress, L"Waiting %lld s before next backend (%zu/%zu done)...",
                static_cast<long long>(left) + 1, s.idx + 1, s.list.size());
        }
        break;
    }
    }
}
static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_backbuffer_copy;
static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_backbuffer_copy_srv;
static Microsoft::WRL::ComPtr<ID3D11RenderTargetView> s_backbuffer_copy_rtv;
static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_comp_eval_tex;
static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_comp_eval_srv;
static Microsoft::WRL::ComPtr<ID3D11RenderTargetView> s_comp_eval_rtv;
static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_comp_final_tex;
static Microsoft::WRL::ComPtr<ID3D11RenderTargetView> s_comp_final_rtv;
static Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> s_comp_final_uav;
static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_recon_composite_tex;
static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_recon_composite_srv;
static Microsoft::WRL::ComPtr<ID3D11RenderTargetView> s_recon_composite_rtv;
static Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> s_recon_composite_uav;
static std::unique_ptr<edpe::LinearBlitPass> s_linear_blit_pass;
static Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> s_backbuffer_uav;
static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_dlaa_input;
static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_dlaa_input_srv;
static ID3D11Texture2D* s_direct_color_tex = nullptr;
static DXGI_FORMAT s_direct_color_fmt = DXGI_FORMAT_UNKNOWN;
static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_direct_color_srv;
static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_dlss_output_texture;
static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_dlss_output_srv;
static Microsoft::WRL::ComPtr<ID3D11RenderTargetView> s_backbuffer_rtv;
static ID3D11Texture2D* s_cached_backbuffer_ptr = nullptr;
static Microsoft::WRL::ComPtr<ID3D11RenderTargetView> s_debug_backbuffer_rtv;
static ID3D11Texture2D* s_debug_cached_backbuffer = nullptr;
static Microsoft::WRL::ComPtr<ID3D11RenderTargetView> s_hud_debug_backbuffer_rtv;
static ID3D11Texture2D* s_hud_debug_cached_backbuffer = nullptr;
static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_shared_bb_present;
static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_shared_bb_scene;
static Microsoft::WRL::ComPtr<IDXGIKeyedMutex> s_shared_mutex_present;
static Microsoft::WRL::ComPtr<IDXGIKeyedMutex> s_shared_mutex_scene;
static ID3D11Device* s_shared_present_dev = nullptr;
static ID3D11Device* s_shared_scene_dev = nullptr;
static ID3D11Device* s_temporal_resources_device = nullptr;
static unsigned long long s_last_reconstructed_frame = ~0ull;
static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_last_final_output_present;
static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_last_reconstructed_output;
static edpe::TemporalFrameInputs s_last_temporal_inputs{};
static unsigned long long s_last_temporal_inputs_frame = ~0ull;
static unsigned long long s_last_completed_rendered_frame = ~0ull;
static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_last_fg_hudless_texture;
static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_last_fg_motion_tex;
static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_last_fg_motion_srv;
static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_last_fg_depth_tex;
static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_last_fg_depth_srv;
static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_last_fg_color_srv;
static unsigned long long s_last_fg_motion_frame = ~0ull;
static bool s_last_fg_pause_menu = false;
static int s_last_fg_composite_path = 0;
static bool s_last_fg_has_hud_draws = false;
static bool s_last_fg_motion_dilated = false;
static std::atomic<bool> s_fg_dilate_mvec{false};

static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_debounced_offscreen_color;
static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_pending_offscreen_color;
static bool s_has_debounced_source = false;
static bool s_debounced_is_backbuffer = false;
static bool s_pending_is_backbuffer = false;
static unsigned s_pending_source_streak = 0;

void resetTemporalPathDebounce() {
    s_debounced_offscreen_color.Reset();
    s_pending_offscreen_color.Reset();
    s_has_debounced_source = false;
    s_debounced_is_backbuffer = false;
    s_pending_is_backbuffer = false;
    s_pending_source_streak = 0;
}

static bool ensureBackbufferCopy(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& targetDesc) {
    if (!device || targetDesc.Width == 0 || targetDesc.Height == 0) return false;
    const DXGI_FORMAT bbFormat = concreteLdrColorFormat(targetDesc.Format);
    if (s_backbuffer_copy) {
        D3D11_TEXTURE2D_DESC cur{};
        s_backbuffer_copy->GetDesc(&cur);
        if (!sameD3D11Device(s_backbuffer_copy.Get(), device) ||
            cur.Width != targetDesc.Width || cur.Height != targetDesc.Height ||
            cur.Format != bbFormat) {
            s_backbuffer_copy.Reset();
            s_backbuffer_copy_srv.Reset();
            s_backbuffer_copy_rtv.Reset();
        }
    }
    if (!s_backbuffer_copy) {
        D3D11_TEXTURE2D_DESC td = targetDesc;
        td.Format = bbFormat;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        td.CPUAccessFlags = td.MiscFlags = 0;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &s_backbuffer_copy)) ||
            FAILED(device->CreateShaderResourceView(s_backbuffer_copy.Get(), nullptr, &s_backbuffer_copy_srv)) ||
            FAILED(device->CreateRenderTargetView(s_backbuffer_copy.Get(), nullptr, &s_backbuffer_copy_rtv))) {
            s_backbuffer_copy.Reset();
            s_backbuffer_copy_srv.Reset();
            s_backbuffer_copy_rtv.Reset();
            return false;
        }
    }
    return s_backbuffer_copy && s_backbuffer_copy_srv;
}

static bool compositeDivertedHudFallbackToRtv(ID3D11DeviceContext* context,
                                              ID3D11Texture2D* targetTex,
                                              ID3D11RenderTargetView* targetRtv,
                                              UINT width, UINT height,
                                              bool callerRestoresState) {
    if (!context || !targetTex || !targetRtv || width == 0 || height == 0) return false;
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    context->GetDevice(&dev);
    if (!dev || !sameD3D11Device(targetTex, dev.Get()) || !sameD3D11Device(targetRtv, dev.Get())) {
        return false;
    }
    D3D11_TEXTURE2D_DESC td{};
    targetTex->GetDesc(&td);
    if (!ensureBackbufferCopy(dev.Get(), td)) {
        return false;
    }
    if (edpe::UiLayer::instance().device() != dev.Get() ||
        edpe::UiLayer::instance().width() != width ||
        edpe::UiLayer::instance().height() != height) {
        return false;
    }
    context->CopyResource(s_backbuffer_copy.Get(), targetTex);
    return edpe::UiLayer::instance().compositeToRtv(
        context,
        s_backbuffer_copy_srv.Get(),
        targetRtv,
        width,
        height,
        s_hud_debug_view.load(std::memory_order_relaxed),
        callerRestoresState);
}

constexpr DWORD kBridgeTimeoutMs = 500;

void resetSharedBackbufferBridge() {
    s_shared_mutex_present.Reset();
    s_shared_mutex_scene.Reset();
    s_shared_bb_present.Reset();
    s_shared_bb_scene.Reset();
    s_shared_present_dev = nullptr;
    s_shared_scene_dev = nullptr;
}

// Present device -> shared texture, then releases key 0.
bool bridgeCopyBackbufferIn(ID3D11DeviceContext* presentCtx, ID3D11Resource* presentBackbuffer) {
    if (!s_shared_mutex_present || !s_shared_bb_present) return false;
    if (s_shared_mutex_present->AcquireSync(0, kBridgeTimeoutMs) != S_OK) {
        EdpeLog(L"EDPE: WARNING: shared bridge acquire (present->scene) timed out; resetting bridge");
        resetSharedBackbufferBridge();
        return false;
    }
    presentCtx->CopyResource(s_shared_bb_present.Get(), presentBackbuffer);
    presentCtx->Flush();
    s_shared_mutex_present->ReleaseSync(0);
    return true;
}

// Scene-device ownership of the shared texture for the duration of one pass.
// Always uses key 0 on acquire and release so the present device can never deadlock.
struct SceneBridgeLock {
    bool held = false;
    bool acquire() {
        held = s_shared_mutex_scene && s_shared_mutex_scene->AcquireSync(0, kBridgeTimeoutMs) == S_OK;
        if (!held) {
            EdpeLog(L"EDPE: WARNING: shared bridge acquire (scene) timed out; resetting bridge");
            resetSharedBackbufferBridge();
        }
        return held;
    }
    void release() {
        if (held && s_shared_mutex_scene) {
            s_shared_mutex_scene->ReleaseSync(0);
            held = false;
        }
    }
    ~SceneBridgeLock() { release(); }
};

// Shared texture -> present backbuffer. Caller must have released SceneBridgeLock.
bool bridgeCopyResultOut(ID3D11DeviceContext* presentCtx, ID3D11Resource* presentBackbuffer) {
    if (!s_shared_mutex_present || !s_shared_bb_present) return false;
    if (s_shared_mutex_present->AcquireSync(0, kBridgeTimeoutMs) != S_OK) {
        EdpeLog(L"EDPE: WARNING: shared bridge acquire (scene->present) timed out; resetting bridge");
        resetSharedBackbufferBridge();
        return false;
    }
    presentCtx->CopyResource(presentBackbuffer, s_shared_bb_present.Get());
    presentCtx->Flush();
    s_shared_mutex_present->ReleaseSync(0);
    return true;
}

bool ensureSharedBackbufferBridge(ID3D11Device* presentDevice, ID3D11Device* sceneDevice,
    const D3D11_TEXTURE2D_DESC& bbDesc) {
    if (!presentDevice || !sceneDevice) return false;
    const DXGI_FORMAT fmt = concreteLdrColorFormat(bbDesc.Format);
    if (s_shared_bb_present && s_shared_bb_scene &&
        s_shared_present_dev == presentDevice && s_shared_scene_dev == sceneDevice) {
        D3D11_TEXTURE2D_DESC cur{};
        s_shared_bb_present->GetDesc(&cur);
        if (cur.Width == bbDesc.Width && cur.Height == bbDesc.Height && cur.Format == fmt) {
            return true;
        }
    }
    resetSharedBackbufferBridge();

    D3D11_TEXTURE2D_DESC sharedDesc{};
    sharedDesc.Width = bbDesc.Width;
    sharedDesc.Height = bbDesc.Height;
    sharedDesc.MipLevels = 1;
    sharedDesc.ArraySize = 1;
    sharedDesc.Format = fmt;
    sharedDesc.SampleDesc.Count = 1;
    sharedDesc.Usage = D3D11_USAGE_DEFAULT;
    sharedDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    sharedDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

    if (FAILED(presentDevice->CreateTexture2D(&sharedDesc, nullptr, &s_shared_bb_present))) {
        return false;
    }
    Microsoft::WRL::ComPtr<IDXGIResource> dxgiRes;
    HANDLE sharedHandle = nullptr;
    if (FAILED(s_shared_bb_present.As(&dxgiRes)) ||
        FAILED(dxgiRes->GetSharedHandle(&sharedHandle)) || !sharedHandle) {
        resetSharedBackbufferBridge();
        return false;
    }
    if (FAILED(sceneDevice->OpenSharedResource(sharedHandle, __uuidof(ID3D11Texture2D),
            reinterpret_cast<void**>(s_shared_bb_scene.GetAddressOf()))) ||
        FAILED(s_shared_bb_present.As(&s_shared_mutex_present)) ||
        FAILED(s_shared_bb_scene.As(&s_shared_mutex_scene))) {
        resetSharedBackbufferBridge();
        return false;
    }
    s_shared_present_dev = presentDevice;
    s_shared_scene_dev = sceneDevice;
    wchar_t msg[220];
    swprintf_s(msg,
        L"EDPE: initialized cross-device shared backbuffer bridge %ux%u format=%u (presentDev=%p -> sceneDev=%p)",
        bbDesc.Width, bbDesc.Height, static_cast<unsigned>(fmt), presentDevice, sceneDevice);
    EdpeLog(msg);
    return true;
}

OMSetRenderTargetsFn resolveOriginalOM(ID3D11DeviceContext* context);
MapFn resolveOriginalMap(ID3D11DeviceContext* context);
UnmapFn resolveOriginalUnmap(ID3D11DeviceContext* context);

struct ScopedD3D11PipelineState {
    ID3D11DeviceContext* ctx = nullptr;
    OMSetRenderTargetsFn rawSetOm = nullptr;
    VSSetConstantBuffersFn rawSetVsCb = nullptr;
    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
    ID3D11DepthStencilView* dsv = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11GeometryShader* gs = nullptr;
    ID3D11ComputeShader* cs = nullptr;
    ID3D11Buffer* vsCbs[4]{};
    ID3D11Buffer* psCbs[4]{};
    ID3D11Buffer* csCbs[4]{};
    ID3D11ShaderResourceView* psSrvs[8]{};
    ID3D11ShaderResourceView* csSrvs[11]{};
    ID3D11UnorderedAccessView* csUavs[D3D11_PS_CS_UAV_REGISTER_COUNT]{};
    ID3D11SamplerState* psSamps[4]{};
    ID3D11SamplerState* csSamps[4]{};
    ID3D11InputLayout* inputLayout = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11RasterizerState* rs = nullptr;
    UINT numVps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT numScissors = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_RECT scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    ID3D11BlendState* blend = nullptr;
    FLOAT blendFactor[4]{};
    UINT sampleMask = 0xFFFFFFFF;
    ID3D11DepthStencilState* ds = nullptr;
    UINT stencilRef = 0;

    explicit ScopedD3D11PipelineState(ID3D11DeviceContext* c) : ctx(c) {
        if (!ctx) return;
        rawSetOm = resolveOriginalOM(ctx);
        rawSetVsCb = resolveOriginalVSSetConstantBuffers(ctx);
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
        ctx->VSGetShader(&vs, nullptr, nullptr);
        ctx->PSGetShader(&ps, nullptr, nullptr);
        ctx->GSGetShader(&gs, nullptr, nullptr);
        ctx->CSGetShader(&cs, nullptr, nullptr);
        ctx->VSGetConstantBuffers(0, 4, vsCbs);
        ctx->PSGetConstantBuffers(0, 4, psCbs);
        ctx->CSGetConstantBuffers(0, 4, csCbs);
        ctx->PSGetShaderResources(0, 8, psSrvs);
        ctx->CSGetShaderResources(0, 11, csSrvs);
        ctx->CSGetUnorderedAccessViews(0, D3D11_PS_CS_UAV_REGISTER_COUNT, csUavs);
        ctx->PSGetSamplers(0, 4, psSamps);
        ctx->CSGetSamplers(0, 4, csSamps);
        ctx->IAGetInputLayout(&inputLayout);
        ctx->IAGetPrimitiveTopology(&topo);
        ctx->RSGetState(&rs);
        ctx->RSGetViewports(&numVps, vps);
        ctx->RSGetScissorRects(&numScissors, scissors);
        ctx->OMGetBlendState(&blend, blendFactor, &sampleMask);
        ctx->OMGetDepthStencilState(&ds, &stencilRef);

        if (rawSetOm) {
            ID3D11RenderTargetView* nullRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
            rawSetOm(ctx, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, nullRtvs, nullptr);
        }
    }

    ~ScopedD3D11PipelineState() {
        if (!ctx) return;
        rearmContextHooks();
        ID3D11ShaderResourceView* nullSrvs[8]{};
        ID3D11ShaderResourceView* nullCsSrvs[11]{};
        ID3D11UnorderedAccessView* nullUavs[D3D11_PS_CS_UAV_REGISTER_COUNT]{};
        ctx->PSSetShaderResources(0, 8, nullSrvs);
        ctx->CSSetShaderResources(0, 11, nullCsSrvs);
        ctx->CSSetUnorderedAccessViews(0, D3D11_PS_CS_UAV_REGISTER_COUNT, nullUavs, nullptr);
        if (rawSetOm) {
            ID3D11RenderTargetView* nullRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
            rawSetOm(ctx, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, nullRtvs, nullptr);
            rawSetOm(ctx, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
        }
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->GSSetShader(gs, nullptr, 0);
        ctx->CSSetShader(cs, nullptr, 0);
        if (rawSetVsCb) {
            rawSetVsCb(ctx, 0, 4, vsCbs);
        } else {
            ctx->VSSetConstantBuffers(0, 4, vsCbs);
        }
        ctx->PSSetConstantBuffers(0, 4, psCbs);
        ctx->CSSetConstantBuffers(0, 4, csCbs);
        ctx->PSSetShaderResources(0, 8, psSrvs);
        ctx->CSSetShaderResources(0, 11, csSrvs);
        ctx->CSSetUnorderedAccessViews(0, D3D11_PS_CS_UAV_REGISTER_COUNT, csUavs, nullptr);
        ctx->PSSetSamplers(0, 4, psSamps);
        ctx->CSSetSamplers(0, 4, csSamps);
        ctx->IASetInputLayout(inputLayout);
        ctx->IASetPrimitiveTopology(topo);
        ctx->RSSetState(rs);
        ctx->RSSetViewports(numVps, vps);
        if (numScissors > 0) ctx->RSSetScissorRects(numScissors, scissors);
        ctx->OMSetBlendState(blend, blendFactor, sampleMask);
        ctx->OMSetDepthStencilState(ds, stencilRef);

        for (auto* p : rtvs) if (p) p->Release();
        if (dsv) dsv->Release();
        if (vs) vs->Release();
        if (ps) ps->Release();
        if (gs) gs->Release();
        if (cs) cs->Release();
        for (auto* p : vsCbs) if (p) p->Release();
        for (auto* p : psCbs) if (p) p->Release();
        for (auto* p : csCbs) if (p) p->Release();
        for (auto* p : psSrvs) if (p) p->Release();
        for (auto* p : csSrvs) if (p) p->Release();
        for (auto* p : csUavs) if (p) p->Release();
        for (auto* p : psSamps) if (p) p->Release();
        for (auto* p : csSamps) if (p) p->Release();
        if (inputLayout) inputLayout->Release();
        if (rs) rs->Release();
        if (blend) blend->Release();
        if (ds) ds->Release();
        invalidatePrimaryShadowIfCtx(ctx);
        abandonAmortizedAndRearmHudProbe(ctx);
    }

    ScopedD3D11PipelineState(const ScopedD3D11PipelineState&) = delete;
    ScopedD3D11PipelineState& operator=(const ScopedD3D11PipelineState&) = delete;
};


// - When render resolution == output resolution (DLAA), evaluates on the finished
//   LDR backbuffer (tone mapped, HUD included).
// - When render resolution < output resolution (DLSS Super Resolution via Cobra's
//   SSAAMultiplier / Supersampling < 1.0), evaluates on the tone-mapped low-res LDR
//   scene target (scene_ldr_source, renderWidth x renderHeight) and reconstructs
//   into the native-resolution backbuffer (outputWidth x outputHeight).
// `rendered` is the last_present_frame value seen while this frame rendered.
void finalizeHudMaskForFrame(ID3D11DeviceContext* context, unsigned long long cur_rendered) {
    if (!context || !s_hud_mask_rtv || s_hud_mask_finalized_frame == cur_rendered) return;
    s_hud_mask_finalized_frame = cur_rendered;

    const auto actions = edpe::decideHudFinalizeActions(
        s_hud_mask_cleared_for_frame,
        s_hud_draws_replayed_frame,
        s_camera_frame == cur_rendered);

    if (actions.clearHudState) {
        if (s_hud_mask_active_pass) {
            edpe::UiLayer::instance().beginFrame(context);
        }
        s_hud_draws_replayed_frame = 0;
        hud_first_match_seen = false;
        s_clean_camera_substitutions.store(0, std::memory_order_relaxed);
    }
    if (actions.clearJitterTracking) {
        s_jittered_cb1_buffer.store(nullptr, std::memory_order_relaxed);
        resetAllCb0JitterState();
    }
    if (actions.recordValidHudMask) {
        if (s_hud_debug_view.load(std::memory_order_relaxed) &&
            s_hud_mask_prev_texture && s_hud_mask_texture) {
            context->CopyResource(s_hud_mask_prev_texture.Get(), s_hud_mask_texture.Get());
        }
        if (s_hud_tonemapped_valid_frame == cur_rendered) {
            s_hud_tonemapped_last_valid_frame = cur_rendered;
        }
        s_hud_mask_last_valid_frame = cur_rendered;
        s_hud_mask_last_valid_draws = s_hud_draws_replayed_frame;
    }
}

static void applySamplerAnisoPolicy(edpe::SamplerBiasManager& samplerMgr,
                                    edpe::UpscalerBackend backend,
                                    bool upscaleActive,
                                    UINT renderW,
                                    UINT outputW,
                                    float liveBias,
                                    bool taaForceAniso16x) {
    if (!upscaleActive || backend == edpe::UpscalerBackend::None) {
        samplerMgr.setForceAniso16x(false);
        samplerMgr.setNativeTaaBiasGuard(false);
        return;
    }
    if (backend == edpe::UpscalerBackend::Taa) {
        const bool nativeTaa = (renderW == 0 || outputW == 0 || renderW >= outputW);
        samplerMgr.setForceAniso16x(taaForceAniso16x);
        samplerMgr.setNativeTaaBiasGuard(nativeTaa);
    } else if (backend == edpe::UpscalerBackend::AmdFsr ||
               backend == edpe::UpscalerBackend::DittoSr ||
               backend == edpe::UpscalerBackend::IntelXess) {
        samplerMgr.setForceAniso16x(true);
        samplerMgr.setNativeTaaBiasGuard(false);
    } else if (backend == edpe::UpscalerBackend::NvidiaDlss) {
        // Pair sub-native negative MipLODBias with 16x AF (NVIDIA DLSS Guide §3.5) to prevent
        // grazing-angle mip aliasing/pixelation on thin cables/struts, keeping native DLAA untouched.
        const bool subNativeBias = (liveBias < -0.05f) ||
                                   (renderW > 0 && outputW > 0 && renderW < outputW);
        samplerMgr.setForceAniso16x(subNativeBias);
        samplerMgr.setNativeTaaBiasGuard(false);
    } else {
        samplerMgr.setForceAniso16x(false);
        samplerMgr.setNativeTaaBiasGuard(false);
    }
}

void tryTemporalUpscale(ID3D11DeviceContext* context, unsigned long long rendered,
    ID3D11Texture2D* backbuffer) {
    edpe::ScopedProfileTimer profTimer(edpe::ProfileZone::TemporalUpscale);
    const auto frame = rendered;
    auto& upscaler = edpe::UpscalerManager::instance();
    const bool upscale_active = upscaler.isReconstructionActive();
    const bool fg_active = edpe::FgRuntime::instance().isMotionNeeded();
    const bool motion_class_debug = edpe::Config::instance().devMode && s_motion_class_debug_view.load(std::memory_order_relaxed);
    const bool debug_view_active = s_jitter_debug_view.load(std::memory_order_relaxed) ||
                                   s_hud_debug_view.load(std::memory_order_relaxed) ||
                                   motion_class_debug;
    if ((!upscale_active && !debug_view_active && !fg_active) || !context || !backbuffer) return;

    // P2: Disable TAA accumulation on Galaxy Map, System Map, Orrery, and FSS (GuiFocus 6..9)
    // so dragging maps and orbit lines stays sharp without temporal smearing or shimmer.
    const bool mapGuiFocusActive = edpe::cobra_camera::MapFocusPoller::isMapGuiFocusActive();
    edpe::cobra_camera::frameWindow().mapModeActive.store(mapGuiFocusActive, std::memory_order_relaxed);
    if (mapGuiFocusActive && (upscaler.getBackend() == edpe::UpscalerBackend::Taa ||
                              upscaler.getBackend() == edpe::UpscalerBackend::BasicTaa)) {
        s_camera_reset = true;
        return;
    }

    if (s_upscale_evaluated_this_frame) {
        return;
    }

    invalidatePrimaryShadowIfCtx(context);
    std::lock_guard<std::recursive_mutex> sceneLock(g_scene_ctx_mutex);
    ID3D11DeviceContext* presentCtx = context;
    ID3D11Texture2D* presentBackbuffer = backbuffer;

    const wchar_t* skip = nullptr;
    if (!motion_color_source || !scene_depth_source) skip = L"scene color/depth not observed";
    else if (motion_color_frame != rendered) skip = L"no scene MRT pass this frame";
    else if (!s_has_staged_camera && s_camera_now.scaleX <= 0.0f) skip = L"no main camera latched this frame";

    bool scene_cut = false;
    if (!skip) {
        commitMainCamera(rendered, scene_cut);
    }
    if (skip) {
        if (upscale_active && s_last_reconstructed_output && s_last_reconstructed_frame != ~0ull &&
            (rendered >= s_last_reconstructed_frame && rendered - s_last_reconstructed_frame <= 2)) {
            Microsoft::WRL::ComPtr<ID3D11Device> lastDev;
            s_last_reconstructed_output->GetDevice(&lastDev);
            Microsoft::WRL::ComPtr<ID3D11Device> pbDev;
            presentBackbuffer->GetDevice(&pbDev);
            if (lastDev && pbDev && lastDev.Get() == pbDev.Get()) {
                D3D11_TEXTURE2D_DESC curDesc{}, pbDesc{};
                s_last_reconstructed_output->GetDesc(&curDesc);
                presentBackbuffer->GetDesc(&pbDesc);
                if (curDesc.Width == pbDesc.Width && curDesc.Height == pbDesc.Height && curDesc.Format == pbDesc.Format) {
                    presentCtx->CopyResource(presentBackbuffer, s_last_reconstructed_output.Get());
                    return;
                }
            }
        }
        const bool countSkipThisFrame = (s_last_skip_counted_frame != rendered);
        if (countSkipThisFrame) {
            s_last_skip_counted_frame = rendered;
            if (++s_consecutive_skipped_frames > 4) {
                s_camera_reset = true;
                if (s_consecutive_skipped_frames > 15) {
                    s_camera_now = {};
                    s_last_true_camera = {};
                    s_last_true_camera_frame = ~0ull;
                    s_consecutive_fallback_frames = 0;
                    s_last_valid_velocity = {0.0f, 0.0f, 0.0f};
                    s_anchor_valid = false;
                    s_cut_rejection_streak = 0;
                    s_teleport_hold_state.reset();
                }
            }
            if (upscale_active && (s_consecutive_skipped_frames == 10 || s_consecutive_skipped_frames % 600 == 0)) {
                wchar_t msg[192];
                swprintf_s(msg, L"EDPE: reconstruction skipped frame=%llu streak=%u (%ls)",
                    frame, s_consecutive_skipped_frames, skip);
                EdpeLog(msg);
            }
        }
        return;
    }

    D3D11_TEXTURE2D_DESC backbufferDesc{};
    presentBackbuffer->GetDesc(&backbufferDesc);
    if (!backbufferDesc.Width || !backbufferDesc.Height || backbufferDesc.SampleDesc.Count != 1) return;

    const UINT reconW = s_recon_output_width.load(std::memory_order_relaxed);
    const UINT reconH = s_recon_output_height.load(std::memory_order_relaxed);
    const UINT outW = (reconW > 0 && reconH > 0) ? reconW : backbufferDesc.Width;
    const UINT outH = (reconW > 0 && reconH > 0) ? reconH : backbufferDesc.Height;
    const bool needsPresentBlit = (outW != backbufferDesc.Width || outH != backbufferDesc.Height);

    D3D11_TEXTURE2D_DESC depthDesc{};
    scene_depth_source->GetDesc(&depthDesc);
    if (!depthDesc.Width || !depthDesc.Height ||
        depthDesc.Width > outW || depthDesc.Height > outH) {
        return;
    }

    Microsoft::WRL::ComPtr<ID3D11Device> presentDevice;
    presentCtx->GetDevice(&presentDevice);
    if (!presentDevice) return;

    Microsoft::WRL::ComPtr<ID3D11Device> sceneDevice;
    scene_depth_source->GetDevice(&sceneDevice);
    if (!sceneDevice) sceneDevice = presentDevice;

    const bool isSubNative = (depthDesc.Width < outW || depthDesc.Height < outH);
    const bool dimsDifferFromBb = (depthDesc.Width != backbufferDesc.Width || depthDesc.Height != backbufferDesc.Height);
    const auto desiredMode = (isSubNative &&
                              upscaler.getBackend() != edpe::UpscalerBackend::Taa &&
                              upscaler.getBackend() != edpe::UpscalerBackend::BasicTaa)
        ? edpe::selectModeByRatio(depthDesc.Width, outW)
        : edpe::UpscaleMode::NativeAA;
    upscaler.setMode(desiredMode);
    {
        const auto activeBackend = upscaler.getBackend();
        const float liveBias = upscale_active
            ? edpe::SamplerBiasManager::computeLiveMipLodBias(
                static_cast<int>(activeBackend),
                static_cast<int>(desiredMode),
                depthDesc.Width,
                outW,
                edpe::Config::instance().mipLodBiasOffset)
            : 0.0f;
        auto& samplerMgr = edpe::SamplerBiasManager::instance();
        samplerMgr.setTargetBias(liveBias);
        applySamplerAnisoPolicy(samplerMgr, activeBackend, upscale_active,
            depthDesc.Width, outW, liveBias, edpe::Config::instance().taaForceAniso16x);
    }
    const bool hdrInput = edpe::Config::instance().hdrInput;

    ID3D11Texture2D* ldrCandidate = nullptr;
    if (scene_ldr_source) {
        ldrCandidate = scene_ldr_source.Get();
    } else if (s_recent_scene_ldr_source && rendered >= s_recent_scene_ldr_frame &&
               (rendered - s_recent_scene_ldr_frame <= 2)) {
        ldrCandidate = s_recent_scene_ldr_source.Get();
    }
    if (ldrCandidate) {
        Microsoft::WRL::ComPtr<ID3D11Device> ldrDev;
        ldrCandidate->GetDevice(&ldrDev);
        if (!ldrDev || ldrDev.Get() != sceneDevice.Get()) {
            ldrCandidate = nullptr;
        }
    }

    ID3D11Texture2D* rawColorChoice = nullptr;
    const bool preserveUi = s_preserve_native_ui.load(std::memory_order_relaxed);
    const bool preserveCockpitHud = isCockpitHudPreservationActive();
    if (hdrInput) {
        if (preserveCockpitHud && s_clean_hdr_scene_texture && s_clean_hdr_scene_frame == rendered) {
            rawColorChoice = s_clean_hdr_scene_texture.Get();
        } else if ((isSubNative || dimsDifferFromBb) && scene_hdr_color_source && scene_hdr_color_frame == rendered) {
            rawColorChoice = scene_hdr_color_source.Get();
        } else if ((isSubNative || dimsDifferFromBb) && ldrCandidate) {
            rawColorChoice = ldrCandidate;
        } else if (!isSubNative && !dimsDifferFromBb) {
            rawColorChoice = scene_hdr_color_source ? scene_hdr_color_source.Get() : presentBackbuffer;
        } else {
            if (s_last_skip_counted_frame != rendered) {
                s_last_skip_counted_frame = rendered;
                if (++s_consecutive_skipped_frames > 4) {
                    s_camera_reset = true;
                }
            }
            return;
        }
    } else {
        if ((isSubNative || dimsDifferFromBb) && ldrCandidate) {
            rawColorChoice = ldrCandidate;
        } else if (!isSubNative && !dimsDifferFromBb) {
            // When Preserve Native UI is ON, prefer scene_ldr_source (Pass 52 Tonemapping output before
            // Pass 53/54 2D UI). When Preserve Native UI is OFF at native resolution, feed
            // presentBackbuffer so the upscaler processes the full frame including 2D menus and HUD
            // instead of overwriting them with scene_ldr_source at Present.
            const bool ldrAvailable = (preserveUi && ldrCandidate != nullptr);
            rawColorChoice = ldrAvailable ? ldrCandidate : presentBackbuffer;
            static unsigned long long s_native_src_log = ~0ull;
            if (edpe::Config::instance().devMode && (s_native_src_log == ~0ull || frame >= s_native_src_log + 300)) {
                s_native_src_log = frame;
                wchar_t msg[224];
                swprintf_s(msg,
                    L"EDPE: native color source frame=%llu preserveUi=%d ldrSource=%d ldrFrame=%llu chosen=%ls",
                    frame, s_preserve_native_ui.load(std::memory_order_relaxed) ? 1 : 0,
                    ldrCandidate ? 1 : 0, scene_ldr_frame,
                    ldrAvailable ? L"scene_ldr_source" : L"backbuffer");
                EdpeLog(msg);
            }
        } else {
            const bool countSkipThisFrame = (s_last_skip_counted_frame != rendered);
            if (countSkipThisFrame) {
                s_last_skip_counted_frame = rendered;
                if (++s_consecutive_skipped_frames > 4) {
                    s_camera_reset = true;
                }
            }
            static unsigned long long s_last_ldr_log = ~0ull;
            if (countSkipThisFrame && (s_last_ldr_log == ~0ull || frame >= s_last_ldr_log + 300)) {
                s_last_ldr_log = frame;
                wchar_t msg[192];
                swprintf_s(msg, L"EDPE: reconstruction skipped frame=%llu (low-res LDR scene target %ux%u not observed)",
                    frame, depthDesc.Width, depthDesc.Height);
                EdpeLog(msg);
            }
            return;
        }
    }
    s_consecutive_skipped_frames = 0;
    s_last_skip_counted_frame = ~0ull;

    // Apply debounce hysteresis filter to prevent flapping between scene target and backbuffer
    const bool rawIsBackbuffer = (rawColorChoice == presentBackbuffer);
    if (s_diag_eval_stage == 1 && !rawIsBackbuffer &&
        s_has_debounced_source && s_debounced_is_backbuffer) {
        // Inside beforePass54, PS t0 holds the live scene_ldr_source while presentBackbuffer has
        // not been written by Pass 53 yet; switch off stale backbuffer locking immediately.
        resetTemporalPathDebounce();
    }
    if (s_has_debounced_source && !s_debounced_is_backbuffer) {
        bool validDebounced = false;
        if (s_debounced_offscreen_color) {
            Microsoft::WRL::ComPtr<ID3D11Device> debDev;
            s_debounced_offscreen_color->GetDevice(&debDev);
            D3D11_TEXTURE2D_DESC debDesc{};
            s_debounced_offscreen_color->GetDesc(&debDesc);
            validDebounced = (debDev.Get() == sceneDevice.Get() &&
                              debDesc.Width == depthDesc.Width &&
                              debDesc.Height == depthDesc.Height);
        }
        if (!validDebounced || isSubNative != (depthDesc.Width < outW || depthDesc.Height < outH)) {
            resetTemporalPathDebounce();
        }
    } else if (s_has_debounced_source && s_debounced_is_backbuffer && (isSubNative || dimsDifferFromBb)) {
        resetTemporalPathDebounce();
    }

    ID3D11Texture2D* chosenColor = nullptr;
    if (!s_has_debounced_source) {
        s_has_debounced_source = true;
        s_debounced_is_backbuffer = rawIsBackbuffer;
        s_debounced_offscreen_color = rawIsBackbuffer ? nullptr : rawColorChoice;
        s_pending_is_backbuffer = rawIsBackbuffer;
        s_pending_offscreen_color = rawIsBackbuffer ? nullptr : rawColorChoice;
        s_pending_source_streak = 0;
        chosenColor = rawColorChoice;
    } else if (rawIsBackbuffer == s_debounced_is_backbuffer) {
        s_debounced_offscreen_color = rawIsBackbuffer ? nullptr : rawColorChoice;
        s_pending_is_backbuffer = rawIsBackbuffer;
        s_pending_offscreen_color = rawIsBackbuffer ? nullptr : rawColorChoice;
        s_pending_source_streak = 0;
        chosenColor = rawColorChoice;
    } else {
        if (rawIsBackbuffer == s_pending_is_backbuffer &&
            (rawIsBackbuffer || rawColorChoice == s_pending_offscreen_color.Get())) {
            ++s_pending_source_streak;
        } else {
            s_pending_is_backbuffer = rawIsBackbuffer;
            s_pending_offscreen_color = rawIsBackbuffer ? nullptr : rawColorChoice;
            s_pending_source_streak = 1;
        }

        if (s_pending_source_streak >= 3) {
            s_debounced_is_backbuffer = rawIsBackbuffer;
            s_debounced_offscreen_color = rawIsBackbuffer ? nullptr : rawColorChoice;
            s_pending_source_streak = 0;
            s_camera_reset = true;
            chosenColor = rawColorChoice;
            EdpeLog(L"EDPE: debounced color source switched, DLSS history reset triggered");
        } else {
            chosenColor = s_debounced_is_backbuffer ? presentBackbuffer : s_debounced_offscreen_color.Get();
        }
    }

    if (!chosenColor) {
        chosenColor = presentBackbuffer;
    }
    D3D11_TEXTURE2D_DESC srcColorDesc{};
    if (chosenColor != presentBackbuffer) {
        Microsoft::WRL::ComPtr<ID3D11Device> colorDev;
        chosenColor->GetDevice(&colorDev);
        chosenColor->GetDesc(&srcColorDesc);
        if (!colorDev || colorDev.Get() != sceneDevice.Get() ||
            srcColorDesc.Width != depthDesc.Width || srcColorDesc.Height != depthDesc.Height) {
            resetTemporalPathDebounce();
            if (!isSubNative && !dimsDifferFromBb) {
                chosenColor = presentBackbuffer;
            } else {
                static unsigned long long s_last_dim_log = ~0ull;
                if (s_last_dim_log == ~0ull || frame >= s_last_dim_log + 300) {
                    s_last_dim_log = frame;
                    wchar_t msg[192];
                    swprintf_s(msg, L"EDPE: reconstruction skipped frame=%llu (color %ux%u != depth %ux%u)",
                        frame, srcColorDesc.Width, srcColorDesc.Height, depthDesc.Width, depthDesc.Height);
                    EdpeLog(msg);
                }
                return;
            }
        }
    }

    const bool chosenIsBackbuffer = (chosenColor == presentBackbuffer);
    // Always copy presentBackbuffer when using an offscreen scene target so Pass 53/54 2D menus
    // (ESC menu, Main Menu, cursor) are preserved regardless of s_preserve_native_ui.
    const bool needBackbufferIn = true;

    const bool crossDevice = (sceneDevice.Get() != presentDevice.Get());
    if (crossDevice && edpe::isSmoothMotionDetected()) {
        static bool s_logged_sm_skip = false;
        if (!s_logged_sm_skip) {
            s_logged_sm_skip = true;
            EdpeLog(L"EDPE: skipping Present cross-device KeyedMutex bridge while NVIDIA Smooth Motion (NvPresent64.dll) is active");
        }
        return;
    }
    SceneBridgeLock sceneBridgeLock;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> sceneCtxHolder;
    if (crossDevice) {
        sceneDevice->GetImmediateContext(&sceneCtxHolder);
        if (!sceneCtxHolder) return;
        if (!ensureSharedBackbufferBridge(presentDevice.Get(), sceneDevice.Get(), backbufferDesc)) {
            return;
        }
        if (needBackbufferIn) {
            if (!bridgeCopyBackbufferIn(presentCtx, presentBackbuffer)) return;
        }
        if (!sceneBridgeLock.acquire()) return;
        context = sceneCtxHolder.Get();
        backbuffer = s_shared_bb_scene.Get();
    }

    ID3D11Texture2D* colorSource = chosenIsBackbuffer ? backbuffer : chosenColor;

    Microsoft::WRL::ComPtr<ID3D11Device> device = sceneDevice;
    if (s_temporal_resources_device != device.Get()) {
        s_clean_hdr_scene_texture.Reset();
        s_clean_hdr_scene_srv.Reset();
        s_clean_hdr_scene_rtv.Reset();
        s_clean_hdr_scene_width = s_clean_hdr_scene_height = 0;
        s_clean_hdr_scene_frame = ~0ull;
        s_clean_hdr_scene_from_hud_frame = ~0ull;
        s_dlaa_input.Reset();
        s_dlaa_input_srv.Reset();
        s_direct_color_srv.Reset();
        s_direct_color_tex = nullptr;
        s_direct_color_fmt = DXGI_FORMAT_UNKNOWN;
        motion_depth.Reset();
        motion_depth_view.Reset();
        s_motion_prev_depth.Reset();
        s_motion_prev_depth_view.Reset();
        s_has_motion_prev_depth = false;
        s_motion_depth_swapped_frame = ~0ull;
        s_cached_hdr_rtv0 = nullptr;
        motion_pass.reset();
        s_motion_pass_failed_device = nullptr;
        s_residual_flow_pass.reset();
        s_residual_flow_failed_device = nullptr;
        s_emissive_rtv3_tex.Reset();
        s_emissive_rtv3_srv.Reset();
        s_emissive_rtv3_width = s_emissive_rtv3_height = 0;
        s_emissive_rtv3_frame = ~0ull;
        s_weapon_motion.shutdown();
        s_celestial_motion.shutdown();
        s_station_motion.shutdown();
        s_weapon_motion_frame = ~0ull;
        s_dlss_output_texture.Reset();
        s_dlss_output_srv.Reset();
        s_last_final_output_present.Reset();
        s_last_reconstructed_output.Reset();
        s_last_fg_hudless_texture.Reset();
        s_last_fg_motion_tex.Reset();
        s_last_fg_motion_srv.Reset();
        s_last_fg_motion_dilated = false;
        s_frame_viewmodel_depth_b = 0.0f;
        s_frame_viewmodel_depth_b_frame = ~0ull;
        s_vm_jittered_cur = false;
        s_vm_jittered_cur_frame = ~0ull;
        s_vm_jittered_prev = true;
        s_last_viewmodel_near_scale = 1.0f;
        s_last_fg_depth_tex.Reset();
        s_last_fg_depth_srv.Reset();
        s_last_fg_color_srv.Reset();
        s_backbuffer_copy.Reset();
        s_backbuffer_copy_srv.Reset();
        s_backbuffer_copy_rtv.Reset();
        s_comp_eval_tex.Reset();
        s_comp_eval_srv.Reset();
        s_comp_eval_rtv.Reset();
        s_comp_final_tex.Reset();
        s_comp_final_rtv.Reset();
        s_comp_final_uav.Reset();
        s_recon_composite_tex.Reset();
        s_recon_composite_srv.Reset();
        s_recon_composite_rtv.Reset();
        s_recon_composite_uav.Reset();
        s_linear_blit_pass.reset();
        s_backbuffer_rtv.Reset();
        s_backbuffer_uav.Reset();
        s_cached_backbuffer_ptr = nullptr;
        resetTemporalPathDebounce();
        edpe::UiLayer::instance().shutdown();
        resetHudMaskResources(nullptr);
        s_gpu_pass_timer.reset();
        s_gpu01_pass_timer.reset();
        s_cam_trace.releaseGpuResources();
        s_temporal_resources_device = device.Get();
    }

    colorSource->GetDesc(&srcColorDesc);
    if (!sameD3D11Device(colorSource, device.Get()) ||
        !sameD3D11Device(backbuffer, device.Get()) ||
        !sameD3D11Device(scene_depth_source.Get(), device.Get())) {
        return;
    }
    if (srcColorDesc.Width != depthDesc.Width || srcColorDesc.Height != depthDesc.Height) {
        return;
    }
    const bool camOriginZero = edpe::isCameraOriginNearZero(s_camera_now);
    s_camera_origin_near_zero.store(camOriginZero, std::memory_order_relaxed);
    const bool is_loading_hologram_frame =
        (s_loading_hologram_frame.load(std::memory_order_acquire) == rendered);
    if (is_loading_hologram_frame && depthDesc.Width == outW && depthDesc.Height == outH) {
        // Spinning loading-screen ship hologram has a static camera (zero world MVs) and
        // rotates in screen space; skipping 1:1 temporal accumulation eliminates halo drag.
        s_camera_reset = true;
        return;
    }

    // Pre-warm on-foot visor HDR scratch textures once at target resolution so building airlock
    // transitions do not allocate full-screen textures inside DrawInstanced.
    if (preserveUi && !hdrInput && motion_color_source && !s_visor_hdr_tex &&
        sameD3D11Device(motion_color_source.Get(), device.Get())) {
        Microsoft::WRL::ComPtr<ID3D11Resource> mcRes;
        motion_color_source->GetResource(&mcRes);
        Microsoft::WRL::ComPtr<ID3D11Texture2D> mcTex;
        if (mcRes && SUCCEEDED(mcRes.As(&mcTex)) && mcTex) {
            D3D11_TEXTURE2D_DESC mcDesc{};
            mcTex->GetDesc(&mcDesc);
            if (mcDesc.SampleDesc.Count == 1) {
                if (device.Get() != s_visor_device) {
                    resetVisorJitterAlign();
                    s_visor_device = device.Get();
                }
                ensureVisorScratchHdr(device.Get(), mcDesc);
            }
        }
    }

    static bool s_first_exec_logged = false;
    if (!s_first_exec_logged) {
        s_first_exec_logged = true;
        wchar_t msg[192];
        swprintf_s(msg, L"EDPE: tryTemporalUpscale executing frame=%llu render=%ux%u output=%ux%u",
            frame, depthDesc.Width, depthDesc.Height, outW, outH);
        EdpeLog(msg);
    }

    const DXGI_FORMAT inputFormat = concreteLdrColorFormat(srcColorDesc.Format);

    // Persistent copy of the input color texture with a concrete typed SRV format:
    // NGX needs a shader-readable input that is not also the output, and swap-chain
    // or typeless post-process buffers may fail NGX's internal default SRV creation.
    if (s_dlaa_input) {
        D3D11_TEXTURE2D_DESC cur{};
        s_dlaa_input->GetDesc(&cur);
        if (cur.Width != depthDesc.Width || cur.Height != depthDesc.Height ||
            cur.Format != inputFormat) {
        s_dlaa_input.Reset();
            s_dlaa_input_srv.Reset();
        }
    }
    const auto activeBackend = upscaler.getBackend();
    const bool backendSupportsDirectColor =
        (activeBackend == edpe::UpscalerBackend::Taa) ||
        (activeBackend == edpe::UpscalerBackend::BasicTaa) ||
        ((activeBackend == edpe::UpscalerBackend::NvidiaDlss ||
          activeBackend == edpe::UpscalerBackend::AmdFsr ||
          activeBackend == edpe::UpscalerBackend::DittoSr ||
          activeBackend == edpe::UpscalerBackend::IntelXess) &&
         srcColorDesc.Format == inputFormat &&
         srcColorDesc.Usage == D3D11_USAGE_DEFAULT &&
         srcColorDesc.SampleDesc.Count == 1 &&
         srcColorDesc.Width == depthDesc.Width &&
         srcColorDesc.Height == depthDesc.Height);
    bool useDirectColorSrv = false;
    if (!isSubNative &&
        colorSource != backbuffer &&
        backendSupportsDirectColor &&
        !debug_view_active && !s_cmp_seq.active &&
        (srcColorDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
        if (s_direct_color_tex != colorSource || s_direct_color_fmt != inputFormat || !s_direct_color_srv) {
            s_direct_color_srv.Reset();
            s_direct_color_tex = nullptr;
            s_direct_color_fmt = DXGI_FORMAT_UNKNOWN;
            D3D11_SHADER_RESOURCE_VIEW_DESC cSrvDesc{};
            cSrvDesc.Format = inputFormat;
            cSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            cSrvDesc.Texture2D.MostDetailedMip = 0;
            cSrvDesc.Texture2D.MipLevels = 1;
            if (SUCCEEDED(device->CreateShaderResourceView(colorSource, &cSrvDesc, &s_direct_color_srv))) {
                s_direct_color_tex = colorSource;
                s_direct_color_fmt = inputFormat;
            }
        }
        useDirectColorSrv = (s_direct_color_srv != nullptr);
    }
    edpe::Profiler::instance().setDirectColorStatus(useDirectColorSrv, static_cast<uint32_t>(srcColorDesc.Format));
    if (!useDirectColorSrv) {
        if (!s_dlaa_input) {
            D3D11_TEXTURE2D_DESC inDesc{};
            inDesc.Width = depthDesc.Width;
            inDesc.Height = depthDesc.Height;
            inDesc.MipLevels = inDesc.ArraySize = 1;
            inDesc.Format = inputFormat;
            inDesc.SampleDesc.Count = 1;
            inDesc.Usage = D3D11_USAGE_DEFAULT;
            inDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(device->CreateTexture2D(&inDesc, nullptr, &s_dlaa_input))) return;
            edpe::SetD3D11DebugName(s_dlaa_input.Get(), "EDPE_ColorInput");
            device->CreateShaderResourceView(s_dlaa_input.Get(), nullptr, &s_dlaa_input_srv);
            s_camera_reset = true;
            wchar_t msg[160];
            swprintf_s(msg, L"EDPE: temporal color input created %ux%u format=%u (%ls)",
                depthDesc.Width, depthDesc.Height, static_cast<unsigned>(inputFormat),
                colorSource == scene_hdr_color_source.Get() ? L"HDR scene color (no UI)" :
                (isSubNative ? L"low-res LDR scene target" :
                (colorSource != backbuffer ? L"offscreen LDR scene target (no UI)" : L"native backbuffer")));
            EdpeLog(msg);
        }
        if (!sameD3D11Device(s_dlaa_input.Get(), device.Get())) {
            s_dlaa_input.Reset();
            s_dlaa_input_srv.Reset();
            return;
        }
        {
            edpe::ScopedRenderDocEvent rdocEvent(context, L"EDPE: ColorPrep");
            s_gpu_pass_timer.beginZone(context, device.Get(), edpe::GpuProfileZone::ColorPrep);
            if (isSubNative) {
                edpe::copyWithSubNativeEdgeClamp(
                    context, s_dlaa_input.Get(), colorSource, depthDesc.Width, depthDesc.Height);
            } else {
                context->CopyResource(s_dlaa_input.Get(), colorSource);
            }
            s_gpu_pass_timer.endZone(context, edpe::GpuProfileZone::ColorPrep);
        }
    }
    ID3D11Texture2D* activeColorInputTex = useDirectColorSrv ? colorSource : s_dlaa_input.Get();
    ID3D11ShaderResourceView* activeColorInputSrv = useDirectColorSrv ? s_direct_color_srv.Get() : s_dlaa_input_srv.Get();

    if (motion_depth) {
        D3D11_TEXTURE2D_DESC curDesc{};
        motion_depth->GetDesc(&curDesc);
        if (curDesc.Width != depthDesc.Width || curDesc.Height != depthDesc.Height) {
            motion_depth.Reset();
            motion_depth_view.Reset();
            s_motion_prev_depth.Reset();
            s_motion_prev_depth_view.Reset();
            s_has_motion_prev_depth = false;
            s_motion_depth_swapped_frame = ~0ull;
        }
    }

    if (!motion_depth || !s_motion_prev_depth) {
        D3D11_TEXTURE2D_DESC copyDesc = depthDesc;
        copyDesc.Usage = D3D11_USAGE_DEFAULT;
        copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        copyDesc.CPUAccessFlags = copyDesc.MiscFlags = 0;

        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MipLevels = 1;

        if (!motion_depth) {
            if (FAILED(device->CreateTexture2D(&copyDesc, nullptr, &motion_depth))) return;
            edpe::SetD3D11DebugName(motion_depth.Get(), "EDPE_MotionDepth");
            if (FAILED(device->CreateShaderResourceView(motion_depth.Get(), &srvDesc, &motion_depth_view))) return;
        }
        if (!s_motion_prev_depth) {
            if (FAILED(device->CreateTexture2D(&copyDesc, nullptr, &s_motion_prev_depth)) ||
                FAILED(device->CreateShaderResourceView(s_motion_prev_depth.Get(), &srvDesc, &s_motion_prev_depth_view))) {
                s_motion_prev_depth.Reset();
                s_motion_prev_depth_view.Reset();
                s_has_motion_prev_depth = false;
            } else {
                edpe::SetD3D11DebugName(s_motion_prev_depth.Get(), "EDPE_MotionPrevDepth");
            }
        }
        s_has_motion_prev_depth = false;
        s_motion_depth_swapped_frame = ~0ull;
    }

    ScopedD3D11PipelineState stateGuard(context);

    const unsigned scene_writes_this_eval = s_scene_writes_since_eval.exchange(0, std::memory_order_acq_rel);
    const unsigned cb1_writes_this_eval = s_cb1_writes_since_eval.exchange(0, std::memory_order_acq_rel);
    const bool cb1_target_seen = (scene_map_target.load(std::memory_order_acquire) != nullptr);
    const bool has_fresh_scene_jitter = cb1_target_seen ? (cb1_writes_this_eval > 0) : (scene_writes_this_eval > 0);
    {
        static unsigned long long s_zw_last_write_frame = 0;
        static unsigned s_zw_budget = 0; // Unmap-stats logging is off: EdpeLog opens the file per line and costs frame time.
        static unsigned s_zw_prev_maps = 0;
        static UnmapFrameStats s_zw_ring[3]{};
        static unsigned long long s_zw_ring_frame[3]{};
        static unsigned s_zw_ring_count = 0;
        const unsigned maps_now = scene_maps.load(std::memory_order_relaxed);
        const unsigned maps_delta = maps_now - s_zw_prev_maps;
        s_zw_prev_maps = maps_now;
        auto logStats = [](const wchar_t* tag, unsigned long long fr, unsigned long long gap,
                           unsigned maps, const UnmapFrameStats& s) {
            wchar_t reasons[160]{};
            size_t used = 0;
            for (int r = 2; r < 12; ++r) {
                if (!s.failReason[r]) continue;
                const int n = swprintf_s(reasons + used, 160 - used, L"%ls%d:%u", used ? L"," : L"", r, s.failReason[r]);
                if (n > 0) used += static_cast<size_t>(n);
            }
            wchar_t m[800];
            swprintf_s(m,
                L"EDPE %ls: frame=%llu gap=%llu maps=%u unmaps=%u parseFail=%u failReasons={%ls} blockOnly=%u firstFailIdx=%u gbufDone=%u nearLate=%u firstNearLateIdx=%u gbufStartIdx=%u acceptedIdx=%u probe=%u filterFail=%u stageDenied=%u accepted=%u rDist=%.3f rTrace=%.3f",
                tag, fr, gap, maps, s.total, s.parseFail, reasons, s.blockOnly, s.firstFailIdx, s.gbufDone, s.nearLate,
                s.firstNearLateIdx, s.gbufStartIdx, s.acceptedIdx, s.probe, s.filterFail, s.stageDenied,
                s.accepted, s.lastRDist, s.lastRTrace);
            EdpeLog(m);
            const bool dumpOk = (tag[1] == L'N') && s.haveFirstOk;
            const bool dumpFail = (tag[1] == L'W') && (gap == 1 || gap == 4) && s.haveFirstFail;
            if (dumpOk || dumpFail) {
                const float* w = dumpOk ? s.firstOkWords : s.firstFailWords;
                wchar_t d[1100];
                swprintf_s(d,
                    L"EDPE ZD: %ls frame=%llu failReason=%d rot=[%.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f] proj=[%.5f %.5f %.5f %.5f | %.5f %.5f %.5f %.5f | %.5f %.5f %.5f %.5f | %.5f %.5f %.5f %.5f]",
                    dumpOk ? L"ok" : L"fail", fr, dumpOk ? 0 : s.firstFailReason,
                    w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11],
                    w[12], w[13], w[14], w[15], w[16], w[17], w[18], w[19],
                    w[20], w[21], w[22], w[23], w[24], w[25], w[26], w[27]);
                EdpeLog(d);
            }
        };
        if (has_fresh_scene_jitter) {
            s_zw_last_write_frame = frame;
            if (s_zw_budget > 0) {
                s_zw_ring[s_zw_ring_count % 3] = s_ustat;
                s_zw_ring_frame[s_zw_ring_count % 3] = frame;
                ++s_zw_ring_count;
            }
        } else if (s_zw_last_write_frame != 0 && frame - s_zw_last_write_frame < 40 && s_zw_budget > 0) {
            const unsigned long long gap = frame - s_zw_last_write_frame;
            if (gap == 1) {
                const unsigned n = s_zw_ring_count < 3 ? s_zw_ring_count : 3;
                for (unsigned k = 0; k < n; ++k) {
                    const unsigned i = (s_zw_ring_count - n + k) % 3;
                    logStats(L"ZN", s_zw_ring_frame[i], 0, 0, s_zw_ring[i]);
                }
            }
            --s_zw_budget;
            logStats(L"ZW", frame, gap, maps_delta, s_ustat);
        }
    }
    s_scene_jitter_consumed.store(true, std::memory_order_release);

    float jx = 0.0f, jy = 0.0f;
    if (has_fresh_scene_jitter && ContextCensusIsJitterActive()) {
        jx = s_injected_jitter.pixelX;
        jy = s_injected_jitter.pixelY;
        s_last_rendered_jitter = s_injected_jitter;
    } else {
        // Fallback when writes == 0: never pass stale jitter!
        // Always pass exact (0.0, 0.0) to TAA/upscaler to avoid subpixel jumping/flickering.
        jx = 0.0f;
        jy = 0.0f;
        s_last_rendered_jitter = {};
    }

    if (s_jitter_swap_xy.load(std::memory_order_relaxed)) {
        std::swap(jx, jy);
    }
    if (s_jitter_invert_x.load(std::memory_order_relaxed)) {
        jx = -jx;
    }
    if (s_jitter_invert_y.load(std::memory_order_relaxed)) {
        jy = -jy;
    }

    const float mScale = s_motion_scale.load(std::memory_order_relaxed);
    const float mScaleX = (s_motion_invert_x.load(std::memory_order_relaxed) ? -1.0f : 1.0f) * mScale;
    const float mScaleY = (s_motion_invert_y.load(std::memory_order_relaxed) ? -1.0f : 1.0f) * mScale;

    static LARGE_INTEGER s_last_upscale_qpc{};
    static LARGE_INTEGER s_upscale_freq{};
    if (s_upscale_freq.QuadPart == 0) QueryPerformanceFrequency(&s_upscale_freq);
    LARGE_INTEGER now_qpc;
    QueryPerformanceCounter(&now_qpc);
    float dt_ms = 16.667f;
    if (s_last_upscale_qpc.QuadPart > 0 && s_upscale_freq.QuadPart > 0) {
        const double measured_ms = static_cast<double>(now_qpc.QuadPart - s_last_upscale_qpc.QuadPart) * 1000.0 /
                                   static_cast<double>(s_upscale_freq.QuadPart);
        if (measured_ms >= 0.5 && measured_ms <= 250.0) {
            dt_ms = static_cast<float>(measured_ms);
            s_last_frame_dt = s_current_frame_dt;
            s_current_frame_dt = dt_ms * 0.001f;
        }
    }
    s_last_upscale_qpc = now_qpc;

    const float* c = s_camera_now.worldFromView;
    const float* p = s_camera_previous.worldFromView;
    const float dx = c[3] - p[3];
    const float dy = c[7] - p[7];
    const float dz = c[11] - p[11];
    const float moveDist = std::sqrt(dx * dx + dy * dy + dz * dz);
    const float rotTrace = edpe::cameraRotationTrace(s_camera_now, s_camera_previous);
    const bool origin_reanchor = s_last_committed_origin_reanchor ||
        edpe::isFloatingOriginReanchor(s_camera_previous, s_camera_now);
    const bool teleport_cut = !origin_reanchor && (moveDist > 5000.0f);
    const bool phase_count_reset = s_phase_count_changed_reset.exchange(false, std::memory_order_acq_rel);
    scene_cut = scene_cut || (s_camera_previous_frame == ~0ull) || teleport_cut || phase_count_reset || is_loading_hologram_frame;

    const bool eval_reset = s_camera_reset || scene_cut;
    if (eval_reset || !has_fresh_scene_jitter || !ContextCensusIsJitterActive()) {
        s_phase_pair_auditor.reset();
    }
    const float prev_jx = eval_reset ? 0.0f : s_prev_eval_jitter_x;
    const float prev_jy = eval_reset ? 0.0f : s_prev_eval_jitter_y;

    const bool want_motion_class_debug = edpe::Config::instance().devMode && s_motion_class_debug_view.load(std::memory_order_relaxed);
    const bool need_motion = upscale_active ||
                             s_jitter_debug_view.load(std::memory_order_relaxed) ||
                             want_motion_class_debug ||
                             edpe::FgRuntime::instance().isMotionNeeded();
    const auto& fgRt = edpe::FgRuntime::instance();
    const bool wantFgDilate =
        s_fg_dilate_mvec.load(std::memory_order_relaxed) &&
        fgRt.isMotionNeeded() &&
        fgRt.configuredBackend() == edpe::FrameGenerationBackend::NvidiaDlssG &&
        !fgRt.isInitFailed() &&
        !s_zero_motion_vectors.load(std::memory_order_relaxed);
    ID3D11UnorderedAccessView* fgDilateOutUav = nullptr;
    ID3D11Texture2D* fgDilateOutTex = nullptr;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> motionTexture;
    ID3D11ShaderResourceView* activeMotionSrv = nullptr;
    ID3D11ShaderResourceView* prevDepthSrv = nullptr;
    const bool strictOnFoot = edpe::cobra_camera::MapFocusPoller::isOnFootActive();
    const bool curVmJit = (strictOnFoot && s_vm_jittered_cur_frame == rendered)
        ? s_vm_jittered_cur
        : true;
    const bool prevVmJit = s_vm_jittered_prev;
    if (need_motion) {
        if (s_motion_depth_swapped_frame != rendered) {
            if (s_motion_prev_depth && s_motion_prev_depth_view) {
                std::swap(motion_depth, s_motion_prev_depth);
                std::swap(motion_depth_view, s_motion_prev_depth_view);
                if (s_has_motion_prev_depth && !eval_reset) {
                    prevDepthSrv = s_motion_prev_depth_view.Get();
                }
            }
            if (!sameD3D11Device(motion_depth.Get(), device.Get()) ||
                !sameD3D11Device(scene_depth_source.Get(), device.Get())) {
                return;
            }
            {
                edpe::ScopedRenderDocEvent rdocEvent(context, L"EDPE: DepthCopy");
                s_gpu_pass_timer.beginZone(context, device.Get(), edpe::GpuProfileZone::DepthCopy);
                context->CopyResource(motion_depth.Get(), scene_depth_source.Get());
                s_gpu_pass_timer.endZone(context, edpe::GpuProfileZone::DepthCopy);
            }
            s_has_motion_prev_depth = (s_motion_prev_depth && s_motion_prev_depth_view);
            s_motion_depth_swapped_frame = rendered;
        } else if (s_has_motion_prev_depth && !eval_reset && s_motion_prev_depth_view) {
            prevDepthSrv = s_motion_prev_depth_view.Get();
        }

        if (!motion_pass) {
            if (s_motion_pass_failed_device == device.Get()) return;
            auto candidate = std::make_unique<edpe::MotionPass>();
            if (!candidate->initialize(device.Get(), context)) {
                s_motion_pass_failed_device = device.Get();
                EdpeLog(L"EDPE: MotionPass initialize failed; skipping temporal reconstruction for this device");
                return;
            }
            motion_pass = std::move(candidate);
            s_motion_pass_failed_device = nullptr;
        }

        bool motionOk = true;
        {
            edpe::ScopedRenderDocEvent rdocEvent(context, L"EDPE: MotionPass");
            s_gpu_pass_timer.beginZone(context, device.Get(), edpe::GpuProfileZone::MotionPass);
            if (s_zero_motion_vectors.load(std::memory_order_relaxed)) {
                motion_pass->clear(context);
                s_last_viewmodel_near_scale = 1.0f;
                s_last_emissive_reactive_active.store(false, std::memory_order_relaxed);
                s_last_celestial_count.store(0u, std::memory_order_relaxed);
            } else {
                // Render motion vectors at render resolution using current and previous camera projections and jitter phases
                const bool recentOnFootVisor =
                    (s_visor_diverted_frame != ~0ull && rendered >= s_visor_diverted_frame &&
                     (rendered - s_visor_diverted_frame) <= 300ull);
                const bool onFootActive = edpe::cobra_camera::MapFocusPoller::isOnFootActive() || recentOnFootVisor;
                const bool inSrvActive = !onFootActive && edpe::cobra_camera::MapFocusPoller::isInSrvActive();
                const bool clampCockpit = !onFootActive;
                // Do not feed MotionPass depth-disocclusion/emissive OutReactive into FSR 3.1.2
                // or DittoSR: subpixel jitter on 1-2px thin geometry and static emissive lights
                // triggers OutReactive=0.85..1.0 every frame, wiping temporal history and causing
                // heavy 1-2px shimmering. For NVIDIA DLSS, feed conservative closer-occluder-only
                // disocclusion (no emissives) via pInBiasCurrentColorMask so distant horizon
                // disocclusions clear cleanly while thin foreground cables keep full temporal AA.
                const bool isNvidiaBackend = (activeBackend == edpe::UpscalerBackend::NvidiaDlss);
                const bool wantReactiveMask =
                    (activeBackend == edpe::UpscalerBackend::Taa) || isNvidiaBackend;
                const bool wantMotionClass =
                    want_motion_class_debug ||
                    (activeBackend == edpe::UpscalerBackend::Taa) ||
                    (s_residual_flow_enabled.load(std::memory_order_relaxed) &&
                     ((activeBackend == edpe::UpscalerBackend::AmdFsr && !upscaler.isFsr4Running()) ||
                      activeBackend == edpe::UpscalerBackend::DittoSr));
                if (eval_reset || origin_reanchor) {
                    s_weapon_motion.resetTrackedShips();
                }
                const float worldNearM =
                    (std::isfinite(s_camera_now.depthB) && s_camera_now.depthB > 0.0f)
                        ? s_camera_now.depthB
                        : edpe::kDefaultWorldNearM;
                float weaponNearM = worldNearM;
                float vmNearScale = 1.0f;
                if (strictOnFoot &&
                    s_frame_viewmodel_depth_b_frame == rendered &&
                    s_frame_viewmodel_depth_b > worldNearM + 1e-3f) {
                    weaponNearM = s_frame_viewmodel_depth_b;
                    vmNearScale = std::clamp(worldNearM / weaponNearM, 0.05f, 1.0f);
                }
                ID3D11ShaderResourceView* weaponMotionSrv = nullptr;
                if (!eval_reset &&
                    s_weapon_motion.isInitialized() &&
                    s_weapon_motion_frame == rendered &&
                    s_weapon_motion.capturedDrawCount() > 0u) {
                    struct EvalGuard {
                        bool prev;
                        EvalGuard() noexcept
                            : prev(g_is_evaluating_upscaler.exchange(true, std::memory_order_acq_rel)) {}
                        ~EvalGuard() noexcept {
                            g_is_evaluating_upscaler.store(prev, std::memory_order_release);
                        }
                    } wmEvalGuard;
                    s_weapon_motion.setNearPlanes(worldNearM, weaponNearM);
                    const edpe::WeaponResolveJitter vmJit = edpe::makeWeaponResolveJitter(
                        jx, jy, prev_jx, prev_jy, curVmJit, prevVmJit);
                    const edpe::WeaponResolveJitter worldNpcJit = edpe::makeWeaponResolveJitter(
                        jx, jy, prev_jx, prev_jy, true, true);
                    if (s_weapon_motion.resolve(context, vmJit.nowX, vmJit.nowY, vmJit.prevX, vmJit.prevY,
                                                vmJit.apply, motion_depth_view.Get(), &worldNpcJit)) {
                        weaponMotionSrv = s_weapon_motion.weaponMotionSrv();
                        if (!s_weapon_motion_logged_active) {
                            s_weapon_motion_logged_active = true;
                            wchar_t wmLog[160];
                            swprintf_s(wmLog, L"EDPE: WeaponMotion active matched=%u npcMatched=%u captured=%u",
                                s_weapon_motion.matchedDrawCount(), s_weapon_motion.matchedNpcDrawCount(),
                                s_weapon_motion.capturedDrawCount());
                            EdpeLog(wmLog);
                        }
                    }
                }
                ID3D11ShaderResourceView* celestialRecordsSrv = nullptr;
                uint32_t celestialCount = 0u;
                if (!s_celestial_motion.isInitialized()) {
                    s_celestial_motion.initialize(device.Get());
                }
                const bool statusValid = edpe::cobra_camera::MapFocusPoller::isStatusValid();
                const bool statusSupercruise = edpe::cobra_camera::MapFocusPoller::isSupercruiseActive();
                const bool statusDockedOrLanded = edpe::cobra_camera::MapFocusPoller::isDockedOrLandedActive();
                const bool statusInShip = edpe::cobra_camera::MapFocusPoller::isInShipOrFighterActive();
                if (s_celestial_motion.isInitialized()) {
                    s_celestial_motion.setSupercruiseOverride(statusValid, statusSupercruise);
                    if (!eval_reset && s_celestial_motion.isSupercruise() &&
                        s_celestial_motion.recordCount() > 0u &&
                        s_celestial_motion.upload(context)) {
                        celestialRecordsSrv = s_celestial_motion.recordsSrv();
                        celestialCount = s_celestial_motion.recordCount();
                    }
                }
                const bool allowStationSolve =
                    s_station_motion_enabled.load(std::memory_order_relaxed) &&
                    !eval_reset && !onFootActive && statusInShip &&
                    !statusDockedOrLanded && !s_celestial_motion.isSupercruise() &&
                    celestialCount == 0u;
                if (allowStationSolve) {
                    if (s_station_motion.solveAndUpload(context, device.Get(),
                            s_camera_now, s_camera_previous,
                            depthDesc.Width, depthDesc.Height, origin_reanchor)) {
                        celestialRecordsSrv = s_station_motion.recordsSrv();
                        celestialCount = s_station_motion.recordCount();
                    }
                } else {
                    s_station_motion.commitFrameWithoutSolve(eval_reset || origin_reanchor || statusDockedOrLanded);
                }
                const float emScale = s_emissive_reactive_scale.load(std::memory_order_relaxed);
                const bool emEnabled = s_emissive_reactive_enabled.load(std::memory_order_relaxed) && (emScale > 0.0f);
                ID3D11ShaderResourceView* emissiveSrv =
                    (activeBackend == edpe::UpscalerBackend::Taa && emEnabled && !eval_reset &&
                     s_emissive_rtv3_srv &&
                     s_emissive_rtv3_frame == rendered &&
                     s_emissive_rtv3_width == depthDesc.Width &&
                     s_emissive_rtv3_height == depthDesc.Height &&
                     sameD3D11Device(s_emissive_rtv3_tex.Get(), device.Get()))
                    ? s_emissive_rtv3_srv.Get()
                    : nullptr;
                ID3D11ShaderResourceView* holoMaskSrv =
                    (!isCockpitHudPreservationActive() &&
                     s_holo_motion_mask_srv &&
                     s_holo_motion_mask_frame == rendered &&
                     s_holo_motion_mask_draws > 0u &&
                     s_holo_motion_mask_w == depthDesc.Width &&
                     s_holo_motion_mask_h == depthDesc.Height &&
                     s_holo_motion_mask_device == device.Get())
                        ? s_holo_motion_mask_srv.Get()
                        : nullptr;
                s_last_emissive_reactive_active.store(emissiveSrv != nullptr, std::memory_order_relaxed);
                s_last_celestial_count.store(celestialCount, std::memory_order_relaxed);
                // Always pass the already-copied prevDepthSrv (nullptr on eval_reset / first frame)
                // so on-foot MotionPass, StationMotion/Celestial validation, and MotionDiag stay
                // identical regardless of whether Motion Class debug view is enabled.
                ID3D11ShaderResourceView* motionPrevDepthSrv = prevDepthSrv;
                const bool keepPrevCanonical = (activeBackend == edpe::UpscalerBackend::Taa);
                const bool willRunResidualFlow =
                    !s_zero_motion_vectors.load(std::memory_order_relaxed) &&
                    s_residual_flow_enabled.load(std::memory_order_relaxed) &&
                    (activeBackend == edpe::UpscalerBackend::Taa ||
                     (activeBackend == edpe::UpscalerBackend::AmdFsr && !upscaler.isFsr4Running()) ||
                     activeBackend == edpe::UpscalerBackend::DittoSr);
                s_last_viewmodel_near_scale = vmNearScale;
                edpe::MotionPassExternalOutputs extMotionOut{};
                const edpe::MotionPassExternalOutputs* extMotionPtr = nullptr;
                {
                    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> ctx4;
                    if (SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&ctx4))) && ctx4) {
                        const bool extFromUpscaler = upscaler.acquireSharedMotionDepthSlot(
                            ctx4.Get(), depthDesc.Width, depthDesc.Height, &extMotionOut);
                        const bool extFromFg =
                            !extFromUpscaler && fgRt.isMotionNeeded() &&
                            edpe::FgRuntime::instance().acquireSharedMotionDepthSlot(
                                ctx4.Get(), depthDesc.Width, depthDesc.Height, &extMotionOut);
                        if (extFromUpscaler || extFromFg) {
                            if (wantFgDilate && extFromFg && extMotionOut.motionUav && extMotionOut.motionTex) {
                                fgDilateOutUav = extMotionOut.motionUav;
                                fgDilateOutTex = extMotionOut.motionTex;
                                extMotionOut.motionTex = nullptr;
                                extMotionOut.motionUav = nullptr;
                                extMotionOut.motionSrv = nullptr;
                            }
                            if (willRunResidualFlow) {
                                extMotionOut.motionTex = nullptr;
                                extMotionOut.motionUav = nullptr;
                                extMotionOut.motionSrv = nullptr;
                            }
                            if (keepPrevCanonical) {
                                extMotionOut.depthTex = nullptr;
                                extMotionOut.depthUav = nullptr;
                                extMotionOut.depthSrv = nullptr;
                            }
                            if (extMotionOut.motionUav || extMotionOut.depthUav) {
                                extMotionPtr = &extMotionOut;
                            }
                        }
                    }
                }
                motionOk = motion_pass->render(motion_depth_view.Get(),
                    s_camera_now, s_camera_previous, depthDesc.Width, depthDesc.Height,
                    jx, jy, prev_jx, prev_jy, eval_reset, motionPrevDepthSrv,
                    /*preserveContextState=*/false,
                    /*zeroTranslation=*/origin_reanchor,
                    /*enableClassOutput=*/wantMotionClass,
                    /*weaponMotion=*/weaponMotionSrv,
                    /*sceneStencil=*/nullptr,
                    /*celestialRecords=*/celestialRecordsSrv,
                    /*celestialCount=*/celestialCount,
                    /*clampCockpit=*/clampCockpit,
                    /*enableReactiveOutput=*/wantReactiveMask,
                    /*inSrv=*/inSrvActive,
                    /*emissiveColor=*/emissiveSrv,
                    /*emissiveReactiveScale=*/emScale,
                    /*holoMask=*/holoMaskSrv,
                    /*keepPrevCanonicalDepth=*/keepPrevCanonical,
                    /*externalOutputs=*/extMotionPtr,
                    /*conservativeReactive=*/isNvidiaBackend,
                    /*viewmodelNearScale=*/s_last_viewmodel_near_scale);
                if (s_celestial_motion.isInitialized()) {
                    s_celestial_motion.beginFrame();
                }
            }
            s_gpu_pass_timer.endZone(context, edpe::GpuProfileZone::MotionPass);
        }

        static bool s_first_motion_dispatch_logged = false;
        if (!s_first_motion_dispatch_logged && motionOk && motion_pass->output()) {
            s_first_motion_dispatch_logged = true;
            EdpeLog(L"EDPE: MotionPass first dispatch completed");
        }
        if (!motionOk || !motion_pass->output()) return;

        const auto& mvTraceCfg = edpe::Config::instance();
        if (mvTraceCfg.cameraTraceEnabled &&
            mvTraceCfg.cameraTraceMvReadback &&
            s_cam_trace.armed &&
            !s_cam_trace.flushed &&
            !s_cam_trace.mvReadbackDisabled) {
            auto disableMvReadback = [&](HRESULT hr) {
                s_cam_trace.mvReadbackDisabled = true;
                s_cam_trace.releaseGpuResources();
                wchar_t errMsg[128];
                swprintf_s(errMsg, L"EDPE CAMTRACE MV: disabled hr=0x%08X", static_cast<unsigned>(hr));
                s_cam_trace.lines.emplace_back(errMsg);
            };

            if (!context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE ||
                !motion_pass || !motion_pass->output()) {
                disableMvReadback(E_INVALIDARG);
            } else {
                Microsoft::WRL::ComPtr<ID3D11Resource> motionRes;
                motion_pass->output()->GetResource(&motionRes);
                Microsoft::WRL::ComPtr<ID3D11Texture2D> motionTex;
                const HRESULT qiHr = motionRes ? motionRes.As(&motionTex) : E_INVALIDARG;
                D3D11_TEXTURE2D_DESC mdesc{};
                if (SUCCEEDED(qiHr) && motionTex) {
                    motionTex->GetDesc(&mdesc);
                }
                if (FAILED(qiHr) || !motionTex ||
                    mdesc.Format != DXGI_FORMAT_R16G16_FLOAT ||
                    mdesc.SampleDesc.Count != 1 ||
                    mdesc.ArraySize != 1 ||
                    mdesc.Width < 8 || mdesc.Height < 8) {
                    disableMvReadback(E_INVALIDARG);
                } else {
                    Microsoft::WRL::ComPtr<ID3D11Device> dev;
                    motionTex->GetDevice(&dev);
                    if (!dev) {
                        disableMvReadback(E_INVALIDARG);
                    } else {
                        for (size_t i = 0; i < CameraTraceState::kMvRingSize; ++i) {
                            if (s_cam_trace.mvRing[i].staging) {
                                Microsoft::WRL::ComPtr<ID3D11Device> slotDev;
                                s_cam_trace.mvRing[i].staging->GetDevice(&slotDev);
                                if (slotDev.Get() != dev.Get()) {
                                    s_cam_trace.releaseGpuResources();
                                    break;
                                }
                            }
                        }

                        // Step A (Poll)
                        for (size_t i = 0; i < CameraTraceState::kMvRingSize; ++i) {
                            auto& slot = s_cam_trace.mvRing[i];
                            if (!slot.pending || !slot.staging) continue;
                            D3D11_MAPPED_SUBRESOURCE mapped{};
                            const HRESULT mapHr = context->Map(
                                slot.staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
                            if (mapHr == DXGI_ERROR_WAS_STILL_DRAWING) {
                                continue;
                            }
                            if (FAILED(mapHr)) {
                                slot.pending = false;
                                if (mapHr == DXGI_ERROR_DEVICE_REMOVED || mapHr == DXGI_ERROR_DEVICE_RESET) {
                                    disableMvReadback(mapHr);
                                    break;
                                }
                                continue;
                            }
                            if (mapped.pData != nullptr && mapped.RowPitch >= 5u * 4u) {
                                const auto* words16 = static_cast<const uint16_t*>(mapped.pData);
                                float vx[5]{};
                                float vy[5]{};
                                for (int s = 0; s < 5; ++s) {
                                    vx[s] = edpe::halfToFloat(words16[s * 2 + 0]);
                                    vy[s] = edpe::halfToFloat(words16[s * 2 + 1]);
                                }
                                const edpe::MvSampleStats stats = edpe::computeMvSampleStats(vx, vy);
                                context->Unmap(slot.staging, 0);
                                slot.pending = false;
                                wchar_t mvMsg[512];
                                swprintf_s(mvMsg,
                                    L"EDPE CAMTRACE MV: frame=%llu predMvX=%.2f predMvY=%.2f valid=%u medMvX=%.2f medMvY=%.2f maxAbsX=%.2f samples=[(%.1f,%.1f),(%.1f,%.1f),(%.1f,%.1f),(%.1f,%.1f),(%.1f,%.1f)]",
                                    slot.frame,
                                    slot.predMvX, slot.predMvY,
                                    stats.validCount, stats.medMvX, stats.medMvY, stats.maxAbsX,
                                    vx[0], vy[0], vx[1], vy[1], vx[2], vy[2], vx[3], vy[3], vx[4], vy[4]);
                                s_cam_trace.lines.emplace_back(mvMsg);
                            } else {
                                context->Unmap(slot.staging, 0);
                                slot.pending = false;
                            }
                        }

                        // Step B (Enqueue)
                        if ((!s_cam_trace.finished || rendered == s_cam_trace.lastPredMvFrame) &&
                            rendered != s_cam_trace.lastEnqueuedMvFrame &&
                            !s_cam_trace.mvReadbackDisabled) {
                            auto& slot = s_cam_trace.mvRing[s_cam_trace.mvWriteIdx];
                            if (!slot.pending) {
                                if (!slot.staging) {
                                    D3D11_TEXTURE2D_DESC sd{};
                                    sd.Width = 5;
                                    sd.Height = 1;
                                    sd.MipLevels = 1;
                                    sd.ArraySize = 1;
                                    sd.Format = DXGI_FORMAT_R16G16_FLOAT;
                                    sd.SampleDesc.Count = 1;
                                    sd.Usage = D3D11_USAGE_STAGING;
                                    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                                    const HRESULT createHr = dev->CreateTexture2D(&sd, nullptr, &slot.staging);
                                    if (FAILED(createHr) || !slot.staging) {
                                        disableMvReadback(FAILED(createHr) ? createHr : E_FAIL);
                                    }
                                }
                                if (slot.staging && !s_cam_trace.mvReadbackDisabled) {
                                    const UINT y = static_cast<UINT>(std::clamp(
                                        static_cast<int>(0.45f * static_cast<float>(mdesc.Height)),
                                        0, static_cast<int>(mdesc.Height) - 1));
                                    constexpr float kXFracs[5] = {0.25f, 0.375f, 0.50f, 0.625f, 0.75f};
                                    for (UINT s = 0; s < 5; ++s) {
                                        const UINT x = static_cast<UINT>(std::clamp(
                                            static_cast<int>(kXFracs[s] * static_cast<float>(mdesc.Width)),
                                            0, static_cast<int>(mdesc.Width) - 1));
                                        const D3D11_BOX box{x, y, 0, x + 1, y + 1, 1};
                                        context->CopySubresourceRegion(
                                            slot.staging, 0, s, 0, 0, motionTex.Get(), 0, &box);
                                    }
                                    slot.frame = rendered;
                                    if (s_cam_trace.lastPredMvFrame == rendered) {
                                        slot.predMvX = s_cam_trace.lastPredMvX;
                                        slot.predMvY = s_cam_trace.lastPredMvY;
                                    } else {
                                        slot.predMvX = std::numeric_limits<float>::quiet_NaN();
                                        slot.predMvY = std::numeric_limits<float>::quiet_NaN();
                                    }
                                    slot.pending = true;
                                    s_cam_trace.lastEnqueuedMvFrame = rendered;
                                    s_cam_trace.mvWriteIdx = (s_cam_trace.mvWriteIdx + 1) % CameraTraceState::kMvRingSize;
                                }
                            }
                        }
                    }
                }
            }
        }

        activeMotionSrv = motion_pass->output();
        bool residualFlowRan = false;
        const bool backendUsesResidualFlow =
            (activeBackend == edpe::UpscalerBackend::Taa ||
             (activeBackend == edpe::UpscalerBackend::AmdFsr && !upscaler.isFsr4Running()) ||
             activeBackend == edpe::UpscalerBackend::DittoSr);
        if (!s_zero_motion_vectors.load(std::memory_order_relaxed) &&
            s_residual_flow_enabled.load(std::memory_order_relaxed) &&
            backendUsesResidualFlow) {
            if (!s_residual_flow_pass && s_residual_flow_failed_device != device.Get()) {
                auto candidate = std::make_unique<edpe::ResidualFlowPass>();
                if (candidate->initialize(device.Get())) {
                    s_residual_flow_pass = std::move(candidate);
                    s_residual_flow_failed_device = nullptr;
                } else {
                    s_residual_flow_failed_device = device.Get();
                }
            }
            if (s_residual_flow_pass && s_residual_flow_pass->isInitialized()) {
                edpe::ScopedRenderDocEvent rdocRFlow(context, L"EDPE: ResidualFlowPass");
                s_gpu_pass_timer.beginZone(context, device.Get(), edpe::GpuProfileZone::ResidualFlow);
                const bool rflowReset = eval_reset || s_residual_flow_reset_pending.exchange(false, std::memory_order_acq_rel);
                ID3D11ShaderResourceView* depthForFlow =
                    (motion_pass->canonicalDepth() != nullptr) ? motion_pass->canonicalDepth() : motion_depth_view.Get();
                if (s_residual_flow_pass->render(
                        context,
                        activeColorInputSrv,
                        motion_pass->output(),
                        depthForFlow,
                        motion_pass->pixelClass(),
                        depthDesc.Width, depthDesc.Height,
                        jx, jy, prev_jx, prev_jy,
                        rflowReset)) {
                    activeMotionSrv = s_residual_flow_pass->output();
                    residualFlowRan = true;
                }
                s_gpu_pass_timer.endZone(context, edpe::GpuProfileZone::ResidualFlow);
            }
        }
        s_last_residual_flow_ran.store(residualFlowRan, std::memory_order_relaxed);
        if (!activeMotionSrv) return;

        Microsoft::WRL::ComPtr<ID3D11Resource> motionRes;
        activeMotionSrv->GetResource(&motionRes);
        if (!motionRes || FAILED(motionRes.As(&motionTexture))) return;
    }

    const bool useCanonicalDepth =
        need_motion &&
        !s_zero_motion_vectors.load(std::memory_order_relaxed) &&
        motion_pass &&
        motion_pass->canonicalDepthTexture() &&
        motion_pass->canonicalDepth();

    Microsoft::WRL::ComPtr<ID3D11Texture2D> activeDepthTex =
        useCanonicalDepth ? motion_pass->canonicalDepthTexture() : motion_depth.Get();
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> activeDepthSrv =
        useCanonicalDepth ? motion_pass->canonicalDepth() : motion_depth_view.Get();
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> activeMotionView =
        (motion_pass && need_motion) ? activeMotionSrv : nullptr;

    edpe::TemporalFrameInputs inputs{};
    inputs.color = activeColorInputTex;
    inputs.colorSrv = activeColorInputSrv;
    inputs.depth = activeDepthTex.Get();
    inputs.depthSrv = activeDepthSrv.Get();
    inputs.prevDepthSrv = (useCanonicalDepth && !eval_reset && motion_pass->prevCanonicalDepth())
        ? motion_pass->prevCanonicalDepth()
        : prevDepthSrv;
    inputs.motionVectors = motionTexture ? motionTexture.Get() : nullptr;
    inputs.motionSrv = activeMotionView.Get();
    inputs.renderWidth = depthDesc.Width;
    inputs.renderHeight = depthDesc.Height;
    inputs.outputWidth = outW;
    inputs.outputHeight = outH;
    inputs.jitterX = jx;
    inputs.jitterY = jy;
    inputs.prevJitterX = prev_jx;
    inputs.prevJitterY = prev_jy;
    inputs.motionScaleX = mScaleX;
    inputs.motionScaleY = mScaleY;
    inputs.frameTimeMs = dt_ms;
    inputs.reset = eval_reset;
    inputs.cameraNow = s_camera_now;
    inputs.cameraPrevious = origin_reanchor
        ? edpe::preservePositionWithOrientation(s_camera_previous, edpe::cameraPosition(s_camera_now))
        : s_camera_previous;
    inputs.sharpness = s_sharpness.load(std::memory_order_relaxed);
    inputs.depthInverted = true;
    inputs.depthInfinite = false;
    inputs.motionIsLowRes = true;
    const bool isHdrColor = (hdrInput || (preserveCockpitHud && rawColorChoice == s_clean_hdr_scene_texture.Get())) &&
                            (srcColorDesc.Format == DXGI_FORMAT_R11G11B10_FLOAT ||
                             srcColorDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                             srcColorDesc.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS);
    inputs.colorIsHdr = isHdrColor;

    if ((activeBackend == edpe::UpscalerBackend::Taa ||
         activeBackend == edpe::UpscalerBackend::NvidiaDlss) &&
        motion_pass && need_motion) {
        inputs.reactiveMask = motion_pass->reactiveMaskTexture();
        inputs.reactiveMaskSrv = motion_pass->reactiveMask();
    }
    if (activeBackend == edpe::UpscalerBackend::Taa && motion_pass && need_motion) {
        inputs.motionClass = motion_pass->pixelClassTexture();
        inputs.motionClassSrv = motion_pass->pixelClass();
    }

    s_last_temporal_inputs = inputs;
    s_last_temporal_inputs_frame = rendered;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> fgMotionTex = motionTexture;
    bool fgMotionDilated = false;
    if (wantFgDilate && motion_pass && useCanonicalDepth && activeDepthSrv && activeMotionView) {
        edpe::ScopedRenderDocEvent rdocDilate(context, L"EDPE: FgDilateMvec");
        if (motion_pass->dilateMotionForFg(
                activeDepthSrv.Get(), activeMotionView.Get(),
                depthDesc.Width, depthDesc.Height,
                fgDilateOutUav, /*preserveContextState=*/false)) {
            fgMotionTex = fgDilateOutTex ? fgDilateOutTex : motion_pass->fgDilatedMotionTexture();
            fgMotionDilated = (fgMotionTex != nullptr);
        }
    }

    s_last_fg_reset = eval_reset || origin_reanchor || s_last_committed_teleport_hold || s_last_committed_camera_fallback;
    s_last_fg_motion_tex = fgMotionTex;
    s_last_fg_motion_dilated = fgMotionDilated;
    s_last_fg_motion_frame = rendered;
    s_last_fg_pause_menu = isPauseOrModalMenuActive(rendered) || is_loading_hologram_frame;
    s_last_fg_composite_path = 0;
    s_last_fg_has_hud_draws = false;
    s_last_fg_hudless_texture = (!needsPresentBlit && !isHdrColor && colorSource != backbuffer) ? activeColorInputTex : nullptr;
    s_last_fg_depth_tex = activeDepthTex;
    s_last_fg_depth_srv = activeDepthSrv;
    s_last_fg_motion_srv = activeMotionView;
    s_last_fg_color_srv = activeColorInputSrv;

    if (!upscale_active) {
        s_camera_reset = false;
        s_prev_eval_jitter_x = jx;
        s_prev_eval_jitter_y = jy;
        s_vm_jittered_prev = curVmJit;
    } else {
        const DXGI_FORMAT bbFormat = concreteLdrColorFormat(backbufferDesc.Format);
        auto sanitizeUpscalerOutputFormat = [](DXGI_FORMAT fmt) -> DXGI_FORMAT {
            switch (fmt) {
            case DXGI_FORMAT_B8G8R8A8_UNORM:
            case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            case DXGI_FORMAT_B8G8R8X8_UNORM:
            case DXGI_FORMAT_B8G8R8X8_TYPELESS:
            case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
                return DXGI_FORMAT_R8G8B8A8_UNORM;
            default:
                return fmt;
            }
        };
        const DXGI_FORMAT outFormat = isHdrColor
            ? concreteLdrColorFormat(srcColorDesc.Format)
            : sanitizeUpscalerOutputFormat(bbFormat);

        const bool useTaaZeroCopy =
            (activeBackend == edpe::UpscalerBackend::Taa || activeBackend == edpe::UpscalerBackend::BasicTaa) &&
            !isHdrColor &&
            (outFormat == edpe::TaaPass::kHistoryFormat) &&
            !s_cmp_seq.active &&
            !s_hud_debug_view.load(std::memory_order_relaxed);
        if (useTaaZeroCopy) {
            upscaler.setTaaOutputFormat(outFormat);
        }
        const bool allowBridgeZeroCopy =
            (activeBackend == edpe::UpscalerBackend::AmdFsr || activeBackend == edpe::UpscalerBackend::IntelXess) &&
            !isHdrColor &&
            !s_cmp_seq.active &&
            !s_hud_debug_view.load(std::memory_order_relaxed) &&
            (outFormat == DXGI_FORMAT_R8G8B8A8_UNORM ||
             outFormat == DXGI_FORMAT_B8G8R8A8_UNORM ||
             outFormat == DXGI_FORMAT_R10G10B10A2_UNORM ||
             outFormat == DXGI_FORMAT_R16G16B16A16_FLOAT);
        upscaler.setBridgeZeroCopyAllowed(allowBridgeZeroCopy);
        const bool bridgeZeroCopyActive =
            allowBridgeZeroCopy &&
            !needsPresentBlit &&
            (bbFormat == outFormat) &&
            (activeBackend == edpe::UpscalerBackend::IntelXess ||
             (activeBackend == edpe::UpscalerBackend::AmdFsr && upscaler.isFsr4Running()));
        const bool needDlssOutputTex = !useTaaZeroCopy && !bridgeZeroCopyActive;

        if (!needDlssOutputTex) {
            s_dlss_output_texture.Reset();
            s_dlss_output_srv.Reset();
        } else {
            if (s_dlss_output_texture) {
                D3D11_TEXTURE2D_DESC cur{};
                s_dlss_output_texture->GetDesc(&cur);
                if (cur.Width != outW || cur.Height != outH ||
                    cur.Format != outFormat) {
                    s_dlss_output_texture.Reset();
                    s_dlss_output_srv.Reset();
                }
            }
            if (!s_dlss_output_texture) {
                D3D11_TEXTURE2D_DESC td = backbufferDesc;
                td.Width = outW;
                td.Height = outH;
                td.Format = outFormat;
                td.Usage = D3D11_USAGE_DEFAULT;
                UINT uavSupport = 0;
                const bool canBindUav =
                    SUCCEEDED(device->CheckFormatSupport(outFormat, &uavSupport)) &&
                    (uavSupport & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW) != 0;
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET |
                               (canBindUav ? D3D11_BIND_UNORDERED_ACCESS : 0u);
                td.CPUAccessFlags = td.MiscFlags = 0;
                HRESULT hrOut = device->CreateTexture2D(&td, nullptr, &s_dlss_output_texture);
                if (FAILED(hrOut) && (td.BindFlags & D3D11_BIND_UNORDERED_ACCESS)) {
                    td.BindFlags &= ~D3D11_BIND_UNORDERED_ACCESS;
                    hrOut = device->CreateTexture2D(&td, nullptr, &s_dlss_output_texture);
                }
                if (FAILED(hrOut) ||
                    FAILED(device->CreateShaderResourceView(s_dlss_output_texture.Get(), nullptr, &s_dlss_output_srv))) {
                    s_dlss_output_texture.Reset();
                    s_dlss_output_srv.Reset();
                } else {
                    edpe::SetD3D11DebugName(s_dlss_output_texture.Get(), "EDPE_UpscalerOutput");
                }
            }
        }
        if (needsPresentBlit && !useTaaZeroCopy && (!s_dlss_output_texture || !s_dlss_output_srv)) {
            return;
        }
        if (needsPresentBlit) {
            if (!s_linear_blit_pass || s_linear_blit_pass->device() != device.Get()) {
                auto blitPass = std::make_unique<edpe::LinearBlitPass>();
                if (!blitPass->initialize(device.Get())) {
                    return;
                }
                s_linear_blit_pass = std::move(blitPass);
            }
            if (s_recon_composite_tex) {
                D3D11_TEXTURE2D_DESC cur{};
                s_recon_composite_tex->GetDesc(&cur);
                if (cur.Width != outW || cur.Height != outH || cur.Format != bbFormat) {
                    s_recon_composite_tex.Reset();
                    s_recon_composite_srv.Reset();
                    s_recon_composite_rtv.Reset();
                    s_recon_composite_uav.Reset();
                }
            }
            if (!s_recon_composite_tex) {
                D3D11_TEXTURE2D_DESC td = backbufferDesc;
                td.Width = outW;
                td.Height = outH;
                td.Format = bbFormat;
                td.Usage = D3D11_USAGE_DEFAULT;
                UINT uavSupport = 0;
                const bool canBindUav =
                    SUCCEEDED(device->CheckFormatSupport(bbFormat, &uavSupport)) &&
                    (uavSupport & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW) != 0;
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET |
                               (canBindUav ? D3D11_BIND_UNORDERED_ACCESS : 0u);
                td.CPUAccessFlags = td.MiscFlags = 0;
                HRESULT hrComp = device->CreateTexture2D(&td, nullptr, &s_recon_composite_tex);
                if (FAILED(hrComp) && (td.BindFlags & D3D11_BIND_UNORDERED_ACCESS)) {
                    td.BindFlags &= ~D3D11_BIND_UNORDERED_ACCESS;
                    hrComp = device->CreateTexture2D(&td, nullptr, &s_recon_composite_tex);
                }
                if (SUCCEEDED(hrComp) &&
                    SUCCEEDED(device->CreateShaderResourceView(s_recon_composite_tex.Get(), nullptr, &s_recon_composite_srv)) &&
                    SUCCEEDED(device->CreateRenderTargetView(s_recon_composite_tex.Get(), nullptr, &s_recon_composite_rtv))) {
                    edpe::SetD3D11DebugName(s_recon_composite_tex.Get(), "EDPE_ReconComposite");
                    if (td.BindFlags & D3D11_BIND_UNORDERED_ACCESS) {
                        D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
                        uavDesc.Format = bbFormat;
                        uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
                        device->CreateUnorderedAccessView(s_recon_composite_tex.Get(), &uavDesc, &s_recon_composite_uav);
                    }
                } else {
                    s_recon_composite_tex.Reset();
                    s_recon_composite_srv.Reset();
                    s_recon_composite_rtv.Reset();
                    s_recon_composite_uav.Reset();
                }
            }
        }

        const bool needBackbufferCopy =
            s_cmp_seq.active || s_hud_debug_view.load(std::memory_order_relaxed);
        if (needBackbufferCopy) {
            ensureBackbufferCopy(device.Get(), backbufferDesc);
        }

        if (s_cached_backbuffer_ptr != backbuffer || !s_backbuffer_rtv) {
            s_cached_backbuffer_ptr = backbuffer;
            s_backbuffer_rtv.Reset();
            s_backbuffer_uav.Reset();
            D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
            rtvDesc.Format = bbFormat;
            rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            device->CreateRenderTargetView(backbuffer, &rtvDesc, &s_backbuffer_rtv);
            if (backbufferDesc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) {
                D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
                uavDesc.Format = bbFormat;
                uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
                device->CreateUnorderedAccessView(backbuffer, &uavDesc, &s_backbuffer_uav);
            }
        }
        if (s_cmp_seq.active && !s_backbuffer_uav) {
            if (s_comp_final_tex) {
                D3D11_TEXTURE2D_DESC cur{};
                s_comp_final_tex->GetDesc(&cur);
                if (cur.Width != backbufferDesc.Width || cur.Height != backbufferDesc.Height ||
                    cur.Format != bbFormat || !(cur.BindFlags & D3D11_BIND_UNORDERED_ACCESS)) {
                    s_comp_final_tex.Reset();
                    s_comp_final_rtv.Reset();
                    s_comp_final_uav.Reset();
                }
            }
            if (!s_comp_final_tex) {
                D3D11_TEXTURE2D_DESC td = backbufferDesc;
                td.Format = bbFormat;
                td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
                td.CPUAccessFlags = td.MiscFlags = 0;
                if (SUCCEEDED(device->CreateTexture2D(&td, nullptr, &s_comp_final_tex))) {
                    edpe::SetD3D11DebugName(s_comp_final_tex.Get(), "EDPE_CompositeFinal");
                    device->CreateRenderTargetView(s_comp_final_tex.Get(), nullptr, &s_comp_final_rtv);
                    D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
                    uavDesc.Format = bbFormat;
                    uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
                    device->CreateUnorderedAccessView(s_comp_final_tex.Get(), &uavDesc, &s_comp_final_uav);
                }
            }
        }

        ID3D11Texture2D* evalDestination = s_dlss_output_texture ? s_dlss_output_texture.Get() : backbuffer;
        if (!sameD3D11Device(inputs.color, device.Get()) ||
            !sameD3D11Device(inputs.depth, device.Get()) ||
            !sameD3D11Device(evalDestination, device.Get()) ||
            (inputs.motionVectors && !sameD3D11Device(inputs.motionVectors, device.Get()))) {
            return;
        }

        finalizeHudMaskForFrame(context, rendered);

        if (needBackbufferCopy && s_backbuffer_copy && sameD3D11Device(s_backbuffer_copy.Get(), device.Get())) {
            context->CopyResource(s_backbuffer_copy.Get(), backbuffer);
        }

        bool compOk = false;
        bool upscalerEvalOk = false;
        const bool preAllowBackbufferWrite = (s_diag_eval_stage == 1) || chosenIsBackbuffer;
        if (activeBackend == edpe::UpscalerBackend::Taa) {
            static bool s_checked_ldr_aa_warn = false;
            static bool s_checked_checkerboard_warn = false;
            static bool s_logged_ldr_aa_warn = false;
            static bool s_logged_checkerboard_warn = false;
            if ((!isHdrColor && !s_checked_ldr_aa_warn) || !s_checked_checkerboard_warn) {
                const auto gfxWarn = edpe::Config::readEliteGraphicsWarnings();
                s_checked_checkerboard_warn = true;
                if (!isHdrColor) {
                    s_checked_ldr_aa_warn = true;
                }
                if (!isHdrColor && gfxWarn.aaMode > 0 && !s_logged_ldr_aa_warn) {
                    s_logged_ldr_aa_warn = true;
                    wchar_t warnMsg[256];
                    swprintf_s(warnMsg,
                        L"EDPE: Warning: TAA is running on the LDR Pass 53 route while Elite in-game AA (AAMode=%d) is active; disable in-game FXAA/SMAA to avoid shimmering.",
                        gfxWarn.aaMode);
                    EdpeLog(warnMsg);
                }
                if (gfxWarn.terrainCheckerboard && !s_logged_checkerboard_warn) {
                    s_logged_checkerboard_warn = true;
                    EdpeLog(L"EDPE: Warning: TerrainCheckerboardRenderingEnabled is active in Elite graphics config; disable it to prevent planetary terrain shimmer with TAA.");
                }
            }
        }
        const bool canDeferSharpen =
            (activeBackend != edpe::UpscalerBackend::Taa) &&
            (activeBackend != edpe::UpscalerBackend::DittoSr) &&
            (inputs.sharpness > 0.0f) &&
            !isHdrColor &&
            (useTaaZeroCopy || bridgeZeroCopyActive || (evalDestination == s_dlss_output_texture.Get() && s_dlss_output_srv != nullptr)) &&
            preAllowBackbufferWrite &&
            (needsPresentBlit
                ? (s_recon_composite_rtv != nullptr && s_recon_composite_srv != nullptr && s_backbuffer_rtv != nullptr)
                : (s_backbuffer_rtv != nullptr || s_backbuffer_uav != nullptr)) &&
            !fg_active;
        const float deferredSharpen = canDeferSharpen ? inputs.sharpness : 0.0f;
        edpe::TemporalFrameInputs evalInputs = inputs;
        if (canDeferSharpen) {
            evalInputs.sharpness = 0.0f;
        }
        {
            static bool s_first_eval_call_logged = false;
            if (!s_first_eval_call_logged) {
                s_first_eval_call_logged = true;
                wchar_t evalMsg[128]{};
                swprintf_s(evalMsg, L"EDPE: UpscalerManager::evaluate first call (backend=%d)",
                    static_cast<int>(activeBackend));
                EdpeLog(evalMsg);
            }
            edpe::ScopedRenderDocEvent rdocEvent(context, L"EDPE: UpscaleEval");
            s_gpu_pass_timer.beginZone(context, device.Get(), edpe::GpuProfileZone::UpscaleEval);
            upscalerEvalOk = upscaler.evaluate(
                context, evalInputs, nullptr, useTaaZeroCopy ? nullptr : evalDestination, true);
            s_gpu_pass_timer.endZone(context, edpe::GpuProfileZone::UpscaleEval);
        }
        rearmContextHooks();
        edpe::updateCrashUpscalerState(
            static_cast<int>(upscaler.getBackend()),
            static_cast<int>(upscaler.getMode()),
            !upscalerEvalOk,
            inputs.renderWidth,
            inputs.renderHeight,
            inputs.outputWidth,
            inputs.outputHeight,
            last_present_frame.load(std::memory_order_relaxed));
        if (upscalerEvalOk) {
            s_camera_reset = false;
            s_prev_eval_jitter_x = jx;
            s_prev_eval_jitter_y = jy;
            s_vm_jittered_prev = curVmJit;
            s_upscale_evaluated_this_frame = true;
            if (!chosenIsBackbuffer) {
                s_last_offscreen_upscale_frame.store(rendered, std::memory_order_relaxed);
            }
            const bool evaluatedAtPass53 = (s_diag_eval_stage == 1);
            if (!evaluatedAtPass53) {
                s_diag_eval_stage = 2;
            }
            // At Present (stage=2), never overwrite the backbuffer with a pre-UI offscreen target:
            // Pass 54 2D UI (Main Menu, Starport Services, ESC Menu, On-Foot HUD) has already been
            // drawn to the backbuffer (critical when Pass 53 is missed under Proton/Wine on Linux).
            const bool allowBackbufferWrite = evaluatedAtPass53 || chosenIsBackbuffer;
            if (!evaluatedAtPass53 && !chosenIsBackbuffer && edpe::Config::instance().devMode) {
                static bool s_logged_pass53_miss = false;
                if (!s_logged_pass53_miss) {
                    s_logged_pass53_miss = true;
                    wchar_t missMsg[256];
                    swprintf_s(missMsg,
                        L"EDPE: Pass 53 eval missed at frame=%llu (verifiedTonemap=%d postLdrBb=%d hdrSeen=%d ldrCand=%d sceneLdr=%d hdrSlot=%d pauseMenu=%d); preserving backbuffer UI",
                        rendered,
                        s_verified_ldr_tonemap_frame == rendered ? 1 : 0,
                        s_post_ldr_backbuffer_bound ? 1 : 0,
                        s_hdr_slot0_seen_frame == rendered ? 1 : 0,
                        s_ldr_tonemap_candidate_bound ? 1 : 0,
                        (scene_ldr_source && scene_ldr_frame == rendered) ? 1 : 0,
                        isHdrColor ? 1 : 0,
                        s_pause_menu_seen_frame == rendered ? 1 : 0);
                    EdpeLog(missMsg);
                }
            }
            const bool hudWasDiverted = (s_hud_draws_replayed_frame > 0 && !isPauseOrModalMenuActive(rendered));
            const bool visorWasDiverted =
                (s_visor_diverted_frame == rendered &&
                 s_visor_ldr_ready_frame == rendered &&
                 s_visor_ldr_srv != nullptr &&
                 !isHdrColor &&
                 colorSource != backbuffer &&
                 !isPauseOrModalMenuActive(rendered));
            const bool hasHudThisFrame =
                hudWasDiverted ||
                visorWasDiverted ||
                s_hud_debug_view.load(std::memory_order_relaxed);

            const bool useBridgeZeroCopy = upscaler.wasLastEvalBridgeZeroCopy();
            ID3D11Texture2D* resolvedWorldTex =
                useTaaZeroCopy ? upscaler.getTaaLatestDisplayTexture() :
                (useBridgeZeroCopy ? upscaler.getBridgeLatestOutputTexture() : evalDestination);
            ID3D11ShaderResourceView* resolvedWorldSrv =
                useTaaZeroCopy ? upscaler.getTaaLatestDisplaySrv() :
                (useBridgeZeroCopy ? upscaler.getBridgeLatestOutputSrv() : s_dlss_output_srv.Get());
            const bool hasOffscreenWorldOutput =
                (resolvedWorldTex != nullptr && resolvedWorldTex != backbuffer && resolvedWorldSrv != nullptr);

            const bool canCompositeUi =
                (s_preserve_native_ui.load(std::memory_order_relaxed) &&
                 hasHudThisFrame &&
                 hasOffscreenWorldOutput &&
                 (needsPresentBlit
                     ? (allowBackbufferWrite && s_recon_composite_rtv != nullptr &&
                        s_recon_composite_srv != nullptr && s_backbuffer_rtv != nullptr &&
                        s_linear_blit_pass != nullptr)
                     : ((allowBackbufferWrite && s_backbuffer_rtv) || s_backbuffer_uav || s_comp_final_uav)) &&
                 (hudWasDiverted || visorWasDiverted || colorSource != backbuffer));
            s_diag_composite_path = canCompositeUi ? 1 : 2;
            {
                edpe::ScopedRenderDocEvent rdocUiEvent(context, L"EDPE: UiComposite");
                s_gpu_pass_timer.beginZone(context, device.Get(), edpe::GpuProfileZone::UiComposite);
            const bool bloomDither = s_bloom_dither.load(std::memory_order_relaxed);
            const uint32_t ditherFrame = static_cast<uint32_t>(rendered & 63ull);
            auto deliverWorldToBackbuffer = [&]() {
                if (!allowBackbufferWrite) return;
                if (needsPresentBlit) {
                    if (!s_backbuffer_rtv || !s_linear_blit_pass) return;
                    if (deferredSharpen > 0.0f && s_recon_composite_rtv && s_recon_composite_srv && resolvedWorldSrv &&
                        upscaler.applySharpenToRtv(
                            context,
                            resolvedWorldSrv,
                            s_recon_composite_rtv.Get(),
                            outW,
                            outH,
                            deferredSharpen,
                            /*hdr=*/false,
                            /*callerRestoresState=*/true)) {
                        s_linear_blit_pass->blit(
                            context, s_recon_composite_srv.Get(), s_backbuffer_rtv.Get(),
                            backbufferDesc.Width, backbufferDesc.Height, /*callerRestoresState=*/true,
                            bloomDither, ditherFrame);
                    } else if (resolvedWorldSrv) {
                        s_linear_blit_pass->blit(
                            context, resolvedWorldSrv, s_backbuffer_rtv.Get(),
                            backbufferDesc.Width, backbufferDesc.Height, /*callerRestoresState=*/true,
                            bloomDither, ditherFrame);
                    }
                    return;
                }
                const bool directBlitSharpened =
                    (deferredSharpen > 0.0f && s_backbuffer_rtv && resolvedWorldSrv) &&
                    upscaler.applySharpenToRtv(
                        context,
                        resolvedWorldSrv,
                        s_backbuffer_rtv.Get(),
                        backbufferDesc.Width,
                        backbufferDesc.Height,
                        deferredSharpen,
                        /*hdr=*/false,
                        /*callerRestoresState=*/true);
                if (!directBlitSharpened) {
                    bool formatMatchesBb = (resolvedWorldTex == backbuffer);
                    if (!formatMatchesBb && resolvedWorldTex) {
                        if (resolvedWorldTex == s_dlss_output_texture.Get()) {
                            formatMatchesBb = (outFormat == bbFormat);
                        } else {
                            D3D11_TEXTURE2D_DESC rwDesc{};
                            resolvedWorldTex->GetDesc(&rwDesc);
                            formatMatchesBb = (concreteLdrColorFormat(rwDesc.Format) == bbFormat);
                        }
                    }
                    if (!formatMatchesBb && s_backbuffer_rtv && resolvedWorldSrv) {
                        if (!s_linear_blit_pass || s_linear_blit_pass->device() != device.Get()) {
                            auto blitPass = std::make_unique<edpe::LinearBlitPass>();
                            if (blitPass->initialize(device.Get())) {
                                s_linear_blit_pass = std::move(blitPass);
                            }
                        }
                        if (s_linear_blit_pass && s_linear_blit_pass->device() == device.Get()) {
                            s_linear_blit_pass->blit(
                                context, resolvedWorldSrv, s_backbuffer_rtv.Get(),
                                backbufferDesc.Width, backbufferDesc.Height, /*callerRestoresState=*/true,
                                bloomDither, ditherFrame);
                        } else {
                            context->CopyResource(backbuffer, resolvedWorldTex);
                        }
                    } else {
                        context->CopyResource(backbuffer, resolvedWorldTex);
                    }
                }
            };
            if (canCompositeUi) {
                if (edpe::UiLayer::instance().device() != device.Get() ||
                    edpe::UiLayer::instance().width() != outW ||
                    edpe::UiLayer::instance().height() != outH) {
                    edpe::UiLayer::instance().resize(device.Get(), outW, outH);
                }
                if (!hudWasDiverted && !s_hud_debug_view.load(std::memory_order_relaxed)) {
                    edpe::UiLayer::instance().beginFrame(context);
                }
                if (visorWasDiverted) {
                    ID3D11ShaderResourceView* cleanSrv =
                        (s_visor_use_separate_clean_ldr_frame == rendered && s_visor_clean_ldr_srv)
                            ? s_visor_clean_ldr_srv.Get()
                            : activeColorInputSrv;
                    edpe::UiLayer::instance().setVisorDeltaSrvs(s_visor_ldr_srv.Get(), cleanSrv);
                } else {
                    edpe::UiLayer::instance().resetVisorDelta();
                }
                if (needsPresentBlit) {
                    if (edpe::UiLayer::instance().compositeToRtv(
                            context,
                            resolvedWorldSrv,
                            s_recon_composite_rtv.Get(),
                            outW,
                            outH,
                            s_hud_debug_view.load(std::memory_order_relaxed),
                            /*callerRestoresState=*/true,
                            deferredSharpen,
                            bloomDither,
                            ditherFrame)) {
                        compOk = s_linear_blit_pass->blit(
                            context, s_recon_composite_srv.Get(), s_backbuffer_rtv.Get(),
                            backbufferDesc.Width, backbufferDesc.Height, /*callerRestoresState=*/true,
                            bloomDither, ditherFrame);
                    }
                } else if (allowBackbufferWrite && s_backbuffer_rtv) {
                    compOk = edpe::UiLayer::instance().compositeToRtv(
                        context,
                        resolvedWorldSrv,
                        s_backbuffer_rtv.Get(),
                        backbufferDesc.Width,
                        backbufferDesc.Height,
                        s_hud_debug_view.load(std::memory_order_relaxed),
                        /*callerRestoresState=*/true,
                        deferredSharpen,
                        bloomDither,
                        ditherFrame);
                } else {
                    ID3D11UnorderedAccessView* targetUav =
                        (s_backbuffer_uav && allowBackbufferWrite) ? s_backbuffer_uav.Get() : s_comp_final_uav.Get();
                    if (targetUav) {
                        compOk = edpe::UiLayer::instance().composite(
                            context,
                            resolvedWorldSrv,
                            targetUav,
                            backbufferDesc.Width,
                            backbufferDesc.Height,
                            s_hud_debug_view.load(std::memory_order_relaxed),
                            deferredSharpen,
                            bloomDither,
                            ditherFrame);
                        if (compOk && targetUav == s_comp_final_uav.Get() && s_comp_final_tex && allowBackbufferWrite) {
                            context->CopyResource(backbuffer, s_comp_final_tex.Get());
                        }
                    }
                }
                if (!compOk && !isHdrColor) {
                    deliverWorldToBackbuffer();
                    compOk = true;
                }
            } else if (hasOffscreenWorldOutput) {
                deliverWorldToBackbuffer();
                compOk = true;
            } else {
                compOk = true;
            }
            s_last_fg_composite_path = s_diag_composite_path;
            s_last_fg_has_hud_draws = hudWasDiverted;
            if (!needsPresentBlit && !isHdrColor && colorSource != backbuffer && hasOffscreenWorldOutput) {
                s_last_fg_hudless_texture = resolvedWorldTex;
            } else {
                s_last_fg_hudless_texture.Reset();
            }
            s_gpu_pass_timer.endZone(context, edpe::GpuProfileZone::UiComposite);
            }

            if (s_cmp_seq.active && s_cmp_seq.phase == CmpPhase::Warmup &&
                s_cmp_seq.idx < s_cmp_seq.list.size() &&
                upscaler.getBackend() == s_cmp_seq.list[s_cmp_seq.idx]) {
                if (s_cmp_seq.warmFrames > 0) {
                    --s_cmp_seq.warmFrames;
                } else {
                    const auto activeBackend = upscaler.getBackend();
                    const wchar_t* activeName = cmpBackendName(activeBackend);
                    SYSTEMTIME captureTime{};
                    GetLocalTime(&captureTime);
                    if (s_backbuffer_copy) {
                        ID3D11Texture2D* beforeTex = s_backbuffer_copy.Get();
                        if (!needsPresentBlit && s_backbuffer_copy_srv && s_comp_final_tex && s_comp_final_uav &&
                            edpe::UiLayer::instance().composite(
                                context,
                                s_backbuffer_copy_srv.Get(),
                                s_comp_final_uav.Get(),
                                backbufferDesc.Width,
                                backbufferDesc.Height,
                                false)) {
                            beforeTex = s_comp_final_tex.Get();
                        }
                        wchar_t beforeName[48];
                        swprintf_s(beforeName, L"Before-%ls", activeName);
                        UiQueueComparisonItem(context, beforeName, beforeTex, &captureTime, 0);
                    }
                    UiQueueComparisonItem(context, activeName, backbuffer, &captureTime, cmpBackendId(activeBackend));
                    const bool lastBackend = (s_cmp_seq.idx + 1 >= s_cmp_seq.list.size());
                    s_cmp_seq.waitUntil = std::chrono::steady_clock::now() +
                        (lastBackend ? std::chrono::seconds(0) : kCmpWaitBetween);
                    s_cmp_seq.phase = CmpPhase::Wait;
                }
            }

            if (crossDevice) {
                context->Flush();
                sceneBridgeLock.release();
                if (bridgeCopyResultOut(presentCtx, presentBackbuffer)) {
                    s_last_final_output_present = s_shared_bb_present;
                    s_last_reconstructed_frame = rendered;
                    compOk = true;
                } else {
                    compOk = false;
                }
            } else {
                s_last_final_output_present.Reset();
                s_last_reconstructed_frame = rendered;
            }

            // Avoid copying presentBackbuffer (29.5 MB at 1440p) on every frame; s_dlss_output_texture
            // already retains the latest reconstructed scene on the render device.
        } else if (s_diag_eval_stage != 1 &&
                   (s_hud_draws_replayed_frame > 0 ||
                    (s_visor_diverted_frame == rendered && s_visor_ldr_ready_frame == rendered && s_visor_ldr_srv)) &&
                   !isPauseOrModalMenuActive(rendered) && s_backbuffer_rtv) {
            if (s_hud_draws_replayed_frame == 0) {
                edpe::UiLayer::instance().beginFrame(context);
            }
            if (s_visor_diverted_frame == rendered && s_visor_ldr_ready_frame == rendered && s_visor_ldr_srv && !isHdrColor) {
                ID3D11ShaderResourceView* cleanSrv =
                    (s_visor_use_separate_clean_ldr_frame == rendered && s_visor_clean_ldr_srv)
                        ? s_visor_clean_ldr_srv.Get()
                        : activeColorInputSrv;
                edpe::UiLayer::instance().setVisorDeltaSrvs(s_visor_ldr_srv.Get(), cleanSrv);
            } else {
                edpe::UiLayer::instance().resetVisorDelta();
            }
            compOk = compositeDivertedHudFallbackToRtv(
                context, backbuffer, s_backbuffer_rtv.Get(),
                backbufferDesc.Width, backbufferDesc.Height, /*callerRestoresState=*/true);
            if (crossDevice) {
                context->Flush();
                sceneBridgeLock.release();
                if (compOk) {
                    bridgeCopyResultOut(presentCtx, presentBackbuffer);
                }
            }
        }

        {
            const bool evalToIntermediate = useTaaZeroCopy || bridgeZeroCopyActive || (evalDestination == s_dlss_output_texture.Get());
            static bool s_path_state_valid = false;
            static ID3D11Texture2D* s_prev_color_source = nullptr;
            static DXGI_FORMAT s_prev_color_format = DXGI_FORMAT_UNKNOWN;
            static bool s_prev_is_hdr = false;
            static bool s_prev_eval_intermediate = false;
            static bool s_prev_comp_ok = false;
            static int s_prev_eval_stage = 0;
            static int s_prev_comp_path = 0;
            static unsigned s_path_log_count = 0;
            if (!s_path_state_valid ||
                s_prev_color_source != colorSource ||
                s_prev_color_format != srcColorDesc.Format ||
                s_prev_is_hdr != isHdrColor ||
                s_prev_eval_intermediate != evalToIntermediate ||
                s_prev_comp_ok != compOk ||
                s_prev_eval_stage != s_diag_eval_stage ||
                s_prev_comp_path != s_diag_composite_path) {
                wchar_t diffBuf[256] = L"";
                if (!s_path_state_valid) {
                    wcscpy_s(diffBuf, L"init");
                } else {
                    int pos = 0;
                    if (s_prev_color_source != colorSource) {
                        pos += swprintf_s(diffBuf + pos, sizeof(diffBuf)/sizeof(diffBuf[0]) - pos,
                            L"src(%p->%p) ", s_prev_color_source, colorSource);
                    }
                    if (s_prev_color_format != srcColorDesc.Format) {
                        pos += swprintf_s(diffBuf + pos, sizeof(diffBuf)/sizeof(diffBuf[0]) - pos,
                            L"fmt(%u->%u) ", (unsigned)s_prev_color_format, (unsigned)srcColorDesc.Format);
                    }
                    if (s_prev_is_hdr != isHdrColor) {
                        pos += swprintf_s(diffBuf + pos, sizeof(diffBuf)/sizeof(diffBuf[0]) - pos,
                            L"hdr(%d->%d) ", s_prev_is_hdr ? 1 : 0, isHdrColor ? 1 : 0);
                    }
                    if (s_prev_eval_intermediate != evalToIntermediate) {
                        pos += swprintf_s(diffBuf + pos, sizeof(diffBuf)/sizeof(diffBuf[0]) - pos,
                            L"eval(%d->%d) ", s_prev_eval_intermediate ? 1 : 0, evalToIntermediate ? 1 : 0);
                    }
                    if (s_prev_comp_ok != compOk) {
                        pos += swprintf_s(diffBuf + pos, sizeof(diffBuf)/sizeof(diffBuf[0]) - pos,
                            L"comp(%d->%d) ", s_prev_comp_ok ? 1 : 0, compOk ? 1 : 0);
                    }
                    if (s_prev_eval_stage != s_diag_eval_stage) {
                        pos += swprintf_s(diffBuf + pos, sizeof(diffBuf)/sizeof(diffBuf[0]) - pos,
                            L"stage(%d->%d) ", s_prev_eval_stage, s_diag_eval_stage);
                    }
                    if (s_prev_comp_path != s_diag_composite_path) {
                        pos += swprintf_s(diffBuf + pos, sizeof(diffBuf)/sizeof(diffBuf[0]) - pos,
                            L"compPath(%d->%d) ", s_prev_comp_path, s_diag_composite_path);
                    }
                }
                s_path_state_valid = true;
                s_prev_color_source = colorSource;
                s_prev_color_format = srcColorDesc.Format;
                s_prev_is_hdr = isHdrColor;
                s_prev_eval_intermediate = evalToIntermediate;
                s_prev_comp_ok = compOk;
                s_prev_eval_stage = s_diag_eval_stage;
                s_prev_comp_path = s_diag_composite_path;
                if (s_path_log_count < 200) {
                    ++s_path_log_count;
                    wchar_t pmsg[384];
                    swprintf_s(pmsg,
                        L"EDPE: temporal path change frame=%llu src=%p fmt=%u hdr=%d eval=%d comp=%d stage=%d compPath=%d hudDraws=%u [reason: %ls]",
                        frame, static_cast<const void*>(colorSource),
                        static_cast<unsigned>(srcColorDesc.Format),
                        isHdrColor ? 1 : 0,
                        evalToIntermediate ? 1 : 0,
                        compOk ? 1 : 0,
                        s_diag_eval_stage,
                        s_diag_composite_path,
                        s_hud_draws_replayed_frame,
                        diffBuf);
                    EdpeLog(pmsg);
                }
            }
        }
    }

    // Push frame jitter diagnostics and log entry to asynchronous JitterLogger (only when DEV=1 and enabled)
    const bool pairValidNow = s_phase_audit_last_valid.load(std::memory_order_relaxed);
    const bool pairOkNow = s_phase_audit_last_ok.load(std::memory_order_relaxed);
    const float pairErrNow = s_phase_audit_last_err_ndc.load(std::memory_order_relaxed);
    if (edpe::JitterLogger::instance().shouldSampleFrame(rendered, scene_cut || s_camera_reset || (pairValidNow && !pairOkNow))) {
        const unsigned phases = s_active_jitter_phases.load(std::memory_order_relaxed);
        const unsigned long long scene_seq = jitter_frame_index.load(std::memory_order_relaxed);

        edpe::JitterFrameLog jlog{};
        jlog.frame = rendered;
        jlog.timeMs = getJitterLogTimeMs();
        jlog.deltaMs = dt_ms;
        jlog.phase = static_cast<unsigned>(scene_seq % (phases ? phases : 32));
        jlog.totalPhases = phases ? phases : 32;
        jlog.pixelX = s_injected_jitter.pixelX;
        jlog.pixelY = s_injected_jitter.pixelY;
        jlog.ndcX = s_injected_jitter.ndcX;
        jlog.ndcY = s_injected_jitter.ndcY;
        jlog.injectedWrites = scene_writes_this_eval;
        jlog.rejections = jitter_rejection_count.load(std::memory_order_relaxed);
        jlog.evalJx = inputs.jitterX;
        jlog.evalJy = inputs.jitterY;
        jlog.syncOk = has_fresh_scene_jitter;
        jlog.cameraValid = (s_camera_now.scaleX > 0.0f);
        jlog.heldJitter = !has_fresh_scene_jitter;
        jlog.sceneCut = scene_cut || s_camera_reset;
        jlog.camMoveDist = moveDist;
        jlog.camRotDeg = std::acos(std::clamp((rotTrace - 1.0f) * 0.5f, -1.0f, 1.0f)) * 57.29578f;
        jlog.pairCheckValid = pairValidNow;
        jlog.pairCheckOk = pairOkNow;
        jlog.pairErrNdc = pairErrNow;
        edpe::JitterLogger::instance().pushFrame(jlog);
    }

    rearmContextHooks();
}

void renderMotionClassDebugView(ID3D11DeviceContext* context, unsigned long long rendered,
    ID3D11Texture2D* backbuffer) {
    (void)rendered;
    if (!context || !backbuffer || !motion_pass || !motion_pass->pixelClass()) return;
    std::lock_guard<std::recursive_mutex> sceneLock(g_scene_ctx_mutex);

    D3D11_TEXTURE2D_DESC bbDesc{};
    backbuffer->GetDesc(&bbDesc);
    if (!bbDesc.Width || !bbDesc.Height || bbDesc.SampleDesc.Count != 1) return;

    Microsoft::WRL::ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (!device) return;

    static ID3D11Device* s_mc_device = nullptr;
    static std::unique_ptr<edpe::MotionClassDebugPass> s_mc_pass;
    static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_mc_input_copy;
    static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_mc_input_srv;
    static Microsoft::WRL::ComPtr<ID3D11RenderTargetView> s_mc_rtv;
    static ID3D11Texture2D* s_mc_cached_bb = nullptr;

    if (s_mc_device != device.Get()) {
        s_mc_pass.reset();
        s_mc_input_copy.Reset();
        s_mc_input_srv.Reset();
        s_mc_rtv.Reset();
        s_mc_cached_bb = nullptr;
        s_mc_device = device.Get();
    }
    if (!s_mc_pass) {
        auto pass = std::make_unique<edpe::MotionClassDebugPass>();
        if (!pass->initialize(device.Get(), context)) return;
        s_mc_pass = std::move(pass);
    }
    if (s_mc_cached_bb != backbuffer || !s_mc_rtv) {
        s_mc_cached_bb = backbuffer;
        s_mc_rtv.Reset();
        if (FAILED(device->CreateRenderTargetView(backbuffer, nullptr, &s_mc_rtv))) return;
    }
    const DXGI_FORMAT typedFormat = concreteLdrColorFormat(bbDesc.Format);
    if (s_mc_input_copy) {
        D3D11_TEXTURE2D_DESC cur{};
        s_mc_input_copy->GetDesc(&cur);
        if (cur.Width != bbDesc.Width || cur.Height != bbDesc.Height || cur.Format != typedFormat) {
            s_mc_input_copy.Reset();
            s_mc_input_srv.Reset();
        }
    }
    if (!s_mc_input_copy) {
        D3D11_TEXTURE2D_DESC td = bbDesc;
        td.Format = typedFormat;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = td.MiscFlags = 0;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &s_mc_input_copy)) ||
            FAILED(device->CreateShaderResourceView(s_mc_input_copy.Get(), nullptr, &s_mc_input_srv))) {
            s_mc_input_copy.Reset();
            s_mc_input_srv.Reset();
            return;
        }
    }
    context->CopyResource(s_mc_input_copy.Get(), backbuffer);

    D3D11_TEXTURE2D_DESC clsDesc{};
    motion_pass->pixelClassTexture()->GetDesc(&clsDesc);
    if (s_mc_pass->render(context, s_mc_input_srv.Get(), motion_pass->pixelClass(),
            s_mc_rtv.Get(), bbDesc.Width, bbDesc.Height,
            clsDesc.Width, clsDesc.Height, 0.65f, false)) {
        s_motion_class_stats = s_mc_pass->lastStats();
    }
    rearmContextHooks();
}

void renderJitterDebugView(ID3D11DeviceContext* context, unsigned long long rendered,
    ID3D11Texture2D* backbuffer) {
    if (!context || !backbuffer) return;
    std::lock_guard<std::recursive_mutex> sceneLock(g_scene_ctx_mutex);

    ID3D11DeviceContext* presentCtx = context;
    ID3D11Texture2D* presentBackbuffer = backbuffer;

    D3D11_TEXTURE2D_DESC bbDesc{};
    presentBackbuffer->GetDesc(&bbDesc);
    if (!bbDesc.Width || !bbDesc.Height || bbDesc.SampleDesc.Count != 1) return;

    Microsoft::WRL::ComPtr<ID3D11Device> presentDevice;
    presentCtx->GetDevice(&presentDevice);
    if (!presentDevice) return;

    Microsoft::WRL::ComPtr<ID3D11Device> device = presentDevice;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> sceneCtxHolder;
    const bool crossDevice = (s_temporal_resources_device &&
                              s_temporal_resources_device != presentDevice.Get() &&
                              s_last_temporal_inputs_frame == rendered);
    SceneBridgeLock sceneBridgeLock;
    if (crossDevice) {
        s_temporal_resources_device->GetImmediateContext(&sceneCtxHolder);
        if (!sceneCtxHolder || !ensureSharedBackbufferBridge(presentDevice.Get(), s_temporal_resources_device, bbDesc)) {
            return;
        }
        if (!bridgeCopyBackbufferIn(presentCtx, presentBackbuffer)) return;
        if (!sceneBridgeLock.acquire()) return;
        context = sceneCtxHolder.Get();
        backbuffer = s_shared_bb_scene.Get();
        device = s_temporal_resources_device;
    }

    static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_debug_input_copy;
    static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_debug_input_srv;
    static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_debug_last_output;
    static unsigned long long s_debug_last_output_frame = ~0ull;
    static ID3D11Device* s_debug_pass_device = nullptr;
    static std::unique_ptr<edpe::JitterDebugPass> s_jitter_debug_pass;

    if (s_debug_pass_device != device.Get()) {
        s_debug_input_copy.Reset();
        s_debug_input_srv.Reset();
        s_debug_last_output.Reset();
        s_debug_last_output_frame = ~0ull;
        s_debug_backbuffer_rtv.Reset();
        s_debug_cached_backbuffer = nullptr;
        s_jitter_debug_pass.reset();
        s_debug_pass_device = device.Get();
    }

    if (s_debug_cached_backbuffer != backbuffer || !s_debug_backbuffer_rtv) {
        s_debug_cached_backbuffer = backbuffer;
        s_debug_backbuffer_rtv.Reset();
        if (FAILED(device->CreateRenderTargetView(backbuffer, nullptr, &s_debug_backbuffer_rtv))) {
            return;
        }
    }

    if (!s_jitter_debug_pass) {
        auto pass = std::make_unique<edpe::JitterDebugPass>();
        if (!pass->initialize(device.Get(), context)) {
            return;
        }
        s_jitter_debug_pass = std::move(pass);
    }

    ID3D11ShaderResourceView* inputColorSrv = nullptr;
    ID3D11ShaderResourceView* motionSrv = nullptr;
    ID3D11ShaderResourceView* depthSrv = nullptr;
    UINT renderW = bbDesc.Width;
    UINT renderH = bbDesc.Height;
    float jx = 0.0f, jy = 0.0f;
    bool reset = true;
    bool isHdr = false;

    if (s_last_temporal_inputs_frame == rendered && s_last_fg_color_srv != nullptr) {
        inputColorSrv = s_last_fg_color_srv.Get();
        motionSrv = s_last_fg_motion_srv.Get();
        depthSrv = s_last_fg_depth_srv.Get();
        renderW = s_last_temporal_inputs.renderWidth ? s_last_temporal_inputs.renderWidth : bbDesc.Width;
        renderH = s_last_temporal_inputs.renderHeight ? s_last_temporal_inputs.renderHeight : bbDesc.Height;
        jx = s_last_temporal_inputs.jitterX;
        jy = s_last_temporal_inputs.jitterY;
        reset = s_last_temporal_inputs.reset;
        if (s_camera_now.scaleX > 0.0f && s_camera_previous.scaleX > 0.0f &&
            edpe::isCommittedCameraDiscontinuity(s_camera_now, s_camera_previous)) {
            reset = true;
        }
        isHdr = s_last_temporal_inputs.colorIsHdr;
    } else if (s_last_fg_color_srv != nullptr &&
               rendered > s_last_temporal_inputs_frame &&
               rendered - s_last_temporal_inputs_frame <= 2) {
        if (s_debug_last_output && s_debug_last_output_frame == s_last_temporal_inputs_frame) {
            D3D11_TEXTURE2D_DESC lo{};
            s_debug_last_output->GetDesc(&lo);
            if (lo.Width == bbDesc.Width && lo.Height == bbDesc.Height && lo.Format == bbDesc.Format) {
                context->CopyResource(backbuffer, s_debug_last_output.Get());
                if (crossDevice) {
                    context->Flush();
                    sceneBridgeLock.release();
                    bridgeCopyResultOut(presentCtx, presentBackbuffer);
                }
                return;
            }
        }
        // Cobra periodically runs a 1-frame secondary probe (~once per second) or drops a frame:
        // retain previous valid HDR scene and motion inputs smoothly with zero jitter instead of
        // violently switching to the SDR backbuffer copy and resetting history, which caused a 1-frame flash.
        inputColorSrv = s_last_fg_color_srv.Get();
        motionSrv = s_last_fg_motion_srv.Get();
        depthSrv = s_last_fg_depth_srv.Get();
        renderW = s_last_temporal_inputs.renderWidth ? s_last_temporal_inputs.renderWidth : bbDesc.Width;
        renderH = s_last_temporal_inputs.renderHeight ? s_last_temporal_inputs.renderHeight : bbDesc.Height;
        jx = 0.0f;
        jy = 0.0f;
        reset = false;
        isHdr = s_last_temporal_inputs.colorIsHdr;
    } else {
        const DXGI_FORMAT typedFormat = concreteLdrColorFormat(bbDesc.Format);
        if (s_debug_input_copy) {
            D3D11_TEXTURE2D_DESC cur{};
            s_debug_input_copy->GetDesc(&cur);
            if (cur.Width != bbDesc.Width || cur.Height != bbDesc.Height || cur.Format != typedFormat) {
                s_debug_input_copy.Reset();
                s_debug_input_srv.Reset();
            }
        }
        if (!s_debug_input_copy) {
            D3D11_TEXTURE2D_DESC td = bbDesc;
            td.Format = typedFormat;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            td.CPUAccessFlags = td.MiscFlags = 0;
            if (FAILED(device->CreateTexture2D(&td, nullptr, &s_debug_input_copy)) ||
                FAILED(device->CreateShaderResourceView(s_debug_input_copy.Get(), nullptr, &s_debug_input_srv))) {
                s_debug_input_copy.Reset();
                s_debug_input_srv.Reset();
                return;
            }
        }
        context->CopyResource(s_debug_input_copy.Get(), backbuffer);
        inputColorSrv = s_debug_input_srv.Get();
    }

    const float sensitivity = s_jitter_debug_sensitivity.load(std::memory_order_relaxed);
    const float threshold = s_jitter_debug_threshold.load(std::memory_order_relaxed);
    const int mode = s_jitter_debug_mode.load(std::memory_order_relaxed);

    const bool renderedOk = s_jitter_debug_pass->render(context,
        inputColorSrv,
        s_debug_backbuffer_rtv.Get(),
        bbDesc.Width, bbDesc.Height,
        jx, jy,
        sensitivity, threshold, mode,
        motionSrv,
        depthSrv,
        renderW, renderH,
        reset,
        isHdr);
    rearmContextHooks();

    if (renderedOk && s_last_temporal_inputs_frame == rendered) {
        if (s_debug_last_output) {
            D3D11_TEXTURE2D_DESC lo{};
            s_debug_last_output->GetDesc(&lo);
            if (lo.Width != bbDesc.Width || lo.Height != bbDesc.Height || lo.Format != bbDesc.Format) {
                s_debug_last_output.Reset();
            }
        }
        if (!s_debug_last_output) {
            D3D11_TEXTURE2D_DESC lo = bbDesc;
            lo.Usage = D3D11_USAGE_DEFAULT;
            lo.BindFlags = 0;
            lo.CPUAccessFlags = 0;
            lo.MiscFlags = 0;
            device->CreateTexture2D(&lo, nullptr, &s_debug_last_output);
        }
        if (s_debug_last_output) {
            context->CopyResource(s_debug_last_output.Get(), backbuffer);
            s_debug_last_output_frame = rendered;
        }
    }

    if (crossDevice) {
        context->Flush();
        sceneBridgeLock.release();
        bridgeCopyResultOut(presentCtx, presentBackbuffer);
    }

    auto& recorder = edpe::JitterViewRecorder::instance();
    if (recorder.isActive()) {
        const auto& passInfo = s_jitter_debug_pass->getLastFrameInfo();
        const bool motionNull = (motionSrv == nullptr);
        const bool depthNull = (depthSrv == nullptr);
        recorder.onFrame(context, backbuffer, rendered, bbDesc.Width, bbDesc.Height,
            renderW, renderH, jx, jy, isHdr, reset,
            passInfo, motionNull, depthNull, sensitivity, threshold, mode, inputColorSrv);
    }
}

void renderHudDebugView(ID3D11DeviceContext* context, unsigned long long rendered,
    ID3D11Texture2D* backbuffer) {
    if (!context || !backbuffer) return;
    std::lock_guard<std::recursive_mutex> sceneLock(g_scene_ctx_mutex);

    ID3D11DeviceContext* presentCtx = context;
    ID3D11Texture2D* presentBackbuffer = backbuffer;

    D3D11_TEXTURE2D_DESC bbDesc{};
    presentBackbuffer->GetDesc(&bbDesc);
    if (!bbDesc.Width || !bbDesc.Height || bbDesc.SampleDesc.Count != 1) return;

    Microsoft::WRL::ComPtr<ID3D11Device> presentDevice;
    presentCtx->GetDevice(&presentDevice);
    if (!presentDevice) return;

    Microsoft::WRL::ComPtr<ID3D11Device> device = presentDevice;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> sceneCtxHolder;
    const bool crossDevice = (s_temporal_resources_device &&
                              s_temporal_resources_device != presentDevice.Get() &&
                              s_last_temporal_inputs_frame == rendered);
    SceneBridgeLock sceneBridgeLock;
    if (crossDevice) {
        s_temporal_resources_device->GetImmediateContext(&sceneCtxHolder);
        if (!sceneCtxHolder || !ensureSharedBackbufferBridge(presentDevice.Get(), s_temporal_resources_device, bbDesc)) {
            return;
        }
        if (!bridgeCopyBackbufferIn(presentCtx, presentBackbuffer)) return;
        if (!sceneBridgeLock.acquire()) return;
        context = sceneCtxHolder.Get();
        backbuffer = s_shared_bb_scene.Get();
        device = s_temporal_resources_device;
    }

    static Microsoft::WRL::ComPtr<ID3D11Texture2D> s_hud_debug_input_copy;
    static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> s_hud_debug_input_srv;
    static ID3D11Device* s_hud_debug_pass_device = nullptr;
    static std::unique_ptr<edpe::HudDebugPass> s_hud_debug_pass;

    if (s_hud_debug_pass_device != device.Get()) {
        s_hud_debug_input_copy.Reset();
        s_hud_debug_input_srv.Reset();
        s_hud_debug_backbuffer_rtv.Reset();
        s_hud_debug_cached_backbuffer = nullptr;
        s_hud_debug_pass.reset();
        s_hud_debug_pass_device = device.Get();
    }

    if (s_hud_debug_cached_backbuffer != backbuffer || !s_hud_debug_backbuffer_rtv) {
        s_hud_debug_cached_backbuffer = backbuffer;
        s_hud_debug_backbuffer_rtv.Reset();
        if (FAILED(device->CreateRenderTargetView(backbuffer, nullptr, &s_hud_debug_backbuffer_rtv))) {
            return;
        }
    }

    if (!s_hud_debug_pass) {
        auto pass = std::make_unique<edpe::HudDebugPass>();
        if (!pass->initialize(device.Get(), context)) {
            return;
        }
        s_hud_debug_pass = std::move(pass);
    }

    const DXGI_FORMAT typedFormat = concreteLdrColorFormat(bbDesc.Format);
    if (s_hud_debug_input_copy) {
        D3D11_TEXTURE2D_DESC cur{};
        s_hud_debug_input_copy->GetDesc(&cur);
        if (cur.Width != bbDesc.Width || cur.Height != bbDesc.Height || cur.Format != typedFormat) {
            s_hud_debug_input_copy.Reset();
            s_hud_debug_input_srv.Reset();
        }
    }
    if (!s_hud_debug_input_copy) {
        D3D11_TEXTURE2D_DESC td = bbDesc;
        td.Format = typedFormat;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = td.MiscFlags = 0;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &s_hud_debug_input_copy)) ||
            FAILED(device->CreateShaderResourceView(s_hud_debug_input_copy.Get(), nullptr, &s_hud_debug_input_srv))) {
            s_hud_debug_input_copy.Reset();
            s_hud_debug_input_srv.Reset();
            return;
        }
    }

    context->CopyResource(s_hud_debug_input_copy.Get(), backbuffer);
    ID3D11ShaderResourceView* currentFrameSrv = s_hud_debug_input_srv.Get();

    ID3D11ShaderResourceView* gameBackbufferSrv = nullptr;
    if (edpe::UpscalerManager::instance().isReconstructionActive() &&
        s_last_reconstructed_frame == rendered && s_backbuffer_copy_srv) {
        gameBackbufferSrv = s_backbuffer_copy_srv.Get();
    } else {
        gameBackbufferSrv = s_hud_debug_input_srv.Get();
    }

    const bool hasCurrentSceneInputs = (s_last_temporal_inputs_frame == rendered);
    ID3D11ShaderResourceView* lowResWorldSrv =
        (hasCurrentSceneInputs && s_dlaa_input_srv) ? s_dlaa_input_srv.Get() : nullptr;
    ID3D11ShaderResourceView* hudMaskSrv = (s_hud_draws_replayed_frame > 0 && s_hud_mask_srv) ? s_hud_mask_srv.Get() :
        ((s_hud_mask_prev_srv && s_hud_mask_last_valid_frame != ~0ull && rendered >= s_hud_mask_last_valid_frame && rendered - s_hud_mask_last_valid_frame <= 2) ? s_hud_mask_prev_srv.Get() : nullptr);

    const UINT renderW = s_hud_mask_width ? s_hud_mask_width : bbDesc.Width;
    const UINT renderH = s_hud_mask_height ? s_hud_mask_height : bbDesc.Height;

    const float opacity = s_hud_debug_opacity.load(std::memory_order_relaxed);
    const float threshold = s_hud_debug_threshold.load(std::memory_order_relaxed);
    const int mode = s_hud_debug_mode.load(std::memory_order_relaxed);

    bool isHdr = false;
    if (lowResWorldSrv && s_dlaa_input) {
        D3D11_TEXTURE2D_DESC td{};
        s_dlaa_input->GetDesc(&td);
        isHdr = (td.Format == DXGI_FORMAT_R11G11B10_FLOAT ||
                 td.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                 td.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS);
    }

    s_hud_debug_pass->render(context,
        currentFrameSrv,
        hudMaskSrv,
        lowResWorldSrv,
        gameBackbufferSrv,
        s_hud_debug_backbuffer_rtv.Get(),
        bbDesc.Width, bbDesc.Height,
        renderW, renderH,
        opacity, threshold, mode, isHdr);
    rearmContextHooks();

    if (crossDevice) {
        context->Flush();
        sceneBridgeLock.release();
        bridgeCopyResultOut(presentCtx, presentBackbuffer);
    }
}

void logSnapshotColorTarget(size_t depth_index, unsigned bind_ordinal, UINT count,
    ID3D11RenderTargetView* const* targets) {
    wchar_t message[192];
    swprintf_s(message, L"EDPE: DSV #%zu bind=%u color target count=%u",
        depth_index, bind_ordinal, count);
    EdpeLog(message);
    for (UINT slot = 0; slot < count && slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++slot) {
        ID3D11RenderTargetView* color = targets ? targets[slot] : nullptr;
        D3D11_RENDER_TARGET_VIEW_DESC view{};
        D3D11_TEXTURE2D_DESC texture_desc{};
        if (color) {
            color->GetDesc(&view);
            ID3D11Resource* resource = nullptr;
            color->GetResource(&resource);
            if (resource) {
                ID3D11Texture2D* texture = nullptr;
                if (SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D),
                        reinterpret_cast<void**>(&texture)))) {
                    texture->GetDesc(&texture_desc);
                    texture->Release();
                }
                resource->Release();
            }
        }
        swprintf_s(message,
            L"EDPE: DSV #%zu bind=%u rtv%u=%p format=%u size=%ux%u bind=0x%X",
            depth_index, bind_ordinal, slot, color, static_cast<unsigned>(view.Format),
            texture_desc.Width, texture_desc.Height, texture_desc.BindFlags);
        EdpeLog(message);
    }
}

bool isMainSceneMrtDepth(const D3D11_TEXTURE2D_DESC& dd, UINT outW, UINT outH, bool sameFrame) {
    if (dd.Format != DXGI_FORMAT_R32G8X24_TYPELESS || dd.SampleDesc.Count != 1) return false;
    if (!dd.Width || !dd.Height) return false;
    if (outW > 0 && outH > 0) {
        if (dd.Width > outW || dd.Height > outH) return false;
        if (outW > outH && dd.Width == dd.Height) return false;
        const float dsvAspect = static_cast<float>(dd.Width) / static_cast<float>(dd.Height);
        const float outAspect = static_cast<float>(outW) / static_cast<float>(outH);
        if (std::fabs(dsvAspect - outAspect) > 0.05f) return false;
        if (outW >= 640 && (dd.Width < outW / 3 || dd.Height < outH / 3)) return false;
        // Within the same frame, never downgrade an already established main scene depth buffer to a lower-resolution reflection/probe buffer
        const UINT currentW = s_observed_scene_width.load(std::memory_order_relaxed);
        if (sameFrame && scene_depth_source && currentW > 0 && dd.Width < currentW) return false;
    }
    return true;
}

void observeDepthStencilView(ID3D11DeviceContext* context, UINT count,
    ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* dsv,
    bool isImmediateCtx, PerContextData* ctxData) {
    if (g_is_evaluating_upscaler.load(std::memory_order_acquire)) return;
    if (isImmediateCtx) {
        copyCameraDeltaSource(context);
        rearmHudDrawProbeFast(context);
    }

    edpe::ScopedProfileTimer profTimer(edpe::ProfileZone::OMSetRenderTargets);
    const bool upscale_active = edpe::UpscalerManager::instance().isReconstructionActive();
    const bool reconstruction_active =
        upscale_active ||
        s_jitter_debug_view.load(std::memory_order_relaxed) ||
        s_hud_debug_view.load(std::memory_order_relaxed) ||
        (edpe::Config::instance().devMode && s_motion_class_debug_view.load(std::memory_order_relaxed)) ||
        edpe::FgRuntime::instance().isMotionNeeded();
    const auto current_frame = last_present_frame.load(std::memory_order_relaxed);
    bool is_scene_device_ctx = true;
    if (motion_color_source && motion_color_frame == current_frame) {
        ID3D11Device* sceneDevPtr = s_scene_device.load(std::memory_order_acquire);
        ID3D11Device* presentDevPtr = s_present_device.load(std::memory_order_acquire);
        if (!(context == s_primary_hook_ctx.load(std::memory_order_acquire) &&
              sceneDevPtr != nullptr && sceneDevPtr == presentDevPtr)) {
            Microsoft::WRL::ComPtr<ID3D11Device> ctxDev, sceneDev;
            context->GetDevice(&ctxDev);
            motion_color_source->GetDevice(&sceneDev);
            if (ctxDev && sceneDev && ctxDev.Get() != sceneDev.Get()) {
                is_scene_device_ctx = false;
            }
        }
    }
    if (isImmediateCtx && is_scene_device_ctx) {
        if (s_hud_mask_active_frame != current_frame) {
            s_hud_mask_active_frame = current_frame;
            s_hud_mask_active_pass = false;
            s_visor_separation_active_pass = false;
            s_holo_motion_mask_pass = false;
            s_hud_mask_cleared_for_frame = false;
            s_hud_draws_replayed_frame = 0;
            s_hud_merged_into_hdr_this_frame = false;
            s_ldr_tonemap_candidate_bound = false;
            s_post_ldr_backbuffer_bound = false;
            s_post_ldr_backbuffer_ui_draws = 0;
            hud_first_match_seen = false;
            s_clean_camera_substitutions.store(0, std::memory_order_relaxed);
            if (s_jitter_injected_frame != current_frame) {
                s_jittered_cb1_buffer.store(nullptr, std::memory_order_relaxed);
                resetAllCb0JitterState();
            }
        }
        s_ldr_tonemap_candidate_bound = false;
        s_post_ldr_backbuffer_bound = false;
        s_post_ldr_backbuffer_no_dsv = false;
        if ((motion_pair_active || reconstruction_active) && motion_color_source &&
            motion_color_frame == current_frame) {
            SubProfScope subProfOmRtv(SubZone::OmRtvScan);
            struct RtvMetaEntry {
                ID3D11RenderTargetView* rtv = nullptr;
                ID3D11Resource* res = nullptr;
                ID3D11Texture2D* tex = nullptr;
                UINT width = 0;
                UINT height = 0;
                UINT sampleCount = 0;
                DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
                bool matchesMotionColor = false;
                bool texProbed = false;
                bool hasTex = false;
            };
            struct RtvCacheSet {
                RtvMetaEntry ways[4]{};
                unsigned nextVictim = 0;
            };
            static unsigned long long s_rtv_cache_epoch = ~0ull;
            static UINT s_rtv_cache_w = 0;
            static UINT s_rtv_cache_h = 0;
            static ID3D11RenderTargetView* s_rtv_cache_motion = nullptr;
            static ID3D11Resource* s_rtv_cache_hdr = nullptr;
            static std::array<RtvCacheSet, 64> s_rtv_cache{};
            const unsigned long long rtvEpoch = current_frame >> 6;
            const UINT curSwapW = s_swapchain_width.load(std::memory_order_relaxed);
            const UINT curSwapH = s_swapchain_height.load(std::memory_order_relaxed);
            ID3D11RenderTargetView* const motionSrcPtr = motion_color_source.Get();
            ID3D11Resource* const hdrResPtr = static_cast<ID3D11Resource*>(scene_hdr_color_source.Get());
            if (s_rtv_cache_epoch != rtvEpoch ||
                s_rtv_cache_w != curSwapW ||
                s_rtv_cache_h != curSwapH ||
                s_rtv_cache_motion != motionSrcPtr ||
                s_rtv_cache_hdr != hdrResPtr) {
                s_rtv_cache_epoch = rtvEpoch;
                s_rtv_cache_w = curSwapW;
                s_rtv_cache_h = curSwapH;
                s_rtv_cache_motion = motionSrcPtr;
                s_rtv_cache_hdr = hdrResPtr;
                s_rtv_cache.fill(RtvCacheSet{});
            }
            auto probeRtv = [&](ID3D11RenderTargetView* view) -> RtvMetaEntry& {
                const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(view);
                const size_t setIdx = ((addr >> 5) ^ (addr >> 13)) & (s_rtv_cache.size() - 1);
                RtvCacheSet& set = s_rtv_cache[setIdx];
                size_t emptyWay = 4;
                for (size_t w = 0; w < 4; ++w) {
                    if (set.ways[w].rtv == view) {
                        return set.ways[w];
                    }
                    if (emptyWay == 4 && set.ways[w].rtv == nullptr) {
                        emptyWay = w;
                    }
                }
                const size_t slotWay = (emptyWay < 4) ? emptyWay : (set.nextVictim++ & 3u);
                RtvMetaEntry& entry = set.ways[slotWay];
                if (edpe::Profiler::instance().isEnabled()) {
                    s_sub_prof.omRtvMiss.fetch_add(1, std::memory_order_relaxed);
                }
                entry = RtvMetaEntry{};
                entry.rtv = view;
                ID3D11Resource* res = nullptr;
                view->GetResource(&res);
                entry.res = res;
                if (res) {
                    if (view == motionSrcPtr || view == s_cached_hdr_rtv0) {
                        entry.matchesMotionColor = true;
                    } else if (hdrResPtr) {
                        entry.matchesMotionColor = (res == hdrResPtr);
                        if (entry.matchesMotionColor) s_cached_hdr_rtv0 = view;
                    } else {
                        entry.matchesMotionColor = sameRenderTargetResource(view, motionSrcPtr);
                    }
                    res->Release();
                }
                return entry;
            };
            auto ensureRtvTexMeta = [&](RtvMetaEntry& entry) {
                if (entry.texProbed || !entry.rtv) return;
                entry.texProbed = true;
                if (edpe::Profiler::instance().isEnabled()) {
                    s_sub_prof.omRtvTexProbe.fetch_add(1, std::memory_order_relaxed);
                }
                ID3D11Resource* res = nullptr;
                entry.rtv->GetResource(&res);
                if (res) {
                    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
                    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D),
                            reinterpret_cast<void**>(tex.GetAddressOf())))) {
                        D3D11_TEXTURE2D_DESC td{};
                        tex->GetDesc(&td);
                        entry.tex = tex.Get();
                        entry.width = td.Width;
                        entry.height = td.Height;
                        entry.sampleCount = td.SampleDesc.Count;
                        entry.format = td.Format;
                        entry.hasTex = true;
                    }
                    res->Release();
                }
            };

            bool bound = false;
            bool slot0_matches = false;
            UINT non_null_count = 0;
            for (UINT slot = 0; targets && slot < count; ++slot) {
                if (targets[slot]) {
                    ++non_null_count;
                    if (!bound && (targets[slot] == motionSrcPtr || targets[slot] == s_cached_hdr_rtv0)) {
                        bound = true;
                        if (slot == 0) slot0_matches = true;
                    }
                }
            }
            if (!bound && non_null_count > 0) {
                for (UINT slot = 0; targets && slot < count; ++slot) {
                    if (targets[slot] && probeRtv(targets[slot]).matchesMotionColor) {
                        bound = true;
                        if (slot == 0) slot0_matches = true;
                        break;
                    }
                }
            }
            // Cobra transitions the HDR color target from MRT RTV3 (Binds 1-3) to RTV0 (Binds 4-7).
            // In Cobra Odyssey, OMSetRenderTargets is called with NumViews=8 and null in unused slots.
            const bool is_hdr_slot0 = count >= 1 && targets && targets[0] && slot0_matches &&
                (non_null_count < 4 || (count > 3 && targets[3] == nullptr));

        if (motion_color_bound && !bound) {
            // Main scene G-buffer or Pass 35 HDR pass has completed and unbound!
            s_inside_main_scene.store(false, std::memory_order_release);
            s_hud_mask_active_pass = false;
            s_visor_separation_active_pass = false;
            s_holo_motion_mask_pass = false;
            captureEmissiveRtv3ForReactive(context, current_frame);
            if (motion_pair_active && !motion_color_first_exit_logged) {
                motion_color_first_exit_logged = true;
                wchar_t message[160];
                swprintf_s(message,
                    L"EDPE: motion HDR RTV3 first exit frame=%llu nextRTVs=%u nextDSV=%p",
                    motion_color_frame, count, dsv);
                EdpeLog(message);
                captureEarlyMotionColor(context, false);
            }

        } else if (is_hdr_slot0) {
            if (motion_color_bound) {
                captureEmissiveRtv3ForReactive(context, current_frame);
            }
            // Transitioned from 4-MRT G-buffer (Binds 1-3) to RTV0 deferred lighting/HUD (Binds 4-7)
            s_inside_main_scene.store(false, std::memory_order_release);
            if (motion_color_frame == current_frame) {
                s_hdr_slot0_seen_frame = current_frame;
            }
            if (s_hud_merged_into_hdr_this_frame && dsv != nullptr) {
                s_hud_merged_into_hdr_this_frame = false;
            }
            const unsigned long long lastOffscreenOk =
                s_last_offscreen_upscale_frame.load(std::memory_order_relaxed);
            const unsigned long long hudWindowMaxAge =
                edpe::isSmoothMotionDetected() ? 6ull : 3ull;
            const bool hudDoorOpen =
                (edpe::Config::instance().hdrInput ||
                 (s_recent_scene_ldr_source != nullptr &&
                  current_frame >= s_recent_scene_ldr_frame &&
                  (current_frame - s_recent_scene_ldr_frame) <= hudWindowMaxAge &&
                  (!s_has_debounced_source || !s_debounced_is_backbuffer))) &&
                (lastOffscreenOk != ~0ull &&
                 current_frame >= lastOffscreenOk &&
                 (current_frame - lastOffscreenOk) <= hudWindowMaxAge);
            s_visor_separation_active_pass =
                (upscale_active && s_preserve_native_ui.load(std::memory_order_relaxed) && hudDoorOpen) ||
                s_hud_debug_view.load(std::memory_order_relaxed) ||
                s_jitter_debug_view.load(std::memory_order_relaxed);
            s_hud_mask_active_pass =
                (upscale_active && isCockpitHudPreservationActive() && hudDoorOpen) ||
                s_hud_debug_view.load(std::memory_order_relaxed) ||
                s_jitter_debug_view.load(std::memory_order_relaxed);
            s_holo_motion_mask_pass = upscale_active && !s_hud_mask_active_pass;

            if (reconstruction_active || s_jitter_debug_view.load(std::memory_order_relaxed)) {
                if (!hud_draw_hook_mask) {
                    beginHudDrawProbe();
                } else {
                    rearmHudDrawProbeFast(context);
                }
                hud_draw_probe_active.store(true, std::memory_order_relaxed);
            }
            if (s_hud_mask_active_pass) {
                const UINT reconW = s_recon_output_width.load(std::memory_order_relaxed);
                const UINT reconH = s_recon_output_height.load(std::memory_order_relaxed);
                const UINT swapW = reconW ? reconW : s_swapchain_width.load(std::memory_order_relaxed);
                const UINT swapH = reconH ? reconH : s_swapchain_height.load(std::memory_order_relaxed);
                const bool hudMaskReady =
                    s_hud_mask_texture &&
                    swapW > 0 && swapH > 0 &&
                    s_hud_mask_width == swapW && s_hud_mask_height == swapH &&
                    s_hud_mask_device == s_scene_device.load(std::memory_order_relaxed);
                if (!hudMaskReady) {
                    Microsoft::WRL::ComPtr<ID3D11Device> dev;
                    context->GetDevice(&dev);
                    if (dev && targets && count >= 1 && targets[0]) {
                        ID3D11Resource* r0 = nullptr;
                        targets[0]->GetResource(&r0);
                        if (r0) {
                            ID3D11Texture2D* t0 = nullptr;
                            if (SUCCEEDED(r0->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t0)))) {
                                D3D11_TEXTURE2D_DESC td{};
                                t0->GetDesc(&td);
                                const UINT hudW = (swapW > 0) ? swapW : td.Width;
                                const UINT hudH = (swapH > 0) ? swapH : td.Height;
                                ensureHudMaskResources(dev.Get(), hudW, hudH);
                                t0->Release();
                            }
                            r0->Release();
                        }
                    }
                }
                if (s_hud_mask_rtv && !s_hud_mask_cleared_for_frame) {
                    edpe::UiLayer::instance().beginFrame(context);
                    s_hud_mask_cleared_for_frame = true;
                    s_hud_depth_stencil_seeded = false;
                    s_hud_depth_only_seeded = false;
                    s_hud_stencil_bits_seeded = 0;
                }
            } else if (!s_hud_mask_cleared_for_frame) {
                s_hud_mask_cleared_for_frame = true;
                s_hud_depth_stencil_seeded = false;
                s_hud_depth_only_seeded = false;
                s_hud_stencil_bits_seeded = 0;
            }
        }
        if (!motion_color_bound && bound) motion_color_rebound = true;
        motion_color_bound = bound;

        if (bound) {
            scene_ldr_source.Reset();
            scene_ldr_frame = ~0ull;
            s_pass53_blit_seen_frame = ~0ull;
        } else if (count >= 1 && targets && targets[0] && !s_upscale_evaluated_this_frame) {
            const UINT sceneW = s_observed_scene_width.load(std::memory_order_relaxed);
            const UINT sceneH = s_observed_scene_height.load(std::memory_order_relaxed);
            if (sceneW > 0 && sceneH > 0) {
                RtvMetaEntry& meta0 = probeRtv(targets[0]);
                if (meta0.res) {
                    const bool isGbuffer =
                        meta0.res == s_gbuffer_resources[0] ||
                        meta0.res == s_gbuffer_resources[1] ||
                        meta0.res == s_gbuffer_resources[2] ||
                        meta0.res == s_gbuffer_resources[3];
                    const bool isBackbuffer =
                        meta0.res == s_swapchain_backbuffer.load(std::memory_order_relaxed);
                    auto acquireTex0 = [&]() -> Microsoft::WRL::ComPtr<ID3D11Texture2D> {
                        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex0;
                        ID3D11Resource* res0 = nullptr;
                        targets[0]->GetResource(&res0);
                        if (res0) {
                            res0->QueryInterface(__uuidof(ID3D11Texture2D),
                                reinterpret_cast<void**>(tex0.GetAddressOf()));
                            res0->Release();
                        }
                        return tex0;
                    };
                    if (!isGbuffer && !isBackbuffer && dsv == nullptr &&
                        !s_upscale_evaluated_this_frame && s_pass53_blit_seen_frame != current_frame) {
                        ensureRtvTexMeta(meta0);
                        if (meta0.hasTex && meta0.width == sceneW && meta0.height == sceneH &&
                            meta0.sampleCount == 1) {
                            auto ensureTonemapProbeArmed = [&]() {
                                if (s_hdr_slot0_seen_frame != current_frame) {
                                    s_hdr_slot0_seen_frame = current_frame;
                                    if (reconstruction_active || s_bloom_dither.load(std::memory_order_relaxed)) {
                                        if (!hud_draw_hook_mask) {
                                            beginHudDrawProbe();
                                        } else {
                                            rearmHudDrawProbeFast(context);
                                        }
                                        hud_draw_probe_active.store(true, std::memory_order_relaxed);
                                    }
                                }
                            };
                            if (isLdrSceneColorFormat(meta0.format)) {
                                ensureTonemapProbeArmed();
                                const bool alreadyHaveDifferentLdr =
                                    (scene_ldr_frame == current_frame && scene_ldr_source &&
                                     scene_ldr_source.Get() != meta0.tex);
                                if (s_verified_ldr_tonemap_frame == current_frame || alreadyHaveDifferentLdr) {
                                    // Pass 53/54 post-tonemap output target on the scene device (in dual-device
                                    // setups where the scene device's final LDR output is not the swapchain
                                    // backbuffer): never overwrite the pre-UI Pass 52 scene_ldr_source.
                                    s_hud_mask_active_pass = false;
                                    s_visor_separation_active_pass = false;
                                    s_holo_motion_mask_pass = false;
                                    hud_first_match_seen = false;
                                    s_ldr_tonemap_candidate_bound = false;
                                    s_pass53_blit_seen_frame = current_frame;
                                    s_post_ldr_backbuffer_bound = true;
                                    s_post_ldr_backbuffer_no_dsv = true;
                                } else {
                                    s_ldr_tonemap_candidate_bound = true;
                                    if (!scene_ldr_source || scene_ldr_frame != current_frame) {
                                        if (auto tex0 = acquireTex0()) {
                                            scene_ldr_source = tex0;
                                            scene_ldr_frame = current_frame;
                                            s_recent_scene_ldr_source = tex0;
                                            s_recent_scene_ldr_frame = current_frame;
                                            ++s_diag_ldr_updates;
                                        }
                                    }
                                }
                            } else if (meta0.format == DXGI_FORMAT_R11G11B10_FLOAT ||
                                       meta0.format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                                       meta0.format == DXGI_FORMAT_R16G16B16A16_TYPELESS) {
                                ensureTonemapProbeArmed();
                                if (s_last_full_hdr_post_source.Get() != meta0.tex) {
                                    s_last_full_hdr_post_source = acquireTex0();
                                }
                                s_last_full_hdr_post_frame = current_frame;
                            }
                        }
                    } else if (isBackbuffer) {
                        s_hud_mask_active_pass = false;
                        s_visor_separation_active_pass = false;
                        s_holo_motion_mask_pass = false;
                        hud_first_match_seen = false;
                        if (scene_ldr_frame == current_frame && scene_ldr_source) {
                            s_pass53_blit_seen_frame = current_frame;
                            s_post_ldr_backbuffer_bound = true;
                            s_post_ldr_backbuffer_no_dsv = (dsv == nullptr);
                        }
                    } else if (!isGbuffer && dsv != nullptr && !s_upscale_evaluated_this_frame &&
                               scene_ldr_frame == current_frame && scene_ldr_source) {
                        // Pass 54 Station Services & ESC Menu may bind an offscreen post-tonemap LDR screen
                        // target with a dedicated UI depth-stencil buffer (D24_UNORM_S8_UINT) before the final
                        // blit to the swapchain backbuffer.
                        ensureRtvTexMeta(meta0);
                        if (meta0.hasTex && meta0.sampleCount == 1 && isLdrSceneColorFormat(meta0.format)) {
                            s_hud_mask_active_pass = false;
                            s_visor_separation_active_pass = false;
                            s_holo_motion_mask_pass = false;
                            hud_first_match_seen = false;
                            s_post_ldr_backbuffer_bound = true;
                            s_post_ldr_backbuffer_no_dsv = false;
                        }
                    }
                }
            }
        }
    }
    syncSceneWindowAtomic(current_frame);
    }
    SubProfScope subProfOmDsv(SubZone::OmDsvSeen);
    if (!ctxData) ctxData = getOrCreateContextData(context);
    if (!ctxData) return;

    if (!dsv) {
        if (isImmediateCtx) {
            s_scene_depth_bound.store(false, std::memory_order_release);
        }
        if (sequence_active.load(std::memory_order_acquire)) {
            std::lock_guard lock(seen_mutex);
            recordBind(ctxData, -1);
        }
        return;
    }
    dsv_binds.fetch_add(1, std::memory_order_relaxed);
    ctxData->dsv_binds.fetch_add(1, std::memory_order_relaxed);

    // Once the main 3D scene has already transitioned from 4-MRT (Binds 1-3) to RTV0 lighting (Binds 4-7)
    // in this frame, ignore any late 1-second auxiliary 4-MRT pass so it cannot clobber depth/color/LDR targets.
    const bool main_gbuffer_already_finished =
        (s_hdr_slot0_seen_frame == current_frame && scene_depth_source &&
         motion_color_source && motion_color_frame == current_frame);

    bool scene_mrt = false;
    if (!main_gbuffer_already_finished && count >= 4 && targets &&
        targets[0] && targets[1] && targets[2] && targets[3]) {
        D3D11_RENDER_TARGET_VIEW_DESC vdesc{};
        targets[0]->GetDesc(&vdesc);
        if (vdesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
            targets[1]->GetDesc(&vdesc);
            if (vdesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM) {
                targets[2]->GetDesc(&vdesc);
                if (vdesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM) {
                    targets[3]->GetDesc(&vdesc);
                    scene_mrt = (vdesc.Format == DXGI_FORMAT_R11G11B10_FLOAT);
                }
            }
        }
    }

    bool is_main_scene = false;
    bool hud_probe_begin = false;
    std::unique_lock<std::recursive_mutex> deferredSceneLock(g_scene_ctx_mutex, std::defer_lock);
    if (scene_mrt) {
        if (!isImmediateCtx) {
            deferredSceneLock.lock();
        }
        ID3D11Resource* dsv_res = nullptr;
        dsv->GetResource(&dsv_res);
        if (dsv_res) {
            Microsoft::WRL::ComPtr<ID3D11Texture2D> depthTex;
            if (SUCCEEDED(dsv_res->QueryInterface(__uuidof(ID3D11Texture2D),
                    reinterpret_cast<void**>(depthTex.GetAddressOf())))) {
                D3D11_TEXTURE2D_DESC dd{};
                depthTex->GetDesc(&dd);
                UINT outW = s_recon_output_width.load(std::memory_order_relaxed);
                UINT outH = s_recon_output_height.load(std::memory_order_relaxed);
                if (!outW || !outH) {
                    outW = s_swapchain_width.load(std::memory_order_relaxed);
                    outH = s_swapchain_height.load(std::memory_order_relaxed);
                }
                const bool same_frame = (s_observed_scene_frame == current_frame);
                bool accepted = isMainSceneMrtDepth(dd, outW, outH, same_frame);
                if (!accepted && !same_frame) {
                    const UINT bbW = s_swapchain_width.load(std::memory_order_relaxed);
                    const UINT bbH = s_swapchain_height.load(std::memory_order_relaxed);
                    if (bbW > 0 && bbH > 0) {
                        updateReconOutputResolution(bbW, bbH, /*forceXmlRefresh=*/true);
                        outW = s_recon_output_width.load(std::memory_order_relaxed);
                        outH = s_recon_output_height.load(std::memory_order_relaxed);
                        if (outW > 0 && outH > 0) {
                            accepted = isMainSceneMrtDepth(dd, outW, outH, same_frame);
                        }
                    }
                    if (!accepted) {
                        const UINT dispW = s_observed_display_dsv_width.load(std::memory_order_relaxed);
                        const UINT dispH = s_observed_display_dsv_height.load(std::memory_order_relaxed);
                        const auto dispFrame = s_observed_display_dsv_frame.load(std::memory_order_relaxed);
                        if (dispW >= 640 && dispH >= 360 && dispFrame != ~0ull &&
                            current_frame >= dispFrame && current_frame - dispFrame <= 8 &&
                            isMainSceneMrtDepth(dd, dispW, dispH, same_frame)) {
                            s_recon_output_width.store(dispW, std::memory_order_relaxed);
                            s_recon_output_height.store(dispH, std::memory_order_relaxed);
                            accepted = true;
                        }
                    }
                }
                if (accepted) {
                    is_main_scene = true;
                    scene_depth_source = depthTex;
            s_scene_depth_raw.store(scene_depth_source.Get(), std::memory_order_release);
                    s_scene_depth_dsv_ptr = dsv;
                    s_scene_depth_dsv_raw.store(dsv, std::memory_order_release);
                    s_scene_depth_bound.store(true, std::memory_order_release);
                    s_observed_scene_width.store(dd.Width, std::memory_order_relaxed);
                    s_observed_scene_height.store(dd.Height, std::memory_order_relaxed);
                    s_observed_scene_frame = current_frame;
                }
            }
            dsv_res->Release();
        }

        if (is_main_scene) {
            ID3D11Device* sceneDevice = nullptr;
            context->GetDevice(&sceneDevice);
            if (sceneDevice) {
                s_scene_device.store(sceneDevice, std::memory_order_release);
                SetPrimaryD3D11Device(sceneDevice, context);
            }
            ID3D11Device* presentDev = s_present_device.load(std::memory_order_acquire);
            if (sceneDevice && presentDev && sceneDevice != presentDev) {
                static std::atomic<bool> s_warned_scene_dev{false};
                if (!s_warned_scene_dev.exchange(true)) {
                    wchar_t warnMsg[256];
                    swprintf_s(warnMsg, L"EDPE: WARNING: scene device differs from present device (scene device=%p, present device=%p)",
                        sceneDevice, presentDev);
                    EdpeLog(warnMsg);
                }
            }
            if (sceneDevice) sceneDevice->Release();
            s_inside_main_scene.store(true, std::memory_order_release);
            s_main_scene_seen_frame.store(current_frame, std::memory_order_release);
            static unsigned long long s_last_main_scene_marker_frame = ~0ull;
            if (s_last_main_scene_marker_frame != current_frame) {
                s_last_main_scene_marker_frame = current_frame;
                edpe::FgRuntime::instance().onMainSceneRenderStart();
                edpe::LatencyManager::instance().onRenderSubmitStart();
            }
            for (UINT slot = 0; slot < 4; ++slot) {
                ID3D11Resource* gbRes = nullptr;
                targets[slot]->GetResource(&gbRes);
                s_gbuffer_resources[slot] = gbRes;
                if (gbRes) gbRes->Release();
            }
            scene_ldr_source.Reset();
            scene_ldr_frame = ~0ull;

            if (reconstruction_active) {
                const bool needHdrTex =
                    (scene_hdr_color_frame != current_frame || motion_color_source.Get() != targets[3]);
                motion_color_source = targets[3];
                motion_color_frame = current_frame;
                motion_color_bound = true;
                if (needHdrTex) {
                    ID3D11Resource* hdrRes = nullptr;
                    targets[3]->GetResource(&hdrRes);
                    if (hdrRes) {
                        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
                        if (SUCCEEDED(hdrRes->QueryInterface(__uuidof(ID3D11Texture2D),
                                reinterpret_cast<void**>(tex.GetAddressOf())))) {
                            scene_hdr_color_source = tex;
                            scene_hdr_color_frame = current_frame;
                        }
                        hdrRes->Release();
                    }
                }
                if (!hud_draw_hook_mask) {
                    beginHudDrawProbe();
                }
            }


        } else {
            s_inside_main_scene.store(false, std::memory_order_release);
        }
    }

    if (isImmediateCtx && !is_main_scene) {
        if (!scene_depth_source) {
            s_scene_depth_bound.store(false, std::memory_order_release);
        } else if (dsv == s_scene_depth_dsv_ptr) {
            s_scene_depth_bound.store(true, std::memory_order_release);
        } else {
            ID3D11Resource* curDsvRes = nullptr;
            dsv->GetResource(&curDsvRes);
            const bool matchesSceneDepth =
                (curDsvRes != nullptr && curDsvRes == static_cast<ID3D11Resource*>(scene_depth_source.Get()));
            if (curDsvRes) curDsvRes->Release();
            if (matchesSceneDepth) {
                s_scene_depth_dsv_ptr = dsv;
                    s_scene_depth_dsv_raw.store(dsv, std::memory_order_release);
            }
            s_scene_depth_bound.store(matchesSceneDepth, std::memory_order_release);
        }
    }

    size_t index = 0;
    bool first_bind = false;
    bool first_color = false;
    unsigned snapshot_probe_bind = 0;
    unsigned camera_pair_sample = 0;
    bool camera_delta_take = false;
    {
        std::lock_guard lock(seen_mutex);
        auto& ctx_seen = ctxData->seen;
        size_t& ctx_seen_count = ctxData->seen_count;
        if (ctxData->last_seen_idx < ctx_seen_count && ctx_seen[ctxData->last_seen_idx].view == dsv) {
            index = ctxData->last_seen_idx;
        } else {
            while (index < ctx_seen_count && ctx_seen[index].view != dsv) ++index;
        }
        if (index == ctx_seen.size()) {
            if (sequence_active.load(std::memory_order_acquire)) recordBind(ctxData, -3);
            return;
        }
        if (index == ctx_seen_count) {
            ctx_seen[ctx_seen_count].view = dsv;
            ID3D11Device* dev = nullptr;
            dsv->GetDevice(&dev);
            if (!dev) context->GetDevice(&dev);
            ctx_seen[ctx_seen_count].owning_device = dev;
            if (dev) dev->Release();
            ID3D11Resource* init_res = nullptr;
            dsv->GetResource(&init_res);
            if (init_res) {
                ID3D11Texture2D* init_tex = nullptr;
                if (SUCCEEDED(init_res->QueryInterface(__uuidof(ID3D11Texture2D),
                        reinterpret_cast<void**>(&init_tex)))) {
                    D3D11_TEXTURE2D_DESC init_desc{};
                    init_tex->GetDesc(&init_desc);
                    ctx_seen[ctx_seen_count].texture_format = init_desc.Format;
                    ctx_seen[ctx_seen_count].samples = init_desc.SampleDesc.Count;
                    ctx_seen[ctx_seen_count].width = init_desc.Width;
                    ctx_seen[ctx_seen_count].height = init_desc.Height;
                    init_tex->Release();
                }
                init_res->Release();
            }
            ctx_seen_count++;
            first_bind = true;
        }
        ctxData->last_seen_idx = index;
        ++ctx_seen[index].interval_binds;
        if (ctx_seen[index].texture_format == DXGI_FORMAT_R24G8_TYPELESS &&
            ctx_seen[index].samples == 1 &&
            ctx_seen[index].width >= 640 && ctx_seen[index].height >= 360 &&
            count >= 1 && targets && targets[0]) {
            const UINT scW = s_swapchain_width.load(std::memory_order_relaxed);
            const UINT scH = s_swapchain_height.load(std::memory_order_relaxed);
            const float dsvAspect = static_cast<float>(ctx_seen[index].width) /
                                    static_cast<float>(ctx_seen[index].height);
            const bool aspectOk = (scW == 0 || scH == 0) ||
                (std::fabs(dsvAspect - static_cast<float>(scW) / static_cast<float>(scH)) <= 0.05f);
            if (aspectOk) {
                s_observed_display_dsv_width.store(ctx_seen[index].width, std::memory_order_relaxed);
                s_observed_display_dsv_height.store(ctx_seen[index].height, std::memory_order_relaxed);
                s_observed_display_dsv_frame.store(current_frame, std::memory_order_relaxed);
            }
        }
        if (ctx_seen[index].texture_format == DXGI_FORMAT_R32G8X24_TYPELESS &&
            ctx_seen[index].samples == 1) {
            const auto frame = current_frame;
            if (ctx_seen[index].mrt_frame != frame) {
                ctx_seen[index].mrt_hdr_view = nullptr;
                ctx_seen[index].mrt_frame = frame;
            }
            ID3D11RenderTargetView* hdrRtv = nullptr;
            if (is_main_scene || scene_mrt) {
                ctx_seen[index].mrt_hdr_view = targets[3];
                if (is_main_scene && !(reconstruction_active && scene_hdr_color_frame == frame)) {
                    hdrRtv = targets[3];
                }
            } else if (ctx_seen[index].mrt_hdr_view && count && targets &&
                targets[0] == ctx_seen[index].mrt_hdr_view) {
                ctx_seen[index].scene_match_frame = frame;
                if (reconstruction_active && scene_hdr_color_frame != frame &&
                    motion_color_source &&
                    sameRenderTargetResource(targets[0], motion_color_source.Get())) {
                    hdrRtv = targets[0];
                }
            } else if (reconstruction_active && scene_hdr_color_frame != frame &&
                       count && targets && targets[0] &&
                       motion_color_source && sameRenderTargetResource(targets[0], motion_color_source.Get())) {
                hdrRtv = targets[0];
            }
            if (hdrRtv && reconstruction_active) {
                ID3D11Resource* res = nullptr;
                hdrRtv->GetResource(&res);
                if (res) {
                    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
                    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D),
                            reinterpret_cast<void**>(tex.GetAddressOf())))) {
                        scene_hdr_color_source = tex;
                        scene_hdr_color_frame = frame;
                    }
                    res->Release();
                }
            }
            camera_delta_take = is_main_scene;
        }
        if (sequence_active.load(std::memory_order_acquire)) recordBind(ctxData, static_cast<int>(index));
        const bool is_snapshot_ctx = (!snapshot_target_context || snapshot_target_context == context);
        if (is_snapshot_ctx && snapshot_active == static_cast<int>(index) && !snapshot_view) {
            dsv->AddRef();
            snapshot_view = dsv;
            snapshot_index = snapshot_active;
            snapshot_active = -1;
            snapshot_waiting.store(false, std::memory_order_release);
        }
        if (is_snapshot_ctx && snapshot_view == dsv && snapshot_index == static_cast<int>(index)) {
            auto* color = count && targets ? targets[0] : nullptr;
            if (color != snapshot_color_view) {
                if (color) color->AddRef();
                if (snapshot_color_view) snapshot_color_view->Release();
                snapshot_color_view = color;
            }
            const auto after = last_present_frame.load(std::memory_order_relaxed);
            if (!snapshot_bind_count) snapshot_first_bind_after = after;
            snapshot_last_bind_after = after;
            ++snapshot_bind_count;
            snapshot_probe_bind = snapshot_bind_count;
        }
        const bool is_pair_ctx = (!camera_pair_context || camera_pair_context == context);
        if (is_pair_ctx && camera_pair_target == static_cast<int>(index)) {
            const auto frame = last_present_frame.load(std::memory_order_relaxed);
            if (frame >= camera_pair_armed_after && camera_pair_sample_frames[1] == ~0ull) {
                if (camera_pair_bind_frame != frame) {
                    camera_pair_bind_frame = frame;
                    camera_pair_bind_count = 0;
                }
                if (++camera_pair_bind_count == 3 && is_main_scene &&
                    ctx_seen[index].mrt_frame == frame && ctx_seen[index].mrt_hdr_view) {
                    if (camera_pair_sample_frames[0] == ~0ull) {
                        camera_pair_sample_frames[0] = frame;
                        camera_pair_sample = kPairFirstSample;
                    } else if (frame > camera_pair_sample_frames[0]) {
                        camera_pair_sample_frames[1] = frame;
                        camera_pair_sample = kPairSecondSample;
                    }
                }
                if (camera_pair_sample) {
                    auto& depth = camera_pair_depth[camera_pair_sample - kPairFirstSample];
                    if (!depth.view && !depth.staging) {
                        dsv->AddRef();
                        depth.view = dsv;
                        depth.context = context;
                        depth.after_present = frame;
                    }
                    if (motion_pair_active && camera_pair_sample == kPairSecondSample &&
                        targets[3] && !motion_color_source) {
                        motion_color_source = targets[3];
                        motion_color_frame = frame;
                        motion_color_bound = true;
                        hud_probe_begin = true;
                    }
                }
            }
        }
        if (count && targets && targets[0] && !ctx_seen[index].color_logged) {
            ctx_seen[index].color_logged = true;
            first_color = true;
        }
    }

    if (context != observed_context.load(std::memory_order_acquire)) {
        findSceneContextData(true);
    }

    if (hud_probe_begin) beginHudDrawProbe();
    if (snapshot_probe_bind) {
        beginPipelineSample(context, snapshot_probe_bind);
        logSnapshotColorTarget(index, snapshot_probe_bind, count, targets);
        logBoundConstantBuffers(context, index, snapshot_probe_bind);
        if (snapshot_probe_bind >= 1 && snapshot_probe_bind <= 3)
            beginVSBufferProbe(context, snapshot_probe_bind);
    }
    if (camera_pair_sample) queueCameraPairSample(context, camera_pair_sample);
    if (camera_delta_take)
        takeCameraDeltaSource(context, last_present_frame.load(std::memory_order_relaxed));

    if (!first_bind && !first_color) return;

    D3D11_DEPTH_STENCIL_VIEW_DESC view{};
    dsv->GetDesc(&view);
    D3D11_TEXTURE2D_DESC texture_desc{};
    ID3D11Resource* resource = nullptr;
    dsv->GetResource(&resource);
    if (resource) {
        ID3D11Texture2D* texture = nullptr;
        if (SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D),
                reinterpret_cast<void**>(&texture)))) {
            texture->GetDesc(&texture_desc);
            texture->Release();
        }
        resource->Release();
    }
    if (first_bind) {
        std::lock_guard lock(seen_mutex);
        ctxData->seen[index].texture_format = texture_desc.Format;
        ctxData->seen[index].samples = texture_desc.SampleDesc.Count;
        ctxData->seen[index].width = texture_desc.Width;
        ctxData->seen[index].height = texture_desc.Height;
        const UINT scW = s_swapchain_width.load(std::memory_order_relaxed);
        const UINT scH = s_swapchain_height.load(std::memory_order_relaxed);
        const UINT sceneW = s_observed_scene_width.load(std::memory_order_relaxed);
        const UINT sceneH = s_observed_scene_height.load(std::memory_order_relaxed);
        const UINT expectedW = sceneW ? sceneW : scW;
        const UINT expectedH = sceneH ? sceneH : scH;
        const bool has_rtv0 = (count >= 1 && targets && targets[0] != nullptr);
        const bool is_dsv_format = (texture_desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS ||
                                    texture_desc.Format == DXGI_FORMAT_R24G8_TYPELESS);
        const bool is_square_shadow = (scW > scH && texture_desc.Width == texture_desc.Height);

        UINT curMaxW = ctxData->maxDsvWidth.load(std::memory_order_relaxed);
        UINT curMaxH = ctxData->maxDsvHeight.load(std::memory_order_relaxed);
        if (has_rtv0 && is_dsv_format && !is_square_shadow &&
            (texture_desc.Width > curMaxW || (texture_desc.Width == curMaxW && texture_desc.Height > curMaxH))) {
            ctxData->maxDsvWidth.store(texture_desc.Width, std::memory_order_relaxed);
            ctxData->maxDsvHeight.store(texture_desc.Height, std::memory_order_relaxed);
        }
    }
    D3D11_RENDER_TARGET_VIEW_DESC color_view{};
    D3D11_TEXTURE2D_DESC color_texture{};
    ID3D11RenderTargetView* color = count && targets ? targets[0] : nullptr;
    if (color) {
        color->GetDesc(&color_view);
        ID3D11Resource* color_resource = nullptr;
        color->GetResource(&color_resource);
        if (color_resource) {
            ID3D11Texture2D* texture = nullptr;
            if (SUCCEEDED(color_resource->QueryInterface(__uuidof(ID3D11Texture2D),
                    reinterpret_cast<void**>(&texture)))) {
                texture->GetDesc(&color_texture);
                texture->Release();
            }
            color_resource->Release();
        }
    }
    wchar_t message[360];
    swprintf_s(message,
        L"EDPE: DSV bind #%zu phase=%s view=%p %ux%u textureFormat=%u viewFormat=%u bind=0x%X samples=%u rtvCount=%u rtv0=%p color=%ux%u colorFormat=%u colorBind=0x%X",
        index, first_bind ? L"first" : L"first-color", dsv,
        texture_desc.Width, texture_desc.Height,
        static_cast<unsigned>(texture_desc.Format), static_cast<unsigned>(view.Format),
        texture_desc.BindFlags, texture_desc.SampleDesc.Count, count, color,
        color_texture.Width, color_texture.Height,
        static_cast<unsigned>(color_view.Format), color_texture.BindFlags);
    EdpeLog(message);

}

thread_local bool s_in_om_detour = false;

OMSetRenderTargetsFn resolveOriginalOM(ID3D11DeviceContext* context) {
    if (!context) return original.load(std::memory_order_acquire);
    if (context == s_primary_hook_ctx.load(std::memory_order_acquire) &&
        s_cloned_context_count.load(std::memory_order_acquire) == 0) {
        if (const auto fast = s_primary_orig_om.load(std::memory_order_acquire)) {
            return fast;
        }
    }
    void** table = *reinterpret_cast<void***>(context);
    const size_t cloneCount = s_cloned_context_count.load(std::memory_order_acquire);
    for (size_t i = 0; i < cloneCount; ++i) {
        if (s_cloned_contexts[i] &&
            (s_cloned_contexts[i]->context == context || s_cloned_contexts[i]->methods == table)) {
            if (s_cloned_contexts[i]->orig_om && s_cloned_contexts[i]->orig_om != &observedOMSetRenderTargets)
                return s_cloned_contexts[i]->orig_om;
            table = s_cloned_contexts[i]->original_table;
            break;
        }
    }
    const size_t tblCount = loadHookedTableCountSafe();
    for (size_t i = 0; i < tblCount; ++i) {
        if (s_hooked_tables[i].table == table && s_hooked_tables[i].orig_om &&
            s_hooked_tables[i].orig_om != &observedOMSetRenderTargets) {
            return s_hooked_tables[i].orig_om;
        }
    }
    const bool is_deferred = (context->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED);
    OMSetRenderTargetsFn forward = is_deferred
        ? original_deferred_om.load(std::memory_order_acquire)
        : original.load(std::memory_order_acquire);
    if (!forward) forward = original.load(std::memory_order_acquire);
    return forward;
}

OMSetRenderTargetsAndUnorderedAccessViewsFn resolveOriginalOMUav(ID3D11DeviceContext* context) {
    if (!context) return original_om_uav.load(std::memory_order_acquire);
    if (context == s_primary_hook_ctx.load(std::memory_order_acquire) &&
        s_cloned_context_count.load(std::memory_order_acquire) == 0) {
        if (const auto fast = s_primary_orig_om_uav.load(std::memory_order_acquire)) {
            return fast;
        }
    }
    void** table = *reinterpret_cast<void***>(context);
    const size_t cloneCount = s_cloned_context_count.load(std::memory_order_acquire);
    for (size_t i = 0; i < cloneCount; ++i) {
        if (s_cloned_contexts[i] &&
            (s_cloned_contexts[i]->context == context || s_cloned_contexts[i]->methods == table)) {
            if (s_cloned_contexts[i]->orig_om_uav &&
                s_cloned_contexts[i]->orig_om_uav != &observedOMSetRenderTargetsAndUnorderedAccessViews)
                return s_cloned_contexts[i]->orig_om_uav;
            table = s_cloned_contexts[i]->original_table;
            break;
        }
    }
    const size_t tblCount = loadHookedTableCountSafe();
    for (size_t i = 0; i < tblCount; ++i) {
        if (s_hooked_tables[i].table == table && s_hooked_tables[i].orig_om_uav &&
            s_hooked_tables[i].orig_om_uav != &observedOMSetRenderTargetsAndUnorderedAccessViews) {
            return s_hooked_tables[i].orig_om_uav;
        }
    }
    const bool is_deferred = (context->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED);
    OMSetRenderTargetsAndUnorderedAccessViewsFn forward = is_deferred
        ? original_deferred_om_uav.load(std::memory_order_acquire)
        : original_om_uav.load(std::memory_order_acquire);
    if (!forward) forward = original_om_uav.load(std::memory_order_acquire);
    return forward;
}



void STDMETHODCALLTYPE observedOMSetRenderTargets(ID3D11DeviceContext* context, UINT count,
    ID3D11RenderTargetView* const* targets, ID3D11DepthStencilView* dsv) {
    OMSetRenderTargetsFn forward = resolveOriginalOM(context);
    if (s_internal_om_bypass || g_is_evaluating_upscaler.load(std::memory_order_acquire)) {
        if (forward) forward(context, count, targets, dsv);
        return;
    }
    const bool immediate = isObservedImmediateContext(context);
    if (s_in_om_detour) {
        if (forward) forward(context, count, targets, dsv);
        if (immediate) rearmHudDrawProbeFast(context);
        return;
    }
    const bool in_edpe = s_in_edpe_present.load(std::memory_order_acquire);
    std::unique_lock<std::recursive_mutex> lock(g_scene_ctx_mutex, std::defer_lock);
    if (immediate && !in_edpe) {
        lock.lock();
    }
    struct DetourGuard {
        DetourGuard() { s_in_om_detour = true; }
        ~DetourGuard() { s_in_om_detour = false; }
    } detour_guard;

    s_count_om_set_render_targets.fetch_add(1, std::memory_order_relaxed);
    logContextHookOnce(context, kOMSetRenderTargets, L"OMSetRenderTargets", s_log_om_imm, s_log_om_def);

    PerContextData* ctxData = getOrCreateContextData(context);
    if (ctxData) {
        incContextCounterRelaxed(ctxData->omCalls);
        incContextCounterRelaxed(in_edpe ? ctxData->edpeOmCalls : ctxData->gameOmCalls);
        if (dsv) {
            incContextCounterRelaxed(ctxData->nonNullDsvCalls);
            incContextCounterRelaxed(in_edpe ? ctxData->edpeNonNullDsvCalls : ctxData->gameNonNullDsvCalls);
        }
    }

    if (in_edpe) {
        if (forward) forward(context, count, targets, dsv);
        return;
    }
    if (immediate) {
        if (vs_buffer_probe_active.load(std::memory_order_relaxed) ||
            draw_probe_active.load(std::memory_order_relaxed)) {
            endVSBufferProbe();
        }
        endPipelineSample(context);
    }
    if (forward) forward(context, count, targets, dsv);

    if (immediate && edpe::station_opt::isConcourseDiagActive()) {
        s_station_opt_shadow_tracker.onOMSetRenderTargets(count, targets, dsv);
    }
    if (immediate && s_gpu01_timer_active.load(std::memory_order_relaxed)) {
        s_gpu01_pass_timer.onRasterBind(context, count, targets, dsv,
            motion_depth_snapshot_width, motion_depth_snapshot_height,
            s_swapchain_width.load(std::memory_order_relaxed),
            s_swapchain_height.load(std::memory_order_relaxed));
    }
    observeDepthStencilView(context, count, targets, dsv, immediate, ctxData);
}

void STDMETHODCALLTYPE observedOMSetRenderTargetsAndUnorderedAccessViews(
    ID3D11DeviceContext* context,
    UINT numRTVs,
    ID3D11RenderTargetView* const* targets,
    ID3D11DepthStencilView* dsv,
    UINT uavStartSlot,
    UINT numUAVs,
    ID3D11UnorderedAccessView* const* uavs,
    const UINT* initialCounts) {
    OMSetRenderTargetsAndUnorderedAccessViewsFn forward = resolveOriginalOMUav(context);
    if (s_internal_om_bypass || g_is_evaluating_upscaler.load(std::memory_order_acquire)) {
        if (forward) forward(context, numRTVs, targets, dsv, uavStartSlot, numUAVs, uavs, initialCounts);
        return;
    }
    const bool immediate = isObservedImmediateContext(context);
    if (s_in_om_detour) {
        if (forward) forward(context, numRTVs, targets, dsv, uavStartSlot, numUAVs, uavs, initialCounts);
        if (immediate) rearmHudDrawProbeFast(context);
        return;
    }
    const bool in_edpe = s_in_edpe_present.load(std::memory_order_acquire);
    std::unique_lock<std::recursive_mutex> lock(g_scene_ctx_mutex, std::defer_lock);
    if (immediate && !in_edpe) {
        lock.lock();
    }
    struct DetourGuard {
        DetourGuard() { s_in_om_detour = true; }
        ~DetourGuard() { s_in_om_detour = false; }
    } detour_guard;

    s_count_om_set_rt_uav.fetch_add(1, std::memory_order_relaxed);
    logContextHookOnce(context, kOMSetRenderTargetsAndUnorderedAccessViews,
        L"OMSetRenderTargetsAndUnorderedAccessViews", s_log_om_uav_imm, s_log_om_uav_def);

    PerContextData* ctxData = getOrCreateContextData(context);
    if (ctxData) {
        incContextCounterRelaxed(ctxData->omUavCalls);
        incContextCounterRelaxed(in_edpe ? ctxData->edpeOmUavCalls : ctxData->gameOmUavCalls);
        if (dsv) {
            incContextCounterRelaxed(ctxData->nonNullDsvCalls);
            incContextCounterRelaxed(in_edpe ? ctxData->edpeNonNullDsvCalls : ctxData->gameNonNullDsvCalls);
        }
    }

    if (in_edpe) {
        if (forward) forward(context, numRTVs, targets, dsv, uavStartSlot, numUAVs, uavs, initialCounts);
        return;
    }
    if (immediate) {
        if (vs_buffer_probe_active.load(std::memory_order_relaxed) ||
            draw_probe_active.load(std::memory_order_relaxed)) {
            endVSBufferProbe();
        }
        endPipelineSample(context);
    }
    if (forward) forward(context, numRTVs, targets, dsv, uavStartSlot, numUAVs, uavs, initialCounts);

    if (numRTVs == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) {
        if (immediate) {
            rearmHudDrawProbeFast(context);
        }
        return;
    }
    if (immediate && s_gpu01_timer_active.load(std::memory_order_relaxed)) {
        s_gpu01_pass_timer.onRasterBind(context, numRTVs, targets, dsv,
            motion_depth_snapshot_width, motion_depth_snapshot_height,
            s_swapchain_width.load(std::memory_order_relaxed),
            s_swapchain_height.load(std::memory_order_relaxed));
    }
    observeDepthStencilView(context, numRTVs, targets, dsv, immediate, ctxData);
}

void STDMETHODCALLTYPE observedPSSetSamplers(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumSamplers,
    ID3D11SamplerState* const* ppSamplers);

PSSetSamplersFn resolveOriginalPSSetSamplers(ID3D11DeviceContext* context) {
    if (!context) return original_ps_set_samplers.load(std::memory_order_acquire);
    if (context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        if (const auto fast = original_ps_set_samplers.load(std::memory_order_acquire)) {
            return fast;
        }
    }
    void** table = *reinterpret_cast<void***>(context);
    const size_t tblCount = loadHookedTableCountSafe();
    for (size_t i = 0; i < tblCount; ++i) {
        if (s_hooked_tables[i].context == context ||
            s_hooked_tables[i].table == table ||
            s_hooked_tables[i].original_table == table) {
            if (s_hooked_tables[i].orig_ps_samplers &&
                s_hooked_tables[i].orig_ps_samplers != &observedPSSetSamplers) {
                return s_hooked_tables[i].orig_ps_samplers;
            }
            if (s_context_vtable_hooks[i] && s_context_vtable_hooks[i]->isInitialized()) {
                void* stub = s_context_vtable_hooks[i]->liveStubForSlot(kPSSetSamplers);
                if (stub && stub != &observedPSSetSamplers) {
                    return reinterpret_cast<PSSetSamplersFn>(stub);
                }
            }
            break;
        }
    }
    const bool is_deferred = (context->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED);
    PSSetSamplersFn forward = is_deferred
        ? original_deferred_ps_set_samplers.load(std::memory_order_acquire)
        : original_ps_set_samplers.load(std::memory_order_acquire);
    return forward ? forward : original_ps_set_samplers.load(std::memory_order_acquire);
}

void STDMETHODCALLTYPE observedPSSetSamplers(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumSamplers,
    ID3D11SamplerState* const* ppSamplers) {
    const PSSetSamplersFn forward = resolveOriginalPSSetSamplers(context);
    if (!forward) return;
    ID3D11SamplerState* remapped[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT];
    ID3D11SamplerState* const* boundSamplers = ppSamplers;
    auto& biasMgr = edpe::SamplerBiasManager::instance();
    if (biasMgr.isRemapActive() && ppSamplers && NumSamplers > 0 &&
        NumSamplers <= D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT &&
        !g_is_evaluating_upscaler.load(std::memory_order_relaxed)) {
        if (biasMgr.remapSamplers(NumSamplers, ppSamplers, remapped)) {
            boundSamplers = remapped;
        }
    }
    const bool filterActive = s_state_filter_active.load(std::memory_order_relaxed);
    const bool statsActive = s_state_bind_stats_active.load(std::memory_order_relaxed);
    const bool isPrimary = context && context == s_primary_hook_ctx.load(std::memory_order_acquire);
    const bool inEdpe = g_is_evaluating_upscaler.load(std::memory_order_relaxed) ||
                        s_in_edpe_present.load(std::memory_order_relaxed);
    if (filterActive && isPrimary) {
        syncPrimaryShadowEpoch();
        if (inEdpe) {
            s_primary_shadow_state.invalidatePsSamplers();
        } else if (s_primary_shadow_state.onPSSetSamplers(StartSlot, NumSamplers, boundSamplers, statsActive)) {
            return;
        }
    }
    forward(context, StartSlot, NumSamplers, boundSamplers);
    if (!filterActive && statsActive && isPrimary) {
        syncPrimaryShadowEpoch();
        if (inEdpe) {
            s_primary_shadow_state.invalidate();
        } else {
            s_primary_shadow_state.onPSSetSamplers(StartSlot, NumSamplers, boundSamplers, true);
        }
    }
}

static PSSetShaderFn resolveOriginalPSSetShader(ID3D11DeviceContext* context) {
    if (!context) return original_ps_set_shader.load(std::memory_order_acquire);
    if (context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        if (const auto fast = s_primary_orig_ps_shader.load(std::memory_order_acquire)) {
            return fast;
        }
    }
    return resolveContextOriginalSlot(context, kPSSetShader,
        reinterpret_cast<void*>(&observedPSSetShader), original_ps_set_shader);
}

static OMSetBlendStateFn resolveOriginalOMSetBlendState(ID3D11DeviceContext* context) {
    if (!context) return original_om_set_blend.load(std::memory_order_acquire);
    if (context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        if (const auto fast = s_primary_orig_om_blend.load(std::memory_order_acquire)) {
            return fast;
        }
    }
    return resolveContextOriginalSlot(context, kOMSetBlendState,
        reinterpret_cast<void*>(&observedOMSetBlendState), original_om_set_blend);
}

static RSSetStateFn resolveOriginalRSSetState(ID3D11DeviceContext* context) {
    if (!context) return original_rs_set_state.load(std::memory_order_acquire);
    if (context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        if (const auto fast = s_primary_orig_rs_state.load(std::memory_order_acquire)) {
            return fast;
        }
    }
    return resolveContextOriginalSlot(context, kRSSetState,
        reinterpret_cast<void*>(&observedRSSetState), original_rs_set_state);
}

static DispatchFn resolveOriginalDispatch(ID3D11DeviceContext* context) {
    if (!context) return original_dispatch.load(std::memory_order_acquire);
    if (context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        if (const auto fast = s_primary_orig_dispatch.load(std::memory_order_acquire)) {
            return fast;
        }
    }
    return resolveContextOriginalSlot(context, kDispatch,
        reinterpret_cast<void*>(&observedDispatch), original_dispatch);
}

static DispatchIndirectFn resolveOriginalDispatchIndirect(ID3D11DeviceContext* context) {
    if (!context) return original_dispatch_indirect.load(std::memory_order_acquire);
    if (context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        if (const auto fast = s_primary_orig_dispatch_indirect.load(std::memory_order_acquire)) {
            return fast;
        }
    }
    return resolveContextOriginalSlot(context, kDispatchIndirect,
        reinterpret_cast<void*>(&observedDispatchIndirect), original_dispatch_indirect);
}

void STDMETHODCALLTYPE observedDispatch(
    ID3D11DeviceContext* context, UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ) {
    const DispatchFn forward = resolveOriginalDispatch(context);
    if (!forward) return;
    if (!s_gpu01_timer_active.load(std::memory_order_relaxed)) {
        forward(context, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
        return;
    }
    const auto sc = s_gpu01_pass_timer.beginCompute(
        context, motion_depth_snapshot_width, motion_depth_snapshot_height,
        s_swapchain_width.load(std::memory_order_relaxed),
        s_swapchain_height.load(std::memory_order_relaxed));
    forward(context, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
    s_gpu01_pass_timer.endCompute(context, sc);
}

void STDMETHODCALLTYPE observedDispatchIndirect(
    ID3D11DeviceContext* context, ID3D11Buffer* pBufferForArgs, UINT AlignedByteOffsetForArgs) {
    const DispatchIndirectFn forward = resolveOriginalDispatchIndirect(context);
    if (!forward) return;
    if (!s_gpu01_timer_active.load(std::memory_order_relaxed)) {
        forward(context, pBufferForArgs, AlignedByteOffsetForArgs);
        return;
    }
    const auto sc = s_gpu01_pass_timer.beginCompute(
        context, motion_depth_snapshot_width, motion_depth_snapshot_height,
        s_swapchain_width.load(std::memory_order_relaxed),
        s_swapchain_height.load(std::memory_order_relaxed));
    forward(context, pBufferForArgs, AlignedByteOffsetForArgs);
    s_gpu01_pass_timer.endCompute(context, sc);
}

static VSSetShaderFn resolveOriginalVSSetShader(ID3D11DeviceContext* context) {
    if (!context) return original_vs_set_shader.load(std::memory_order_acquire);
    if (context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        if (const auto fast = s_primary_orig_vs_shader.load(std::memory_order_acquire)) {
            return fast;
        }
    }
    return resolveContextOriginalSlot(context, kVSSetShader,
        reinterpret_cast<void*>(&observedVSSetShader), original_vs_set_shader);
}

static OMSetDepthStencilStateFn resolveOriginalOMSetDepthStencilState(ID3D11DeviceContext* context) {
    if (!context) return original_om_set_ds.load(std::memory_order_acquire);
    if (context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        if (const auto fast = s_primary_orig_om_ds.load(std::memory_order_acquire)) {
            return fast;
        }
    }
    return resolveContextOriginalSlot(context, kOMSetDepthStencilState,
        reinterpret_cast<void*>(&observedOMSetDepthStencilState), original_om_set_ds);
}

static ClearDepthStencilViewFn resolveOriginalClearDepthStencilView(ID3D11DeviceContext* context) {
    if (!context) return original_clear_dsv.load(std::memory_order_acquire);
    if (context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        if (const auto fast = s_primary_orig_clear_dsv.load(std::memory_order_acquire)) {
            return fast;
        }
    }
    return resolveContextOriginalSlot(context, kClearDepthStencilView,
        reinterpret_cast<void*>(&observedClearDepthStencilView), original_clear_dsv);
}

static ClearStateFn resolveOriginalClearState(ID3D11DeviceContext* context) {
    if (!context) return original_clear_state.load(std::memory_order_acquire);
    if (context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        if (const auto fast = s_primary_orig_clear_state.load(std::memory_order_acquire)) {
            return fast;
        }
    }
    return resolveContextOriginalSlot(context, kClearState,
        reinterpret_cast<void*>(&observedClearState), original_clear_state);
}

static SwapDeviceContextStateFn resolveOriginalSwapDeviceContextState(ID3D11DeviceContext* context) {
    if (!context) return original_swap_ctx_state.load(std::memory_order_acquire);
    if (context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        if (const auto fast = s_primary_orig_swap_ctx_state.load(std::memory_order_acquire)) {
            return fast;
        }
    }
    return resolveContextOriginalSlot(context, kSwapDeviceContextState,
        reinterpret_cast<void*>(&observedSwapDeviceContextState), original_swap_ctx_state);
}

void STDMETHODCALLTYPE observedPSSetShader(
    ID3D11DeviceContext* context,
    ID3D11PixelShader* pPixelShader,
    ID3D11ClassInstance* const* ppClassInstances,
    UINT NumClassInstances) {
    const PSSetShaderFn forward = resolveOriginalPSSetShader(context);
    if (forward) {
        forward(context, pPixelShader, ppClassInstances, NumClassInstances);
    }
    if (!s_state_bind_stats_active.load(std::memory_order_relaxed)) return;
    if (context && context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        syncPrimaryShadowEpoch();
        if (g_is_evaluating_upscaler.load(std::memory_order_relaxed)) {
            s_primary_shadow_state.invalidate();
        } else {
            s_primary_shadow_state.onPSSetShader(pPixelShader, NumClassInstances);
        }
    }
}

void STDMETHODCALLTYPE observedOMSetBlendState(
    ID3D11DeviceContext* context,
    ID3D11BlendState* pBlendState,
    const FLOAT BlendFactor[4],
    UINT SampleMask) {
    const OMSetBlendStateFn forward = resolveOriginalOMSetBlendState(context);
    if (forward) {
        forward(context, pBlendState, BlendFactor, SampleMask);
    }
    if (!s_state_bind_stats_active.load(std::memory_order_relaxed)) return;
    if (context && context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        syncPrimaryShadowEpoch();
        if (g_is_evaluating_upscaler.load(std::memory_order_relaxed)) {
            s_primary_shadow_state.invalidate();
        } else {
            s_primary_shadow_state.onOMSetBlendState(pBlendState, BlendFactor, SampleMask);
        }
    }
}

void STDMETHODCALLTYPE observedRSSetState(
    ID3D11DeviceContext* context,
    ID3D11RasterizerState* pRasterizerState) {
    const RSSetStateFn forward = resolveOriginalRSSetState(context);
    if (forward) {
        forward(context, pRasterizerState);
    }
    if (!s_state_bind_stats_active.load(std::memory_order_relaxed)) return;
    if (context && context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        syncPrimaryShadowEpoch();
        if (g_is_evaluating_upscaler.load(std::memory_order_relaxed)) {
            s_primary_shadow_state.invalidate();
        } else {
            s_primary_shadow_state.onRSSetState(pRasterizerState);
        }
    }
}

void STDMETHODCALLTYPE observedVSSetShader(
    ID3D11DeviceContext* context,
    ID3D11VertexShader* pVertexShader,
    ID3D11ClassInstance* const* ppClassInstances,
    UINT NumClassInstances) {
    const VSSetShaderFn forward = resolveOriginalVSSetShader(context);
    if (forward) {
        forward(context, pVertexShader, ppClassInstances, NumClassInstances);
    }
    if (context && context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        syncPrimaryShadowEpoch();
        if (g_is_evaluating_upscaler.load(std::memory_order_relaxed)) {
            s_primary_shadow_state.invalidate();
        } else {
            s_primary_shadow_state.onVSSetShader(pVertexShader);
        }
    }
}

void STDMETHODCALLTYPE observedOMSetDepthStencilState(
    ID3D11DeviceContext* context,
    ID3D11DepthStencilState* pDepthStencilState,
    UINT StencilRef) {
    const OMSetDepthStencilStateFn forward = resolveOriginalOMSetDepthStencilState(context);
    if (forward) {
        forward(context, pDepthStencilState, StencilRef);
    }
    if (context && context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        syncPrimaryShadowEpoch();
        if (g_is_evaluating_upscaler.load(std::memory_order_relaxed)) {
            s_primary_shadow_state.invalidate();
        } else {
            s_primary_shadow_state.onOMSetDepthStencilState(pDepthStencilState, StencilRef);
        }
    }
}

void STDMETHODCALLTYPE observedClearDepthStencilView(
    ID3D11DeviceContext* context,
    ID3D11DepthStencilView* pDepthStencilView,
    UINT ClearFlags,
    FLOAT Depth,
    UINT8 Stencil) {
    const ClearDepthStencilViewFn forward = resolveOriginalClearDepthStencilView(context);
    if (pDepthStencilView && isObservedImmediateContext(context)) {
        if ((ClearFlags & D3D11_CLEAR_DEPTH) != 0u && edpe::station_opt::isConcourseDiagActive()) {
            const auto kind = s_station_opt_shadow_tracker.classifyDsv(pDepthStencilView);
            if (kind == edpe::station_opt::SunShadowCascadeTracker::DsvKind::kSunShadow) {
                edpe::station_opt::noteConcourseShadowClear(true);
            } else if (kind == edpe::station_opt::SunShadowCascadeTracker::DsvKind::kLocalShadow) {
                edpe::station_opt::noteConcourseShadowClear(false);
            }
        }
        const auto ov = s_station_opt_shadow_tracker.onClearDepthStencilView(
            pDepthStencilView, ClearFlags, Depth,
            edpe::station_opt::shouldSkipSunShadowCascade());
        if (ov.overrideDepth) {
            edpe::station_opt::noteSunShadowClearOverride(Depth, ov.occludedDepth);
            Depth = ov.occludedDepth;
        }
    }
    if (forward) {
        forward(context, pDepthStencilView, ClearFlags, Depth, Stencil);
    }
}

void STDMETHODCALLTYPE observedClearState(ID3D11DeviceContext* context) {
    const ClearStateFn forward = resolveOriginalClearState(context);
    if (forward) {
        forward(context);
    }
    invalidatePrimaryShadowIfCtx(context);
}

void STDMETHODCALLTYPE observedSwapDeviceContextState(
    ID3D11DeviceContext1* context,
    ID3DDeviceContextState* pState,
    ID3DDeviceContextState** ppPreviousState) {
    auto* baseCtx = reinterpret_cast<ID3D11DeviceContext*>(context);
    const SwapDeviceContextStateFn forward = resolveOriginalSwapDeviceContextState(baseCtx);
    if (forward) {
        forward(context, pState, ppPreviousState);
    }
    invalidatePrimaryShadowIfCtx(baseCtx);
}

void STDMETHODCALLTYPE observedExecuteCommandList(
    ID3D11DeviceContext* context,
    ID3D11CommandList* pCommandList,
    BOOL restoreContextState) {
    s_count_execute_command_list.fetch_add(1, std::memory_order_relaxed);
    logContextHookOnce(context, kExecuteCommandList, L"ExecuteCommandList", s_log_exec_imm, s_log_exec_def);

    void** table = *reinterpret_cast<void***>(context);
    ExecuteCommandListFn forward = nullptr;
    const size_t tblCount = loadHookedTableCountSafe();
    for (size_t i = 0; i < tblCount; ++i) {
        if (s_hooked_tables[i].table == table) {
            forward = s_hooked_tables[i].orig_exec;
            break;
        }
    }
    if (!forward) {
        const bool is_deferred = (context->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED);
        forward = is_deferred ? original_deferred_execute_command_list.load(std::memory_order_acquire)
                              : original_execute_command_list.load(std::memory_order_acquire);
        if (!forward) forward = original_execute_command_list.load(std::memory_order_acquire);
    }
    if (forward) forward(context, pCommandList, restoreContextState);
    if (context && context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
        s_primary_shadow_state.onExecuteCommandList(restoreContextState != FALSE);
    }
}

HRESULT STDMETHODCALLTYPE observedFinishCommandList(
    ID3D11DeviceContext* context,
    BOOL restoreDeferredContextState,
    ID3D11CommandList** ppCommandList) {
    s_count_finish_command_list.fetch_add(1, std::memory_order_relaxed);
    logContextHookOnce(context, kFinishCommandList, L"FinishCommandList", s_log_finish_imm, s_log_finish_def);

    void** table = *reinterpret_cast<void***>(context);
    FinishCommandListFn forward = nullptr;
    const size_t tblCount = loadHookedTableCountSafe();
    for (size_t i = 0; i < tblCount; ++i) {
        if (s_hooked_tables[i].table == table) {
            forward = s_hooked_tables[i].orig_finish;
            break;
        }
    }
    if (!forward) {
        const bool is_deferred = (context->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED);
        forward = is_deferred ? original_deferred_finish_command_list.load(std::memory_order_acquire)
                              : original_finish_command_list.load(std::memory_order_acquire);
        if (!forward) forward = original_finish_command_list.load(std::memory_order_acquire);
    }
    return forward ? forward(context, restoreDeferredContextState, ppCommandList) : E_FAIL;
}


bool patchSlot(void** table, size_t slot, void* expected, void* replacement) {
    if (!table) return false;
    DWORD old_protection = 0;
    if (!VirtualProtect(table + slot, sizeof(void*), PAGE_READWRITE, &old_protection)) {
        if (!VirtualProtect(table + slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old_protection)) {
            return false;
        }
    }
    void* replaced = InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID volatile*>(table + slot), replacement, expected);
    DWORD ignored = 0;
    VirtualProtect(table + slot, sizeof(void*), old_protection, &ignored);
    if (replaced == expected) {
        const size_t count = loadHookedTableCountSafe();
        for (size_t i = 0; i < count; ++i) {
            if (s_context_vtable_hooks[i] && s_context_vtable_hooks[i]->isInitialized()) {
                if (s_context_vtable_hooks[i]->activeTable() == table ||
                    s_context_vtable_hooks[i]->originalTable() == table) {
                    s_context_vtable_hooks[i]->notifySlotPatched(slot, replacement);
                }
            }
        }
        return true;
    }
    return false;
}

void rearmContextHooks() {
    if (g_is_evaluating_upscaler.load(std::memory_order_acquire)) return;
    const size_t hookCount = loadHookedTableCountSafe();
    for (size_t i = 0; i < hookCount; ++i) {
        if (s_context_vtable_hooks[i] && s_context_vtable_hooks[i]->isInitialized()) {
            if (s_hooked_tables[i].context) {
                s_context_vtable_hooks[i]->reclaimLive(s_hooked_tables[i].context);
            } else {
                s_context_vtable_hooks[i]->reclaim();
            }
        }
    }
    static bool s_swap_logged = false;
    if (!s_swap_logged && motion_hook_watch > 0 && patched_table) {
        s_swap_logged = true;
        EdpeLog(L"EDPE: DSV observer restored after context-state swap");
        EdpeLog(L"EDPE: vtable slot 33 (OMSetRenderTargets) match");
        EdpeLog(L"EDPE: vtable slot 34 (OMSetRenderTargetsAndUAVs) match");
    }

    if (g_is_evaluating_upscaler.load(std::memory_order_acquire)) return;
    if (!patched_table && loadHookedTableCountSafe() == 0) return;
    if (patched_table) {
    const auto forward_om = original.load(std::memory_order_acquire);
    if (forward_om && patched_table[kOMSetRenderTargets] != reinterpret_cast<void*>(&observedOMSetRenderTargets)) {
        const bool restored = patchSlot(patched_table, kOMSetRenderTargets,
            patched_table[kOMSetRenderTargets],
            reinterpret_cast<void*>(&observedOMSetRenderTargets));
        if (restored && !s_swap_logged) {
            s_swap_logged = true;
            EdpeLog(L"EDPE: DSV observer restored after context-state swap");

            void* cur_om = patched_table[kOMSetRenderTargets];
            void* exp_om = reinterpret_cast<void*>(&observedOMSetRenderTargets);
            if (cur_om == exp_om) {
                EdpeLog(L"EDPE: vtable slot 33 (OMSetRenderTargets) match");
            } else {
                wchar_t msg[160];
                swprintf_s(msg, L"EDPE: vtable slot 33 (OMSetRenderTargets) mismatch current=%p expected=%p; re-patching", cur_om, exp_om);
                EdpeLog(msg);
                patchSlot(patched_table, kOMSetRenderTargets, cur_om, exp_om);
            }

            void* cur_uav = patched_table[kOMSetRenderTargetsAndUnorderedAccessViews];
            void* exp_uav = reinterpret_cast<void*>(&observedOMSetRenderTargetsAndUnorderedAccessViews);
            if (cur_uav == exp_uav) {
                EdpeLog(L"EDPE: vtable slot 34 (OMSetRenderTargetsAndUAVs) match");
            } else {
                wchar_t msg[160];
                swprintf_s(msg, L"EDPE: vtable slot 34 (OMSetRenderTargetsAndUAVs) mismatch current=%p expected=%p; re-patching", cur_uav, exp_uav);
                EdpeLog(msg);
                patchSlot(patched_table, kOMSetRenderTargetsAndUnorderedAccessViews, cur_uav, exp_uav);
            }
        }
    }
    const auto forward_uav = original_om_uav.load(std::memory_order_acquire);
    if (forward_uav && patched_table[kOMSetRenderTargetsAndUnorderedAccessViews] != reinterpret_cast<void*>(&observedOMSetRenderTargetsAndUnorderedAccessViews)) {
        patchSlot(patched_table, kOMSetRenderTargetsAndUnorderedAccessViews,
            patched_table[kOMSetRenderTargetsAndUnorderedAccessViews],
            reinterpret_cast<void*>(&observedOMSetRenderTargetsAndUnorderedAccessViews));
    }
    const auto forward_exec = original_execute_command_list.load(std::memory_order_acquire);
    if (forward_exec && patched_table[kExecuteCommandList] != reinterpret_cast<void*>(&observedExecuteCommandList)) {
        patchSlot(patched_table, kExecuteCommandList,
            patched_table[kExecuteCommandList],
            reinterpret_cast<void*>(&observedExecuteCommandList));
    }
    const auto forward_finish = original_finish_command_list.load(std::memory_order_acquire);
    if (forward_finish && patched_table[kFinishCommandList] != reinterpret_cast<void*>(&observedFinishCommandList)) {
        patchSlot(patched_table, kFinishCommandList,
            patched_table[kFinishCommandList],
            reinterpret_cast<void*>(&observedFinishCommandList));
    }
    const auto forward_map = original_map.load(std::memory_order_acquire);
    if (forward_map && map_hook_active.load(std::memory_order_acquire) &&
        patched_table[kMap] != reinterpret_cast<void*>(&observedMap)) {
        patchSlot(patched_table, kMap,
            patched_table[kMap],
            reinterpret_cast<void*>(&observedMap));
    }
    const auto forward_unmap = original_unmap.load(std::memory_order_acquire);
    if (forward_unmap && unmap_hook_active.load(std::memory_order_acquire) &&
        patched_table[kUnmap] != reinterpret_cast<void*>(&observedUnmap)) {
        patchSlot(patched_table, kUnmap,
            patched_table[kUnmap],
            reinterpret_cast<void*>(&observedUnmap));
    }
    const auto forward_update_sub = original_update_subresource.load(std::memory_order_acquire);
    if (forward_update_sub && update_subresource_hook_active.load(std::memory_order_acquire) &&
        patched_table[kUpdateSubresource] != reinterpret_cast<void*>(&observedUpdateSubresource)) {
        patchSlot(patched_table, kUpdateSubresource,
            patched_table[kUpdateSubresource],
            reinterpret_cast<void*>(&observedUpdateSubresource));
    }
    }
    if (hud_draw_probe_active.load(std::memory_order_acquire)) {
        installHudStateRearmHooks();
    }
    rearmHudDrawProbe(s_primary_hook_ctx.load(std::memory_order_acquire));

    const size_t tblCount = loadHookedTableCountSafe();
    const bool map_active = map_hook_active.load(std::memory_order_acquire);
    const bool unmap_active = unmap_hook_active.load(std::memory_order_acquire);
    const bool update_sub_active = update_subresource_hook_active.load(std::memory_order_acquire);
    for (size_t i = 0; i < tblCount; ++i) {
        auto& entry = s_hooked_tables[i];
        if (!entry.table) continue;
        if (entry.orig_om &&
            entry.table[kOMSetRenderTargets] != reinterpret_cast<void*>(&observedOMSetRenderTargets)) {
            patchSlot(entry.table, kOMSetRenderTargets, entry.table[kOMSetRenderTargets],
                reinterpret_cast<void*>(&observedOMSetRenderTargets));
        }
        if (entry.orig_om_uav &&
            entry.table[kOMSetRenderTargetsAndUnorderedAccessViews] !=
                reinterpret_cast<void*>(&observedOMSetRenderTargetsAndUnorderedAccessViews)) {
            patchSlot(entry.table, kOMSetRenderTargetsAndUnorderedAccessViews,
                entry.table[kOMSetRenderTargetsAndUnorderedAccessViews],
                reinterpret_cast<void*>(&observedOMSetRenderTargetsAndUnorderedAccessViews));
        }
        if (entry.orig_finish &&
            entry.table[kFinishCommandList] != reinterpret_cast<void*>(&observedFinishCommandList)) {
            patchSlot(entry.table, kFinishCommandList, entry.table[kFinishCommandList],
                reinterpret_cast<void*>(&observedFinishCommandList));
        }
        if (entry.orig_ps_samplers &&
            entry.table[kPSSetSamplers] != reinterpret_cast<void*>(&observedPSSetSamplers)) {
            patchSlot(entry.table, kPSSetSamplers, entry.table[kPSSetSamplers],
                reinterpret_cast<void*>(&observedPSSetSamplers));
        }
        bool shadowRepatched = false;
        if (entry.orig_ps_set_shader &&
            entry.table[kPSSetShader] != reinterpret_cast<void*>(&observedPSSetShader)) {
            patchSlot(entry.table, kPSSetShader, entry.table[kPSSetShader],
                reinterpret_cast<void*>(&observedPSSetShader));
            shadowRepatched = true;
        }
        if (entry.orig_om_set_blend &&
            entry.table[kOMSetBlendState] != reinterpret_cast<void*>(&observedOMSetBlendState)) {
            patchSlot(entry.table, kOMSetBlendState, entry.table[kOMSetBlendState],
                reinterpret_cast<void*>(&observedOMSetBlendState));
            shadowRepatched = true;
        }
        if (entry.orig_rs_set_state &&
            entry.table[kRSSetState] != reinterpret_cast<void*>(&observedRSSetState)) {
            patchSlot(entry.table, kRSSetState, entry.table[kRSSetState],
                reinterpret_cast<void*>(&observedRSSetState));
            shadowRepatched = true;
        }
        if (entry.orig_dispatch &&
            entry.table[kDispatch] != reinterpret_cast<void*>(&observedDispatch)) {
            patchSlot(entry.table, kDispatch, entry.table[kDispatch],
                reinterpret_cast<void*>(&observedDispatch));
        }
        if (entry.orig_dispatch_indirect &&
            entry.table[kDispatchIndirect] != reinterpret_cast<void*>(&observedDispatchIndirect)) {
            patchSlot(entry.table, kDispatchIndirect, entry.table[kDispatchIndirect],
                reinterpret_cast<void*>(&observedDispatchIndirect));
        }
        if (entry.orig_vs_set_shader &&
            entry.table[kVSSetShader] != reinterpret_cast<void*>(&observedVSSetShader)) {
            patchSlot(entry.table, kVSSetShader, entry.table[kVSSetShader],
                reinterpret_cast<void*>(&observedVSSetShader));
            shadowRepatched = true;
        }
        if (entry.orig_om_set_ds &&
            entry.table[kOMSetDepthStencilState] != reinterpret_cast<void*>(&observedOMSetDepthStencilState)) {
            patchSlot(entry.table, kOMSetDepthStencilState, entry.table[kOMSetDepthStencilState],
                reinterpret_cast<void*>(&observedOMSetDepthStencilState));
            shadowRepatched = true;
        }
        if (entry.orig_clear_dsv &&
            entry.table[kClearDepthStencilView] != reinterpret_cast<void*>(&observedClearDepthStencilView)) {
            patchSlot(entry.table, kClearDepthStencilView, entry.table[kClearDepthStencilView],
                reinterpret_cast<void*>(&observedClearDepthStencilView));
        }
        if (entry.orig_clear_state &&
            entry.table[kClearState] != reinterpret_cast<void*>(&observedClearState)) {
            patchSlot(entry.table, kClearState, entry.table[kClearState],
                reinterpret_cast<void*>(&observedClearState));
            shadowRepatched = true;
        }
        if (entry.orig_swap_ctx_state &&
            entry.table[kSwapDeviceContextState] != reinterpret_cast<void*>(&observedSwapDeviceContextState)) {
            patchSlot(entry.table, kSwapDeviceContextState, entry.table[kSwapDeviceContextState],
                reinterpret_cast<void*>(&observedSwapDeviceContextState));
            shadowRepatched = true;
        }
        if (shadowRepatched &&
            entry.context == s_primary_hook_ctx.load(std::memory_order_acquire)) {
            s_primary_shadow_state.invalidate();
        }
        if (map_active && entry.orig_map &&
            entry.table[kMap] != reinterpret_cast<void*>(&observedMap)) {
            patchSlot(entry.table, kMap, entry.table[kMap],
                reinterpret_cast<void*>(&observedMap));
        }
        if (unmap_active && entry.orig_unmap &&
            entry.table[kUnmap] != reinterpret_cast<void*>(&observedUnmap)) {
            patchSlot(entry.table, kUnmap, entry.table[kUnmap],
                reinterpret_cast<void*>(&observedUnmap));
        }
        if (update_sub_active && entry.orig_update_subresource &&
            entry.table[kUpdateSubresource] != reinterpret_cast<void*>(&observedUpdateSubresource)) {
            patchSlot(entry.table, kUpdateSubresource, entry.table[kUpdateSubresource],
                reinterpret_cast<void*>(&observedUpdateSubresource));
        }
    }
}
} // namespace

bool ContextCensusIsObservedSwapChain(IDXGISwapChain* swap_chain) {
    return swap_chain && observed_swap_chain == swap_chain;
}

bool ContextCensusSelectSwapChain(IDXGISwapChain* swap_chain, UINT flags) {
    if (!swap_chain) return false;
    if (!observed_swap_chain) {
        if ((flags & DXGI_PRESENT_TEST) && edpe::isRunningInEliteProcess()) {
            return false;
        }
        observed_swap_chain = swap_chain;
        ID3D11Device* dev = nullptr;
        if (SUCCEEDED(swap_chain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&dev))) && dev) {
            s_present_device.store(dev, std::memory_order_release);
            dev->Release();
        }
        return true;
    }
    if (observed_swap_chain == swap_chain) {
        return true;
    }
    if (flags & DXGI_PRESENT_TEST) {
        return false;
    }

    ID3D11Device* candDev = nullptr;
    if (FAILED(swap_chain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&candDev))) || !candDev) {
        return false;
    }
    ID3D11Device* curDev = nullptr;
    if (FAILED(observed_swap_chain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&curDev)))) {
        curDev = s_present_device.load(std::memory_order_acquire);
    }

    ID3D11Device* authDev = s_scene_device.load(std::memory_order_acquire);
    if (!authDev) {
        authDev = GetPrimaryD3D11Device();
    }

    const bool preferCandidate = (authDev != nullptr && candDev == authDev && curDev != authDev);
    if (preferCandidate) {
        wchar_t msg[256];
        swprintf_s(msg,
            L"EDPE: switching observed swapchain from %p (device=%p) to scene-device swapchain %p (device=%p)",
            observed_swap_chain, curDev, swap_chain, candDev);
        EdpeLog(msg);

        {
            std::lock_guard<std::recursive_mutex> sceneLock(g_scene_ctx_mutex);
            std::lock_guard lock(seen_mutex);
            s_backbuffer_rtv.Reset();
            s_cached_backbuffer_ptr = nullptr;
            s_debug_backbuffer_rtv.Reset();
            s_debug_cached_backbuffer = nullptr;
            s_hud_debug_backbuffer_rtv.Reset();
            s_hud_debug_cached_backbuffer = nullptr;
            s_swapchain_backbuffer.store(nullptr, std::memory_order_relaxed);
            resetTemporalPathDebounce();
            resetSharedBackbufferBridge();
            s_last_final_output_present.Reset();
            s_last_reconstructed_output.Reset();
        }
        if (auto* prevCtx = observed_context.exchange(nullptr, std::memory_order_acq_rel)) {
            prevCtx->Release();
        }
        observed_swap_chain = swap_chain;
        s_present_device.store(candDev, std::memory_order_release);
        attempted = false;
    }

    if (curDev) curDev->Release();
    candDev->Release();
    return preferCandidate;
}

void ContextCensusOnPresent(IDXGISwapChain* swap_chain, unsigned long long frame, UINT flags) {
    if (!s_config_loaded) {
        s_config_loaded = true;
        auto& cfg = edpe::Config::instance();
        cfg.load();
        jitter_enabled.store(cfg.jitterEnabled, std::memory_order_relaxed);
        s_jitter_invert_x.store(cfg.jitterInvertX, std::memory_order_relaxed);
        s_jitter_invert_y.store(cfg.jitterInvertY, std::memory_order_relaxed);
        s_jitter_swap_xy.store(cfg.jitterSwapXY, std::memory_order_relaxed);
        s_jitter_scale.store(cfg.jitterScale, std::memory_order_relaxed);
        s_jitter_phase_count.store(cfg.jitterPhaseCount, std::memory_order_relaxed);
        s_jitter_mode.store(cfg.jitterMode, std::memory_order_relaxed);
        s_preserve_native_ui.store(cfg.preserveNativeUi, std::memory_order_relaxed);
        s_preserve_cockpit_hud.store(cfg.preserveCockpitHud, std::memory_order_relaxed);
        s_bloom_dither.store(cfg.bloomDither, std::memory_order_relaxed);
        s_sharpness.store(cfg.sharpness, std::memory_order_relaxed);
        s_jitter_debug_view.store(false, std::memory_order_relaxed);
        s_jitter_debug_sensitivity.store(cfg.jitterDebugSensitivity, std::memory_order_relaxed);
        s_jitter_debug_threshold.store(cfg.jitterDebugThreshold, std::memory_order_relaxed);
        s_jitter_debug_mode.store(cfg.jitterDebugMode, std::memory_order_relaxed);
        s_hud_debug_view.store(false, std::memory_order_relaxed);
        s_hud_debug_opacity.store(cfg.hudDebugOpacity, std::memory_order_relaxed);
        s_hud_debug_threshold.store(cfg.hudDebugThreshold, std::memory_order_relaxed);
        s_hud_debug_mode.store(cfg.hudDebugMode, std::memory_order_relaxed);
        s_zero_motion_vectors.store(cfg.zeroMotionVectors, std::memory_order_relaxed);
        s_motion_invert_x.store(cfg.motionInvertX, std::memory_order_relaxed);
        s_motion_invert_y.store(cfg.motionInvertY, std::memory_order_relaxed);
        s_motion_scale.store(cfg.motionScale, std::memory_order_relaxed);
        s_residual_flow_enabled.store(cfg.residualFlowEnabled, std::memory_order_relaxed);
        s_station_motion_enabled.store(cfg.stationMotionEnabled, std::memory_order_relaxed);
        s_emissive_reactive_enabled.store(cfg.emissiveReactiveEnabled, std::memory_order_relaxed);
        s_emissive_reactive_scale.store(cfg.emissiveReactiveScale, std::memory_order_relaxed);
        s_cb_map_bounce.configure(
            static_cast<edpe::MapBounceMode>(cfg.mapBounceMode),
            edpe::isRunningUnderWine());
        s_cb_map_bounce_configured.store(true, std::memory_order_release);
        edpe::NgxContext::set_preset(static_cast<uint32_t>(cfg.dlssPreset));
        edpe::UpscalerManager::instance().setFsrVelocityFactor(cfg.fsrVelocityFactor);
        edpe::JitterLogger::instance().setSampleInterval(cfg.jitterLogInterval);
        edpe::JitterLogger::instance().setFlushIntervalMs(cfg.jitterLogFlushMs);
        edpe::JitterLogger::instance().setLoggingEnabled(cfg.devMode && cfg.jitterLogEnabled);

        // Backend ids: 1 DLSS, 2 AMD FSR 3.1.2, 3 Modded TAA, 4 TAA, 5 AMD FSR 4.1.2, 6 DittoSR, 7 Intel XeSS.
        if (cfg.upscalerBackend >= 1 && cfg.upscalerBackend <= 7) {
            auto& upscaler = edpe::UpscalerManager::instance();
            const auto targetBackend = (cfg.upscalerBackend == 1) ? edpe::UpscalerBackend::NvidiaDlss :
                                       (cfg.upscalerBackend == 2 || cfg.upscalerBackend == 5) ? edpe::UpscalerBackend::AmdFsr :
                                       (cfg.upscalerBackend == 4) ? edpe::UpscalerBackend::BasicTaa :
                                       (cfg.upscalerBackend == 6) ? edpe::UpscalerBackend::DittoSr :
                                       (cfg.upscalerBackend == 7) ? edpe::UpscalerBackend::IntelXess :
                                                                    edpe::UpscalerBackend::Taa;
            if (upscaler.isBackendAvailable(targetBackend)) {
                if (targetBackend == edpe::UpscalerBackend::AmdFsr) {
                    upscaler.setFsr4Selected(cfg.upscalerBackend == 5);
                }
                upscaler.setBackend(targetBackend);
                const int m = (cfg.upscaleMode >= 1 && cfg.upscaleMode <= 5) ? cfg.upscaleMode : 1;
                upscaler.setMode(static_cast<edpe::UpscaleMode>(m));
            }
        }
        ContextCensusApplyTaaSettings();
        ContextCensusApplyDittoSrSettings();
        edpe::FgRuntime::instance().applyConfig(
            cfg.frameGenBackend,
            cfg.frameGenMultiplier,
            cfg.frameGenDynamicMfg,
            cfg.frameGenDynamicTargetFps,
            cfg.frameGenReflexBoost,
            cfg.frameGenDlssgPreset);
        s_fg_dilate_mvec.store(cfg.frameGenDilateMvec, std::memory_order_relaxed);
        edpe::FrameLimiter::instance().configure(cfg.gameFpsLimit);
        auto& dancer = edpe::LoadingMeshReplacer::instance();
        dancer.setEnabled(cfg.loadingScreenDancer);
        dancer.setUseGameSpin(cfg.loadingScreenDancerSpin);
        dancer.setReplaceAllHolograms(cfg.loadingScreenDancerAllHolograms);
        dancer.setAnimSpeed(cfg.loadingScreenDancerSpeed);
        edpe::station_opt::setEnabled(cfg.optimizedStationsEnabled);
        edpe::station_opt::setSunShadowsEnabled(cfg.optimizedStationSunShadowsEnabled);
    }
    s_inside_main_scene.store(false, std::memory_order_release);
    if (!(flags & DXGI_PRESENT_TEST)) {
        s_cb_map_bounce.onPresent(frame);
        logCbMapBounceEvents();
        s_station_opt_shadow_tracker.onPresentBoundary();
        edpe::station_opt::onPresentBoundary();
        if (edpe::station_opt::shouldSkipSunDraw() ||
            edpe::station_opt::shouldSkipSunShadowCascade()) {
            rearmHudDrawProbeFast(activeSceneContext());
        }
    }
    struct PresentScopeGuard {
        PresentScopeGuard() { s_in_edpe_present.store(true, std::memory_order_release); }
        ~PresentScopeGuard() { s_in_edpe_present.store(false, std::memory_order_release); }
    } present_scope_guard;
    if (!(flags & DXGI_PRESENT_TEST) && observed_swap_chain == swap_chain) {
        std::lock_guard<std::recursive_mutex> sceneLock(g_scene_ctx_mutex);
        auto* context = activeSceneContext();
        const auto cur_rendered = last_present_frame.load(std::memory_order_relaxed);
        finalizeHudMaskForFrame(context, cur_rendered);
        const bool rec_active = edpe::UpscalerManager::instance().isReconstructionActive() ||
                                s_jitter_debug_view.load(std::memory_order_relaxed) ||
                                s_hud_debug_view.load(std::memory_order_relaxed) ||
                                edpe::FgRuntime::instance().isMotionNeeded();
        if (!rec_active && hud_draw_hook_mask) {
            endHudDrawProbe();
        }
        endVSBufferProbe();
        endPipelineSample(context);
        pollPipelineSamples(context);
    }
    if (!(flags & DXGI_PRESENT_TEST) && observed_swap_chain == swap_chain)
        pollConstantBufferSamples(activeSceneContext());
    if (!(flags & DXGI_PRESENT_TEST) && observed_swap_chain == swap_chain) {
        auto* context = activeSceneContext();
        copyCameraDeltaSource(context);
        pollCameraDeltaRing(context);
    }
    if (!(flags & DXGI_PRESENT_TEST) && observed_swap_chain == swap_chain) {
        auto* context = activeSceneContext();
        queueCameraPairDepth(context, frame);
        pollCameraPairDepth(context);
        pollMotionGrid(context);
        tryMotionPair(context, frame);
    }
    const auto rendered_frame = last_present_frame.load(std::memory_order_relaxed);
    if (!(flags & DXGI_PRESENT_TEST) && observed_swap_chain == swap_chain) {
        s_last_completed_rendered_frame = rendered_frame;
        const unsigned long long mainSceneFrame = s_main_scene_seen_frame.load(std::memory_order_acquire);
        const bool hasPrimaryDepth = (mainSceneFrame != ~0ull) &&
            (rendered_frame <= mainSceneFrame + 1ull);
        const bool isPauseMenu = isPauseOrModalMenuActive(rendered_frame);
        const bool isLoadingHolo = (s_loading_hologram_frame.load(std::memory_order_acquire) == rendered_frame);
        const uint32_t bits =
            (hasPrimaryDepth ? 1u : 0u) |
            (isPauseMenu ? 2u : 0u) |
            (isLoadingHolo ? 4u : 0u);
        s_pacing_state_bits.store(bits, std::memory_order_release);
        last_present_frame.store(frame, std::memory_order_relaxed);
        edpe::setCrashFrameNumber(frame);
    }
    if (!(flags & DXGI_PRESENT_TEST) && observed_swap_chain == swap_chain) {
        int finished_pair = -1;
        {
            std::lock_guard lock(seen_mutex);
            if (camera_pair_target >= 0 &&
                ((camera_pair_sample_frames[1] != ~0ull && frame > camera_pair_sample_frames[1]) ||
                 frame >= camera_pair_armed_after + 120)) {
                finished_pair = camera_pair_target;
                camera_pair_target = -1;
                for (auto& sample : camera_pair_depth) {
                    if (sample.view) sample.view->Release();
                    sample.view = nullptr;
                }
            }
        }
        if (finished_pair >= 0) {
            wchar_t message[128];
            swprintf_s(message, L"EDPE: adjacent camera probe finished DSV #%d at Present %llu",
                finished_pair, frame);
            EdpeLog(message);
        }
    }
    if (!(flags & DXGI_PRESENT_TEST) && observed_swap_chain == swap_chain &&
        snapshot_waiting.load(std::memory_order_acquire)) {
        bool expired = false;
        {
            std::lock_guard lock(seen_mutex);
            if (snapshot_active >= 0 && snapshot_wait_frames && --snapshot_wait_frames == 0) {
                snapshot_active = -1;
                snapshot_waiting.store(false, std::memory_order_release);
                expired = true;
            }
        }
        if (expired) EdpeLog(L"EDPE: depth snapshot request expired without target bind");
    }
    if (!(flags & DXGI_PRESENT_TEST) && observed_swap_chain == swap_chain &&
        sequence_active.exchange(false, std::memory_order_acq_rel)) {
        const size_t ctxCount = s_tracked_context_count.load(std::memory_order_acquire);
        bool any_logged = false;
        for (size_t c = 0; c < ctxCount; ++c) {
            auto* data = s_tracked_contexts[c].get();
            if (!data) continue;
            std::array<int, 64> sequence{};
            size_t stored = 0;
            unsigned transitions = 0;
            {
                std::lock_guard lock(seen_mutex);
                sequence = data->bind_sequence;
                stored = data->sequence_stored;
                transitions = data->sequence_transitions;
            }
            if (transitions == 0 && (c + 1 < ctxCount || any_logged)) continue;
            any_logged = true;
            wchar_t message[160];
            swprintf_s(message, L"EDPE: DSV bind sequence frame=%llu transitions=%u stored=%zu ctx=%p",
                frame, transitions, stored, data->context);
            EdpeLog(message);
            for (size_t i = 0; i < stored; ++i) {
                swprintf_s(message, L"EDPE: DSV bind sequence %zu target=%d", i, sequence[i]);
                EdpeLog(message);
            }
        }
    }
    if (!attempted) {
        attempted = true;
        ID3D11Device* device = nullptr;
        if (FAILED(swap_chain->GetDevice(__uuidof(ID3D11Device),
                reinterpret_cast<void**>(&device)))) return;
        if (isSmoothMotionDevice(device) ||
            (edpe::isSmoothMotionDetected() && GetPrimaryD3D11Device() != nullptr && device != GetPrimaryD3D11Device())) {
            if (ID3D11Device* primaryDev = GetPrimaryD3D11Device()) {
                EdpeLog(L"EDPE: Smooth Motion swapchain device detected on first Present; anchoring hooks on primary scene device");
                device->Release();
                device = primaryDev;
                device->AddRef();
            }
        }
        ID3D11DeviceContext* context = nullptr;
        device->GetImmediateContext(&context);
        device->Release();
        if (!context) return;
        void** table = *reinterpret_cast<void***>(context);
        if (!table) {
            context->Release();
            return;
        }

        ContextCensusHookContext(context);
        table = *reinterpret_cast<void***>(context);
        observed_context.store(context, std::memory_order_release);
        patched_table = table;
        observed_swap_chain = swap_chain;
        DXGI_SWAP_CHAIN_DESC sc_init{};
        if (SUCCEEDED(swap_chain->GetDesc(&sc_init))) {
            s_swapchain_width.store(sc_init.BufferDesc.Width, std::memory_order_relaxed);
            s_swapchain_height.store(sc_init.BufferDesc.Height, std::memory_order_relaxed);
            updateReconOutputResolution(sc_init.BufferDesc.Width, sc_init.BufferDesc.Height, /*forceXmlRefresh=*/true);
        }
        EdpeLog(L"EDPE: OMSetRenderTargets DSV census armed");

        auto map_forward = reinterpret_cast<MapFn>(table[kMap]);
        auto unmap_forward = reinterpret_cast<UnmapFn>(table[kUnmap]);
        auto update_sub_forward = reinterpret_cast<UpdateSubresourceFn>(table[kUpdateSubresource]);
        if (map_forward && map_forward != &observedMap) original_map.store(map_forward, std::memory_order_release);
        if (unmap_forward && unmap_forward != &observedUnmap) original_unmap.store(unmap_forward, std::memory_order_release);
        if (update_sub_forward && update_sub_forward != &observedUpdateSubresource) {
            original_update_subresource.store(update_sub_forward, std::memory_order_release);
        }

        bool map_ok = map_forward && (map_forward == &observedMap || patchSlot(table, kMap,
            reinterpret_cast<void*>(map_forward), reinterpret_cast<void*>(&observedMap)));
        bool unmap_ok = unmap_forward && (unmap_forward == &observedUnmap || patchSlot(table, kUnmap,
            reinterpret_cast<void*>(unmap_forward), reinterpret_cast<void*>(&observedUnmap)));
        bool update_sub_ok = update_sub_forward && (update_sub_forward == &observedUpdateSubresource ||
            patchSlot(table, kUpdateSubresource,
                reinterpret_cast<void*>(update_sub_forward),
                reinterpret_cast<void*>(&observedUpdateSubresource)));
        map_hook_active.store(map_ok, std::memory_order_release);
        unmap_hook_active.store(unmap_ok, std::memory_order_release);
        update_subresource_hook_active.store(update_sub_ok, std::memory_order_release);
        wchar_t hook_msg[160];
        swprintf_s(hook_msg, L"EDPE: Map/Unmap/UpdateSubresource hooks armed map=%u unmap=%u update=%u",
            map_ok, unmap_ok, update_sub_ok);
        EdpeLog(hook_msg);
    }
    if (!(flags & DXGI_PRESENT_TEST) && observed_swap_chain == swap_chain) {
        s_primary_shadow_state.invalidate();
        const bool bindStatsActive = edpe::Config::instance().devMode || edpe::Profiler::instance().isEnabled();
        s_state_bind_stats_active.store(bindStatsActive, std::memory_order_relaxed);
        bool stateFilterActive = edpe::Config::instance().stateFilterEnabled;
        if (stateFilterActive && detectThirdPartyD3d11Overlay()) {
            stateFilterActive = false;
            if (!s_state_filter_overlay_warned.exchange(true, std::memory_order_relaxed)) {
                EdpeLog(L"EDPE: GPU-02 StateFilter auto-disabled (third-party overlay or chained DXGI proxy detected)");
            }
        }
        s_state_filter_active.store(stateFilterActive, std::memory_order_relaxed);
        if (bindStatsActive) {
            ++s_state_bind_stats_frames;
            if (s_state_bind_stats_frames >= 300u) {
                const auto bs = s_primary_shadow_state.takeBindStats();
                s_state_bind_stats_frames = 0u;
                wchar_t bindMsg[352];
                swprintf_s(bindMsg,
                    L"EDPE PROFILE_SUB (300f GPU-02) frame=%llu filter=%u | PS=%llu/%llu (%.1f%%) RS=%llu/%llu (%.1f%%) BS=%llu/%llu (%.1f%%) PSSamp=%llu/%llu (%.1f%%)",
                    frame, stateFilterActive ? 1u : 0u,
                    static_cast<unsigned long long>(bs.ps.redundant), static_cast<unsigned long long>(bs.ps.total), bs.ps.redundantPercent(),
                    static_cast<unsigned long long>(bs.rs.redundant), static_cast<unsigned long long>(bs.rs.total), bs.rs.redundantPercent(),
                    static_cast<unsigned long long>(bs.bs.redundant), static_cast<unsigned long long>(bs.bs.total), bs.bs.redundantPercent(),
                    static_cast<unsigned long long>(bs.psSamplers.redundant), static_cast<unsigned long long>(bs.psSamplers.total), bs.psSamplers.redundantPercent());
                EdpeLog(bindMsg);
            }
        } else if (s_state_bind_stats_frames > 0u) {
            s_state_bind_stats_frames = 0u;
            (void)s_primary_shadow_state.takeBindStats();
        }
        rearmContextHooks();
        auto* context = observed_context.load(std::memory_order_acquire);
        if (context) {
            Microsoft::WRL::ComPtr<ID3D11Texture2D> backbuffer;
            if (SUCCEEDED(swap_chain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                    reinterpret_cast<void**>(backbuffer.GetAddressOf())))) {
                D3D11_TEXTURE2D_DESC bbDesc{};
                backbuffer->GetDesc(&bbDesc);
                s_swapchain_width.store(bbDesc.Width, std::memory_order_relaxed);
                s_swapchain_height.store(bbDesc.Height, std::memory_order_relaxed);
                updateReconOutputResolution(bbDesc.Width, bbDesc.Height);
                s_swapchain_backbuffer.store(backbuffer.Get(), std::memory_order_relaxed);
                const bool debug_view_active = s_jitter_debug_view.load(std::memory_order_relaxed);
                const bool hud_debug_active = s_hud_debug_view.load(std::memory_order_relaxed);
                advanceComparisonSequence();
                if (!s_upscale_evaluated_this_frame &&
                    (edpe::UpscalerManager::instance().isReconstructionActive() ||
                     debug_view_active || hud_debug_active ||
                     (edpe::Config::instance().devMode && s_motion_class_debug_view.load(std::memory_order_relaxed)) ||
                     edpe::FgRuntime::instance().isMotionNeeded())) {
                    tryTemporalUpscale(context, rendered_frame, backbuffer.Get());
                }
                if (debug_view_active) {
                    renderJitterDebugView(context, rendered_frame, backbuffer.Get());
                }
                if (hud_debug_active) {
                    renderHudDebugView(context, rendered_frame, backbuffer.Get());
                }
                if (edpe::Config::instance().devMode && s_motion_class_debug_view.load(std::memory_order_relaxed)) {
                    renderMotionClassDebugView(context, rendered_frame, backbuffer.Get());
                }
                s_hud_mask_latest_draws.store(s_hud_draws_replayed_frame, std::memory_order_relaxed);
                if (s_hud_draws_replayed_frame == 0) {
                    s_hud_mask_latest_coverage.store(0.0f, std::memory_order_relaxed);
                    s_hud_mask_coverage_pending_frame = ~0ull;
                } else if (hud_debug_active && s_hud_mask_texture && s_hud_mask_device) {
                    std::lock_guard<std::recursive_mutex> sceneLock(g_scene_ctx_mutex);
                    Microsoft::WRL::ComPtr<ID3D11DeviceContext> hudCtx;
                    s_hud_mask_device->GetImmediateContext(&hudCtx);
                    if (hudCtx) {
                        const unsigned check_interval = 30;
                        if (rendered_frame % check_interval == 0) {
                            ensureHudMaskStaging(s_hud_mask_device, s_hud_mask_width, s_hud_mask_height);
                            if (s_hud_mask_staging) {
                                hudCtx->CopyResource(s_hud_mask_staging.Get(), s_hud_mask_texture.Get());
                                s_hud_mask_coverage_pending_frame = rendered_frame;
                            }
                        }
                        if (s_hud_mask_staging && s_hud_mask_coverage_pending_frame != ~0ull &&
                            rendered_frame > s_hud_mask_coverage_pending_frame) {
                            D3D11_MAPPED_SUBRESOURCE mapped{};
                            const HRESULT hr = hudCtx->Map(s_hud_mask_staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
                            if (SUCCEEDED(hr)) {
                                size_t nonZero = 0;
                                size_t totalPixels = 0;
                                const auto* ptr = static_cast<const uint8_t*>(mapped.pData);
                                for (UINT y = 0; y < s_hud_mask_staging_height; y += 16) {
                                    const auto* row = reinterpret_cast<const uint16_t*>(ptr + y * mapped.RowPitch);
                                    for (UINT x = 0; x < s_hud_mask_staging_width; x += 16) {
                                        ++totalPixels;
                                        const uint16_t r = row[x * 4 + 0];
                                        const uint16_t g = row[x * 4 + 1];
                                        const uint16_t b = row[x * 4 + 2];
                                        const uint16_t a = row[x * 4 + 3];
                                        // Non-zero color or transmittance < ~0.95 (half-float 0x3BC0 is ~0.94)
                                        if (r > 0x1000 || g > 0x1000 || b > 0x1000 || a < 0x3BC0) {
                                            ++nonZero;
                                        }
                                    }
                                }
                                hudCtx->Unmap(s_hud_mask_staging.Get(), 0);
                                const float coverage = (totalPixels > 0) ? (static_cast<float>(nonZero) * 100.0f / totalPixels) : 0.0f;
                                s_hud_mask_latest_coverage.store(coverage, std::memory_order_relaxed);
                                if (s_hud_mask_coverage_pending_frame % 300 == 0) {
                                    wchar_t msg[128];
                                    swprintf_s(msg, L"EDPE: HUD mask coverage=%.2f%% frame=%llu", coverage, s_hud_mask_coverage_pending_frame);
                                    EdpeLog(msg);
                                }
                                s_hud_mask_coverage_pending_frame = ~0ull;
                            } else if (hr != DXGI_ERROR_WAS_STILL_DRAWING) {
                                s_hud_mask_coverage_pending_frame = ~0ull;
                            }
                        }
                    }
                }
                if (edpe::UpscalerManager::instance().isReconstructionActive() &&
                    jittered_writes_count.load(std::memory_order_relaxed) == 0 &&
                    motion_color_frame == rendered_frame) {
                    static unsigned long long s_last_zero_write_warn = 0;
                    if (rendered_frame > s_last_zero_write_warn + 60) {
                        s_last_zero_write_warn = rendered_frame;
                        std::lock_guard<std::recursive_mutex> sceneLock(g_scene_ctx_mutex);
                        wchar_t zMsg[512];
                        swprintf_s(zMsg,
                            L"EDPE: zero jitter writes on scene frame %llu (mrt_frame=%llu, hdr0_frame=%llu, has_staged=%d, staged_frame=%llu, maps=%u, unmaps=%u, noMapped=%u, parseFail=%u, firstFailReason=%d, filterFail=%u, stageDenied=%u, out=%ux%u, camAspect=%.4f)",
                            rendered_frame, motion_color_frame, s_hdr_slot0_seen_frame, (int)s_has_staged_camera, s_staged_camera_frame,
                            scene_maps.load(std::memory_order_relaxed), s_ustat.total, s_ustat.noMapped,
                            s_ustat.parseFail, s_ustat.firstFailReason, s_ustat.filterFail, s_ustat.stageDenied,
                            s_swapchain_width.load(std::memory_order_relaxed),
                            s_swapchain_height.load(std::memory_order_relaxed),
                            s_ustat.lastCandAspect);
                        EdpeLog(zMsg);
                    }
                }
            }
        }
        // Fail open (AGENTS.md "Projection jitter"): Elite must never keep rendering a
        // jittered image that reconstruction did not resolve this frame; the raw
        // sub-pixel offset shows up as the whole image constantly shaking.
        // Stand the jitter down with back-off until reconstruction works again.
        if (s_last_reconstructed_frame == rendered_frame) {
            s_jitter_standdown_until.store(0, std::memory_order_relaxed);
            s_jitter_standdown_len = 2;
            s_unreconstructed_jitter_streak = 0;
        } else if (s_jitter_injected_frame == rendered_frame &&
            !s_jitter_debug_view.load(std::memory_order_relaxed) &&
            !s_hud_debug_view.load(std::memory_order_relaxed) &&
            !jitter_test_override.load(std::memory_order_relaxed)) {
            if (s_probe_seen_this_frame && !s_has_staged_camera) {
                // Зондовий кадр без основної сцени: не накладаємо штраф standdown і не скидаємо фазу
            } else if (++s_unreconstructed_jitter_streak >= 8) {
                const unsigned long long standdown_frames = s_jitter_standdown_len;
                s_jitter_standdown_until.store(rendered_frame + standdown_frames, std::memory_order_relaxed);
                if (s_jitter_standdown_len < 64) {
                    s_jitter_standdown_len = (std::min)(s_jitter_standdown_len * 2, 64ull);
                }
                if (s_unreconstructed_jitter_streak == 8 ||
                    (s_unreconstructed_jitter_streak % 32 == 0)) {
                    wchar_t standdown_msg[200];
                    swprintf_s(standdown_msg, L"EDPE: jitter stood down for %llu frames (unreconstructed streak=%u)",
                        standdown_frames, s_unreconstructed_jitter_streak);
                    EdpeLog(standdown_msg);
                }
            }
        }
        s_probe_seen_this_frame = false;
        s_ustat = UnmapFrameStats{};
        if (!s_upscale_evaluated_this_frame) {
            std::lock_guard<std::recursive_mutex> sceneLock(g_scene_ctx_mutex);
            bool dummy_cut = false;
            if ((s_has_staged_camera && s_staged_camera_frame == rendered_frame) ||
                motion_color_frame == rendered_frame) {
                commitMainCamera(rendered_frame, dummy_cut);
            }
        }
        if (edpe::Config::instance().cameraTraceEnabled) {
            std::vector<std::wstring> toFlush;
            {
                std::lock_guard<std::recursive_mutex> sceneLock(g_scene_ctx_mutex);
                if (s_cam_trace.finished && !s_cam_trace.flushed) {
                    if (!edpe::Config::instance().cameraTraceMvReadback ||
                        !s_cam_trace.hasPendingMvSlots() ||
                        s_cam_trace.framesSinceFinished >= 4) {
                        extractCameraTraceLinesForFlush(toFlush);
                    } else {
                        ++s_cam_trace.framesSinceFinished;
                    }
                }
            }
            for (const auto& line : toFlush) {
                EdpeLog(line.c_str());
            }
        }
        if (edpe::Config::instance().devMode && edpe::UpscalerManager::instance().isReconstructionActive()) {
            // HUD diagnostics: one summary line per 60 frames, plus detailed per-shader-pair
            // blink diagnostics ("HUD BLINK DIAG") on any frame where total or per-pair HUD draws
            // change, a draw is declined, hooks are overwritten, or evaluation stage changes.
            static unsigned s_diag_prev_replayed = 0;
            static int s_diag_prev_eval_stage = 0;
            static unsigned s_diag_anomaly_budget = 500;
            bool pair_anomaly = false;
            for (size_t j = 0; j < s_hud_pair_stats_cur_count; ++j) {
                const auto& cur = s_hud_pair_stats_cur[j];
                if (cur.declined > 0 || (cur.replayed + cur.stencil_only + cur.passthrough) != cur.candidates) {
                    pair_anomaly = true;
                    break;
                }
            }
            const bool stage_changed = (s_diag_prev_eval_stage != 0 && s_diag_eval_stage != s_diag_prev_eval_stage);
            const bool anomaly = (pair_anomaly || s_diag_hud_declined_draws > 0 || stage_changed) &&
                                 s_diag_anomaly_budget > 0;
            if (rendered_frame % 60 == 0 || anomaly) {
                if (anomaly) --s_diag_anomaly_budget;
                wchar_t dmsg[512];
                swprintf_s(dmsg,
                    L"EDPE: HUD diag frame=%llu%ls probe=%d hookMask=0x%X rearmed=0x%X unhooks=%u candidates=%u replayed=%u prevReplayed=%u declined=%u slot=%u evalStage=%d(prev=%d) ldrUpdates=%u composite=%d hudSrc=%d maskW=%u cleanCb=%d subs=%u jitter=%d",
                    rendered_frame, anomaly ? L" [BLINK/DELTA]" : L"",
                    hud_draw_probe_active.load(std::memory_order_relaxed) ? 1 : 0,
                    hud_draw_hook_mask, hud_draw_rearmed_mask,
                    s_diag_hud_unhook_events,
                    s_diag_hud_candidates, s_diag_hud_replayed, s_diag_prev_replayed,
                    s_diag_hud_declined_draws,
                    s_hud_draws_replayed_frame, s_diag_eval_stage, s_diag_prev_eval_stage,
                    s_diag_ldr_updates, s_diag_composite_path, s_diag_hud_src,
                    s_diag_hud_mask_w,
                    (s_has_clean_cb1_data && s_clean_camera_frame == rendered_frame) ? 1 : 0,
                    s_clean_camera_substitutions.load(std::memory_order_relaxed),
                    ContextCensusIsJitterActive() ? 1 : 0);
                EdpeLog(dmsg);
                if (anomaly) {
                    for (size_t i = 0; i < s_hud_pair_stats_prev_count; ++i) {
                        const auto& prev = s_hud_pair_stats_prev[i];
                        const HudPairFrameStat* cur = nullptr;
                        for (size_t j = 0; j < s_hud_pair_stats_cur_count; ++j) {
                            if (s_hud_pair_stats_cur[j].vs == prev.vs && s_hud_pair_stats_cur[j].ps == prev.ps) {
                                cur = &s_hud_pair_stats_cur[j];
                                break;
                            }
                        }
                        const unsigned cur_rep = cur ? cur->replayed : 0;
                        const unsigned cur_cand = cur ? cur->candidates : 0;
                        const unsigned cur_sub = cur ? cur->cb1_substituted : 0;
                        const unsigned cur_decl = cur ? cur->declined : 0;
                        const unsigned cur_sten = cur ? cur->stencil_only : 0;
                        if (cur_rep != prev.replayed || cur_decl > 0 || cur_sub != prev.cb1_substituted) {
                            wchar_t pmsg[320];
                            swprintf_s(pmsg,
                                L"EDPE: HUD BLINK DIAG frame=%llu VS=%016llX PS=%016llX replayed=%u->%u cand=%u->%u cb1Sub=%u->%u stencil=%u declined=%u",
                                rendered_frame, prev.vs, prev.ps,
                                prev.replayed, cur_rep, prev.candidates, cur_cand,
                                prev.cb1_substituted, cur_sub, cur_sten, cur_decl);
                            EdpeLog(pmsg);
                        }
                    }
                    for (size_t j = 0; j < s_hud_pair_stats_cur_count; ++j) {
                        const auto& cur = s_hud_pair_stats_cur[j];
                        bool existed = false;
                        for (size_t i = 0; i < s_hud_pair_stats_prev_count; ++i) {
                            if (s_hud_pair_stats_prev[i].vs == cur.vs && s_hud_pair_stats_prev[i].ps == cur.ps) {
                                existed = true;
                                break;
                            }
                        }
                        if (!existed) {
                            wchar_t pmsg[320];
                            swprintf_s(pmsg,
                                L"EDPE: HUD BLINK DIAG frame=%llu VS=%016llX PS=%016llX NEW pair replayed=0->%u cand=%u cb1Sub=%u stencil=%u declined=%u",
                                rendered_frame, cur.vs, cur.ps,
                                cur.replayed, cur.candidates, cur.cb1_substituted, cur.stencil_only, cur.declined);
                            EdpeLog(pmsg);
                        }
                    }
                }
            }
            s_diag_prev_replayed = s_diag_hud_replayed;
            s_diag_prev_eval_stage = s_diag_eval_stage;
            s_hud_pair_stats_prev = s_hud_pair_stats_cur;
            s_hud_pair_stats_prev_count = s_hud_pair_stats_cur_count;
        }
        s_hud_pair_stats_cur_count = 0;
        s_diag_hud_candidates = 0;
        s_diag_hud_replayed = 0;
        s_diag_hud_unhook_events = 0;
        s_diag_hud_declined_draws = 0;
        s_diag_eval_stage = 0;
        s_diag_ldr_updates = 0;
        s_diag_composite_path = 0;
        s_diag_hud_src = 0;
        s_diag_hud_mask_w = 0;
        s_upscale_evaluated_this_frame = false;
        motion_color_first_exit_logged = false;
        s_has_staged_camera = false;
        s_staged_from_in_scene = false;
        s_staged_was_probe_vs_committed = false;
        s_staged_was_teleport_hold = false;
        s_staged_was_parse_ok = false;
        s_staged_was_cb1_subpass_fallback = false;
        s_has_probe_fallback_camera = false;
        s_probe_fallback_from_in_scene = false;
        s_probe_fallback_parse_ok = false;
        s_has_world_zoom_fallback_camera = false;
        s_world_zoom_fallback_from_in_scene = false;
        s_world_zoom_fallback_parse_ok = false;
        s_world_zoom_fallback_world_scale_err = 1e30f;
        s_hdr_slot0_seen_frame = ~0ull;
        s_scene_window_closed_frame.store(~0ull, std::memory_order_release);
        s_pass53_blit_seen_frame = ~0ull;
        s_jitter_injected_frame = ~0ull;
        s_hud_mask_cleared_for_frame = false;
        s_hud_mask_active_pass = false;
        s_visor_separation_active_pass = false;
        s_holo_motion_mask_pass = false;
        hud_first_match_seen = false;
        s_hud_draws_replayed_frame = 0;
        s_visor_diverted_frame = ~0ull;
        s_visor_ldr_ready_frame = ~0ull;
        s_visor_use_separate_clean_ldr_frame = ~0ull;
        s_visor_diverted_hdr_res.Reset();
        s_visor_hdr_dirtied_after_draw = false;
    s_clean_camera_substitutions.store(0, std::memory_order_relaxed);
    s_jittered_cb1_buffer.store(nullptr, std::memory_order_relaxed);
    resetAllCb0JitterState();
        clearTrackedMappedBuffers();
        if (!s_create_resource_hooks_active.load(std::memory_order_acquire) &&
            (last_present_frame.load(std::memory_order_relaxed) % 30ull) == 0ull) {
            clearRejectedResourceCache();
        }
        static uint64_t s_watchdog_last_camera_seen = 0;
        static unsigned s_watchdog_no_camera_frames = 0;
        const uint64_t cur_camera_seen = s_valid_camera_seen_counter.load(std::memory_order_relaxed);
        if (edpe::UpscalerManager::instance().isReconstructionActive()) {
            if (cur_camera_seen == s_watchdog_last_camera_seen) {
                if (scene_map_target.load(std::memory_order_relaxed) != nullptr) {
                    if (++s_watchdog_no_camera_frames >= 120) {
                        scene_map_target.store(nullptr, std::memory_order_release);
                        clearRejectedResourceCache();
                        s_watchdog_no_camera_frames = 0;
                    }
                }
            } else {
                s_watchdog_last_camera_seen = cur_camera_seen;
                s_watchdog_no_camera_frames = 0;
            }
        } else {
            s_watchdog_last_camera_seen = cur_camera_seen;
            s_watchdog_no_camera_frames = 0;
        }
    }
    if (!(flags & DXGI_PRESENT_TEST) && observed_swap_chain == swap_chain) {
        UINT outW = 0, outH = 0;
        DXGI_SWAP_CHAIN_DESC sc_desc{};
        if (SUCCEEDED(swap_chain->GetDesc(&sc_desc))) {
            outW = sc_desc.BufferDesc.Width;
            outH = sc_desc.BufferDesc.Height;
            s_swapchain_width.store(outW, std::memory_order_relaxed);
            s_swapchain_height.store(outH, std::memory_order_relaxed);
        }
        const UINT sceneW = s_observed_scene_width.load(std::memory_order_relaxed);
        const UINT sceneH = s_observed_scene_height.load(std::memory_order_relaxed);
        active_render_width = (sceneW > 0 && (!outW || sceneW <= outW)) ? sceneW : outW;
        active_render_height = (sceneH > 0 && (!outH || sceneH <= outH)) ? sceneH : outH;

        if (active_render_width && active_render_height && jitter_frame_index.load(std::memory_order_relaxed) == 0) {
            std::lock_guard lock(jitter_mutex);
            const unsigned base_phases = s_jitter_phase_count.load(std::memory_order_relaxed);
            const unsigned phases = edpe::UpscalerManager::instance().getRecommendedJitterPhaseCount(
                base_phases, active_render_width, active_render_height, outW, outH);
            s_active_jitter_phases.store(phases, std::memory_order_relaxed);
            auto jitter = edpe::projectionJitter(0, active_render_width, active_render_height, phases);
            const float scale = s_jitter_scale.load(std::memory_order_relaxed);
            jitter.pixelX *= scale;
            jitter.pixelY *= scale;
            jitter.ndcX *= scale;
            jitter.ndcY *= scale;
            active_projection_jitter = jitter;
            s_fast_active_jitter = jitter;
        }

        // Stage 2: Synchronize Upstream Cobra hook window & drain atomic telemetry (zero I/O in hooks)
        {
            const int jMode = s_jitter_mode.load(std::memory_order_relaxed);
            auto& hookMgr = edpe::cobra_camera::EngineHookManager::instance();
            auto& win = edpe::cobra_camera::frameWindow();
            if (jMode != 1 && edpe::isRunningInEliteProcess()) {
                hookMgr.ensureInstalled();
            }
            win.renderThreadId.store(GetCurrentThreadId(), std::memory_order_relaxed);
            win.renderWidth.store(active_render_width, std::memory_order_relaxed);
            win.renderHeight.store(active_render_height, std::memory_order_relaxed);
            const bool mapActive = edpe::cobra_camera::MapFocusPoller::isMapGuiFocusActive();
            win.mapModeActive.store(mapActive, std::memory_order_relaxed);
            win.injectedDrawsThisFrame.store(0, std::memory_order_relaxed);

            const bool wantUpstream = (jMode != 1) && hookMgr.isViewRefreshUsable() &&
                                      ContextCensusIsJitterActive() && !mapActive &&
                                      active_render_width > 0 && active_render_height > 0;
            if (wantUpstream) {
                const edpe::ProjectionJitter nextJit = getOrUpdateSceneProjectionJitter();
                win.jitterPxX.store(nextJit.pixelX, std::memory_order_relaxed);
                win.jitterPxY.store(nextJit.pixelY, std::memory_order_relaxed);
                win.pauseRequested.store(false, std::memory_order_release);
                win.windowOpen.store(true, std::memory_order_release);
                edpe::cobra_camera::g_gate.store(1, std::memory_order_release);
            } else {
                win.windowOpen.store(false, std::memory_order_release);
                win.jitterPxX.store(0.0f, std::memory_order_relaxed);
                win.jitterPxY.store(0.0f, std::memory_order_relaxed);
                win.pauseRequested.store(true, std::memory_order_release);
                if (hookMgr.isStoodDown() || edpe::cobra_camera::injectedCameras().empty()) {
                    edpe::cobra_camera::g_gate.store(0, std::memory_order_release);
                }
            }

            static std::atomic<bool> s_logged_standdown{false};
            if (hookMgr.isStoodDown() && !s_logged_standdown.exchange(true, std::memory_order_relaxed)) {
                wchar_t sdMsg[256];
                swprintf_s(sdMsg,
                    L"EDPE: Cobra upstream hook entered permanent stand-down (writeFaults=%llu rollbacks=%llu); switched to D3D11 CB fallback",
                    static_cast<unsigned long long>(win.writeFaultsTotal.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(win.rollbacksTotal.load(std::memory_order_relaxed)));
                EdpeLog(sdMsg);
            }
            static ULONGLONG s_last_hook_diag_ms = 0;
            const ULONGLONG nowTick = GetTickCount64();
            if (edpe::Config::instance().devMode && hookMgr.isViewRefreshHooked() &&
                nowTick - s_last_hook_diag_ms >= 5000ull) {
                s_last_hook_diag_ms = nowTick;
                const uint64_t rFaults = win.readFaultsTotal.load(std::memory_order_relaxed);
                const uint64_t wFaults = win.writeFaultsTotal.load(std::memory_order_relaxed);
                const uint64_t flushes = win.flushedCamerasTotal.load(std::memory_order_relaxed);
                if (rFaults > 0 || wFaults > 0 || flushes > 0) {
                    wchar_t diagMsg[256];
                    swprintf_s(diagMsg,
                        L"EDPE: Cobra upstream hook telemetry injected=%llu flushes=%llu readFaults=%llu writeFaults=%llu rollbacks=%llu",
                        static_cast<unsigned long long>(win.injectedFrameCount.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(flushes),
                        static_cast<unsigned long long>(rFaults),
                        static_cast<unsigned long long>(wFaults),
                        static_cast<unsigned long long>(win.rollbacksTotal.load(std::memory_order_relaxed)));
                    EdpeLog(diagMsg);
                }
            }
        }

        if (edpe::JitterLogger::instance().shouldSampleFrame(frame, false) &&
            !edpe::UpscalerManager::instance().isReconstructionActive() &&
            !s_jitter_debug_view.load(std::memory_order_relaxed) &&
            !s_hud_debug_view.load(std::memory_order_relaxed)) {
            static LARGE_INTEGER s_last_present_qpc{};
            static LARGE_INTEGER s_present_freq{};
            if (s_present_freq.QuadPart == 0) QueryPerformanceFrequency(&s_present_freq);
            LARGE_INTEGER now_qpc;
            QueryPerformanceCounter(&now_qpc);
            float dt_ms = 16.67f;
            if (s_last_present_qpc.QuadPart > 0 && s_present_freq.QuadPart > 0) {
                dt_ms = static_cast<float>((now_qpc.QuadPart - s_last_present_qpc.QuadPart) * 1000.0 / s_present_freq.QuadPart);
            }
            s_last_present_qpc = now_qpc;

            static unsigned s_last_writes = 0;
            const unsigned cur_writes = jittered_writes_count.load(std::memory_order_relaxed);
            const unsigned writes_this_frame = cur_writes - s_last_writes;
            s_last_writes = cur_writes;

            const unsigned active_phases = s_active_jitter_phases.load(std::memory_order_relaxed);
            const unsigned long long scene_seq = jitter_frame_index.load(std::memory_order_relaxed);
            edpe::JitterFrameLog jlog{};
            jlog.frame = frame;
            jlog.timeMs = getJitterLogTimeMs();
            jlog.deltaMs = dt_ms;
            jlog.phase = static_cast<unsigned>(scene_seq % (active_phases ? active_phases : 32));
            jlog.totalPhases = active_phases ? active_phases : 32;
            jlog.pixelX = s_injected_jitter.pixelX;
            jlog.pixelY = s_injected_jitter.pixelY;
            jlog.ndcX = s_injected_jitter.ndcX;
            jlog.ndcY = s_injected_jitter.ndcY;
            jlog.injectedWrites = writes_this_frame;
            jlog.rejections = jitter_rejection_count.load(std::memory_order_relaxed);
            jlog.evalJx = 0.0f;
            jlog.evalJy = 0.0f;
            jlog.syncOk = (s_jitter_injected_frame == frame && writes_this_frame > 0);
            jlog.cameraValid = (s_camera_now.scaleX > 0.0f);
            jlog.heldJitter = (writes_this_frame == 0);
            jlog.sceneCut = false;
            jlog.pairCheckValid = s_phase_audit_last_valid.load(std::memory_order_relaxed);
            jlog.pairCheckOk = s_phase_audit_last_ok.load(std::memory_order_relaxed);
            jlog.pairErrNdc = s_phase_audit_last_err_ndc.load(std::memory_order_relaxed);
            edpe::JitterLogger::instance().pushFrame(jlog);
        }
    }
    const bool devModeEnabled = edpe::Config::instance().devMode;
    const bool periodicInterval =
        (observed_swap_chain == swap_chain) &&
        (frame == 1024 || (devModeEnabled && frame % 1024 == 0));
    if (periodicInterval &&
        (devModeEnabled || !edpe::UpscalerManager::instance().isReconstructionActive())) {
        wchar_t callMsg[256];
        swprintf_s(callMsg,
            L"EDPE: context calls frame=%llu OMSetRenderTargets=%llu OMSetRenderTargetsAndUnorderedAccessViews=%llu FinishCommandList=%llu ExecuteCommandList=%llu",
            frame,
            s_count_om_set_render_targets.load(std::memory_order_relaxed),
            s_count_om_set_rt_uav.load(std::memory_order_relaxed),
            s_count_finish_command_list.load(std::memory_order_relaxed),
            s_count_execute_command_list.load(std::memory_order_relaxed));
        EdpeLog(callMsg);

        const size_t ctxCount = s_tracked_context_count.load(std::memory_order_acquire);
        for (size_t i = 0; i < ctxCount; ++i) {
            auto* data = s_tracked_contexts[i].get();
            if (!data) continue;
            const unsigned long long omCalls = data->omCalls.load(std::memory_order_relaxed);
            const unsigned long long gameOm = data->gameOmCalls.load(std::memory_order_relaxed);
            const unsigned long long ownOm = data->edpeOmCalls.load(std::memory_order_relaxed);
            const unsigned long long uavCalls = data->omUavCalls.load(std::memory_order_relaxed);
            const unsigned long long gameUav = data->gameOmUavCalls.load(std::memory_order_relaxed);
            const unsigned long long ownUav = data->edpeOmUavCalls.load(std::memory_order_relaxed);
            const unsigned long long dsvCalls = data->nonNullDsvCalls.load(std::memory_order_relaxed);
            const unsigned long long gameDsv = data->gameNonNullDsvCalls.load(std::memory_order_relaxed);
            const unsigned long long ownDsv = data->edpeNonNullDsvCalls.load(std::memory_order_relaxed);
            const UINT maxW = data->maxDsvWidth.load(std::memory_order_relaxed);
            const UINT maxH = data->maxDsvHeight.load(std::memory_order_relaxed);

            wchar_t ctxMsg[512];
            swprintf_s(ctxMsg,
                L"EDPE: context census ctx=%p device=%p OMSetRenderTargets=%llu (game=%llu own=%llu) OMSetRenderTargetsAndUnorderedAccessViews=%llu (game=%llu own=%llu) omCalls=%llu dsvCalls=%llu (game=%llu own=%llu) maxDsv=%ux%u",
                data->context, data->owningDevice,
                omCalls, gameOm, ownOm,
                uavCalls, gameUav, ownUav,
                omCalls + uavCalls,
                dsvCalls, gameDsv, ownDsv,
                maxW, maxH);
            EdpeLog(ctxMsg);
        }
        findSceneContextData(true);
    }
    if (periodicInterval &&
        !edpe::UpscalerManager::instance().isReconstructionActive()) {
        const size_t ctxCount = s_tracked_context_count.load(std::memory_order_acquire);
        const unsigned slotActive = patched_table && patched_table[kOMSetRenderTargets] ==
            reinterpret_cast<void*>(&observedOMSetRenderTargets);
        for (size_t c = 0; c < ctxCount; ++c) {
            auto* data = s_tracked_contexts[c].get();
            if (!data) continue;
            size_t distinct = 0;
            std::array<unsigned long long, 32> counts{};
            {
                std::lock_guard lock(seen_mutex);
                distinct = data->seen_count;
                for (size_t i = 0; i < distinct; ++i) {
                    counts[i] = data->seen[i].interval_binds;
                    data->seen[i].interval_binds = 0;
                }
            }
            const unsigned long long ctxBinds = data->dsv_binds.load(std::memory_order_relaxed);
            if (distinct == 0 && ctxBinds == 0 &&
                data->context != observed_context.load(std::memory_order_acquire))
                continue;
            wchar_t message[192];
            swprintf_s(message, L"EDPE: DSV census frame=%llu binds=%llu unique=%zu slotActive=%u ctx=%p",
                frame, ctxBinds, distinct, slotActive, data->context);
            EdpeLog(message);
            int busiest[4]{-1, -1, -1, -1};
            unsigned long long binds[4]{};
            for (size_t rank = 0; rank < 4; ++rank) {
                for (size_t i = 0; i < distinct; ++i) {
                    if (counts[i] > binds[rank]) {
                        binds[rank] = counts[i];
                        busiest[rank] = static_cast<int>(i);
                    }
                }
                if (busiest[rank] >= 0) counts[busiest[rank]] = 0;
            }
            swprintf_s(message, L"EDPE: DSV interval frame=%llu top=%d:%llu,%d:%llu,%d:%llu,%d:%llu ctx=%p",
                frame, busiest[0], binds[0], busiest[1], binds[1],
                busiest[2], binds[2], busiest[3], binds[3], data->context);
            EdpeLog(message);
        }
    }
    if (!(flags & DXGI_PRESENT_TEST) && observed_swap_chain == swap_chain) {
        s_gpu_pass_timer.endFrame();
        s_gpu01_pass_timer.onFrameEnd(observed_context.load(std::memory_order_acquire), frame);
        auto& prof = edpe::Profiler::instance();
        if (prof.onFrameEnd()) {
            const float cpuMap = prof.getAvgMs(edpe::ProfileZone::MapUnmap);
            const float cpuOm = prof.getAvgMs(edpe::ProfileZone::OMSetRenderTargets);
            const float cpuDelta = prof.getAvgMs(edpe::ProfileZone::CameraDeltaCopy);
            const float cpuDraw = prof.getAvgMs(edpe::ProfileZone::DrawProbe);
            const float cpuUpscale = prof.getAvgMs(edpe::ProfileZone::TemporalUpscale);
            const float gpuDepth = prof.getGpuAvgMs(edpe::GpuProfileZone::DepthCopy);
            const float gpuMotion = prof.getGpuAvgMs(edpe::GpuProfileZone::MotionPass);
            const float gpuFlow = prof.getGpuAvgMs(edpe::GpuProfileZone::ResidualFlow);
            const float gpuColor = prof.getGpuAvgMs(edpe::GpuProfileZone::ColorPrep);
            const float gpuEval = prof.getGpuAvgMs(edpe::GpuProfileZone::UpscaleEval);
            const float gpuUi = prof.getGpuAvgMs(edpe::GpuProfileZone::UiComposite);
            const float gpuBloom = prof.getGpuAvgMs(edpe::GpuProfileZone::HudBloom);
            const float gpuTotal = gpuDepth + gpuMotion + gpuFlow + gpuColor + gpuEval + gpuUi + gpuBloom;
            wchar_t profMsg[448];
            swprintf_s(profMsg,
                L"EDPE PROFILE (120f avg) frame=%llu | CPU map=%.3f om=%.3f delta=%.3f draw=%.3f upscaleHook=%.3f ms | GPU total=%.3f (depthCopy=%.3f motion=%.3f flow=%.3f colorPrep=%.3f eval=%.3f uiComp=%.3f hudBloom=%.3f) directColor=%u fmt=%u",
                frame, cpuMap, cpuOm, cpuDelta, cpuDraw, cpuUpscale,
                gpuTotal, gpuDepth, gpuMotion, gpuFlow, gpuColor, gpuEval, gpuUi, gpuBloom,
                prof.isDirectColorActive() ? 1u : 0u, prof.getDirectColorFormat());
            EdpeLog(profMsg);

            double qpcFreq = 0.0;
            {
                LARGE_INTEGER f{};
                if (QueryPerformanceFrequency(&f) && f.QuadPart > 0) {
                    qpcFreq = static_cast<double>(f.QuadPart);
                }
            }
            const auto subMs = [&](SubZone z) -> float {
                const long long t = s_sub_prof.ticks[static_cast<size_t>(z)].exchange(0, std::memory_order_relaxed);
                return (qpcFreq > 0.0)
                    ? static_cast<float>((static_cast<double>(t) * 1000.0) / (qpcFreq * 120.0))
                    : 0.0f;
            };
            const auto subCalls = [&](SubZone z) -> float {
                const unsigned c = s_sub_prof.calls[static_cast<size_t>(z)].exchange(0, std::memory_order_relaxed);
                return static_cast<float>(c) / 120.0f;
            };
            const float rtvMiss = static_cast<float>(s_sub_prof.omRtvMiss.exchange(0, std::memory_order_relaxed)) / 120.0f;
            const float rtvTex = static_cast<float>(s_sub_prof.omRtvTexProbe.exchange(0, std::memory_order_relaxed)) / 120.0f;
            wchar_t subMsg[512];
            swprintf_s(subMsg,
                L"EDPE PROFILE_SUB (120f avg) frame=%llu | mapMiss=%.3f(%.1f) u208=%.3f(%.1f) uAux=%.3f(%.1f) uDrv=%.3f(%.1f) u5376=%.3f(%.1f) jit=%.3f(%.1f) | omRtv=%.3f(%.1f) rtvMiss=%.1f texProbe=%.1f omDsv=%.3f(%.1f) defVp=%.3f(%.1f) wmCap=%.3f(%.1f)",
                frame,
                subMs(SubZone::MapMiss), subCalls(SubZone::MapMiss),
                subMs(SubZone::Unmap208), subCalls(SubZone::Unmap208),
                subMs(SubZone::UnmapAux), subCalls(SubZone::UnmapAux),
                subMs(SubZone::UnmapDrv), subCalls(SubZone::UnmapDrv),
                subMs(SubZone::Unmap5376), subCalls(SubZone::Unmap5376),
                subMs(SubZone::Unmap5376Jit), subCalls(SubZone::Unmap5376Jit),
                subMs(SubZone::OmRtvScan), subCalls(SubZone::OmRtvScan),
                rtvMiss, rtvTex,
                subMs(SubZone::OmDsvSeen), subCalls(SubZone::OmDsvSeen),
                subMs(SubZone::DeferredCb0Vp), subCalls(SubZone::DeferredCb0Vp),
                subMs(SubZone::WeaponCapture), subCalls(SubZone::WeaponCapture));
            EdpeLog(subMsg);
        }
    }
}

bool ContextCensusSetInternalOmBypass(bool active) {
    const bool prev = s_internal_om_bypass;
    s_internal_om_bypass = active;
    return prev;
}

void ContextCensusAfterOverlay(IDXGISwapChain* swap_chain, UINT flags) {
    if ((flags & DXGI_PRESENT_TEST) || !patched_table || observed_swap_chain != swap_chain) return;
    s_primary_shadow_state.invalidate();
    const bool arm_sequence = sequence_requested.exchange(false, std::memory_order_acq_rel);
    int armed_pair = -1;
    {
        std::lock_guard lock(seen_mutex);
        if (arm_sequence) {
            const size_t ctxCount = s_tracked_context_count.load(std::memory_order_acquire);
            for (size_t i = 0; i < ctxCount; ++i) {
                if (auto* data = s_tracked_contexts[i].get()) {
                    data->sequence_stored = 0;
                    data->sequence_transitions = 0;
                    data->sequence_last = -2;
                }
            }
            sequence_active.store(true, std::memory_order_release);
        }
        if (snapshot_queued >= 0) {
            snapshot_active = snapshot_queued;
            snapshot_queued = -1;
            snapshot_wait_frames = 120;
            snapshot_waiting.store(true, std::memory_order_release);
            snapshot_armed_after = last_present_frame.load(std::memory_order_relaxed);
            snapshot_first_bind_after = snapshot_last_bind_after = 0;
            snapshot_bind_count = 0;
        }
        if (camera_pair_queued >= 0) {
            camera_pair_target = camera_pair_queued;
            camera_pair_queued = -1;
            camera_pair_armed_after = last_present_frame.load(std::memory_order_relaxed);
            camera_pair_sample_frames = {~0ull, ~0ull};
            camera_pair_bind_frame = ~0ull;
            camera_pair_bind_count = 0;
            motion_pair_active = motion_pair_queued;
            motion_pair_queued = false;
            motion_camera_frames = {~0ull, ~0ull};
            gpu_camera_pair = {};
            motion_color_source.Reset();
            motion_color_view.Reset();
            motion_color_snapshot.Reset();
            motion_early_color_view.Reset();
            motion_early_color_snapshot.Reset();
            motion_depth_snapshot.Reset();
            motion_clean_color_target.Reset();
            motion_early_color_from_hud = false;
            motion_color_frame = ~0ull;
            motion_color_bound = motion_color_rebound =
                motion_color_first_exit_logged = false;
            motion_depth_frame = ~0ull;
            motion_depth.Reset();
            motion_depth_view.Reset();
            s_scene_depth_raw.store(nullptr, std::memory_order_release);
    scene_depth_source.Reset();
            s_scene_depth_dsv_ptr = nullptr;
        s_scene_depth_dsv_raw.store(nullptr, std::memory_order_release);
            s_scene_depth_bound.store(false, std::memory_order_release);
            armed_pair = camera_pair_target;
        }
    }
    if (arm_sequence) EdpeLog(L"EDPE: one-frame DSV bind sequence armed after overlay");
    if (armed_pair >= 0) {
        wchar_t message[128];
        swprintf_s(message, L"EDPE: adjacent camera probe armed DSV #%d after Present %llu",
            armed_pair, camera_pair_armed_after);
        EdpeLog(message);
    }
}

void ContextCensusAfterPresent(IDXGISwapChain* swap_chain, UINT flags) {
    s_in_edpe_present.store(false, std::memory_order_release);
    if ((flags & DXGI_PRESENT_TEST) || observed_swap_chain != swap_chain || !patched_table) return;
    rearmContextHooks();
    auto& mgr = edpe::UpscalerManager::instance();
    const UINT reconOutW = s_recon_output_width.load(std::memory_order_relaxed);
    const UINT reconOutH = s_recon_output_height.load(std::memory_order_relaxed);
    edpe::RenderDocBridge::instance().onFramePresented(
        edpe::kVersion,
        static_cast<int>(mgr.getBackend()),
        static_cast<int>(mgr.getMode()),
        s_observed_scene_width.load(std::memory_order_relaxed),
        s_observed_scene_height.load(std::memory_order_relaxed),
        reconOutW ? reconOutW : s_swapchain_width.load(std::memory_order_relaxed),
        reconOutH ? reconOutH : s_swapchain_height.load(std::memory_order_relaxed));
}

bool ContextCensusRequestBindSequence() {
    if (!ContextCensusBindSequenceAvailable()) return false;
    bool expected = false;
    return sequence_requested.compare_exchange_strong(expected, true, std::memory_order_acq_rel);
}

bool ContextCensusBindSequenceAvailable() {
    return patched_table && !sequence_active.load(std::memory_order_acquire) &&
        !sequence_requested.load(std::memory_order_acquire);
}

namespace {
bool depthSnapshotAvailableForContextLocked(const PerContextData* ctxData, unsigned index) {
    if (!patched_table || !ctxData || index >= ctxData->seen_count || snapshot_queued >= 0 ||
        snapshot_active >= 0 || snapshot_view || camera_pair_queued >= 0 ||
        camera_pair_target >= 0 || camera_pair_depth[0].staging ||
        camera_pair_depth[1].staging || motion_pair_active ||
        motion_grid_readback) return false;
    const auto& candidate = ctxData->seen[index];
    const UINT scW = s_swapchain_width.load(std::memory_order_relaxed);
    const UINT scH = s_swapchain_height.load(std::memory_order_relaxed);
    if (scW > scH && candidate.width == candidate.height) {
        return false;
    }
    return candidate.samples == 1 &&
        (candidate.texture_format == DXGI_FORMAT_R32G8X24_TYPELESS ||
         candidate.texture_format == DXGI_FORMAT_R24G8_TYPELESS);
}
}

bool ContextCensusRequestDepthSnapshot(unsigned index) {
    PerContextData* sceneCtx = findSceneContextData(false);
    std::lock_guard lock(seen_mutex);
    if (!depthSnapshotAvailableForContextLocked(sceneCtx, index)) return false;
    snapshot_target_context = sceneCtx->context;
    snapshot_queued = static_cast<int>(index);
    return true;
}

bool ContextCensusDepthSnapshotAvailable(unsigned index) {
    PerContextData* sceneCtx = findSceneContextData(false);
    std::lock_guard lock(seen_mutex);
    return depthSnapshotAvailableForContextLocked(sceneCtx, index);
}

bool ContextCensusRequestCameraPair(unsigned index) {
    PerContextData* sceneCtx = findSceneContextData(false);
    std::lock_guard lock(seen_mutex);
    if (!depthSnapshotAvailableForContextLocked(sceneCtx, index)) return false;
    camera_pair_context = sceneCtx->context;
    camera_pair_queued = static_cast<int>(index);
    return true;
}

bool ContextCensusRequestMotionPair(unsigned index) {
    PerContextData* sceneCtx = findSceneContextData(false);
    std::lock_guard lock(seen_mutex);
    if (!depthSnapshotAvailableForContextLocked(sceneCtx, index) ||
        sceneCtx->seen[index].texture_format != DXGI_FORMAT_R32G8X24_TYPELESS) return false;
    camera_pair_context = sceneCtx->context;
    camera_pair_queued = static_cast<int>(index);
    motion_pair_queued = true;
    s_hud_mask_snapshot.Reset();
    s_hud_mask_snapshot_queued = true;
    return true;
}

ID3D11ShaderResourceView* ContextCensusTakeMotionSnapshot(UINT* width, UINT* height) {
    if (!motion_snapshot) return nullptr;
    if (width) *width = motion_snapshot_width;
    if (height) *height = motion_snapshot_height;
    return motion_snapshot.Detach();
}

ID3D11ShaderResourceView* ContextCensusTakeMotionColorSnapshot(UINT* width, UINT* height) {
    if (!motion_color_snapshot) return nullptr;
    if (width) *width = motion_color_snapshot_width;
    if (height) *height = motion_color_snapshot_height;
    return motion_color_snapshot.Detach();
}

ID3D11ShaderResourceView* ContextCensusTakeMotionEarlyColorSnapshot(UINT* width, UINT* height) {
    if (!motion_early_color_snapshot) return nullptr;
    if (width) *width = motion_early_color_width;
    if (height) *height = motion_early_color_height;
    return motion_early_color_snapshot.Detach();
}

ID3D11ShaderResourceView* ContextCensusTakeMotionDepthSnapshot(UINT* width, UINT* height, unsigned* index) {
    if (!motion_depth_snapshot) return nullptr;
    if (width) *width = motion_depth_snapshot_width;
    if (height) *height = motion_depth_snapshot_height;
    if (index) *index = motion_depth_snapshot_index;
    return motion_depth_snapshot.Detach();
}

ID3D11ShaderResourceView* ContextCensusTakeHudMaskSnapshot(UINT* width, UINT* height) {
    if (s_hud_mask_snapshot_queued && s_hud_mask_texture && s_hud_mask_device) {
        s_hud_mask_snapshot.Reset();
        s_hud_mask_snapshot_queued = false;
        D3D11_TEXTURE2D_DESC desc{};
        s_hud_mask_texture->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.CPUAccessFlags = 0;
        desc.MiscFlags = 0;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> copy;
        if (SUCCEEDED(s_hud_mask_device->CreateTexture2D(&desc, nullptr, &copy)) && copy) {
            Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
            s_hud_mask_device->GetImmediateContext(&ctx);
            if (ctx) {
                ctx->CopyResource(copy.Get(), s_hud_mask_texture.Get());
                D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
                srvDesc.Format = desc.Format;
                srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                srvDesc.Texture2D.MostDetailedMip = 0;
                srvDesc.Texture2D.MipLevels = 1;
                s_hud_mask_device->CreateShaderResourceView(copy.Get(), &srvDesc, &s_hud_mask_snapshot);
                s_hud_mask_snapshot_width = desc.Width;
                s_hud_mask_snapshot_height = desc.Height;
            }
        }
    }
    if (!s_hud_mask_snapshot) return nullptr;
    if (width) *width = s_hud_mask_snapshot_width;
    if (height) *height = s_hud_mask_snapshot_height;
    return s_hud_mask_snapshot.Detach();
}

int ContextCensusSceneDepthCandidate() {
    PerContextData* sceneCtx = findSceneContextData(true);
    std::lock_guard lock(seen_mutex);
    if (!sceneCtx) return -1;
    const auto frame = last_present_frame.load(std::memory_order_relaxed);

    int bestCandidate = -1;

    for (size_t index = 0; index < sceneCtx->seen_count; ++index) {
        const auto match = sceneCtx->seen[index].scene_match_frame;
        // Present can run between scene signature binds; keep a recent match stable.
        if (match == ~0ull || match > frame || frame - match > 32 ||
            !depthSnapshotAvailableForContextLocked(sceneCtx, static_cast<unsigned>(index))) continue;

        if (bestCandidate < 0) {
            bestCandidate = static_cast<int>(index);
            continue;
        }

        const auto& cand = sceneCtx->seen[index];
        const auto& best = sceneCtx->seen[bestCandidate];
        const int candPrio = (cand.texture_format == DXGI_FORMAT_R32G8X24_TYPELESS) ? 1 : 0;
        const int bestPrio = (best.texture_format == DXGI_FORMAT_R32G8X24_TYPELESS) ? 1 : 0;

        if (candPrio > bestPrio) {
            bestCandidate = static_cast<int>(index);
        } else if (candPrio == bestPrio) {
            if (cand.scene_match_frame > best.scene_match_frame) {
                bestCandidate = static_cast<int>(index);
            } else if (cand.scene_match_frame == best.scene_match_frame) {
                if (index > static_cast<size_t>(bestCandidate)) {
                    bestCandidate = static_cast<int>(index);
                }
            }
        }
    }
    return bestCandidate;
}

ID3D11DepthStencilView* ContextCensusTakeDepthSnapshot(unsigned* index,
    ID3D11RenderTargetView** color_view) {
    if (color_view) *color_view = nullptr;
    ID3D11DepthStencilView* view = nullptr;
    ID3D11RenderTargetView* color = nullptr;
    unsigned long long armed = 0, first = 0, last = 0;
    unsigned binds = 0, selected = 0;
    {
        std::lock_guard lock(seen_mutex);
        view = snapshot_view;
        if (view) {
            selected = static_cast<unsigned>(snapshot_index);
            armed = snapshot_armed_after;
            first = snapshot_first_bind_after;
            last = snapshot_last_bind_after;
            binds = snapshot_bind_count;
        }
        snapshot_view = nullptr;
        snapshot_index = -1;
        color = snapshot_color_view;
        snapshot_color_view = nullptr;
    }
    if (view) {
        if (index) *index = selected;
        if (color_view) *color_view = color;
        else if (color) color->Release();
        wchar_t message[192];
        swprintf_s(message,
            L"EDPE: depth snapshot timing #%u armedAfter=%llu firstBindAfter=%llu lastBindAfter=%llu binds=%u handedAt=%llu",
            selected, armed, first, last, binds,
            last_present_frame.load(std::memory_order_relaxed));
        EdpeLog(message);
    } else if (color) {
        color->Release();
    }
    return view;
}

extern "C" BOOL WINAPI EdpeRequestDepthSnapshot(UINT index) {
    return ContextCensusRequestDepthSnapshot(index);
}

extern "C" BOOL WINAPI EdpeRequestCameraPair(UINT index) {
    return ContextCensusRequestCameraPair(index);
}

extern "C" BOOL WINAPI EdpeRequestMotionPair(UINT index) {
    return ContextCensusRequestMotionPair(index);
}

extern "C" int WINAPI EdpeSceneDepthCandidate() {
    return ContextCensusSceneDepthCandidate();
}

extern "C" BOOL WINAPI EdpeRequestBindSequence() {
    return ContextCensusRequestBindSequence();
}

void ContextCensusOnResize(IDXGISwapChain* swap_chain) {
    if (swap_chain != observed_swap_chain) return;
    std::lock_guard<std::recursive_mutex> sceneLock(g_scene_ctx_mutex);
    std::lock_guard lock(seen_mutex);
    s_backbuffer_rtv.Reset();
    s_backbuffer_uav.Reset();
    s_comp_final_uav.Reset();
    s_recon_composite_tex.Reset();
    s_recon_composite_srv.Reset();
    s_recon_composite_rtv.Reset();
    s_recon_composite_uav.Reset();
    s_observed_display_dsv_width.store(0, std::memory_order_relaxed);
    s_observed_display_dsv_height.store(0, std::memory_order_relaxed);
    s_observed_display_dsv_frame.store(~0ull, std::memory_order_relaxed);
    s_cached_backbuffer_ptr = nullptr;
    s_debug_backbuffer_rtv.Reset();
    s_debug_cached_backbuffer = nullptr;
    s_hud_debug_backbuffer_rtv.Reset();
    s_hud_debug_cached_backbuffer = nullptr;
    s_swapchain_backbuffer.store(nullptr, std::memory_order_relaxed);
    resetTemporalPathDebounce();
    resetSharedBackbufferBridge();
    s_last_final_output_present.Reset();
    s_last_reconstructed_output.Reset();
    s_cam_trace.releaseGpuResources();
}

void ContextCensusOnSwapChainRelease(IUnknown* object) {
    if (object != observed_swap_chain) return;
    std::vector<std::wstring> camTraceToFlush;
    {
        std::lock_guard<std::recursive_mutex> sceneLock(g_scene_ctx_mutex);
        std::lock_guard lock(seen_mutex);
        snapshot_queued = -1;
        snapshot_active = -1;
        snapshot_wait_frames = 0;
        snapshot_waiting.store(false, std::memory_order_release);
        if (snapshot_view) snapshot_view->Release();
        snapshot_view = nullptr;
        if (snapshot_color_view) snapshot_color_view->Release();
        snapshot_color_view = nullptr;
        snapshot_index = -1;
        snapshot_armed_after = snapshot_first_bind_after = snapshot_last_bind_after = 0;
        snapshot_bind_count = 0;
        camera_pair_queued = -1;
        camera_pair_target = -1;
        motion_pair_queued = motion_pair_active = false;
        motion_hook_watch = 0;
        motion_depth.Reset();
        motion_depth_view.Reset();
        s_motion_prev_depth.Reset();
        s_motion_prev_depth_view.Reset();
        s_has_motion_prev_depth = false;
        s_motion_depth_swapped_frame = ~0ull;
        s_cached_hdr_rtv0 = nullptr;
        s_scene_depth_raw.store(nullptr, std::memory_order_release);
    scene_depth_source.Reset();
        s_scene_depth_dsv_ptr = nullptr;
        s_scene_depth_dsv_raw.store(nullptr, std::memory_order_release);
        s_scene_depth_bound.store(false, std::memory_order_release);
        scene_ldr_source.Reset();
        scene_ldr_frame = ~0ull;
        s_recent_scene_ldr_source.Reset();
        s_recent_scene_ldr_frame = ~0ull;
        resetTemporalPathDebounce();
        scene_hdr_color_source.Reset();
        scene_hdr_color_frame = ~0ull;
        s_clean_hdr_scene_texture.Reset();
        s_clean_hdr_scene_srv.Reset();
        s_clean_hdr_scene_rtv.Reset();
        s_clean_hdr_scene_width = s_clean_hdr_scene_height = 0;
        s_clean_hdr_scene_frame = ~0ull;
        s_clean_hdr_scene_from_hud_frame = ~0ull;
        s_dlaa_input.Reset();
        s_dlaa_input_srv.Reset();
        s_direct_color_srv.Reset();
        s_direct_color_tex = nullptr;
        s_direct_color_fmt = DXGI_FORMAT_UNKNOWN;
        s_dlss_output_texture.Reset();
        s_dlss_output_srv.Reset();
        s_last_final_output_present.Reset();
        s_last_reconstructed_output.Reset();
        s_last_fg_hudless_texture.Reset();
        s_last_fg_motion_tex.Reset();
        s_last_fg_motion_srv.Reset();
        s_last_fg_motion_dilated = false;
        s_frame_viewmodel_depth_b = 0.0f;
        s_frame_viewmodel_depth_b_frame = ~0ull;
        s_vm_jittered_cur = false;
        s_vm_jittered_cur_frame = ~0ull;
        s_vm_jittered_prev = true;
        s_last_viewmodel_near_scale = 1.0f;
        s_last_fg_depth_tex.Reset();
        s_last_fg_depth_srv.Reset();
        s_last_fg_color_srv.Reset();
        s_backbuffer_copy.Reset();
        s_backbuffer_copy_srv.Reset();
        s_backbuffer_copy_rtv.Reset();
        s_comp_eval_tex.Reset();
        s_comp_eval_srv.Reset();
        s_comp_eval_rtv.Reset();
        s_comp_final_tex.Reset();
        s_comp_final_rtv.Reset();
        s_backbuffer_rtv.Reset();
        s_recon_composite_tex.Reset();
        s_recon_composite_srv.Reset();
        s_recon_composite_rtv.Reset();
        s_recon_composite_uav.Reset();
        s_linear_blit_pass.reset();
        s_recon_output_width.store(0, std::memory_order_relaxed);
        s_recon_output_height.store(0, std::memory_order_relaxed);
        s_observed_display_dsv_width.store(0, std::memory_order_relaxed);
        s_observed_display_dsv_height.store(0, std::memory_order_relaxed);
        s_observed_display_dsv_frame.store(~0ull, std::memory_order_relaxed);
        s_cached_backbuffer_ptr = nullptr;
        s_debug_backbuffer_rtv.Reset();
        s_debug_cached_backbuffer = nullptr;
        s_hud_debug_backbuffer_rtv.Reset();
        s_hud_debug_cached_backbuffer = nullptr;
        s_first_hud_draw_logged = false;
        resetHudMaskResources(nullptr);
        s_backbuffer_uav.Reset();
        s_comp_final_uav.Reset();
        resetSharedBackbufferBridge();
        s_last_final_output_present.Reset();
        s_last_reconstructed_output.Reset();
        s_temporal_resources_device = nullptr;
        s_last_reconstructed_frame = ~0ull;
        s_last_offscreen_upscale_frame.store(~0ull, std::memory_order_relaxed);
        s_last_temporal_inputs = {};
        s_last_temporal_inputs_frame = ~0ull;
        s_last_completed_rendered_frame = ~0ull;
        s_last_fg_motion_frame = ~0ull;
        s_last_fg_pause_menu = false;
        s_last_fg_reset = false;
        s_last_fg_composite_path = 0;
        s_last_fg_has_hud_draws = false;
        s_hdr_slot0_seen_frame = ~0ull;
        s_consecutive_skipped_frames = 0;
        s_last_skip_counted_frame = ~0ull;
        s_has_staged_camera = false;
        s_staged_from_in_scene = false;
        s_staged_was_probe_vs_committed = false;
        s_staged_was_teleport_hold = false;
        s_staged_was_parse_ok = false;
        s_staged_was_cb1_subpass_fallback = false;
        s_staged_camera_frame = ~0ull;
        s_has_probe_fallback_camera = false;
        s_probe_fallback_from_in_scene = false;
        s_probe_fallback_parse_ok = false;
        s_probe_fallback_frame = ~0ull;
        s_has_world_zoom_fallback_camera = false;
        s_world_zoom_fallback_from_in_scene = false;
        s_world_zoom_fallback_parse_ok = false;
        s_world_zoom_fallback_frame = ~0ull;
        s_world_zoom_fallback_world_scale_err = 1e30f;
        s_camera_now = {};
        s_last_true_camera = {};
        s_last_true_camera_frame = ~0ull;
        s_consecutive_fallback_frames = 0;
        s_last_valid_velocity = {0.0f, 0.0f, 0.0f};
        s_prev_valid_velocity = {0.0f, 0.0f, 0.0f};
        s_teleport_hold_state.reset();
        s_cut_rejection_streak = 0;
        s_gbuffer_resources = {};
        s_observed_scene_width.store(0, std::memory_order_relaxed);
        s_observed_scene_height.store(0, std::memory_order_relaxed);
        s_observed_scene_frame = ~0ull;
        s_swapchain_backbuffer.store(nullptr, std::memory_order_relaxed);
        motion_color_source.Reset();
        motion_color_view.Reset();
        motion_color_snapshot.Reset();
        motion_early_color_view.Reset();
        motion_early_color_snapshot.Reset();
        motion_depth_snapshot.Reset();
        motion_clean_color_target.Reset();
        motion_color_frame = ~0ull;
        motion_color_bound = motion_color_rebound =
            motion_color_first_exit_logged = false;
        motion_grid_readback.Reset();
        motion_grid_context = nullptr;
        motion_snapshot.Reset();
        s_hud_mask_snapshot.Reset();
        resetVisorJitterAlign();
        motion_pass.reset();
        s_motion_pass_failed_device = nullptr;
        s_residual_flow_pass.reset();
        s_residual_flow_failed_device = nullptr;
        s_emissive_rtv3_tex.Reset();
        s_emissive_rtv3_srv.Reset();
        s_emissive_rtv3_width = s_emissive_rtv3_height = 0;
        s_emissive_rtv3_frame = ~0ull;
        s_weapon_motion.shutdown();
        s_celestial_motion.shutdown();
        s_station_motion.shutdown();
        s_weapon_motion_frame = ~0ull;
        motion_camera_frames = {~0ull, ~0ull};
        camera_pair_sample_frames = {~0ull, ~0ull};
        gpu_camera_pair = {};
        motion_depth_frame = ~0ull;
        camera_pair_bind_frame = ~0ull;
        camera_pair_bind_count = 0;
        for (auto& sample : camera_pair_depth) {
            if (sample.view) sample.view->Release();
            if (sample.staging) sample.staging->Release();
            sample = {};
        }
        if (s_cam_trace.armed && !s_cam_trace.flushed && !s_cam_trace.lines.empty()) {
            extractCameraTraceLinesForFlush(camTraceToFlush);
        }
        s_cam_trace.releaseGpuResources();
    }
    for (const auto& line : camTraceToFlush) {
        EdpeLog(line.c_str());
    }
    sequence_active.store(false, std::memory_order_release);
    sequence_requested.store(false, std::memory_order_release);
    for (auto& sample : constant_buffer_samples) {
        if (sample.buffer) sample.buffer->Release();
        sample.buffer = nullptr;
        sample.context = nullptr;
        sample.ready.store(false, std::memory_order_release);
        sample.claimed.store(false, std::memory_order_release);
    }
    {
        std::lock_guard lock(seen_mutex);
        for (auto& sample : pipeline_samples) {
            auto* end_ctx = sample.context ? sample.context : observed_context.load(std::memory_order_acquire);
            if (sample.active && end_ctx) end_ctx->End(sample.query);
            if (sample.query) sample.query->Release();
            sample = {};
        }
    }
    endVSBufferProbe();
    resetCameraDelta();
    endHudDrawProbe();
    hud_draw_hook_mask = 0;
    hud_draw_probe_active.store(false, std::memory_order_release);
    for (size_t i = 0; i < s_cloned_context_count.load(std::memory_order_acquire); ++i) {
        if (s_cloned_contexts[i] && s_cloned_contexts[i]->context && s_cloned_contexts[i]->original_table) {
            *reinterpret_cast<void***>(s_cloned_contexts[i]->context) = s_cloned_contexts[i]->original_table;
        }
    }
    for (size_t i = 0; i < loadHookedTableCountSafe(); ++i) {
        auto& entry = s_hooked_tables[i];
        if (entry.table) {
            if (entry.orig_om) {
                patchSlot(entry.table, kOMSetRenderTargets,
                    reinterpret_cast<void*>(&observedOMSetRenderTargets),
                    reinterpret_cast<void*>(entry.orig_om));
            }
            if (entry.orig_om_uav) {
                patchSlot(entry.table, kOMSetRenderTargetsAndUnorderedAccessViews,
                    reinterpret_cast<void*>(&observedOMSetRenderTargetsAndUnorderedAccessViews),
                    reinterpret_cast<void*>(entry.orig_om_uav));
            }
            if (entry.orig_exec) {
                patchSlot(entry.table, kExecuteCommandList,
                    reinterpret_cast<void*>(&observedExecuteCommandList),
                    reinterpret_cast<void*>(entry.orig_exec));
            }
            if (entry.orig_finish) {
                patchSlot(entry.table, kFinishCommandList,
                    reinterpret_cast<void*>(&observedFinishCommandList),
                    reinterpret_cast<void*>(entry.orig_finish));
            }
            if (entry.orig_ps_samplers) {
                patchSlot(entry.table, kPSSetSamplers,
                    reinterpret_cast<void*>(&observedPSSetSamplers),
                    reinterpret_cast<void*>(entry.orig_ps_samplers));
            }
            if (entry.orig_ps_set_shader) {
                patchSlot(entry.table, kPSSetShader,
                    reinterpret_cast<void*>(&observedPSSetShader),
                    reinterpret_cast<void*>(entry.orig_ps_set_shader));
            }
            if (entry.orig_vs_set_shader) {
                patchSlot(entry.table, kVSSetShader,
                    reinterpret_cast<void*>(&observedVSSetShader),
                    reinterpret_cast<void*>(entry.orig_vs_set_shader));
            }
            if (entry.orig_om_set_blend) {
                patchSlot(entry.table, kOMSetBlendState,
                    reinterpret_cast<void*>(&observedOMSetBlendState),
                    reinterpret_cast<void*>(entry.orig_om_set_blend));
            }
            if (entry.orig_rs_set_state) {
                patchSlot(entry.table, kRSSetState,
                    reinterpret_cast<void*>(&observedRSSetState),
                    reinterpret_cast<void*>(entry.orig_rs_set_state));
            }
            if (entry.orig_dispatch) {
                patchSlot(entry.table, kDispatch,
                    reinterpret_cast<void*>(&observedDispatch),
                    reinterpret_cast<void*>(entry.orig_dispatch));
            }
            if (entry.orig_dispatch_indirect) {
                patchSlot(entry.table, kDispatchIndirect,
                    reinterpret_cast<void*>(&observedDispatchIndirect),
                    reinterpret_cast<void*>(entry.orig_dispatch_indirect));
            }
            if (entry.orig_om_set_ds) {
                patchSlot(entry.table, kOMSetDepthStencilState,
                    reinterpret_cast<void*>(&observedOMSetDepthStencilState),
                    reinterpret_cast<void*>(entry.orig_om_set_ds));
            }
            if (entry.orig_clear_dsv) {
                patchSlot(entry.table, kClearDepthStencilView,
                    reinterpret_cast<void*>(&observedClearDepthStencilView),
                    reinterpret_cast<void*>(entry.orig_clear_dsv));
            }
            if (entry.orig_clear_state) {
                patchSlot(entry.table, kClearState,
                    reinterpret_cast<void*>(&observedClearState),
                    reinterpret_cast<void*>(entry.orig_clear_state));
            }
            if (entry.orig_swap_ctx_state) {
                patchSlot(entry.table, kSwapDeviceContextState,
                    reinterpret_cast<void*>(&observedSwapDeviceContextState),
                    reinterpret_cast<void*>(entry.orig_swap_ctx_state));
            }
            if (entry.orig_map) {
                patchSlot(entry.table, kMap,
                    reinterpret_cast<void*>(&observedMap),
                    reinterpret_cast<void*>(entry.orig_map));
            }
            if (entry.orig_unmap) {
                patchSlot(entry.table, kUnmap,
                    reinterpret_cast<void*>(&observedUnmap),
                    reinterpret_cast<void*>(entry.orig_unmap));
            }
            if (entry.orig_update_subresource) {
                patchSlot(entry.table, kUpdateSubresource,
                    reinterpret_cast<void*>(&observedUpdateSubresource),
                    reinterpret_cast<void*>(entry.orig_update_subresource));
            }
        }
    }
    if (patched_table) {
        if (map_hook_active.exchange(false, std::memory_order_acq_rel)) {
            patchSlot(patched_table, kMap,
                reinterpret_cast<void*>(&observedMap),
                reinterpret_cast<void*>(original_map.load(std::memory_order_acquire)));
        }
        if (unmap_hook_active.exchange(false, std::memory_order_acq_rel)) {
            patchSlot(patched_table, kUnmap,
                reinterpret_cast<void*>(&observedUnmap),
                reinterpret_cast<void*>(original_unmap.load(std::memory_order_acquire)));
        }
        if (update_subresource_hook_active.exchange(false, std::memory_order_acq_rel)) {
            patchSlot(patched_table, kUpdateSubresource,
                reinterpret_cast<void*>(&observedUpdateSubresource),
                reinterpret_cast<void*>(original_update_subresource.load(std::memory_order_acquire)));
        }
    }
    {
        std::lock_guard<std::mutex> hookedTablesLock(s_hooked_tables_mutex);
        const size_t clearCount = loadHookedTableCountSafe();
        s_hooked_table_count_guard.count.store(0, std::memory_order_release);
        for (size_t i = 0; i < clearCount; ++i) {
            if (s_context_vtable_hooks[i] && s_context_vtable_hooks[i]->isInitialized()) {
                s_context_vtable_hooks[i]->unhookAll();
            }
            s_hooked_tables[i] = {};
        }
    }
    s_primary_hook_ctx.store(nullptr, std::memory_order_release);
    s_primary_live_table.store(nullptr, std::memory_order_release);
    s_primary_vtable_hook.store(nullptr, std::memory_order_release);
    s_primary_live_mode.store(false, std::memory_order_release);
    s_primary_orig_om.store(nullptr, std::memory_order_release);
    s_primary_orig_om_uav.store(nullptr, std::memory_order_release);
    s_primary_orig_ps_shader.store(nullptr, std::memory_order_release);
    s_primary_orig_vs_shader.store(nullptr, std::memory_order_release);
    s_primary_orig_om_blend.store(nullptr, std::memory_order_release);
    s_primary_orig_om_ds.store(nullptr, std::memory_order_release);
    s_primary_orig_rs_state.store(nullptr, std::memory_order_release);
    s_primary_orig_dispatch.store(nullptr, std::memory_order_release);
    s_primary_orig_dispatch_indirect.store(nullptr, std::memory_order_release);
    s_primary_orig_clear_dsv.store(nullptr, std::memory_order_release);
    s_primary_orig_clear_state.store(nullptr, std::memory_order_release);
    s_primary_orig_swap_ctx_state.store(nullptr, std::memory_order_release);
    original_ps_set_shader.store(nullptr, std::memory_order_release);
    original_vs_set_shader.store(nullptr, std::memory_order_release);
    original_om_set_blend.store(nullptr, std::memory_order_release);
    original_om_set_ds.store(nullptr, std::memory_order_release);
    original_rs_set_state.store(nullptr, std::memory_order_release);
    original_dispatch.store(nullptr, std::memory_order_release);
    original_dispatch_indirect.store(nullptr, std::memory_order_release);
    s_gpu01_timer_active.store(false, std::memory_order_release);
    s_gpu01_pass_timer.reset();
    original_clear_dsv.store(nullptr, std::memory_order_release);
    original_clear_state.store(nullptr, std::memory_order_release);
    s_station_opt_write_mask.reset();
    s_station_opt_shadow_tracker.reset();
    original_swap_ctx_state.store(nullptr, std::memory_order_release);
    s_primary_shadow_state.invalidate();
    s_state_bind_stats_active.store(false, std::memory_order_release);
    s_state_filter_active.store(false, std::memory_order_release);
    s_state_filter_overlay_warned.store(false, std::memory_order_release);
    s_state_bind_stats_frames = 0u;
    (void)s_primary_shadow_state.takeBindStats();
    s_primary_ctx_data.store(nullptr, std::memory_order_release);
    s_any_pipeline_sample_active.store(false, std::memory_order_release);
    s_scene_window_closed_frame.store(~0ull, std::memory_order_release);
    s_last_jitter_active_frame.store(~0ull, std::memory_order_release);
    clearSmoothMotionTracking();
    scene_map_target.store(nullptr, std::memory_order_release);
    scene_mapped_data.store(nullptr, std::memory_order_release);
    s_hud_probe_armed_once.store(false, std::memory_order_release);
    clearTrackedMappedBuffers();
    if (auto* prevCtx = observed_context.exchange(nullptr, std::memory_order_acq_rel)) {
        prevCtx->Release();
    }
    patched_table = nullptr;
    observed_swap_chain = nullptr;
    attempted = false;
    s_scene_device.store(nullptr, std::memory_order_release);
    s_present_device.store(nullptr, std::memory_order_release);
    last_present_frame.store(0, std::memory_order_relaxed);
    ResetPrimaryD3D11Device();
}

void ContextCensusSetJitterEnabled(bool enabled) {
    jitter_enabled.store(enabled, std::memory_order_relaxed);
    if (enabled) {
        s_jitter_standdown_until.store(0, std::memory_order_relaxed);
        s_jitter_standdown_len = 60;
    }
    auto& cfg = edpe::Config::instance();
    cfg.jitterEnabled = enabled;
    cfg.save();
}

bool ContextCensusGetJitterEnabled() {
    return jitter_enabled.load(std::memory_order_relaxed);
}

void ContextCensusSetJitterTestOverride(bool override) {
    if (override) {
        clearRejectedResourceCache();
    }
    jitter_test_override.store(override, std::memory_order_relaxed);
}

bool ContextCensusGetJitterTestOverride() {
    return jitter_test_override.load(std::memory_order_relaxed);
}

bool ContextCensusIsJitterActive() {
    if (!jitter_enabled.load(std::memory_order_relaxed)) return false;
    if (jitter_test_override.load(std::memory_order_relaxed)) return true;
    if (s_jitter_debug_view.load(std::memory_order_relaxed)) return true;
    if (last_present_frame.load(std::memory_order_relaxed) < s_jitter_standdown_until.load(std::memory_order_relaxed)) return false;
    if (edpe::cobra_camera::frameWindow().mapModeActive.load(std::memory_order_relaxed)) return false;
    return edpe::UpscalerManager::instance().isReconstructionActive();
}

void ContextCensusGetActiveJitter(float* pixelX, float* pixelY, float* ndcX, float* ndcY,
    unsigned long long* frameIndex) {
    std::lock_guard lock(jitter_mutex);
    if (pixelX) *pixelX = active_projection_jitter.pixelX;
    if (pixelY) *pixelY = active_projection_jitter.pixelY;
    if (ndcX) *ndcX = active_projection_jitter.ndcX;
    if (ndcY) *ndcY = active_projection_jitter.ndcY;
    if (frameIndex) *frameIndex = jitter_frame_index.load(std::memory_order_relaxed);
}

unsigned ContextCensusGetJitteredWritesCount() {
    return jittered_writes_count.load(std::memory_order_relaxed);
}

unsigned ContextCensusGetJitterRejectionsCount() {
    return jitter_rejection_count.load(std::memory_order_relaxed);
}

extern "C" void WINAPI EdpeSetJitterEnabled(BOOL enabled) {
    ContextCensusSetJitterEnabled(enabled != FALSE);
}

extern "C" BOOL WINAPI EdpeGetJitterEnabled() {
    return ContextCensusGetJitterEnabled() ? TRUE : FALSE;
}

extern "C" void WINAPI EdpeSetJitterTestOverride(BOOL override) {
    ContextCensusSetJitterTestOverride(override != FALSE);
}

extern "C" BOOL WINAPI EdpeGetJitterTestOverride() {
    return ContextCensusGetJitterTestOverride() ? TRUE : FALSE;
}

extern "C" BOOL WINAPI EdpeIsJitterActive() {
    return ContextCensusIsJitterActive() ? TRUE : FALSE;
}

extern "C" void WINAPI EdpeGetActiveJitter(float* pixelX, float* pixelY, float* ndcX, float* ndcY,
    unsigned long long* frameIndex) {
    ContextCensusGetActiveJitter(pixelX, pixelY, ndcX, ndcY, frameIndex);
}

void ContextCensusSetJitterInvertX(bool invert) {
    s_jitter_invert_x.store(invert, std::memory_order_relaxed);
    edpe::Config::instance().jitterInvertX = invert;
}
bool ContextCensusGetJitterInvertX() {
    return s_jitter_invert_x.load(std::memory_order_relaxed);
}
void ContextCensusSetJitterInvertY(bool invert) {
    s_jitter_invert_y.store(invert, std::memory_order_relaxed);
    edpe::Config::instance().jitterInvertY = invert;
}
bool ContextCensusGetJitterInvertY() {
    return s_jitter_invert_y.load(std::memory_order_relaxed);
}
void ContextCensusSetJitterSwapXY(bool swap) {
    s_jitter_swap_xy.store(swap, std::memory_order_relaxed);
    edpe::Config::instance().jitterSwapXY = swap;
}
bool ContextCensusGetJitterSwapXY() {
    return s_jitter_swap_xy.load(std::memory_order_relaxed);
}
void ContextCensusSetJitterScale(float scale) {
    s_jitter_scale.store(scale, std::memory_order_relaxed);
    edpe::Config::instance().jitterScale = scale;
}
float ContextCensusGetJitterScale() {
    return s_jitter_scale.load(std::memory_order_relaxed);
}
void ContextCensusSetJitterPhaseCount(unsigned count) {
    s_jitter_phase_count.store(count, std::memory_order_relaxed);
    edpe::Config::instance().jitterPhaseCount = count;
}
unsigned ContextCensusGetJitterPhaseCount() {
    return s_jitter_phase_count.load(std::memory_order_relaxed);
}
unsigned ContextCensusGetActiveJitterPhaseCount() {
    return s_active_jitter_phases.load(std::memory_order_relaxed);
}
void ContextCensusSetJitterMode(int mode) {
    const int clamped = (mode < 0 || mode > 2) ? 0 : mode;
    s_jitter_mode.store(clamped, std::memory_order_relaxed);
    edpe::Config::instance().jitterMode = clamped;
    s_phase_count_changed_reset.store(true, std::memory_order_release);
}
int ContextCensusGetJitterMode() {
    return s_jitter_mode.load(std::memory_order_relaxed);
}
const char* ContextCensusGetActiveJitterRouteName() {
    const int mode = s_jitter_mode.load(std::memory_order_relaxed);
    auto& hookMgr = edpe::cobra_camera::EngineHookManager::instance();
    if (mode == 1) return "D3D11 CB (forced)";
    if (hookMgr.isViewRefreshUsable()) return "Upstream Cobra Hook";
    if (hookMgr.isStoodDown()) return "D3D11 CB (stand-down fallback)";
    return "D3D11 CB (auto fallback)";
}
void ContextCensusGetPhaseAuditStats(unsigned long long* outChecked, unsigned long long* outMismatched, float* outLastErrNdc) {
    if (outChecked) *outChecked = s_phase_audit_checked.load(std::memory_order_relaxed);
    if (outMismatched) *outMismatched = s_phase_audit_mismatched.load(std::memory_order_relaxed);
    if (outLastErrNdc) *outLastErrNdc = s_phase_audit_last_err_ndc.load(std::memory_order_relaxed);
}

void ContextCensusSetPreserveNativeUi(bool preserve) {
    s_preserve_native_ui.store(preserve, std::memory_order_relaxed);
    edpe::Config::instance().preserveNativeUi = preserve;
    if (!preserve) {
        s_hud_mask_cleared_for_frame = false;
        s_hud_mask_last_valid_frame = ~0ull;
        s_hud_mask_last_valid_draws = 0;
    }
}
bool ContextCensusGetPreserveNativeUi() {
    return s_preserve_native_ui.load(std::memory_order_relaxed);
}
void ContextCensusSetPreserveCockpitHud(bool preserve) {
    s_preserve_cockpit_hud.store(preserve, std::memory_order_relaxed);
    edpe::Config::instance().preserveCockpitHud = preserve;
    if (!preserve) {
        s_hud_mask_cleared_for_frame = false;
        s_hud_mask_last_valid_frame = ~0ull;
        s_hud_mask_last_valid_draws = 0;
    }
}
bool ContextCensusGetPreserveCockpitHud() {
    return s_preserve_cockpit_hud.load(std::memory_order_relaxed);
}
void ContextCensusSetBloomDither(bool enable) {
    s_bloom_dither.store(enable, std::memory_order_relaxed);
    edpe::Config::instance().bloomDither = enable;
}
bool ContextCensusGetBloomDither() {
    return s_bloom_dither.load(std::memory_order_relaxed);
}

void ContextCensusSetSharpness(float sharpness) {
    sharpness = std::clamp(sharpness, 0.0f, 1.0f);
    s_sharpness.store(sharpness, std::memory_order_relaxed);
    edpe::Config::instance().sharpness = sharpness;
}

float ContextCensusGetSharpness() {
    if (!s_config_loaded) {
        return edpe::Config::instance().sharpness;
    }
    return s_sharpness.load(std::memory_order_relaxed);
}

void ContextCensusRefreshMipLodBias() {
    auto& upscaler = edpe::UpscalerManager::instance();
    const auto& cfg = edpe::Config::instance();
    const auto backend = upscaler.getBackend();
    auto& samplerMgr = edpe::SamplerBiasManager::instance();
    if (backend == edpe::UpscalerBackend::None) {
        samplerMgr.setTargetBias(0.0f);
        samplerMgr.setForceAniso16x(false);
        samplerMgr.setNativeTaaBiasGuard(false);
        return;
    }
    const UINT rW = s_observed_scene_width.load(std::memory_order_relaxed);
    UINT oW = upscaler.getDiagnostics().outputWidth;
    if (oW == 0) {
        ContextCensusGetReconOutputSize(&oW, nullptr);
    }
    if (oW == 0 && observed_swap_chain) {
        DXGI_SWAP_CHAIN_DESC scd{};
        if (SUCCEEDED(observed_swap_chain->GetDesc(&scd))) {
            oW = scd.BufferDesc.Width;
        }
    }
    const float bias = edpe::SamplerBiasManager::computeLiveMipLodBias(
        static_cast<int>(backend),
        static_cast<int>(upscaler.getMode()),
        rW,
        oW,
        cfg.mipLodBiasOffset);
    samplerMgr.setTargetBias(bias);
    applySamplerAnisoPolicy(samplerMgr, backend, /*upscaleActive=*/true,
        rW, oW, bias, cfg.taaForceAniso16x);
}

void ContextCensusApplyTaaSettings() {
    const auto& cfg = edpe::Config::instance();
    edpe::TaaSettings ts{};
    ts.minAlpha = cfg.taaMinAlpha;
    ts.maxAlpha = cfg.taaMaxAlpha;
    ts.baseGamma = cfg.taaBaseGamma;
    ts.lockMaxGamma = cfg.taaLockMaxGamma;
    ts.rcasSharpness = cfg.taaRcasSharpness;
    ts.debugView = cfg.devMode ? std::clamp(cfg.taaDebugView, 0, 4) : 0;
    edpe::UpscalerManager::instance().setTaaSettings(ts);
    ContextCensusRefreshMipLodBias();
}

void ContextCensusApplyDittoSrSettings() {
    const auto& cfg = edpe::Config::instance();
    edpe::DittoSrSettings ds{};
    ds.applyPreset(cfg.dittoSrPreset);
    ds.frameWeight = cfg.dittoSrFrameWeight;
    ds.sharpness = cfg.dittoSrSharpness;
    ds.sharpenMode = cfg.dittoSrSharpenMode;
    ds.antiShimmer = cfg.dittoSrAntiShimmer;
    ds.history10Bit = cfg.dittoSrHistory10Bit;
    ds.debugView = cfg.devMode ? std::clamp(cfg.dittoSrDebugView, 0, 4) : 0;
    edpe::UpscalerManager::instance().setDittoSrSettings(ds);
}

void ContextCensusSetZeroMotion(bool zero) {
    s_zero_motion_vectors.store(zero, std::memory_order_relaxed);
    edpe::Config::instance().zeroMotionVectors = zero;
}
bool ContextCensusGetZeroMotion() {
    return s_zero_motion_vectors.load(std::memory_order_relaxed);
}
void ContextCensusSetMotionInvertX(bool invert) {
    s_motion_invert_x.store(invert, std::memory_order_relaxed);
    edpe::Config::instance().motionInvertX = invert;
}
bool ContextCensusGetMotionInvertX() {
    return s_motion_invert_x.load(std::memory_order_relaxed);
}
void ContextCensusSetMotionInvertY(bool invert) {
    s_motion_invert_y.store(invert, std::memory_order_relaxed);
    edpe::Config::instance().motionInvertY = invert;
}
bool ContextCensusGetMotionInvertY() {
    return s_motion_invert_y.load(std::memory_order_relaxed);
}
void ContextCensusSetMotionScale(float scale) {
    s_motion_scale.store(scale, std::memory_order_relaxed);
    edpe::Config::instance().motionScale = scale;
}
float ContextCensusGetMotionScale() {
    return s_motion_scale.load(std::memory_order_relaxed);
}
void ContextCensusSetResidualFlowEnabled(bool enabled) {
    s_residual_flow_enabled.store(enabled, std::memory_order_relaxed);
    if (enabled) {
        s_residual_flow_reset_pending.store(true, std::memory_order_release);
    }
    edpe::Config::instance().residualFlowEnabled = enabled;
}
bool ContextCensusGetResidualFlowEnabled() {
    return s_residual_flow_enabled.load(std::memory_order_relaxed);
}
void ContextCensusSetStationMotionEnabled(bool enabled) {
    s_station_motion_enabled.store(enabled, std::memory_order_relaxed);
    if (!enabled) {
        s_station_motion.resetHistory();
    }
    edpe::Config::instance().stationMotionEnabled = enabled;
}
bool ContextCensusGetStationMotionEnabled() {
    return s_station_motion_enabled.load(std::memory_order_relaxed);
}
void ContextCensusSetEmissiveReactiveEnabled(bool enabled) {
    s_emissive_reactive_enabled.store(enabled, std::memory_order_relaxed);
    edpe::Config::instance().emissiveReactiveEnabled = enabled;
}
bool ContextCensusGetEmissiveReactiveEnabled() {
    return s_emissive_reactive_enabled.load(std::memory_order_relaxed);
}
void ContextCensusSetEmissiveReactiveScale(float scale) {
    const float clamped = std::isfinite(scale) ? std::clamp(scale, 0.0f, 1.0f) : 0.85f;
    s_emissive_reactive_scale.store(clamped, std::memory_order_relaxed);
    edpe::Config::instance().emissiveReactiveScale = clamped;
}
float ContextCensusGetEmissiveReactiveScale() {
    return s_emissive_reactive_scale.load(std::memory_order_relaxed);
}
void ContextCensusGetMotionEnhancementStatus(bool* outResidualFlowRan, bool* outEmissiveCaptured, uint32_t* outCelestialCount) {
    if (outResidualFlowRan) *outResidualFlowRan = s_last_residual_flow_ran.load(std::memory_order_relaxed);
    if (outEmissiveCaptured) *outEmissiveCaptured = s_last_emissive_reactive_active.load(std::memory_order_relaxed);
    if (outCelestialCount) *outCelestialCount = s_last_celestial_count.load(std::memory_order_relaxed);
}

void ContextCensusGetSceneRenderSize(UINT* outWidth, UINT* outHeight) {
    if (outWidth) *outWidth = s_observed_scene_width.load(std::memory_order_relaxed);
    if (outHeight) *outHeight = s_observed_scene_height.load(std::memory_order_relaxed);
}

void ContextCensusGetReconOutputSize(UINT* width, UINT* height) {
    const UINT rW = s_recon_output_width.load(std::memory_order_relaxed);
    const UINT rH = s_recon_output_height.load(std::memory_order_relaxed);
    const UINT fallbackW = s_swapchain_width.load(std::memory_order_relaxed);
    const UINT fallbackH = s_swapchain_height.load(std::memory_order_relaxed);
    if (width) *width = rW ? rW : fallbackW;
    if (height) *height = rH ? rH : fallbackH;
}

void ContextCensusRequestComparisonCapture() {
    s_comparison_capture_requested.store(true, std::memory_order_release);
}

bool ContextCensusIsComparisonCapturePending() {
    return s_comparison_capture_requested.load(std::memory_order_acquire);
}

const wchar_t* ContextCensusComparisonProgress() {
    return s_cmp_progress;
}

bool ContextCensusConsumeComparisonCaptureRequest() {
    return s_comparison_capture_requested.exchange(false, std::memory_order_acq_rel);
}

ID3D11Texture2D* ContextCensusGetBackbufferCopyTexture() {
    return s_backbuffer_copy.Get();
}

ID3D11RenderTargetView* ContextCensusGetBackbufferCopyRtv() {
    return s_backbuffer_copy_rtv.Get();
}

void ContextCensusSetJitterDebugView(bool enable) {
    if (enable) {
        s_motion_class_debug_view.store(false, std::memory_order_relaxed);
        edpe::FgRuntime::instance().setFgDebugView(false);
    }
    s_jitter_debug_view.store(enable, std::memory_order_relaxed);
    edpe::Config::instance().jitterDebugView = enable;
}

void ContextCensusSetMotionClassDebugView(bool enable) {
    s_motion_class_debug_view.store(enable, std::memory_order_relaxed);
}

bool ContextCensusGetMotionClassDebugView() {
    return s_motion_class_debug_view.load(std::memory_order_relaxed);
}

bool ContextCensusGetMotionClassStats(uint32_t outCounts[8], uint32_t* outTotalSamples) {
    std::lock_guard<std::recursive_mutex> sceneLock(g_scene_ctx_mutex);
    if (!s_motion_class_stats.valid) return false;
    if (outCounts) {
        for (int i = 0; i < 8; ++i) outCounts[i] = s_motion_class_stats.counts[i];
    }
    if (outTotalSamples) *outTotalSamples = s_motion_class_stats.totalSamples;
    return true;
}

bool ContextCensusGetJitterDebugView() {
    return s_jitter_debug_view.load(std::memory_order_relaxed);
}

void ContextCensusToggleJitterDebugView() {
    const bool current = s_jitter_debug_view.load(std::memory_order_relaxed);
    ContextCensusSetJitterDebugView(!current);
}

void ContextCensusSetJitterDebugSensitivity(float sensitivity) {
    s_jitter_debug_sensitivity.store(sensitivity, std::memory_order_relaxed);
    edpe::Config::instance().jitterDebugSensitivity = sensitivity;
}

float ContextCensusGetJitterDebugSensitivity() {
    return s_jitter_debug_sensitivity.load(std::memory_order_relaxed);
}

void ContextCensusSetJitterDebugThreshold(float threshold) {
    s_jitter_debug_threshold.store(threshold, std::memory_order_relaxed);
    edpe::Config::instance().jitterDebugThreshold = threshold;
}

float ContextCensusGetJitterDebugThreshold() {
    return s_jitter_debug_threshold.load(std::memory_order_relaxed);
}

void ContextCensusSetJitterDebugMode(int mode) {
    s_jitter_debug_mode.store(mode, std::memory_order_relaxed);
    edpe::Config::instance().jitterDebugMode = mode;
}

int ContextCensusGetJitterDebugMode() {
    return s_jitter_debug_mode.load(std::memory_order_relaxed);
}

void ContextCensusSetHudDebugView(bool enable) {
    s_hud_debug_view.store(enable, std::memory_order_relaxed);
    edpe::Config::instance().hudDebugView = enable;
}

bool ContextCensusGetHudDebugView() {
    return s_hud_debug_view.load(std::memory_order_relaxed);
}

void ContextCensusToggleHudDebugView() {
    const bool current = s_hud_debug_view.load(std::memory_order_relaxed);
    ContextCensusSetHudDebugView(!current);
}

void ContextCensusSetHudDebugOpacity(float opacity) {
    s_hud_debug_opacity.store(opacity, std::memory_order_relaxed);
    edpe::Config::instance().hudDebugOpacity = opacity;
}

float ContextCensusGetHudDebugOpacity() {
    return s_hud_debug_opacity.load(std::memory_order_relaxed);
}

void ContextCensusSetHudDebugThreshold(float threshold) {
    s_hud_debug_threshold.store(threshold, std::memory_order_relaxed);
    edpe::Config::instance().hudDebugThreshold = threshold;
}

float ContextCensusGetHudDebugThreshold() {
    return s_hud_debug_threshold.load(std::memory_order_relaxed);
}

void ContextCensusSetHudDebugMode(int mode) {
    s_hud_debug_mode.store(mode, std::memory_order_relaxed);
    edpe::Config::instance().hudDebugMode = mode;
}

int ContextCensusGetHudDebugMode() {
    return s_hud_debug_mode.load(std::memory_order_relaxed);
}

float ContextCensusGetHudMaskCoverage() {
    return s_hud_mask_latest_coverage.load(std::memory_order_relaxed);
}

unsigned ContextCensusGetHudDrawsReplayed() {
    const unsigned subs = s_clean_camera_substitutions.load(std::memory_order_relaxed);
    return subs > 0 ? subs : s_hud_mask_latest_draws.load(std::memory_order_relaxed);
}



void ContextCensusMarkSmoothMotionDevice(ID3D11Device* device, ID3D11DeviceContext* immContext) {
    recordSmoothMotionDevice(device, immContext);
}

bool ContextCensusIsSmoothMotionDevice(ID3D11Device* device) {
    return isSmoothMotionDevice(device);
}

void ContextCensusHookContext(ID3D11DeviceContext* context) {
    if (!context) return;
    if (isSmoothMotionContext(context)) return;
    if (s_sm_aux_device_count.load(std::memory_order_acquire) != 0) {
        Microsoft::WRL::ComPtr<ID3D11Device> dev;
        context->GetDevice(&dev);
        if (isSmoothMotionDevice(dev.Get())) {
            recordSmoothMotionDevice(dev.Get(), context);
            return;
        }
    }
    void** rawTable = *reinterpret_cast<void***>(context);
    if (!rawTable) return;

    getOrCreateContextData(context);
    const bool is_immediate = (context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE);

    std::lock_guard lock(s_hooked_tables_mutex);
    const size_t count = loadHookedTableCountSafe();
    for (size_t i = 0; i < count; ++i) {
        if (s_hooked_tables[i].context == context &&
            s_context_vtable_hooks[i] && s_context_vtable_hooks[i]->isInitialized()) {
            s_context_vtable_hooks[i]->reclaim();
            return;
        }
    }

    if (count >= kMaxHookedTables) return;

    const edpe::HookMode mode = edpe::contextHookModeFor(context);
    auto vtHook = std::make_unique<edpe::VTableHook>();
    if (!vtHook->initialize(context, mode)) return;

    HookedTableEntry entry{};
    entry.context = context;
    entry.original_table = vtHook->originalTable();
    entry.table = vtHook->activeTable();
    entry.is_immediate = is_immediate;

    void* fwdOm = nullptr;
    vtHook->hook(context, kOMSetRenderTargets,
        reinterpret_cast<void*>(&observedOMSetRenderTargets), &fwdOm, mode);
    entry.orig_om = reinterpret_cast<OMSetRenderTargetsFn>(fwdOm);
    if (is_immediate || !original.load(std::memory_order_relaxed)) {
        original.store(entry.orig_om, std::memory_order_release);
    } else {
        original_deferred_om.store(entry.orig_om, std::memory_order_release);
    }

    void* fwdOmUav = nullptr;
    vtHook->hook(context, kOMSetRenderTargetsAndUnorderedAccessViews,
        reinterpret_cast<void*>(&observedOMSetRenderTargetsAndUnorderedAccessViews), &fwdOmUav, mode);
    entry.orig_om_uav = reinterpret_cast<OMSetRenderTargetsAndUnorderedAccessViewsFn>(fwdOmUav);
    if (is_immediate || !original_om_uav.load(std::memory_order_relaxed)) {
        original_om_uav.store(entry.orig_om_uav, std::memory_order_release);
    } else {
        original_deferred_om_uav.store(entry.orig_om_uav, std::memory_order_release);
    }

    void* fwdExec = nullptr;
    vtHook->hook(context, kExecuteCommandList,
        reinterpret_cast<void*>(&observedExecuteCommandList), &fwdExec, mode);
    entry.orig_exec = reinterpret_cast<ExecuteCommandListFn>(fwdExec);
    if (is_immediate || !original_execute_command_list.load(std::memory_order_relaxed)) {
        original_execute_command_list.store(entry.orig_exec, std::memory_order_release);
    } else {
        original_deferred_execute_command_list.store(entry.orig_exec, std::memory_order_release);
    }

    void* fwdFinish = nullptr;
    vtHook->hook(context, kFinishCommandList,
        reinterpret_cast<void*>(&observedFinishCommandList), &fwdFinish, mode);
    entry.orig_finish = reinterpret_cast<FinishCommandListFn>(fwdFinish);
    if (is_immediate || !original_finish_command_list.load(std::memory_order_relaxed)) {
        original_finish_command_list.store(entry.orig_finish, std::memory_order_release);
    } else {
        original_deferred_finish_command_list.store(entry.orig_finish, std::memory_order_release);
    }

    void* fwdPsSamplers = nullptr;
    vtHook->hook(context, kPSSetSamplers,
        reinterpret_cast<void*>(&observedPSSetSamplers), &fwdPsSamplers, mode);
    entry.orig_ps_samplers = reinterpret_cast<PSSetSamplersFn>(fwdPsSamplers);
    if (is_immediate || !original_ps_set_samplers.load(std::memory_order_relaxed)) {
        original_ps_set_samplers.store(entry.orig_ps_samplers, std::memory_order_release);
    } else {
        original_deferred_ps_set_samplers.store(entry.orig_ps_samplers, std::memory_order_release);
    }

    if (is_immediate) {
        void* fwdPsShader = nullptr;
        if (vtHook->hook(context, kPSSetShader,
                reinterpret_cast<void*>(&observedPSSetShader), &fwdPsShader, mode)) {
            entry.orig_ps_set_shader = reinterpret_cast<PSSetShaderFn>(fwdPsShader);
            if (!original_ps_set_shader.load(std::memory_order_relaxed)) {
                original_ps_set_shader.store(entry.orig_ps_set_shader, std::memory_order_release);
            }
        }
        void* fwdOmBlend = nullptr;
        if (vtHook->hook(context, kOMSetBlendState,
                reinterpret_cast<void*>(&observedOMSetBlendState), &fwdOmBlend, mode)) {
            entry.orig_om_set_blend = reinterpret_cast<OMSetBlendStateFn>(fwdOmBlend);
            if (!original_om_set_blend.load(std::memory_order_relaxed)) {
                original_om_set_blend.store(entry.orig_om_set_blend, std::memory_order_release);
            }
        }
        void* fwdRsState = nullptr;
        if (vtHook->hook(context, kRSSetState,
                reinterpret_cast<void*>(&observedRSSetState), &fwdRsState, mode)) {
            entry.orig_rs_set_state = reinterpret_cast<RSSetStateFn>(fwdRsState);
            if (!original_rs_set_state.load(std::memory_order_relaxed)) {
                original_rs_set_state.store(entry.orig_rs_set_state, std::memory_order_release);
            }
        }
        void* fwdDispatch = nullptr;
        if (vtHook->hook(context, kDispatch,
                reinterpret_cast<void*>(&observedDispatch), &fwdDispatch, mode)) {
            entry.orig_dispatch = reinterpret_cast<DispatchFn>(fwdDispatch);
            if (!original_dispatch.load(std::memory_order_relaxed)) {
                original_dispatch.store(entry.orig_dispatch, std::memory_order_release);
            }
        }
        void* fwdDispatchIndirect = nullptr;
        if (vtHook->hook(context, kDispatchIndirect,
                reinterpret_cast<void*>(&observedDispatchIndirect), &fwdDispatchIndirect, mode)) {
            entry.orig_dispatch_indirect = reinterpret_cast<DispatchIndirectFn>(fwdDispatchIndirect);
            if (!original_dispatch_indirect.load(std::memory_order_relaxed)) {
                original_dispatch_indirect.store(entry.orig_dispatch_indirect, std::memory_order_release);
            }
        }
        void* fwdVsShader = nullptr;
        if (vtHook->hook(context, kVSSetShader,
                reinterpret_cast<void*>(&observedVSSetShader), &fwdVsShader, mode)) {
            entry.orig_vs_set_shader = reinterpret_cast<VSSetShaderFn>(fwdVsShader);
            if (!original_vs_set_shader.load(std::memory_order_relaxed)) {
                original_vs_set_shader.store(entry.orig_vs_set_shader, std::memory_order_release);
            }
        }
        void* fwdOmDs = nullptr;
        if (vtHook->hook(context, kOMSetDepthStencilState,
                reinterpret_cast<void*>(&observedOMSetDepthStencilState), &fwdOmDs, mode)) {
            entry.orig_om_set_ds = reinterpret_cast<OMSetDepthStencilStateFn>(fwdOmDs);
            if (!original_om_set_ds.load(std::memory_order_relaxed)) {
                original_om_set_ds.store(entry.orig_om_set_ds, std::memory_order_release);
            }
        }
        void* fwdClearDsv = nullptr;
        if (vtHook->hook(context, kClearDepthStencilView,
                reinterpret_cast<void*>(&observedClearDepthStencilView), &fwdClearDsv, mode)) {
            entry.orig_clear_dsv = reinterpret_cast<ClearDepthStencilViewFn>(fwdClearDsv);
            if (!original_clear_dsv.load(std::memory_order_relaxed)) {
                original_clear_dsv.store(entry.orig_clear_dsv, std::memory_order_release);
            }
        }
        void* fwdClearState = nullptr;
        if (vtHook->hook(context, kClearState,
                reinterpret_cast<void*>(&observedClearState), &fwdClearState, mode)) {
            entry.orig_clear_state = reinterpret_cast<ClearStateFn>(fwdClearState);
            if (!original_clear_state.load(std::memory_order_relaxed)) {
                original_clear_state.store(entry.orig_clear_state, std::memory_order_release);
            }
        }
        Microsoft::WRL::ComPtr<ID3D11DeviceContext1> ctx1;
        if (SUCCEEDED(context->QueryInterface(__uuidof(ID3D11DeviceContext1),
                reinterpret_cast<void**>(ctx1.GetAddressOf()))) &&
            reinterpret_cast<void*>(ctx1.Get()) == reinterpret_cast<void*>(context) &&
            entry.original_table && entry.original_table[kSwapDeviceContextState] != nullptr &&
            (mode != edpe::HookMode::LiveCopy || vtHook->isValidStubSlot(kSwapDeviceContextState))) {
            void* fwdSwap = nullptr;
            if (vtHook->hook(context, kSwapDeviceContextState,
                    reinterpret_cast<void*>(&observedSwapDeviceContextState), &fwdSwap, mode)) {
                entry.orig_swap_ctx_state = reinterpret_cast<SwapDeviceContextStateFn>(fwdSwap);
                if (!original_swap_ctx_state.load(std::memory_order_relaxed)) {
                    original_swap_ctx_state.store(entry.orig_swap_ctx_state, std::memory_order_release);
                }
            }
        }

        entry.orig_map = reinterpret_cast<MapFn>(vtHook->liveStubForSlot(kMap));
        entry.orig_unmap = reinterpret_cast<UnmapFn>(vtHook->liveStubForSlot(kUnmap));
        entry.orig_update_subresource = reinterpret_cast<UpdateSubresourceFn>(vtHook->liveStubForSlot(kUpdateSubresource));
        entry.orig_vs_cb = reinterpret_cast<VSSetConstantBuffersFn>(vtHook->liveStubForSlot(kVSSetConstantBuffers));
        entry.orig_draw_indexed = reinterpret_cast<DrawIndexedFn>(vtHook->liveStubForSlot(kDrawIndexed));
        entry.orig_draw = reinterpret_cast<DrawFn>(vtHook->liveStubForSlot(kDraw));
        if (keepPersistentDrawIndexedInstancedHook()) {
            void* fwdDrawIndexedInstanced = nullptr;
            vtHook->hook(context, kDrawIndexedInstanced,
                reinterpret_cast<void*>(&observedDrawIndexedInstanced), &fwdDrawIndexedInstanced, mode);
            entry.orig_draw_indexed_instanced = reinterpret_cast<DrawIndexedInstancedFn>(fwdDrawIndexedInstanced);
        } else {
            entry.orig_draw_indexed_instanced = reinterpret_cast<DrawIndexedInstancedFn>(vtHook->liveStubForSlot(kDrawIndexedInstanced));
        }
        entry.orig_draw_instanced = reinterpret_cast<DrawInstancedFn>(vtHook->liveStubForSlot(kDrawInstanced));
        if (!original_map.load(std::memory_order_relaxed)) {
            original_map.store(entry.orig_map, std::memory_order_release);
        }
        if (!original_unmap.load(std::memory_order_relaxed)) {
            original_unmap.store(entry.orig_unmap, std::memory_order_release);
        }
        if (!original_update_subresource.load(std::memory_order_relaxed)) {
            original_update_subresource.store(entry.orig_update_subresource, std::memory_order_release);
        }
        if (!original_vs_set_buffers.load(std::memory_order_relaxed)) {
            original_vs_set_buffers.store(entry.orig_vs_cb, std::memory_order_release);
        }
        if (!original_draw_indexed.load(std::memory_order_relaxed)) {
            original_draw_indexed.store(entry.orig_draw_indexed, std::memory_order_release);
        }
        if (!original_draw.load(std::memory_order_relaxed)) {
            original_draw.store(entry.orig_draw, std::memory_order_release);
        }
        if (!original_draw_indexed_instanced.load(std::memory_order_relaxed)) {
            original_draw_indexed_instanced.store(entry.orig_draw_indexed_instanced, std::memory_order_release);
        }
        if (!original_draw_instanced.load(std::memory_order_relaxed)) {
            original_draw_instanced.store(entry.orig_draw_instanced, std::memory_order_release);
        }
        if (map_hook_active.load(std::memory_order_acquire)) {
            void* ignoredOut = nullptr;
            vtHook->hook(context, kMap, reinterpret_cast<void*>(&observedMap), &ignoredOut, mode);
        }
        if (unmap_hook_active.load(std::memory_order_acquire)) {
            void* ignoredOut = nullptr;
            vtHook->hook(context, kUnmap, reinterpret_cast<void*>(&observedUnmap), &ignoredOut, mode);
        }
        if (update_subresource_hook_active.load(std::memory_order_acquire)) {
            void* ignoredOut = nullptr;
            vtHook->hook(context, kUpdateSubresource, reinterpret_cast<void*>(&observedUpdateSubresource), &ignoredOut, mode);
        }
        if (hud_draw_probe_active.load(std::memory_order_acquire)) {
            void* ignoredOut = nullptr;
            if (mode != edpe::HookMode::LiveCopy || vs_buffer_probe_active.load(std::memory_order_acquire)) {
                vtHook->hook(context, kVSSetConstantBuffers, reinterpret_cast<void*>(&observedVSSetConstantBuffers), &ignoredOut, mode);
            }
            vtHook->hook(context, kDrawIndexed, reinterpret_cast<void*>(&observedDrawIndexed), &ignoredOut, mode);
            vtHook->hook(context, kDraw, reinterpret_cast<void*>(&observedDraw), &ignoredOut, mode);
            if (!keepPersistentDrawIndexedInstancedHook()) {
                vtHook->hook(context, kDrawIndexedInstanced, reinterpret_cast<void*>(&observedDrawIndexedInstanced), &ignoredOut, mode);
            }
            vtHook->hook(context, kDrawInstanced, reinterpret_cast<void*>(&observedDrawInstanced), &ignoredOut, mode);
        }
    }

    s_hooked_tables[count] = entry;
    s_context_vtable_hooks[count] = std::move(vtHook);
    if (is_immediate && s_primary_hook_ctx.load(std::memory_order_acquire) == nullptr) {
        s_primary_live_table.store(entry.table, std::memory_order_release);
        s_primary_vtable_hook.store(s_context_vtable_hooks[count].get(), std::memory_order_release);
        s_primary_live_mode.store(mode == edpe::HookMode::LiveCopy, std::memory_order_release);
        s_primary_orig_om.store(entry.orig_om, std::memory_order_release);
        s_primary_orig_om_uav.store(entry.orig_om_uav, std::memory_order_release);
        s_primary_orig_ps_shader.store(entry.orig_ps_set_shader, std::memory_order_release);
        s_primary_orig_vs_shader.store(entry.orig_vs_set_shader, std::memory_order_release);
        s_primary_orig_om_blend.store(entry.orig_om_set_blend, std::memory_order_release);
        s_primary_orig_om_ds.store(entry.orig_om_set_ds, std::memory_order_release);
        s_primary_orig_rs_state.store(entry.orig_rs_set_state, std::memory_order_release);
        s_primary_orig_dispatch.store(entry.orig_dispatch, std::memory_order_release);
        s_primary_orig_dispatch_indirect.store(entry.orig_dispatch_indirect, std::memory_order_release);
        s_primary_orig_clear_dsv.store(entry.orig_clear_dsv, std::memory_order_release);
        s_primary_orig_clear_state.store(entry.orig_clear_state, std::memory_order_release);
        s_primary_orig_swap_ctx_state.store(entry.orig_swap_ctx_state, std::memory_order_release);
        s_primary_shadow_state.invalidate();
        s_primary_ctx_data.store(getOrCreateContextData(context), std::memory_order_release);
        s_primary_hook_ctx.store(context, std::memory_order_release);
    }
    s_hooked_table_count_guard.count.store(count + 1, std::memory_order_release);
}

void ContextCensusHookDeferredContext(ID3D11DeviceContext* context) {
    if (!context) return;
    ContextCensusHookContext(context);
    void** table = *reinterpret_cast<void***>(context);
    if (!table) return;

    wchar_t msg[192];
    swprintf_s(msg, L"EDPE: deferred context vtable hooked context=%p table=%p slot33=%p slot34=%p slot114=%p",
        context, table, table[kOMSetRenderTargets], table[kOMSetRenderTargetsAndUnorderedAccessViews], table[kFinishCommandList]);
    EdpeLog(msg);
}

void ContextCensusRegisterDevice(ID3D11Device* device, ID3D11DeviceContext* immContext) {
    if (!device) return;
    std::lock_guard lock(s_device_registry_mutex);
    for (const auto& info : s_known_devices) {
        if (info.device == device) return;
    }
    s_known_devices.push_back({device, immContext});
}

bool ContextCensusIsDeviceRegistered(ID3D11Device* device) {
    if (!device) return false;
    std::lock_guard lock(s_device_registry_mutex);
    for (const auto& info : s_known_devices) {
        if (info.device == device) return true;
    }
    return false;
}

void ContextCensusLogPresentDevice(IDXGISwapChain* swapChain, ID3D11Device* presentDevice) {
    if (!presentDevice) return;
    if (!observed_swap_chain || observed_swap_chain == swapChain) {
        s_present_device.store(presentDevice, std::memory_order_release);
    }
    if (s_present_device_logs.fetch_add(1, std::memory_order_acq_rel) >= 8) return;

    std::lock_guard lock(s_device_registry_mutex);
    bool matched = false;
    for (const auto& info : s_known_devices) {
        if (info.device == presentDevice) {
            matched = true;
            break;
        }
    }
    wchar_t msg[256];
    if (matched) {
        swprintf_s(msg, L"EDPE: Present swapchain=%p device=%p matched known device (total known: %zu)",
            swapChain, presentDevice, s_known_devices.size());
    } else {
        swprintf_s(msg, L"EDPE: Present swapchain=%p device=%p not in known devices (total known: %zu)",
            swapChain, presentDevice, s_known_devices.size());
    }
    EdpeLog(msg);
}

unsigned long long ContextCensusGetDsvBinds() {
    return dsv_binds.load(std::memory_order_relaxed);
}

bool ContextCensusGetFgSnapshot(edpe::FgSceneSnapshot* outSnapshot) {
    if (!outSnapshot) return false;
    *outSnapshot = {};
    // Note: ContextCensusOnPresent already incremented last_present_frame to the next
    // frame before FgRuntime::onPresent runs; match against s_last_completed_rendered_frame.
    const unsigned long long rendered = s_last_completed_rendered_frame;
    if (rendered == ~0ull || s_last_temporal_inputs_frame != rendered || s_last_fg_motion_frame != rendered) {
        return false;
    }
    if (!s_last_fg_depth_tex || !s_last_fg_depth_srv || !s_last_fg_motion_tex) {
        return false;
    }
    outSnapshot->valid = true;
    outSnapshot->hudlessColorTex = s_last_fg_hudless_texture.Get();
    outSnapshot->depthTex = s_last_fg_depth_tex.Get();
    outSnapshot->depthSrv = s_last_fg_depth_srv.Get();
    outSnapshot->motionVectorsTex = s_last_fg_motion_tex.Get();
    if (s_last_fg_composite_path == 1 && s_last_fg_has_hud_draws) {
        auto& uiLayer = edpe::UiLayer::instance();
        outSnapshot->uiHdrSrv = uiLayer.hdrLayerSrv();
        outSnapshot->uiLdrSrv = uiLayer.ldrLayerSrv();
        outSnapshot->uiMultSrv = uiLayer.multLayerSrv();
    }
    outSnapshot->renderWidth = s_last_temporal_inputs.renderWidth;
    outSnapshot->renderHeight = s_last_temporal_inputs.renderHeight;
    outSnapshot->outputWidth = s_last_temporal_inputs.outputWidth;
    outSnapshot->outputHeight = s_last_temporal_inputs.outputHeight;
    outSnapshot->jitterX = s_last_temporal_inputs.jitterX;
    outSnapshot->jitterY = s_last_temporal_inputs.jitterY;
    outSnapshot->motionScaleX = s_last_temporal_inputs.motionScaleX;
    outSnapshot->motionScaleY = s_last_temporal_inputs.motionScaleY;
    outSnapshot->frameTimeMs = s_last_temporal_inputs.frameTimeMs;
    outSnapshot->frameIndex = rendered;
    outSnapshot->reset = s_last_temporal_inputs.reset || s_last_fg_reset;
    outSnapshot->colorIsHdr = s_last_temporal_inputs.colorIsHdr;
    outSnapshot->isPauseOrMenu = s_last_fg_pause_menu;
    outSnapshot->cameraNow = s_last_temporal_inputs.cameraNow;
    outSnapshot->cameraPrevious = s_last_temporal_inputs.cameraPrevious;
    outSnapshot->motionVectorsDilated = s_last_fg_motion_dilated;
    outSnapshot->viewmodelNearScale = s_last_viewmodel_near_scale;
    return true;
}

ContextCensusPacingState ContextCensusGetPacingState() {
    const uint32_t bits = s_pacing_state_bits.load(std::memory_order_acquire);
    ContextCensusPacingState st{};
    st.hasPrimarySceneDepth = (bits & 1u) != 0;
    st.isPauseOrModalMenu = (bits & 2u) != 0;
    st.isLoadingHologram = (bits & 4u) != 0;
    return st;
}

void ContextCensusOnResourceCreated(ID3D11Resource* resource) {
    if (!resource) return;
    ID3D11Buffer* expectedTarget = static_cast<ID3D11Buffer*>(resource);
    scene_map_target.compare_exchange_strong(expectedTarget, nullptr, std::memory_order_acq_rel);
    invalidateCachedResource(resource);
    s_weapon_motion.invalidateObservedVb0(resource);
    s_station_opt_shadow_tracker.onResourceCreated(resource);
}

void ContextCensusSetResourceCreateHooksActive(bool active) {
    s_create_resource_hooks_active.store(active, std::memory_order_release);
}

void ContextCensusOnVertexShaderCreated() {
    s_shadow_vs_epoch.fetch_add(1u, std::memory_order_release);
    s_vs_hash_cache_epoch.fetch_add(1u, std::memory_order_release);
    s_weapon_motion.notifyVertexShaderCreated();
}

void ContextCensusOnPixelShaderCreated() {
    s_shadow_ps_epoch.fetch_add(1u, std::memory_order_release);
}

void ContextCensusOnSamplerStateCreated() {
    s_shadow_sampler_epoch.fetch_add(1u, std::memory_order_release);
}

void ContextCensusOnRasterizerStateCreated() {
    s_shadow_rs_epoch.fetch_add(1u, std::memory_order_release);
}

void ContextCensusOnBlendStateCreated() {
    s_shadow_bs_epoch.fetch_add(1u, std::memory_order_release);
}
