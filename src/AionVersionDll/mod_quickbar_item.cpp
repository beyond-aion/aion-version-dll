#include "mods.h"
#include <algorithm>
#include <utility>
#include <wchar.h>

// A quickbar slot keeps the template and the object id of its item, but the client goes by the template alone when the item is dropped on
// the bar, when the slot's key is pressed and when the bar is saved, so of several equal items it takes the one with the lowest object id.
// The mod binds a slot to the very item dropped on it, in a table of its own beside the client's slots. A bound slot shows and uses that
// item or none: it goes grey while the item is not in the inventory. The binding is saved with the bar as a fourth number,
// <qb>slot type template object</qb>; a client without the mod reads the first three. Only equipment is bound: of anything else the next
// one has to take the place of the one used up.
//
// The functions of the bar differ in registers, offsets and the size of a slot between 4.6 and 5.8, but not in what they do and call, so
// they are found from the name of the bar's option and from each other, and hooked as a whole.
namespace {

constexpr int PAGES = 10, BARS = 4, KEYS = 12;
constexpr int SLOTS = PAGES * BARS * KEYS;
constexpr int TYPE_ITEM = 1;

/// What the slots of all clients start with.
struct Slot {
    int type;
    DWORD templateId;
    DWORD objectId; // of the item last shown, 0 = none
};

/// A slot is 20 bytes in 4.x and 32 in 5.x. Writing one always sets the reserved field, to 0; 5.x keeps a time there for skills.
struct SlotLayout {
    DWORD size;
    DWORD reserved;
    DWORD variant;
};
constexpr SlotLayout LAYOUTS[] = { { 20, 12, 16 }, { 32, 24, 28 } };

struct Item {
    BYTE unknown[8];
    DWORD objectId;
    DWORD templateId;
};

/// What a slot of the UI shows; the object id lies elsewhere in 4.6.
struct Icon {
    BYTE unknown[8];
    int kind; // of the slot: inventory, quickbar and so on

    DWORD ObjectId(DWORD offset) const { return *(DWORD*)((BYTE*)this + offset); }
};

struct DropEvent {
    BYTE unknown[0x20];
    Icon* source;
    Icon* target;
};

/// Finds what a slot holds: an item by its object id or, if that is 0, the first one of the template.
using Resolve = Item* (*)(int type, DWORD templateId, DWORD objectId, int variant);
/// The first item of the template, whatever its object id.
using FindFirst = Item* (*)(void* inventory, DWORD templateId, int variant, int typeIndex);
using Drop = void* (*)(void* bar, DropEvent* event);
/// Copies what an icon of the bar shows to its slot, also when the slot is cleared.
using WriteSlot = void (*)(Icon* icon);
using Draw = void* (*)(void* bar, DWORD page, DWORD barIndex, DWORD redraw);
using Press = void* (*)(DWORD page, DWORD bar, DWORD key, DWORD unknown);
using Procedure = void (*)();
using Format = int (*)(wchar_t* text, size_t size, const wchar_t* format, ...);
using Scan = int (*)(const wchar_t* text, const wchar_t* format, ...);

Resolve s_resolve;
FindFirst s_findFirst;
Drop s_drop;
WriteSlot s_writeSlot;
Draw s_draw;
Press s_press;
Procedure s_load;
Procedure s_save;
Format s_format;
Scan* s_scan;
BYTE* s_slots;
SlotLayout s_layout;
DWORD s_iconObjectId;

struct Binding {
    DWORD templateId;
    DWORD objectId;

    bool operator==(const Binding&) const = default;
};
/// The bindings of the slots, void once the client puts something else in the slot.
Binding s_bound[SLOTS];
/// The bindings as they are in the client's quickbar option, which it reads the bar from anew at times, as after a change of the options.
Binding s_saved[SLOTS];

/// The drop being handled, null outside of it.
DropEvent* s_event;
/// The first slot written of two that change places, -1 before.
int s_swapped;

Slot& SlotAt(int i) {
    return *(Slot*)(s_slots + i * s_layout.size);
}

DWORD& Reserved(int i) {
    return *(DWORD*)(s_slots + i * s_layout.size + s_layout.reserved);
}

int& Variant(int i) {
    return *(int*)(s_slots + i * s_layout.size + s_layout.variant);
}

/// The template ids of weapons, armor and accessories, and of wings.
bool IsEquipment(DWORD templateId) {
    DWORD group = templateId / 1000000;
    return (group >= 100 && group <= 125) || group == 187;
}

bool IsBound(int i) {
    const Slot& slot = SlotAt(i);
    return s_bound[i].objectId && slot.type == TYPE_ITEM && slot.templateId == s_bound[i].templateId;
}

// While a function looks up the items of slots, the variant of a bound slot holds the index of the slot, which the functions that find the
// item get along with the template: that is how they tell the slot.
constexpr int TAG = 0x51B00000, TAG_MASK = ~0xFFF;
int s_variants[SLOTS];

void TagSlot(int i) {
    if (IsBound(i) && (Variant(i) & TAG_MASK) != TAG) {
        s_variants[i] = Variant(i);
        Variant(i) = TAG | i;
    }
}

/// Gives the slot its variant back and returns the slot's index, -1 for a variant that is one.
int Untag(int variant) {
    int i = variant & ~TAG_MASK;
    if ((variant & TAG_MASK) != TAG || i >= SLOTS || Variant(i) != variant) {
        return -1;
    }
    Variant(i) = s_variants[i];
    return i;
}

/// The server can give the id of a destroyed item to another one, hence the look at the template.
Item* FindBound(int i) {
    Item* item = s_resolve(TYPE_ITEM, s_bound[i].templateId, s_bound[i].objectId, Variant(i));
    return item && item->templateId == s_bound[i].templateId ? item : nullptr;
}

Item* ResolveHook(int type, DWORD templateId, DWORD objectId, int variant) {
    int i = Untag(variant);
    if (i >= 0) {
        return FindBound(i);
    }
    if (s_event && type == TYPE_ITEM && !objectId && IsEquipment(templateId)) {
        objectId = s_event->source->ObjectId(s_iconObjectId);
    }
    return s_resolve(type, templateId, objectId, variant);
}

Item* FindFirstHook(void* inventory, DWORD templateId, int variant, int typeIndex) {
    int i = Untag(variant);
    return i >= 0 ? FindBound(i) : s_findFirst(inventory, templateId, variant, typeIndex);
}

void* DrawHook(void* bar, DWORD page, DWORD barIndex, DWORD redraw) {
    for (int i = 0; i < SLOTS; i++) {
        TagSlot(i);
    }
    DropEvent* event = std::exchange(s_event, nullptr); // a drop draws the bar at its end, and the other slots are not what was dropped
    void* result = s_draw(bar, page, barIndex, redraw);
    s_event = event;
    for (int i = 0; i < SLOTS; i++) {
        Untag(Variant(i));
    }
    return result;
}

void* PressHook(DWORD page, DWORD bar, DWORD key, DWORD unknown) {
    if (page >= PAGES || bar >= BARS || key >= KEYS) {
        return s_press(page, bar, key, unknown);
    }
    int i = (page * BARS + bar) * KEYS + key;
    TagSlot(i);
    void* result = s_press(page, bar, key, unknown);
    Untag(Variant(i));
    return result;
}

void* DropHook(void* bar, DropEvent* event) {
    s_event = event && event->source && event->target ? event : nullptr;
    s_swapped = -1;
    void* result = s_drop(bar, event);
    s_event = nullptr;
    return result;
}

/// Lets the client write the slot of the icon and returns the slot's index, -1 if the icon has none. The client tells it only by setting
/// the reserved field.
int WriteAndFind(Icon* icon) {
    constexpr DWORD MARK = 0xFFFFFFFF;
    static DWORD reserved[SLOTS];
    for (int i = 0; i < SLOTS; i++) {
        reserved[i] = Reserved(i);
        Reserved(i) = MARK;
    }
    s_writeSlot(icon);
    int written = -1;
    for (int i = 0; i < SLOTS; i++) {
        if (Reserved(i) == MARK) {
            Reserved(i) = reserved[i];
        } else {
            written = i;
        }
    }
    return written;
}

void WriteSlotHook(Icon* icon) {
    int i = WriteAndFind(icon);
    if (i < 0) {
        return;
    }
    if (s_event && s_event->source->kind == s_event->target->kind) {
        // two slots of the bar change places: their bindings do as well, those of items not in the inventory too, whose icons have no id
        if (s_swapped >= 0) {
            std::swap(s_bound[s_swapped], s_bound[i]);
        }
        s_swapped = i;
        return;
    }
    const Slot& slot = SlotAt(i);
    bool bind = s_event && icon == s_event->target && slot.type == TYPE_ITEM && IsEquipment(slot.templateId);
    s_bound[i] = bind ? Binding{ slot.templateId, slot.objectId } : Binding{};
}

/// Reads the bar from the option, which clears the slots first.
void LoadHook() {
    s_load();
    memcpy(s_bound, s_saved, sizeof(s_bound));
    for (int i = 0; i < SLOTS; i++) {
        if (IsBound(i)) {
            SlotAt(i).objectId = 0;
        } else {
            s_bound[i] = {};
        }
    }
}

/// Stores the bar in the option. The client saves the option to the server once its own three numbers changed, so for a change of only a
/// binding the slot is stored with another template first.
void SaveHook() {
    int changed = -1;
    for (int i = 0; i < SLOTS; i++) {
        Binding binding = IsBound(i) ? s_bound[i] : Binding{};
        if (binding != s_saved[i] && SlotAt(i).type == TYPE_ITEM) {
            changed = i;
        }
        s_bound[i] = s_saved[i] = binding;
    }
    if (changed >= 0) {
        DWORD templateId = SlotAt(changed).templateId;
        SlotAt(changed).templateId = ~templateId;
        s_save();
        SlotAt(changed).templateId = templateId;
    }
    s_save();
}

int FormatEntry(wchar_t* text, size_t size, const wchar_t* format, DWORD slot, int type, DWORD id) {
    if (slot < SLOTS && type == TYPE_ITEM && s_saved[slot].objectId && s_saved[slot].templateId == id) {
        return s_format(text, size, L"<qb>%u %d %u %u</qb>", slot, type, id, s_saved[slot].objectId);
    }
    return s_format(text, size, format, slot, type, id);
}

int ScanEntry(const wchar_t* text, const wchar_t* format, DWORD* slot, int* type, DWORD* id) {
    int count = (*s_scan)(text, format, slot, type, id);
    if (count >= 3 && *slot < SLOTS) {
        DWORD ignored[3], objectId = 0;
        bool bound = (*s_scan)(text, L"%u %u %u %u", &ignored[0], &ignored[1], &ignored[2], &objectId) == 4 && *type == TYPE_ITEM && objectId;
        s_saved[*slot] = bound ? Binding{ *id, objectId } : Binding{};
    }
    return count;
}

struct Place {
    HMODULE game = nullptr;
    SlotLayout layout = {};
    DWORD iconObjectId = 0;
    BYTE* resolve = nullptr;
    BYTE* findFirst = nullptr;
    BYTE* drop = nullptr;
    BYTE* writeSlot = nullptr;
    BYTE* draw = nullptr;
    BYTE* press = nullptr;
    BYTE* load = nullptr;
    BYTE* save = nullptr;
    BYTE* slots = nullptr;
    BYTE* format = nullptr;
    BYTE* scan = nullptr;
    // the rel32 of the call that formats an entry of the bar and the displacement of the indirect call of swscanf that reads one
    CodePatch formatCall;
    CodePatch scanCall;
};

constexpr size_t MAX_BODY = 0x2000;

BYTE* CallTarget(BYTE* call) {
    return ResolveRip(call + 1, call + 5);
}

/// The functions that the body from start to end calls or jumps to, in the order of the calls; bytes that only look like one are left out.
std::vector<BYTE*> FindCallees(HMODULE game, BYTE* start, BYTE* end) {
    std::vector<BYTE*> callees;
    for (BYTE* p = start; p + 5 <= end; p++) {
        if (*p == 0xE8 || *p == 0xE9) {
            BYTE* target = CallTarget(p);
            if ((target < start || target >= end) && InModule(game, target, 1) && FunctionStart(target) == target) {
                callees.push_back(target);
            }
        }
    }
    return callees;
}

/// The one function that calls callee and uses the slots, relative to its own code or to the start of the module; nullptr if there are more.
BYTE* FindSlotUser(HMODULE game, const Place& place, BYTE* callee) {
    BYTE* found = nullptr;
    for (BYTE* call : FindAllCallsTo(game, callee)) {
        BYTE* function = FunctionStart(call);
        if (!function || function == place.load || function == found) {
            continue;
        }
        BYTE* end = FunctionBodyEnd(function, MAX_BODY);
        for (BYTE* p = function; p + 4 <= end; p++) {
            if (*(INT32*)p == place.slots - (BYTE*)game || ResolveRip(p, p + 4) == place.slots) {
                if (found) {
                    return nullptr;
                }
                found = function;
                break;
            }
        }
    }
    return found;
}

/// The bar's drop handler, which resolves an icon (rdi) by its template with an object id of 0, shows the item in the slot (rbx) and writes
/// the slot.
bool LocateDrop(HMODULE game, Place& place) {
    BYTE* resolve = FindPattern(game, "44 8B 8F ?? ?? 00 00 8B 97 ?? ?? 00 00 8B 8F ?? ?? 00 00 45 33 C0 E8");
    place.drop = resolve ? FunctionStart(resolve) : nullptr;
    if (!place.drop) {
        return false;
    }
    place.iconObjectId = *(DWORD*)(resolve + 15) - 4; // before the type
    place.resolve = CallTarget(resolve + 22);
    BYTE* end = FunctionBodyEnd(place.drop, MAX_BODY);
    for (BYTE* p = resolve + 27; p + 13 <= end; p++) {
        // mov rcx, rbx; call; mov reg, [bar]; mov dl, 1
        if (memcmp(p, "\x48\x8B\xCB\xE8", 4) == 0 && p[9] == 0x8B && memcmp(p + 11, "\xB2\x01", 2) == 0) {
            place.writeSlot = CallTarget(p + 3);
            return true;
        }
    }
    return false;
}

/// Of the functions that use the bar's option, the one that the drop handler ends with stores the bar and the one that clears all slots
/// reads it.
bool LocateLoadAndSave(HMODULE game, Place& place) {
    constexpr wchar_t OPTION[] = L"\0quickbar_option_ex";
    BYTE* option = FindBytes(game, OPTION, sizeof(OPTION));
    if (!option) {
        return false;
    }
    std::vector<BYTE*> callees = FindCallees(game, place.drop, FunctionBodyEnd(place.drop, MAX_BODY));
    for (BYTE* lea : FindAllLeasTo(game, option + sizeof(wchar_t))) {
        BYTE* function = FunctionStart(lea);
        if (!function) {
            continue;
        }
        if (std::find(callees.begin(), callees.end(), function) != callees.end()) {
            place.save = function;
        }
        for (const SlotLayout& layout : LAYOUTS) {
            BYTE clear[6] = { 0x41, 0xB8 }; // mov r8d, size
            *(DWORD*)(clear + 2) = SLOTS * layout.size;
            // in 4.x the size comes after the slots, lea rcx, [slots]
            for (BYTE* p = function; p < function + 0x60; p++) {
                if (memcmp(p, "\x48\x8D\x0D", 3) == 0 && std::search(p - 8, p + 16, clear, clear + sizeof(clear)) != p + 16) {
                    place.load = function;
                    place.slots = ResolveRip(p + 3, p + 7);
                    place.layout = layout;
                }
            }
        }
    }
    return place.save && place.load && place.save != place.load;
}

/// The option's way to and from the XML that the game server keeps.
bool LocateEntries(HMODULE game, Place& place) {
    BYTE* entry = FindStringLea(game, L"<qb>%d %d %d</qb>");
    // lea rcx, [rsp + text]; mov edx, 128; call
    if (!entry || memcmp(entry + 7, "\x48\x8D\x4C\x24", 4) != 0 || memcmp(entry + 12, "\xBA\x80\x00\x00\x00\xE8", 6) != 0) {
        return false;
    }
    place.format = CallTarget(entry + 17);
    place.formatCall = ExpectBytes(entry + 18, 4);
    BYTE* scan = FindStringLea(game, L"%u %u %u");
    if (!scan) {
        return false;
    }
    for (BYTE* p = scan + 7; p < scan + 0x40; p++) {
        if (p[0] == 0xFF && p[1] == 0x15) {
            place.scan = ResolveRip(p + 2, p + 6);
            place.scanCall = ExpectBytes(p + 2, 4);
            return InModule(game, place.scan, sizeof(void*));
        }
    }
    return false;
}

Place Locate(HMODULE game) {
    Place place;
    if (!LocateDrop(game, place) || !LocateLoadAndSave(game, place) || !LocateEntries(game, place)) {
        return place;
    }
    // the function that resolves a slot ends with the search by the template
    std::vector<BYTE*> callees = FindCallees(game, place.resolve, FunctionBodyEnd(place.resolve, MAX_BODY));
    if (callees.empty()) {
        return place;
    }
    place.findFirst = callees.back();
    place.draw = FindSlotUser(game, place, place.resolve);
    place.press = FindSlotUser(game, place, place.findFirst);
    if (place.draw && place.press) {
        place.game = game;
    }
    return place;
}

void Apply(const Place& place) {
    if (!place.game) {
        ModsLog("quickbar item: functions of the quickbar not found");
        ReportStatus(InstallStatus::NotFound);
        return;
    }
    // the call of the formatting function reaches the mod by a jump within 2 GB, the one of swscanf by a pointer
    constexpr size_t NEAR_SIZE = 0x1000;
    BYTE* jump = (BYTE*)AllocateNear(place.game, NEAR_SIZE);
    if (!jump) {
        ModsLog("quickbar item: no memory near Game.dll");
        ReportStatus(InstallStatus::PatchFailed);
        return;
    }
    memcpy(jump, "\xFF\x25\x00\x00\x00\x00", 6); // jmp [rip]
    *(void**)(jump + 6) = (void*)FormatEntry;
    BYTE* scan = jump + 16;
    *(void**)scan = (void*)ScanEntry;
    DWORD oldProtect;
    if (!VirtualProtect(jump, NEAR_SIZE, PAGE_EXECUTE_READ, &oldProtect)) {
        ReportStatus(InstallStatus::PatchFailed);
        return;
    }
    s_layout = place.layout;
    s_iconObjectId = place.iconObjectId;
    s_slots = place.slots;
    s_format = (Format)place.format;
    s_scan = (Scan*)place.scan;
    s_resolve = (Resolve)place.resolve;
    s_findFirst = (FindFirst)place.findFirst;
    s_drop = (Drop)place.drop;
    s_writeSlot = (WriteSlot)place.writeSlot;
    s_draw = (Draw)place.draw;
    s_press = (Press)place.press;
    s_load = (Procedure)place.load;
    s_save = (Procedure)place.save;
    AttachHook((PVOID*)&s_resolve, (PVOID)ResolveHook);
    AttachHook((PVOID*)&s_findFirst, (PVOID)FindFirstHook);
    AttachHook((PVOID*)&s_drop, (PVOID)DropHook);
    AttachHook((PVOID*)&s_writeSlot, (PVOID)WriteSlotHook);
    AttachHook((PVOID*)&s_draw, (PVOID)DrawHook);
    AttachHook((PVOID*)&s_press, (PVOID)PressHook);
    AttachHook((PVOID*)&s_load, (PVOID)LoadHook);
    AttachHook((PVOID*)&s_save, (PVOID)SaveHook);
    bool done = RedirectOperand(place.scanCall, (const float*)scan);
    done &= RedirectOperand(place.formatCall, (const float*)jump);
    if (!done) {
        ReportStatus(InstallStatus::PatchFailed);
    }
    ModsLog("quickbar item: slots of %lu bytes at %p, drop at %p, draw at %p, key at %p, load at %p, save at %p", place.layout.size,
        place.slots, place.drop, place.draw, place.press, place.load, place.save);
}

} // namespace

void InstallQuickbarItem(HMODULE game) {
    LocateThenApply(game, Locate, Apply);
}
