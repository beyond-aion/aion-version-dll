#include <algorithm>
#include <cstring>
#include <string>
#include <shlobj.h>
#include <shlwapi.h>
#pragma comment(lib, "Shlwapi.lib")
#include <detours/detours.h>
#include "install_report.h"
#include "module_load.h"
#include "mods_log.h"

typedef HRESULT(WINAPI* PFN_D3DXCompileShader)(LPCSTR, UINT, const void*, void*, LPCSTR, LPCSTR, DWORD, void**, void**, void**);
static PFN_D3DXCompileShader real_D3DXCompileShader = nullptr;

// The client compiles its shaders from HLSL on the rendering thread, one frame each, and keeps what it compiled in Shaders\Cache. It
// deletes that cache when it starts after a run that did not close normally (a crash, a killed process): aion.bin removes
// sc_renew_local.dat while it runs and finds it missing the next time. The whole cache is compiled again then, 300 shaders and more
// at the login screen and in the first minutes of play, each a long frame. Every compiled shader is therefore also kept here, in
// Shaders\Cache\vdll, under a hash of what was compiled; the client's cache can be deleted, this one stays, and a shader found here
// costs a file read instead of a compile. [Debug] ShaderCacheVerify=1 compiles every shader found here as well and logs a difference.

struct ID3DXBufferLite : IUnknown {
    virtual LPVOID STDMETHODCALLTYPE GetBufferPointer() = 0;
    virtual DWORD STDMETHODCALLTYPE GetBufferSize() = 0;
};
typedef HRESULT(WINAPI* PFN_D3DXCreateBuffer)(DWORD, ID3DXBufferLite**);
typedef HRESULT(WINAPI* PFN_D3DXGetShaderConstantTable)(const DWORD*, void**);
static PFN_D3DXCreateBuffer s_createBuffer;
static PFN_D3DXGetShaderConstantTable s_getConstantTable;
static std::wstring s_cacheDir;
static DWORD s_compilerStamp;
static bool s_verify;
static unsigned s_hits, s_misses;

static constexpr DWORD CACHE_MAGIC = 0x31435356; // "VSC1"

struct CacheHeader {
    DWORD magic;
    DWORD sourceLength;
    unsigned long long check; // a second hash of the same input, against a collision of the first
    DWORD size;
};

struct ShaderKey {
    unsigned long long name, check;
    DWORD sourceLength;
};

static void Mix(unsigned long long& hash, const void* data, size_t size) {
    for (size_t i = 0; i < size; i++) {
        hash = (hash ^ ((const BYTE*)data)[i]) * 0x100000001B3ull;
    }
}

static void MixText(unsigned long long& hash, const char* text) {
    Mix(hash, text ? text : "", text ? strlen(text) + 1 : 1);
}

/// What decides the compiled shader: the source, the macros, the entry point, the profile, the flags and the compiler itself.
static ShaderKey MakeKey(const char* source, UINT length, const void* defines, const char* function, const char* profile, DWORD flags) {
    unsigned long long hashes[2] = { 0xCBF29CE484222325ull, 0x84222325CBF29CE4ull };
    for (auto& hash : hashes) {
        Mix(hash, source, length);
        for (auto* define = (const char* const*)defines; define && define[0]; define += 2) {
            MixText(hash, define[0]);
            MixText(hash, define[1]);
        }
        MixText(hash, function);
        MixText(hash, profile);
        Mix(hash, &flags, sizeof(flags));
        Mix(hash, &s_compilerStamp, sizeof(s_compilerStamp));
    }
    return { hashes[0], hashes[1], length };
}

static std::wstring CachePath(const ShaderKey& key) {
    wchar_t name[32];
    swprintf_s(name, L"\\%016llX.bin", key.name);
    return s_cacheDir + name;
}

/// The compiled shader of the key from the cache, or nothing.
static bool LoadShader(const ShaderKey& key, std::string& code) {
    HANDLE file = CreateFileW(CachePath(key).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    CacheHeader header = {};
    DWORD read = 0;
    bool ok = ReadFile(file, &header, sizeof(header), &read, nullptr) && read == sizeof(header) && header.magic == CACHE_MAGIC
        && header.sourceLength == key.sourceLength && header.check == key.check && header.size > 0 && header.size < (16u << 20);
    if (ok) {
        code.resize(header.size);
        ok = ReadFile(file, code.data(), header.size, &read, nullptr) && read == header.size;
    }
    // D3DX reads the code up to its end token with no length, so a file whose end did not reach the disk, as after a power cut, is
    // compiled again: a version token of a vertex or pixel shader first, the end token last
    if (ok) {
        DWORD first, last;
        ok = header.size >= 8 && header.size % 4 == 0;
        if (ok) {
            memcpy(&first, code.data(), 4);
            memcpy(&last, code.data() + header.size - 4, 4);
            ok = ((first >> 16) == 0xFFFE || (first >> 16) == 0xFFFF) && last == 0x0000FFFF;
        }
    }
    CloseHandle(file);
    return ok;
}

/// Writes to a file of its own and renames it into place, so that a client that stops halfway leaves no partial entry.
static void StoreShader(const ShaderKey& key, const void* code, DWORD size) {
    std::wstring path = CachePath(key);
    // clients in different wine prefixes share the folder without seeing each other's files open, and reuse thread and process ids
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    wchar_t suffix[64];
    swprintf_s(suffix, L".%lu.%lu.%llx.tmp", GetCurrentProcessId(), GetCurrentThreadId(), (unsigned long long)now.QuadPart);
    std::wstring temp = path + suffix;
    HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }
    CacheHeader header = { CACHE_MAGIC, key.sourceLength, key.check, size };
    DWORD written = 0, written2 = 0;
    bool ok = WriteFile(file, &header, sizeof(header), &written, nullptr) && written == sizeof(header) && WriteFile(file, code, size, &written2, nullptr)
        && written2 == size;
    CloseHandle(file);
    if (!ok || !MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(temp.c_str());
    }
}

/// Hands out a cached shader the way D3DXCompileShader would: a buffer with the code and the constant table read from it.
static bool ServeShader(const std::string& code, void** ppShader, void** ppErrorMsgs, void** ppConstantTable) {
    ID3DXBufferLite* buffer = nullptr;
    if (FAILED(s_createBuffer((DWORD)code.size(), &buffer)) || !buffer) {
        return false;
    }
    memcpy(buffer->GetBufferPointer(), code.data(), code.size());
    void* table = nullptr;
    if (ppConstantTable && FAILED(s_getConstantTable((const DWORD*)buffer->GetBufferPointer(), &table))) {
        buffer->Release();
        return false;
    }
    if (ppShader) {
        *ppShader = buffer;
    } else {
        buffer->Release();
    }
    if (ppConstantTable) {
        *ppConstantTable = table;
    }
    if (ppErrorMsgs) {
        *ppErrorMsgs = nullptr;
    }
    return true;
}

static HRESULT WINAPI CompileCached(LPCSTR pSrcData, UINT SrcDataLen, const void* pDefines, void* pInclude, LPCSTR pFunctionName, LPCSTR pProfile, DWORD Flags,
    void** ppShader, void** ppErrorMsgs, void** ppConstantTable) {
    // an include handler can bring in sources the key does not see
    bool cacheable = !s_cacheDir.empty() && !pInclude && ppShader;
    if (!cacheable) {
        return real_D3DXCompileShader(pSrcData, SrcDataLen, pDefines, pInclude, pFunctionName, pProfile, Flags, ppShader, ppErrorMsgs, ppConstantTable);
    }
    ShaderKey key = MakeKey(pSrcData, SrcDataLen, pDefines, pFunctionName, pProfile, Flags);
    std::string code;
    if (LoadShader(key, code)) {
        if (s_verify) {
            ID3DXBufferLite* fresh = nullptr;
            if (SUCCEEDED(real_D3DXCompileShader(pSrcData, SrcDataLen, pDefines, nullptr, pFunctionName, pProfile, Flags, (void**)&fresh, nullptr, nullptr)) && fresh) {
                bool same = fresh->GetBufferSize() == code.size() && memcmp(fresh->GetBufferPointer(), code.data(), code.size()) == 0;
                if (!same) {
                    ModsLog("shader cache: %s %s differs from a fresh compile (%lu bytes against %zu)", pFunctionName ? pFunctionName : "", pProfile ? pProfile : "",
                        fresh->GetBufferSize(), code.size());
                }
                fresh->Release();
            }
        }
        if (ServeShader(code, ppShader, ppErrorMsgs, ppConstantTable)) {
            if (s_hits++ == 0 || s_hits % 200 == 0) {
                ModsLog("shader cache: %u shaders from the cache, %u compiled", s_hits, s_misses);
            }
            return S_OK;
        }
    }
    HRESULT result = real_D3DXCompileShader(pSrcData, SrcDataLen, pDefines, pInclude, pFunctionName, pProfile, Flags, ppShader, ppErrorMsgs, ppConstantTable);
    if (SUCCEEDED(result) && *ppShader) {
        auto* buffer = (ID3DXBufferLite*)*ppShader;
        StoreShader(key, buffer->GetBufferPointer(), buffer->GetBufferSize());
        s_misses++;
    }
    return result;
}

static HRESULT WINAPI zzD3DXCompileShader(LPCSTR pSrcData, UINT SrcDataLen, const void* pDefines, void* pInclude, LPCSTR pFunctionName, LPCSTR pProfile, DWORD Flags, void** ppShader, void** ppErrorMsgs, void** ppConstantTable) {
    static constexpr char target[] = "  fogInt *= ( 1.0f - exp( -t ) ) / t;";
    static constexpr char insertFix[] = " if (t != 0)";
    const char* begin = pSrcData;
    const char* end = pSrcData + SrcDataLen;
    auto it = std::search(begin, end, std::begin(target), std::end(target) - 1);
    if (it != end) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            MODULE_LOG("shader fix: first shader fixed (%s)", pFunctionName ? pFunctionName : "");
        }
        size_t pos = it - begin;
        std::string modified(pSrcData, SrcDataLen);
        modified.insert(pos + 1, insertFix);
        UINT modifiedLen = static_cast<UINT>(modified.size());
        return CompileCached(modified.c_str(), modifiedLen, pDefines, pInclude, pFunctionName, pProfile, Flags, ppShader, ppErrorMsgs, ppConstantTable);
    }
    return CompileCached(pSrcData, SrcDataLen, pDefines, pInclude, pFunctionName, pProfile, Flags, ppShader, ppErrorMsgs, ppConstantTable);
}

static std::string getGameRootDir() {
    char gameDir[MAX_PATH];
    GetModuleFileNameA(NULL, gameDir, MAX_PATH);
    PathRemoveFileSpecA(gameDir);
    PathRemoveFileSpecA(gameDir);
    return std::string(gameDir);
}

static void CreateFoldersRecursive(const std::string& path) {
    SHCreateDirectoryExA(NULL, path.c_str(), NULL);
}

static void DeleteFiles(const std::string& folder, const std::string& pattern) {
    WIN32_FIND_DATAA findData;
    HANDLE hFind = FindFirstFileA((folder + "\\" + pattern).c_str(), &findData);
    if (hFind == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if (!(findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            std::string filePath = folder + "\\" + findData.cFileName;
            DeleteFileA(filePath.c_str());
        }
    } while (FindNextFileA(hFind, &findData) != 0);
    FindClose(hFind);
}

/// Whether the cached shaders were deleted.
static bool SetupShaderCache() {
    std::string cacheDir = getGameRootDir() + "\\Shaders\\Cache";
    // the game client deletes all cached shader files on startup if it crashed or closed improperly.
    // we name the marker file so that it also gets deleted on such recompilation events.
    // this way there remains no stale marker file if the game client recompiled shaders without the fix installed
    std::string markerFile = cacheDir + "\\CGPShaders\\#shader_fix_marker.cgps";
    CreateFoldersRecursive(cacheDir + "\\CGPShaders");
    CreateFoldersRecursive(cacheDir + "\\CGVShaders");
    bool markerFileMissing = GetFileAttributesA(markerFile.c_str()) == INVALID_FILE_ATTRIBUTES;
    if (markerFileMissing) {
        // delete all cached shader files to force recompilation with the fix
        DeleteFiles(cacheDir + "\\CGPShaders", "*.cgps");
        DeleteFiles(cacheDir + "\\CGVShaders", "*.cgvp");
        HANDLE hFile = CreateFileA(markerFile.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile != INVALID_HANDLE_VALUE) {
            CloseHandle(hFile);
        }
    }
    return markerFileMissing;
}

/// Fixes black flickering when using the High Quality graphics engine with Nvidia drivers from 2016 or later, as well as rendering issues with AMD's Vulkan driver for Windows
void InstallShaderFix() {
    HMODULE hD3dx9 = LoadLibrary(L"d3dx9_38.dll");
    if (hD3dx9) {
        bool cleared = SetupShaderCache();
        real_D3DXCompileShader = (PFN_D3DXCompileShader)GetProcAddress(hD3dx9, "D3DXCompileShader");
        s_createBuffer = (PFN_D3DXCreateBuffer)GetProcAddress(hD3dx9, "D3DXCreateBuffer");
        s_getConstantTable = (PFN_D3DXGetShaderConstantTable)GetProcAddress(hD3dx9, "D3DXGetShaderConstantTable");
        // the build of the compiler is part of the key: another d3dx9_38.dll may compile the same source differently
        auto* dos = (IMAGE_DOS_HEADER*)hD3dx9;
        s_compilerStamp = ((IMAGE_NT_HEADERS*)((BYTE*)hD3dx9 + dos->e_lfanew))->FileHeader.TimeDateStamp;
        ReadSetting({ L"Debug", L"ShaderCacheVerify", Setting::Bool, &s_verify, 0 });
        wchar_t root[MAX_PATH] = L"";
        DWORD length = GetModuleFileNameW(nullptr, root, MAX_PATH);
        PathRemoveFileSpecW(root);
        PathRemoveFileSpecW(root);
        std::wstring dir = std::wstring(root) + L"\\Shaders\\Cache\\vdll";
        if (length == 0 || length >= MAX_PATH) {
            dir.clear();
        }
        if (!g_dryRun && !dir.empty() && s_createBuffer && s_getConstantTable && (CreateDirectoryW(dir.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS)) {
            s_cacheDir = dir;
        }
        AttachHook(&(PVOID&)real_D3DXCompileShader, zzD3DXCompileShader);
        MODULE_LOG("shader fix: D3DXCompileShader=%p, shader cache %s, own cache %s%s", real_D3DXCompileShader, cleared ? "cleared" : "kept",
            s_cacheDir.empty() ? "off" : "on", s_verify ? ", verified" : "");
    } else {
        MODULE_LOG("shader fix: d3dx9_38.dll not found (error %lu)", GetLastError());
    }
}