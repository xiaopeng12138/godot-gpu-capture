# GPU Capture for Godot
#   gpu_capture           - the GDExtension (receivers, injector, Vulkan helper layer)
#   gpu_capture_hook      - DLL loaded into the captured D3D11 or D3D9 application at runtime
#   gpu_capture_test_app, gpu_capture_test_app_d3d9 - small apps to test against (not shipped)
#
# A 32-bit configure builds only the hook and the test apps. build.ps1 runs both.
#
# Configure and build from a "x64 Native Tools" prompt (or run build.ps1):
#   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build build
#   cmake --install build --prefix <your Godot project>   # copies addons/gpu_capture
#
# Dependencies are fetched at pinned commits unless *_DIR points at a local checkout.
cmake_minimum_required(VERSION 3.20)
project(godot_gpu_capture VERSION 1.2.0 LANGUAGES CXX)

if(NOT WIN32)
  message(FATAL_ERROR "GPU Capture builds for Windows only")
endif()
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
  set(ARCH "x86_64")
else()
  set(ARCH "x86_32")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(GPU_CAPTURE_GODOT_API "4.4" CACHE STRING "Oldest Godot API version to support (godot-cpp GODOTCPP_API_VERSION)")
set(GODOT_API_FILE "" CACHE FILEPATH "Custom extension_api.json (overrides GPU_CAPTURE_GODOT_API)")
set(SPOUT2_DIR "" CACHE PATH "Local Spout2 checkout (optional)")
set(GODOT_CPP_DIR "" CACHE PATH "Local godot-cpp checkout (optional)")
set(DETOURS_DIR "" CACHE PATH "Local Detours checkout (optional)")
set(VULKAN_HEADERS_DIR "" CACHE PATH "Local Vulkan-Headers checkout (optional)")

include(FetchContent)
function(gpu_capture_dep name dir_var repo tag out_var)
  if(${dir_var})
    set(${out_var} "${${dir_var}}" PARENT_SCOPE)
  else()
    FetchContent_Declare(${name} GIT_REPOSITORY ${repo} GIT_TAG ${tag} GIT_SHALLOW FALSE)
    FetchContent_Populate(${name})
    set(${out_var} "${${name}_SOURCE_DIR}" PARENT_SCOPE)
  endif()
endfunction()
gpu_capture_dep(spout2 SPOUT2_DIR https://github.com/leadedge/Spout2.git 2bd42d21cd1825b2fd61224d914c555e59545ab5 SPOUT2_SRC)
gpu_capture_dep(detours DETOURS_DIR https://github.com/microsoft/Detours.git 8ec477064c39a260fb6d9916c3e602168e63c0a4 DETOURS_SRC)

set(SPOUTGL "${SPOUT2_SRC}/SPOUTSDK/SpoutGL")
set(SPOUTDX "${SPOUT2_SRC}/SPOUTSDK/SpoutDirectX/SpoutDX")
set(SPOUT_COMMON_SRC
  ${SPOUTGL}/SpoutCopy.cpp ${SPOUTGL}/SpoutDirectX.cpp ${SPOUTGL}/SpoutFrameCount.cpp
  ${SPOUTGL}/SpoutSenderNames.cpp ${SPOUTGL}/SpoutSharedMemory.cpp ${SPOUTGL}/SpoutUtils.cpp)

add_compile_definitions(NOMINMAX _CRT_SECURE_NO_WARNINGS)
add_compile_options(/utf-8 /wd4005)

# Keep the folders of the build machine out of the DLLs: __FILE__ and the PDB name.
function(gpu_capture_trim_paths)
  foreach(dir ${ARGN})
    file(TO_NATIVE_PATH "${dir}" native)
    add_compile_options("/d1trimfile:${native}\\")
  endforeach()
endfunction()
if(MSVC)
  gpu_capture_trim_paths(${CMAKE_CURRENT_BINARY_DIR} ${CMAKE_CURRENT_SOURCE_DIR} ${SPOUT2_SRC} ${DETOURS_SRC})
  add_link_options(/PDBALTPATH:%_PDB%)
endif()

# ---- hook DLL, loaded into the captured application --------------------------
find_program(FXC fxc REQUIRED DOC "HLSL compiler of the Windows SDK")
set(SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/shaders")
file(MAKE_DIRECTORY ${SHADER_DIR})
foreach(stage vs ps)
  add_custom_command(OUTPUT ${SHADER_DIR}/opaque_alpha_${stage}.h
    COMMAND ${FXC} /nologo /T ${stage}_4_0 /E ${stage} /Vn g_opaque_alpha_${stage} /Fh ${SHADER_DIR}/opaque_alpha_${stage}.h
            ${CMAKE_CURRENT_SOURCE_DIR}/src/hook/opaque_alpha.hlsl
    DEPENDS src/hook/opaque_alpha.hlsl VERBATIM)
endforeach()

add_library(gpu_capture_hook SHARED src/hook/capture_hook.cpp ${SPOUTDX}/SpoutDX.cpp ${SPOUT_COMMON_SRC}
  ${SHADER_DIR}/opaque_alpha_vs.h ${SHADER_DIR}/opaque_alpha_ps.h
  ${DETOURS_SRC}/src/detours.cpp ${DETOURS_SRC}/src/modules.cpp ${DETOURS_SRC}/src/disasm.cpp)
target_include_directories(gpu_capture_hook PRIVATE ${SPOUTDX} ${SPOUTGL} ${DETOURS_SRC}/src ${SHADER_DIR} src/common)
target_link_libraries(gpu_capture_hook PRIVATE d3d11 dxgi winmm shlwapi version)
set_target_properties(gpu_capture_hook PROPERTIES OUTPUT_NAME "gpu_capture_hook.windows.${ARCH}")

# ---- test apps (not shipped) --------------------------------------------------
add_executable(gpu_capture_test_app WIN32 tools/test_app/test_app.cpp)
target_link_libraries(gpu_capture_test_app PRIVATE d3d11)
add_executable(gpu_capture_test_app_d3d9 WIN32 tools/test_app/test_app_d3d9.cpp)
if(ARCH STREQUAL "x86_32")
  set_target_properties(gpu_capture_test_app PROPERTIES OUTPUT_NAME "gpu_capture_test_app_32")
  set_target_properties(gpu_capture_test_app_d3d9 PROPERTIES OUTPUT_NAME "gpu_capture_test_app_d3d9_32")
endif()

# Stage the binaries into the addon inside the demo project.
set(ADDON_DIR "${CMAKE_CURRENT_SOURCE_DIR}/demo/addons/gpu_capture")
add_custom_target(stage_hook ALL
  COMMAND ${CMAKE_COMMAND} -E make_directory ${ADDON_DIR}/bin
  COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:gpu_capture_hook> ${ADDON_DIR}/bin/
  DEPENDS gpu_capture_hook
  COMMENT "Staging the ${ARCH} hook into demo/addons/gpu_capture/bin")

if(ARCH STREQUAL "x86_32")
  return()
endif()

# ---- the GDExtension ---------------------------------------------------------
gpu_capture_dep(vkheaders VULKAN_HEADERS_DIR https://github.com/KhronosGroup/Vulkan-Headers.git 27673755cc88467e5d201001df7152475275a97f VKH_SRC)
gpu_capture_dep(godotcpp GODOT_CPP_DIR https://github.com/godotengine/godot-cpp.git 7d69bf214ce5f4bd2a75ce9047f606bdd536e679 GODOTCPP_SRC)
if(MSVC)
  gpu_capture_trim_paths(${GODOTCPP_SRC} ${VKH_SRC})
endif()
set(GODOTCPP_TARGET "template_debug" CACHE STRING "")
if(GODOT_API_FILE)
  set(GODOTCPP_CUSTOM_API_FILE "${GODOT_API_FILE}" CACHE FILEPATH "" FORCE)
else()
  set(GODOTCPP_API_VERSION "${GPU_CAPTURE_GODOT_API}" CACHE STRING "" FORCE)
endif()
add_subdirectory(${GODOTCPP_SRC} godot-cpp EXCLUDE_FROM_ALL)

add_library(gpu_capture SHARED
  src/extension/register_types.cpp
  src/extension/capture_receiver.cpp
  src/extension/capture_injector.cpp
  src/extension/spout_receiver.cpp
  src/extension/vk_layer.cpp
  ${SPOUTGL}/Spout.cpp ${SPOUTGL}/SpoutGL.cpp ${SPOUTGL}/SpoutGLextensions.cpp
  ${SPOUTGL}/SpoutReceiver.cpp ${SPOUTGL}/SpoutSender.cpp
  ${SPOUT_COMMON_SRC})
target_include_directories(gpu_capture PRIVATE ${SPOUTGL} src/common ${VKH_SRC}/include)
target_link_libraries(gpu_capture PRIVATE godot::cpp opengl32 d3d11 d3d12 dxgi winmm shlwapi version)
set_target_properties(gpu_capture PROPERTIES OUTPUT_NAME "gpu_capture.windows.x86_64")

add_custom_target(stage_addon ALL
  COMMAND ${CMAKE_COMMAND} -E make_directory ${ADDON_DIR}/bin
  COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:gpu_capture> ${ADDON_DIR}/bin/
  DEPENDS gpu_capture stage_hook
  COMMENT "Staging the extension into demo/addons/gpu_capture/bin")

install(DIRECTORY ${ADDON_DIR} DESTINATION addons
        PATTERN "~*" EXCLUDE PATTERN "*.import" EXCLUDE)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/VERSION "${PROJECT_VERSION}\n")
install(FILES LICENSE THIRD_PARTY_NOTICES.md ${CMAKE_CURRENT_BINARY_DIR}/VERSION DESTINATION addons/gpu_capture)
