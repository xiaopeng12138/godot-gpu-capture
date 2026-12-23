# Changelog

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
