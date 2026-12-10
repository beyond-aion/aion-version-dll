#include "code_patch.h"
#include "mods_log.h"
#include "module_load.h"
#include <detours/detours.h>
#include <cstring>

bool IsDxvkD3d9Loaded();

namespace {

constexpr char PSEUDO_FULLSCREEN[] = "r_PseudoFullscreen";
constexpr char MODE_COMBO[] = "cb_window_mode";
constexpr unsigned FULLSCREEN_ROW = 1;

template <typename Function>
Function VirtualFunction(void* object, size_t index) {
    return reinterpret_cast<Function>((*static_cast<void***>(object))[index]);
}

using InitializeRenderer = UINT_PTR(*)(void*, UINT_PTR, UINT_PTR, int, int, int, int, int, BYTE, HINSTANCE, HWND);
InitializeRenderer s_initializeRenderer = nullptr;
void** s_renderConsole = nullptr;

struct RendererPlace {
    BYTE* initialize = nullptr;
    void** console = nullptr;
};

RendererPlace LocateRenderer(HMODULE render) {
    BYTE* name = FindStringLea(render, PSEUDO_FULLSCREEN);
    // The renderer reads the cvar from its console while initializing for the first time.
    static constexpr BYTE GET_CVAR[] = { 0x41, 0xB0, 0x01, 0x48, 0x8B, 0x01, 0xFF, 0x90, 0xC0, 0, 0, 0 };
    if (!name || !InModule(render, name, 33) || memcmp(name + 14, "\x48\x8B\x0D", 3)
        || memcmp(name + 21, GET_CVAR, sizeof(GET_CVAR))) {
        ReportSearch(0);
        return {};
    }
    BYTE* initialize = FunctionStart(name);
    BYTE* console = ResolveRip(name + 17, name + 21);
    bool found = initialize && InModule(render, console, sizeof(void*));
    ReportSearch(found ? 1 : 0);
    return found ? RendererPlace{ initialize, reinterpret_cast<void**>(console) } : RendererPlace{};
}

UINT_PTR InitializeWithoutExclusiveFullscreen(void* renderer, UINT_PTR x, UINT_PTR y, int width, int height, int colorBits,
    int depthBits, int stencilBits, BYTE fullscreen, HINSTANCE instance, HWND window) {
    // At this point fullscreen includes the game's defaults and any loaded graphics settings.
    // The renderer uses the same fullscreen argument for both kinds of fullscreen.
    if (fullscreen && *s_renderConsole) {
        void* console = *s_renderConsole;
        auto getCVar = VirtualFunction<void*(*)(void*, const char*, bool)>(console, 24);
        void* pseudo = getCVar(console, PSEUDO_FULLSCREEN, true);
        if (pseudo && VirtualFunction<int(*)(void*)>(pseudo, 1)(pseudo) == 0) {
            VirtualFunction<void(*)(void*, int)>(pseudo, 4)(pseudo, 1);
            ModsLog("dxvk: switched fullscreen to pseudo fullscreen before creating the window");
        }
    }
    return s_initializeRenderer(renderer, x, y, width, height, colorBits, depthBits, stencilBits, fullscreen, instance, window);
}

void ApplyRenderer(const RendererPlace& place) {
    if (!place.initialize) {
        return;
    }
    s_renderConsole = place.console;
    s_initializeRenderer = reinterpret_cast<InitializeRenderer>(place.initialize);
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    AttachHook(reinterpret_cast<PVOID*>(&s_initializeRenderer), InitializeWithoutExclusiveFullscreen);
    CommitHooks();
}

void InstallRendererHook(HMODULE render) {
    InstallScope scope("dxvk_fullscreen_startup");
    LocateThenApply(render, LocateRenderer, ApplyRenderer);
}

using LoadComboBox = void(*)(void*, void*, void*);
LoadComboBox s_loadComboBox = nullptr;

struct ComboPlace {
    BYTE* load = nullptr;
    DWORD listOffset = 0;
    DWORD firstItemOffset = 0;
    size_t itemSize = 0;
    size_t itemFlagsOffset = 0;
};

ComboPlace s_combo;

ComboPlace LocateCombo(HMODULE game) {
    static constexpr wchar_t LIST_FONT[] = L"list_font";
    BYTE* listFont = FindBytes(game, LIST_FONT, sizeof(LIST_FONT));
    if (!listFont) {
        ReportSearch(0);
        return {};
    }

    BYTE* loader = nullptr;
    bool newer = false;
    for (BYTE* ref : FindAllLeasTo(game, listFont)) {
        // The richer combobox in 5.x has its own parser and assigns a different register to the XML node.
        bool newerCombo = InModule(game, ref, 15) && !memcmp(ref + 7, "\x48\x8B\xCD\x48\x89\x44\x24\x40", 8);
        bool olderCombo = InModule(game, ref, 9) && !memcmp(ref + 7, "\xFF\x15", 2);
        if (!newerCombo && !olderCombo) {
            continue;
        }
        BYTE* start = FunctionStart(ref);
        if (loader && start != loader) {
            ReportSearch(2);
            return {};
        }
        loader = start;
        newer = newerCombo;
    }
    if (!loader) {
        ReportSearch(0);
        return {};
    }

    BYTE* end = FunctionBodyEnd(loader, 0x2000);
    static constexpr BYTE ADD_ITEM[] = { 0xC7, 0x44, 0x24, 0x20, 1, 0, 0, 0, 0xE8 };
    ComboPlace place;
    size_t count = 0;
    for (BYTE* at = loader + 38; end && at + 13 <= end; ++at) {
        if (memcmp(at, ADD_ITEM, sizeof(ADD_ITEM))) {
            continue;
        }
        // The parser loads its list into RCX and passes the translated label to the native item insertion routine.
        BYTE* loadList = at - (newer ? 26 : 34);
        const char* MOV_LIST = newer ? "\x48\x8B\x8B" : "\x48\x8B\x8D";
        if (!newer && memcmp(loadList, MOV_LIST, 3)) {
            loadList -= 4; // some 4.x builds use a longer store for the last argument
        }
        if (memcmp(loadList, MOV_LIST, 3) || memcmp(loadList + 7, "\x48\x85\xC9\x74", 4)) {
            continue;
        }
        BYTE* add = ResolveRip(at + 9, at + 13);
        // The insertion routine starts by reading the item vector and calculating its size.
        const size_t vectorLoad = newer ? 38 : 39;
        const char* MOV_ITEMS = newer ? "\x48\x8B\x99" : "\x48\x8B\x81";
        if (!InModule(game, add, 90) || memcmp(add + vectorLoad, MOV_ITEMS, 3)) {
            continue;
        }
        DWORD listOffset;
        DWORD vectorOffset;
        memcpy(&listOffset, loadList + 3, sizeof(listOffset));
        memcpy(&vectorOffset, add + vectorLoad + 3, sizeof(vectorOffset));
        place = { loader, listOffset, vectorOffset, newer ? 96u : 112u, newer ? 88u : 104u };
        ++count;
    }
    ReportSearch(count);
    return count == 1 ? place : ComboPlace{};
}

void LoadComboWithoutExclusiveFullscreen(void* combo, void* xml, void* context) {
    s_loadComboBox(combo, xml, context);
    if (!xml) {
        return;
    }
    const char* name = VirtualFunction<const char*(*)(void*)>(combo, 21)(combo);
    if (!name || strcmp(name, MODE_COMBO)) {
        return;
    }
    BYTE* list = *reinterpret_cast<BYTE**>(static_cast<BYTE*>(combo) + s_combo.listOffset);
    if (!list) {
        return;
    }
    auto items = reinterpret_cast<UINT_PTR*>(list + s_combo.firstItemOffset);
    // Keep the native row order. The enabled bit controls both selection and the disabled text color.
    if (items[0] && items[1] == items[0] + 3 * s_combo.itemSize) {
        auto flags = reinterpret_cast<DWORD*>(items[0] + FULLSCREEN_ROW * s_combo.itemSize + s_combo.itemFlagsOffset);
        *flags &= ~1u;
        ModsLog("dxvk: disabled fullscreen in the display mode list");
    }
}

void ApplyCombo(const ComboPlace& place) {
    if (!place.load) {
        return;
    }
    s_combo = place;
    s_loadComboBox = reinterpret_cast<LoadComboBox>(place.load);
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    AttachHook(reinterpret_cast<PVOID*>(&s_loadComboBox), LoadComboWithoutExclusiveFullscreen);
    CommitHooks();
}

} // namespace

void InstallDxvkFullscreenStartup() {
    if (g_dryRun || IsDxvkD3d9Loaded()) {
        OnModuleLoad(L"XRenderD3D9.dll", InstallRendererHook, true);
    } else {
        ReportStatus(InstallStatus::NotApplicable);
    }
}

void InstallDxvkFullscreenOptions(HMODULE game) {
    if (g_dryRun || IsDxvkD3d9Loaded()) {
        LocateThenApply(game, LocateCombo, ApplyCombo);
    } else {
        ReportStatus(InstallStatus::NotApplicable);
    }
}
