#pragma once

#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/variant/string.hpp>

#include <string>

namespace godot {

// Loads gpu_capture_hook.dll into a running application at runtime (CreateRemoteThread + LoadLibraryW)
// and puts it to sleep again, so the application's own files never need to change.
// Windows x64 only; the target must be a 64-bit process of the same user.
class GpuCaptureInjector : public RefCounted {
	GDCLASS(GpuCaptureInjector, RefCounted)

	// Plain std::string: a static godot::String would be constructed before godot-cpp is initialised.
	static std::string last_error_utf8;
	static void set_error(const String &e) { last_error_utf8 = e.utf8().get_data(); }

protected:
	static void _bind_methods();

public:
	// First process whose executable name matches (case-insensitive), or 0.
	static int64_t find_process(const String &p_exe_name);
	// Seconds since the process started, or -1.
	// Process owning the first visible top-level window whose title contains the text
	// (case-insensitive), or 0.
	static int64_t find_process_by_window(const String &p_title_contains);
	// Executable file name of a process, or "".
	static String get_process_name(int64_t p_pid);
	static double get_process_age(int64_t p_pid);
	// True if a module with this file name (e.g. "gpu_capture_hook.dll") is loaded in the process.
	static bool is_module_loaded(int64_t p_pid, const String &p_module_name);
	// Inject p_dll_path into p_pid; gpu_capture_hook.dll reads p_sender_name / p_log_path from
	// shared memory while it loads. Wakes up a sleeping hook. Returns true on success, with
	// get_last_error "already loaded" if the hook was still sending and kept its old settings.
	// p_transport: 1 = Spout, 2 = GPU Capture shared textures (default), 3 = both.
	// p_fps_limit: cap the target's frame rate while hooked (0 = leave it alone).
	static bool inject(int64_t p_pid, const String &p_dll_path, const String &p_sender_name, const String &p_log_path, int p_transport = 2, int p_fps_limit = 0);
	// Stop the hook and release everything it holds. The DLL itself stays in the target, asleep,
	// until the target exits; inject() wakes it up again with new settings.
	static bool eject(int64_t p_pid, const String &p_dll_path);
	static String get_last_error() { return String::utf8(last_error_utf8.c_str()); }
};

} // namespace godot
