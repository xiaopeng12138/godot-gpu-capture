# Changelog

## 1.2.0

- Capture Direct3D 9 and 9Ex applications. 9Ex frames stay on the GPU; plain Direct3D 9 devices cannot share textures, so their frames pass through system memory on a worker thread.
- Capture 32-bit applications, Direct3D 11 and 9, with a second hook DLL (`gpu_capture_hook.windows.x86_32.dll`). `GpuCaptureInjector` picks the right one.
- Vulkan: the first frame after a capture started or changed size is no longer black.
- Fix old frames that flickered into a capture after an earlier receiver was killed or crashed.
- The DLLs no longer contain folder names of the build machine.
- `tools/test/run_tests.ps1` checks the captured pixels with every renderer.

## 1.1.4

- `GpuCaptureReceiver.get_frame_rid()`: the texture of the newest frame itself, for native code that needs its handle.

## 1.1.3

- `ProcessCapture` no longer stalls the main thread for several milliseconds twice a second. The search for the target runs on a worker thread, and stops while the target is connected.

## 1.1.2

- Fix a crash of the captured application when the capture stopped while another DLL had hooked the same functions. The hook is no longer unloaded: it releases everything it holds, passes calls through, and is woken up again by the next capture.
- Fix a capture that stayed blank when it was started again on an application that was already captured before.
- Fix a crash with Direct3D 12 when a capture stopped or the captured window changed size: shared textures were released while the GPU still used them.
- `is_capturing()` is false right after `stop()`, and the texture is empty instead of showing the last frame.

## 1.1.1

- Fix a capture that stayed blank when the target was hooked while it was still loading: the hook was loaded, but reported as failed.
- `ProcessCapture` tries again (up to 5 times) when hooking fails, instead of giving up until the target restarts.

## 1.1.0

- `ProcessCapture.apply_to_material`: put the capture straight into a material, for example one shared by several screens.
- `ProcessCapture.material_property`: choose which StandardMaterial3D texture gets the capture (`albedo_texture`, `emission_texture`, ...).
- `apply_to` on a MeshInstance3D now uses the material the mesh already has (surface 0) before creating a new one.
- The packaged addon contains a `VERSION` file.

## 1.0.0

First release.

- `ProcessCapture` node: finds a running application by executable name, window title or process id, hooks it at runtime and shows its frames on any mesh, sprite or control.
- `GpuCaptureReceiver`: receives the shared-texture stream on Compatibility (OpenGL, zero-copy), Direct3D 12 and Vulkan (one GPU copy each).
- `GpuCaptureInjector`: load and unload the hook in another process.
- `SpoutReceiver`: receive standard Spout senders (Compatibility renderer).
- Optional frame-rate cap for the captured application, optional Spout output.
- Builds against the Godot 4.4 API; works in 4.4 and newer.
