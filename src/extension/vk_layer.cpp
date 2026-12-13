// A minimal Vulkan layer, hosted in this GDExtension DLL, that enables the external-memory
// and external-semaphore Win32 extensions on Godot's VkDevice. Stock Godot does not enable
// them, and without them a D3D11 texture cannot be imported as a VkImage (the import
// "succeeds" but reads as black).
//
// gpucap_vk_layer_register() runs when Godot loads the extension, which is before Godot creates
// its Vulkan instance: it writes a layer manifest next to the DLL path and points the Vulkan
// loader at it with VK_ADD_LAYER_PATH + VK_INSTANCE_LAYERS. Only vkCreateInstance and
// vkCreateDevice are intercepted; every other call goes straight to the driver, so the layer
// costs nothing per frame. Set GPU_CAPTURE_NO_VK_LAYER=1 to disable it.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#define GPUCAP_LAYER_NAME "VK_LAYER_GPUCAPTURE_external_memory"

namespace {

std::mutex g_mutex;
struct InstanceNext {
	PFN_vkGetInstanceProcAddr gipa;
	VkInstance instance;
};
std::unordered_map<void *, InstanceNext> g_instance_next; // dispatch key -> next GIPA + handle
std::unordered_map<void *, PFN_vkGetDeviceProcAddr> g_device_next; // dispatch key -> next GDPA
bool g_enabled_on_device = false;
char g_diag[512] = "layer not loaded by the Vulkan loader";
int g_negotiated = 0, g_instances = 0, g_devices = 0, g_added = 0;
void update_diag() {
	snprintf(g_diag, sizeof(g_diag), "negotiated %d, instances %d, devices %d, extensions added %d, external memory %s",
			g_negotiated, g_instances, g_devices, g_added, g_enabled_on_device ? "on" : "off");
}

inline void *key(const void *dispatchable) { return *(void **)dispatchable; }

// Physical devices share their instance's dispatch key.
InstanceNext next_of(const void *instance_or_phys) {
	std::lock_guard<std::mutex> l(g_mutex);
	auto it = g_instance_next.find(key(instance_or_phys));
	return it == g_instance_next.end() ? InstanceNext{ nullptr, VK_NULL_HANDLE } : it->second;
}

VKAPI_ATTR VkResult VKAPI_CALL xr_CreateInstance(const VkInstanceCreateInfo *ci, const VkAllocationCallbacks *alloc, VkInstance *out) {
	auto *li = (VkLayerInstanceCreateInfo *)ci->pNext;
	while (li && !(li->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && li->function == VK_LAYER_LINK_INFO))
		li = (VkLayerInstanceCreateInfo *)li->pNext;
	if (!li) return VK_ERROR_INITIALIZATION_FAILED;
	PFN_vkGetInstanceProcAddr gipa = li->u.pLayerInfo->pfnNextGetInstanceProcAddr;
	li->u.pLayerInfo = li->u.pLayerInfo->pNext;
	auto create = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
	VkResult r = create(ci, alloc, out);
	if (r == VK_SUCCESS) {
		std::lock_guard<std::mutex> l(g_mutex);
		g_instance_next[key(*out)] = { gipa, *out };
		g_instances++;
		update_diag();
	}
	return r;
}

VKAPI_ATTR VkResult VKAPI_CALL xr_CreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo *ci, const VkAllocationCallbacks *alloc, VkDevice *out) {
	auto *li = (VkLayerDeviceCreateInfo *)ci->pNext;
	while (li && !(li->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && li->function == VK_LAYER_LINK_INFO))
		li = (VkLayerDeviceCreateInfo *)li->pNext;
	if (!li) return VK_ERROR_INITIALIZATION_FAILED;
	PFN_vkGetInstanceProcAddr gipa = li->u.pLayerInfo->pfnNextGetInstanceProcAddr;
	PFN_vkGetDeviceProcAddr gdpa = li->u.pLayerInfo->pfnNextGetDeviceProcAddr;
	li->u.pLayerInfo = li->u.pLayerInfo->pNext;

	InstanceNext in = next_of(phys);
	auto enum_ext = in.gipa ? (PFN_vkEnumerateDeviceExtensionProperties)in.gipa(in.instance, "vkEnumerateDeviceExtensionProperties") : nullptr;

	std::vector<const char *> exts(ci->ppEnabledExtensionNames, ci->ppEnabledExtensionNames + ci->enabledExtensionCount);
	std::vector<VkExtensionProperties> avail;
	if (enum_ext) {
		uint32_t n = 0;
		enum_ext(phys, nullptr, &n, nullptr);
		avail.resize(n);
		enum_ext(phys, nullptr, &n, avail.data());
		avail.resize(n);
	}
	auto supported = [&](const char *name) {
		for (auto &e : avail)
			if (!strcmp(e.extensionName, name)) return true;
		return false;
	};
	auto enabled = [&](const char *name) {
		for (auto *e : exts)
			if (!strcmp(e, name)) return true;
		return false;
	};
	const char *wanted[] = { VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
		VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
		VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME, VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME };
	int added = 0;
	for (const char *w : wanted) {
		if (supported(w) && !enabled(w)) {
			exts.push_back(w);
			added++;
		}
	}
	VkDeviceCreateInfo mod = *ci;
	mod.enabledExtensionCount = (uint32_t)exts.size();
	mod.ppEnabledExtensionNames = exts.data();

	auto create = (PFN_vkCreateDevice)gipa(in.instance, "vkCreateDevice");
	VkResult r = create(phys, &mod, alloc, out);
	if (r != VK_SUCCESS && added) r = create(phys, ci, alloc, out); // never break Godot
	else if (r == VK_SUCCESS) g_enabled_on_device = supported(VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
	if (r == VK_SUCCESS) {
		std::lock_guard<std::mutex> l(g_mutex);
		g_device_next[key(*out)] = gdpa;
		g_devices++;
		g_added = added;
		update_diag();
	}
	return r;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL xr_GetDeviceProcAddr(VkDevice dev, const char *name);

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL xr_GetInstanceProcAddr(VkInstance inst, const char *name) {
	if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)xr_GetInstanceProcAddr;
	if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)xr_CreateInstance;
	if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)xr_CreateDevice;
	if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)xr_GetDeviceProcAddr;
	if (!inst) return nullptr;
	InstanceNext in = next_of(inst);
	return in.gipa ? in.gipa(inst, name) : nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL xr_GetDeviceProcAddr(VkDevice dev, const char *name) {
	if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)xr_GetDeviceProcAddr;
	PFN_vkGetDeviceProcAddr next = nullptr;
	{
		std::lock_guard<std::mutex> l(g_mutex);
		auto it = g_device_next.find(key(dev));
		if (it != g_device_next.end()) next = it->second;
	}
	return next ? next(dev, name) : nullptr;
}

std::wstring module_path() {
	HMODULE self = nullptr;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			(LPCWSTR)&module_path, &self);
	wchar_t buf[MAX_PATH * 2];
	DWORD n = GetModuleFileNameW(self, buf, MAX_PATH * 2);
	return std::wstring(buf, n);
}

std::string utf8(const std::wstring &w) {
	int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
	std::string s(n, '\0');
	WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
	return s;
}

} // namespace

extern "C" {

// Loader <-> layer negotiation (loader interface v2).
#pragma comment(linker, "/EXPORT:vkNegotiateLoaderLayerInterfaceVersion")
VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *p) {
	if (!p || p->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) return VK_ERROR_INITIALIZATION_FAILED;
	if (p->loaderLayerInterfaceVersion > 2) p->loaderLayerInterfaceVersion = 2;
	p->pfnGetInstanceProcAddr = xr_GetInstanceProcAddr;
	p->pfnGetDeviceProcAddr = xr_GetDeviceProcAddr;
	p->pfnGetPhysicalDeviceProcAddr = nullptr;
	g_negotiated++;
	update_diag();
	return VK_SUCCESS;
}

} // extern "C"

bool gpucap_vk_layer_active() { return g_enabled_on_device; }
const char *gpucap_vk_layer_diag() { return g_diag; }

// Called when Godot loads the extension (before the Vulkan instance exists).
void gpucap_vk_layer_register() {
	wchar_t flag[8];
	if (GetEnvironmentVariableW(L"GPU_CAPTURE_NO_VK_LAYER", flag, 8) && flag[0] == L'1') return;

	std::wstring dll = module_path();
	wchar_t tmp[MAX_PATH];
	GetTempPathW(MAX_PATH, tmp);
	std::wstring dir = std::wstring(tmp) + L"gpu_capture_vk_layer_" + std::to_wstring(GetCurrentProcessId());
	CreateDirectoryW(dir.c_str(), nullptr);
	std::wstring manifest = dir + L"\\gpu_capture_vk_layer.json";

	std::string path = utf8(dll);
	std::string esc;
	for (char c : path) {
		if (c == '\\') esc += "\\\\";
		else esc += c;
	}
	char json[4096];
	snprintf(json, sizeof(json),
			"{\n  \"file_format_version\": \"1.2.0\",\n  \"layer\": {\n"
			"    \"name\": \"" GPUCAP_LAYER_NAME "\",\n    \"type\": \"GLOBAL\",\n"
			"    \"library_path\": \"%s\",\n    \"api_version\": \"1.4.0\",\n"
			"    \"implementation_version\": \"1\",\n"
			"    \"description\": \"GPU Capture: enables external memory/semaphore Win32 on the app device\"\n  }\n}\n",
			esc.c_str());
	HANDLE f = CreateFileW(manifest.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
	if (f == INVALID_HANDLE_VALUE) return;
	DWORD written = 0;
	WriteFile(f, json, (DWORD)strlen(json), &written, nullptr);
	CloseHandle(f);

	auto append_env = [](const wchar_t *name, const std::wstring &value) {
		wchar_t cur[4096];
		DWORD n = GetEnvironmentVariableW(name, cur, 4096);
		std::wstring v = value;
		if (n > 0 && n < 4096) v = std::wstring(cur) + L";" + value;
		SetEnvironmentVariableW(name, v.c_str());
	};
	append_env(L"VK_ADD_LAYER_PATH", dir);
	append_env(L"VK_INSTANCE_LAYERS", L"" GPUCAP_LAYER_NAME);
}
