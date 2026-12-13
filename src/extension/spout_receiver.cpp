#include "spout_receiver.h"

#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/callable_method_pointer.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include "Spout.h"

using namespace godot;

// ---------------------------------------------------------------------------
// GpuCaptureTexture

GpuCaptureTexture::GpuCaptureTexture() {
	RenderingServer *rs = RenderingServer::get_singleton();
	placeholder = rs->texture_2d_placeholder_create();
	base = placeholder;
	rid = rs->texture_proxy_create(placeholder);
}

GpuCaptureTexture::~GpuCaptureTexture() {
	RenderingServer *rs = RenderingServer::get_singleton();
	if (!rs) return;
	if (rid.is_valid()) rs->free_rid(rid);
	if (placeholder.is_valid()) rs->free_rid(placeholder);
}

void GpuCaptureTexture::_set_backing(RID p_new_base, int p_width, int p_height, bool p_free_previous) {
	RenderingServer *rs = RenderingServer::get_singleton();
	RID old = base;
	// Materials keep the proxy RID; only what it points at changes.
	rs->texture_proxy_update(rid, p_new_base);
	base = p_new_base;
	if (p_free_previous && old.is_valid() && old != placeholder && old != p_new_base) rs->free_rid(old);
	if (p_width != width || p_height != height) {
		width = p_width;
		height = p_height;
		call_deferred("emit_changed");
	}
}

void GpuCaptureTexture::_detach_base(RID p_base) {
	if (base != p_base) return;
	RenderingServer::get_singleton()->texture_proxy_update(rid, placeholder);
	base = placeholder;
}

// ---------------------------------------------------------------------------
// SpoutReceiver

namespace {
constexpr GLenum kDrawFboBinding = 0x8CA6;
constexpr GLenum kReadFboBinding = 0x8CAA;
constexpr GLenum kActiveTexture = 0x84E0;
constexpr GLenum kTexBinding2D = 0x8069;
constexpr GLenum kTexture0 = 0x84C0;
constexpr GLenum kRGBA8 = 0x8058;

double now_usec() {
	static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	return double(t.QuadPart) * 1e6 / double(f.QuadPart);
}
} // namespace

SpoutReceiver::SpoutReceiver() {
	texture.instantiate();
}

SpoutReceiver::~SpoutReceiver() {
	// GL objects belong to Godot's context; the Spout object releases its own interop
	// resources. Deleting while the context is current happens in NOTIFICATION_PREDELETE.
}

void SpoutReceiver::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_sender_name", "name"), &SpoutReceiver::set_sender_name);
	ClassDB::bind_method(D_METHOD("get_sender_name"), &SpoutReceiver::get_sender_name);
	ClassDB::bind_method(D_METHOD("set_require_gpu_path", "enabled"), &SpoutReceiver::set_require_gpu_path);
	ClassDB::bind_method(D_METHOD("get_require_gpu_path"), &SpoutReceiver::get_require_gpu_path);
	ClassDB::bind_method(D_METHOD("set_active", "enabled"), &SpoutReceiver::set_active);
	ClassDB::bind_method(D_METHOD("get_active"), &SpoutReceiver::get_active);
	ClassDB::bind_method(D_METHOD("set_force_cpu_share", "enabled"), &SpoutReceiver::set_force_cpu_share);
	ClassDB::bind_method(D_METHOD("get_force_cpu_share"), &SpoutReceiver::get_force_cpu_share);
	ClassDB::bind_method(D_METHOD("get_texture"), &SpoutReceiver::get_texture);

	ClassDB::bind_method(D_METHOD("is_connected_to_sender"), &SpoutReceiver::is_connected_to_sender);
	ClassDB::bind_method(D_METHOD("is_gldx_interop"), &SpoutReceiver::is_gldx_interop);
	ClassDB::bind_method(D_METHOD("is_cpu_fallback"), &SpoutReceiver::is_cpu_fallback);
	ClassDB::bind_method(D_METHOD("get_connected_sender"), &SpoutReceiver::get_connected_sender);
	ClassDB::bind_method(D_METHOD("get_sender_size"), &SpoutReceiver::get_sender_size);
	ClassDB::bind_method(D_METHOD("get_sender_fps"), &SpoutReceiver::get_sender_fps);
	ClassDB::bind_method(D_METHOD("get_sender_frame"), &SpoutReceiver::get_sender_frame);
	ClassDB::bind_method(D_METHOD("get_frames_received"), &SpoutReceiver::get_frames_received);
	ClassDB::bind_method(D_METHOD("get_frames_new"), &SpoutReceiver::get_frames_new);
	ClassDB::bind_method(D_METHOD("get_last_receive_usec"), &SpoutReceiver::get_last_receive_usec);
	ClassDB::bind_method(D_METHOD("get_avg_receive_usec"), &SpoutReceiver::get_avg_receive_usec);
	ClassDB::bind_method(D_METHOD("get_sender_dxgi_format"), &SpoutReceiver::get_sender_dxgi_format);
	ClassDB::bind_method(D_METHOD("get_gl_texture_id"), &SpoutReceiver::get_gl_texture_id);
	ClassDB::bind_method(D_METHOD("get_status"), &SpoutReceiver::get_status);
	ClassDB::bind_method(D_METHOD("list_senders"), &SpoutReceiver::list_senders);

	ADD_PROPERTY(PropertyInfo(Variant::STRING, "sender_name"), "set_sender_name", "get_sender_name");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "require_gpu_path"), "set_require_gpu_path", "get_require_gpu_path");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "force_cpu_share"), "set_force_cpu_share", "get_force_cpu_share");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "active"), "set_active", "get_active");
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "texture", PROPERTY_HINT_RESOURCE_TYPE, "Texture2D", PROPERTY_USAGE_NONE), "", "get_texture");
}

void SpoutReceiver::set_sender_name(const String &p_name) {
	sender_name = p_name;
	if (spout) {
		spout->ReleaseReceiver();
		spout->SetReceiverName(sender_name.is_empty() ? nullptr : sender_name.utf8().get_data());
	}
}

void SpoutReceiver::set_force_cpu_share(bool p) {
	// Benchmark switch: make Spout use its CPU (staging texture + glTexSubImage) path instead
	// of GL/DX interop, to compare against the GPU-only path.
	force_cpu_share = p;
	if (spout) {
		spout->ReleaseReceiver();
		spout->OpenSpout();
		spout->SetCPUshare(p);
	}
}

PackedStringArray SpoutReceiver::list_senders() const {
	PackedStringArray out;
	Spout tmp;
	int n = tmp.GetSenderCount();
	char name[256];
	for (int i = 0; i < n; i++) {
		if (tmp.GetSender(i, name, 256)) out.push_back(String::utf8(name));
	}
	return out;
}

void SpoutReceiver::_notification(int p_what) {
	if (Engine::get_singleton()->is_editor_hint()) return;
	switch (p_what) {
		case NOTIFICATION_READY: {
			String method = ProjectSettings::get_singleton()->get_setting("rendering/renderer/rendering_method", "");
			if (method != "gl_compatibility") {
				status = "error: SpoutReceiver needs the Compatibility (OpenGL) renderer, running " + method;
				UtilityFunctions::push_error(status);
				active = false;
			}
			set_process(true);
		} break;
		case NOTIFICATION_PROCESS: {
			if (!active) return;
			RenderingServer::get_singleton()->call_on_render_thread(callable_mp(this, &SpoutReceiver::_render_update));
		} break;
		case NOTIFICATION_PREDELETE: {
			if (spout) {
				spout->ReleaseReceiver();
				delete spout;
				spout = nullptr;
			}
		} break;
	}
}

void SpoutReceiver::_ensure_gl_texture(unsigned int w, unsigned int h) {
	if (gl_tex && w == tex_w && h == tex_h) return;

	GLint prev_bind = 0;
	glGetIntegerv(kTexBinding2D, &prev_bind);

	// A fresh GL texture per size. The previous one is handed to Godot's texture storage
	// via texture_replace and released there.
	GLuint t = 0;
	glGenTextures(1, &t);
	glBindTexture(GL_TEXTURE_2D, t);
	glTexImage2D(GL_TEXTURE_2D, 0, kRGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, 0x812F); // CLAMP_TO_EDGE
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, 0x812F);
	glBindTexture(GL_TEXTURE_2D, prev_bind);

	gl_tex = t;
	tex_w = w;
	tex_h = h;

	RID new_rid = RenderingServer::get_singleton()->texture_create_from_native_handle(
			RenderingServer::TEXTURE_TYPE_2D, Image::FORMAT_RGBA8, (uint64_t)t, w, h, 1, 1);
	texture->_set_backing(new_rid, (int)w, (int)h);
	UtilityFunctions::print("[SpoutReceiver] GL texture ", (int)t, " created ", (int)w, "x", (int)h);
}

void SpoutReceiver::_render_update() {
	if (!spout) {
		spout = new Spout();
		if (!sender_name.is_empty()) spout->SetReceiverName(sender_name.utf8().get_data());
		spout->OpenSpout(); // must run before SetCPUshare, it re-derives the share mode
		if (force_cpu_share) spout->SetCPUshare(true);
		UtilityFunctions::print("[SpoutReceiver] Spout ready: GL/DX interop=", spout->IsGLDXready(), " cpu_share=", spout->GetCPUshare());
	}

	// Preserve the bits of GL state Spout's blit touches; Godot's GLES3 backend caches some of them.
	GLint draw_fbo = 0, read_fbo = 0, active_tex = kTexture0, tex2d = 0;
	glGetIntegerv(kDrawFboBinding, &draw_fbo);
	glGetIntegerv(kReadFboBinding, &read_fbo);
	glGetIntegerv(kActiveTexture, &active_tex);
	glGetIntegerv(kTexBinding2D, &tex2d);

	double t0 = now_usec();
	bool ok = false;
	if (gl_tex) {
		ok = spout->ReceiveTexture(gl_tex, GL_TEXTURE_2D, false, (GLuint)draw_fbo);
	} else {
		ok = spout->ReceiveTexture(); // connect only; size is known after this
	}
	double dt = now_usec() - t0;

	gldx_ready = spout->IsGLDXready();
	cpu_fallback = spout->GetCPUshare() || !gldx_ready;

	if (ok) {
		connected = true;
		connected_name = String::utf8(spout->GetSenderName());
		sender_w = (int)spout->GetSenderWidth();
		sender_h = (int)spout->GetSenderHeight();
		sender_fps = spout->GetSenderFps();
		sender_frame = spout->GetSenderFrame();
		sender_format = (int)spout->GetSenderFormat();

		if (require_gpu_path && cpu_fallback && !force_cpu_share) {
			status = "refused: Spout fell back to CPU copy (GL/DX interop unavailable)";
		} else if (spout->IsUpdated() || !gl_tex || tex_w != (unsigned)sender_w || tex_h != (unsigned)sender_h) {
			_ensure_gl_texture(sender_w, sender_h);
			status = "connected (size changed)";
		} else {
			frames_received++;
			if (sender_frame != last_sender_frame) frames_new++;
			last_sender_frame = sender_frame;
			last_receive_usec = dt;
			avg_receive_usec = avg_receive_usec == 0.0 ? dt : avg_receive_usec * 0.95 + dt * 0.05;
			status = cpu_fallback ? "receiving (CPU path: staging readback + upload)" : "receiving (GPU: WGL_NV_DX_interop)";
		}
	} else {
		if (connected) UtilityFunctions::print("[SpoutReceiver] sender lost");
		connected = false;
		status = "waiting for sender";
	}

	// Restore
	glActiveTexture(active_tex);
	glBindTexture(GL_TEXTURE_2D, tex2d);
	glBindFramebufferEXT(GL_READ_FRAMEBUFFER_EXT, read_fbo);
	glBindFramebufferEXT(GL_DRAW_FRAMEBUFFER_EXT, draw_fbo);
}
