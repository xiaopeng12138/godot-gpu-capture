#pragma once

#include "spout_receiver.h" // GpuCaptureTexture

#include <godot_cpp/classes/node.hpp>
#include <godot_cpp/variant/rid.hpp>

struct ID3D11Device5;
struct ID3D11DeviceContext4;
struct ID3D11Fence;
struct ID3D11Texture2D;
struct ID3D12Fence;
struct ID3D12Resource;
namespace gpucap { struct Header; }

namespace godot {

// Receives the GPU Capture shared-texture stream from gpu_capture_hook.dll, on every Godot renderer:
//
//  Compatibility (OpenGL)
//    gl_external_objects  slots imported with GL_EXT_memory_object_win32, fences as GL
//                         semaphores. Zero copies, GPU-side sync.
//    wgl_dx_interop       fallback: WGL_NV_DX_interop + D3D11.4 helper device: one GPU copy
//                         per new frame into a WGL-registered texture.
//  Forward+ / Mobile on Direct3D 12
//    d3d12_gpu_copy       slots opened on Godot's ID3D12Device, fences waited/signalled on
//                         Godot's command queue; one VRAM->VRAM copy per new frame into a
//                         Godot-owned texture (Godot cannot make views of foreign D3D12
//                         textures). No CPU copies, GPU-side sync.
//  Forward+ / Mobile on Vulkan
//    vulkan_gpu_copy      slots imported as VkImages (external memory; a tiny Vulkan layer in
//                         this DLL enables VK_KHR_external_memory_win32 on Godot's device),
//                         acquired from VK_QUEUE_FAMILY_EXTERNAL and GPU-copied into a
//                         Godot-owned texture on Godot's queue. No CPU copies.
//    vulkan_cpu_copy      fallback: GPU copy to a staging texture, upload through RAM.
//
// A new frame only flips which slot the Godot texture points at (texture_proxy_update).
class GpuCaptureReceiver : public Node {
	GDCLASS(GpuCaptureReceiver, Node)

public:
	enum Backend { BK_NONE, BK_GL_EXT, BK_GL_WGL, BK_D3D12, BK_VK_IMPORT, BK_VK_CPU };

private:
	static constexpr int kSlots = 6;
	static constexpr int kFramesInFlight = 3; // CPU-synced backends keep a slot this many frames

	Ref<GpuCaptureTexture> texture;
	String sender_name = "GpuCapture";
	bool active = true;
	bool allow_ext = true; // GL: allow GL_EXT_external_objects (else WGL interop)
	bool allow_vk_import = true; // Vulkan: try VkImage import (else CPU copy)

	// connection
	void *map = nullptr;
	gpucap::Header *hdr = nullptr;
	long generation = 0;
	unsigned long sender_pid_open = 0;
	void *wfence_nt = nullptr;
	void *rfence_nt = nullptr;
	Backend backend = BK_NONE;
	unsigned long long rvalue = 0;

	// GL external objects
	unsigned int wsem = 0, rsem = 0;
	unsigned int mem_obj[kSlots] = {};
	// D3D11 helper device (WGL fallback, Vulkan fence checks, CPU copy)
	ID3D11Device5 *dev = nullptr;
	ID3D11DeviceContext4 *ctx = nullptr;
	ID3D11Fence *wfence = nullptr, *rfence = nullptr;
	void *interop_dev = nullptr;
	bool wgl_locked = false;
	ID3D11Texture2D *tex[kSlots] = {};
	void *gl_obj[kSlots] = {};
	ID3D11Texture2D *staging = nullptr;
	// D3D12
	ID3D12Fence *wfence12 = nullptr, *rfence12 = nullptr;
	ID3D12Resource *res12[kSlots] = {};
	// Vulkan
	uint64_t vk_image[kSlots] = {};
	uint64_t vk_mem[kSlots] = {};
	static constexpr int kVkCmd = 4;
	uint64_t vk_pool = 0, vk_queue = 0, vk_dst_image = 0;
	uint64_t vk_cmd[kVkCmd] = {}, vk_fence[kVkCmd] = {};
	uint32_t vk_family = 0;
	uint32_t vk_next = 0;
	bool vk_dst_ready = false;
	bool vk_dst_cleared = false;
	int vk_slot_fence[kSlots] = {}; // 1 + command buffer that last copied the slot, 0 = free
	// RenderingDevice textures (D3D12 / Vulkan)
	RID rd_tex[kSlots];
	RID rd_dst; // D3D12: Godot-owned texture the current slot is GPU-copied into

	void *slot_nt[kSlots] = {};
	unsigned int gl_tex[kSlots] = {};
	RID slot_rid[kSlots];
	RID frame_rid; // the one that shows now
	int held = -1;
	int prev_held = -1;
	int64_t frame_counter = 0;
	int64_t last_used[kSlots] = {};
	double next_open_try = 0.0;

	// stats
	bool connected = false;
	String status = "idle";
	int width = 0, height = 0, dxgi_format = 0;
	int64_t frames_received = 0;
	int64_t sender_frame = 0;
	int64_t not_ready_skips = 0;
	double last_update_usec = 0.0;
	double avg_update_usec = 0.0;
	double avg_switch_usec = 0.0;
	double avg_idle_usec = 0.0;
	double frame_age_usec = 0.0;
	double avg_frame_age_usec = 0.0;
	double qpc_to_usec = 0.0;

	void _render_update();
	void _run_late_releases();
	bool _open_header();
	bool _open_connection();
	bool _open_d3d11_helper();
	bool _open_generation();
	bool _open_slots_gl_ext();
	bool _open_slots_gl_wgl();
	bool _open_slots_d3d12();
	bool _open_slots_vk_import();
	bool _open_slots_vk_cpu();
	bool _switch_to(int slot);
	void _close_generation();
	void _close_connection();
	void _close_all();

protected:
	static void _bind_methods();
	void _notification(int p_what);

public:
	GpuCaptureReceiver();
	~GpuCaptureReceiver() override;

	void set_sender_name(const String &p_name);
	String get_sender_name() const { return sender_name; }
	void set_active(bool p_enabled);
	bool get_active() const { return active; }
	void set_allow_gl_external_objects(bool p) { allow_ext = p; }
	bool get_allow_gl_external_objects() const { return allow_ext; }
	void set_allow_vulkan_import(bool p) { allow_vk_import = p; }
	bool get_allow_vulkan_import() const { return allow_vk_import; }
	Ref<Texture2D> get_texture() const { return texture; }
	/// Texture of the newest frame itself. The object in get_texture() only points at it, so its native
	/// handle never changes. Ask again for every frame.
	RID get_frame_rid() const { return frame_rid; }

	bool is_connected_to_sender() const { return connected; }
	String get_status() const { return status; }
	String get_path_name() const;
	bool is_zero_copy() const { return backend == BK_GL_EXT; }
	bool is_gpu_only() const { return backend != BK_VK_CPU && backend != BK_NONE; }
	Vector2i get_sender_size() const { return Vector2i(width, height); }
	int get_sender_dxgi_format() const { return dxgi_format; }
	int64_t get_frames_received() const { return frames_received; }
	int64_t get_sender_frame() const { return sender_frame; }
	int64_t get_sender_skipped_frames() const;
	int64_t get_not_ready_skips() const { return not_ready_skips; }
	double get_sender_hook_usec() const;
	double get_last_receive_usec() const { return last_update_usec; }
	double get_avg_receive_usec() const { return avg_update_usec; }
	double get_avg_switch_usec() const { return avg_switch_usec; }
	double get_avg_idle_usec() const { return avg_idle_usec; }
	double get_frame_age_usec() const { return frame_age_usec; }
	double get_avg_frame_age_usec() const { return avg_frame_age_usec; }
};

} // namespace godot
