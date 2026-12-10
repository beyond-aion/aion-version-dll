#ifndef AION_CODE_PATCH
#define AION_CODE_PATCH
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <vector>
#include "install_report.h"

// Searching and changing the x64 code of the client's modules, for the fixes and the mods alike.

/// Finds an IDA-style byte pattern ("48 8B ?? 05") in the given module's image, returns nullptr if missing or not unique. count, if given,
/// gets the number of matches, which tells a pattern gone stale (0) from one grown too loose (2 or more); the latter is logged.
BYTE* FindPattern(HMODULE module, const char* pattern, size_t* count = nullptr);
std::vector<BYTE*> FindAllPatterns(HMODULE module, const char* pattern);

/// Finds the first occurrence of exact bytes in the module's image.
BYTE* FindBytes(HMODULE module, const void* bytes, size_t length);

/// All occurrences of exact bytes in the module's image, in address order.
std::vector<BYTE*> FindAllBytes(HMODULE module, const void* bytes, size_t length);

/// The first RIP-relative mov or lea loading target anywhere in the module's image.
BYTE* FindRipLoad(HMODULE module, const void* target);

/// Finds the instruction starting with the given opcode bytes whose RIP-relative operand, ending the instruction, points at target.
BYTE* FindRipReference(HMODULE module, const char* opcode, int length, const void* target);

bool InModule(HMODULE module, const void* address, size_t size);

/// The function the module exports by that name, read from its export table, so that it works for an image modcheck put in place as well
/// as for a module of the loader; nullptr for a missing or forwarded one.
BYTE* FindExport(HMODULE module, const char* name);

/// Finds a RIP-relative lea (any register) that loads target.
BYTE* FindLeaTo(HMODULE module, const void* target);

/// All RIP-relative leas (any register) that load target, in address order.
std::vector<BYTE*> FindAllLeasTo(HMODULE module, const void* target);

/// The one RIP-relative lea that loads a text: the bytes are found at their first occurrence and the lea loads them from skip on (a zero
/// before the text keeps it from matching the end of a longer string; a length without the terminating zero lets it go on). nullptr
/// when the text is missing or loaded from more than one place, which counts and logs as ambiguous, where FindLeaTo takes the first.
BYTE* FindStringLea(HMODULE module, const void* bytes, size_t length, size_t skip = 0);

/// The same for a string constant with its terminating zero.
template <typename Char, size_t N>
BYTE* FindStringLea(HMODULE module, const Char (&text)[N]) {
    return FindStringLea(module, text, sizeof(text));
}

/// The function whose code loads the text, from one place or several in it; nullptr, counted and logged as ambiguous, when several
/// functions load it.
BYTE* FindFunctionByString(HMODULE module, const void* bytes, size_t length, size_t skip = 0);

template <typename Char, size_t N>
BYTE* FindFunctionByString(HMODULE module, const Char (&text)[N]) {
    return FindFunctionByString(module, text, sizeof(text));
}

/// Finds a direct call (E8 rel32) to target.
BYTE* FindCallTo(HMODULE module, const void* target);

/// All direct calls (E8 rel32) to target, in address order.
std::vector<BYTE*> FindAllCallsTo(HMODULE module, const void* target);

/// Start of the function containing address, following chained unwind entries back to the primary one.
BYTE* FunctionStart(const void* address);

/// End of the primary unwind range of the function starting at start.
BYTE* FunctionEnd(const void* start);

/// End of the whole body of the function starting at start, which can be split into chained unwind ranges: where the code of another
/// function begins, at most maxSize bytes on.
BYTE* FunctionBodyEnd(BYTE* start, size_t maxSize);

/// Whether a packer sent the calls of the module to imported functions through stubs of its own.
bool HasImportStubs(HMODULE module);

/// Points the calls a packer sent through stubs of its own back at the functions they call. Starts threads, so not under the loader lock.
void RestoreImportCalls(HMODULE module);

/// Overwrites code or read-only data.
bool PatchMemory(void* at, const void* value, size_t size);

/// A change found by a search: where, the bytes the search saw there and the bytes to put instead.
struct CodePatch {
    static constexpr size_t MAX_SIZE = 48;
    BYTE* at = nullptr;
    size_t size = 0;
    BYTE expected[MAX_SIZE] = {};
    BYTE value[MAX_SIZE] = {};

    explicit operator bool() const { return at != nullptr; }
};

/// Plans a change of the bytes at at to value, keeping the bytes there now. Only reads, so it belongs to a search.
CodePatch PlanPatch(BYTE* at, const void* value, size_t size);

/// Keeps the bytes at at for a change whose value the setting decides later; the search stays the same whatever mods.ini says.
CodePatch ExpectBytes(BYTE* at, size_t size);

/// Writes a planned change if the bytes there are still the ones the search saw; otherwise, as when DXVK, an overlay or another mod changed
/// them meanwhile, logs it and counts the change as failed.
bool ApplyPatch(const CodePatch& patch);

/// The same with the value given now, for a place kept by ExpectBytes.
bool ApplyPatch(const CodePatch& place, const void* value);

/// Installs a fix or mod split into its search, which only reads the client, and its change, which uses only what the search found.
template <typename Place>
void LocateThenApply(HMODULE module, Place (*locate)(HMODULE module), void (*apply)(const Place& place)) {
    Place place;
    {
        LocatePhase phase;
        place = locate(module);
    }
    apply(place);
}

/// Memory for values that RIP-relative operands in the module read, which has to lie within 2 GB of it; nullptr when there is none.
float* AllocateNear(HMODULE module, size_t size);

/// Points the 32-bit displacement of a RIP-relative operand, kept by ExpectBytes, at value; the instruction ends 4 bytes after it.
bool RedirectOperand(const CodePatch& displacement, const float* value);

/// Resolves the target of a RIP-relative operand whose 32-bit displacement starts at dispAt and whose instruction ends at nextInsn.
inline BYTE* ResolveRip(BYTE* dispAt, BYTE* nextInsn) {
    return nextInsn + *(INT32*)dispAt;
}

#endif
