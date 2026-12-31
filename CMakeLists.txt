cmake_minimum_required(VERSION 3.25)
project(EDPE LANGUAGES CXX)

# Ensure compatibility with Wine/Proton builtin MSVCP140.dll and pre-14.40 VC++ runtimes
add_compile_definitions(_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR)

if(DEFINED CACHE{EDPE_VERSION} AND NOT "$CACHE{EDPE_VERSION}" STREQUAL "")
    set(EDPE_BUILD_VERSION "$CACHE{EDPE_VERSION}")
else()
    set(EDPE_BUILD_VERSION "dev")
endif()

set(EDPE_GIT_HASH "unknown")
find_package(Git QUIET)
if(GIT_FOUND)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse --short=7 HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE _edpe_git_sha
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _edpe_git_res
        ERROR_QUIET
    )
    if(_edpe_git_res EQUAL 0 AND NOT "${_edpe_git_sha}" STREQUAL "")
        execute_process(
            COMMAND "${GIT_EXECUTABLE}" status --porcelain --untracked-files=no
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            OUTPUT_VARIABLE _edpe_git_dirty
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
        )
        if(NOT "${_edpe_git_dirty}" STREQUAL "")
            set(EDPE_GIT_HASH "${_edpe_git_sha}-dirty")
        else()
            set(EDPE_GIT_HASH "${_edpe_git_sha}")
        endif()
    endif()
endif()

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "EDPE requires 64-bit Windows")
endif()

option(EDPE_ENABLE_ASAN "Enable MSVC AddressSanitizer (/fsanitize=address)" OFF)
option(EDPE_ENABLE_LTCG "Enable MSVC Whole Program Optimization (/GL + /LTCG) for EDPE_DXGI" ON)
option(EDPE_EMBED_DEBUG_INFO "Compile EDPE runtime libraries with /Z7 for sccache-friendly PDB generation" OFF)
option(EDPE_RELEASE_DEBUG_SYMBOLS "Emit Release debug symbols (/DEBUG + /MAP + dxgi.pdb) for EDPE_DXGI" OFF)
if(EDPE_ENABLE_ASAN AND MSVC)
    add_compile_options(/fsanitize=address)
    # Prebuilt SDK static libraries (FidelityFX DX11) are compiled without ASan STL annotations.
    add_compile_definitions(_DISABLE_STRING_ANNOTATION _DISABLE_VECTOR_ANNOTATION _DISABLE_OPTIONAL_ANNOTATION)
    add_link_options(/INCREMENTAL:NO)
endif()

option(EDPE_BUILD_PROBES "Build standalone NGX probe executables by default" OFF)
option(EDPE_BUILD_TEST_MODULE "Build the developer test module (tools/test_module) by default" OFF)

set(NGX_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/DLSS")
if(EXISTS "${NGX_SDK_DIR}/include/nvsdk_ngx.h")
    set(EDPE_HAVE_NGX TRUE)
else()
    set(EDPE_HAVE_NGX FALSE)
endif()

set(FFX_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/ffx-dx11")
if(NOT EXISTS "${FFX_SDK_DIR}/include/FidelityFX/host/ffx_fsr3upscaler.h")
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        message(STATUS "Fetching FidelityFX DX11 SDK...")
        execute_process(
            COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tools/fetch_ffx_dx11.py"
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            RESULT_VARIABLE FFX_FETCH_RES
        )
    endif()
endif()
if(EXISTS "${FFX_SDK_DIR}/include/FidelityFX/host/ffx_fsr3upscaler.h")
    set(EDPE_HAVE_FSR TRUE)
else()
    set(EDPE_HAVE_FSR FALSE)
endif()

set(FFX_FG_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/ffx-sdk/Kits/FidelityFX")
if(EXISTS "${FFX_FG_SDK_DIR}/framegeneration/include/ffx_framegeneration.h")
    set(EDPE_HAVE_FFX_FG TRUE)
else()
    set(EDPE_HAVE_FFX_FG FALSE)
endif()

# FSR 4 (ML upscaler) through the D3D11/D3D12 bridge: needs the FidelityFX SDK headers and the signed
# amd_fidelityfx_upscaler_dx12.dll. Optional D3D12 Agility SDK runtime (D3D12Core.dll) in external/agility
# is staged under D3D12/ and used when present.
set(EDPE_AGILITY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/agility")
option(EDPE_REQUIRE_FSR4 "Fail the configure step when the FSR 4 inputs are missing instead of building the stub" OFF)
set(EDPE_FSR4_INPUTS
    "${FFX_FG_SDK_DIR}/framegeneration/include/ffx_framegeneration.h"
    "${FFX_FG_SDK_DIR}/upscalers/include/ffx_upscale.h"
    "${FFX_FG_SDK_DIR}/signedbin/amd_fidelityfx_upscaler_dx12.dll")
set(EDPE_HAVE_FFX_FSR4 TRUE)
set(EDPE_FSR4_MISSING "")
foreach(input IN LISTS EDPE_FSR4_INPUTS)
    if(NOT EXISTS "${input}")
        set(EDPE_HAVE_FFX_FSR4 FALSE)
        string(APPEND EDPE_FSR4_MISSING "\n  ${input}")
    endif()
endforeach()
if(EDPE_HAVE_FFX_FSR4)
    message(STATUS "FSR 4: enabled (FidelityFX upscaler headers and signed upscaler DLL found)")
elseif(EDPE_REQUIRE_FSR4)
    message(FATAL_ERROR "EDPE_REQUIRE_FSR4 is ON but the FSR 4 inputs are missing (run tools/fetch_fsr4_runtime.py):${EDPE_FSR4_MISSING}")
else()
    message(STATUS "FSR 4: disabled, building the stub (missing:${EDPE_FSR4_MISSING})")
endif()

set(STREAMLINE_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/streamline")
if(EXISTS "${STREAMLINE_SDK_DIR}/include/sl_dlss_g.h")
    set(EDPE_HAVE_STREAMLINE TRUE)
else()
    set(EDPE_HAVE_STREAMLINE FALSE)
endif()

# Intel XeSS runtime (external/xess/libxess.dll): loaded dynamically at runtime through the D3D11/D3D12 bridge.
# When EDPE_AUTO_FETCH_XESS is ON (default) and libxess.dll is missing, CMake fetches the official Intel XeSS SDK
# redistributable automatically via tools/fetch_xess_runtime.py.
set(XESS_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/xess")
option(EDPE_AUTO_FETCH_XESS "Automatically download official Intel XeSS runtime (libxess.dll) when missing" ON)
option(EDPE_REQUIRE_XESS "Fail the configure step when Intel XeSS runtime (libxess.dll) is missing" OFF)
if(EDPE_AUTO_FETCH_XESS AND NOT EXISTS "${XESS_SDK_DIR}/libxess.dll")
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        message(STATUS "Fetching Intel XeSS runtime (libxess.dll)...")
        execute_process(
            COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tools/fetch_xess_runtime.py"
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            RESULT_VARIABLE XESS_FETCH_RES
        )
        if(NOT XESS_FETCH_RES EQUAL 0)
            message(WARNING "tools/fetch_xess_runtime.py exited with code ${XESS_FETCH_RES}; Intel XeSS runtime will not be staged")
        endif()
    endif()
endif()
if(EXISTS "${XESS_SDK_DIR}/libxess.dll")
    set(EDPE_HAVE_XESS TRUE)
    message(STATUS "Intel XeSS runtime: found (${XESS_SDK_DIR}/libxess.dll)")
elseif(EDPE_REQUIRE_XESS)
    message(FATAL_ERROR "EDPE_REQUIRE_XESS is ON but ${XESS_SDK_DIR}/libxess.dll is missing (run tools/fetch_xess_runtime.py)")
else()
    set(EDPE_HAVE_XESS FALSE)
    message(STATUS "Intel XeSS runtime: not found (build succeeds; place libxess.dll next to dxgi.dll or run tools/fetch_xess_runtime.py)")
endif()

set(LOADING_CHAR_FBX "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/loading_character.fbx")
set(LOADING_DANCER_BIN "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/loading_dancer.bin")
if(EXISTS "${LOADING_CHAR_FBX}")
    set(_need_bake FALSE)
    if(NOT EXISTS "${LOADING_DANCER_BIN}")
        set(_need_bake TRUE)
    elseif("${LOADING_CHAR_FBX}" IS_NEWER_THAN "${LOADING_DANCER_BIN}" OR
           "${CMAKE_CURRENT_SOURCE_DIR}/tools/bake_loading_mesh.py" IS_NEWER_THAN "${LOADING_DANCER_BIN}")
        set(_need_bake TRUE)
    endif()
    if(_need_bake)
        find_package(Python3 COMPONENTS Interpreter QUIET)
        if(Python3_Interpreter_FOUND)
            message(STATUS "Baking loading screen character mesh...")
            execute_process(
                COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tools/bake_loading_mesh.py"
                    --input "${LOADING_CHAR_FBX}" --output "${LOADING_DANCER_BIN}"
                WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                RESULT_VARIABLE BAKE_RES
            )
            if(NOT BAKE_RES EQUAL 0)
                message(FATAL_ERROR "Failed to bake loading_character.fbx (exit ${BAKE_RES})")
            endif()
        else()
            message(WARNING "Python3 not found: cannot bake loading_character.fbx")
        endif()
    endif()
endif()

# Shared core modules compiled once and linked by EDPE_DXGI and unit/integration tests.
add_library(EDPE_CORE STATIC
    src/amd_antilag2_backend.cpp
    src/amd_antilag2_dx12_backend.cpp
    src/intel_xell_backend.cpp
    src/amd_fsr4_engine.cpp
    src/amd_fsr_fg_backend.cpp
    src/crash_logger.cpp
    src/d3d12_bridge.cpp
    src/d3d12_presenter.cpp
    src/discord_rpc.cpp
    src/dittosr_pass.cpp
    src/dxbc_hash.cpp
    src/dxbc_skin_clone.cpp
    src/fg_backend.cpp
    src/fg_integration.cpp
    src/fg_ui_pack_pass.cpp
    src/frame_limiter.cpp
    src/gbuffer_debug_pass.cpp
    src/gbuffer_reactive_pass.cpp
    src/gbuffer_tracker.cpp
    src/gbuffer_unpack_pass.cpp
    src/hud_debug_pass.cpp
    src/intel_xess_engine.cpp
    src/keybinds.cpp
    src/latency_manager.cpp
    src/linear_blit_pass.cpp
    src/loading_mesh.cpp
    src/log.cpp
    src/max_frame_latency.cpp
    src/mod_compat.cpp
    src/motion_pass.cpp
    src/ngx_context.cpp
    src/nvidia_dlss_nr_backend.cpp
    src/nvidia_sl_fg_backend.cpp
    src/nvapi_reflex_backend.cpp
    src/renderdoc_support.cpp
    src/residual_flow_pass.cpp
    src/rva_resolver.cpp
    src/cobra_render_scale_hook.cpp
    src/sampler_bias_manager.cpp
    src/shader_cache.cpp
    src/shader_opt.cpp
    src/sharpen_pass.cpp
    src/skinned_motion_tracker.cpp
    src/specular_aa_pass.cpp
    src/station_opt.cpp
    src/station_opt_hooks.cpp
    src/system_info.cpp
    src/taa_pass.cpp
    src/ui_composite_pass.cpp
    src/update_checker.cpp
    src/upscaler_backend.cpp
    src/version.cpp
    src/weapon_motion.cpp
)
target_compile_features(EDPE_CORE PUBLIC cxx_std_20)
target_compile_definitions(EDPE_CORE PUBLIC WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(EDPE_CORE PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_include_directories(EDPE_CORE PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/external")
if(MSVC AND NOT EDPE_ENABLE_ASAN)
    target_compile_options(EDPE_CORE PRIVATE $<$<CONFIG:Release,RelWithDebInfo>:/Oi;/Ot;/Gw>)
    if(EDPE_EMBED_DEBUG_INFO OR EDPE_RELEASE_DEBUG_SYMBOLS)
        target_compile_options(EDPE_CORE PRIVATE $<$<CONFIG:Release,RelWithDebInfo>:/Z7>)
    endif()
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/loading_dancer.bin")
    set_source_files_properties(src/loading_mesh.cpp PROPERTIES
        COMPILE_DEFINITIONS EDPE_HAVE_EMBEDDED_LOADING_MESH=1)
endif()
set(_edpe_version_defs EDPE_GIT_HASH="${EDPE_GIT_HASH}")
if(NOT EDPE_BUILD_VERSION STREQUAL "dev")
    list(APPEND _edpe_version_defs EDPE_VERSION="${EDPE_BUILD_VERSION}")
endif()
set_source_files_properties(src/version.cpp PROPERTIES
    COMPILE_DEFINITIONS "${_edpe_version_defs}")
target_link_libraries(EDPE_CORE PUBLIC d3dcompiler dbghelp winhttp)

option(EDPE_PRECOMPILE_MOTION_SHADERS "Precompile MotionPass HLSL shaders with fxc.exe at build time" ON)
if(EDPE_PRECOMPILE_MOTION_SHADERS)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    set(_edpe_fxc_hints "")
    if(DEFINED ENV{WindowsSdkDir} AND DEFINED ENV{WindowsSDKVersion})
        string(REGEX REPLACE "[/\\\\]+$" "" _edpe_sdk_dir "$ENV{WindowsSdkDir}")
        string(REGEX REPLACE "[/\\\\]+$" "" _edpe_sdk_ver "$ENV{WindowsSDKVersion}")
        list(APPEND _edpe_fxc_hints "${_edpe_sdk_dir}/bin/${_edpe_sdk_ver}/x64")
    endif()
    set(_edpe_winkits_globs "C:/Program Files (x86)/Windows Kits/10/bin/*/x64")
    set(_edpe_pf86_var "ProgramFiles(x86)")
    if(DEFINED ENV{${_edpe_pf86_var}})
        list(APPEND _edpe_winkits_globs "$ENV{${_edpe_pf86_var}}/Windows Kits/10/bin/*/x64")
    endif()
    if(DEFINED ENV{ProgramFiles})
        list(APPEND _edpe_winkits_globs "$ENV{ProgramFiles}/Windows Kits/10/bin/*/x64")
    endif()
    file(GLOB _edpe_winkits_x64 LIST_DIRECTORIES true ${_edpe_winkits_globs})
    if(_edpe_winkits_x64)
        list(SORT _edpe_winkits_x64 COMPARE NATURAL ORDER DESCENDING)
        list(APPEND _edpe_fxc_hints ${_edpe_winkits_x64})
    endif()
    find_program(EDPE_FXC_EXECUTABLE
        NAMES fxc fxc.exe
        HINTS ${_edpe_fxc_hints})
    if(NOT EDPE_FXC_EXECUTABLE)
        message(FATAL_ERROR
            "EDPE_PRECOMPILE_MOTION_SHADERS is ON, but fxc.exe was not found in PATH or Windows Kits/10/bin/*/x64. "
            "Install the Windows 10/11 SDK or configure with -DEDPE_PRECOMPILE_MOTION_SHADERS=OFF for local non-FXC builds.")
    endif()
    message(STATUS "MotionPass FXC precompilation: enabled (${EDPE_FXC_EXECUTABLE})")

    set(EDPE_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
    set(EDPE_MOTION_SHADERS_DXBC_HEADER "${EDPE_GENERATED_DIR}/motion_shaders_dxbc.h")
    add_custom_command(
        OUTPUT "${EDPE_MOTION_SHADERS_DXBC_HEADER}"
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/compile_motion_shaders.py"
            --input "${CMAKE_CURRENT_SOURCE_DIR}/src/motion_shader.h"
            --output "${EDPE_MOTION_SHADERS_DXBC_HEADER}"
            --fxc "${EDPE_FXC_EXECUTABLE}"
        DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/src/motion_shader.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/tools/compile_motion_shaders.py"
        COMMENT "Precompiling MotionPass HLSL shaders with fxc.exe"
        VERBATIM
    )
    add_custom_target(edpe_motion_shaders_dxbc DEPENDS "${EDPE_MOTION_SHADERS_DXBC_HEADER}")
    add_dependencies(EDPE_CORE edpe_motion_shaders_dxbc)
    target_include_directories(EDPE_CORE PRIVATE "${EDPE_GENERATED_DIR}")
    target_compile_definitions(EDPE_CORE PRIVATE EDPE_HAS_PRECOMPILED_MOTION_SHADERS=1)
else()
    message(STATUS "MotionPass FXC precompilation: disabled (using runtime D3DCompile)")
    target_compile_definitions(EDPE_CORE PRIVATE EDPE_HAS_PRECOMPILED_MOTION_SHADERS=0)
endif()

if(EDPE_HAVE_NGX)
    target_include_directories(EDPE_CORE PUBLIC "${NGX_SDK_DIR}/include")
    target_compile_definitions(EDPE_CORE PUBLIC EDPE_ENABLE_NGX=1)
    target_link_libraries(EDPE_CORE PUBLIC
        "$<IF:$<CONFIG:Debug>,${NGX_SDK_DIR}/lib/Windows_x86_64/x64/nvsdk_ngx_d_dbg.lib,${NGX_SDK_DIR}/lib/Windows_x86_64/x64/nvsdk_ngx_d.lib>"
        version)
endif()

if(EDPE_HAVE_FSR)
    target_include_directories(EDPE_CORE PUBLIC "${FFX_SDK_DIR}/include")
    target_compile_definitions(EDPE_CORE PUBLIC EDPE_ENABLE_FSR=1)
    target_link_libraries(EDPE_CORE PUBLIC
        "${FFX_SDK_DIR}/lib/ffx_fsr3upscaler_x64.lib"
        "${FFX_SDK_DIR}/lib/ffx_backend_dx11_x64.lib")
endif()

if(EDPE_HAVE_FFX_FG)
    target_include_directories(EDPE_CORE PUBLIC
        "${FFX_FG_SDK_DIR}/api/include"
        "${FFX_FG_SDK_DIR}/framegeneration/include")
    target_compile_definitions(EDPE_CORE PUBLIC EDPE_ENABLE_FFX_FG=1)
endif()

if(EDPE_HAVE_FFX_FSR4)
    target_include_directories(EDPE_CORE PUBLIC
        "${FFX_FG_SDK_DIR}/api/include"
        "${FFX_FG_SDK_DIR}/upscalers/include")
    target_compile_definitions(EDPE_CORE PUBLIC EDPE_ENABLE_FFX_FSR4=1)
endif()

if(EDPE_HAVE_STREAMLINE)
    target_include_directories(EDPE_CORE PUBLIC "${STREAMLINE_SDK_DIR}/include")
    target_compile_definitions(EDPE_CORE PUBLIC EDPE_ENABLE_STREAMLINE=1)
endif()

# Copy SDK runtime DLLs once into the build output directory to avoid duplicate POST_BUILD races.
if(CMAKE_CONFIGURATION_TYPES)
    set(_edpe_bin_dir "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
else()
    set(_edpe_bin_dir "${CMAKE_CURRENT_BINARY_DIR}")
endif()
set(_edpe_runtime_dll_cmds COMMAND ${CMAKE_COMMAND} -E make_directory "${_edpe_bin_dir}")
if(EDPE_HAVE_NGX AND EXISTS "${NGX_SDK_DIR}/lib/Windows_x86_64/rel/nvngx_dlss.dll")
    list(APPEND _edpe_runtime_dll_cmds
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${NGX_SDK_DIR}/lib/Windows_x86_64/rel/nvngx_dlss.dll" "${_edpe_bin_dir}/")
endif()
if(EDPE_HAVE_FFX_FG AND EXISTS "${FFX_FG_SDK_DIR}/signedbin/amd_fidelityfx_loader_dx12.dll")
    list(APPEND _edpe_runtime_dll_cmds
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${FFX_FG_SDK_DIR}/signedbin/amd_fidelityfx_loader_dx12.dll" "${_edpe_bin_dir}/"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${FFX_FG_SDK_DIR}/signedbin/amd_fidelityfx_framegeneration_dx12.dll" "${_edpe_bin_dir}/")
endif()
if(EDPE_HAVE_FFX_FSR4)
    list(APPEND _edpe_runtime_dll_cmds
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${FFX_FG_SDK_DIR}/signedbin/amd_fidelityfx_loader_dx12.dll" "${_edpe_bin_dir}/"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${FFX_FG_SDK_DIR}/signedbin/amd_fidelityfx_upscaler_dx12.dll" "${_edpe_bin_dir}/")
    if(EXISTS "${EDPE_AGILITY_DIR}/D3D12Core.dll")
        list(APPEND _edpe_runtime_dll_cmds
            COMMAND ${CMAKE_COMMAND} -E make_directory "${_edpe_bin_dir}/D3D12"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${EDPE_AGILITY_DIR}/D3D12Core.dll" "${_edpe_bin_dir}/D3D12/")
    endif()
endif()
if(EDPE_HAVE_STREAMLINE AND EXISTS "${STREAMLINE_SDK_DIR}/bin/x64/sl.interposer.dll")
    foreach(_sl_dll
            sl.interposer.dll
            sl.common.dll
            sl.dlss.dll
            sl.dlss_g.dll
            sl.reflex.dll
            sl.pcl.dll
            nvngx_dlssg.dll)
        if(EXISTS "${STREAMLINE_SDK_DIR}/bin/x64/${_sl_dll}")
            list(APPEND _edpe_runtime_dll_cmds
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${STREAMLINE_SDK_DIR}/bin/x64/${_sl_dll}" "${_edpe_bin_dir}/")
        endif()
    endforeach()
endif()
if(EDPE_HAVE_XESS AND EXISTS "${XESS_SDK_DIR}/libxess.dll")
    list(APPEND _edpe_runtime_dll_cmds
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${XESS_SDK_DIR}/libxess.dll" "${_edpe_bin_dir}/")
endif()
add_custom_target(edpe_runtime_dlls ${_edpe_runtime_dll_cmds})

add_library(EDPE_DXGI SHARED
    src/dxgi_proxy.def
    src/dllmain.cpp
    src/d3d11_proxy.cpp
    src/dxgi_proxy.cpp
    src/dxgi_observer.cpp
    src/context_census.cpp
    src/ui.cpp
    src/ui_theme.cpp
    src/ui_blur_pass.cpp
    src/perf_overlay.cpp
    src/input_hook.cpp
    src/celestial_motion.cpp
    src/station_motion.cpp
    src/ui_layer.cpp
    src/ui_layer.h
    src/shaders/ui_layer_composite_cs.hlsl
    src/jitter_logger.cpp
    src/jitter_debug_pass.cpp
    src/motion_class_debug_pass.cpp
    src/jitter_view_recorder.cpp
)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/loading_dancer.bin")
    target_sources(EDPE_DXGI PRIVATE src/loading_mesh.rc)
    set_source_files_properties(src/loading_mesh.rc PROPERTIES
        OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/assets/loading_dancer.bin")
endif()
set_source_files_properties(src/shaders/ui_layer_composite_cs.hlsl PROPERTIES HEADER_FILE_ONLY TRUE)
set_target_properties(EDPE_DXGI PROPERTIES OUTPUT_NAME dxgi)
if(MSVC AND NOT EDPE_ENABLE_ASAN)
    if(EDPE_ENABLE_LTCG)
        target_compile_options(EDPE_DXGI PRIVATE $<$<CONFIG:Release,RelWithDebInfo>:/Oi;/Ot;/Gw;/GL>)
        target_link_options(EDPE_DXGI PRIVATE $<$<CONFIG:Release,RelWithDebInfo>:/LTCG;/OPT:REF;/OPT:ICF>)
    else()
        target_compile_options(EDPE_DXGI PRIVATE $<$<CONFIG:Release,RelWithDebInfo>:/Oi;/Ot;/Gw>)
        target_link_options(EDPE_DXGI PRIVATE $<$<CONFIG:Release,RelWithDebInfo>:/OPT:REF;/OPT:ICF>)
    endif()
    if(EDPE_EMBED_DEBUG_INFO OR EDPE_RELEASE_DEBUG_SYMBOLS)
        target_compile_options(EDPE_DXGI PRIVATE $<$<CONFIG:Release,RelWithDebInfo>:/Z7>)
    endif()
    if(EDPE_RELEASE_DEBUG_SYMBOLS)
        target_link_options(EDPE_DXGI PRIVATE $<$<CONFIG:Release,RelWithDebInfo>:/DEBUG;/MAP;/PDBALTPATH:%_PDB%>)
    endif()
endif()
add_library(EDPE ALIAS EDPE_DXGI)

option(EDPE_CRASH_TEST "Trigger intentional crash after startup to test logger" OFF)
if(EDPE_CRASH_TEST)
    target_compile_definitions(EDPE_DXGI PRIVATE EDPE_CRASH_TEST=1)
endif()

add_library(EDPE_IMGUI STATIC
    external/imgui/imgui.cpp
    external/imgui/imgui_draw.cpp
    external/imgui/imgui_tables.cpp
    external/imgui/imgui_widgets.cpp
    external/imgui/backends/imgui_impl_win32.cpp
    external/imgui/backends/imgui_impl_dx11.cpp)
target_include_directories(EDPE_IMGUI PUBLIC external/imgui external/imgui/backends)
target_compile_definitions(EDPE_IMGUI PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC AND NOT EDPE_ENABLE_ASAN)
    target_compile_options(EDPE_IMGUI PRIVATE $<$<CONFIG:Release,RelWithDebInfo>:/Oi;/Ot;/Gw>)
    if(EDPE_EMBED_DEBUG_INFO OR EDPE_RELEASE_DEBUG_SYMBOLS)
        target_compile_options(EDPE_IMGUI PRIVATE $<$<CONFIG:Release,RelWithDebInfo>:/Z7>)
    endif()
endif()
target_link_libraries(EDPE_DXGI PRIVATE EDPE_CORE EDPE_IMGUI dxguid shell32)
add_dependencies(EDPE_DXGI edpe_runtime_dlls)

enable_testing()
add_executable(temporal_math_test tests/temporal_math.cpp)
target_compile_features(temporal_math_test PRIVATE cxx_std_20)
target_include_directories(temporal_math_test PRIVATE src)
add_test(NAME temporal_math COMMAND temporal_math_test)
add_executable(camera_delta_test tests/camera_delta.cpp)
target_compile_features(camera_delta_test PRIVATE cxx_std_20)
target_include_directories(camera_delta_test PRIVATE src)
add_test(NAME camera_delta COMMAND camera_delta_test)
add_executable(camera_trace_test tests/camera_trace_test.cpp)
target_compile_features(camera_trace_test PRIVATE cxx_std_20)
target_compile_definitions(camera_trace_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(camera_trace_test PRIVATE src)
target_link_libraries(camera_trace_test PRIVATE EDPE_CORE)
add_test(NAME camera_trace COMMAND camera_trace_test)
add_executable(binary_trace_replay_test tests/binary_trace_replay_test.cpp)
target_compile_features(binary_trace_replay_test PRIVATE cxx_std_20)
target_compile_definitions(binary_trace_replay_test PRIVATE EDPE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_include_directories(binary_trace_replay_test PRIVATE src tests)
add_test(NAME binary_trace_replay COMMAND binary_trace_replay_test)
add_executable(jump_debug_trap_test tests/jump_debug_trap_test.cpp)
target_compile_features(jump_debug_trap_test PRIVATE cxx_std_20)
target_include_directories(jump_debug_trap_test PRIVATE src)
add_test(NAME jump_debug_trap COMMAND jump_debug_trap_test)
add_executable(renderdoc_trap_test tests/renderdoc_trap_test.cpp)
target_compile_features(renderdoc_trap_test PRIVATE cxx_std_20)
target_include_directories(renderdoc_trap_test PRIVATE src)
add_test(NAME renderdoc_trap COMMAND renderdoc_trap_test)
add_executable(motion_stage2_test tests/motion_stage2.cpp)
target_compile_features(motion_stage2_test PRIVATE cxx_std_20)
target_compile_definitions(motion_stage2_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(motion_stage2_test PRIVATE src)
add_test(NAME motion_stage2 COMMAND motion_stage2_test)
add_executable(depth_planarity_test tests/depth_planarity_test.cpp)
target_compile_features(depth_planarity_test PRIVATE cxx_std_20)
target_include_directories(depth_planarity_test PRIVATE src)
add_test(NAME depth_planarity COMMAND depth_planarity_test)
add_executable(station_motion_test tests/station_motion_test.cpp)
target_compile_features(station_motion_test PRIVATE cxx_std_20)
target_compile_definitions(station_motion_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(station_motion_test PRIVATE src)
add_test(NAME station_motion COMMAND station_motion_test)
add_executable(station_opt_test tests/station_opt_test.cpp)
target_link_libraries(station_opt_test PRIVATE EDPE_CORE d3d11)
add_test(NAME station_opt COMMAND station_opt_test)
add_executable(rva_resolver_test tests/rva_resolver_test.cpp)
target_link_libraries(rva_resolver_test PRIVATE EDPE_CORE)
add_test(NAME rva_resolver COMMAND rva_resolver_test)
add_executable(render_scale_sync_test tests/render_scale_sync_test.cpp)
target_compile_features(render_scale_sync_test PRIVATE cxx_std_20)
target_include_directories(render_scale_sync_test PRIVATE src)
add_test(NAME render_scale_sync COMMAND render_scale_sync_test)
add_executable(drs_controller_test tests/drs_controller_test.cpp)
target_compile_features(drs_controller_test PRIVATE cxx_std_20)
target_include_directories(drs_controller_test PRIVATE src)
add_test(NAME drs_controller COMMAND drs_controller_test)
add_executable(capture_format_test tests/capture_format.cpp)
target_compile_features(capture_format_test PRIVATE cxx_std_20)
target_include_directories(capture_format_test PRIVATE src)

add_test(NAME capture_format COMMAND capture_format_test)
add_executable(cb_map_bounce_test tests/cb_map_bounce_test.cpp)
target_compile_features(cb_map_bounce_test PRIVATE cxx_std_20)
target_include_directories(cb_map_bounce_test PRIVATE src)
add_test(NAME cb_map_bounce COMMAND cb_map_bounce_test)
add_executable(gpu_vendor_test tests/gpu_vendor_test.cpp)
target_compile_features(gpu_vendor_test PRIVATE cxx_std_20)
target_include_directories(gpu_vendor_test PRIVATE src)
add_test(NAME gpu_vendor COMMAND gpu_vendor_test)
add_executable(clip_cursor_state_test tests/clip_cursor_state_test.cpp)
target_compile_features(clip_cursor_state_test PRIVATE cxx_std_20)
target_include_directories(clip_cursor_state_test PRIVATE src)
add_test(NAME clip_cursor_state COMMAND clip_cursor_state_test)
add_executable(context_state_shadow_test tests/context_state_shadow_test.cpp)
target_compile_features(context_state_shadow_test PRIVATE cxx_std_20)
target_compile_definitions(context_state_shadow_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(context_state_shadow_test PRIVATE src)
add_test(NAME context_state_shadow COMMAND context_state_shadow_test)
add_executable(state_filter_warp_test tests/state_filter_warp_test.cpp)
target_compile_features(state_filter_warp_test PRIVATE cxx_std_20)
target_compile_definitions(state_filter_warp_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(state_filter_warp_test PRIVATE src)
target_link_libraries(state_filter_warp_test PRIVATE EDPE_CORE d3d11)
add_test(NAME state_filter_warp COMMAND state_filter_warp_test)
add_executable(structural_standdown_test tests/structural_standdown_test.cpp)
target_compile_features(structural_standdown_test PRIVATE cxx_std_20)
target_include_directories(structural_standdown_test PRIVATE src)
add_test(NAME structural_standdown COMMAND structural_standdown_test)
add_executable(vs_cb1_cache_test tests/vs_cb1_cache_test.cpp)
target_compile_features(vs_cb1_cache_test PRIVATE cxx_std_20)
target_compile_definitions(vs_cb1_cache_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(vs_cb1_cache_test PRIVATE src)
add_test(NAME vs_cb1_cache COMMAND vs_cb1_cache_test)
add_executable(gpu_pass_profiler_test tests/gpu_pass_profiler_test.cpp)
target_compile_features(gpu_pass_profiler_test PRIVATE cxx_std_20)
target_compile_definitions(gpu_pass_profiler_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(gpu_pass_profiler_test PRIVATE src)
target_link_libraries(gpu_pass_profiler_test PRIVATE d3d11)
add_test(NAME gpu_pass_profiler COMMAND gpu_pass_profiler_test)
add_executable(shader_dump_targets_test tests/shader_dump_targets_test.cpp)
target_compile_features(shader_dump_targets_test PRIVATE cxx_std_20)
target_compile_definitions(shader_dump_targets_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(shader_dump_targets_test PRIVATE src)
add_test(NAME shader_dump_targets COMMAND shader_dump_targets_test)

add_executable(shadow_atlas_probe_test tests/shadow_atlas_probe_test.cpp)
target_compile_features(shadow_atlas_probe_test PRIVATE cxx_std_20)
target_compile_definitions(shadow_atlas_probe_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(shadow_atlas_probe_test PRIVATE src)
add_test(NAME shadow_atlas_probe COMMAND shadow_atlas_probe_test)

add_executable(shadow_cascade_probe_test tests/shadow_cascade_probe_test.cpp)
target_compile_features(shadow_cascade_probe_test PRIVATE cxx_std_20)
target_compile_definitions(shadow_cascade_probe_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(shadow_cascade_probe_test PRIVATE src)
add_test(NAME shadow_cascade_probe COMMAND shadow_cascade_probe_test)

add_executable(shadow_cascade_amortize_test tests/shadow_cascade_amortize_test.cpp)
target_compile_features(shadow_cascade_amortize_test PRIVATE cxx_std_20)
target_compile_definitions(shadow_cascade_amortize_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(shadow_cascade_amortize_test PRIVATE src)
add_test(NAME shadow_cascade_amortize COMMAND shadow_cascade_amortize_test)

add_executable(stutter_probe_test tests/stutter_probe_test.cpp)
target_compile_features(stutter_probe_test PRIVATE cxx_std_20)
target_compile_definitions(stutter_probe_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(stutter_probe_test PRIVATE src)
add_test(NAME stutter_probe COMMAND stutter_probe_test)

add_executable(shadow_atlas_upgrade_test tests/shadow_atlas_upgrade_test.cpp)
target_compile_features(shadow_atlas_upgrade_test PRIVATE cxx_std_20)
target_compile_definitions(shadow_atlas_upgrade_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(shadow_atlas_upgrade_test PRIVATE src)
add_test(NAME shadow_atlas_upgrade COMMAND shadow_atlas_upgrade_test)

add_executable(shader_opt_test tests/shader_opt_test.cpp)
target_link_libraries(shader_opt_test PRIVATE EDPE_CORE d3dcompiler)
add_test(NAME shader_opt COMMAND shader_opt_test)
add_executable(sampler_bias_test tests/sampler_bias_test.cpp)
target_link_libraries(sampler_bias_test PRIVATE EDPE_CORE d3d11)
add_test(NAME sampler_bias COMMAND sampler_bias_test)
add_executable(atomic_file_test tests/atomic_file_test.cpp)
target_link_libraries(atomic_file_test PRIVATE EDPE_CORE d3d11 dxgi)
add_test(NAME atomic_file COMMAND atomic_file_test)
add_executable(fxcfg_scanner_test tests/fxcfg_scanner_test.cpp)
target_compile_features(fxcfg_scanner_test PRIVATE cxx_std_20)
target_include_directories(fxcfg_scanner_test PRIVATE src)
add_test(NAME fxcfg_scanner COMMAND fxcfg_scanner_test)
add_executable(dxgi_vendor_fix_test tests/dxgi_vendor_fix_test.cpp)
target_compile_features(dxgi_vendor_fix_test PRIVATE cxx_std_20)
target_compile_definitions(dxgi_vendor_fix_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(dxgi_vendor_fix_test PRIVATE src)
target_link_libraries(dxgi_vendor_fix_test PRIVATE dxgi dxguid)
add_test(NAME dxgi_vendor_fix COMMAND dxgi_vendor_fix_test)
add_executable(vram_budget_cap_test tests/vram_budget_cap_test.cpp)
target_compile_definitions(vram_budget_cap_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(vram_budget_cap_test PRIVATE EDPE_CORE dxgi dxguid)
add_test(NAME vram_budget_cap COMMAND vram_budget_cap_test)
add_executable(dxgi_chain_guard_test tests/dxgi_chain_guard_test.cpp)
target_compile_features(dxgi_chain_guard_test PRIVATE cxx_std_20)
target_compile_definitions(dxgi_chain_guard_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(dxgi_chain_guard_test PRIVATE src)
add_test(NAME dxgi_chain_guard COMMAND dxgi_chain_guard_test)
add_executable(shader_cache_test tests/shader_cache_test.cpp)
target_link_libraries(shader_cache_test PRIVATE EDPE_CORE)
add_test(NAME shader_cache COMMAND shader_cache_test)
add_executable(frame_limiter_test tests/frame_limiter_test.cpp)
target_link_libraries(frame_limiter_test PRIVATE EDPE_CORE)
add_test(NAME frame_limiter COMMAND frame_limiter_test)

add_executable(pacing_arbitration_test tests/pacing_arbitration_test.cpp)
target_link_libraries(pacing_arbitration_test PRIVATE EDPE_CORE)
add_test(NAME pacing_arbitration COMMAND pacing_arbitration_test)

add_executable(latency_backend_test tests/latency_backend_test.cpp)
target_link_libraries(latency_backend_test PRIVATE EDPE_CORE d3d11)
add_test(NAME latency_backend COMMAND latency_backend_test)

add_executable(amd_antilag2_dx12_test tests/amd_antilag2_dx12_test.cpp)
target_link_libraries(amd_antilag2_dx12_test PRIVATE EDPE_CORE d3d11)
add_test(NAME amd_antilag2_dx12 COMMAND amd_antilag2_dx12_test)

add_executable(sl_pcl_telemetry_test tests/sl_pcl_telemetry_test.cpp)
target_link_libraries(sl_pcl_telemetry_test PRIVATE EDPE_CORE d3d11 dxgi)
add_test(NAME sl_pcl_telemetry COMMAND sl_pcl_telemetry_test)

add_executable(waitable_swapchain_test tests/waitable_swapchain_test.cpp)
target_link_libraries(waitable_swapchain_test PRIVATE EDPE_CORE d3d11 dxgi)
add_test(NAME waitable_swapchain COMMAND waitable_swapchain_test)

add_executable(intel_xell_test tests/intel_xell_test.cpp)
target_link_libraries(intel_xell_test PRIVATE EDPE_CORE d3d11)
add_test(NAME intel_xell COMMAND intel_xell_test)

add_executable(perf_overlay_metrics_test tests/perf_overlay_metrics_test.cpp)
target_link_libraries(perf_overlay_metrics_test PRIVATE EDPE_CORE)
add_test(NAME perf_overlay_metrics COMMAND perf_overlay_metrics_test)
add_executable(profiler_zones_test tests/profiler_zones_test.cpp)
target_link_libraries(profiler_zones_test PRIVATE EDPE_CORE)
add_test(NAME profiler_zones COMMAND profiler_zones_test)

add_executable(d3d11_flip_model_test tests/d3d11_flip_model_test.cpp)
target_link_libraries(d3d11_flip_model_test PRIVATE EDPE_CORE dxgi)
add_test(NAME d3d11_flip_model COMMAND d3d11_flip_model_test)
add_executable(dpi_awareness_test tests/dpi_awareness_test.cpp)
target_link_libraries(dpi_awareness_test PRIVATE EDPE_CORE)
add_test(NAME dpi_awareness COMMAND dpi_awareness_test)

add_executable(thread_affinity_test tests/thread_affinity_test.cpp)
target_link_libraries(thread_affinity_test PRIVATE EDPE_CORE)
add_test(NAME thread_affinity COMMAND thread_affinity_test)

add_executable(ab_perf_telemetry_test tests/ab_perf_telemetry_test.cpp)
target_link_libraries(ab_perf_telemetry_test PRIVATE EDPE_CORE)
add_test(NAME ab_perf_telemetry COMMAND ab_perf_telemetry_test)

add_executable(max_frame_latency_test tests/max_frame_latency_test.cpp)
target_link_libraries(max_frame_latency_test PRIVATE EDPE_CORE d3d11 dxgi)
add_test(NAME max_frame_latency COMMAND max_frame_latency_test)
add_executable(temporal_inputs_test tests/temporal_inputs.cpp)
target_link_libraries(temporal_inputs_test PRIVATE EDPE_CORE d3d11)
add_test(NAME temporal_inputs COMMAND temporal_inputs_test)
add_executable(upscaler_dejitter_test tests/upscaler_dejitter_test.cpp)
target_link_libraries(upscaler_dejitter_test PRIVATE EDPE_CORE d3d11)
add_test(NAME upscaler_dejitter COMMAND upscaler_dejitter_test)
add_executable(motion_gpu_test tests/motion_gpu.cpp)
target_link_libraries(motion_gpu_test PRIVATE EDPE_CORE d3d11)
add_test(NAME motion_gpu COMMAND motion_gpu_test)
add_executable(taa_motion_ghosting_test tests/taa_motion_ghosting_test.cpp)
target_link_libraries(taa_motion_ghosting_test PRIVATE EDPE_CORE d3d11)
add_test(NAME taa_motion_ghosting COMMAND taa_motion_ghosting_test)
add_executable(residual_flow_test tests/residual_flow_test.cpp)
target_link_libraries(residual_flow_test PRIVATE EDPE_CORE d3d11)
add_test(NAME residual_flow COMMAND residual_flow_test)
add_executable(ui_composite_test tests/ui_composite_test.cpp)
target_compile_definitions(ui_composite_test PRIVATE EDPE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(ui_composite_test PRIVATE EDPE_CORE d3d11)
add_test(NAME ui_composite COMMAND ui_composite_test)

add_executable(ui_weapons_layer_test tests/ui_weapons_layer_test.cpp)
target_compile_features(ui_weapons_layer_test PRIVATE cxx_std_20)
target_compile_definitions(ui_weapons_layer_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(ui_weapons_layer_test PRIVATE src)
add_test(NAME ui_weapons_layer COMMAND ui_weapons_layer_test)
add_executable(idle_vram_release_test tests/idle_vram_release_test.cpp src/ui_layer.cpp)
target_compile_definitions(idle_vram_release_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(idle_vram_release_test PRIVATE EDPE_CORE d3d11)
add_test(NAME idle_vram_release COMMAND idle_vram_release_test)
add_executable(transient_surface_pool_test tests/transient_surface_pool_test.cpp)
target_compile_definitions(transient_surface_pool_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(transient_surface_pool_test PRIVATE EDPE_CORE d3d11)
add_test(NAME transient_surface_pool COMMAND transient_surface_pool_test)
add_executable(cb_upload_cache_test tests/cb_upload_cache_test.cpp)
target_compile_definitions(cb_upload_cache_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(cb_upload_cache_test PRIVATE EDPE_CORE d3d11)
add_test(NAME cb_upload_cache COMMAND cb_upload_cache_test)
add_executable(space_dust_opt_test tests/space_dust_opt_test.cpp)
target_compile_definitions(space_dust_opt_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(space_dust_opt_test PRIVATE EDPE_CORE)
add_test(NAME space_dust_opt COMMAND space_dust_opt_test)
add_executable(hud_debug_test tests/hud_debug_test.cpp)
target_link_libraries(hud_debug_test PRIVATE EDPE_CORE d3d11)
add_test(NAME hud_debug COMMAND hud_debug_test)
add_executable(sharpen_pass_test tests/sharpen_pass_test.cpp)
target_link_libraries(sharpen_pass_test PRIVATE EDPE_CORE d3d11)
add_test(NAME sharpen_pass COMMAND sharpen_pass_test)
add_executable(dxbc_fanout_test tests/dxbc_fanout.cpp)
target_link_libraries(dxbc_fanout_test PRIVATE EDPE_CORE d3d11)
add_test(NAME dxbc_fanout COMMAND dxbc_fanout_test)

add_executable(dxbc_skin_clone_test tests/dxbc_skin_clone_test.cpp)
target_link_libraries(dxbc_skin_clone_test PRIVATE EDPE_CORE)
add_test(NAME dxbc_skin_clone COMMAND dxbc_skin_clone_test)

add_executable(dxbc_skin_clone_warp_test tests/dxbc_skin_clone_warp_test.cpp)
target_link_libraries(dxbc_skin_clone_warp_test PRIVATE EDPE_CORE d3d11)
add_test(NAME dxbc_skin_clone_warp COMMAND dxbc_skin_clone_warp_test)

add_executable(skinned_motion_tracker_test tests/skinned_motion_tracker_test.cpp)
target_link_libraries(skinned_motion_tracker_test PRIVATE EDPE_CORE)
add_test(NAME skinned_motion_tracker COMMAND skinned_motion_tracker_test)
add_executable(flare_stab_test tests/flare_stab_test.cpp)
target_link_libraries(flare_stab_test PRIVATE EDPE_CORE d3d11 d3dcompiler)
add_test(NAME flare_stab COMMAND flare_stab_test)
add_executable(tonemap_dither_test tests/tonemap_dither_test.cpp)
target_link_libraries(tonemap_dither_test PRIVATE EDPE_CORE d3d11 d3dcompiler)
add_test(NAME tonemap_dither COMMAND tonemap_dither_test)
add_executable(jitter_view_report_test tests/jitter_view_report_test.cpp)
target_compile_features(jitter_view_report_test PRIVATE cxx_std_20)
target_include_directories(jitter_view_report_test PRIVATE src)
add_test(NAME jitter_view_report COMMAND jitter_view_report_test)
add_executable(crash_logger_test tests/crash_logger_test.cpp)
target_link_libraries(crash_logger_test PRIVATE EDPE_CORE dxgi)
add_test(NAME crash_logger COMMAND crash_logger_test)

add_executable(proxy_chaining_test tests/proxy_chaining_test.cpp)
target_include_directories(proxy_chaining_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(proxy_chaining_test PRIVATE cxx_std_20)
add_test(NAME proxy_chaining COMMAND proxy_chaining_test)

add_executable(edhm_hud_compat_test tests/edhm_hud_compat_test.cpp)
target_include_directories(edhm_hud_compat_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(edhm_hud_compat_test PRIVATE cxx_std_20)
add_test(NAME edhm_hud_compat COMMAND edhm_hud_compat_test)

add_executable(system_info_test tests/system_info_test.cpp)
target_link_libraries(system_info_test PRIVATE EDPE_CORE)
add_test(NAME system_info COMMAND system_info_test)

add_executable(discord_rpc_test tests/discord_rpc.cpp)
target_link_libraries(discord_rpc_test PRIVATE EDPE_CORE)
add_test(NAME discord_rpc COMMAND discord_rpc_test)

add_executable(update_checker_test tests/update_checker_test.cpp)
target_link_libraries(update_checker_test PRIVATE EDPE_CORE)
add_test(NAME update_checker COMMAND update_checker_test)

add_executable(keybinds_test tests/keybinds_test.cpp)
target_link_libraries(keybinds_test PRIVATE EDPE_CORE)
add_test(NAME keybinds COMMAND keybinds_test)

add_executable(ui_keybinds_input_test tests/ui_keybinds_input_test.cpp)
target_link_libraries(ui_keybinds_input_test PRIVATE EDPE_CORE)
add_test(NAME ui_keybinds_input COMMAND ui_keybinds_input_test)
add_executable(dev_mode_test tests/dev_mode_test.cpp)
target_compile_features(dev_mode_test PRIVATE cxx_std_20)
target_include_directories(dev_mode_test PRIVATE src)
add_test(NAME dev_mode COMMAND dev_mode_test)
if(EDPE_ENABLE_ASAN AND MSVC)
    # crash_logger_test intentionally triggers an access violation to verify SEH crash reporting.
    set_tests_properties(crash_logger PROPERTIES ENVIRONMENT "ASAN_OPTIONS=handle_segv=0")
endif()
add_executable(ui_menu_size_test tests/ui_menu_size_test.cpp src/ui_theme.cpp)
target_compile_features(ui_menu_size_test PRIVATE cxx_std_20)
target_compile_definitions(ui_menu_size_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(ui_menu_size_test PRIVATE external/imgui src)
target_link_libraries(ui_menu_size_test PRIVATE EDPE_CORE EDPE_IMGUI)
add_test(NAME ui_menu_size COMMAND ui_menu_size_test)

add_executable(loading_mesh_test tests/loading_mesh_test.cpp)
target_compile_definitions(loading_mesh_test PRIVATE EDPE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(loading_mesh_test PRIVATE EDPE_CORE d3d11)
add_test(NAME loading_mesh COMMAND loading_mesh_test)

add_executable(vtable_hook_test tests/vtable_hook_test.cpp)
target_compile_features(vtable_hook_test PRIVATE cxx_std_20)
target_compile_definitions(vtable_hook_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(vtable_hook_test PRIVATE src)
add_test(NAME vtable_hook COMMAND vtable_hook_test)

add_executable(renderdoc_support_test tests/renderdoc_support_test.cpp)
target_link_libraries(renderdoc_support_test PRIVATE EDPE_CORE d3d11 dxgi)
add_test(NAME renderdoc_support COMMAND renderdoc_support_test)

add_executable(d3d11_d3d12_bridge_test tests/d3d11_d3d12_bridge_test.cpp)
target_link_libraries(d3d11_d3d12_bridge_test PRIVATE EDPE_CORE d3d11 dxgi)
add_test(NAME d3d11_d3d12_bridge COMMAND d3d11_d3d12_bridge_test)

add_executable(d3d12_presenter_test tests/d3d12_presenter_test.cpp)
target_link_libraries(d3d12_presenter_test PRIVATE EDPE_CORE d3d11 dxgi)
add_test(NAME d3d12_presenter COMMAND d3d12_presenter_test)

add_executable(fg_backend_test tests/fg_backend_test.cpp)
target_link_libraries(fg_backend_test PRIVATE EDPE_CORE d3d11 dxgi)
add_test(NAME fg_backend COMMAND fg_backend_test)

add_executable(amd_fsr_fg_test tests/amd_fsr_fg_test.cpp)
target_link_libraries(amd_fsr_fg_test PRIVATE EDPE_CORE d3d11 dxgi)
add_dependencies(amd_fsr_fg_test edpe_runtime_dlls)
add_test(NAME amd_fsr_fg COMMAND amd_fsr_fg_test)

# AMD FSR FG pure version-negotiation & persistent-failure logic: CPU only, no GPU or SDK needed.
add_executable(amd_fsr_fg_logic_test tests/amd_fsr_fg_logic_test.cpp)
target_compile_features(amd_fsr_fg_logic_test PRIVATE cxx_std_20)
target_include_directories(amd_fsr_fg_logic_test PRIVATE src)
add_test(NAME amd_fsr_fg_logic COMMAND amd_fsr_fg_logic_test)

# FSR 4 pure logic (failure gate, provider selection, input mapping): CPU only, no GPU or SDK needed.
add_executable(fsr4_logic_test tests/fsr4_logic_test.cpp)
target_compile_features(fsr4_logic_test PRIVATE cxx_std_20)
target_compile_definitions(fsr4_logic_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(fsr4_logic_test PRIVATE src)
target_link_libraries(fsr4_logic_test PRIVATE d3d11 dxgi)
add_test(NAME fsr4_logic COMMAND fsr4_logic_test)

# Guard that turns a throwing provider call into an error value: CPU only, no GPU or SDK needed.
add_executable(guarded_call_test tests/guarded_call_test.cpp)
target_compile_features(guarded_call_test PRIVATE cxx_std_20)
target_include_directories(guarded_call_test PRIVATE src)
add_test(NAME guarded_call COMMAND guarded_call_test)

# Per-site SEH FaultBudget & module+offset attribution tests.
add_executable(fault_budget_test tests/fault_budget_test.cpp)
target_compile_features(fault_budget_test PRIVATE cxx_std_20)
target_compile_definitions(fault_budget_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(fault_budget_test PRIVATE src)
add_test(NAME fault_budget COMMAND fault_budget_test)
if(EDPE_ENABLE_ASAN AND MSVC)
    set_tests_properties(fault_budget PROPERTIES ENVIRONMENT "ASAN_OPTIONS=handle_segv=0")
endif()

# FSR 4 engine smoke test (skips cleanly when the signed DLLs are not staged or the GPU does not offer FSR 4).
add_executable(amd_fsr4_engine_test tests/amd_fsr4_engine_test.cpp)
target_link_libraries(amd_fsr4_engine_test PRIVATE EDPE_CORE d3d11 dxgi dxguid)
add_dependencies(amd_fsr4_engine_test edpe_runtime_dlls)
add_test(NAME amd_fsr4_engine COMMAND amd_fsr4_engine_test)

# DittoSR native D3D11 pass unit + WARP GPU smoke test.
add_executable(dittosr_pass_test tests/dittosr_pass_test.cpp)
target_link_libraries(dittosr_pass_test PRIVATE EDPE_CORE d3d11 dxgi)
add_test(NAME dittosr_pass COMMAND dittosr_pass_test)

# Intel XeSS logic & fail-open lifecycle unit test (no libxess.dll required).
add_executable(gbuffer_inputs_test tests/gbuffer_inputs_test.cpp)
target_compile_features(gbuffer_inputs_test PRIVATE cxx_std_20)
target_compile_definitions(gbuffer_inputs_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(gbuffer_inputs_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
add_test(NAME gbuffer_inputs COMMAND gbuffer_inputs_test)

add_executable(gbuffer_reactive_pass_test tests/gbuffer_reactive_pass_test.cpp)
target_compile_features(gbuffer_reactive_pass_test PRIVATE cxx_std_20)
target_compile_definitions(gbuffer_reactive_pass_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(gbuffer_reactive_pass_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
add_test(NAME gbuffer_reactive_pass COMMAND gbuffer_reactive_pass_test)

add_executable(gbuffer_unpack_pass_test tests/gbuffer_unpack_pass_test.cpp)
target_compile_features(gbuffer_unpack_pass_test PRIVATE cxx_std_20)
target_compile_definitions(gbuffer_unpack_pass_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(gbuffer_unpack_pass_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
add_test(NAME gbuffer_unpack_pass COMMAND gbuffer_unpack_pass_test)

add_executable(specular_aa_pass_test tests/specular_aa_pass_test.cpp)
target_compile_features(specular_aa_pass_test PRIVATE cxx_std_20)
target_compile_definitions(specular_aa_pass_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_include_directories(specular_aa_pass_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
add_test(NAME specular_aa_pass COMMAND specular_aa_pass_test)

add_executable(nvidia_dlss_nr_test tests/nvidia_dlss_nr_test.cpp)
target_link_libraries(nvidia_dlss_nr_test PRIVATE EDPE_CORE d3d11 dxgi)
add_test(NAME nvidia_dlss_nr COMMAND nvidia_dlss_nr_test)

add_executable(xess_logic_test tests/xess_logic_test.cpp)
target_link_libraries(xess_logic_test PRIVATE EDPE_CORE d3d11 dxgi)
add_test(NAME xess_logic COMMAND xess_logic_test)

add_executable(nvidia_sl_fg_test tests/nvidia_sl_fg_test.cpp)
target_link_libraries(nvidia_sl_fg_test PRIVATE EDPE_CORE d3d11 dxgi)
add_dependencies(nvidia_sl_fg_test edpe_runtime_dlls)
add_test(NAME nvidia_sl_fg COMMAND nvidia_sl_fg_test)

add_executable(fg_integration_test tests/fg_integration_test.cpp)
target_link_libraries(fg_integration_test PRIVATE EDPE_CORE d3d11 dxgi)
add_dependencies(fg_integration_test edpe_runtime_dlls)
add_test(NAME fg_integration COMMAND fg_integration_test)

add_executable(linear_blit_pass_test tests/linear_blit_pass_test.cpp)
target_link_libraries(linear_blit_pass_test PRIVATE EDPE_CORE d3d11 dxgi)
add_test(NAME linear_blit_pass COMMAND linear_blit_pass_test)

if(EDPE_HAVE_NGX AND EDPE_HAVE_STREAMLINE)
    add_executable(ngx_streamline_interop_test tests/ngx_streamline_interop_test.cpp)
    target_link_libraries(ngx_streamline_interop_test PRIVATE EDPE_CORE d3d11 dxgi advapi32 user32)
    add_dependencies(ngx_streamline_interop_test edpe_runtime_dlls)
    add_test(NAME ngx_streamline_interop COMMAND ngx_streamline_interop_test)
endif()

add_executable(proxy_smoke tests/proxy_smoke.cpp)
target_include_directories(proxy_smoke PRIVATE src)
target_link_libraries(proxy_smoke PRIVATE d3dcompiler)
add_test(NAME proxy_smoke COMMAND proxy_smoke $<TARGET_FILE:EDPE_DXGI> $<TARGET_FILE_DIR:proxy_smoke>/edpe.log)
add_test(NAME proxy_shader_probe COMMAND proxy_smoke $<TARGET_FILE:EDPE_DXGI> $<TARGET_FILE_DIR:proxy_smoke>/edpe.log shader-probe)
set_tests_properties(proxy_smoke proxy_shader_probe PROPERTIES RUN_SERIAL TRUE)

# [Proxy] ChainD3D11Dll: a stand-in wrapper d3d11.dll sits next to the test executable, as EDHM does in game.
add_library(d3d11_chain_wrapper SHARED tests/d3d11_chain_wrapper.cpp)
target_link_libraries(d3d11_chain_wrapper PRIVATE d3dcompiler)
target_link_options(d3d11_chain_wrapper PRIVATE "/EXPORT:D3D11CreateDevice=ChainTestCreateDevice")
add_executable(d3d11_chain_test tests/d3d11_chain_test.cpp)
target_include_directories(d3d11_chain_test PRIVATE src)
target_link_libraries(d3d11_chain_test PRIVATE d3d11 d3dcompiler)
add_dependencies(d3d11_chain_test d3d11_chain_wrapper)
set_target_properties(d3d11_chain_wrapper PROPERTIES OUTPUT_NAME d3d11
    ARCHIVE_OUTPUT_NAME d3d11_chain_wrapper)
set_target_properties(d3d11_chain_test PROPERTIES OUTPUT_NAME elitedangerous_d3d11_chain_test)
set_target_properties(d3d11_chain_wrapper d3d11_chain_test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/d3d11_chain$<0:>")
add_test(NAME d3d11_chain COMMAND d3d11_chain_test $<TARGET_FILE:EDPE_DXGI> chain)
add_test(NAME d3d11_chain_off COMMAND d3d11_chain_test $<TARGET_FILE:EDPE_DXGI> off)
set_tests_properties(d3d11_chain d3d11_chain_off PROPERTIES RUN_SERIAL TRUE)

add_library(EDPE_NVNGX_NR_FWD SHARED src/nvngx_nr_forwarder.cpp)
set_target_properties(EDPE_NVNGX_NR_FWD PROPERTIES OUTPUT_NAME "nvngx.dll_edpe_nr")
target_compile_features(EDPE_NVNGX_NR_FWD PRIVATE cxx_std_20)
target_compile_definitions(EDPE_NVNGX_NR_FWD PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)

set(EDPE_STAGE "${CMAKE_CURRENT_BINARY_DIR}/stage")
add_custom_target(proxy_stage ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "${EDPE_STAGE}"
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:EDPE_DXGI> "${EDPE_STAGE}/dxgi.dll"
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:EDPE_NVNGX_NR_FWD> "${EDPE_STAGE}/nvngx.dll_edpe_nr.dll"
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:proxy_smoke> "${EDPE_STAGE}/proxy_smoke.exe"
    DEPENDS EDPE_DXGI EDPE_NVNGX_NR_FWD proxy_smoke)
if(MSVC)
    set(_edpe_copy_if_exists "${CMAKE_CURRENT_BINARY_DIR}/copy_if_exists.cmake")
    file(WRITE "${_edpe_copy_if_exists}"
        "if(EXISTS \"\${SRC}\")\n"
        "    execute_process(COMMAND \"\${CMAKE_COMMAND}\" -E copy_if_different \"\${SRC}\" \"\${DST}\")\n"
        "endif()\n")
    add_custom_command(TARGET proxy_stage POST_BUILD
        COMMAND ${CMAKE_COMMAND} "-DSRC=$<TARGET_PDB_FILE:EDPE_DXGI>" "-DDST=${EDPE_STAGE}/dxgi.pdb" -P "${_edpe_copy_if_exists}"
        COMMAND ${CMAKE_COMMAND} "-DSRC=$<TARGET_FILE_DIR:EDPE_DXGI>/dxgi.map" "-DDST=${EDPE_STAGE}/dxgi.map" -P "${_edpe_copy_if_exists}")
endif()
if(EDPE_HAVE_NGX)
    add_custom_command(TARGET proxy_stage POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${NGX_SDK_DIR}/lib/Windows_x86_64/rel/nvngx_dlss.dll" "${EDPE_STAGE}/nvngx_dlss.dll")
endif()
if(EDPE_HAVE_FFX_FG AND EXISTS "${FFX_FG_SDK_DIR}/signedbin/amd_fidelityfx_loader_dx12.dll")
    add_custom_command(TARGET proxy_stage POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${FFX_FG_SDK_DIR}/signedbin/amd_fidelityfx_loader_dx12.dll" "${EDPE_STAGE}/amd_fidelityfx_loader_dx12.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${FFX_FG_SDK_DIR}/signedbin/amd_fidelityfx_framegeneration_dx12.dll" "${EDPE_STAGE}/amd_fidelityfx_framegeneration_dx12.dll")
endif()
if(EDPE_HAVE_FFX_FSR4)
    add_custom_command(TARGET proxy_stage POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${FFX_FG_SDK_DIR}/signedbin/amd_fidelityfx_loader_dx12.dll" "${EDPE_STAGE}/amd_fidelityfx_loader_dx12.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${FFX_FG_SDK_DIR}/signedbin/amd_fidelityfx_upscaler_dx12.dll" "${EDPE_STAGE}/amd_fidelityfx_upscaler_dx12.dll")
    if(EXISTS "${EDPE_AGILITY_DIR}/D3D12Core.dll")
        add_custom_command(TARGET proxy_stage POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory "${EDPE_STAGE}/D3D12"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${EDPE_AGILITY_DIR}/D3D12Core.dll" "${EDPE_STAGE}/D3D12/D3D12Core.dll")
    endif()
endif()
if(EDPE_HAVE_STREAMLINE AND EXISTS "${STREAMLINE_SDK_DIR}/bin/x64/sl.interposer.dll")
    foreach(_sl_dll
            sl.interposer.dll
            sl.common.dll
            sl.dlss_g.dll
            sl.reflex.dll
            sl.pcl.dll
            nvngx_dlssg.dll)
        if(EXISTS "${STREAMLINE_SDK_DIR}/bin/x64/${_sl_dll}")
            add_custom_command(TARGET proxy_stage POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${STREAMLINE_SDK_DIR}/bin/x64/${_sl_dll}" "${EDPE_STAGE}/${_sl_dll}")
        endif()
    endforeach()
endif()
if(EDPE_HAVE_XESS AND EXISTS "${XESS_SDK_DIR}/libxess.dll")
    add_custom_command(TARGET proxy_stage POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${XESS_SDK_DIR}/libxess.dll" "${EDPE_STAGE}/libxess.dll")
endif()
add_test(NAME proxy_alias_smoke COMMAND "${EDPE_STAGE}/proxy_smoke.exe"
    "${EDPE_STAGE}/dxgi.dll" "${EDPE_STAGE}/edpe.log")
set_tests_properties(proxy_alias_smoke PROPERTIES RUN_SERIAL TRUE)

# === Developer test module (tools/test_module) =====================================
# In-game self-test + scripted capture: edpe_debug.dll (standalone, talks to the proxy through
# the C ABI in tools/test_module/edpe_debug_api.h) plus a host hook compiled into EDPE_DXGI that
# loads it when [Overlay] DEV=1. Built only with -DEDPE_BUILD_TEST_MODULE=ON — its own option,
# separate from EDPE_BUILD_PROBES (which gates the standalone ngx_probe executables only):
# release and CI default builds contain none of it: no sources, no gated exports, no module.
# The hook uses only public EDPE headers and is FSR4-agnostic (EDPE_DEBUG_HAS_FSR4 probed from
# the tree), so it compiles unchanged on FSR4 and pre-FSR4 trees. See tools/test_module/README.md.
if(EDPE_BUILD_TEST_MODULE)
    target_compile_definitions(EDPE_DXGI PRIVATE EDPE_TEST_EXPORTS=1)
    # EDPE_CORE too: the DRED enable/register call sites live in src/d3d12_bridge.cpp, which this
    # tree compiles into EDPE_CORE (not EDPE_DXGI). Without the define there the wrappers compile
    # out, no call site reaches debug_dred.cpp's enableFactory/applySettings/registerDevice, LTCG
    # prunes them (proven: 'forced on'/'tracking D3D12 device' strings absent from the linked
    # dxgi.dll, zero EDPE DRED lines with [Test] Dred=1), and the toggle never arms.
    target_compile_definitions(EDPE_CORE PRIVATE EDPE_TEST_EXPORTS=1)
    target_include_directories(EDPE_CORE PRIVATE tools/test_module)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/amd_fsr4_engine.h")
        target_compile_definitions(EDPE_DXGI PRIVATE EDPE_DEBUG_HAS_FSR4=1)
    endif()
    target_sources(EDPE_DXGI PRIVATE
        tools/test_module/debug_hook.cpp
        tools/test_module/debug_dred.cpp)
    target_include_directories(EDPE_DXGI PRIVATE tools/test_module)

    add_library(edpe_debug SHARED
        tools/test_module/test_module.cpp
        tools/test_module/capture_section.inc)
    target_compile_features(edpe_debug PRIVATE cxx_std_20)
    target_compile_definitions(edpe_debug PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_include_directories(edpe_debug PRIVATE tools/test_module external/imgui)
    target_link_libraries(edpe_debug PRIVATE EDPE_IMGUI)  # dwmapi dropped: DwmGetCompositionTimingInfo is resolved via LoadLibraryExW+GetProcAddress (capture_section.inc), no static import
    # Offline self-test report parser test: loads the built edpe_debug.dll and parses a fixture
    # report through its exported EdpeDebugParseReport. No GPU, no game session; the whole test
    # exists only under EDPE_BUILD_TEST_MODULE, so CI (which leaves the option OFF) never runs it.
    add_executable(test_module_report_test tests/test_module_report_test.cpp)
    if(MSVC)
        # wmain: tell the linker this is a console app (the default /SUBSYSTEM depends on entry point).
        set_target_properties(test_module_report_test PROPERTIES LINK_FLAGS "/SUBSYSTEM:CONSOLE")
    endif()
    target_compile_features(test_module_report_test PRIVATE cxx_std_20)
    target_include_directories(test_module_report_test PRIVATE tools/test_module)
    add_dependencies(test_module_report_test edpe_debug)
    add_test(NAME test_module_report COMMAND test_module_report_test $<TARGET_FILE:edpe_debug>)
endif()

# Schedule tests in exact registration/numerical order (1..N) under `ctest --parallel`.
# Explicit descending COST overrides persisted CTestCostData.txt ordering.
get_property(_edpe_all_tests DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" PROPERTY TESTS)
set(_edpe_test_cost 100000)
foreach(_edpe_test IN LISTS _edpe_all_tests)
    set_tests_properties(${_edpe_test} PROPERTIES COST ${_edpe_test_cost})
    math(EXPR _edpe_test_cost "${_edpe_test_cost} - 1000")
endforeach()

# Isolate real-time 120 FPS wall-clock pacing checks from parallel WARP CPU contention.
set_tests_properties(frame_limiter PROPERTIES RUN_SERIAL TRUE)

# Limit concurrent multi-threaded WARP GPU tests to prevent CPU oversubscription.
set_tests_properties(
    upscaler_dejitter
    residual_flow
    taa_motion_ghosting
    amd_fsr_fg
    fg_integration
    d3d11_d3d12_bridge
    nvidia_sl_fg
    d3d12_presenter
    motion_gpu
    dxbc_skin_clone_warp
    PROPERTIES PROCESSORS 2)

# === NGX PROBE (standalone, never part of EDPE.dll or the proxy) ===
# ngx_probe       child: real NGX SDK calls on a hardware adapter, one log line per stage
# ngx_probe_host  parent: runs the child with a 30 s wall-clock timeout and kills it on hang
# The SDK lives in external/DLSS (gitignored); the probe is skipped when it is absent.
if(EDPE_HAVE_NGX)
    if(EDPE_BUILD_PROBES)
        set(_edpe_probe_exclude "")
    else()
        set(_edpe_probe_exclude EXCLUDE_FROM_ALL)
    endif()

    add_executable(ngx_probe ${_edpe_probe_exclude} tools/ngx_probe/ngx_probe.cpp)
    target_compile_features(ngx_probe PRIVATE cxx_std_20)
    target_compile_definitions(ngx_probe PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_include_directories(ngx_probe PRIVATE "${NGX_SDK_DIR}/include" tools/ngx_probe)
    # x64, dynamic CRT (/MD, /MDd): nvsdk_ngx_d*.lib are the dynamic-CRT variants.
    target_link_libraries(ngx_probe PRIVATE
        "$<IF:$<CONFIG:Debug>,${NGX_SDK_DIR}/lib/Windows_x86_64/x64/nvsdk_ngx_d_dbg.lib,${NGX_SDK_DIR}/lib/Windows_x86_64/x64/nvsdk_ngx_d.lib>"
        d3d11 dxgi version)
    add_dependencies(ngx_probe edpe_runtime_dlls)

    add_executable(ngx_probe_host ${_edpe_probe_exclude} tools/ngx_probe/ngx_probe_host.cpp)
    target_compile_features(ngx_probe_host PRIVATE cxx_std_20)
    target_compile_definitions(ngx_probe_host PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_include_directories(ngx_probe_host PRIVATE tools/ngx_probe)
    add_dependencies(ngx_probe_host ngx_probe)
else()
    message(STATUS "external/DLSS not found: ngx_probe and ngx_probe_host are not built")
endif()
