#include "capture_receiver.h"

#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/rd_texture_format.hpp>
#include <godot_cpp/classes/rd_texture_view.hpp>
#include <godot_cpp/classes/rendering_device.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/callable_method_pointer.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <GL/gl.h>

#include <vector>

#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#include "gpu_capture_protocol.h"

#pragma comment(lib, "d3d12.lib")

using namespace godot;

bool gpucap_vk_layer_active(); // vk_layer.cpp
const char *gpucap_vk_layer_diag();

namespace {

// ---- GL (EXT_memory_object(_win32), EXT_semaphore(_win32)) ----------------------------
constexpr GLenum kGL_NUM_EXTENSIONS = 0x821D;
constexpr GLenum kGL_DEDICATED_MEMORY_OBJECT_EXT = 0x9581;
constexpr GLenum kGL_HANDLE_TYPE_D3D11_IMAGE_EXT = 0x958B;
constexpr GLenum kGL_HANDLE_TYPE_D3D12_FENCE_EXT = 0x9594;
constexpr GLenum kGL_D3D12_FENCE_VALUE_EXT = 0x9595;
constexpr GLenum kGL_LAYOUT_SHADER_READ_ONLY_EXT = 0x9591;
constexpr GLenum kGL_TEXTURE_SWIZZLE_R = 0x8E42;
constexpr GLenum kGL_TEXTURE_SWIZZLE_B = 0x8E44;
constexpr GLenum kGL_CLAMP_TO_EDGE = 0x812F;
constexpr GLenum kGL_TEXTURE_BINDING_2D = 0x8069;
constexpr GLenum kGL_RGBA8 = 0x8058;
constexpr GLenum kGL_RGB10_A2 = 0x8059;
constexpr GLenum kGL_RGBA16F = 0x881A;

typedef const GLubyte *(APIENTRY *PFN_glGetStringi)(GLenum, GLuint);
typedef void(APIENTRY *PFN_glCreateMemoryObjectsEXT)(GLsizei, GLuint *);
typedef void(APIENTRY *PFN_glDeleteMemoryObjectsEXT)(GLsizei, const GLuint *);
typedef void(APIENTRY *PFN_glMemoryObjectParameterivEXT)(GLuint, GLenum, const GLint *);
typedef void(APIENTRY *PFN_glImportMemoryWin32HandleEXT)(GLuint, unsigned long long, GLenum, void *);
typedef void(APIENTRY *PFN_glTexStorageMem2DEXT)(GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLuint, unsigned long long);
typedef void(APIENTRY *PFN_glGenSemaphoresEXT)(GLsizei, GLuint *);
typedef void(APIENTRY *PFN_glDeleteSemaphoresEXT)(GLsizei, const GLuint *);
typedef void(APIENTRY *PFN_glImportSemaphoreWin32HandleEXT)(GLuint, GLenum, void *);
typedef void(APIENTRY *PFN_glSemaphoreParameterui64vEXT)(GLuint, GLenum, const unsigned long long *);
typedef void(APIENTRY *PFN_glWaitSemaphoreEXT)(GLuint, GLuint, const GLuint *, GLuint, const GLuint *, const GLenum *);
typedef void(APIENTRY *PFN_glSignalSemaphoreEXT)(GLuint, GLuint, const GLuint *, GLuint, const GLuint *, const GLenum *);

struct GlExt {
	bool tried = false, ok = false;
	PFN_glCreateMemoryObjectsEXT createMem = nullptr;
	PFN_glDeleteMemoryObjectsEXT deleteMem = nullptr;
	PFN_glMemoryObjectParameterivEXT memParam = nullptr;
	PFN_glImportMemoryWin32HandleEXT importMem = nullptr;
	PFN_glTexStorageMem2DEXT texStorageMem2D = nullptr;
	PFN_glGenSemaphoresEXT genSem = nullptr;
	PFN_glDeleteSemaphoresEXT deleteSem = nullptr;
	PFN_glImportSemaphoreWin32HandleEXT importSem = nullptr;
	PFN_glSemaphoreParameterui64vEXT semParam = nullptr;
	PFN_glWaitSemaphoreEXT waitSem = nullptr;
	PFN_glSignalSemaphoreEXT signalSem = nullptr;

	bool load() {
		if (tried) return ok;
		tried = true;
		auto getStringi = (PFN_glGetStringi)wglGetProcAddress("glGetStringi");
		if (!getStringi) return false;
		GLint n = 0;
		glGetIntegerv(kGL_NUM_EXTENSIONS, &n);
		bool mem = false, sem = false;
		for (GLint i = 0; i < n; i++) {
			const char *e = (const char *)getStringi(GL_EXTENSIONS, i);
			if (!e) continue;
			if (!strcmp(e, "GL_EXT_memory_object_win32")) mem = true;
			if (!strcmp(e, "GL_EXT_semaphore_win32")) sem = true;
		}
#define LOADGL(var, name) var = (decltype(var))wglGetProcAddress(name)
		LOADGL(createMem, "glCreateMemoryObjectsEXT");
		LOADGL(deleteMem, "glDeleteMemoryObjectsEXT");
		LOADGL(memParam, "glMemoryObjectParameterivEXT");
		LOADGL(importMem, "glImportMemoryWin32HandleEXT");
		LOADGL(texStorageMem2D, "glTexStorageMem2DEXT");
		LOADGL(genSem, "glGenSemaphoresEXT");
		LOADGL(deleteSem, "glDeleteSemaphoresEXT");
		LOADGL(importSem, "glImportSemaphoreWin32HandleEXT");
		LOADGL(semParam, "glSemaphoreParameterui64vEXT");
		LOADGL(waitSem, "glWaitSemaphoreEXT");
		LOADGL(signalSem, "glSignalSemaphoreEXT");
#undef LOADGL
		ok = mem && sem && createMem && deleteMem && memParam && importMem && texStorageMem2D && genSem &&
				deleteSem && importSem && semParam && waitSem && signalSem;
		return ok;
	}
} glx;

// ---- WGL_NV_DX_interop ---------------------------------------------------------------
typedef HANDLE(WINAPI *PFN_wglDXOpenDeviceNV)(void *dxDevice);
typedef BOOL(WINAPI *PFN_wglDXCloseDeviceNV)(HANDLE hDevice);
typedef HANDLE(WINAPI *PFN_wglDXRegisterObjectNV)(HANDLE hDevice, void *dxObject, GLuint name, GLenum type, GLenum access);
typedef BOOL(WINAPI *PFN_wglDXUnregisterObjectNV)(HANDLE hDevice, HANDLE hObject);
typedef BOOL(WINAPI *PFN_wglDXLockObjectsNV)(HANDLE hDevice, GLint count, HANDLE *hObjects);
typedef BOOL(WINAPI *PFN_wglDXUnlockObjectsNV)(HANDLE hDevice, GLint count, HANDLE *hObjects);
constexpr GLenum kAccessReadOnly = 0x0000;

struct Wgl {
	PFN_wglDXOpenDeviceNV open = nullptr;
	PFN_wglDXCloseDeviceNV close = nullptr;
	PFN_wglDXRegisterObjectNV reg = nullptr;
	PFN_wglDXUnregisterObjectNV unreg = nullptr;
	PFN_wglDXLockObjectsNV lock = nullptr;
	PFN_wglDXUnlockObjectsNV unlock = nullptr;
	bool load() {
		if (open) return true;
		open = (PFN_wglDXOpenDeviceNV)wglGetProcAddress("wglDXOpenDeviceNV");
		close = (PFN_wglDXCloseDeviceNV)wglGetProcAddress("wglDXCloseDeviceNV");
		reg = (PFN_wglDXRegisterObjectNV)wglGetProcAddress("wglDXRegisterObjectNV");
		unreg = (PFN_wglDXUnregisterObjectNV)wglGetProcAddress("wglDXUnregisterObjectNV");
		lock = (PFN_wglDXLockObjectsNV)wglGetProcAddress("wglDXLockObjectsNV");
		unlock = (PFN_wglDXUnlockObjectsNV)wglGetProcAddress("wglDXUnlockObjectsNV");
		return open && close && reg && unreg && lock && unlock;
	}
} wgl;

// ---- Vulkan (loaded from Godot's own vulkan-1.dll; device handles come from Godot) -------
struct Vk {
	VkInstance instance = VK_NULL_HANDLE;
	VkPhysicalDevice phys = VK_NULL_HANDLE;
	VkDevice device = VK_NULL_HANDLE;
	PFN_vkGetInstanceProcAddr gipa = nullptr;
	PFN_vkGetDeviceProcAddr gdpa = nullptr;
	PFN_vkCreateImage createImage = nullptr;
	PFN_vkDestroyImage destroyImage = nullptr;
	PFN_vkGetImageMemoryRequirements imageMemReq = nullptr;
	PFN_vkAllocateMemory allocateMemory = nullptr;
	PFN_vkFreeMemory freeMemory = nullptr;
	PFN_vkBindImageMemory bindImageMemory = nullptr;
	PFN_vkGetPhysicalDeviceMemoryProperties memProps = nullptr;
	PFN_vkGetMemoryWin32HandlePropertiesKHR win32HandleProps = nullptr; // null unless the extension is enabled
	PFN_vkCreateCommandPool createCommandPool = nullptr;
	PFN_vkDestroyCommandPool destroyCommandPool = nullptr;
	PFN_vkAllocateCommandBuffers allocateCommandBuffers = nullptr;
	PFN_vkBeginCommandBuffer beginCommandBuffer = nullptr;
	PFN_vkEndCommandBuffer endCommandBuffer = nullptr;
	PFN_vkResetCommandBuffer resetCommandBuffer = nullptr;
	PFN_vkCmdPipelineBarrier cmdPipelineBarrier = nullptr;
	PFN_vkCmdCopyImage cmdCopyImage = nullptr;
	PFN_vkQueueSubmit queueSubmit = nullptr;
	PFN_vkCreateFence createFence = nullptr;
	PFN_vkDestroyFence destroyFence = nullptr;
	PFN_vkGetFenceStatus getFenceStatus = nullptr;
	PFN_vkWaitForFences waitForFences = nullptr;
	PFN_vkResetFences resetFences = nullptr;
	bool load(VkInstance i, VkPhysicalDevice p, VkDevice d) {
		if (device == d && createImage) return true;
		instance = i;
		phys = p;
		device = d;
		HMODULE m = GetModuleHandleW(L"vulkan-1.dll");
		if (!m) return false;
		gipa = (PFN_vkGetInstanceProcAddr)GetProcAddress(m, "vkGetInstanceProcAddr");
		if (!gipa) return false;
		gdpa = (PFN_vkGetDeviceProcAddr)gipa(instance, "vkGetDeviceProcAddr");
		memProps = (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(instance, "vkGetPhysicalDeviceMemoryProperties");
		if (!gdpa || !memProps) return false;
#define LOADVK(var, name) var = (decltype(var))gdpa(device, name)
		LOADVK(createImage, "vkCreateImage");
		LOADVK(destroyImage, "vkDestroyImage");
		LOADVK(imageMemReq, "vkGetImageMemoryRequirements");
		LOADVK(allocateMemory, "vkAllocateMemory");
		LOADVK(freeMemory, "vkFreeMemory");
		LOADVK(bindImageMemory, "vkBindImageMemory");
		LOADVK(win32HandleProps, "vkGetMemoryWin32HandlePropertiesKHR");
		LOADVK(createCommandPool, "vkCreateCommandPool");
		LOADVK(destroyCommandPool, "vkDestroyCommandPool");
		LOADVK(allocateCommandBuffers, "vkAllocateCommandBuffers");
		LOADVK(beginCommandBuffer, "vkBeginCommandBuffer");
		LOADVK(endCommandBuffer, "vkEndCommandBuffer");
		LOADVK(resetCommandBuffer, "vkResetCommandBuffer");
		LOADVK(cmdPipelineBarrier, "vkCmdPipelineBarrier");
		LOADVK(cmdCopyImage, "vkCmdCopyImage");
		LOADVK(queueSubmit, "vkQueueSubmit");
		LOADVK(createFence, "vkCreateFence");
		LOADVK(destroyFence, "vkDestroyFence");
		LOADVK(getFenceStatus, "vkGetFenceStatus");
		LOADVK(waitForFences, "vkWaitForFences");
		LOADVK(resetFences, "vkResetFences");
#undef LOADVK
		return createImage && destroyImage && imageMemReq && allocateMemory && freeMemory && bindImageMemory &&
				createCommandPool && allocateCommandBuffers && beginCommandBuffer && endCommandBuffer && resetCommandBuffer &&
				cmdPipelineBarrier && cmdCopyImage && queueSubmit && createFence && getFenceStatus && waitForFences && resetFences;
	}
} vk;

inline int64_t qpc() {
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	return t.QuadPart;
}

inline int64_t luid64(const LUID &l) { return ((int64_t)l.HighPart << 32) | l.LowPart; }

GLenum gl_format_for(uint32_t dxgi, bool *swap_rb) {
	*swap_rb = false;
	switch (dxgi) {
		case 27: case 28: case 29: return kGL_RGBA8;
		case 87: case 90: case 91: *swap_rb = true; return kGL_RGBA8;
		case 23: case 24: return kGL_RGB10_A2;
		case 9: case 10: return kGL_RGBA16F;
		default: return 0;
	}
}

RenderingDevice::DataFormat rd_format_for(uint32_t dxgi) {
	switch (dxgi) {
		case 27: case 28: case 29: return RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM;
		case 87: case 90: case 91: return RenderingDevice::DATA_FORMAT_B8G8R8A8_UNORM;
		case 23: case 24: return RenderingDevice::DATA_FORMAT_A2B10G10R10_UNORM_PACK32;
		case 9: case 10: return RenderingDevice::DATA_FORMAT_R16G16B16A16_SFLOAT;
		default: return RenderingDevice::DATA_FORMAT_MAX;
	}
}

// Godot samples 3D albedo through an sRGB view: the image must allow that format too.
VkFormat vk_srgb_for(VkFormat f) {
	switch (f) {
		case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB;
		case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;
		default: return VK_FORMAT_UNDEFINED;
	}
}

VkFormat vk_format_for(uint32_t dxgi) {
	switch (dxgi) {
		case 27: case 28: case 29: return VK_FORMAT_R8G8B8A8_UNORM;
		case 87: case 90: case 91: return VK_FORMAT_B8G8R8A8_UNORM;
		case 23: case 24: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
		case 9: case 10: return VK_FORMAT_R16G16B16A16_SFLOAT;
		default: return VK_FORMAT_UNDEFINED;
	}
}

int bytes_per_pixel(uint32_t dxgi) { return (dxgi == 9 || dxgi == 10) ? 8 : 4; }

HANDLE dup_from(DWORD pid, uint64_t remote) {
	HANDLE proc = OpenProcess(PROCESS_DUP_HANDLE, FALSE, pid);
	HANDLE local = nullptr;
	if (proc) {
		DuplicateHandle(proc, (HANDLE)remote, GetCurrentProcess(), &local, 0, FALSE, DUPLICATE_SAME_ACCESS);
		CloseHandle(proc);
	}
	return local;
}

} // namespace

// ---------------------------------------------------------------------------------------

GpuCaptureReceiver::GpuCaptureReceiver() {
	texture.instantiate();
	LARGE_INTEGER f;
	QueryPerformanceFrequency(&f);
	qpc_to_usec = 1e6 / double(f.QuadPart);
}

GpuCaptureReceiver::~GpuCaptureReceiver() {}

String GpuCaptureReceiver::get_path_name() const {
	switch (backend) {
		case BK_GL_EXT: return "gl_external_objects";
		case BK_GL_WGL: return "wgl_dx_interop";
		case BK_D3D12: return "d3d12_gpu_copy";
		case BK_VK_IMPORT: return "vulkan_gpu_copy";
		case BK_VK_CPU: return "vulkan_cpu_copy";
		default: return "none";
	}
}

void GpuCaptureReceiver::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_sender_name", "name"), &GpuCaptureReceiver::set_sender_name);
	ClassDB::bind_method(D_METHOD("get_sender_name"), &GpuCaptureReceiver::get_sender_name);
	ClassDB::bind_method(D_METHOD("set_active", "enabled"), &GpuCaptureReceiver::set_active);
	ClassDB::bind_method(D_METHOD("get_active"), &GpuCaptureReceiver::get_active);
	ClassDB::bind_method(D_METHOD("set_allow_gl_external_objects", "enabled"), &GpuCaptureReceiver::set_allow_gl_external_objects);
	ClassDB::bind_method(D_METHOD("get_allow_gl_external_objects"), &GpuCaptureReceiver::get_allow_gl_external_objects);
	ClassDB::bind_method(D_METHOD("set_allow_vulkan_import", "enabled"), &GpuCaptureReceiver::set_allow_vulkan_import);
	ClassDB::bind_method(D_METHOD("get_allow_vulkan_import"), &GpuCaptureReceiver::get_allow_vulkan_import);
	ClassDB::bind_method(D_METHOD("get_texture"), &GpuCaptureReceiver::get_texture);
	ClassDB::bind_method(D_METHOD("get_frame_rid"), &GpuCaptureReceiver::get_frame_rid);
	ClassDB::bind_method(D_METHOD("is_connected_to_sender"), &GpuCaptureReceiver::is_connected_to_sender);
	ClassDB::bind_method(D_METHOD("get_status"), &GpuCaptureReceiver::get_status);
	ClassDB::bind_method(D_METHOD("get_path_name"), &GpuCaptureReceiver::get_path_name);
	ClassDB::bind_method(D_METHOD("is_zero_copy"), &GpuCaptureReceiver::is_zero_copy);
	ClassDB::bind_method(D_METHOD("is_gpu_only"), &GpuCaptureReceiver::is_gpu_only);
	ClassDB::bind_method(D_METHOD("get_sender_size"), &GpuCaptureReceiver::get_sender_size);
	ClassDB::bind_method(D_METHOD("get_sender_dxgi_format"), &GpuCaptureReceiver::get_sender_dxgi_format);
	ClassDB::bind_method(D_METHOD("get_frames_received"), &GpuCaptureReceiver::get_frames_received);
	ClassDB::bind_method(D_METHOD("get_sender_frame"), &GpuCaptureReceiver::get_sender_frame);
	ClassDB::bind_method(D_METHOD("get_sender_skipped_frames"), &GpuCaptureReceiver::get_sender_skipped_frames);
	ClassDB::bind_method(D_METHOD("get_not_ready_skips"), &GpuCaptureReceiver::get_not_ready_skips);
	ClassDB::bind_method(D_METHOD("get_sender_hook_usec"), &GpuCaptureReceiver::get_sender_hook_usec);
	ClassDB::bind_method(D_METHOD("get_last_receive_usec"), &GpuCaptureReceiver::get_last_receive_usec);
	ClassDB::bind_method(D_METHOD("get_avg_receive_usec"), &GpuCaptureReceiver::get_avg_receive_usec);
	ClassDB::bind_method(D_METHOD("get_avg_switch_usec"), &GpuCaptureReceiver::get_avg_switch_usec);
	ClassDB::bind_method(D_METHOD("get_avg_idle_usec"), &GpuCaptureReceiver::get_avg_idle_usec);
	ClassDB::bind_method(D_METHOD("get_frame_age_usec"), &GpuCaptureReceiver::get_frame_age_usec);
	ClassDB::bind_method(D_METHOD("get_avg_frame_age_usec"), &GpuCaptureReceiver::get_avg_frame_age_usec);

	ADD_PROPERTY(PropertyInfo(Variant::STRING, "sender_name"), "set_sender_name", "get_sender_name");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "active"), "set_active", "get_active");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "allow_gl_external_objects"), "set_allow_gl_external_objects", "get_allow_gl_external_objects");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "allow_vulkan_import"), "set_allow_vulkan_import", "get_allow_vulkan_import");
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "texture", PROPERTY_HINT_RESOURCE_TYPE, "Texture2D", PROPERTY_USAGE_NONE), "", "get_texture");
}

void GpuCaptureReceiver::set_sender_name(const String &p_name) {
	if (p_name == sender_name) return;
	sender_name = p_name;
	if (hdr) RenderingServer::get_singleton()->call_on_render_thread(callable_mp(this, &GpuCaptureReceiver::_close_all));
}

// D3D12 command lists do not keep their resources alive, and Godot may still be recording or
// executing a frame that copies from a slot. Objects are let go once those frames are over.
// Render thread only. What is left when the application quits goes with the process.
namespace {
struct LateRelease {
	IUnknown *object;
	int64_t frame;
};
std::vector<LateRelease> late_releases;
constexpr int64_t kLateFrames = 6; // more than Godot's largest frame queue

template <typename T>
void release_late(T *&object) {
	if (object) late_releases.push_back({ object, Engine::get_singleton()->get_frames_drawn() });
	object = nullptr;
}
} // namespace

void GpuCaptureReceiver::_run_late_releases() {
	int64_t now = Engine::get_singleton()->get_frames_drawn();
	size_t kept = 0;
	for (LateRelease &r : late_releases) {
		if (now - r.frame > kLateFrames) r.object->Release();
		else late_releases[kept++] = r;
	}
	late_releases.resize(kept);
}

void GpuCaptureReceiver::set_active(bool p_enabled) {
	if (p_enabled == active) return;
	active = p_enabled;
	if (active) return;
	connected = false;
	status = "stopped";
	if (hdr) RenderingServer::get_singleton()->call_on_render_thread(callable_mp(this, &GpuCaptureReceiver::_close_all));
}

int64_t GpuCaptureReceiver::get_sender_skipped_frames() const { return hdr ? hdr->skipped_frames : 0; }
double GpuCaptureReceiver::get_sender_hook_usec() const { return hdr ? hdr->sender_hook_ns_avg / 1000.0 : 0.0; }

void GpuCaptureReceiver::_notification(int p_what) {
	if (Engine::get_singleton()->is_editor_hint()) return;
	switch (p_what) {
		case NOTIFICATION_READY: set_process(true); break;
		case NOTIFICATION_PROCESS:
			RenderingServer::get_singleton()->call_on_render_thread(active ? callable_mp(this, &GpuCaptureReceiver::_render_update)
																		   : callable_mp(this, &GpuCaptureReceiver::_run_late_releases));
			break;
		case NOTIFICATION_PREDELETE: _close_all(); break;
	}
}

bool GpuCaptureReceiver::_open_header() {
	if (hdr) return true;
	double now = Time::get_singleton()->get_ticks_msec() / 1000.0;
	if (now < next_open_try) return false;
	next_open_try = now + 0.5;
	wchar_t n[256];
	gpucap::header_name(n, 256, sender_name.utf8().get_data());
	HANDLE h = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, n);
	if (!h) return false;
	auto *p = (gpucap::Header *)MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(gpucap::Header));
	if (!p || p->magic != gpucap::kMagic || p->version != gpucap::kVersion) {
		if (p) UnmapViewOfFile(p);
		CloseHandle(h);
		status = "fast-share header has wrong version";
		return false;
	}
	map = h;
	hdr = p;
	generation = 0;
	return true;
}

// Small D3D11.4 device on the sender's adapter: WGL fallback, Vulkan fence checks, CPU copy.
bool GpuCaptureReceiver::_open_d3d11_helper() {
	if (dev) return true;
	int64_t want = luid64(hdr->adapter_luid);
	IDXGIFactory1 *factory = nullptr;
	CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory);
	IDXGIAdapter1 *chosen = nullptr;
	for (UINT i = 0; factory; i++) {
		IDXGIAdapter1 *a = nullptr;
		if (factory->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
		DXGI_ADAPTER_DESC1 d;
		a->GetDesc1(&d);
		if (luid64(d.AdapterLuid) == want) { chosen = a; break; }
		a->Release();
	}
	if (factory) factory->Release();
	ID3D11Device *base = nullptr;
	ID3D11DeviceContext *bctx = nullptr;
	HRESULT hr = D3D11CreateDevice(chosen, chosen ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
			D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &base, nullptr, &bctx);
	if (chosen) chosen->Release();
	if (SUCCEEDED(hr)) hr = base->QueryInterface(__uuidof(ID3D11Device5), (void **)&dev);
	if (SUCCEEDED(hr)) hr = bctx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void **)&ctx);
	if (bctx) bctx->Release();
	if (base) base->Release();
	if (SUCCEEDED(hr)) hr = dev->OpenSharedFence((HANDLE)wfence_nt, __uuidof(ID3D11Fence), (void **)&wfence);
	if (SUCCEEDED(hr)) hr = dev->OpenSharedFence((HANDLE)rfence_nt, __uuidof(ID3D11Fence), (void **)&rfence);
	if (FAILED(hr)) {
		status = vformat("error: D3D11.4 helper device hr=0x%08x", (int64_t)(uint32_t)hr);
		return false;
	}
	return true;
}

// Per sender process: fences and the backend for Godot's current renderer.
bool GpuCaptureReceiver::_open_connection() {
	_close_connection();
	DWORD pid = hdr->sender_pid;
	wfence_nt = dup_from(pid, hdr->write_fence_handle);
	rfence_nt = dup_from(pid, hdr->read_fence_handle);
	if (!wfence_nt || !rfence_nt) {
		status = vformat("error: cannot duplicate sender fences from pid %d (%d)", (int64_t)pid, (int64_t)GetLastError());
		return false;
	}
	rvalue = (unsigned long long)hdr->read_fence_next;

	RenderingServer *rs = RenderingServer::get_singleton();
	RenderingDevice *rd = rs->get_rendering_device();
	String driver = rs->get_current_rendering_driver_name();

	if (!rd) {
		// Compatibility renderer (OpenGL).
		backend = BK_GL_WGL;
		if (allow_ext && glx.load()) {
			while (glGetError() != GL_NO_ERROR) {}
			glx.genSem(1, &wsem);
			glx.genSem(1, &rsem);
			glx.importSem(wsem, kGL_HANDLE_TYPE_D3D12_FENCE_EXT, wfence_nt);
			glx.importSem(rsem, kGL_HANDLE_TYPE_D3D12_FENCE_EXT, rfence_nt);
			if (glGetError() == GL_NO_ERROR) {
				backend = BK_GL_EXT;
			} else {
				glx.deleteSem(1, &wsem);
				glx.deleteSem(1, &rsem);
				wsem = rsem = 0;
			}
		}
		if (backend == BK_GL_WGL) {
			if (!wgl.load()) {
				status = "error: no GL_EXT_external_objects_win32 and no WGL_NV_DX_interop";
				return false;
			}
			if (!_open_d3d11_helper()) return false;
			interop_dev = wgl.open(dev);
			if (!interop_dev) {
				status = "error: wglDXOpenDeviceNV failed";
				return false;
			}
		}
	} else if (driver == "d3d12") {
		auto *d12 = (ID3D12Device *)rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_LOGICAL_DEVICE, RID(), 0);
		HRESULT hr = d12 ? d12->OpenSharedHandle((HANDLE)wfence_nt, __uuidof(ID3D12Fence), (void **)&wfence12) : E_POINTER;
		if (SUCCEEDED(hr)) hr = d12->OpenSharedHandle((HANDLE)rfence_nt, __uuidof(ID3D12Fence), (void **)&rfence12);
		if (FAILED(hr)) {
			status = vformat("error: D3D12 OpenSharedHandle(fence) hr=0x%08x", (int64_t)(uint32_t)hr);
			return false;
		}
		backend = BK_D3D12;
	} else if (driver == "vulkan") {
		if (!_open_d3d11_helper()) return false; // CPU-side fence checks
		backend = BK_VK_CPU;
		if (allow_vk_import) {
			auto inst = (VkInstance)rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_TOPMOST_OBJECT, RID(), 0);
			auto phys = (VkPhysicalDevice)rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_PHYSICAL_DEVICE, RID(), 0);
			auto vdev = (VkDevice)rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_LOGICAL_DEVICE, RID(), 0);
			UtilityFunctions::print("[GpuCaptureReceiver] Vulkan layer: ", gpucap_vk_layer_diag());
			if (gpucap_vk_layer_active() && vk.load(inst, phys, vdev) && vk.win32HandleProps) backend = BK_VK_IMPORT;
		}
	} else {
		status = "error: unsupported rendering driver " + driver;
		return false;
	}
	sender_pid_open = pid;
	return true;
}

void GpuCaptureReceiver::_close_connection() {
	_close_generation();
	if (wsem) { glx.deleteSem(1, &wsem); wsem = 0; }
	if (rsem) { glx.deleteSem(1, &rsem); rsem = 0; }
	if (interop_dev) { wgl.close(interop_dev); interop_dev = nullptr; }
	if (vk_pool) {
		for (int k = 0; k < kVkCmd; k++) if (vk_fence[k]) { vk.destroyFence(vk.device, (VkFence)vk_fence[k], nullptr); vk_fence[k] = 0; }
		vk.destroyCommandPool(vk.device, (VkCommandPool)vk_pool, nullptr);
		vk_pool = 0;
	}
	release_late(wfence12);
	release_late(rfence12);
	if (wfence) { wfence->Release(); wfence = nullptr; }
	if (rfence) { rfence->Release(); rfence = nullptr; }
	if (ctx) { ctx->Release(); ctx = nullptr; }
	if (dev) { dev->Release(); dev = nullptr; }
	if (wfence_nt) { CloseHandle((HANDLE)wfence_nt); wfence_nt = nullptr; }
	if (rfence_nt) { CloseHandle((HANDLE)rfence_nt); rfence_nt = nullptr; }
	sender_pid_open = 0;
	backend = BK_NONE;
}

// ---- per-backend slot import --------------------------------------------------------------

bool GpuCaptureReceiver::_open_slots_gl_ext() {
	bool swap_rb = false;
	GLenum ifmt = gl_format_for(hdr->dxgi_format, &swap_rb);
	if (!ifmt) return false;
	unsigned long long raw = (unsigned long long)hdr->width * hdr->height * bytes_per_pixel(hdr->dxgi_format);
	// The driver wants the D3D11 allocation size, which is not queryable here: try alignments.
	const unsigned long long sizes[] = { (raw + 0xFFFFF) & ~0xFFFFFull, raw, (raw + 0xFFFF) & ~0xFFFFull, (raw + 0x1FFFFF) & ~0x1FFFFFull, raw * 2 };
	GLint prev_bind = 0;
	glGetIntegerv(kGL_TEXTURE_BINDING_2D, &prev_bind);
	while (glGetError() != GL_NO_ERROR) {}
	bool ok = true;
	for (int i = 0; i < kSlots && ok; i++) {
		ok = false;
		for (unsigned long long bytes : sizes) {
			glx.createMem(1, &mem_obj[i]);
			GLint dedicated = GL_TRUE;
			glx.memParam(mem_obj[i], kGL_DEDICATED_MEMORY_OBJECT_EXT, &dedicated);
			glx.importMem(mem_obj[i], bytes, kGL_HANDLE_TYPE_D3D11_IMAGE_EXT, slot_nt[i]);
			GLenum e1 = glGetError();
			glGenTextures(1, &gl_tex[i]);
			glBindTexture(GL_TEXTURE_2D, gl_tex[i]);
			glx.texStorageMem2D(GL_TEXTURE_2D, 1, ifmt, hdr->width, hdr->height, mem_obj[i], 0);
			GLenum e2 = glGetError();
			if (e1 == GL_NO_ERROR && e2 == GL_NO_ERROR) { ok = true; break; }
			glDeleteTextures(1, &gl_tex[i]);
			gl_tex[i] = 0;
			glx.deleteMem(1, &mem_obj[i]);
			mem_obj[i] = 0;
		}
		if (!ok) break;
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, kGL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, kGL_CLAMP_TO_EDGE);
		if (swap_rb) {
			glTexParameteri(GL_TEXTURE_2D, kGL_TEXTURE_SWIZZLE_R, GL_BLUE);
			glTexParameteri(GL_TEXTURE_2D, kGL_TEXTURE_SWIZZLE_B, GL_RED);
		}
	}
	glBindTexture(GL_TEXTURE_2D, prev_bind);
	if (!ok) return false;
	RenderingServer *rs = RenderingServer::get_singleton();
	for (int i = 0; i < kSlots; i++) {
		slot_rid[i] = rs->texture_create_from_native_handle(RenderingServer::TEXTURE_TYPE_2D, Image::FORMAT_RGBA8,
				(uint64_t)gl_tex[i], hdr->width, hdr->height, 1, 1);
	}
	return true;
}

bool GpuCaptureReceiver::_open_slots_gl_wgl() {
	GLint prev_bind = 0;
	glGetIntegerv(kGL_TEXTURE_BINDING_2D, &prev_bind);
	bool ok = true;
	for (int i = 0; i < kSlots && ok; i++) {
		HRESULT hr = dev->OpenSharedResource1((HANDLE)slot_nt[i], __uuidof(ID3D11Texture2D), (void **)&tex[i]);
		if (FAILED(hr)) {
			status = vformat("error: OpenSharedResource1 slot %d hr=0x%08x", i, (int64_t)(uint32_t)hr);
			ok = false;
		}
	}
	// WGL_NV_DX_interop refuses NT-handle shared textures (0xC007006E), so register a local
	// texture instead and GPU-copy the current slot into it (the same work Spout does).
	ID3D11Texture2D *local = nullptr;
	if (ok) {
		D3D11_TEXTURE2D_DESC d;
		tex[0]->GetDesc(&d);
		d.MiscFlags = 0;
		d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		ok = SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &local));
	}
	if (ok) {
		glGenTextures(1, &gl_tex[0]);
		gl_obj[0] = wgl.reg(interop_dev, local, gl_tex[0], GL_TEXTURE_2D, kAccessReadOnly);
		if (!gl_obj[0]) {
			status = vformat("error: wglDXRegisterObjectNV failed (0x%08x)", (int64_t)(uint32_t)GetLastError());
			ok = false;
		}
	}
	glBindTexture(GL_TEXTURE_2D, prev_bind);
	if (!ok) {
		if (local) local->Release();
		return false;
	}
	staging = local; // reused field: the WGL-registered display texture
	slot_rid[0] = RenderingServer::get_singleton()->texture_create_from_native_handle(RenderingServer::TEXTURE_TYPE_2D,
			Image::FORMAT_RGBA8, (uint64_t)gl_tex[0], hdr->width, hdr->height, 1, 1);
	return true;
}

bool GpuCaptureReceiver::_open_slots_d3d12() {
	RenderingServer *rs = RenderingServer::get_singleton();
	RenderingDevice *rd = rs->get_rendering_device();
	auto *d12 = (ID3D12Device *)rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_LOGICAL_DEVICE, RID(), 0);
	RenderingDevice::DataFormat fmt = rd_format_for(hdr->dxgi_format);
	if (fmt == RenderingDevice::DATA_FORMAT_MAX) {
		status = vformat("error: unsupported DXGI format %d", (int64_t)hdr->dxgi_format);
		return false;
	}
	for (int i = 0; i < kSlots; i++) {
		HRESULT hr = d12->OpenSharedHandle((HANDLE)slot_nt[i], __uuidof(ID3D12Resource), (void **)&res12[i]);
		if (FAILED(hr)) {
			status = vformat("error: D3D12 OpenSharedHandle slot %d hr=0x%08x", i, (int64_t)(uint32_t)hr);
			return false;
		}
		rd_tex[i] = rd->texture_create_from_extension(RenderingDevice::TEXTURE_TYPE_2D, fmt, RenderingDevice::TEXTURE_SAMPLES_1,
				RenderingDevice::TEXTURE_USAGE_CAN_COPY_FROM_BIT, (uint64_t)res12[i], hdr->width, hdr->height, 1, 1);
		if (!rd_tex[i].is_valid()) {
			status = vformat("error: texture_create_from_extension (D3D12) slot %d failed", i);
			return false;
		}
	}
	Ref<RDTextureFormat> tf;
	tf.instantiate();
	tf->set_format(fmt);
	tf->set_width(hdr->width);
	tf->set_height(hdr->height);
	tf->set_usage_bits(RenderingDevice::TEXTURE_USAGE_SAMPLING_BIT | RenderingDevice::TEXTURE_USAGE_CAN_COPY_TO_BIT);
	Ref<RDTextureView> tv;
	tv.instantiate();
	rd_dst = rd->texture_create(tf, tv);
	if (!rd_dst.is_valid()) {
		status = "error: cannot create the D3D12 display texture";
		return false;
	}
	slot_rid[0] = rs->texture_rd_create(rd_dst);
	return true;
}

bool GpuCaptureReceiver::_open_slots_vk_import() {
	RenderingServer *rs = RenderingServer::get_singleton();
	RenderingDevice *rd = rs->get_rendering_device();
	VkFormat vf = vk_format_for(hdr->dxgi_format);
	RenderingDevice::DataFormat fmt = rd_format_for(hdr->dxgi_format);
	if (vf == VK_FORMAT_UNDEFINED) return false;
	VkPhysicalDeviceMemoryProperties mp;
	vk.memProps(vk.phys, &mp);
	for (int i = 0; i < kSlots; i++) {
		VkFormat view_formats[2] = { vf, vk_srgb_for(vf) };
		VkImageFormatListCreateInfo fl = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO };
		fl.viewFormatCount = view_formats[1] != VK_FORMAT_UNDEFINED ? 2 : 1;
		fl.pViewFormats = view_formats;
		VkExternalMemoryImageCreateInfo ext = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO };
		ext.pNext = &fl;
		ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
		VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
		ci.pNext = &ext;
		ci.flags = fl.viewFormatCount > 1 ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
		ci.imageType = VK_IMAGE_TYPE_2D;
		ci.format = vf;
		ci.extent = { hdr->width, hdr->height, 1 };
		ci.mipLevels = 1;
		ci.arrayLayers = 1;
		ci.samples = VK_SAMPLE_COUNT_1_BIT;
		ci.tiling = VK_IMAGE_TILING_OPTIMAL;
		// Match the D3D11 texture (shader resource + render target) so the driver picks the same layout.
		ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
		ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		VkImage img = VK_NULL_HANDLE;
		if (vk.createImage(vk.device, &ci, nullptr, &img) != VK_SUCCESS) return false;
		vk_image[i] = (uint64_t)img;
		VkMemoryRequirements req;
		vk.imageMemReq(vk.device, img, &req);
		uint32_t type_bits = req.memoryTypeBits;
		if (vk.win32HandleProps) {
			VkMemoryWin32HandlePropertiesKHR hp = { VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR };
			if (vk.win32HandleProps(vk.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT, (HANDLE)slot_nt[i], &hp) == VK_SUCCESS && hp.memoryTypeBits)
				type_bits &= hp.memoryTypeBits;
		}
		uint32_t type = UINT32_MAX;
		for (uint32_t t = 0; t < mp.memoryTypeCount; t++) {
			if ((type_bits & (1u << t)) && (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { type = t; break; }
		}
		if (type == UINT32_MAX) return false;
		VkMemoryDedicatedAllocateInfo ded = { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO };
		ded.image = img;
		VkImportMemoryWin32HandleInfoKHR imp = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR };
		imp.pNext = &ded;
		imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
		imp.handle = (HANDLE)slot_nt[i];
		VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
		ai.pNext = &imp;
		// The D3D11 allocation is larger than the image needs (1 MiB granularity on NVIDIA, as
		// in the GL path); importing with the smaller size maps the wrong memory.
		ai.allocationSize = (req.size + 0xFFFFF) & ~0xFFFFFull;
		if (i == 0) UtilityFunctions::print("[GpuCaptureReceiver] Vulkan import: image needs ", (int64_t)req.size, " bytes, align ", (int64_t)req.alignment,
				", importing ", (int64_t)ai.allocationSize, ", memory types 0x", String::num_int64(type_bits, 16), " -> ", type);
		ai.memoryTypeIndex = type;
		VkDeviceMemory mem = VK_NULL_HANDLE;
		if (vk.allocateMemory(vk.device, &ai, nullptr, &mem) != VK_SUCCESS) return false;
		vk_mem[i] = (uint64_t)mem;
		if (vk.bindImageMemory(vk.device, img, mem, 0) != VK_SUCCESS) return false;
	}
	// Godot-owned display texture; each new frame is GPU-copied into it by our own command
	// buffer (acquire from VK_QUEUE_FAMILY_EXTERNAL, copy, release) on Godot's queue.
	Ref<RDTextureFormat> tf;
	tf.instantiate();
	tf->set_format(fmt);
	tf->set_width(hdr->width);
	tf->set_height(hdr->height);
	tf->set_usage_bits(RenderingDevice::TEXTURE_USAGE_SAMPLING_BIT | RenderingDevice::TEXTURE_USAGE_CAN_COPY_TO_BIT |
			RenderingDevice::TEXTURE_USAGE_CAN_COPY_FROM_BIT | RenderingDevice::TEXTURE_USAGE_CAN_UPDATE_BIT);
	Ref<RDTextureView> tv;
	tv.instantiate();
	rd_dst = rd->texture_create(tf, tv);
	if (!rd_dst.is_valid()) return false;
	// Settle RD's layout tracking: after the first draw RD keeps the texture in
	// SHADER_READ_ONLY_OPTIMAL, which is the layout our copy returns it to.
	rd->texture_clear(rd_dst, Color(0, 0, 0, 1), 0, 1, 0, 1);
	slot_rid[0] = rs->texture_rd_create(rd_dst);
	vk_dst_image = rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_TEXTURE, rd_dst, 0);
	vk_queue = rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_COMMAND_QUEUE, RID(), 0);
	uint32_t family = (uint32_t)rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_QUEUE_FAMILY, RID(), 0);
	if (!vk_dst_image || !vk_queue) return false;
	if (!vk_pool) {
		VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
		pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		pci.queueFamilyIndex = family;
		VkCommandPool pool = VK_NULL_HANDLE;
		if (vk.createCommandPool(vk.device, &pci, nullptr, &pool) != VK_SUCCESS) return false;
		vk_pool = (uint64_t)pool;
		VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
		ai.commandPool = pool;
		ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		ai.commandBufferCount = kVkCmd;
		VkCommandBuffer cbs[kVkCmd];
		if (vk.allocateCommandBuffers(vk.device, &ai, cbs) != VK_SUCCESS) return false;
		for (int k = 0; k < kVkCmd; k++) {
			vk_cmd[k] = (uint64_t)cbs[k];
			VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
			fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
			VkFence f = VK_NULL_HANDLE;
			vk.createFence(vk.device, &fci, nullptr, &f);
			vk_fence[k] = (uint64_t)f;
		}
		vk_family = family;
	}
	return true;
}

bool GpuCaptureReceiver::_open_slots_vk_cpu() {
	RenderingServer *rs = RenderingServer::get_singleton();
	RenderingDevice *rd = rs->get_rendering_device();
	RenderingDevice::DataFormat fmt = rd_format_for(hdr->dxgi_format);
	if (fmt == RenderingDevice::DATA_FORMAT_MAX) return false;
	for (int i = 0; i < kSlots; i++) {
		if (FAILED(dev->OpenSharedResource1((HANDLE)slot_nt[i], __uuidof(ID3D11Texture2D), (void **)&tex[i]))) return false;
	}
	D3D11_TEXTURE2D_DESC d;
	tex[0]->GetDesc(&d);
	d.Usage = D3D11_USAGE_STAGING;
	d.BindFlags = 0;
	d.MiscFlags = 0;
	d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	if (FAILED(dev->CreateTexture2D(&d, nullptr, &staging))) return false;
	// One Godot texture; every new frame is uploaded into it.
	Ref<RDTextureFormat> tf;
	tf.instantiate();
	tf->set_format(fmt);
	tf->set_width(hdr->width);
	tf->set_height(hdr->height);
	tf->set_usage_bits(RenderingDevice::TEXTURE_USAGE_SAMPLING_BIT | RenderingDevice::TEXTURE_USAGE_CAN_UPDATE_BIT);
	Ref<RDTextureView> tv;
	tv.instantiate();
	rd_tex[0] = rd->texture_create(tf, tv);
	if (!rd_tex[0].is_valid()) return false;
	RID shared_rid = rs->texture_rd_create(rd_tex[0]);
	for (int i = 0; i < kSlots; i++) slot_rid[i] = (i == 0) ? shared_rid : RID();
	return true;
}

bool GpuCaptureReceiver::_open_generation() {
	long gen = hdr->generation;
	for (int i = 0; i < kSlots; i++) {
		slot_nt[i] = dup_from(hdr->sender_pid, hdr->slot_handle[i]);
		if (!slot_nt[i]) {
			status = vformat("error: cannot duplicate slot %d handle (%d)", i, (int64_t)GetLastError());
			_close_generation();
			return false;
		}
	}
	bool ok = false;
	switch (backend) {
		case BK_GL_EXT:
			ok = _open_slots_gl_ext();
			if (!ok) { // fall back to WGL interop for this sender
				_close_generation();
				allow_ext = false;
				if (!_open_connection()) return false;
				return _open_generation();
			}
			break;
		case BK_GL_WGL: ok = _open_slots_gl_wgl(); break;
		case BK_D3D12: ok = _open_slots_d3d12(); break;
		case BK_VK_IMPORT:
			ok = _open_slots_vk_import();
			if (!ok) {
				UtilityFunctions::print("[GpuCaptureReceiver] Vulkan image import refused by the driver (Godot does not enable VK_KHR_external_memory_win32); using the CPU copy fallback");
				_close_generation();
				backend = BK_VK_CPU;
				return _open_generation();
			}
			break;
		case BK_VK_CPU: ok = _open_slots_vk_cpu(); break;
		default: break;
	}
	if (!ok) {
		_close_generation();
		return false;
	}
	width = (int)hdr->width;
	height = (int)hdr->height;
	dxgi_format = (int)hdr->dxgi_format;
	generation = gen;
	UtilityFunctions::print("[GpuCaptureReceiver] ", kSlots, " slots ", width, "x", height, " fmt=", dxgi_format,
			" generation ", (int64_t)gen, " via ", get_path_name(), is_zero_copy() ? " (zero-copy)" : (is_gpu_only() ? " (GPU copy, no CPU)" : " (copies through RAM)"));
	return true;
}

void GpuCaptureReceiver::_close_generation() {
	if (wgl_locked && gl_obj[0]) wgl.unlock(interop_dev, 1, (HANDLE *)&gl_obj[0]);
	wgl_locked = false;
	if (hdr) { InterlockedExchange(&hdr->reader_mask, 0); InterlockedExchange(&hdr->reader_cpu_sync, 0); }
	held = prev_held = -1;
	RenderingServer *rs = RenderingServer::get_singleton();
	RenderingDevice *rd = rs->get_rendering_device();
	for (int i = 0; i < kSlots; i++) {
		if (slot_rid[i].is_valid()) {
			if (frame_rid == slot_rid[i]) frame_rid = RID();
			texture->_detach_base(slot_rid[i]);
			rs->free_rid(slot_rid[i]);
			slot_rid[i] = RID();
		}
		if (rd && rd_tex[i].is_valid()) { rd->free_rid(rd_tex[i]); rd_tex[i] = RID(); }
		if (gl_obj[i]) { wgl.unreg(interop_dev, gl_obj[i]); gl_obj[i] = nullptr; }
		if (gl_tex[i]) { glDeleteTextures(1, &gl_tex[i]); gl_tex[i] = 0; }
		if (mem_obj[i]) { glx.deleteMem(1, &mem_obj[i]); mem_obj[i] = 0; }
		if (tex[i]) { tex[i]->Release(); tex[i] = nullptr; }
		release_late(res12[i]);
		if (vk_image[i]) { vk.destroyImage(vk.device, (VkImage)vk_image[i], nullptr); vk_image[i] = 0; }
		if (vk_mem[i]) { vk.freeMemory(vk.device, (VkDeviceMemory)vk_mem[i], nullptr); vk_mem[i] = 0; }
		if (slot_nt[i]) { CloseHandle((HANDLE)slot_nt[i]); slot_nt[i] = nullptr; }
		last_used[i] = 0;
	}
	if (staging) { staging->Release(); staging = nullptr; }
	if (vk_pool) {
		VkFence fs[kVkCmd];
		for (int k = 0; k < kVkCmd; k++) fs[k] = (VkFence)vk_fence[k];
		vk.waitForFences(vk.device, kVkCmd, fs, VK_TRUE, 200000000ull);
	}
	if (rd && rd_dst.is_valid()) { rd->free_rid(rd_dst); rd_dst = RID(); }
	vk_dst_image = 0;
	vk_dst_ready = false;
	vk_dst_cleared = false;
	for (int i = 0; i < kSlots; i++) vk_slot_fence[i] = 0;
	generation = 0;
}

void GpuCaptureReceiver::_close_all() {
	_close_connection();
	if (hdr) { UnmapViewOfFile(hdr); hdr = nullptr; }
	if (map) { CloseHandle((HANDLE)map); map = nullptr; }
	connected = false;
}

// ---- per-frame ---------------------------------------------------------------------------

// Make `slot` the displayed frame. Returns false if it is not ready yet (try next frame).
bool GpuCaptureReceiver::_switch_to(int slot) {
	unsigned long long wv = (unsigned long long)hdr->slot_write_value[slot];
	auto release_held_gpu = [&](auto &&signal) {
		if (held < 0) return;
		unsigned long long rv = ++rvalue;
		signal(rv);
		hdr->slot_read_value[held] = (LONG64)rv;
		hdr->read_fence_next = (LONG64)rv;
	};
	switch (backend) {
		case BK_GL_EXT: {
			GLenum layout = kGL_LAYOUT_SHADER_READ_ONLY_EXT;
			glx.semParam(wsem, kGL_D3D12_FENCE_VALUE_EXT, &wv);
			glx.waitSem(wsem, 0, nullptr, 1, &gl_tex[slot], &layout);
			release_held_gpu([&](unsigned long long rv) {
				glx.semParam(rsem, kGL_D3D12_FENCE_VALUE_EXT, &rv);
				glx.signalSem(rsem, 0, nullptr, 1, &gl_tex[held], &layout);
			});
		} break;
		case BK_GL_WGL: {
			if (wgl_locked) wgl.unlock(interop_dev, 1, (HANDLE *)&gl_obj[0]);
			wgl_locked = false;
			ctx->Wait(wfence, wv);
			ctx->CopyResource(staging, tex[slot]);
			// The slot is free again as soon as the copy ran: release it with this frame.
			int prev = held;
			held = slot;
			release_held_gpu([&](unsigned long long rv) { ctx->Signal(rfence, rv); });
			held = prev;
			ctx->Flush();
			wgl_locked = wgl.lock(interop_dev, 1, (HANDLE *)&gl_obj[0]) != FALSE;
		} break;
		case BK_D3D12: {
			RenderingDevice *rd = RenderingServer::get_singleton()->get_rendering_device();
			auto *q = (ID3D12CommandQueue *)rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_COMMAND_QUEUE, RID(), 0);
			// Queue-level GPU wait: this frame's command lists run after the sender's copy.
			q->Wait(wfence12, wv);
			rd->texture_copy(rd_tex[slot], rd_dst, Vector3(), Vector3(), Vector3(width, height, 1), 0, 0, 0, 0);
			// The copy of `held` was in an earlier frame, already submitted to this queue.
			release_held_gpu([&](unsigned long long rv) { q->Signal(rfence12, rv); });
		} break;
		case BK_VK_IMPORT: {
			// The sender's copy into this slot already finished (complete_slot): no GPU wait needed.
			if (wfence->GetCompletedValue() < wv) return false;
			// Godot submits the clear of a new display texture with this frame, after our copy.
			if (!vk_dst_cleared) {
				vk_dst_cleared = true;
				return false;
			}
			int k = vk_next++ % kVkCmd;
			VkFence fence = (VkFence)vk_fence[k];
			if (vk.getFenceStatus(vk.device, fence) != VK_SUCCESS) vk.waitForFences(vk.device, 1, &fence, VK_TRUE, 50000000ull);
			vk.resetFences(vk.device, 1, &fence);
			VkCommandBuffer cb = (VkCommandBuffer)vk_cmd[k];
			vk.resetCommandBuffer(cb, 0);
			VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
			bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
			vk.beginCommandBuffer(cb, &bi);
			VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
			VkImageMemoryBarrier pre[2] = { { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER }, { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER } };
			// Acquire the target's slot from the external (D3D11) side.
			pre[0].srcAccessMask = 0;
			pre[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
			pre[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
			pre[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			pre[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
			pre[0].dstQueueFamilyIndex = vk_family;
			pre[0].image = (VkImage)vk_image[slot];
			pre[0].subresourceRange = range;
			// Display texture: shader-read -> transfer-dst (earlier frames sampling it come first).
			pre[1].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
			pre[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			pre[1].oldLayout = vk_dst_ready ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
			pre[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			pre[1].srcQueueFamilyIndex = pre[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			pre[1].image = (VkImage)vk_dst_image;
			pre[1].subresourceRange = range;
			vk.cmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, pre);
			VkImageCopy region = {};
			region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
			region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
			region.extent = { (uint32_t)width, (uint32_t)height, 1 };
			vk.cmdCopyImage(cb, (VkImage)vk_image[slot], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, (VkImage)vk_dst_image,
					VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
			VkImageMemoryBarrier post[2] = { { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER }, { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER } };
			post[0] = pre[0];
			post[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
			post[0].dstAccessMask = 0;
			post[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			post[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
			post[0].srcQueueFamilyIndex = vk_family;
			post[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL; // release back to the sender
			post[1] = pre[1];
			post[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			post[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
			post[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			post[1].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			vk.cmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 2, post);
			vk.endCommandBuffer(cb);
			VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
			si.commandBufferCount = 1;
			si.pCommandBuffers = &cb;
			// Submitted before this frame's Godot work on the same queue, so the frame sees the copy.
			if (vk.queueSubmit((VkQueue)vk_queue, 1, &si, fence) != VK_SUCCESS) return false;
			vk_dst_ready = true;
			vk_slot_fence[slot] = k + 1; // slot busy until this command buffer retires
		} break;
		case BK_VK_CPU: {
			if (wfence->GetCompletedValue() < wv) return false;
			ctx->CopyResource(staging, tex[slot]);
			D3D11_MAPPED_SUBRESOURCE m;
			if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) return false;
			int row = width * bytes_per_pixel(dxgi_format);
			PackedByteArray data;
			data.resize((int64_t)row * height);
			uint8_t *dst = data.ptrw();
			for (int y = 0; y < height; y++) memcpy(dst + (size_t)y * row, (uint8_t *)m.pData + (size_t)y * m.RowPitch, row);
			ctx->Unmap(staging, 0);
			RenderingServer::get_singleton()->get_rendering_device()->texture_update(rd_tex[0], 0, data);
		} break;
		default: return false;
	}
	return true;
}

void GpuCaptureReceiver::_render_update() {
	int64_t t0 = qpc();
	frame_counter++;
	_run_late_releases();
	bool switched = false;

	if (!_open_header()) {
		connected = false;
		if (!status.begins_with("error")) status = "waiting for sender '" + sender_name + "'";
		return;
	}
	long gen = hdr->generation;
	if (gen == 0) {
		if (generation != 0) _close_generation();
		connected = false;
		status = "sender has no textures (unhooked or between resizes)";
		return;
	}
	if (hdr->sender_pid != sender_pid_open || gen != generation) {
		// New textures can also mean a sender that was stopped and started again in the same
		// process, with new fences: always connect from scratch.
		if (!_open_connection() || !_open_generation()) { connected = false; return; }
	}

	bool cpu_synced = backend == BK_VK_IMPORT || backend == BK_VK_CPU;
	if (hdr->reader_cpu_sync != (LONG)cpu_synced) InterlockedExchange(&hdr->reader_cpu_sync, cpu_synced ? 1 : 0);
	// GPU-synced backends take the newest published frame (the GPU waits for its copy);
	// CPU-synced ones take the newest frame whose copy already finished.
	LONG latest = cpu_synced ? hdr->complete_slot : hdr->latest_slot;
	if (latest >= 0 && latest < kSlots && latest != held) {
		// Reserve, then make sure the sender did not claim it meanwhile (see sender copy()).
		LONG64 before = hdr->slot_write_value[latest];
		InterlockedOr(&hdr->reader_mask, 1 << latest);
		LONG64 after = InterlockedCompareExchange64(&hdr->slot_write_value[latest], 0, 0); // full-barrier read
		bool valid = before != 0 && before == after;
		if (valid && _switch_to(latest)) {
			prev_held = held;
			held = latest;
			bool single = backend != BK_GL_EXT; // one display texture
			frame_rid = slot_rid[single ? 0 : held];
			texture->_set_backing(frame_rid, width, height, false);
			frames_received++;
			if (backend == BK_VK_IMPORT && (frames_received == 30 || frames_received == 300) && getenv("GPUCAP_DEBUG_READBACK")) {
				PackedByteArray px = RenderingServer::get_singleton()->get_rendering_device()->texture_get_data(rd_dst, 0);
				int64_t sum = 0, nz = 0;
				for (int64_t k = 0; k < px.size(); k += 4097) { sum += px[k]; nz += px[k] != 0; }
				UtilityFunctions::print("[GpuCaptureReceiver] readback slot ", held, ": ", px.size(), " bytes, sampled sum ", sum, " nonzero ", nz);
			}
			sender_frame = hdr->frame;
			frame_age_usec = double(t0 - hdr->publish_qpc) * qpc_to_usec;
			avg_frame_age_usec = avg_frame_age_usec == 0.0 ? frame_age_usec : avg_frame_age_usec * 0.95 + frame_age_usec * 0.05;
			switched = true;
		} else {
			not_ready_skips++;
			if (not_ready_skips < 4 || (not_ready_skips % 500) == 0)
				UtilityFunctions::print("[GpuCaptureReceiver] slot ", (int)latest, " not ready: write value ", (int64_t)hdr->slot_write_value[latest],
						" completed ", wfence ? (int64_t)wfence->GetCompletedValue() : (int64_t)-1, " skips ", not_ready_skips);
		}
	}
	if (held >= 0) last_used[held] = frame_counter;

	// Which slots stay reserved.
	LONG mask = 0;
	if (backend == BK_VK_CPU) {
		// Data already uploaded: nothing to keep.
	} else if (backend == BK_D3D12) {
		if (held >= 0) mask |= 1 << held; // copied this frame; released by the read fence next switch
	} else if (backend == BK_VK_IMPORT) {
		for (int i = 0; i < kSlots; i++) {
			int k = vk_slot_fence[i] - 1;
			if (k < 0) continue;
			if (i == held || vk.getFenceStatus(vk.device, (VkFence)vk_fence[k]) != VK_SUCCESS) mask |= 1 << i;
			else { vk_slot_fence[i] = 0; hdr->slot_read_value[i] = 0; } // copy done: the sender may reuse it
		}
	} else {
		if (held >= 0) mask |= 1 << held;
		if (prev_held >= 0) mask |= 1 << prev_held;
	}
	InterlockedExchange(&hdr->reader_mask, mask);

	connected = held >= 0;
	status = connected ? "receiving (shared textures via " + get_path_name() + (is_zero_copy() ? ", zero-copy)" : (is_gpu_only() ? ", GPU-only copy)" : ", CPU copy fallback)"))
					   : "connected, waiting for first frame";

	double dt = double(qpc() - t0) * qpc_to_usec;
	last_update_usec = dt;
	avg_update_usec = avg_update_usec == 0.0 ? dt : avg_update_usec * 0.98 + dt * 0.02;
	if (switched) avg_switch_usec = avg_switch_usec == 0.0 ? dt : avg_switch_usec * 0.95 + dt * 0.05;
	else avg_idle_usec = avg_idle_usec == 0.0 ? dt : avg_idle_usec * 0.98 + dt * 0.02;
}
