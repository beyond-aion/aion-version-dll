#include <windows.h>
#include <atomic>
#include <intrin.h>
#include <detours/detours.h>
#include "install_report.h"
#include "mods.h"

// On Windows GetTickCount moves only with the system tick, every 15.625 ms whatever timeBeginPeriod asks for, while Game.dll reads it some 20
// times a frame for its animations, those of the windows among them. At 165 frames a second 61 % of the frames saw no time pass and the rest
// a jump of 16 ms (measured with the FrameClock of the diagnostics branch), so the windows opened in steps 64 times a second; under wine it
// moves by the millisecond and they open smoothly. GetTickCount is counted here from QueryPerformanceCounter, from the value it had at the
// start: the same milliseconds, which move with every frame.

static decltype(GetTickCount)* real_GetTickCount = GetTickCount;
static LONGLONG s_counterStart;
static DWORD s_tickStart;
static double s_toMs;
// a call that must see a later tick than it is: the wait for an unloading client compares whole seconds of GetTickCount
static std::atomic<BYTE*> s_laterReturn = nullptr;

/// One hook answers every call, as a second Detours hook on GetTickCount would hide the first: the call the fast start needs to end its
/// wait for another client to unload is told by where it returns to, one byte further when the call is protected.
void SetTickCountLaterReturn(BYTE* returnAddress) {
    s_laterReturn = returnAddress;
}

static DWORD WINAPI zzGetTickCount() {
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    DWORD now = s_tickStart + (DWORD)(LONGLONG)((counter.QuadPart - s_counterStart) * s_toMs);
    BYTE* later = s_laterReturn;
    size_t past = (BYTE*)_ReturnAddress() - later;
    return later && past <= 1 ? now + 3000 : now;
}

/// Called inside the Detours transaction of the patch.
void InstallTickCountFix() {
    LARGE_INTEGER frequency, counter;
    QueryPerformanceFrequency(&frequency);
    s_toMs = 1000.0 / frequency.QuadPart;
    s_tickStart = GetTickCount();
    QueryPerformanceCounter(&counter);
    s_counterStart = counter.QuadPart;
    AttachHook(&(PVOID&)real_GetTickCount, zzGetTickCount);
}
