#include "code_patch.h"
#include "mods_log.h"

// On a Russian server (country code 7 in the version check) the client checks a new legion name, and a renamed one, with its own
// rules: Latin or Cyrillic letters and digits, and no space, where the other regions take spaces. The check has a branch for the
// hyphen, open only with a flag no caller passes; the fix makes that branch the one for the space and lets it through, so the hyphen
// stays refused. Whether the name is taken is up to the server and its legion name pattern.
namespace {

// 4.6-4.9: cmp r8w, '-'; jnz; test r10b, 1; jz refuse; mov r8w, [r9]; jmp next; then the Cyrillic range (sub r8w, 410h)
const char* const PATTERN_4 = "66 41 83 F8 2D 75 ?? 41 F6 C2 01 74 ?? 66 45 8B 01 EB ?? 66 41 81 E8 10 04";
// 5.6-5.8: the hyphen is in r11 (mov r11d, '-' before the loop): cmp r11w, r8w; jnz; test r10b, 1; jnz next; refuse
const char* const PATTERN_5 = "66 45 3B D8 75 ?? 41 F6 C2 01 75 ?? 33 C0";
const BYTE HYPHEN_IN_R11[] = { 0x41, 0xBB, 0x2D, 0x00, 0x00, 0x00 };

struct Place {
    CodePatch character;
    CodePatch flag;
};

Place Locate(HMODULE game) {
    static const BYTE SPACE[] = { 0x20 };
    Place place;
    if (BYTE* at = FindPattern(game, PATTERN_4)) {
        static const BYTE NOP6[] = { 0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00 };
        place.character = PlanPatch(at + 4, SPACE, sizeof(SPACE));
        place.flag = PlanPatch(at + 7, NOP6, sizeof(NOP6));
        return place;
    }
    BYTE* at = FindPattern(game, PATTERN_5);
    BYTE* hyphen = nullptr;
    for (BYTE* p = at ? at - 0x50 : nullptr; p && p < at; p++) {
        if (memcmp(p, HYPHEN_IN_R11, sizeof(HYPHEN_IN_R11)) == 0) {
            hyphen = p;
        }
    }
    ReportSearch(hyphen ? 1 : 0);
    if (hyphen) {
        // test r10b, 1 (4 bytes) becomes a nop, jnz next becomes jmp next
        BYTE always[6] = { 0x0F, 0x1F, 0x40, 0x00, 0xEB, at[11] };
        place.character = PlanPatch(hyphen + 2, SPACE, sizeof(SPACE));
        place.flag = PlanPatch(at + 6, always, sizeof(always));
    }
    return place;
}

void Apply(const Place& place) {
    if (place.character && place.flag) {
        ApplyPatch(place.character);
        ApplyPatch(place.flag);
    }
}

} // namespace

void InstallLegionNameFix(HMODULE game) {
    LocateThenApply(game, Locate, Apply);
}
