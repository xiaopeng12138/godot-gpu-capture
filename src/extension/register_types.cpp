#include <gdextension_interface.h>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/core/defs.hpp>
#include <godot_cpp/godot.hpp>

#include "spout_receiver.h"
#include "capture_injector.h"
#include "capture_receiver.h"

using namespace godot;

void gpucap_vk_layer_register(); // vk_layer.cpp

static void initialize_module(ModuleInitializationLevel p_level) {
	if (p_level != MODULE_INITIALIZATION_LEVEL_SCENE) return;
	GDREGISTER_CLASS(GpuCaptureTexture);
	GDREGISTER_CLASS(SpoutReceiver);
	GDREGISTER_CLASS(GpuCaptureInjector);
	GDREGISTER_CLASS(GpuCaptureReceiver);
}

static void uninitialize_module(ModuleInitializationLevel p_level) {}

extern "C" {
GDExtensionBool GDE_EXPORT gpu_capture_init(GDExtensionInterfaceGetProcAddress p_get_proc_address,
		const GDExtensionClassLibraryPtr p_library, GDExtensionInitialization *r_initialization) {
	// Before Godot creates its Vulkan instance: let GpuCaptureReceiver import D3D11 textures.
	gpucap_vk_layer_register();
	GDExtensionBinding::InitObject init_obj(p_get_proc_address, p_library, r_initialization);
	init_obj.register_initializer(initialize_module);
	init_obj.register_terminator(uninitialize_module);
	init_obj.set_minimum_library_initialization_level(MODULE_INITIALIZATION_LEVEL_SCENE);
	return init_obj.init();
}
}
