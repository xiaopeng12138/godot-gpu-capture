# GPU Capture for Godot

Show another running Windows application inside your Godot game, for example a game on a screen in VR, a tool window on a 3D monitor, or an emulator on a cabinet. Frames go from the other application's GPU memory into a Godot texture, without passing through system memory.

- **No changes to the other application.** GPU Capture loads a small hook into the running process when you start capturing, and switches it off again when you stop. Nothing in its install folder changes.
- **Every Godot renderer.** Compatibility (OpenGL), Forward+ and Mobile on Direct3D 12 or Vulkan.
- **Cheap.** About 40–110 µs of CPU per new frame on the Godot side. OpenGL shows the frame with no copy at all; Direct3D 12 and Vulkan make one GPU-to-GPU copy.
- **One node.** Add `ProcessCapture`, set the executable name, point it at a mesh or sprite.

| Platform | Godot | Capturable applications |
|---|---|---|
| Windows 10 1703+ x64 | 4.4 or newer | 64-bit Direct3D 11 applications |

## Install

1. Download `godot-gpu-capture-<version>.zip` from [Releases](../../releases).
2. Unzip it into your project, so you have `res://addons/gpu_capture/`.
3. Restart the editor. No plugin needs enabling: `ProcessCapture`, `GpuCaptureReceiver`, `GpuCaptureInjector` and `SpoutReceiver` are available right away.

## Use it

In the editor: add a **ProcessCapture** node and set:
- **Target** to the executable, for example `MyGame.exe`.
- **Apply To** to the node that should show it (a `MeshInstance3D`, `Sprite3D`, `Sprite2D`, `TextureRect`…).

Run the scene, then start the other application (before or after, it doesn't matter).

From code:

```gdscript
var capture := ProcessCapture.new()
capture.target = "MyGame.exe"
capture.apply_to = $Screen
add_child(capture)

capture.frame_size_changed.connect(func(size): print("capturing at ", size))
```

`capture.texture` is a normal `Texture2D`, and the same object for the node's whole life. Use it in any material or shader.

### ProcessCapture properties

| Property | Default | What it does |
|---|---|---|
| `target_mode` | `EXECUTABLE_NAME` | How `target` is matched: executable name, part of a window title, or process id. |
| `target` | `""` | The application to capture. |
| `autostart` | `true` | Start looking for the target right away. When off, call `start()`. |
| `apply_to` | `null` | Node that shows the capture. Meshes get the texture in the material they already use (or a new unshaded one if they have none). Nodes with a `texture` property get the texture. |
| `apply_to_material` | `null` | Material that shows the capture, used in place of `apply_to`. Handy when several meshes share one material. |
| `material_property` | `albedo_texture` | Which StandardMaterial3D texture gets the capture, for example `emission_texture` for a glowing screen. |
| `draw_only_on_new_frames` | `false` | Desktop only: redraw the window only when a new frame arrives. Cuts Godot's GPU use to almost nothing when the scene just shows the capture. Ignored in XR. |
| `inject_delay` | `2 s` | Wait until the target has run this long before hooking it. |
| `target_fps_limit` | `0` | Cap the target's frame rate while it is captured. Useful for games that run uncapped at hundreds of fps nobody sees. Lifted when the capture stops. |
| `also_publish_spout` | `false` | Also publish the frames as a [Spout](https://spout.zeal.co/) sender for OBS, Resolume and other Spout apps. |
| `remove_hook_on_exit` | `true` | Stop the hook when the node leaves the tree. |
| `hook_log_path` | `user://gpu_capture_hook.log` | Log written by the hook inside the target. |
| `sender_name` | `""` | Advanced: receive a stream started by something else instead of hooking. |

Signals: `capture_started(pid)`, `capture_stopped(pid)`, `frame_size_changed(size)`, `frame_received`.

Methods: `start()`, `stop()`, `remove_hook()`, `is_capturing()`, `get_frame_size()`. For timing statistics, read `receiver`, the underlying `GpuCaptureReceiver`.

### Lower-level classes

- **`GpuCaptureReceiver`** (Node) receives a stream by `sender_name` into `texture`. Use it when you start the hook yourself, or when another program writes the protocol (see [`src/common/gpu_capture_protocol.h`](src/common/gpu_capture_protocol.h)).
- **`GpuCaptureInjector`** (static methods) handles the processes: `find_process(exe)`, `find_process_by_window(title)`, `get_process_name(pid)`, `get_process_age(pid)`, `is_module_loaded(pid, dll)`, `inject(pid, dll, sender, log, transport, fps_limit)`, `eject(pid, dll)`, `get_last_error()`.
- **`SpoutReceiver`** (Node) receives any standard Spout sender. It works with the Compatibility (OpenGL) renderer only.

## How it works

1. **Hooking.** `ProcessCapture` finds the target and loads `gpu_capture_hook.windows.x86_64.dll` into it with `CreateRemoteThread` + `LoadLibraryW`.
2. **Copying each frame.** The hook patches the target's `IDXGISwapChain::Present`. Each frame, the back buffer is copied on the GPU into one of six shared textures, and a shared fence is signalled.
3. **Showing it in Godot.** The extension opens those textures on Godot's own GPU device:

| Godot renderer | Path | Copies per new frame |
|---|---|---|
| Compatibility (OpenGL) | `GL_EXT_memory_object_win32` import, GL semaphores on the fences | none |
| Compatibility, older drivers | `WGL_NV_DX_interop` | 1, GPU to GPU |
| Forward+/Mobile on Direct3D 12 | `OpenSharedHandle` on Godot's device, fence wait on Godot's queue | 1, GPU to GPU |
| Forward+/Mobile on Vulkan | `VK_KHR_external_memory_win32` image import, queue ownership transfer | 1, GPU to GPU |

4. **Stopping.** Stopping calls an exported function in the target that releases every shared resource; after that the hook only passes `Present` calls through. The DLL stays loaded until the target exits, because another overlay may have saved its address. The next capture wakes it up with new settings.

**About Vulkan:** Godot does not enable the external-memory extensions that the import needs. So when the extension loads, it registers a tiny Vulkan layer contained in its own DLL, scoped to the Godot process through `VK_ADD_LAYER_PATH`. The layer only adds those extensions when Godot creates its device, and does nothing per frame. To turn it off, set `GPU_CAPTURE_NO_VK_LAYER=1`; Vulkan then falls back to copying through system memory.

## Exporting your game

The `.gdextension` lists the hook DLL as a dependency, so Godot copies it next to your exported executable. `ProcessCapture` finds it there automatically.

## Limits

- Windows x64 only. The target must be a 64-bit Direct3D 11 application. Direct3D 12, Vulkan and OpenGL targets are not captured (the hook detects them and stays idle).
- Godot and the target must use the same GPU.
- Loading code into another process is what anti-cheat systems look for. Don't use this on online games with anti-cheat, and only capture applications you're allowed to modify at runtime.
- The `WINDOW_TITLE` mode matches any visible window, including a terminal whose title contains the same text. Prefer `EXECUTABLE_NAME` when you can.
- Tested on NVIDIA. AMD and Intel drivers should take the same paths but haven't been verified.

## Build from source

Requirements: Visual Studio 2022 C++ build tools, CMake 3.20+ and Ninja. Dependencies (godot-cpp, Spout2, Vulkan-Headers) are fetched at pinned commits.

```powershell
./build.ps1            # builds and stages the DLLs into demo/addons/gpu_capture/bin
./build.ps1 -Package   # also writes dist/godot-gpu-capture-<version>.zip
```

By default the extension is built against the Godot 4.4 API, so it loads in 4.4 and every newer version. To change that, pass `-DGPU_CAPTURE_GODOT_API=4.x`.

### Demo and test app

`demo/` is a Godot project that shows the capture on a screen in 3D. It uses OpenXR when a headset is connected, and a desktop camera otherwise. `build/gpu_capture_test_app.exe` is a small D3D11 app to capture.

```powershell
Start-Process build/gpu_capture_test_app.exe -ArgumentList --vsync
godot --path demo                                          # Compatibility (OpenGL)
godot --path demo --rendering-method forward_plus --rendering-driver d3d12
godot --path demo --rendering-method forward_plus --rendering-driver vulkan
godot --path demo -- --target=MyGame.exe --fps-limit=120   # capture something else
```

## License

MIT, see [LICENSE](LICENSE). The binaries include Spout2 (BSD-2-Clause) and godot-cpp (MIT); see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
