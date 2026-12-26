#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include "mods_log.h"

// DXVK keeps its shader cache in %LOCALAPPDATA%\dxvk, in a pair of files named after the client's executable, and opens them for itself
// alone: a second client finds them in use and runs without a cache, so it compiles every shader again in every session. Each client
// running at once takes a slot of its own instead, the first free one, held by a named mutex for as long as it runs: the first client
// keeps DXVK's own folder, the second gets dxvk\aion-2, the third dxvk\aion-3, through DXVK_SHADER_CACHE_PATH, which DXVK reads when
// it creates its cache. A slot comes back to the next client with the same number, cache and all.
//
// A slot in use cannot be read, so the caches are evened out when a client starts, before its DXVK opens its own: it takes the largest
// compatible cache of a slot nobody uses when that is larger than its own, then gives its cache to every free slot with a smaller one, the next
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
        return GetLastError() == ERROR_FILE_NOT_FOUND ? -1 : 0;
    }
    return ((long long)data.nFileSizeHigh << 32) | data.nFileSizeLow;
}

/// An existing slot keeps its own version, even if a different build left a larger cache in another slot. Otherwise
/// DXVK discards the copied cache on every launch after an update. Only a new slot can be seeded without a version.
struct Cache {
    long long bytes; // -1 without a binary
    std::string version;

    bool CanReplace(const Cache& other) const {
        return bytes > 0 && bytes > other.bytes && !version.empty() && (other.bytes == -1 || version == other.version);
    }
};

Cache ReadCache(const std::wstring& path) {
    long long bytes = FileSize(path + L".dxvk.bin");
    if (bytes == -1) {
        return { -1, {} }; // a LUT alone, as an interrupted copy leaves it, is of no use to DXVK
    }
    std::wstring lut = path + L".dxvk.lut";
    HANDLE file = CreateFileW(lut.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return { 0, {} };
    }
    // The LUT starts with "DXVK", a 16-bit length and DXVK_VERSION.
    char header[6 + 128];
    DWORD read;
    bool ok = ReadFile(file, header, sizeof(header), &read, nullptr) && read >= 6 && !memcmp(header, "DXVK", 4);
    CloseHandle(file);
    if (!ok) {
        return { 0, {} };
    }
    WORD length;
    memcpy(&length, header + 4, sizeof(length));
    return { bytes, read >= 6u + length ? std::string(header + 6, length) : std::string() };
}

/// Keep the old binary until its matching LUT has been replaced as well.
bool PublishCache(const std::wstring& bin, const std::wstring& lut) {
    std::wstring backup = bin + L".bak";
    // a backup left by a client that was killed here must not block every later copy
    bool hadBin = MoveFileExW(bin.c_str(), backup.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
    if (!hadBin && GetLastError() != ERROR_FILE_NOT_FOUND) {
        return false;
    }
    bool installed = MoveFileW((bin + L".tmp").c_str(), bin.c_str()) != FALSE;
    if (installed && MoveFileExW((lut + L".tmp").c_str(), lut.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        if (hadBin) {
            DeleteFileW(backup.c_str());
        }
        return true;
    }
    if (hadBin) {
        if (!MoveFileExW(backup.c_str(), bin.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            ModsLog("dxvk cache: could not restore %ls from %ls (error %lu)", bin.c_str(), backup.c_str(), GetLastError());
        }
    } else if (installed) {
        DeleteFileW(bin.c_str());
    }
    return false;
}

bool CopyFiles(const std::wstring& from, const std::wstring& to) {
    std::wstring bin = to + L".dxvk.bin", lut = to + L".dxvk.lut";
    if (CopyFileW((from + L".dxvk.bin").c_str(), (bin + L".tmp").c_str(), FALSE)
        && CopyFileW((from + L".dxvk.lut").c_str(), (lut + L".tmp").c_str(), FALSE) && PublishCache(bin, lut)) {
        return true;
    }
    DeleteFileW((bin + L".tmp").c_str());
    DeleteFileW((lut + L".tmp").c_str());
    return false;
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
        using SlotLock = std::unique_ptr<void, decltype(&CloseHandle)>;
        std::wstring ownPath = folder + L"\\" + name;
        Cache own = ReadCache(ownPath);
        int best = 0;
        Cache largest = own;
        SlotLock bestSlot(nullptr, CloseHandle);
        // Keep the chosen slot locked between the version check and the copy.
        for (int other = 1; other <= MAX_SLOTS; other++) {
            std::wstring path = SlotFolder(base, other) + L"\\" + name;
            if (other == slot || FileSize(path + L".dxvk.bin") <= max(0LL, largest.bytes)) {
                continue;
            }
            SlotLock hold(HoldSlot(other), CloseHandle);
            if (hold) {
                Cache candidate = ReadCache(path);
                if (candidate.bytes > largest.bytes && candidate.CanReplace(own)) {
                    bestSlot = std::move(hold);
                    best = other;
                    largest = candidate;
                }
            }
        }
        if (bestSlot) {
            bool copied = CopyFiles(SlotFolder(base, best) + L"\\" + name, ownPath);
            bestSlot.reset();
            ModsLog("dxvk cache: %s the cache of slot %d (%lld bytes, own %lld)", copied ? "took" : "could not take", best, largest.bytes, own.bytes);
            if (copied) {
                own = largest;
            }
        }
        for (int other = 1; other <= MAX_SLOTS && own.bytes > 0; other++) {
            std::wstring target = SlotFolder(base, other);
            if (other == slot || (other != slot + 1 && GetFileAttributesW(target.c_str()) == INVALID_FILE_ATTRIBUTES)) {
                continue;
            }
            SlotLock hold(HoldSlot(other), CloseHandle);
            if (hold) {
                CreateDirectoryW(target.c_str(), nullptr);
                std::wstring path = target + L"\\" + name;
                if (own.CanReplace(ReadCache(path))) {
                    bool given = CopyFiles(ownPath, path);
                    ModsLog("dxvk cache: %s slot %d its cache (%lld bytes)", given ? "gave" : "could not give", other, own.bytes);
                }
            }
        }
    }
    if (slot > 1) {
        SetEnvironmentVariableW(L"DXVK_SHADER_CACHE_PATH", folder.c_str());
    }
    ModsLog("dxvk cache: slot %d, %ls", slot, folder.c_str());
}
