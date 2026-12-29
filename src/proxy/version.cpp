// Dying Light multi-ASI loader + early fs::add_source bridge (author: DK05): a version.dll proxy for Chrome Engine 6.
// Loaded automatically by DyingLightGame.exe -> SDL2.dll -> version.dll before WinMain, with ZERO filename conflict
// against dsound.dll-based mods such as DLMM or dide_mod. Forwards all 17 System32\version.dll exports, loads
// DK_ModSettings.asi first (synchronously before the engine's first fs::add_source call so custom .pak mods mount
// deterministically with zero startup race), and loads all remaining *.asi mods from the game folder and plugins\.
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

static HMODULE volatile g_real = nullptr;
static HMODULE g_selfMod = nullptr;
static DWORD g_mainTid = 0;

enum class DsoundKind : int {
    NoneOrSystem = 0,        // No dsound.dll in game dir (only System32)
    DkLegacyNoFs = 1,        // Old DK05 dsound.dll (v1.0.0: loads *.asi, no fs::add_source IAT hook)
    DkLegacyWithFs = 2,      // Old DK05 dsound.dll (v1.0.1: loads *.asi AND hooks fs::add_source)
    ThirdPartyAudio = 3,     // Third-party audio-only dsound.dll (e.g. DSOAL/EAX)
    ThirdPartyPakLoader = 4, // Third-party .PAK loader dsound.dll (e.g. DLMM, dide_mod)
};
static DsoundKind g_dsoundKind = DsoundKind::NoneOrSystem;

typedef bool(__cdecl* FsAddSourceFn)(const char* path, uint32_t flags);
typedef void(__cdecl* AsiStartFn)(DWORD mainTid);
typedef void(__cdecl* MsSetProxyAddSourceFn)(FsAddSourceFn origAddSource);
typedef bool(__cdecl* MsOnAddSourceFn)(const char* path, uint32_t flags, FsAddSourceFn origAddSource);

static FsAddSourceFn g_origAddSource = nullptr;
static MsOnAddSourceFn volatile g_msOnAddSource = nullptr;
static INIT_ONCE g_msLoadOnce = INIT_ONCE_STATIC_INIT;

static FARPROC Real(const char* name) {
    HMODULE h = (HMODULE)InterlockedCompareExchangePointer((void* volatile*)&g_real, nullptr, nullptr);
    if (!h) {
        wchar_t p[MAX_PATH];
        UINT n = GetSystemDirectoryW(p, MAX_PATH);
        if (n && n < MAX_PATH - 13) {
            lstrcatW(p, L"\\version.dll");
            HMODULE loaded = LoadLibraryW(p);
            if (loaded) {
                HMODULE prev = (HMODULE)InterlockedCompareExchangePointer((void* volatile*)&g_real, loaded, nullptr);
                if (prev) { FreeLibrary(loaded); h = prev; }
                else h = loaded;
            }
        }
    }
    return h ? GetProcAddress(h, name) : nullptr;
}

#define FWD(ret, failRet, name, sig, args)                                                              \
    extern "C" ret WINAPI P_##name sig {                                                                \
        typedef ret(WINAPI * fn_t) sig;                                                                 \
        static fn_t volatile s_fn = nullptr;                                                            \
        fn_t s_cur = (fn_t)InterlockedCompareExchangePointer((void* volatile*)&s_fn, nullptr, nullptr); \
        if (!s_cur) {                                                                                   \
            s_cur = (fn_t)Real(#name);                                                                  \
            if (s_cur) InterlockedExchangePointer((void* volatile*)&s_fn, (void*)s_cur);                \
        }                                                                                               \
        return s_cur ? s_cur args : (failRet);                                                          \
    }

FWD(BOOL, FALSE, GetFileVersionInfoA,
    (LPCSTR a, DWORD b, DWORD c, LPVOID d), (a, b, c, d))
FWD(int, 0, GetFileVersionInfoByHandle,
    (DWORD a, HANDLE b, LPVOID* c, PDWORD d), (a, b, c, d))
FWD(BOOL, FALSE, GetFileVersionInfoExA,
    (DWORD a, LPCSTR b, DWORD c, DWORD d, LPVOID e), (a, b, c, d, e))
FWD(BOOL, FALSE, GetFileVersionInfoExW,
    (DWORD a, LPCWSTR b, DWORD c, DWORD d, LPVOID e), (a, b, c, d, e))
FWD(DWORD, 0, GetFileVersionInfoSizeA,
    (LPCSTR a, LPDWORD b), (a, b))
FWD(DWORD, 0, GetFileVersionInfoSizeExA,
    (DWORD a, LPCSTR b, LPDWORD c), (a, b, c))
FWD(DWORD, 0, GetFileVersionInfoSizeExW,
    (DWORD a, LPCWSTR b, LPDWORD c), (a, b, c))
FWD(DWORD, 0, GetFileVersionInfoSizeW,
    (LPCWSTR a, LPDWORD b), (a, b))
FWD(BOOL, FALSE, GetFileVersionInfoW,
    (LPCWSTR a, DWORD b, DWORD c, LPVOID d), (a, b, c, d))
FWD(DWORD, 0, VerFindFileA,
    (DWORD a, LPCSTR b, LPCSTR c, LPCSTR d, LPSTR e, PUINT f, LPSTR g, PUINT h), (a, b, c, d, e, f, g, h))
FWD(DWORD, 0, VerFindFileW,
    (DWORD a, LPCWSTR b, LPCWSTR c, LPCWSTR d, LPWSTR e, PUINT f, LPWSTR g, PUINT h), (a, b, c, d, e, f, g, h))
FWD(DWORD, 0, VerInstallFileA,
    (DWORD a, LPCSTR b, LPCSTR c, LPCSTR d, LPCSTR e, LPCSTR f, LPSTR g, PUINT h), (a, b, c, d, e, f, g, h))
FWD(DWORD, 0, VerInstallFileW,
    (DWORD a, LPCWSTR b, LPCWSTR c, LPCWSTR d, LPCWSTR e, LPCWSTR f, LPWSTR g, PUINT h), (a, b, c, d, e, f, g, h))
FWD(DWORD, 0, VerLanguageNameA,
    (DWORD a, LPSTR b, DWORD c), (a, b, c))
FWD(DWORD, 0, VerLanguageNameW,
    (DWORD a, LPWSTR b, DWORD c), (a, b, c))
FWD(BOOL, FALSE, VerQueryValueA,
    (LPCVOID a, LPCSTR b, LPVOID* c, PUINT d), (a, b, c, d))
FWD(BOOL, FALSE, VerQueryValueW,
    (LPCVOID a, LPCWSTR b, LPVOID* c, PUINT d), (a, b, c, d))

// Loader-lock-safe byte search inside one mapped PE section (no heap allocations, per-section SEH).
static bool SectionContainsBytes(const uint8_t* p, size_t sz, const uint8_t* needle, size_t nlen) {
    if (!p || !needle || nlen == 0 || sz < nlen) return false;
    __try {
        const uint8_t* end = p + (sz - nlen);
        for (const uint8_t* cur = p; cur <= end; ++cur) {
            if (*cur == needle[0] && memcmp(cur, needle, nlen) == 0) return true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

static bool ModuleContainsBytes(HMODULE mod, const uint8_t* needle, size_t nlen) {
    if (!mod || !needle || nlen == 0) return false;
    WORD numSec = 0;
    const IMAGE_SECTION_HEADER* sec = nullptr;
    const uint8_t* base = (const uint8_t*)mod;
    __try {
        auto dos = (const IMAGE_DOS_HEADER*)base;
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
        auto nt = (const IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
        numSec = nt->FileHeader.NumberOfSections;
        sec = IMAGE_FIRST_SECTION(nt);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    for (WORD i = 0; i < numSec; ++i) {
        DWORD ch = 0, va = 0, vsz = 0, rsz = 0;
        __try {
            ch = sec[i].Characteristics;
            va = sec[i].VirtualAddress;
            vsz = sec[i].Misc.VirtualSize;
            rsz = sec[i].SizeOfRawData;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            continue;
        }
        if (!(ch & IMAGE_SCN_MEM_READ) || (ch & IMAGE_SCN_MEM_DISCARDABLE)) continue;
        size_t sz = vsz ? vsz : rsz;
        if (sz > 4u * 1024u * 1024u) sz = 4u * 1024u * 1024u;
        if (SectionContainsBytes(base + va, sz, needle, nlen)) return true;
    }
    return false;
}

static bool ModuleContainsAsciiOrWide(HMODULE mod, const char* ascii, const wchar_t* wide) {
    if (ascii && ModuleContainsBytes(mod, (const uint8_t*)ascii, strlen(ascii))) return true;
    if (wide && ModuleContainsBytes(mod, (const uint8_t*)wide, wcslen(wide) * sizeof(wchar_t))) return true;
    return false;
}

// Detects whether a local dsound.dll next to version.dll is loaded, and distinguishes legacy DK05 dsound.dll
// (left behind from an older install) from third-party .PAK loaders (DLMM, dide_mod) or audio-only proxies.
static DsoundKind DetectGameDirDsound() {
    HMODULE ds = GetModuleHandleW(L"dsound.dll");
    if (!ds || !g_selfMod) return DsoundKind::NoneOrSystem;

    wchar_t selfBuf[1024]{};
    wchar_t dsBuf[1024]{};
    DWORD sn = GetModuleFileNameW(g_selfMod, selfBuf, 1024);
    DWORD dn = GetModuleFileNameW(ds, dsBuf, 1024);
    if (!sn || sn >= 1024 || !dn || dn >= 1024) return DsoundKind::NoneOrSystem;

    const wchar_t* sSlash = wcsrchr(selfBuf, L'\\');
    const wchar_t* dSlash = wcsrchr(dsBuf, L'\\');
    if (!sSlash || !dSlash) return DsoundKind::NoneOrSystem;
    size_t sDirLen = (size_t)(sSlash - selfBuf + 1);
    size_t dDirLen = (size_t)(dSlash - dsBuf + 1);
    if (sDirLen != dDirLen || _wcsnicmp(selfBuf, dsBuf, sDirLen) != 0)
        return DsoundKind::NoneOrSystem;

    if (ModuleContainsAsciiOrWide(ds, "DKMS_OnAddSource", L"DKMS_OnAddSource"))
        return DsoundKind::DkLegacyWithFs;

    if (ModuleContainsAsciiOrWide(ds, "[DK_Loader]", L"[DK_Loader]"))
        return DsoundKind::DkLegacyNoFs;

    if (ModuleContainsAsciiOrWide(ds, "dlmm_config.ini", L"dlmm_config.ini") ||
        ModuleContainsAsciiOrWide(ds, "dide_mod", L"dide_mod") ||
        ModuleContainsAsciiOrWide(ds, "?add_source@fs@@", L"?add_source@fs@@") ||
        ModuleContainsAsciiOrWide(ds, "filesystem_x64_rwdi.dll", L"filesystem_x64_rwdi.dll")) {
        return DsoundKind::ThirdPartyPakLoader;
    }

    return DsoundKind::ThirdPartyAudio;
}

static bool EndsWithAsi(const wchar_t* name) {
    if (!name) return false;
    size_t len = wcslen(name);
    if (len < 4) return false;
    const wchar_t* ext = name + (len - 4);
    return ext[0] == L'.' &&
           (ext[1] == L'a' || ext[1] == L'A') &&
           (ext[2] == L's' || ext[2] == L'S') &&
           (ext[3] == L'i' || ext[3] == L'I');
}

static std::wstring BaseName(const std::wstring& path) {
    size_t pos = path.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? path : path.substr(pos + 1);
}

static std::wstring BaseNameLower(const std::wstring& path) {
    std::wstring name = BaseName(path);
    for (auto& c : name) if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
    return name;
}

static std::wstring GetSelfDir() {
    wchar_t dirBuf[1024]{};
    DWORD n = GetModuleFileNameW(g_selfMod, dirBuf, 1024);
    if (!n || n >= 1024) return {};
    std::wstring dir(dirBuf, n);
    size_t slash = dir.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return {};
    dir.resize(slash + 1);
    return dir;
}

static void CollectAsis(const std::wstring& folder, std::vector<std::wstring>& out,
                        std::vector<std::wstring>& seenNames) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((folder + L"*.asi").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        // Guard against NTFS 8.3 short-name matches like foo.asi.bak
        if (!EndsWithAsi(fd.cFileName)) continue;
        std::wstring low = BaseNameLower(fd.cFileName);
        if (std::find(seenNames.begin(), seenNames.end(), low) != seenNames.end()) continue;
        seenNames.push_back(low);
        out.push_back(folder + fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static bool CallEntrySafe(AsiStartFn fn, DWORD mainTid) {
    __try { fn(mainTid); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        OutputDebugStringW(L"[DK_Loader] exception inside ASI entry point\n");
        return false;
    }
}

static void CallSetProxySafe(MsSetProxyAddSourceFn fn, FsAddSourceFn orig) {
    __try { fn(orig); }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        OutputDebugStringW(L"[DK_Loader] exception inside DKMS_SetProxyAddSource\n");
    }
}

static bool CallOnAddSourceSafe(MsOnAddSourceFn fn, const char* path, uint32_t flags, FsAddSourceFn orig) {
    __try { return fn(path, flags, orig); }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        OutputDebugStringW(L"[DK_Loader] exception inside DKMS_OnAddSource; falling back to orig\n");
        return orig ? orig(path, flags) : false;
    }
}

static void LoadOneAsi(const std::wstring& path, bool skipIfLoaded) {
    if (skipIfLoaded) {
        std::wstring base = BaseName(path);
        if (!base.empty() && GetModuleHandleW(base.c_str()) != nullptr)
            return;
    }
    HMODULE mod = LoadLibraryW(path.c_str());
    if (!mod) {
        DWORD err = GetLastError();
        std::wstring msg = L"[DK_Loader] failed to load (err=" + std::to_wstring(err) + L"): " + path + L"\n";
        OutputDebugStringW(msg.c_str());
        return;
    }
    const char* entries[] = {"DKMS_Start", "DKAP_Start", "DK_Start"};
    for (const char* ep : entries) {
        if (auto fn = (AsiStartFn)GetProcAddress(mod, ep)) {
            CallEntrySafe(fn, g_mainTid);
            break;
        }
    }
}

// Loads DK_ModSettings.asi synchronously once (called either by LoadCore or by the very first fs::add_source call).
static BOOL CALLBACK LoadModSettingsOnceCb(PINIT_ONCE, PVOID, PVOID*) {
    std::wstring dir = GetSelfDir();
    if (dir.empty()) return TRUE;

    std::wstring candidates[2] = {dir + L"DK_ModSettings.asi", dir + L"plugins\\DK_ModSettings.asi"};
    for (const auto& path : candidates) {
        DWORD attr = GetFileAttributesW(path.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) continue;
        HMODULE mod = LoadLibraryW(path.c_str());
        if (!mod) {
            DWORD err = GetLastError();
            std::wstring msg = L"[DK_Loader] failed to load DK_ModSettings.asi (err=" + std::to_wstring(err) + L")\n";
            OutputDebugStringW(msg.c_str());
            return TRUE;
        }
        // Notify DK_ModSettings before DKMS_Start so it knows version.dll already hooked engine fs::add_source
        if (g_origAddSource) {
            if (auto setFn = (MsSetProxyAddSourceFn)GetProcAddress(mod, "DKMS_SetProxyAddSource"))
                CallSetProxySafe(setFn, g_origAddSource);
        }
        bool startOk = true;
        if (auto startFn = (AsiStartFn)GetProcAddress(mod, "DKMS_Start"))
            startOk = CallEntrySafe(startFn, g_mainTid);
        if (startOk && g_origAddSource) {
            if (auto hookFn = (MsOnAddSourceFn)GetProcAddress(mod, "DKMS_OnAddSource"))
                InterlockedExchangePointer((void* volatile*)&g_msOnAddSource, (void*)hookFn);
        }
        return TRUE;
    }
    return TRUE;
}

static void EnsureModSettingsLoaded() {
    InitOnceExecuteOnce(&g_msLoadOnce, LoadModSettingsOnceCb, nullptr, nullptr);
}

static bool __cdecl HookEngineAddSource(const char* path, uint32_t flags) {
    EnsureModSettingsLoaded();
    MsOnAddSourceFn cb = (MsOnAddSourceFn)InterlockedCompareExchangePointer((void* volatile*)&g_msOnAddSource, nullptr, nullptr);
    if (cb) return CallOnAddSourceSafe(cb, path, flags, g_origAddSource);
    return g_origAddSource ? g_origAddSource(path, flags) : false;
}

// Loader-lock-safe IAT patch on engine_x64_rwdi.dll -> filesystem_x64_rwdi.dll!fs::add_source.
// Performs zero LoadLibrary or heap calls so it is safe to run in DllMain before WinMain starts.
static void InstallEngineFsHook() {
    __try {
        HMODULE eng = GetModuleHandleW(L"engine_x64_rwdi.dll");
        if (!eng) return;
        auto base = (uint8_t*)eng;
        auto dos = (IMAGE_DOS_HEADER*)base;
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
        auto nt = (IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return;
        auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (!dir.VirtualAddress) return;
        for (auto imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; ++imp) {
            if (_stricmp((const char*)(base + imp->Name), "filesystem_x64_rwdi.dll") != 0) continue;
            auto names = (IMAGE_THUNK_DATA64*)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
            auto slots = (IMAGE_THUNK_DATA64*)(base + imp->FirstThunk);
            for (; names->u1.AddressOfData; ++names, ++slots) {
                if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
                auto ibn = (IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);
                if (strcmp((const char*)ibn->Name, "?add_source@fs@@YA_NPEBDW4ENUM@FFSAddSourceFlags@@@Z") != 0) continue;
                DWORD oldp = 0;
                if (!VirtualProtect(&slots->u1.Function, 8, PAGE_READWRITE, &oldp)) return;
                g_origAddSource = (FsAddSourceFn)slots->u1.Function;
                MemoryBarrier();
                InterlockedExchangePointer((void**)&slots->u1.Function, (void*)HookEngineAddSource);
                VirtualProtect(&slots->u1.Function, 8, oldp, &oldp);
                return;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Loads all .asi mods after the loader lock is released (a thread created in DllMain starts only then).
static DWORD WINAPI LoadCore(void*) {
    // If an older DK05 dsound.dll (v1.0.0 without fs::add_source hook) is left behind, let it load all
    // *.asi mods sequentially on its own thread (preventing concurrent HookIat races); only wire the
    // fs::add_source bridge for DK_ModSettings.asi here.
    if (g_dsoundKind == DsoundKind::DkLegacyNoFs) {
        EnsureModSettingsLoaded();
        return 0;
    }

    // 1. Always initialize DK_ModSettings.asi first so DKMS_GetAPI and the .pak loader are ready first
    EnsureModSettingsLoaded();

    // 2. Load all remaining *.asi mods in deterministic alphabetical order
    std::wstring dir = GetSelfDir();
    if (dir.empty()) return 1;

    std::vector<std::wstring> asis;
    std::vector<std::wstring> seenNames;
    seenNames.push_back(L"dk_modsettings.asi");
    CollectAsis(dir, asis, seenNames);
    CollectAsis(dir + L"plugins\\", asis, seenNames);

    std::sort(asis.begin(), asis.end(), [](const std::wstring& a, const std::wstring& b) {
        return BaseNameLower(a) < BaseNameLower(b);
    });

    for (const auto& p : asis) LoadOneAsi(p, false);
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        g_selfMod = h;
        g_mainTid = GetCurrentThreadId();
        g_dsoundKind = DetectGameDirDsound();
        // Keep engine_x64_rwdi.dll's fs::add_source IAT untouched when a legacy DK05 v1.0.1 dsound.dll
        // or a third-party .PAK loader (DLMM, dide_mod) owns it; load *.asi only if legacy DK v1.0.1 isn't doing so.
        if (g_dsoundKind != DsoundKind::DkLegacyWithFs &&
            g_dsoundKind != DsoundKind::ThirdPartyPakLoader) {
            InstallEngineFsHook();
        }
        if (g_dsoundKind != DsoundKind::DkLegacyWithFs) {
            HANDLE t = CreateThread(nullptr, 0, LoadCore, nullptr, 0, nullptr);
            if (t) CloseHandle(t);
        }
    }
    return TRUE;
}
