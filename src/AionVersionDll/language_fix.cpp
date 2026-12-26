#include <windows.h>
#include <string>
#include <vector>
#include "code_patch.h"
#include "module_load.h"
#include "mods.h"
#include "mods_log.h"

// The client takes its language from a list of those its country code allows (cc 1: ENU, DEU, FRA; 7: RUS; ...), whatever -lang: asks
// for, and then stops with "This program is unavailable in your country" unless L10N/<language>/cc.ini has the code of cc.ini in the root
// (or of -cc:, which aion.bin stores in the registry). aion.bin, CrySystem, CryFont, CryMovie, CrySoundSystem, XRenderD3D9 and
// Game.dll each have their own copy of that code. Any language with any code: in each of them the comparisons that lead to the
// message are taken out (4.6 has two, the second for its L10N/<cc>_<language> folders), and a -lang: whose folder or .pak is in
// L10N goes into the language the module keeps once chosen, which it then takes as it is, without the list.

namespace {

const size_t LANGUAGE_SIZE = 32;

struct Places {
    std::vector<CodePatch> checks;
    CodePatch language;
};

/// The jumps to the message after a comparison of two registers: cmp r32, r32 and jnz short or near to the block that shows it.
void FindChecks(HMODULE module, Places& places) {
    static const char MESSAGE[] = "This program is unavailable in your country";
    BYTE* text = FindBytes(module, MESSAGE, sizeof(MESSAGE));
    std::vector<BYTE*> leas = text ? FindAllLeasTo(module, text) : std::vector<BYTE*>();
    static const BYTE NOP2[] = { 0x66, 0x90 };
    static const BYTE NOP6[] = { 0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00 };
    for (BYTE* lea : leas) {
        // the block starts with the lea of its title, just before
        BYTE* block = nullptr;
        for (BYTE* at = lea - 16; at < lea; at++) {
            if (at[0] == 0x4C && at[1] == 0x8D && at[2] == 0x05) {
                block = at;
            }
        }
        if (!block || !InModule(module, lea - 0x300, 0x300)) {
            continue;
        }
        for (BYTE* at = lea - 0x300; at < block; at++) {
            bool compare = at[-2] == 0x3B && at[-1] >= 0xC0;
            if (compare && at[0] == 0x75 && at + 2 + (INT8)at[1] == block) {
                places.checks.push_back(PlanPatch(at, NOP2, sizeof(NOP2)));
            } else if (compare && at[0] == 0x0F && at[1] == 0x85 && at + 6 + *(INT32*)(at + 2) == block) {
                places.checks.push_back(PlanPatch(at, NOP6, sizeof(NOP6)));
            }
        }
    }
    ReportSearch(places.checks.empty() ? 0 : 1);
}

/// The language chosen once: the choice tests it first (cmp byte ptr [language], 0) and then tries L10N/<language>/*.*.
void FindLanguage(HMODULE module, Places& places) {
    static const char FOLDER[] = "L10N/%s/*.*";
    BYTE* text = FindBytes(module, FOLDER, sizeof(FOLDER));
    BYTE* found = nullptr;
    size_t count = 0;
    for (BYTE* lea : text ? FindAllLeasTo(module, text) : std::vector<BYTE*>()) {
        if (!InModule(module, lea - 0x300, 0x300)) {
            continue;
        }
        for (BYTE* at = lea - 0x300; at < lea; at++) {
            if (at[0] == 0x80 && at[1] == 0x3D && at[6] == 0) {
                BYTE* compared = ResolveRip(at + 2, at + 7);
                if (InModule(module, compared, LANGUAGE_SIZE) && compared != found) {
                    found = compared;
                    count++;
                }
            }
        }
    }
    ReportSearch(count);
    if (count == 1) {
        places.language = ExpectBytes(found, LANGUAGE_SIZE);
    }
}

Places LocatePlaces(HMODULE module) {
    Places places;
    FindChecks(module, places);
    FindLanguage(module, places);
    return places;
}

static bool IsLetter(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static bool EndsArgument(char c) {
    return c == 0 || c == ' ' || c == '\t' || c == '"';
}

/// The language of the last -lang: in capitals, if its folder or .pak is in L10N; empty otherwise. Only an argument that starts with
/// -lang: counts, not one with it inside another argument, and only when letters alone follow, which the folder names of L10N are.
void RequestedLanguage(char (&language)[LANGUAGE_SIZE]) {
    language[0] = 0;
    const char* arg = GetCommandLineA();
    for (const char* at = arg; (at = strchr(at, '-')) != nullptr; at++) {
        bool starts = at == arg || at[-1] == ' ' || at[-1] == '\t' || at[-1] == '"';
        if (!starts || _strnicmp(at, "-lang:", 6) != 0) {
            continue;
        }
        char value[LANGUAGE_SIZE];
        size_t n = 0;
        const char* c = at + 6;
        for (; n + 1 < LANGUAGE_SIZE && IsLetter(*c); c++) {
            value[n++] = (char)(*c & ~0x20);
        }
        value[n] = 0;
        if (n && EndsArgument(*c)) {
            memcpy(language, value, n + 1);
        }
    }
    if (!language[0]) {
        return;
    }
    // the root of the client, above the folder of aion.bin: at the start the current folder is still bin64. Wide, so that letters outside
    // the code page of the system in the path do not turn into question marks
    std::wstring root(MAX_PATH, L'\0');
    DWORD length;
    while ((length = GetModuleFileNameW(nullptr, root.data(), (DWORD)root.size())) == root.size() && root.size() < 32768) {
        root.resize(root.size() * 2);
    }
    root.resize(length < root.size() ? length : 0);
    for (int up = 0; up < 2; up++) {
        root.resize(min(root.size(), root.find_last_of(L'\\')));
    }
    std::wstring path = root + L"\\L10N\\" + std::wstring(language, language + strlen(language));
    DWORD folder = GetFileAttributesW(path.c_str());
    path += L".pak";
    if ((folder == INVALID_FILE_ATTRIBUTES || !(folder & FILE_ATTRIBUTE_DIRECTORY)) && GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        MODULE_LOG("language fix: -lang:%s has no L10N\\%s or L10N\\%s.pak, the client chooses", language, language, language);
        language[0] = 0;
    }
}

void ApplyPlaces(const Places& places) {
    for (const CodePatch& check : places.checks) {
        ApplyPatch(check);
    }
    char language[LANGUAGE_SIZE];
    RequestedLanguage(language);
    if (places.language && language[0]) {
        BYTE value[LANGUAGE_SIZE] = {};
        memcpy(value, language, strlen(language));
        if (ApplyPatch(places.language, value)) {
            MODULE_LOG("language fix: %s, whatever the country code", language);
        }
    }
}

void InstallOnModule(HMODULE module) {
    InstallScope scope("language_fix");
    LocateThenApply(module, LocatePlaces, ApplyPlaces);
}

/// aion.bin, when the places are found in it at the start, unpacked: the dumps for modcheck take it before it is changed, not with Game.dll.
void ApplyPlacesToClient(const Places& places) {
    if (!places.checks.empty() || places.language) {
        DumpClientBeforeChange();
    }
    ApplyPlaces(places);
}

} // namespace

/// aion.bin at once; the others once their entry point has run (CrySystem is packed in some clients), before the client initialises them.
void InstallLanguageFix() {
    {
        InstallScope scope("language_fix");
        LocateThenApply(ClientModule(), LocatePlaces, ApplyPlacesToClient);
    }
    for (const wchar_t* name : { L"CrySystem.dll", L"CryFont.dll", L"XRenderD3D9.dll", L"CryMovie.dll", L"CrySoundSystem.dll", L"Game.dll" }) {
        OnModuleLoad(name, InstallOnModule, true);
    }
}
