#include "mods.h"
#include "code_patch.h"
#include "install_report.h"
#include "mods_log.h"
#include <string.h>

// [SlopeBounce] Enabled=1: a character that lands hard on ground too steep to stand on stops there instead of bouncing off it, and slides
// down from a standstill. CryPhysics' living entity (CLivingEntity::Step) takes away 1.4 times the part of the speed pressing into such
// ground when it lands on it faster than 4 m/s downwards, which throws the character off the slope with 0.4 of that speed. What follows
// depends on the next physics step, that is on the frame rate: still touching the slope, the ground stops him and he steps down it slowly;
// already in the air, he flies on and drops to the foot of the slope. Neither the game server nor any other client knows which, so the
// server puts him back where it has him, and under fear or confusion, where the client reports no movement, he is put back up the slope
// when the effect ends. With the mod the landing always stops him, as the more frequent of the two outcomes already does, and the slow
// slide that follows is the one the server can tell.

namespace {

struct Place {
    BYTE* block = nullptr; // the bounce: from loading the speed to setting the flying flag
    CodePatch patch;
};

/// 4.6 and 4.8: the speed at [rbp+x], [rbp+y], [rbp+z], the ground normal at [rbp+n] in rbx; the bounce ends with mov [rbp+flying], r15d;
/// xor r13d, r13d; jmp, all of which the patch keeps.
CodePatch PlanBounce4(BYTE* block) {
    // movss xmm3, [rbp+y]; movss xmm1, [rbp+z]; movss xmm0, [rbp+x]; lea rbx, [rbp+n]
    DWORD y = *(DWORD*)(block + 4), z = *(DWORD*)(block + 12), x = *(DWORD*)(block + 20);
    BYTE* end = nullptr;
    for (BYTE* p = block + 24; p < block + 200; p++) {
        if (p[0] == 0x44 && p[1] == 0x89 && p[2] == 0xBD && p[7] == 0x45 && p[8] == 0x33 && p[9] == 0xED && p[10] == 0xE9) {
            end = p;
            break;
        }
    }
    if (!end) {
        return CodePatch();
    }
    BYTE code[48];
    size_t n = 0;
    memcpy(code + n, block + 24, 7); // lea rbx, [rbp+n], the normal the code after it reads
    n += 7;
    for (DWORD field : { x, y, z }) { // mov dword ptr [rbp+field], 0
        code[n++] = 0xC7;
        code[n++] = 0x85;
        memcpy(code + n, &field, 4);
        n += 4;
        memset(code + n, 0, 4);
        n += 4;
    }
    code[n++] = 0xE9; // jmp to setting the flying flag
    INT32 rel = (INT32)(end - (block + n + 4));
    memcpy(code + n, &rel, 4);
    n += 4;
    return PlanPatch(block, code, n);
}

/// 5.6 and 5.8: the speed at [rdi], [rdi+4], [rdi+8], the normal at [r14+n] in rbx; the bounce ends with mov dword ptr [r14+flying], 1; jmp.
CodePatch PlanBounce5(BYTE* block) {
    BYTE* end = nullptr;
    for (BYTE* p = block + 21; p < block + 200; p++) {
        if (p[0] == 0x41 && p[1] == 0xC7 && p[2] == 0x86 && p[7] == 1 && p[8] == 0 && p[9] == 0 && p[10] == 0 && p[11] == 0xE9) {
            end = p;
            break;
        }
    }
    if (!end) {
        return CodePatch();
    }
    static const BYTE ZERO[] = {
        0xC7, 0x07, 0, 0, 0, 0,       // mov dword ptr [rdi], 0
        0xC7, 0x47, 0x04, 0, 0, 0, 0, // mov dword ptr [rdi+4], 0
        0xC7, 0x47, 0x08, 0, 0, 0, 0, // mov dword ptr [rdi+8], 0
    };
    BYTE code[48];
    size_t n = 0;
    memcpy(code + n, block + 14, 7); // lea rbx, [r14+n]
    n += 7;
    memcpy(code + n, ZERO, sizeof(ZERO));
    n += sizeof(ZERO);
    code[n++] = 0xE9;
    INT32 rel = (INT32)(end - (block + n + 4));
    memcpy(code + n, &rel, 4);
    n += 4;
    return PlanPatch(block, code, n);
}

/// The bounce: the speed loaded, its projection on the ground normal (three mulss, two addss), then movss xmm0, [1.4].
Place Locate(HMODULE physics) {
    Place place;
    BYTE* block = FindPattern(physics,
        "F3 0F 10 9D ?? ?? ?? ?? F3 0F 10 8D ?? ?? ?? ?? F3 0F 10 85 ?? ?? ?? ?? 48 8D 9D ?? ?? ?? ?? "
        "F3 0F 59 5B 04 F3 0F 59 03 F3 0F 59 4B 08 F3 0F 58 D8 F3 0F 10 05");
    if (block) {
        place.block = block;
        place.patch = PlanBounce4(block);
        return place;
    }
    block = FindPattern(physics,
        "F3 0F 10 5F 04 F3 0F 10 07 F3 0F 10 4F 08 49 8D 9E ?? ?? ?? ?? "
        "F3 0F 59 4B 08 F3 0F 59 5B 04 F3 0F 59 03 F3 0F 58 D8 F3 0F 10 05");
    if (block) {
        place.block = block;
        place.patch = PlanBounce5(block);
    }
    return place;
}

void Apply(const Place& place) {
    if (!place.patch) {
        ModsLog("slope bounce: not found (block %p)", place.block);
        return;
    }
    bool ok = ApplyPatch(place.patch);
    ModsLog("slope bounce: a hard landing stops at %p%s", place.block, ok ? "" : ", patch failed");
}

} // namespace

void InstallSlopeBounce(HMODULE physics) {
    InstallScope scope("slope_bounce");
    LocateThenApply(physics, Locate, Apply);
}
