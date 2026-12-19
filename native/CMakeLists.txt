cmake_minimum_required(VERSION 3.24)
project(SomniumNative LANGUAGES CXX)

option(SOMNIUM_TEST_SLOW_DRAIN "Build only in a separate test directory to exercise delayed display teardown" OFF)
if(SOMNIUM_TEST_SLOW_DRAIN)
    add_compile_definitions(SOMNIUM_TEST_SLOW_DRAIN)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
    message(FATAL_ERROR "Somnium native modules only target Windows x64.")
endif()

set(SOMNIUM_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(SOMNIUM_VENDOR_FFX "${SOMNIUM_REPO_ROOT}/vendor/fidelityfx/Kits/FidelityFX")
set(SOMNIUM_VENDOR_AL2 "${SOMNIUM_REPO_ROOT}/vendor/antilag2")

if(NOT EXISTS "${SOMNIUM_VENDOR_FFX}/api/include/ffx_api.h")
    message(FATAL_ERROR "FidelityFX SDK headers not found at ${SOMNIUM_VENDOR_FFX}. Run scripts/Fetch-VendorSdks.ps1 first.")
endif()
if(NOT EXISTS "${SOMNIUM_VENDOR_AL2}/ffx_antilag2_dx12.h")
    message(FATAL_ERROR "Anti-Lag 2 SDK headers not found at ${SOMNIUM_VENDOR_AL2}. Run scripts/Fetch-VendorSdks.ps1 first.")
endif()

add_compile_definitions(
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _CRT_SECURE_NO_WARNINGS
)

# 1. Core Native Engine: Somnium.Native.dll
#    Houses D3D11On12 bridge, DX12 SwapChain proxy, FSR 3.1.x Upscaler, FSR 3 FrameGen, and Anti-Lag 2.
add_library(Somnium.Native SHARED
    src/somnium_log.cpp
    src/somnium_ffx_loader.cpp
    src/somnium_antilag2.cpp
    src/somnium_upscaler.cpp
    src/somnium_framegen.cpp
    src/somnium_swapchain_proxy.cpp
    src/somnium_d3d11on12_bridge.cpp
    src/somnium_dx11_sidecar.cpp
    src/somnium_exports.cpp
)

target_compile_definitions(Somnium.Native PRIVATE SOMNIUM_NATIVE_EXPORTS)
target_include_directories(Somnium.Native PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${SOMNIUM_VENDOR_FFX}/api/include"
    "${SOMNIUM_VENDOR_FFX}/api/include/dx12"
    "${SOMNIUM_VENDOR_FFX}/upscalers/include"
    "${SOMNIUM_VENDOR_FFX}/framegeneration/include"
    "${SOMNIUM_VENDOR_FFX}/framegeneration/include/dx12"
    "${SOMNIUM_VENDOR_AL2}"
)
target_link_libraries(Somnium.Native PRIVATE
    d3d12.lib
    dxgi.lib
    dxguid.lib
    user32.lib
)
if(MSVC)
    target_compile_options(Somnium.Native PRIVATE /W4 /EHsc /MP /utf-8)
endif()

# 2. Thin profile-aware D3D11 Proxy Shim: d3d11.dll
#    Only activates Somnium when launched with a profile containing Somnium.Native.dll.
#    Otherwise transparently forwards 100% of calls to System32\d3d11.dll.
add_library(Somnium.Proxy SHARED
    proxy/d3d11_proxy.cpp
    proxy/cleanup.cpp
    proxy/d3d11_exports.def
)
set(cleanup_script "${SOMNIUM_REPO_ROOT}/scripts/Remove-SomniumProxy.ps1")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${cleanup_script}")
file(SHA256 "${cleanup_script}" cleanup_hash)
string(TOUPPER "${cleanup_hash}" cleanup_hash)
target_compile_definitions(Somnium.Proxy PRIVATE SOMNIUM_CLEANUP_HASH=L"${cleanup_hash}")
set_target_properties(Somnium.Proxy PROPERTIES
    OUTPUT_NAME "d3d11"
)
target_include_directories(Somnium.Proxy PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(Somnium.Proxy PRIVATE
    bcrypt.lib
    user32.lib
    shlwapi.lib
)
if(MSVC)
    # Keep the shared entry point usable even on systems without the VC++ redistributable.
    set_property(TARGET Somnium.Proxy PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    target_compile_options(Somnium.Proxy PRIVATE /W4 /EHsc /MP /utf-8)
endif()

# 3. Standalone Native Smoke Test Harness: Somnium.NativeSmoke.exe
#    Verifies D3D11On12 + DX12 SwapChain + FSR 3.1 Upscaler + FSR 3 FG + Anti-Lag 2 outside Unity.
add_executable(Somnium.NativeSmoke
    smoke/native_smoke_main.cpp
)
target_include_directories(Somnium.NativeSmoke PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(Somnium.NativeSmoke PRIVATE
    Somnium.Native
    d3d11.lib
    d3d12.lib
    dxgi.lib
    user32.lib
)
if(MSVC)
    target_compile_options(Somnium.NativeSmoke PRIVATE /W4 /EHsc /MP /utf-8)
endif()
