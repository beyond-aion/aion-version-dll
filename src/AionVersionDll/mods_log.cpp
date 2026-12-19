#include "mods_log.h"
#include "module_load.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <share.h>

wchar_t g_modsIniPath[MAX_PATH];

static FILE* s_log = nullptr;

void ModsLog(const char* format, ...) {
    if (!s_log) {
        return;
    }
    SYSTEMTIME t;
    GetLocalTime(&t);
    _lock_file(s_log); // the line whole, against other threads' lines
    fprintf(s_log, "%02d:%02d:%02d ", t.wHour, t.wMinute, t.wSecond);
    va_list args;
    va_start(args, format);
    vfprintf(s_log, format, args);
    va_end(args);
    fputc('\n', s_log);
    fflush(s_log);
    _unlock_file(s_log);
}

static void Apply(const Setting& setting, float value) {
    switch (setting.type) {
        case Setting::Bool: *(bool*)setting.target = value != 0; break;
        case Setting::Int: *(int*)setting.target = (int)value; break;
        case Setting::Float: *(float*)setting.target = value; break;
    }
}

void ReadSetting(const Setting& setting) {
    Apply(setting, setting.defaultValue);
    wchar_t text[64];
    GetPrivateProfileStringW(setting.section, setting.key, L"", text, _countof(text), g_modsIniPath);
    if (!*text) {
        return;
    }
    wchar_t* end;
    float value = setting.type == Setting::Float ? wcstof(text, &end) : (float)wcstol(text, &end, 10);
    while (*end == L' ' || *end == L'\t') {
        end++;
    }
    if (*end || end == text) {
        ModsLog("mods.ini: [%ls] %ls = %ls is not a number, using %g", setting.section, setting.key, text, setting.defaultValue);
        return;
    }
    if (setting.type == Setting::Bool && value != 0 && value != 1) {
        ModsLog("mods.ini: [%ls] %ls = %ls should be 0 or 1, using %g", setting.section, setting.key, text, setting.defaultValue);
        return;
    }
    if (setting.type != Setting::Bool && (value < setting.min || value > setting.max)) {
        float clamped = min(setting.max, max(setting.min, value));
        ModsLog("mods.ini: [%ls] %ls = %ls is outside %g..%g, using %g", setting.section, setting.key, text, setting.min, setting.max, clamped);
        value = clamped;
    }
    Apply(setting, value);
}

void OpenModsLog(HINSTANCE self) {
    wchar_t dir[MAX_PATH];
    GetModuleFileNameW(self, dir, MAX_PATH);
    wchar_t* slash = wcsrchr(dir, L'\\');
    if (slash) {
        *slash = 0;
    }
    // a path too long leaves no settings file and no log rather than the abort of swprintf_s
    if (_snwprintf_s(g_modsIniPath, _TRUNCATE, L"%s\\mods.ini", dir) < 0) {
        g_modsIniPath[0] = 0;
    }
    bool enabled;
    ReadSetting({ L"Logging", L"Enabled", Setting::Bool, &enabled, 0 });
    if (enabled) {
        bool perProcess;
        ReadSetting({ L"Logging", L"PerProcess", Setting::Bool, &perProcess, 0 });
        wchar_t logPath[MAX_PATH];
        int length;
        if (perProcess) {
            // clients in different wine prefixes run under different wineservers, which do not see each other's sharing modes: both would write
            // version.log and the next start would overwrite a crash. Prefixes reuse process ids too, hence the start time
            length = _snwprintf_s(logPath, _TRUNCATE, L"%s\\version_%lu_%llu.log", dir, GetCurrentProcessId(), GetTickCount64());
        } else {
            length = _snwprintf_s(logPath, _TRUNCATE, L"%s\\version.log", dir);
        }
        s_log = length >= 0 ? _wfsopen(logPath, L"w", _SH_DENYWR) : nullptr;
        if (!s_log && length >= 0) {
            // another client from the same folder still holds the log
            length = _snwprintf_s(logPath, _TRUNCATE, L"%s\\version_%lu.log", dir, GetCurrentProcessId());
            s_log = length >= 0 ? _wfsopen(logPath, L"w", _SH_DENYWR) : nullptr;
        }
    }
    g_moduleLog = ModsLog;
    if (GetFileAttributesW(g_modsIniPath) == INVALID_FILE_ATTRIBUTES) {
        ModsLog("mods.ini: file not found, using the defaults");
    }
}
