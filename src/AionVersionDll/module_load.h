#ifndef AION_MODULE_LOAD
#define AION_MODULE_LOAD
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// the modules in the order the client loads them; Game.dll last, whose mods end with the final summary
inline constexpr const wchar_t* DUMP_MODULES[] = { L"CrySystem.dll", L"CryFont.dll", L"XRenderD3D9.dll", L"CryMovie.dll", L"CrySoundSystem.dll",
    L"CryAnimation.dll", L"Cry3DEngine.dll", L"CryPhysics.dll", L"Game.dll" };

typedef void (*Log_t)(const char* format, ...);

/// Where the module watch and the fixes using it report, nullptr for nowhere. The fixes point it at version.log.
extern Log_t g_moduleLog;

#define MODULE_LOG(...) (g_moduleLog ? g_moduleLog(__VA_ARGS__) : (void)0)

/// Calls install with a DLL of the given name when the loader loads it: once its entry point has returned, as some clients pack
/// their DLLs and unpack them there, or before the entry point runs. The calls for one DLL run in the order they
/// were added, those before the entry point first.
void OnModuleLoad(const wchar_t* name, void (*install)(HMODULE module), bool afterEntryPoint);

/// Makes the calls for a DLL of the given name with the given image, those before the entry point first, as the loader would; for a dry
/// run, in which OnModuleLoad only keeps them.
void RunModuleWatches(const wchar_t* name, HMODULE module);

/// Whether a call waits for a DLL of the given name.
bool IsModuleWatched(const wchar_t* name);

/// The size of the module's image in memory.
size_t ModuleImageSize(HMODULE module);

#endif
