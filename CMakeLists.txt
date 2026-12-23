# GPU Capture for Godot
#   gpu_capture           - the GDExtension (receivers, injector, Vulkan helper layer)
#   gpu_capture_hook      - DLL loaded into the captured D3D11 application at runtime
#   gpu_capture_test_app  - small D3D11 app to test against (not shipped)
#
# Configure and build from a "x64 Native Tools" prompt (or run build.ps1):
#   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build build
#   cmake --install build --prefix <your Godot project>   # copies addons/gpu_capture
#
# Dependencies are fetched at pinned commits unless *_DIR points at a local checkout.
cmake_minimum_required(VERSION 3.20)
project(godot_gpu_capture VERSION 1.1.1 LANGUAGES CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "GPU Capture builds for Windows x64 only")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(GPU_CAPTURE_GODOT_API "4.4" CACHE STRING "Oldest Godot API version to support (godot-cpp GODOTCPP_API_VERSION)")
set(GODOT_API_FILE "" CACHE FILEPATH "Custom extension_api.json (overrides GPU_CAPTURE_GODOT_API)")
set(SPOUT2_DIR "" CACHE PATH "Local Spout2 checkout (optional)")
set(GODOT_CPP_DIR "" CACHE PATH "Local godot-cpp checkout (optional)")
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
gpu_capture_dep(vkheaders VULKAN_HEADERS_DIR https://github.com/KhronosGroup/Vulkan-Headers.git 27673755cc88467e5d201001df7152475275a97f VKH_SRC)
gpu_capture_dep(godotcpp GODOT_CPP_DIR https://github.com/godotengine/godot-cpp.git 7d69bf214ce5f4bd2a75ce9047f606bdd536e679 GODOTCPP_SRC)

set(SPOUTGL "${SPOUT2_SRC}/SPOUTSDK/SpoutGL")
set(SPOUTDX "${SPOUT2_SRC}/SPOUTSDK/SpoutDirectX/SpoutDX")
set(SPOUT_COMMON_SRC
  ${SPOUTGL}/SpoutCopy.cpp ${SPOUTGL}/SpoutDirectX.cpp ${SPOUTGL}/SpoutFrameCount.cpp
  ${SPOUTGL}/SpoutSenderNames.cpp ${SPOUTGL}/SpoutSharedMemory.cpp ${SPOUTGL}/SpoutUtils.cpp)

add_compile_definitions(NOMINMAX _CRT_SECURE_NO_WARNINGS)
add_compile_options(/utf-8 /wd4005)

# ---- hook DLL, loaded into the captured application --------------------------
add_library(gpu_capture_hook SHARED src/hook/capture_hook.cpp ${SPOUTDX}/SpoutDX.cpp ${SPOUT_COMMON_SRC})
target_include_directories(gpu_capture_hook PRIVATE ${SPOUTDX} ${SPOUTGL} src/common)
target_link_libraries(gpu_capture_hook PRIVATE d3d11 dxgi winmm shlwapi version)
set_target_properties(gpu_capture_hook PROPERTIES OUTPUT_NAME "gpu_capture_hook.windows.x86_64")

# ---- the GDExtension ---------------------------------------------------------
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

# Stage the binaries into the addon inside the demo project.
set(ADDON_DIR "${CMAKE_CURRENT_SOURCE_DIR}/demo/addons/gpu_capture")
add_custom_target(stage_addon ALL
  COMMAND ${CMAKE_COMMAND} -E make_directory ${ADDON_DIR}/bin
  COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:gpu_capture> $<TARGET_FILE:gpu_capture_hook> ${ADDON_DIR}/bin/
  DEPENDS gpu_capture gpu_capture_hook
  COMMENT "Staging binaries into demo/addons/gpu_capture/bin")

install(DIRECTORY ${ADDON_DIR} DESTINATION addons
        PATTERN "~*" EXCLUDE PATTERN "*.import" EXCLUDE)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/VERSION "${PROJECT_VERSION}\n")
install(FILES LICENSE THIRD_PARTY_NOTICES.md ${CMAKE_CURRENT_BINARY_DIR}/VERSION DESTINATION addons/gpu_capture)

# ---- test app (not shipped) --------------------------------------------------
add_executable(gpu_capture_test_app WIN32 tools/test_app/test_app.cpp)
target_link_libraries(gpu_capture_test_app PRIVATE d3d11)
