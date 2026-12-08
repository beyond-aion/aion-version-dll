#include "code_patch.h"
#include "install_report.h"
#include "mods_log.h"
#include <detours/detours.h>
#include <wchar.h>

// The name rules of the client follow the country code the server sends in the version check: NA and EU (1, 2) and Russia (7) have
// their alphabets and 16 characters for a character, 32 for a legion; Korea, Japan, China and Taiwan (0, 3-6) theirs with 10. Any
// other code, as the 99 an emulator sends to every client whatever its language, falls through to "any character", 10 of them for
// both. With a code above 7 the fix gives names the lengths of the regions with long names and rules a community of several languages
// can live with:
// - a character 2-16 characters (25 on a Fast Track server, which also allows the hyphen of its server suffix), letters only;
// - a legion 3-32 characters, letters and digits, words parted by single spaces;
// - the letters of one alphabet: Latin (with the accented letters of Europe), Cyrillic, Hangul, or Chinese and Japanese characters.
// Codes 0-7 keep the client's rules. The server checks the name again against its own pattern.
namespace {

const int CHARACTER_MIN = 2;
const int CHARACTER_MAX = 16;
const int FAST_TRACK_MAX = 25;
const int LEGION_MIN = 3;
const int LEGION_MAX = 32;

enum class Alphabet { None, Latin, Cyrillic, Hangul, Chinese };

Alphabet AlphabetOf(wchar_t c) {
    if ((c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || (c >= 0xC0 && c <= 0x24F && c != 0xD7 && c != 0xF7)) {
        return Alphabet::Latin;
    }
    if ((c >= 0x400 && c <= 0x45F) || c == 0x490 || c == 0x491) {
        return Alphabet::Cyrillic;
    }
    if (c >= 0xAC00 && c <= 0xD7A3) {
        return Alphabet::Hangul;
    }
    // CJK ideographs and extension A, hiragana, katakana with the middle dot and the long vowel mark
    if ((c >= 0x4E00 && c <= 0x9FA5) || (c >= 0x3400 && c <= 0x4DB5) || (c >= 0x3041 && c <= 0x3096) || (c >= 0x30A1 && c <= 0x30FC)) {
        return Alphabet::Chinese;
    }
    return Alphabet::None;
}

bool IsFreeRegion(int region) {
    return (unsigned)region > 7;
}

/// The characters of a character name (legion false) or of a legion name, whatever its length.
bool CheckCharacters(const wchar_t* name, bool legion, bool hyphen) {
    Alphabet alphabet = Alphabet::None;
    bool letter = false;
    for (const wchar_t* c = name; *c; c++) {
        bool first = c == name;
        bool last = c[1] == 0;
        if (*c >= L'0' && *c <= L'9') {
            if (!legion) {
                return false;
            }
        } else if (*c == L' ') {
            if (!legion || first || last || c[-1] == L' ') {
                return false;
            }
        } else if (*c == L'-') {
            if (legion || !hyphen || first || last) {
                return false;
            }
        } else {
            Alphabet of = AlphabetOf(*c);
            if (of == Alphabet::None || (alphabet != Alphabet::None && of != alphabet)) {
                return false;
            }
            alphabet = of;
            letter = true;
        }
    }
    return letter;
}

bool CheckName(const wchar_t* name, bool legion, bool hyphen, int min, int max) {
    size_t length = name ? wcslen(name) : 0;
    return (int)length >= min && (int)length <= max && CheckCharacters(name, legion, hyphen);
}

// ValidateNameCharsForRegion(region, name, flags): flags 2 for a character name, 1 for one with a server suffix, 0 for a legion
typedef __int64 (__fastcall* Characters_t)(int region, const wchar_t* name, unsigned flags);
// ValidateCharacterNameForRegion(region, name, flags): flags 1 on a Fast Track server
typedef __int64 (__fastcall* CharacterName_t)(int region, const wchar_t* name, int flags);
// the same for a name with a server suffix, and ValidateLegionNameForRegion
typedef __int64 (__fastcall* Name_t)(int region, const wchar_t* name);
// 4.x: the check of a friend's name, on a Fast Track server through the one with a server suffix
typedef __int64 (__fastcall* FriendName_t)(void* self, int region, const wchar_t* name);

Characters_t real_Characters;
CharacterName_t real_CharacterName;
Name_t real_SuffixedName;
Name_t real_LegionName;
FriendName_t real_FriendName;
const int* s_fastTrack;

__int64 __fastcall zzCharacters(int region, const wchar_t* name, unsigned flags) {
    if (!IsFreeRegion(region)) {
        return real_Characters(region, name, flags);
    }
    return CheckCharacters(name, flags == 0, (flags & 1) != 0);
}

__int64 __fastcall zzCharacterName(int region, const wchar_t* name, int flags) {
    if (!IsFreeRegion(region)) {
        return real_CharacterName(region, name, flags);
    }
    bool fastTrack = (flags & 1) != 0;
    return CheckName(name, false, fastTrack, CHARACTER_MIN, fastTrack ? FAST_TRACK_MAX : CHARACTER_MAX);
}

__int64 __fastcall zzSuffixedName(int region, const wchar_t* name) {
    if (!IsFreeRegion(region)) {
        return real_SuffixedName(region, name);
    }
    return CheckName(name, false, true, CHARACTER_MIN, FAST_TRACK_MAX);
}

__int64 __fastcall zzLegionName(int region, const wchar_t* name) {
    if (!IsFreeRegion(region)) {
        return real_LegionName(region, name);
    }
    return CheckName(name, true, false, LEGION_MIN, LEGION_MAX);
}

__int64 __fastcall zzFriendName(void* self, int region, const wchar_t* name) {
    if (!IsFreeRegion(region)) {
        return real_FriendName(self, region, name);
    }
    bool fastTrack = *s_fastTrack != 0;
    return CheckName(name, false, fastTrack, CHARACTER_MIN, fastTrack ? FAST_TRACK_MAX : CHARACTER_MAX);
}

// The lengths of the name fields, set on the version check: cmp code, 7; jnz to 10 becomes jl, so a code above 7 takes 16 and 32.
// 4.x: 7 gets its 16 as lea eax, [rcx+9], which becomes push 10h; pop rax.
const char* const CHARACTER_FIELD_4 = "83 F9 07 75 0C 8D 41 09 EB 09 B8 10 00 00 00";
const char* const CHARACTER_FIELD_5 = "83 ?? 07 75 07 B8 10 00 00 00 EB 02 8B";
const char* const LEGION_FIELD = "83 ?? 07 75 05 ?? 20 00 00 00";
// 4.x: the legion window checks the length itself (3-32 for 1, 2 and 7, else 2-10), then the characters with the region's check
const char* const LEGION_WINDOW_4 = "83 F9 07 75 0A B8 03 00 00 00 8D 50 1D";
// The check of the characters: the test for Hangul, add r9w, 5400h; cmp r9w, 2BA3h (4.x) or the same two constants in registers (5.x)
const char* const HANGUL_4 = "66 41 81 C1 00 54 66 41 81 F9 A3 2B";
const char* const HANGUL_5 = "41 BA 00 54 00 00 41 BB A3 2B 00 00";
// 4.x: the check of a friend's name: cmp dword ptr [g_OnFastTrackServer], 0 first
const char* const FRIEND_NAME_4 = "40 57 48 83 EC 20 83 3D ?? ?? ?? ?? 00 4D 8B C8 44 8B D2 74 ?? 41 B8 01 00 00 00";

struct Place {
    CodePatch characterField;
    CodePatch characterLength; // 4.x: lea eax, [rcx+9]
    CodePatch legionField;
    CodePatch legionWindow; // 4.x
    BYTE* characters = nullptr;
    BYTE* characterName = nullptr;
    BYTE* suffixedName = nullptr;
    BYTE* legionName = nullptr;
    BYTE* friendName = nullptr; // 4.x
    const int* fastTrack = nullptr;
    BYTE* game = nullptr;
};

/// The start of the function around code: functions start 16-byte aligned after int3 padding.
BYTE* PaddedStart(HMODULE game, BYTE* code) {
    for (BYTE* p = (BYTE*)((ULONG_PTR)code & ~(ULONG_PTR)15); InModule(game, p - 1, 1) && code - p < 0x400; p -= 16) {
        if (p[-1] == 0xCC) {
            return p;
        }
    }
    return nullptr;
}

/// The checks of a character name, of one with a server suffix and of a legion name follow the check of the characters, in that
/// order, and end in a jump to it (or a call): the functions with such a jump in the 0x800 bytes after it.
void FindWrappers(HMODULE game, Place& place) {
    BYTE* starts[8] = {};
    size_t count = 0;
    BYTE* end = place.characters + 0x800;
    for (BYTE* p = place.characters; InModule(game, p, 5) && p < end && count < 8; p++) {
        if ((p[0] == 0xE8 || p[0] == 0xE9) && p + 5 + *(INT32*)(p + 1) == place.characters) {
            BYTE* start = PaddedStart(game, p);
            if (start && (count == 0 || starts[count - 1] != start)) {
                starts[count++] = start;
            }
        }
    }
    ReportSearch(count == 3 ? 1 : 0);
    if (count == 3) {
        place.characterName = starts[0];
        place.suffixedName = starts[1];
        place.legionName = starts[2];
    }
}

Place Locate(HMODULE game) {
    Place place;
    place.game = (BYTE*)game;
    static const BYTE JL[] = { 0x7C };
    static const BYTE PUSH_16_POP_RAX[] = { 0x6A, 0x10, 0x58 };
    if (BYTE* at = FindPattern(game, CHARACTER_FIELD_4)) {
        place.characterField = PlanPatch(at + 3, JL, sizeof(JL));
        place.characterLength = PlanPatch(at + 5, PUSH_16_POP_RAX, sizeof(PUSH_16_POP_RAX));
    } else if (BYTE* at = FindPattern(game, CHARACTER_FIELD_5)) {
        place.characterField = PlanPatch(at + 3, JL, sizeof(JL));
    }
    if (BYTE* at = FindPattern(game, LEGION_FIELD)) {
        place.legionField = PlanPatch(at + 3, JL, sizeof(JL));
    }
    BYTE* hangul = FindPattern(game, HANGUL_4);
    if (!hangul) {
        hangul = FindPattern(game, HANGUL_5);
    }
    place.characters = hangul ? PaddedStart(game, hangul) : nullptr;
    if (place.characters) {
        FindWrappers(game, place);
    }
    // 4.x only, so not found in 5.x
    if (BYTE* at = FindPattern(game, LEGION_WINDOW_4)) {
        place.legionWindow = PlanPatch(at + 3, JL, sizeof(JL));
    }
    if (BYTE* at = FindPattern(game, FRIEND_NAME_4)) {
        place.friendName = at;
        place.fastTrack = (const int*)ResolveRip(at + 8, at + 13);
    }
    return place;
}

void Apply(const Place& place) {
    // without any check of the characters, the lengths alone would only let longer names of any character through
    if (!place.characterField || !place.legionField || !place.characterName) {
        return;
    }
    // 4.x has the window's own length checks and the friend's name, 5.x neither
    bool v4 = (bool)place.characterLength;
    if (v4 && (!place.legionWindow || !place.friendName)) {
        return;
    }
    auto rva = [&](const void* p) { return p ? (unsigned)((const BYTE*)p - place.game) : 0u; };
    ModsLog("free region names: characters %X, character %X, suffixed %X, legion %X, friend %X", rva(place.characters),
        rva(place.characterName), rva(place.suffixedName), rva(place.legionName), rva(place.friendName));
    real_Characters = (Characters_t)place.characters;
    real_CharacterName = (CharacterName_t)place.characterName;
    real_SuffixedName = (Name_t)place.suffixedName;
    real_LegionName = (Name_t)place.legionName;
    real_FriendName = (FriendName_t)place.friendName;
    s_fastTrack = place.fastTrack;
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    AttachHook(&(PVOID&)real_Characters, zzCharacters);
    AttachHook(&(PVOID&)real_CharacterName, zzCharacterName);
    AttachHook(&(PVOID&)real_SuffixedName, zzSuffixedName);
    AttachHook(&(PVOID&)real_LegionName, zzLegionName);
    if (v4) {
        AttachHook(&(PVOID&)real_FriendName, zzFriendName);
    }
    LONG error = CommitHooks();
    if (error != NO_ERROR) {
        ModsLog("free region names: hooks not committed (%ld), the name fields keep their lengths", error);
        return;
    }
    ApplyPatch(place.characterField);
    if (v4) {
        ApplyPatch(place.characterLength);
        ApplyPatch(place.legionWindow);
    }
    ApplyPatch(place.legionField);
}

} // namespace

void InstallFreeRegionNamesFix(HMODULE game) {
    LocateThenApply(game, Locate, Apply);
}
