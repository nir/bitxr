cmake_minimum_required(VERSION 3.24)
project(bitxr VERSION 0.8.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(NOT WIN32)
  message(FATAL_ERROR "bitxr is a Windows-only D3D11 OpenXR API layer")
endif()

# --- OpenXR headers (Apache-2.0). Only the headers are used; the loader is not built.
include(FetchContent)
FetchContent_Declare(openxr_sdk
  GIT_REPOSITORY https://github.com/KhronosGroup/OpenXR-SDK.git
  GIT_TAG        release-1.1.63
  GIT_SHALLOW    TRUE
  SOURCE_SUBDIR  do-not-add-subdirectory)
FetchContent_MakeAvailable(openxr_sdk)
set(OPENXR_INCLUDE_DIR ${openxr_sdk_SOURCE_DIR}/include)

# --- Vulkan headers (Apache-2.0 or MIT), for the overlay in Vulkan apps. Only the headers; nothing is linked.
FetchContent_Declare(vulkan_headers
  GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
  GIT_TAG        v1.3.280
  GIT_SHALLOW    TRUE
  SOURCE_SUBDIR  do-not-add-subdirectory)
FetchContent_MakeAvailable(vulkan_headers)
set(VULKAN_INCLUDE_DIR ${vulkan_headers_SOURCE_DIR}/include)

# --- NVAPI (MIT), for variable rate shading on NVIDIA GPUs.
FetchContent_Declare(nvapi
  GIT_REPOSITORY https://github.com/NVIDIA/nvapi.git
  GIT_TAG        51e5aae4bc40c3ccd3fb7d4dfd94256e7bfc496e
  SOURCE_SUBDIR  do-not-add-subdirectory)
FetchContent_MakeAvailable(nvapi)

# --- MinHook (BSD-2-Clause), to hook D3D11 context methods in place.
FetchContent_Declare(minhook
  GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
  GIT_TAG        c3fcafdc10146beb5919319d0683e44e3c30d537  # v1.3.4
  SOURCE_SUBDIR  do-not-add-subdirectory)
FetchContent_MakeAvailable(minhook)
add_library(minhook STATIC
  ${minhook_SOURCE_DIR}/src/buffer.c
  ${minhook_SOURCE_DIR}/src/hook.c
  ${minhook_SOURCE_DIR}/src/trampoline.c
  ${minhook_SOURCE_DIR}/src/hde/hde64.c)
target_include_directories(minhook PUBLIC ${minhook_SOURCE_DIR}/include)

# --- Shaders, compiled offline with fxc into C headers.
find_program(FXC fxc REQUIRED)
set(SHADER_OUT ${CMAKE_CURRENT_BINARY_DIR}/shaders)
file(MAKE_DIRECTORY ${SHADER_OUT})
set(SHADER_HEADERS)
function(add_shader name profile)
  set(src ${CMAKE_CURRENT_SOURCE_DIR}/shaders/${name}.hlsl)
  set(out ${SHADER_OUT}/${name}.h)
  add_custom_command(OUTPUT ${out}
    COMMAND ${FXC} /nologo /O3 /T ${profile} /E main /Vn g_${name} /Fh ${out} ${src}
    DEPENDS ${src} ${CMAKE_CURRENT_SOURCE_DIR}/shaders/common.hlsli ${CMAKE_CURRENT_SOURCE_DIR}/shaders/resample.hlsli
    COMMENT "fxc ${name}.hlsl")
  set(SHADER_HEADERS ${SHADER_HEADERS} ${out} PARENT_SCOPE)
endfunction()
add_shader(fullscreen_vs vs_5_0)
add_shader(overlay_ps    ps_5_0)
add_shader(downscale_h_ps ps_5_0)
add_shader(downscale_v_ps ps_5_0)
add_shader(smear_ps ps_5_0)
add_shader(smear_soft_ps ps_5_0)

# Two variants of the settings app: the default carries the layer and installs
# it itself (BitXR.exe); BITXR_MSI=ON builds it without the layer, for the BitXR
# MSI (installer/bitxr.wxs), which installs, updates and uninstalls instead.
option(BITXR_MSI "Build the MSI variant: the app without the embedded layer, and BitXR-<version>.msi" OFF)

# Eye tracking.
set(EYE_SHARED_SOURCES src/eye_logic.cpp src/eye_math.cpp src/eye_settings.cpp src/eye_status.cpp)  # the layer and the app
set(EYE_LAYER_SOURCES ${EYE_SHARED_SOURCES} src/eye.cpp src/eye_mask.cpp src/eye_layer.cpp src/vrs_eye.cpp)

configure_file(src/bitxr_version.rc.in ${CMAKE_CURRENT_BINARY_DIR}/bitxr_version.rc @ONLY)
configure_file(src/ui/bitxr_ui_version.rc2.in ${CMAKE_CURRENT_BINARY_DIR}/bitxr_ui_version.rc2 @ONLY)
add_library(bitxr SHARED
  src/layer.cpp
  src/gpu.cpp
  src/config.cpp src/ini_merge.cpp src/hotkeys.cpp src/fov.cpp
  src/log.cpp
  src/vrs.cpp
  src/mask.cpp
  src/vrs_timing.cpp
  src/stats_panel.cpp src/mem_info.cpp src/head_quad.cpp src/vulkan_copy.cpp src/key_message.cpp
  src/pacing.cpp
  src/pacing_record.cpp
  src/wait_shift.cpp
  src/gpu_done.cpp
  src/display_shift.cpp
  src/call_trace.cpp
  src/dump.cpp
  src/ptt.cpp
  src/tilt.cpp
  src/dcs_binding.cpp
  ${EYE_LAYER_SOURCES}
  src/d3d11_offsets.c
  src/bitxr.def
  ${CMAKE_CURRENT_BINARY_DIR}/bitxr_version.rc
  ${SHADER_HEADERS})
target_include_directories(bitxr PRIVATE ${OPENXR_INCLUDE_DIR} ${VULKAN_INCLUDE_DIR} ${SHADER_OUT} src ${nvapi_SOURCE_DIR})
target_compile_definitions(bitxr PRIVATE
  XR_USE_PLATFORM_WIN32 XR_USE_GRAPHICS_API_D3D11
  WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE
  BITXR_VERSION="${PROJECT_VERSION}")
target_compile_options(bitxr PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4 /permissive-> /utf-8)
target_link_libraries(bitxr PRIVATE minhook d3d11 dxgi dxguid windowscodecs ole32 shell32 user32 gdi32 ${nvapi_SOURCE_DIR}/amd64/nvapi64.lib)

# --- Dear ImGui (MIT), for the settings app.
FetchContent_Declare(imgui
  GIT_REPOSITORY https://github.com/ocornut/imgui.git
  GIT_TAG        v1.91.9
  GIT_SHALLOW    TRUE
  SOURCE_SUBDIR  do-not-add-subdirectory)
FetchContent_MakeAvailable(imgui)

# Settings app (BitXR.exe): layer and VRS on/off, mask tuning with a preview. Edits bitxr.ini.
add_executable(bitxr_ui WIN32
  src/ui/main.cpp
  src/ui/install.cpp
  src/ui/vrsetup.cpp
  src/ui/bitxr_ui.rc
  src/ui/bitxr.manifest  # merged into the one the linker makes
  src/config.cpp src/ini_merge.cpp src/hotkeys.cpp src/fov.cpp
  src/log.cpp
  src/mask.cpp
  ${EYE_SHARED_SOURCES}
  ${imgui_SOURCE_DIR}/imgui.cpp
  ${imgui_SOURCE_DIR}/imgui_draw.cpp
  ${imgui_SOURCE_DIR}/imgui_tables.cpp
  ${imgui_SOURCE_DIR}/imgui_widgets.cpp
  ${imgui_SOURCE_DIR}/imgui_demo.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp)
target_include_directories(bitxr_ui PRIVATE src ${OPENXR_INCLUDE_DIR} ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends
  ${CMAKE_CURRENT_BINARY_DIR} ${nvapi_SOURCE_DIR})
target_compile_definitions(bitxr_ui PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS
  BITXR_VERSION="${PROJECT_VERSION}")
target_compile_options(bitxr_ui PRIVATE /utf-8)
target_link_libraries(bitxr_ui PRIVATE d3d11 dxgi d3dcompiler windowscodecs ole32 shell32 advapi32 uuid version ${nvapi_SOURCE_DIR}/amd64/nvapi64.lib)

# The app carries the layer so it can install it: the DLL, its manifest and the
# example ini go in as resources, and the resource is rebuilt when they change.
# Not in the MSI variant, where the MSI carries them.
if(BITXR_MSI)
  target_compile_definitions(bitxr_ui PRIVATE BITXR_MSI)
  file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/bitxr_payload.rc2 CONTENT "// MSI variant: no embedded layer
")
else()
file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/bitxr_payload.rc2 CONTENT
"kPayloadDll RCDATA \"$<TARGET_FILE:bitxr>\"
kPayloadManifest RCDATA \"${CMAKE_CURRENT_BINARY_DIR}/bitxr.json\"
kPayloadIni RCDATA \"${CMAKE_CURRENT_SOURCE_DIR}/bitxr.ini.example\"
")
endif()
# (OBJECT_DEPENDS takes no generator expressions, hence the DLL's path.)
set_source_files_properties(src/ui/bitxr_ui.rc PROPERTIES OBJECT_DEPENDS
  "${CMAKE_CURRENT_BINARY_DIR}/bitxr${CMAKE_SHARED_LIBRARY_SUFFIX};${CMAKE_CURRENT_BINARY_DIR}/bitxr.json;${CMAKE_CURRENT_SOURCE_DIR}/bitxr.ini.example;${CMAKE_CURRENT_BINARY_DIR}/bitxr_payload.rc2")
add_dependencies(bitxr_ui bitxr)
set_target_properties(bitxr_ui PROPERTIES OUTPUT_NAME BitXR)

# Offline test: fake OpenXR runtime under the layer, real D3D11 device.
add_executable(bitxr_harness tests/harness.cpp)
target_include_directories(bitxr_harness PRIVATE ${OPENXR_INCLUDE_DIR})
target_compile_definitions(bitxr_harness PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
target_compile_options(bitxr_harness PRIVATE /W3 /utf-8)
target_link_libraries(bitxr_harness PRIVATE d3d11 d3dcompiler dxguid gdi32)
add_dependencies(bitxr_harness bitxr)

# The overlay in a Direct3D 12 or Vulkan app.
add_executable(bitxr_overlay tests/overlay.cpp)
target_include_directories(bitxr_overlay PRIVATE ${OPENXR_INCLUDE_DIR} ${VULKAN_INCLUDE_DIR})
target_compile_definitions(bitxr_overlay PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(bitxr_overlay PRIVATE /W3 /utf-8)
target_link_libraries(bitxr_overlay PRIVATE d3d12 dxgi dxguid)
add_dependencies(bitxr_overlay bitxr)

# Offline tests of eye tracking (see eye_tests.cpp's first lines).
add_executable(bitxr_eye_tests tests/eye_tests.cpp tests/eye_openxr_tests.cpp src/eye.cpp src/eye_layer.cpp
  src/eye_logic.cpp src/eye_mask.cpp src/eye_math.cpp src/eye_settings.cpp src/mask.cpp src/tilt.cpp)
target_include_directories(bitxr_eye_tests PRIVATE src ${OPENXR_INCLUDE_DIR})
target_compile_definitions(bitxr_eye_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)  # config.h pulls in windows.h
target_compile_options(bitxr_eye_tests PRIVATE /W4 /permissive- /utf-8)
# ... and its settings file, shortcut and status, which need Windows.
add_executable(bitxr_eye_windows_tests tests/eye_windows_tests.cpp src/config.cpp src/hotkeys.cpp src/eye_logic.cpp
  src/eye_math.cpp src/eye_settings.cpp src/eye_status.cpp)
target_include_directories(bitxr_eye_windows_tests PRIVATE src ${OPENXR_INCLUDE_DIR})
target_compile_definitions(bitxr_eye_windows_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
target_compile_options(bitxr_eye_windows_tests PRIVATE /W4 /permissive- /utf-8)
target_link_libraries(bitxr_eye_windows_tests PRIVATE user32 advapi32)

# Layer manifest next to the DLL.
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/src/bitxr.json
               ${CMAKE_CURRENT_BINARY_DIR}/bitxr.json COPYONLY)
add_custom_command(TARGET bitxr POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_BINARY_DIR}/bitxr.json $<TARGET_FILE_DIR:bitxr>/bitxr.json
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${CMAKE_CURRENT_SOURCE_DIR}/bitxr.ini.example $<TARGET_FILE_DIR:bitxr>/bitxr.ini.example)

# The MSI variant also packs the MSI (WiX Toolset 3): BitXR-<version>.msi in the
# build folder, with the layer, its manifest, the app and the example ini.
if(BITXR_MSI)
  set(WIX_HINTS "$ENV{WIX}bin" "C:/Program Files (x86)/WiX Toolset v3.14/bin")
  find_program(WIX_CANDLE candle HINTS ${WIX_HINTS} REQUIRED)
  find_program(WIX_LIGHT light HINTS ${WIX_HINTS} REQUIRED)
  set(MSI_OUT ${CMAKE_CURRENT_BINARY_DIR}/BitXR-${PROJECT_VERSION}.msi)
  set(WXS ${CMAKE_CURRENT_SOURCE_DIR}/installer/bitxr.wxs)
  set(WXL ${CMAKE_CURRENT_SOURCE_DIR}/installer/bitxr.wxl)
  add_custom_command(OUTPUT ${MSI_OUT}
    COMMAND ${WIX_CANDLE} -nologo -arch x64 -dBuildDir=${CMAKE_CURRENT_BINARY_DIR}
            -dSourceDir=${CMAKE_CURRENT_SOURCE_DIR} -dVersion=${PROJECT_VERSION}
            -ext WixUIExtension -ext WixUtilExtension ${WXS} -o ${CMAKE_CURRENT_BINARY_DIR}/bitxr.wixobj
    COMMAND ${WIX_LIGHT} -nologo -ext WixUIExtension -ext WixUtilExtension -cultures:en-us -loc ${WXL}
            -spdb ${CMAKE_CURRENT_BINARY_DIR}/bitxr.wixobj -o ${MSI_OUT}
    DEPENDS bitxr bitxr_ui ${WXS} ${WXL} ${CMAKE_CURRENT_SOURCE_DIR}/bitxr.ini.example
            ${CMAKE_CURRENT_SOURCE_DIR}/src/ui/bitxr.ico ${CMAKE_CURRENT_BINARY_DIR}/bitxr.json
    COMMENT "WiX: BitXR-${PROJECT_VERSION}.msi"
    VERBATIM)
  add_custom_target(bitxr_msi ALL DEPENDS ${MSI_OUT})
endif()
