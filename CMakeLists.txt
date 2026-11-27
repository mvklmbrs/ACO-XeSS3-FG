cmake_minimum_required(VERSION 3.21)
project(acodyssey_xess3 VERSION 1.2.0 LANGUAGES C CXX)

set(MINHOOK_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/minhook" CACHE PATH "MinHook root")
if(NOT EXISTS "${MINHOOK_ROOT}/include/MinHook.h")
    message(FATAL_ERROR "MinHook was not found at ${MINHOOK_ROOT}")
endif()

set(XESS_SDK_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/xess_sdk" CACHE PATH "Intel XeSS SDK root")
if(NOT EXISTS "${XESS_SDK_ROOT}/inc/xess/xess.h")
    message(FATAL_ERROR "XeSS SDK headers were not found at ${XESS_SDK_ROOT}/inc")
endif()

set(FXC_EXECUTABLE "" CACHE FILEPATH "Path to fxc.exe")
if(NOT FXC_EXECUTABLE)
    find_program(FXC_EXECUTABLE NAMES fxc.exe)
endif()
if(NOT FXC_EXECUTABLE)
    file(GLOB FXC_CANDIDATES
        "C:/Program Files (x86)/Windows Kits/10/bin/*/x64/fxc.exe"
        "C:/Program Files (x86)/Windows Kits/10/bin/*/x86/fxc.exe"
    )
    if(FXC_CANDIDATES)
        list(SORT FXC_CANDIDATES COMPARE NATURAL ORDER DESCENDING)
        list(GET FXC_CANDIDATES 0 FXC_EXECUTABLE)
    endif()
endif()
if(NOT FXC_EXECUTABLE)
    message(FATAL_ERROR "fxc.exe was not found; set FXC_EXECUTABLE")
endif()
message(STATUS "Using fxc.exe: ${FXC_EXECUTABLE}")

if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(MINHOOK_HDE_SRC "${MINHOOK_ROOT}/src/hde/hde64.c")
else()
    set(MINHOOK_HDE_SRC "${MINHOOK_ROOT}/src/hde/hde32.c")
endif()
add_library(minhook STATIC
    "${MINHOOK_ROOT}/src/buffer.c"
    "${MINHOOK_ROOT}/src/hook.c"
    "${MINHOOK_ROOT}/src/trampoline.c"
    "${MINHOOK_HDE_SRC}"
)
target_include_directories(minhook
    PUBLIC "${MINHOOK_ROOT}/include"
    PRIVATE "${MINHOOK_ROOT}/src" "${MINHOOK_ROOT}/src/hde"
)

set(GENERATED_SHADER_DIR "${CMAKE_BINARY_DIR}/generated_shaders")

function(compile_hlsl_header_entry HLSL_PATH PROFILE ENTRY HEADER_NAME VAR_NAME OUT_HEADER)
    set(OUT_PATH "${GENERATED_SHADER_DIR}/${HEADER_NAME}")
    add_custom_command(
        OUTPUT "${OUT_PATH}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${GENERATED_SHADER_DIR}"
        COMMAND "${FXC_EXECUTABLE}" /nologo /T "${PROFILE}" /E "${ENTRY}" /O3 /Ges /Gis /Vn "${VAR_NAME}" /Fh "${OUT_PATH}" "${HLSL_PATH}"
        DEPENDS "${HLSL_PATH}"
        COMMENT "Compiling HLSL ${HLSL_PATH} (${PROFILE}:${ENTRY}) -> ${HEADER_NAME}"
        VERBATIM
    )
    set(${OUT_HEADER} "${OUT_PATH}" PARENT_SCOPE)
endfunction()

function(compile_hlsl_header HLSL_PATH PROFILE HEADER_NAME VAR_NAME OUT_HEADER)
    compile_hlsl_header_entry("${HLSL_PATH}" "${PROFILE}" "main" "${HEADER_NAME}" "${VAR_NAME}" _OUT)
    set(${OUT_HEADER} "${_OUT}" PARENT_SCOPE)
endfunction()

compile_hlsl_header(
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/motion_depth_decode.hlsl"
    "cs_5_0"
    "motion_depth_decode_cso.h"
    "g_MotionDepthDecodeCS"
    MOTION_DEPTH_CSO_HEADER
)
compile_hlsl_header_entry(
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/motion_depth_decode.hlsl"
    "cs_5_0"
    "main_raw"
    "motion_depth_decode_raw_cso.h"
    "g_MotionDepthDecodeRawCS"
    MOTION_DEPTH_RAW_CSO_HEADER
)
compile_hlsl_header(
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/debug_visualize.hlsl"
    "cs_5_0"
    "debug_visualize_cso.h"
    "g_DebugVisualizeCS"
    DEBUG_VIZ_CSO_HEADER
)
compile_hlsl_header(
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/rcas_sharpen.hlsl"
    "cs_5_0"
    "rcas_sharpen_cso.h"
    "g_RcasSharpenCS"
    RCAS_SHARPEN_CSO_HEADER
)
compile_hlsl_header(
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/post_taa_composite.hlsl"
    "cs_5_0"
    "post_taa_composite_cso.h"
    "g_PostTaaCompositeCS"
    POST_TAA_COMPOSITE_CSO_HEADER
)
compile_hlsl_header(
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/cb_read_float.hlsl"
    "cs_5_0"
    "cb_read_float_cso.h"
    "g_CbReadFloatCS"
    CB_READ_FLOAT_CSO_HEADER
)
compile_hlsl_header(
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/gamma_match.hlsl"
    "cs_5_0"
    "gamma_match_cso.h"
    "g_GammaMatchCS"
    GAMMA_MATCH_CSO_HEADER
)
compile_hlsl_header_entry(
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/gamma_match.hlsl"
    "cs_5_0"
    "main_pair"
    "gamma_match_pair_cso.h"
    "g_GammaMatchPairCS"
    GAMMA_MATCH_PAIR_CSO_HEADER
)
compile_hlsl_header_entry(
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/osd_overlay.hlsl"
    "vs_5_0"
    "VSMain"
    "osd_overlay_vs_cso.h"
    "g_OsdOverlayVS"
    OSD_VS_CSO_HEADER
)
compile_hlsl_header_entry(
    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/osd_overlay.hlsl"
    "ps_5_0"
    "PSMain"
    "osd_overlay_ps_cso.h"
    "g_OsdOverlayPS"
    OSD_PS_CSO_HEADER
)
compile_hlsl_header(
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/dummy_taa_ps.hlsl"
    "ps_5_0"
    "dummy_taa_ps_cso.h"
    "g_DummyTaaPS"
    DUMMY_TAA_PS_CSO_HEADER
)
compile_hlsl_header(
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/dummy_uicomp_ps.hlsl"
    "ps_5_0"
    "dummy_uicomp_ps_cso.h"
    "g_DummyUiCompPS"
    DUMMY_UICOMP_PS_CSO_HEADER
)

add_library(acodyssey-xess3-core STATIC
    src/logger.h
    src/logger.cpp
    src/config.h
    src/config.cpp
    src/cpu_tweaks.h
    src/cpu_tweaks.cpp
    src/camera_math.h
    src/camera_math.cpp
    src/frame_types.h
    src/gamma_match_pass.h
    src/gamma_match_pass.cpp
    src/motion_depth_pass.h
    src/motion_depth_pass.cpp
    src/osd_overlay.h
    src/osd_overlay.cpp
    src/xell_controller.h
    src/xell_controller.cpp
    src/xess_fg_controller.h
    src/xess_fg_controller.cpp
    src/proxy_swapchain.h
    src/proxy_swapchain.cpp
    src/xess_sr_bridge.h
    src/xess_sr_bridge.cpp
    src/taa_hooks.h
    src/taa_hooks.cpp
    "${MOTION_DEPTH_CSO_HEADER}"
    "${MOTION_DEPTH_RAW_CSO_HEADER}"
    "${DEBUG_VIZ_CSO_HEADER}"
    "${RCAS_SHARPEN_CSO_HEADER}"
    "${POST_TAA_COMPOSITE_CSO_HEADER}"
    "${CB_READ_FLOAT_CSO_HEADER}"
    "${GAMMA_MATCH_CSO_HEADER}"
    "${GAMMA_MATCH_PAIR_CSO_HEADER}"
    "${OSD_VS_CSO_HEADER}"
    "${OSD_PS_CSO_HEADER}"
)
target_compile_features(acodyssey-xess3-core PUBLIC cxx_std_20)
target_compile_definitions(acodyssey-xess3-core PUBLIC
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)
target_include_directories(acodyssey-xess3-core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${GENERATED_SHADER_DIR}"
    "${XESS_SDK_ROOT}/inc"
)
target_link_libraries(acodyssey-xess3-core PUBLIC d3d11 dxgi minhook bcrypt)

add_library(acodyssey-xess3-proxy SHARED
    src/dllmain.cpp
    src/proxy.def
)
target_compile_features(acodyssey-xess3-proxy PRIVATE cxx_std_20)
target_compile_definitions(acodyssey-xess3-proxy PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    DIRECTINPUT_VERSION=0x0800
    UNICODE
    _UNICODE
)
target_link_libraries(acodyssey-xess3-proxy PRIVATE acodyssey-xess3-core)
set_target_properties(acodyssey-xess3-proxy PROPERTIES
    OUTPUT_NAME dinput8
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}/bin"
)
add_custom_command(TARGET acodyssey-xess3-proxy POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/ACOdysseyXeSS3.ini"
        "${CMAKE_BINARY_DIR}/bin/ACOdysseyXeSS3.ini"
)

add_executable(vtable-indices-test tests/vtable_indices_test.cpp)
target_compile_features(vtable-indices-test PRIVATE cxx_std_20)

add_executable(camera-math-test tests/camera_math_test.cpp)
target_compile_features(camera-math-test PRIVATE cxx_std_20)
target_link_libraries(camera-math-test PRIVATE acodyssey-xess3-core)

add_executable(motion-depth-smoke tests/motion_depth_smoke.cpp)
target_compile_features(motion-depth-smoke PRIVATE cxx_std_20)
target_link_libraries(motion-depth-smoke PRIVATE acodyssey-xess3-core)

add_executable(hook-resilience-smoke
    tests/hook_resilience_smoke.cpp
    "${DUMMY_TAA_PS_CSO_HEADER}"
    "${DUMMY_UICOMP_PS_CSO_HEADER}"
)
target_compile_features(hook-resilience-smoke PRIVATE cxx_std_20)
target_link_libraries(hook-resilience-smoke PRIVATE acodyssey-xess3-core)
target_compile_definitions(hook-resilience-smoke PRIVATE
    XESS_SDK_BIN_DIR=L"${XESS_SDK_ROOT}/bin"
)

add_executable(xess-bridge-smoke tests/xess_bridge_smoke.cpp)
target_compile_features(xess-bridge-smoke PRIVATE cxx_std_20)
target_link_libraries(xess-bridge-smoke PRIVATE acodyssey-xess3-core)
target_compile_definitions(xess-bridge-smoke PRIVATE
    XESS_SDK_BIN_DIR=L"${XESS_SDK_ROOT}/bin"
)

add_executable(proxy-swapchain-smoke tests/proxy_swapchain_smoke.cpp)
target_compile_features(proxy-swapchain-smoke PRIVATE cxx_std_20)
target_link_libraries(proxy-swapchain-smoke PRIVATE acodyssey-xess3-core)
target_compile_definitions(proxy-swapchain-smoke PRIVATE
    XESS_SDK_BIN_DIR=L"${XESS_SDK_ROOT}/bin"
)

if(MSVC)
    target_compile_options(acodyssey-xess3-core PRIVATE
        /W4 /permissive- /guard:cf /utf-8 /EHsc
        $<$<CONFIG:Release>:/GL /Gw /arch:AVX2>
    )
    set_target_properties(acodyssey-xess3-core PROPERTIES
        STATIC_LIBRARY_OPTIONS "$<$<CONFIG:Release>:/LTCG>"
    )
    target_link_options(acodyssey-xess3-core INTERFACE
        $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>
    )
    target_compile_options(acodyssey-xess3-proxy PRIVATE
        /W4 /permissive- /guard:cf /utf-8 /EHsc
        $<$<CONFIG:Release>:/GL /Gw /arch:AVX2>
    )
    target_link_options(acodyssey-xess3-proxy PRIVATE
        /guard:cf
        $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>
    )
    target_compile_options(vtable-indices-test PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_compile_options(camera-math-test PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_compile_options(motion-depth-smoke PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_compile_options(hook-resilience-smoke PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_compile_options(xess-bridge-smoke PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_compile_options(proxy-swapchain-smoke PRIVATE /W4 /permissive- /utf-8 /EHsc)
endif()
