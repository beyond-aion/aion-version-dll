#ifndef AION_MODS_LOG
#define AION_MODS_LOG
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

/// mods.ini next to version.dll.
extern wchar_t g_modsIniPath[MAX_PATH];

/// Opens version.log next to version.dll when [Logging] Enabled is on, for the fixes and the mods alike, and points the module
/// watch's log at it. Comes first in the patch, so that whatever installs after it can log, in whatever order.
void OpenModsLog(HINSTANCE self);

/// A line of version.log, printf style. The format is checked against the arguments: by clang through the attribute, by MSVC's
/// /analyze through the SAL annotation.
#ifdef __clang__
__attribute__((format(printf, 1, 2)))
#endif
void ModsLog(_Printf_format_string_ const char* format, ...);

/// One value of mods.ini.
struct Setting {
    const wchar_t* section;
    const wchar_t* key;
    enum { Bool, Int, Float } type;
    void* target;
    float defaultValue;
    float min;
    float max;
};

/// Reads one value, reporting values that are not a number, not 0/1 for switches, or out of range.
void ReadSetting(const Setting& setting);

#endif
