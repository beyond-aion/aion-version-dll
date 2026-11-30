#include "mods.h"
#include "code_patch.h"
#include "install_report.h"
#include "mods_log.h"

// [SlopeBounce] Enabled=1: a character that lands hard on ground too steep to stand on no longer bounces off it. CryPhysics' living
// entity (CLivingEntity::Step) takes away 1.4 times the part of the speed pressing into such ground when it lands on it faster than
// 4 m/s downwards: the character is thrown off the slope with 0.4 of that speed. Whether the bounce lasts depends on the next physics
// step: still touching the slope there, the ground slows him down to the usual slow slide, already in the air, he flies on and drops
// to the foot of the slope. Neither the game server nor any other client knows of it, so the server puts him back where it has him,
// and under fear or confusion, where the client reports no movement, he jumps back up when the effect ends. With the mod the landing
// takes away the speed pressing into the slope and nothing more, as it does on gentler slopes, and he slides down from there.

namespace {

struct Place {
    HMODULE physics = nullptr;
    BYTE* load = nullptr;  // movss xmm0, [1.4]
    CodePatch operand;     // its displacement
};

/// Projection of the velocity on the ground normal (three mulss, two addss), then movss xmm0, [1.4]; addss; movaps xmm1, xmm3;
/// movaps xmm2, xmm3: the same code in 4.6, 4.8, 5.6 and 5.8.
Place Locate(HMODULE physics) {
    Place place;
    place.physics = physics;
    place.load = FindPattern(physics, "F3 0F 58 D8 F3 0F 10 05 ?? ?? ?? ?? F3 0F 58 D9 0F 28 CB 0F 28 D3");
    if (place.load) {
        place.load += 4;
        if (*(float*)ResolveRip(place.load + 4, place.load + 8) == 1.4f) {
            place.operand = ExpectBytes(place.load + 4, sizeof(INT32));
        }
    }
    return place;
}

void Apply(const Place& place) {
    if (!place.operand) {
        ModsLog("slope bounce: not found (load %p)", place.load);
        return;
    }
    float* one = AllocateNear(place.physics, sizeof(float));
    if (!one) {
        ModsLog("slope bounce: no memory near CryPhysics.dll");
        return;
    }
    *one = 1.0f;
    bool ok = RedirectOperand(place.operand, one);
    ModsLog("slope bounce: off at %p%s", place.load, ok ? "" : ", patch failed");
}

} // namespace

void InstallSlopeBounce(HMODULE physics) {
    InstallScope scope("slope_bounce");
    LocateThenApply(physics, Locate, Apply);
}
