#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string>
#include "mods_log.h"

// DXVK keeps its shader cache in %LOCALAPPDATA%\dxvk, in a pair of files named after the client's executable, and opens them for itself
// alone: a second client finds them in use and runs without a cache, so it compiles every shader again in every session. Each client
// running at once takes a slot of its own instead, the first free one, held by a named mutex for as long as it runs: the first client
// keeps DXVK's own folder, the second gets dxvk\aion-2, the third dxvk\aion-3, through DXVK_SHADER_CACHE_PATH, which DXVK reads when
// it creates its cache. A slot comes back to the next client with the same number, cache and all.
//
// A slot in use cannot be read, so the caches are evened out when a client starts, before its DXVK opens its own: it takes the largest
// cache of a slot nobody uses when that is larger than its own, then gives its cache to every free slot with a smaller one, the next
// slot included even before it was ever used, so that a second client starts warm the first time.

namespace {

constexpr int MAX_SLOTS = 32;

std::wstring SlotFolder(const std::wstring& base, int slot) {
    return slot == 1 ? base : base + L"\\aion-" + std::to_wstring(slot);
}

/// The mutex of the slot when no other client holds it, or null.
HANDLE HoldSlot(int slot) {
    wchar_t name[64];
    swprintf_s(name, L"Local\\aion-dxvk-cache-slot-%d", slot);
    HANDLE mutex = CreateMutexW(nullptr, FALSE, name);
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mutex);
        return nullptr;
    }
    return mutex;
}

/// Takes the slot when no other client holds it; the mutex stays open for the life of the process.
bool TakeSlot(int slot) {
    return HoldSlot(slot) != nullptr;
}

bool SlotInUse(int slot) {
    wchar_t name[64];
    swprintf_s(name, L"Local\\aion-dxvk-cache-slot-%d", slot);
    HANDLE mutex = OpenMutexW(SYNCHRONIZE, FALSE, name);
    if (mutex) {
        CloseHandle(mutex);
        return true;
    }
    return false;
}

/// The name DXVK gives the cache of this executable: FNV-1a of the UTF-8 path from its last separator on (dxvk_shader_cache.cpp), so
/// \aion.bin for every client.
std::wstring CacheName() {
    wchar_t exe[MAX_PATH];
    DWORD length = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return L"";
    }
    char utf8[MAX_PATH * 3];
    int bytes = WideCharToMultiByte(CP_UTF8, 0, exe, (int)length, utf8, sizeof(utf8), nullptr, nullptr);
    int start = bytes;
    while (start > 0 && utf8[start - 1] != '\\' && utf8[start - 1] != '/') {
        start--;
    }
    if (start > 0) {
        start--;
    }
    unsigned long long hash = 0xCBF29CE484222325ull;
    for (int i = start; i < bytes; i++) {
        hash = (hash ^ (unsigned char)utf8[i]) * 0x100000001B3ull;
    }
    wchar_t name[32];
    swprintf_s(name, L"%016llx", hash);
    return name;
}

long long FileSize(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
        return -1;
    }
    return ((long long)data.nFileSizeHigh << 32) | data.nFileSizeLow;
}

/// Copies the pair of cache files from one folder to another through temporary files, so that a failure leaves the target as it was.
bool CopyFiles(const std::wstring& from, const std::wstring& to, const std::wstring& name) {
    const wchar_t* suffixes[] = { L".dxvk.bin", L".dxvk.lut" };
    for (const wchar_t* suffix : suffixes) {
        if (!CopyFileW((from + L"\\" + name + suffix).c_str(), (to + L"\\" + name + suffix + L".tmp").c_str(), FALSE)) {
            DeleteFileW((to + L"\\" + name + L".dxvk.bin.tmp").c_str());
            return false;
        }
    }
    for (const wchar_t* suffix : suffixes) {
        if (!MoveFileExW((to + L"\\" + name + suffix + L".tmp").c_str(), (to + L"\\" + name + suffix).c_str(), MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW((to + L"\\" + name + L".dxvk.bin.tmp").c_str());
            DeleteFileW((to + L"\\" + name + L".dxvk.lut.tmp").c_str());
            return false;
        }
    }
    return true;
}

/// Copies the cache of a free slot to this client's or the other way, holding the free slot meanwhile: a client starting at the same time
/// then takes another slot instead of opening the pair halfway through the copy, or copying into it too. False if the slot is in use.
bool CopyCache(int freeSlot, const std::wstring& from, const std::wstring& to, const std::wstring& name, bool& copied) {
    HANDLE hold = HoldSlot(freeSlot);
    if (!hold) {
        return false;
    }
    copied = CopyFiles(from, to, name);
    CloseHandle(hold);
    return true;
}

} // namespace

void ChooseDxvkCacheSlot() {
    wchar_t value[MAX_PATH];
    if (GetEnvironmentVariableW(L"DXVK_SHADER_CACHE_PATH", value, MAX_PATH) > 0) {
        ModsLog("dxvk cache: DXVK_SHADER_CACHE_PATH set, left as it is");
        return;
    }
    DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", value, MAX_PATH);
    if (length == 0 || length >= MAX_PATH - 16) {
        return;
    }
    std::wstring base = std::wstring(value) + L"\\dxvk";
    int slot = 1;
    while (slot <= MAX_SLOTS && !TakeSlot(slot)) {
        slot++;
    }
    if (slot > MAX_SLOTS) {
        ModsLog("dxvk cache: all %d slots in use, DXVK's own folder", MAX_SLOTS);
        return;
    }
    std::wstring folder = SlotFolder(base, slot);
    CreateDirectoryW(base.c_str(), nullptr);
    CreateDirectoryW(folder.c_str(), nullptr);
    std::wstring name = CacheName();
    if (!name.empty()) {
        auto size = [&](int other) { return FileSize(SlotFolder(base, other) + L"\\" + name + L".dxvk.bin"); };
        long long own = size(slot);
        int best = 0;
        long long bestSize = own;
        for (int other = 1; other <= MAX_SLOTS; other++) {
            long long otherSize = other == slot ? -1 : size(other);
            if (otherSize > bestSize && !SlotInUse(other)) {
                best = other;
                bestSize = otherSize;
            }
        }
        bool copied = false;
        if (best && CopyCache(best, SlotFolder(base, best), folder, name, copied)) {
            ModsLog("dxvk cache: %s the cache of slot %d (%lld bytes, own %lld)", copied ? "took" : "could not take", best, bestSize, own);
            if (copied) {
                own = bestSize;
            }
        }
        for (int other = 1; other <= MAX_SLOTS && own > 0; other++) {
            if (other == slot || (other != slot + 1 && GetFileAttributesW(SlotFolder(base, other).c_str()) == INVALID_FILE_ATTRIBUTES)) {
                continue;
            }
            bool given = false;
            if (size(other) < own) {
                CreateDirectoryW(SlotFolder(base, other).c_str(), nullptr);
                if (CopyCache(other, folder, SlotFolder(base, other), name, given)) {
                    ModsLog("dxvk cache: %s slot %d its cache (%lld bytes)", given ? "gave" : "could not give", other, own);
                }
            }
        }
    }
    if (slot > 1) {
        SetEnvironmentVariableW(L"DXVK_SHADER_CACHE_PATH", folder.c_str());
    }
    ModsLog("dxvk cache: slot %d, %ls", slot, folder.c_str());
}
