#include "code_patch.h"
#include "module_load.h"
#include "mods_log.h"
#include <detours/detours.h>
#include "install_report.h"

// The sun's shadow is drawn in cascades. The renderer draws the near three again every frame, but keeps the far ones (index 3 and up)
// from the last time it drew them, and draws those again only on a request (a flag the engine sets when it creates the objects of a
// sector or the light changes; 1 asks for a new drawing at most every 1.5 s, 2 at once) or when the camera has moved more than 32 m
// across a 64 m grid. After entering the world the last request came about 1.9 s in, when the far cascades held the ground and a few
// small objects but not the bridge over the lava at Geroch Caldera in Eltnen, which the scene drew already then; drawn again every
// 1.5 s, the cascades first held it 3.4 s in. Nothing asked for that drawing, so standing still the bridge cast no shadow on the lava
// (0% of the mask in shadow for over a minute, 36.5% after one forced drawing) until the camera moved. What the bridge waits for is not
// found: no mesh finished streaming in the meantime.
//
// Now each request of the engine keeps the flag at 1 for 10 s after it, so the far cascades are drawn again every 1.5 s while what was
// just loaded settles. One such drawing costs a frame a few milliseconds more; there are none while nothing is being loaded. Our 1 is
// taken back after each call that did not draw yet (the function times the 1.5 s apart from the flag): left there, it would hide the next
// request of the engine, also a 1, and the 10 s would not start again.
//
// The place: the flag is the one the request function sets: mov eax, [flag]; mov ecx, 1; cmp eax, 2; cmovnz eax, ecx; mov [flag], eax,
// the only such sequence; the cascade function, hooked, is the only one reading it into ecx (mov ecx, [flag]). 0xC36708 in 4.8.

namespace {

typedef unsigned __int64(__fastcall* UpdateCascades_t)(void* shadow, void* camera, void* sun);
UpdateCascades_t g_realUpdate = nullptr;
volatile int* g_flag = nullptr;
ULONGLONG g_lastRequest = 0;
const ULONGLONG kRefreshMs = 10000;

unsigned __int64 __fastcall UpdateCascadesHook(void* shadow, void* camera, void* sun) {
    ULONGLONG now = GetTickCount64();
    bool ours = false;
    if (*g_flag != 0) {
        g_lastRequest = now;
    } else if (g_lastRequest && now - g_lastRequest < kRefreshMs) {
        *g_flag = 1;
        ours = true;
    }
    unsigned __int64 result = g_realUpdate(shadow, camera, sun);
    if (ours && *g_flag == 1) {
        *g_flag = 0;
    }
    return result;
}

struct Place {
    BYTE* update = nullptr;
    volatile int* flag = nullptr;
};

Place Locate(HMODULE renderer) {
    Place place;
    size_t count = 0;
    BYTE* p = FindPattern(renderer, "8B 05 ?? ?? ?? ?? B9 01 00 00 00 83 F8 02 0F 45 C1 89 05", &count);
    if (!p || count != 1) {
        ModsLog("pssm far cascade refresh fix: request pattern found %zu times", count);
        return place;
    }
    BYTE* flag = ResolveRip(p + 2, p + 6);
    if (ResolveRip(p + 19, p + 23) != flag) {
        ModsLog("pssm far cascade refresh fix: request reads and writes different flags");
        return place;
    }
    BYTE* read = FindRipReference(renderer, "8B 0D", 6, flag);
    BYTE* update = read ? FunctionStart(read) : nullptr;
    if (!update) {
        ModsLog("pssm far cascade refresh fix: no cascade function");
        return place;
    }
    place.update = update;
    place.flag = (volatile int*)flag;
    return place;
}

void Apply(const Place& place) {
    if (!place.update) {
        ModsLog("pssm far cascade refresh fix: not found");
        return;
    }
    g_flag = place.flag;
    g_realUpdate = (UpdateCascades_t)place.update;
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    if (AttachHook((PVOID*)&g_realUpdate, UpdateCascadesHook) == NO_ERROR) {
        ModsLog("pssm far cascade refresh fix: hooked at %p (flag %p)", place.update, place.flag);
    }
    CommitHooks();
}

void InstallPssmFarCascadeRefreshFix(HMODULE renderer) {
    InstallScope scope("pssm_far_cascade_refresh_fix");
    LocateThenApply(renderer, Locate, Apply);
}

} // namespace

void InstallPssmFarCascadeRefreshFixOnLoad() {
    OnModuleLoad(L"XRenderD3D9.dll", InstallPssmFarCascadeRefreshFix, true);
}
