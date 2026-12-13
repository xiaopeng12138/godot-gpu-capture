#pragma once

#include <godot_cpp/classes/node.hpp>
#include <godot_cpp/classes/texture2d.hpp>
#include <godot_cpp/variant/rid.hpp>
#include <godot_cpp/variant/string.hpp>

class Spout;

namespace godot {

// A Texture2D whose RID is backed by an OpenGL texture that lives only in VRAM.
// Its contents are written by SpoutReceiver; it can be used anywhere a Texture2D can.
class GpuCaptureTexture : public Texture2D {
	GDCLASS(GpuCaptureTexture, Texture2D)

	RID rid; // stable proxy RID handed to materials
	RID placeholder;
	RID base; // texture the proxy currently points at
	int width = 16;
	int height = 16;

protected:
	static void _bind_methods() {}

public:
	GpuCaptureTexture();
	~GpuCaptureTexture() override;

	// Point the texture at new storage (render thread). Cheap: a proxy update, no copies.
	// p_free_previous: free the previously attached base RID (owned single-texture receivers).
	void _set_backing(RID p_new_base, int p_width, int p_height, bool p_free_previous = true);
	// If p_base is attached, fall back to the placeholder (before p_base is freed).
	void _detach_base(RID p_base);

	RID _get_rid() const override { return rid; }
	int32_t _get_width() const override { return width; }
	int32_t _get_height() const override { return height; }
	bool _has_alpha() const override { return false; }
	bool _is_pixel_opaque(int32_t, int32_t) const override { return true; }
	bool _has_mipmaps() const { return false; }
};

// Receives a Spout sender straight into a GpuCaptureTexture.
//
// Path (Compatibility / OpenGL renderer only):
//   sender's shared D3D11 texture --(GPU CopyResource)--> D3D11 texture linked to GL via
//   WGL_NV_DX_interop --(GPU framebuffer blit)--> Godot's GL texture.
// No pixel data is read back to system memory unless Spout falls back to CPU mode
// (reported by is_cpu_fallback(); refused when require_gpu_path is true).
class SpoutReceiver : public Node {
	GDCLASS(SpoutReceiver, Node)

	Spout *spout = nullptr;
	Ref<GpuCaptureTexture> texture;
	String sender_name;
	bool require_gpu_path = true;
	bool active = true;
	bool force_cpu_share = false;
	int64_t last_sender_frame = -1;

	unsigned int gl_tex = 0;
	unsigned int tex_w = 0;
	unsigned int tex_h = 0;

	// stats (written on the render thread, read on main; ints/doubles are fine for a demo)
	bool connected = false;
	bool gldx_ready = false;
	bool cpu_fallback = false;
	String connected_name;
	int sender_w = 0;
	int sender_h = 0;
	double sender_fps = 0.0;
	int64_t sender_frame = 0;
	int64_t frames_received = 0;
	int64_t frames_new = 0;
	double last_receive_usec = 0.0;
	double avg_receive_usec = 0.0;
	int sender_format = 0;
	String status = "idle";

	void _render_update();
	void _ensure_gl_texture(unsigned int w, unsigned int h);

protected:
	static void _bind_methods();
	void _notification(int p_what);

public:
	SpoutReceiver();
	~SpoutReceiver() override;

	void set_sender_name(const String &p_name);
	String get_sender_name() const { return sender_name; }
	void set_require_gpu_path(bool p) { require_gpu_path = p; }
	bool get_require_gpu_path() const { return require_gpu_path; }
	void set_active(bool p) { active = p; }
	bool get_active() const { return active; }
	void set_force_cpu_share(bool p);
	bool get_force_cpu_share() const { return force_cpu_share; }

	Ref<Texture2D> get_texture() const { return texture; }

	bool is_connected_to_sender() const { return connected; }
	bool is_gldx_interop() const { return gldx_ready; }
	bool is_cpu_fallback() const { return cpu_fallback; }
	String get_connected_sender() const { return connected_name; }
	Vector2i get_sender_size() const { return Vector2i(sender_w, sender_h); }
	double get_sender_fps() const { return sender_fps; }
	int64_t get_sender_frame() const { return sender_frame; }
	int64_t get_frames_received() const { return frames_received; }
	int64_t get_frames_new() const { return frames_new; }
	double get_last_receive_usec() const { return last_receive_usec; }
	double get_avg_receive_usec() const { return avg_receive_usec; }
	int get_sender_dxgi_format() const { return sender_format; }
	int get_gl_texture_id() const { return (int)gl_tex; }
	String get_status() const { return status; }
	PackedStringArray list_senders() const;
};

} // namespace godot
