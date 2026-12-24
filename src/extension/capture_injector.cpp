#include "capture_injector.h"

#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>

#include "gpu_capture_protocol.h"

using namespace godot;

std::string GpuCaptureInjector::last_error_utf8;

namespace {

using gpucap::HookConfig;

String win_error(const char *what) {
	DWORD e = GetLastError();
	wchar_t buf[512] = {};
	FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0, buf, 511, nullptr);
	return String(what) + " failed (" + String::num_int64(e) + "): " + String(buf).strip_edges();
}

std::wstring to_w(const String &s) {
	Char16String u = s.utf16();
	return std::wstring((const wchar_t *)u.get_data());
}

String file_name_of(const String &path) {
	return path.replace("\\", "/").get_file();
}

// Base address of a module in another process, or nullptr.
HMODULE remote_module(DWORD pid, const String &module_name, std::wstring *path = nullptr) {
	// The snapshot fails while the target is loading or unloading modules (ERROR_BAD_LENGTH,
	// ERROR_PARTIAL_COPY), which is common just after it started: try again for a moment.
	HANDLE snap = INVALID_HANDLE_VALUE;
	for (int tries = 0; tries < 10; tries++) {
		snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
		if (snap != INVALID_HANDLE_VALUE) break;
		DWORD e = GetLastError();
		if (e != ERROR_BAD_LENGTH && e != ERROR_PARTIAL_COPY) break;
		Sleep(5);
	}
	if (snap == INVALID_HANDLE_VALUE) return nullptr;
	MODULEENTRY32W me = { sizeof(me) };
	HMODULE found = nullptr;
	std::wstring want = to_w(module_name);
	for (BOOL ok = Module32FirstW(snap, &me); ok; ok = Module32NextW(snap, &me)) {
		if (_wcsicmp(me.szModule, want.c_str()) == 0) {
			found = me.hModule;
			if (path) *path = me.szExePath;
			break;
		}
	}
	CloseHandle(snap);
	return found;
}

// Run fn(arg) in the target and return the thread's exit code (or ~0u on failure).
DWORD run_remote(HANDLE proc, LPTHREAD_START_ROUTINE fn, LPVOID arg, DWORD timeout_ms, String &err) {
	HANDLE th = CreateRemoteThread(proc, nullptr, 0, fn, arg, 0, nullptr);
	if (!th) {
		err = win_error("CreateRemoteThread");
		return ~0u;
	}
	DWORD w = WaitForSingleObject(th, timeout_ms);
	DWORD code = ~0u;
	if (w == WAIT_OBJECT_0) {
		GetExitCodeThread(th, &code);
	} else {
		err = "remote thread did not finish in time";
	}
	CloseHandle(th);
	return code;
}

// Address of an export of a DLL that is loaded in another process, or nullptr. The offset comes
// from the very file that process loaded, which can be another copy than ours.
LPTHREAD_START_ROUTINE remote_export(HMODULE remote_base, const std::wstring &path, const char *name) {
	HMODULE local = LoadLibraryExW(path.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
	if (!local) return nullptr;
	FARPROC fn = GetProcAddress(local, name);
	uintptr_t rva = fn ? (uintptr_t)fn - (uintptr_t)local : 0;
	FreeLibrary(local);
	return rva ? (LPTHREAD_START_ROUTINE)((uintptr_t)remote_base + rva) : nullptr;
}

} // namespace

void GpuCaptureInjector::_bind_methods() {
	ClassDB::bind_static_method("GpuCaptureInjector", D_METHOD("find_process", "exe_name"), &GpuCaptureInjector::find_process);
	ClassDB::bind_static_method("GpuCaptureInjector", D_METHOD("find_process_by_window", "title_contains"), &GpuCaptureInjector::find_process_by_window);
	ClassDB::bind_static_method("GpuCaptureInjector", D_METHOD("get_process_name", "pid"), &GpuCaptureInjector::get_process_name);
	ClassDB::bind_static_method("GpuCaptureInjector", D_METHOD("get_process_age", "pid"), &GpuCaptureInjector::get_process_age);
	ClassDB::bind_static_method("GpuCaptureInjector", D_METHOD("is_module_loaded", "pid", "module_name"), &GpuCaptureInjector::is_module_loaded);
	ClassDB::bind_static_method("GpuCaptureInjector", D_METHOD("inject", "pid", "dll_path", "sender_name", "log_path", "transport", "fps_limit"), &GpuCaptureInjector::inject, DEFVAL(2), DEFVAL(0));
	ClassDB::bind_static_method("GpuCaptureInjector", D_METHOD("eject", "pid", "dll_path"), &GpuCaptureInjector::eject);
	ClassDB::bind_static_method("GpuCaptureInjector", D_METHOD("get_last_error"), &GpuCaptureInjector::get_last_error);
}

int64_t GpuCaptureInjector::find_process(const String &p_exe_name) {
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snap == INVALID_HANDLE_VALUE) return 0;
	PROCESSENTRY32W pe = { sizeof(pe) };
	std::wstring want = to_w(p_exe_name);
	int64_t pid = 0;
	for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
		if (_wcsicmp(pe.szExeFile, want.c_str()) == 0) {
			pid = pe.th32ProcessID;
			break;
		}
	}
	CloseHandle(snap);
	return pid;
}

namespace {
struct WindowSearch {
	std::wstring want;
	DWORD pid = 0;
};
BOOL CALLBACK match_window(HWND hwnd, LPARAM lp) {
	auto *ws = (WindowSearch *)lp;
	if (!IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER)) return TRUE;
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	if (pid == GetCurrentProcessId()) return TRUE;
	// InternalGetWindowText never sends WM_GETTEXT, so a hung window cannot block us.
	wchar_t title[512];
	int n = InternalGetWindowText(hwnd, title, 512);
	if (n <= 0) return TRUE;
	std::wstring t(title, n);
	std::wstring a = t, b = ws->want;
	for (auto &c : a) c = towlower(c);
	for (auto &c : b) c = towlower(c);
	if (a.find(b) == std::wstring::npos) return TRUE;
	ws->pid = pid;
	return FALSE;
}
} // namespace

int64_t GpuCaptureInjector::find_process_by_window(const String &p_title_contains) {
	if (p_title_contains.is_empty()) return 0;
	WindowSearch ws;
	ws.want = to_w(p_title_contains);
	EnumWindows(match_window, (LPARAM)&ws);
	return ws.pid;
}

String GpuCaptureInjector::get_process_name(int64_t p_pid) {
	HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)p_pid);
	if (!proc) return String();
	wchar_t path[MAX_PATH];
	DWORD n = MAX_PATH;
	String name;
	if (QueryFullProcessImageNameW(proc, 0, path, &n)) name = String((const char16_t *)path).replace("\\", "/").get_file();
	CloseHandle(proc);
	return name;
}

double GpuCaptureInjector::get_process_age(int64_t p_pid) {
	HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)p_pid);
	if (!proc) return -1.0;
	FILETIME c, e, k, u, now;
	double age = -1.0;
	DWORD code = STILL_ACTIVE;
	// An ended process can still be opened while someone holds a handle to it.
	if (GetExitCodeProcess(proc, &code) && code == STILL_ACTIVE && GetProcessTimes(proc, &c, &e, &k, &u)) {
		GetSystemTimeAsFileTime(&now);
		ULARGE_INTEGER a{ { c.dwLowDateTime, c.dwHighDateTime } }, b{ { now.dwLowDateTime, now.dwHighDateTime } };
		age = double(b.QuadPart - a.QuadPart) / 1e7;
	}
	CloseHandle(proc);
	return age;
}

bool GpuCaptureInjector::is_module_loaded(int64_t p_pid, const String &p_module_name) {
	return remote_module((DWORD)p_pid, p_module_name) != nullptr;
}

bool GpuCaptureInjector::inject(int64_t p_pid, const String &p_dll_path, const String &p_sender_name, const String &p_log_path, int p_transport, int p_fps_limit) {
	set_error("");
	DWORD pid = (DWORD)p_pid;
	std::wstring dll = to_w(p_dll_path.replace("/", "\\"));
	if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) {
		set_error("DLL not found: " + p_dll_path);
		return false;
	}
	std::wstring loaded_path;
	HMODULE loaded = remote_module(pid, file_name_of(p_dll_path), &loaded_path);
	LPTHREAD_START_ROUTINE resume = nullptr;
	if (loaded) {
		resume = remote_export(loaded, loaded_path, "gpu_capture_hook_resume");
		if (!resume) {
			// Loaded by version 1.1.1 or older, which cannot be woken up.
			set_error("already loaded");
			return true;
		}
	}

	HANDLE proc = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
					PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, pid);
	if (!proc) {
		set_error(win_error("OpenProcess"));
		return false;
	}
	BOOL wow = FALSE;
	IsWow64Process(proc, &wow);
	if (wow) {
		CloseHandle(proc);
		set_error("target is a 32-bit process; gpu_capture_hook.dll is 64-bit");
		return false;
	}

	// Config the DLL reads while it loads or wakes up. Kept alive until then.
	char map_name[64];
	sprintf_s(map_name, "Local\\gpu_capture_cfg_%lu", pid);
	HANDLE map = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(HookConfig), map_name);
	if (map) {
		HookConfig *cfg = (HookConfig *)MapViewOfFile(map, FILE_MAP_WRITE, 0, 0, sizeof(HookConfig));
		if (cfg) {
			ZeroMemory(cfg, sizeof(*cfg));
			cfg->magic = gpucap::kHookConfigMagic;
			strncpy_s(cfg->sender_name, p_sender_name.utf8().get_data(), _TRUNCATE);
			strncpy_s(cfg->log_path, p_log_path.replace("/", "\\").utf8().get_data(), _TRUNCATE);
			cfg->transport = (unsigned)p_transport;
			cfg->fps_limit = (unsigned)(p_fps_limit > 0 ? p_fps_limit : 0);
			UnmapViewOfFile(cfg);
		}
	}

	if (resume) {
		String err;
		DWORD code = run_remote(proc, resume, nullptr, 10000, err);
		if (code == 2) set_error("already loaded");
		else if (code != 1) set_error("waking up the hook failed" + (err.is_empty() ? String() : ": " + err));
		if (map) CloseHandle(map);
		CloseHandle(proc);
		return code == 1 || code == 2;
	}

	size_t bytes = (dll.size() + 1) * sizeof(wchar_t);
	void *remote_str = VirtualAllocEx(proc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	bool ok = false;
	if (!remote_str) {
		set_error(win_error("VirtualAllocEx"));
	} else if (!WriteProcessMemory(proc, remote_str, dll.c_str(), bytes, nullptr)) {
		set_error(win_error("WriteProcessMemory"));
	} else {
		// kernel32 is mapped at the same address in every process of a boot session.
		auto load = (LPTHREAD_START_ROUTINE)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
		String err;
		DWORD code = run_remote(proc, load, remote_str, 15000, err);
		if (code == ~0u) {
			set_error(err);
		} else if (code == 0) {
			set_error("LoadLibraryW returned NULL in the target (missing dependency or blocked)");
		} else {
			// LoadLibraryW returned a module handle, so the hook is loaded. Listing the target's modules
			// here as a second check can fail while it is still starting up.
			ok = true;
		}
	}
	if (remote_str) VirtualFreeEx(proc, remote_str, 0, MEM_RELEASE);
	if (map) CloseHandle(map);
	CloseHandle(proc);
	return ok;
}

bool GpuCaptureInjector::eject(int64_t p_pid, const String &p_dll_path) {
	set_error("");
	DWORD pid = (DWORD)p_pid;
	std::wstring loaded_path;
	HMODULE loaded = remote_module(pid, file_name_of(p_dll_path), &loaded_path);
	if (!loaded) {
		set_error("not loaded");
		return true;
	}
	LPTHREAD_START_ROUTINE shutdown = remote_export(loaded, loaded_path, "gpu_capture_hook_shutdown");
	if (!shutdown) {
		set_error("gpu_capture_hook_shutdown export not found");
		return false;
	}
	HANDLE proc = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
					PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, pid);
	if (!proc) {
		set_error(win_error("OpenProcess"));
		return false;
	}
	// The DLL stays loaded on purpose: another hook in the target may still call into it.
	String err;
	bool ok = run_remote(proc, shutdown, nullptr, 10000, err) == 1;
	if (!ok) set_error("the hook did not stop" + (err.is_empty() ? String() : ": " + err));
	CloseHandle(proc);
	return ok;
}
