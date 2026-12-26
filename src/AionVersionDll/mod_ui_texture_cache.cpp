#include "mods.h"
#include "module_load.h"
#include <atomic>
#include <cstring>
#include <intrin.h>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

// Cache the renderer texture, leaving UVs, the previous binding and failed loads to the client.
// Widgets sharing an atlas can then reuse one entry even when their source rectangles differ.
namespace {

using LoadTexture = void* (*)(void*, const char*, UINT64, UINT64, BYTE, float, float, INT32, INT32, UINT64);
using ReleaseTexture = void (*)(void*, int);

constexpr size_t MAX_ENTRIES = 1536;

LoadTexture s_load;
ReleaseTexture s_release;
std::atomic<HMODULE> s_game;
std::atomic<bool> s_ready;

struct Stats {
    size_t hits = 0;
    size_t misses = 0;
    size_t bypassed = 0;
};

std::mutex s_mutex;
void* s_renderer;
std::unordered_map<std::string, void*> s_textures;
std::unordered_set<int> s_ids;
Stats s_stats;

bool IsUiPath(std::string_view path) {
    if (path.starts_with("l10n/")) {
        path.remove_prefix(5);
        size_t slash = path.find('/');
        if (!slash || slash == path.npos) {
            return false;
        }
        path.remove_prefix(slash + 1);
    }
    for (std::string_view dir : { "textures/ui/", "textures/gatha/", "data/skills/", "data/items/", "data/pet/", "data/func_pet/",
             "data/housing/icon_" }) {
        if (path.starts_with(dir) && path.size() > dir.size()) {
            return true;
        }
    }
    return false;
}

template <class T>
void Append(std::string& key, const T& value) {
    key.append(reinterpret_cast<const char*>(&value), sizeof(value));
}

std::string TextureKey(const char* path, UINT64 flags, UINT64 options, BYTE mode, float u, float v, INT32 a, INT32 b, UINT64 extra) {
    if (!path || !*path) {
        return {};
    }
    std::string key;
    key.reserve(strlen(path) + 1 + sizeof(flags) + sizeof(options) + sizeof(mode) + sizeof(u) + sizeof(v) + sizeof(a) + sizeof(b) + sizeof(extra));
    for (; *path; ++path) {
        char c = *path;
        if (c == '\\') {
            c = '/';
        } else if (c >= 'A' && c <= 'Z') {
            c += 'a' - 'A';
        }
        key.push_back(c);
    }
    if (!IsUiPath(key) || key.find("/../") != key.npos) {
        return {};
    }
    key.push_back('\0');
    Append(key, flags);
    Append(key, options);
    Append(key, mode);
    Append(key, u);
    Append(key, v);
    Append(key, a);
    Append(key, b);
    Append(key, extra);
    return key;
}

int ValidTextureId(void* texture) {
    if (!texture) {
        return -1;
    }
    auto table = *static_cast<void***>(texture);
    using IsValid = bool (*)(void*);
    using GetId = int (*)(void*);
    // The client checks this before accepting a non-null texture from the loader.
    if (!reinterpret_cast<IsValid>(table[0x78 / sizeof(void*)])(texture)) {
        return -1;
    }
    return reinterpret_cast<GetId>(table[0x40 / sizeof(void*)])(texture);
}

void* Load(void* renderer, const char* path, UINT64 flags, UINT64 options, BYTE mode, float u, float v, INT32 a, INT32 b, UINT64 extra) {
    auto original = [&] { return s_load(renderer, path, flags, options, mode, u, v, a, b, extra); };
    HMODULE game = s_game.load();
    if (!game || !s_ready || !InModule(game, _ReturnAddress(), 1)) {
        return original();
    }
    std::string key = TextureKey(path, flags, options, mode, u, v, a, b, extra);
    if (key.empty()) {
        return original();
    }
    bool admit = false;
    {
        std::lock_guard lock(s_mutex);
        if (!s_renderer || renderer == s_renderer) {
            auto found = s_textures.find(key);
            if (found != s_textures.end()) {
                ++s_stats.hits;
                return found->second;
            }
            // Evicting a texture would invalidate the IDs still held by widgets.
            admit = s_textures.size() < MAX_ENTRIES;
        }
        if (admit) {
            ++s_stats.misses;
        } else {
            ++s_stats.bypassed;
        }
    }
    // The renderer can itself release textures. Never call it with the cache locked.
    void* texture = original();
    if (admit) {
        int id = ValidTextureId(texture);
        if (id > 0) {
            std::lock_guard lock(s_mutex);
            if ((!s_renderer || renderer == s_renderer) && s_textures.size() < MAX_ENTRIES && s_textures.emplace(std::move(key), texture).second) {
                s_renderer = renderer;
                s_ids.insert(id);
            }
        }
    }
    return texture;
}

void Release(void* renderer, int id) {
    if (s_ready) {
        std::lock_guard lock(s_mutex);
        if (renderer == s_renderer && s_ids.contains(id)) {
            return;
        }
    }
    s_release(renderer, id);
}

struct Place {
    CodePatch load;
    CodePatch release;
};

// 4.6 has one fewer method before ReleaseTexture. Check the method itself as well as its distance from LoadTexture.
bool IsRelease(HMODULE module, const BYTE* method) {
    static constexpr BYTE RELEASE4[] = { 0x48, 0x83, 0xec, 0x38, 0x85, 0xd2, 0x48, 0x89, 0x6c, 0x24, 0x48, 0x48, 0x89, 0x7c, 0x24, 0x58, 0x8b, 0xfa };
    static constexpr BYTE RELEASE5[] = { 0x48, 0x89, 0x6c, 0x24, 0x20, 0x57, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8b, 0x05 };
    return InModule(module, method, 8 + sizeof(RELEASE5)) && (!memcmp(method, RELEASE4, sizeof(RELEASE4))
        || (!memcmp(method, "\x85\xd2\x0f\x84", 4) && !memcmp(method + 8, RELEASE5, sizeof(RELEASE5))));
}

Place Locate(HMODULE module) {
    BYTE* load = FindPattern(module, "40 53 48 83 EC 50 80 B9 ?? ?? ?? ?? 03 48 8B D9 75 ?? 48 8B 81");
    if (!load) {
        return {};
    }
    auto base = reinterpret_cast<BYTE*>(module);
    // Some offline images have been mapped at a different address without relocating their absolute table entries.
    auto address = reinterpret_cast<UINT_PTR>(module);
    auto refs = FindAllBytes(module, &load, sizeof(load));
    if (g_dryRun && refs.empty()) {
        auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
        address = nt->OptionalHeader.ImageBase;
        UINT_PTR preferred = address + (load - base);
        refs = FindAllBytes(module, &preferred, sizeof(preferred));
    }
    Place place;
    size_t matches = 0;
    for (BYTE* slot : refs) {
        if (reinterpret_cast<UINT_PTR>(slot) % sizeof(void*)) {
            continue;
        }
        for (size_t distance : { 0x680 - 0x3a0, 0x688 - 0x3a0 }) {
            if (!InModule(module, slot, distance + sizeof(void*))) {
                continue;
            }
            BYTE* release = slot + distance;
            UINT_PTR offset = *reinterpret_cast<UINT_PTR*>(release) - address;
            if (offset >= ModuleImageSize(module) || !IsRelease(module, base + offset)) {
                continue;
            }
            place = { ExpectBytes(slot, sizeof(void*)), ExpectBytes(release, sizeof(void*)) };
            ++matches;
        }
    }
    ReportSearch(matches);
    return matches == 1 ? place : Place{};
}

void Apply(const Place& place) {
    if (!place.load) {
        ModsLog("UI texture cache: no unique LoadTexture and ReleaseTexture pair");
        return;
    }
    // Publish both originals before either replacement. Until both writes succeed the hooks pass everything through.
    memcpy(&s_load, place.load.expected, sizeof(s_load));
    memcpy(&s_release, place.release.expected, sizeof(s_release));
    ReleaseTexture release = Release;
    LoadTexture load = Load;
    if (!ApplyPatch(place.release, &release)) {
        return;
    }
    if (!ApplyPatch(place.load, &load)) {
        CodePatch restore = place.release;
        memcpy(restore.expected, &release, sizeof(release));
        ApplyPatch(restore);
        return;
    }
    s_ready = !g_dryRun;
    ModsLog("UI texture cache: LoadTexture %p, ReleaseTexture %p, limit %zu", s_load, s_release, MAX_ENTRIES);
}

} // namespace

void InstallUiTextureCache() {
    OnModuleLoad(L"Game.dll", [](HMODULE game) { s_game = game; }, true);
    OnModuleLoad(L"XRenderD3D9.dll", [](HMODULE module) {
        InstallScope scope("ui_texture_cache");
        LocateThenApply(module, Locate, Apply);
    }, true);
}

void LogUiTextureCacheStats() {
    if (!s_ready) {
        return;
    }
    Stats stats;
    size_t keys, ids;
    {
        std::lock_guard lock(s_mutex);
        stats = s_stats;
        s_stats = {};
        keys = s_textures.size();
        ids = s_ids.size();
    }
    ModsLog("UI texture cache: %zu hits, %zu misses, %zu bypassed, %zu entries, %zu texture IDs",
        stats.hits, stats.misses, stats.bypassed, keys, ids);
}
