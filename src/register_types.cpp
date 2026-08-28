#include "register_types.h"

#include "platform/network_backend.h"
#include "wifi_manager.h"

#include <godot_cpp/godot.hpp>

using namespace godot;

void initialize_wifigd_module(ModuleInitializationLevel p_level) {
	if (p_level != MODULE_INITIALIZATION_LEVEL_SCENE) {
		return;
	}
	wifigd::capture_godot_main_thread();
	GDREGISTER_CLASS(WifiManager);
}

void uninitialize_wifigd_module(ModuleInitializationLevel p_level) {
	if (p_level != MODULE_INITIALIZATION_LEVEL_SCENE) {
		return;
	}
}

extern "C" {
GDExtensionBool GDE_EXPORT wifigd_library_init(
		GDExtensionInterfaceGetProcAddress p_get_proc_address,
		const GDExtensionClassLibraryPtr p_library,
		GDExtensionInitialization *r_initialization) {
	GDExtensionBinding::InitObject init_obj(p_get_proc_address, p_library, r_initialization);
	init_obj.register_initializer(initialize_wifigd_module);
	init_obj.register_terminator(uninitialize_wifigd_module);
	init_obj.set_minimum_library_initialization_level(MODULE_INITIALIZATION_LEVEL_SCENE);
	return init_obj.init();
}
}