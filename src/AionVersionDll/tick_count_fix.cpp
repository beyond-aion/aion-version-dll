#include <windows.h>
#include <detours/detours.h>
#include "install_report.h"

// On Windows GetTickCount moves only with the system tick, every 15.625 ms whatever timeBeginPeriod asks for, while Game.dll reads it some 20
// times a frame for its animations, those of the windows among them. At 165 frames a second 61 % of the frames saw no time pass and the rest
// a jump of 16 ms (measured with the FrameClock of the diagnostics branch), so the windows opened in steps 64 times a second; under wine it
// moves by the millisecond and they open smoothly. GetTickCount is counted here from QueryPerformanceCounter, from the value it had at the
// start: the same milliseconds, which move with every frame.

static decltype(GetTickCount)* real_GetTickCount = GetTickCount;
static LONGLONG s_counterStart;
static DWORD s_tickStart;
static double s_toMs;

static DWORD WINAPI zzGetTickCount() {
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return s_tickStart + (DWORD)(LONGLONG)((counter.QuadPart - s_counterStart) * s_toMs);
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
