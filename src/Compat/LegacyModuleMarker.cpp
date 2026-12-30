// Legacy module-name compatibility marker for Commonwealth Shaders.
// Loaded by CommonwealthShaders.dll from F4SE/Plugins/CommonwealthShaders/FO4CommunityShaders.dll
// so third-party F4SE plugins probing GetModuleHandleW(L"FO4CommunityShaders.dll") (such as
// TrueThroughScope and FakeThroughScope) activate their Community Shaders compatibility paths.
// Exports no F4SE entrypoints and lives outside F4SE/Plugins/, so F4SE never attempts to load it.

#include <Windows.h>

BOOL APIENTRY DllMain(HMODULE a_module, DWORD a_reason, LPVOID)
{
	if (a_reason == DLL_PROCESS_ATTACH) {
		::DisableThreadLibraryCalls(a_module);
	}
	return TRUE;
}
