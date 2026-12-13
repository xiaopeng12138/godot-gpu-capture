# Changelog

## 1.0.0

First release.

- `ProcessCapture` node: finds a running application by executable name, window title or process id, hooks it at runtime and shows its frames on any mesh, sprite or control.
- `GpuCaptureReceiver`: receives the shared-texture stream on Compatibility (OpenGL, zero-copy), Direct3D 12 and Vulkan (one GPU copy each).
- `GpuCaptureInjector`: load and unload the hook in another process.
- `SpoutReceiver`: receive standard Spout senders (Compatibility renderer).
- Optional frame-rate cap for the captured application, optional Spout output.
- Builds against the Godot 4.4 API; works in 4.4 and newer.
