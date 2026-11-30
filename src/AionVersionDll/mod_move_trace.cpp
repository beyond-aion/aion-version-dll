#include "mods.h"
#include <cstdio>
#include <share.h>

// [Debug] MoveTrace: a temporary trace of the own character's movement in the 4.8 client, for comparing what the client draws with what
// the game server simulates (fear and confusion on slopes, jumps). Writes movetrace_<pid>.tsv next to version.dll, one line a frame, with the
// same wall clock in microseconds the server's log/movetrace.tsv uses. 4.8 Game.dll only: the places are fixed offsets, checked before use.

namespace {

/// Player::Update, the per-frame update of the own character, and the slot of the Player vtable holding it.
constexpr DWORD PLAYER_UPDATE_RVA = 0x69640;
constexpr DWORD PLAYER_UPDATE_SLOT_RVA = 0xC2FF60;

using UpdateFn = void(__fastcall*)(BYTE* self);
UpdateFn s_update;
FILE* s_out;
DWORD s_lastFlush;

INT64 WallMicros() {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER t;
    t.LowPart = ft.dwLowDateTime;
    t.HighPart = ft.dwHighDateTime;
    return (INT64)((t.QuadPart - 116444736000000000ULL) / 10);
}

template <typename T> T At(const BYTE* p, size_t offset) {
    return *(const T*)(p + offset);
}

/// IEntity::GetPos(bWorld), slot 1 of the entity, as Char__UpdateMoveState calls it.
const float* EntityPos(void* entity) {
    auto fn = (*(const float* (__fastcall***)(void*, bool))entity)[1];
    return fn(entity, true);
}

/// IEntity::GetPhysics, at 0x180 of the entity's vtable.
void* EntityPhysics(void* entity) {
    auto fn = (*(void* (__fastcall***)(void*))entity)[0x180 / 8];
    return fn(entity);
}

/// IPhysicalEntity::GetStatus, slot 3.
int PhysicsStatus(void* physics, int* status) {
    auto fn = (*(int(__fastcall***)(void*, int*))physics)[3];
    return fn(physics, status);
}

void Trace(BYTE* self) {
    void* entity = At<void*>(self, 8);
    if (!entity) {
        return;
    }
    const float* pos = EntityPos(entity);
    void* physics = EntityPhysics(entity);
    // pe_status_living as CLivingEntity::GetStatus fills it (type 2): [1] bFlying, [2] timeFlying, [6..8] vel, [9..11] velUnconstrained,
    // [12..14] velRequested, [15..17] velGround, [18] groundHeight, [19..21] groundSlope (normal), [29] bStuck
    alignas(16) int living[64] = {};
    living[0] = 2;
    bool hasStatus = physics && PhysicsStatus(physics, living);
    const float* f = (const float*)living;
    fprintf(s_out,
        "%lld\tframe\t%p\tpos=%.3f,%.3f,%.3f\tfly=%d\ttfly=%.3f\tvel=%.3f,%.3f,%.3f\tvelU=%.3f,%.3f,%.3f\tvelReq=%.3f,%.3f,%.3f\tgroundH=%.3f"
        "\tnormal=%.4f,%.4f,%.4f\tstuck=%d\tstatus=%d\tmove=%d\tmove2=%d\tgmode=%d\tgw=%.3f\tg0=%.3f\tg1=%.3f\tgAlt=%.3f\tgS=%.3f,%.3f\n",
        WallMicros(), self, pos[0], pos[1], pos[2], living[1], f[2], f[6], f[7], f[8], f[9], f[10], f[11], f[12], f[13], f[14], f[18], f[19],
        f[20], f[21], living[29], hasStatus, At<int>(self, 0x2DC), At<int>(self, 0x2D8), At<int>(self, 0x8E0), At<float>(self, 0x8EC),
        At<float>(self, 0xC10), At<float>(self, 0xC14), At<float>(self, 0xC24), At<float>(self, 0x8E4), At<float>(self, 0x8E8));
    DWORD now = GetTickCount();
    if (now - s_lastFlush > 500) {
        fflush(s_out);
        s_lastFlush = now;
    }
}

void __fastcall TracedUpdate(BYTE* self) {
    s_update(self);
    __try {
        Trace(self);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        static bool reported;
        if (!reported) {
            reported = true;
            ModsLog("move trace: exception 0x%08lX while tracing", GetExceptionCode());
        }
    }
}

/// CharacterObject, the class of other players and NPCs: its vtable, with Update in slot 1 and Char::OnRecvMoveNew, the handler of their move
/// packets, in slot 132.
constexpr DWORD CHAR_VTABLE_RVA = 0xC2AA68;
constexpr DWORD CHAR_LOCATOR_RVA = 0xD37E50; // its RTTI complete object locator, just before it
/// Object type at +0x20: 1 a player character, 2 an NPC.
constexpr int TYPE_PC = 1;

UpdateFn s_charUpdate;
using RecvMoveFn = void(__fastcall*)(BYTE* self, const float* position, float heading, const float* vector, const float* point, int mask,
    INT64 a7, INT64 a8, INT64 a9, INT64 a10);
RecvMoveFn s_recvMove;

void TraceOther(BYTE* self, const char* event) {
    void* entity = At<void*>(self, 8);
    if (!entity) {
        return;
    }
    const float* pos = EntityPos(entity);
    fprintf(s_out,
        "%lld\t%s\t%p\tpos=%.3f,%.3f,%.3f\tmove=%d\tspeed=%.3f\tgoal=%.3f,%.3f,%.3f\tdir=%.3f,%.3f,%.3f\tgoalSpeed=%.3f\tgoalFlags=%d\tflags=%x\n",
        WallMicros(), event, self, pos[0], pos[1], pos[2], At<int>(self, 0x2DC), At<float>(self, 0x6D4), At<float>(self, 0xB0C), At<float>(self, 0xB10),
        At<float>(self, 0xB14), At<float>(self, 0xB18), At<float>(self, 0xB1C), At<float>(self, 0xB20), At<float>(self, 0xB24), At<int>(self, 0xB28),
        At<unsigned>(self, 0xB50));
}

void __fastcall TracedCharUpdate(BYTE* self) {
    s_charUpdate(self);
    __try {
        if (At<int>(self, 0x20) == TYPE_PC) {
            TraceOther(self, "other");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void __fastcall TracedRecvMove(BYTE* self, const float* position, float heading, const float* vector, const float* point, int mask, INT64 a7,
    INT64 a8, INT64 a9, INT64 a10) {
    bool pc = false;
    __try {
        pc = At<int>(self, 0x20) == TYPE_PC;
        if (pc) {
            fprintf(s_out, "%lld\trecv\t%p\tmask=%d\tpkt=%.3f,%.3f,%.3f\th=%.1f\tv=%.3f,%.3f,%.3f\tpt=%.3f,%.3f,%.3f\n", WallMicros(), self, mask & 0xFF,
                position[0], position[1], position[2], heading, vector ? vector[0] : 0.f, vector ? vector[1] : 0.f, vector ? vector[2] : 0.f,
                point ? point[0] : 0.f, point ? point[1] : 0.f, point ? point[2] : 0.f);
            TraceOther(self, "before");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    s_recvMove(self, position, heading, vector, point, mask, a7, a8, a9, a10);
    __try {
        if (pc) {
            TraceOther(self, "after");
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void SwapSlot(void** slot, void* hook) {
    DWORD old;
    VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old);
    *slot = hook;
    VirtualProtect(slot, sizeof(void*), old, &old);
}

} // namespace

bool MoveTraceEnabled() {
    static bool read, enabled;
    if (!read) {
        read = true;
        ReadSetting({ L"Debug", L"MoveTrace", Setting::Bool, &enabled, 0, 0, 1 });
    }
    return enabled;
}

void InstallMoveTrace(HMODULE game) {
    BYTE* base = (BYTE*)game;
    BYTE* update = base + PLAYER_UPDATE_RVA;
    void** slot = (void**)(base + PLAYER_UPDATE_SLOT_RVA);
    // Player::Update starts with mov rax, rsp; sub rsp, 118h, and the slot must hold it, otherwise this is not the 4.8 Game.dll
    static const BYTE PROLOGUE[] = { 0x48, 0x8B, 0xC4, 0x48, 0x81, 0xEC, 0x18, 0x01, 0x00, 0x00 };
    if (memcmp(update, PROLOGUE, sizeof(PROLOGUE)) != 0 || *slot != update) {
        ModsLog("move trace: not the 4.8 Game.dll, skipped");
        return;
    }
    wchar_t path[MAX_PATH];
    wcscpy_s(path, g_modsIniPath);
    wchar_t* slash = wcsrchr(path, L'\\');
    wchar_t name[64];
    swprintf_s(name, L"movetrace_%lu_%llu.tsv", GetCurrentProcessId(), GetTickCount64()); // one file per client: two wine prefixes reuse process ids
    wcscpy_s(slash ? slash + 1 : path, MAX_PATH - (slash ? slash + 1 - path : 0), name);
    s_out = _wfsopen(path, L"ab", _SH_DENYNO); // readable while the client runs
    if (!s_out) {
        ModsLog("move trace: cannot open %ls", path);
        return;
    }
    setvbuf(s_out, nullptr, _IOFBF, 1 << 16);
    fprintf(s_out, "%lld\tstart\t0\n", WallMicros());
    s_update = (UpdateFn)update;
    DWORD old;
    VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old);
    *slot = (void*)&TracedUpdate;
    VirtualProtect(slot, sizeof(void*), old, &old);
    BYTE** charVtable = (BYTE**)(base + CHAR_VTABLE_RVA);
    // [OthersPosition] may have put its own hooks into the slots already: tell the vtable by its RTTI locator and chain whatever is there
    if (charVtable[-1] == base + CHAR_LOCATOR_RVA) {
        s_charUpdate = (UpdateFn)charVtable[1];
        s_recvMove = (RecvMoveFn)charVtable[132];
        SwapSlot((void**)&charVtable[1], (void*)&TracedCharUpdate);
        SwapSlot((void**)&charVtable[132], (void*)&TracedRecvMove);
        ModsLog("move trace: other characters too");
    }
    ModsLog("move trace: writing %ls", path);
}
