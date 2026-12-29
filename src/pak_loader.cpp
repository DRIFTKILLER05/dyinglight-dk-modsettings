// Built-in .PAK / .MPAK Mod Loader & Native Pause-Menu Manager for DK_ModSettings (author: DK05)
// Mounts custom .pak archives via Chrome Engine 6's native fs::add_source / fs::rem_source API:
//   - Zero-config drop-in discovery in <Dying Light>\mods\ (including 1-level subfolders)
//   - Human-readable mods\load_order.txt (top to bottom; lower lines override higher lines)
//   - Seamless read-only import of existing dide_mod.ini [CustomPak] configs (relative + absolute paths)
//   - Full Dying Light DLC override support (re-promotes after_dlc .paks above DW_DLC* mounts)
//   - Pure-C++ ZIP Central Directory validator & cross-pak file conflict detector
//   - Native Pause Menu "PAK MODS" tab for toggling, load-order priority, DLC stage, & live rescan
#include "pak_loader.h"
#include "registry.h"
#include <shlobj.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dkms {

// Verified FFSAddSourceFlags bits in Dying Light 1.55 filesystem_x64_rwdi.dll (+0x12DC0 / +0x136D8)
static constexpr uint32_t kFsFlagSubdirs   = 0x01;
static constexpr uint32_t kFsFlagAppend    = 0x02;
static constexpr uint32_t kFsFlagBrowsable = 0x08;
static constexpr uint32_t kPakMountFlags   = kFsFlagSubdirs | kFsFlagBrowsable;  // 0x09 (prepend to HEAD of .pak tier)

static constexpr size_t kMaxPakCount       = 256;
static constexpr size_t kMaxCentralDirSize = 16 * 1024 * 1024;
static constexpr size_t kMaxInnerPaths     = 16384;

typedef bool(__cdecl* FsRemSourceFn)(const char* path);

enum class PakStage {
    Default   = 0,  // Follows global LoadAfterDLC setting
    AfterMain = 1,  // Mount after base Data0..Data3 paks; stays below later DLC mounts (dide_mod after_main)
    AfterDlc  = 2,  // Re-promotes above DLC paks whenever DW_DLC* mounts
};

struct PakLoaderConfig {
    bool enabled = true;
    bool loadAfterDlc = true;
    bool autoEnableNew = true;
    bool importDideModIni = true;
};

struct PakEntry {
    std::string id;              // Stable lowercase key (canonical lowercase path)
    std::string orderKey;        // Clean token written to mods\load_order.txt
    std::string displayName;     // Display label in Pause Menu
    std::wstring fullPath;       // Canonical absolute wide path
    std::string fsPathAnsi;      // CP_ACP (or 8.3 short-path fallback) path for fs::add_source/rem_source
    bool enabled = true;
    bool mounted = false;
    bool mountFailed = false;
    bool loggedInvalid = false;
    bool fromDideIni = false;
    PakStage stage = PakStage::Default;

    // ZIP Central Directory metadata
    uint64_t fileSizeBytes = 0;
    int entryCount = 0;
    bool zipValid = false;
    bool zip64 = false;
    bool missingDataRoot = false;
    std::vector<std::string> innerFiles;

    // Computed conflicts across currently enabled valid paks
    int overridesCount = 0;
    int overriddenByCount = 0;
    std::string conflictSummary;
};

struct PakUiToken {
    std::string pakId;
};

// Strict acyclic lock hierarchy: g_mountCs -> g_pakCs -> g_regLock -> g_logCs
static INIT_ONCE g_pakCsOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_mountCs;
static CRITICAL_SECTION g_pakCs;

static std::atomic<FsAddSourceFn> g_origAddSource{nullptr};
static std::atomic<FsRemSourceFn> g_fsRemSource{nullptr};
static std::atomic<bool> g_hookedViaProxy{false};
static std::atomic<bool> g_initialMounted{false};
static std::atomic<int>  g_gameMountLogCount{0};

static bool g_configLoaded = false;
static bool g_uiRegistered = false;
static bool g_uiNeedsRebuild = false;
static bool g_cfgDirty = false;
static bool g_orderDirty = false;
static DKMS_ModHandle g_pakModHandle = 0;

static PakLoaderConfig g_cfg;
static std::vector<PakEntry> g_paks;
// Monotonic token arena keyed by stable pakId so any PakUiToken* captured in RegistrySnapshot/g_ui.rows
// remains valid across in-place RefreshWidgetValuesInPlace() and registry rebuilds (zero UAF).
static std::vector<std::unique_ptr<PakUiToken>> g_uiTokens;
static std::unordered_map<std::string, PakUiToken*> g_uiTokenMap;
static thread_local bool t_inCustomMount = false;

static BOOL CALLBACK InitPakCsCb(PINIT_ONCE, PVOID, PVOID*) {
    InitializeCriticalSection(&g_mountCs);
    InitializeCriticalSection(&g_pakCs);
    return TRUE;
}

static void EnsurePakLock() {
    InitOnceExecuteOnce(&g_pakCsOnce, InitPakCsCb, nullptr, nullptr);
}

struct MountLock {
    MountLock() { EnsurePakLock(); EnterCriticalSection(&g_mountCs); }
    ~MountLock() { LeaveCriticalSection(&g_mountCs); }
};

struct PakLock {
    PakLock() { EnsurePakLock(); EnterCriticalSection(&g_pakCs); }
    ~PakLock() { LeaveCriticalSection(&g_pakCs); }
};

struct ScopedBoolFlag {
    bool& ref;
    explicit ScopedBoolFlag(bool& r) : ref(r) { ref = true; }
    ~ScopedBoolFlag() { ref = false; }
};

static PakUiToken* InternPakTokenLocked(const std::string& pakId) {
    auto it = g_uiTokenMap.find(pakId);
    if (it != g_uiTokenMap.end()) return it->second;
    auto tok = std::make_unique<PakUiToken>();
    tok->pakId = pakId;
    PakUiToken* ptr = tok.get();
    g_uiTokens.push_back(std::move(tok));
    g_uiTokenMap[pakId] = ptr;
    return ptr;
}

// ---- String & Path Helpers ----

static std::string TrimA(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

static std::string StripQuotesA(std::string s) {
    s = TrimA(s);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"')
        s = TrimA(s.substr(1, s.size() - 2));
    return s;
}

static std::string ToLowerA(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

static bool EndsWithPakW(const wchar_t* name) {
    if (!name) return false;
    size_t n = wcslen(name);
    if (n >= 5 && _wcsicmp(name + n - 4, L".pak") == 0) return true;
    if (n >= 6 && _wcsicmp(name + n - 5, L".mpak") == 0) return true;
    return false;
}

static bool EndsWithPakA(const std::string& low) {
    if (low.size() >= 5 && low.compare(low.size() - 4, 4, ".pak") == 0) return true;
    if (low.size() >= 6 && low.compare(low.size() - 5, 5, ".mpak") == 0) return true;
    return false;
}

// Strictly accept only local drive-rooted paths (e.g. D:\... or D:/...); reject UNC (\\server) and drive-relative (C:foo).
static bool IsLocalDriveAbsPathA(const std::string& p) {
    return p.size() >= 3 && std::isalpha((unsigned char)p[0]) && p[1] == ':' && (p[2] == '\\' || p[2] == '/');
}

static bool IsUncOrRootedSlashA(const std::string& p) {
    if (p.empty()) return false;
    if (p[0] == '\\' || p[0] == '/') return true;
    if (p.size() >= 2 && p[1] == ':' && !IsLocalDriveAbsPathA(p)) return true;  // drive-relative C:foo
    return false;
}

// Rejects any ".." path segment (prevents traversal across both relative and absolute paths).
static bool HasParentTraversalA(const std::string& p) {
    size_t pos = 0;
    while (pos <= p.size()) {
        size_t sl = p.find_first_of("\\/", pos);
        std::string seg = (sl == std::string::npos) ? p.substr(pos) : p.substr(pos, sl - pos);
        if (seg == "..") return true;
        if (sl == std::string::npos) break;
        pos = sl + 1;
    }
    return false;
}

static std::wstring CanonicalizeW(const std::wstring& path) {
    wchar_t buf[MAX_PATH * 2]{};
    DWORD n = GetFullPathNameW(path.c_str(), (DWORD)(sizeof(buf) / sizeof(buf[0])), buf, nullptr);
    if (n == 0 || n >= (DWORD)(sizeof(buf) / sizeof(buf[0]))) return {};
    return std::wstring(buf, n);
}

static bool FileExistsW(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static std::wstring ModsDirW() {
    return GameDir() + L"mods\\";
}

// Convert canonical wide path to CP_ACP for Chrome Engine 6's CreateFileA filesystem.
// Handles CP_UTF8 (65001) and GB18030 (54936) where Win32 rejects WC_NO_BEST_FIT_CHARS/lpUsedDefaultChar,
// and falls back to 8.3 short path only when a legacy codepage cannot represent the characters AND the .pak/.mpak suffix survives.
static std::string ToFsAnsiPath(const std::wstring& fullW) {
    if (fullW.empty()) return {};
    UINT acp = GetACP();
    if (acp == CP_UTF8 || acp == 54936) {
        int need = WideCharToMultiByte(acp, 0, fullW.data(), (int)fullW.size(), nullptr, 0, nullptr, nullptr);
        if (need > 0) {
            std::string out((size_t)need, '\0');
            WideCharToMultiByte(acp, 0, fullW.data(), (int)fullW.size(), out.data(), need, nullptr, nullptr);
            return out;
        }
        return Narrow(fullW);
    }

    BOOL usedDef = FALSE;
    int need = WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, fullW.data(), (int)fullW.size(),
                                   nullptr, 0, nullptr, &usedDef);
    if (need > 0 && !usedDef) {
        std::string out((size_t)need, '\0');
        WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, fullW.data(), (int)fullW.size(),
                            out.data(), need, nullptr, nullptr);
        return out;
    }

    // Try 8.3 short path on legacy codepages, but preserve .pak/.mpak extension if 8.3 truncated .mpak -> .MPA
    wchar_t shortBuf[MAX_PATH * 2]{};
    DWORD sn = GetShortPathNameW(fullW.c_str(), shortBuf, (DWORD)(sizeof(shortBuf) / sizeof(shortBuf[0])));
    if (sn > 0 && sn < (DWORD)(sizeof(shortBuf) / sizeof(shortBuf[0])) && EndsWithPakW(shortBuf)) {
        int n2 = WideCharToMultiByte(CP_ACP, 0, shortBuf, (int)sn, nullptr, 0, nullptr, nullptr);
        if (n2 > 0) {
            std::string out((size_t)n2, '\0');
            WideCharToMultiByte(CP_ACP, 0, shortBuf, (int)sn, out.data(), n2, nullptr, nullptr);
            return out;
        }
    }
    int n3 = WideCharToMultiByte(CP_ACP, 0, fullW.data(), (int)fullW.size(), nullptr, 0, nullptr, nullptr);
    if (n3 <= 0) return Narrow(fullW);
    std::string out((size_t)n3, '\0');
    WideCharToMultiByte(CP_ACP, 0, fullW.data(), (int)fullW.size(), out.data(), n3, nullptr, nullptr);
    return out;
}

static std::string TruncatePakLabel(const std::string& s, size_t maxChars) {
    if (s.size() <= maxChars || maxChars <= 3) return s;
    size_t cut = maxChars - 3;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) --cut;
    return s.substr(0, cut) + "...";
}

static std::string FormatByteSize(uint64_t bytes) {
    char buf[48];
    if (bytes >= 1024ULL * 1024ULL)
        snprintf(buf, sizeof(buf), "%.1f MB", (double)bytes / (1024.0 * 1024.0));
    else if (bytes >= 1024ULL)
        snprintf(buf, sizeof(buf), "%.0f KB", (double)bytes / 1024.0);
    else
        snprintf(buf, sizeof(buf), "%llu B", (unsigned long long)bytes);
    return buf;
}

// Reads UTF-8, UTF-16LE (BOM), or legacy CP_ACP text files cleanly into UTF-8.
static bool ReadSmallTextFileUtf8(const std::wstring& path, std::string& out, DWORD maxBytes = 1024 * 1024) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    bool ok = false;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart >= 0 && sz.QuadPart <= (LONGLONG)maxBytes) {
        out.resize((size_t)sz.QuadPart);
        DWORD rd = 0;
        ok = (sz.QuadPart == 0) || (ReadFile(h, out.data(), (DWORD)sz.QuadPart, &rd, nullptr) && rd == (DWORD)sz.QuadPart);
    }
    CloseHandle(h);
    if (!ok) return false;

    if (out.size() >= 2 && (unsigned char)out[0] == 0xFF && (unsigned char)out[1] == 0xFE) {
        size_t wchars = (out.size() - 2) / 2;
        if (wchars == 0) {
            out.clear();
        } else {
            const wchar_t* wptr = (const wchar_t*)(out.data() + 2);
            int need = WideCharToMultiByte(CP_UTF8, 0, wptr, (int)wchars, nullptr, 0, nullptr, nullptr);
            if (need <= 0) return false;
            std::string conv((size_t)need, '\0');
            WideCharToMultiByte(CP_UTF8, 0, wptr, (int)wchars, conv.data(), need, nullptr, nullptr);
            out = std::move(conv);
        }
        return true;
    }
    if (out.size() >= 3 &&
        (unsigned char)out[0] == 0xEF && (unsigned char)out[1] == 0xBB && (unsigned char)out[2] == 0xBF) {
        out.erase(0, 3);
        return true;
    }
    // Validate BOM-less bytes as UTF-8; if invalid UTF-8 (e.g. legacy Notepad CP_ACP file), transcode CP_ACP -> UTF-8.
    if (!out.empty() && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, out.data(), (int)out.size(), nullptr, 0) == 0) {
        int wn = MultiByteToWideChar(CP_ACP, 0, out.data(), (int)out.size(), nullptr, 0);
        if (wn > 0) {
            std::wstring wbuf((size_t)wn, L'\0');
            MultiByteToWideChar(CP_ACP, 0, out.data(), (int)out.size(), wbuf.data(), wn);
            out = Narrow(wbuf);
        }
    }
    return true;
}

static bool WriteTextFileAtomic(const std::wstring& path, const std::string& content) {
    size_t sl = path.find_last_of(L"\\/");
    if (sl != std::wstring::npos && sl > 2)
        SHCreateDirectoryExW(nullptr, path.substr(0, sl).c_str(), nullptr);
    std::wstring tmp = path + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    bool ok = content.empty() || (WriteFile(h, content.data(), (DWORD)content.size(), &wrote, nullptr) && wrote == content.size());
    if (ok) FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok) { DeleteFileW(tmp.c_str()); return false; }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

static bool EffectiveAfterDlc(const PakEntry& e) {
    if (e.stage == PakStage::AfterDlc) return true;
    if (e.stage == PakStage::AfterMain) return false;
    return g_cfg.loadAfterDlc;
}

// ---- Pure-C++ ZIP Central Directory Inspector (Zero Dependencies, <1 ms/pak) ----

static uint16_t RdU16(const uint8_t* p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t RdU32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void InspectZipPak(PakEntry& e) {
    e.fileSizeBytes = 0;
    e.entryCount = 0;
    e.zipValid = false;
    e.zip64 = false;
    e.missingDataRoot = false;
    e.innerFiles.clear();

    HANDLE h = CreateFileW(e.fullPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    LARGE_INTEGER szLi{};
    if (!GetFileSizeEx(h, &szLi) || szLi.QuadPart < 22) {
        CloseHandle(h);
        return;
    }
    uint64_t fsz = (uint64_t)szLi.QuadPart;
    e.fileSizeBytes = fsz;

    // Locate End of Central Directory (PK\x05\x06) within the last min(fsz, 65557) bytes
    uint32_t tailLen = (uint32_t)std::min<uint64_t>(fsz, 65557ULL);
    uint64_t tailOff = fsz - tailLen;
    LARGE_INTEGER seekPos{};
    seekPos.QuadPart = (LONGLONG)tailOff;
    if (!SetFilePointerEx(h, seekPos, nullptr, FILE_BEGIN)) { CloseHandle(h); return; }

    std::vector<uint8_t> tail(tailLen);
    DWORD rd = 0;
    if (!ReadFile(h, tail.data(), tailLen, &rd, nullptr) || rd != tailLen) { CloseHandle(h); return; }

    int eocdIdx = -1;
    for (int i = (int)tailLen - 22; i >= 0; --i) {
        if (tail[(size_t)i] == 0x50 && tail[(size_t)i + 1] == 0x4B &&
            tail[(size_t)i + 2] == 0x05 && tail[(size_t)i + 3] == 0x06) {
            uint16_t cmtLen = RdU16(tail.data() + i + 20);
            if ((uint32_t)i + 22u + (uint32_t)cmtLen == tailLen) {
                eocdIdx = i;
                break;
            }
        }
    }
    if (eocdIdx < 0) { CloseHandle(h); return; }

    uint16_t diskNum      = RdU16(tail.data() + eocdIdx + 4);
    uint16_t cdStartDisk  = RdU16(tail.data() + eocdIdx + 6);
    uint16_t totalEntries = RdU16(tail.data() + eocdIdx + 10);
    uint32_t cdSize       = RdU32(tail.data() + eocdIdx + 12);
    uint32_t cdOffset     = RdU32(tail.data() + eocdIdx + 16);

    bool isZip64Sentinel = (diskNum == 0xFFFF || cdStartDisk == 0xFFFF ||
                            totalEntries == 0xFFFF || cdSize == 0xFFFFFFFFu || cdOffset == 0xFFFFFFFFu);
    if (isZip64Sentinel) {
        // Verify genuine 20-byte ZIP64 End of Central Directory Locator (PK\x06\x07) directly before EOCD
        if (eocdIdx >= 20 && RdU32(tail.data() + eocdIdx - 20) == 0x07064B50u) {
            e.zipValid = true;
            e.zip64 = true;
        }
        CloseHandle(h);
        return;
    }

    // Reject multi-disk split archives (unsupported by Chrome Engine 6 MiniZ)
    if (diskNum != 0 || cdStartDisk != 0) {
        CloseHandle(h);
        return;
    }

    if (cdSize == 0 && totalEntries == 0) {
        e.zipValid = true;
        CloseHandle(h);
        return;
    }

    uint64_t eocdFilePos = tailOff + (uint64_t)eocdIdx;
    if ((uint64_t)cdOffset + (uint64_t)cdSize > eocdFilePos || cdSize > kMaxCentralDirSize) {
        CloseHandle(h);
        return;
    }

    seekPos.QuadPart = (LONGLONG)cdOffset;
    if (!SetFilePointerEx(h, seekPos, nullptr, FILE_BEGIN)) { CloseHandle(h); return; }

    std::vector<uint8_t> cd(cdSize);
    if (!ReadFile(h, cd.data(), cdSize, &rd, nullptr) || rd != cdSize) { CloseHandle(h); return; }
    CloseHandle(h);

    size_t pos = 0;
    bool hasDataRoot = false;
    int parsedHeaders = 0;
    while (pos + 46 <= cd.size()) {
        if (RdU32(cd.data() + pos) != 0x02014B50u) break;
        uint16_t nameLen  = RdU16(cd.data() + pos + 28);
        uint16_t extraLen = RdU16(cd.data() + pos + 30);
        uint16_t cmtLen   = RdU16(cd.data() + pos + 32);
        size_t nextPos = pos + 46u + nameLen + extraLen + cmtLen;
        if (nextPos > cd.size()) break;

        ++parsedHeaders;
        if (nameLen > 0) {
            std::string fn((const char*)(cd.data() + pos + 46), nameLen);
            for (char& c : fn) {
                if (c == '\\') c = '/';
                else if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            }
            while (!fn.empty() && fn.front() == '/') fn.erase(fn.begin());
            if (fn.rfind("./", 0) == 0) fn.erase(0, 2);
            if (!fn.empty() && fn.back() != '/') {
                ++e.entryCount;
                if (fn.rfind("data/", 0) == 0) hasDataRoot = true;
                if (e.innerFiles.size() < kMaxInnerPaths) e.innerFiles.push_back(std::move(fn));
            }
        }
        pos = nextPos;
    }

    e.zipValid = (parsedHeaders == (int)totalEntries);
    if (e.zipValid && e.entryCount > 0 && !hasDataRoot) e.missingDataRoot = true;
}

// ---- Cross-PAK Conflict Detection (respects effective load priority: AfterMain < AfterDlc, then load order) ----

static void RecomputeConflictsLocked() {
    for (auto& p : g_paks) {
        p.overridesCount = 0;
        p.overriddenByCount = 0;
        p.conflictSummary.clear();
    }

    // Build effective priority order: all AfterMain paks (in load order), then all AfterDlc paks (in load order)
    std::vector<int> effOrder;
    effOrder.reserve(g_paks.size());
    for (int pass = 0; pass < 2; ++pass) {
        bool wantAfterDlc = (pass == 1);
        for (int i = 0; i < (int)g_paks.size(); ++i) {
            const auto& p = g_paks[(size_t)i];
            if (!p.enabled || !p.zipValid || p.zip64) continue;
            if (EffectiveAfterDlc(p) == wantAfterDlc) effOrder.push_back(i);
        }
    }

    std::unordered_map<std::string, std::vector<int>> owners;
    for (int idx : effOrder) {
        const auto& p = g_paks[(size_t)idx];
        for (const auto& f : p.innerFiles) {
            auto& vec = owners[f];
            if (vec.empty() || vec.back() != idx) vec.push_back(idx);
        }
    }

    std::vector<std::string> firstOverriddenSample(g_paks.size());
    std::vector<int> topWinnerFor(g_paks.size(), -1);
    std::vector<std::string> firstWinSample(g_paks.size());
    std::vector<int> firstBeatFor(g_paks.size(), -1);

    for (const auto& kv : owners) {
        const auto& vec = kv.second;
        if (vec.size() < 2) continue;
        int winner = vec.back();
        // Count per unique overridden file once for winner (avoids double-counting on 3+ overlapping paks)
        g_paks[(size_t)winner].overridesCount++;
        if (firstBeatFor[(size_t)winner] < 0) {
            firstBeatFor[(size_t)winner] = vec[vec.size() - 2];
            firstWinSample[(size_t)winner] = kv.first;
        }
        for (size_t k = 0; k + 1 < vec.size(); ++k) {
            int loser = vec[k];
            g_paks[(size_t)loser].overriddenByCount++;
            if (topWinnerFor[(size_t)loser] < 0) {
                topWinnerFor[(size_t)loser] = winner;
                firstOverriddenSample[(size_t)loser] = kv.first;
            }
        }
    }

    for (size_t i = 0; i < g_paks.size(); ++i) {
        auto& p = g_paks[i];
        std::string s;
        if (p.overriddenByCount > 0 && topWinnerFor[i] >= 0) {
            s += "Overridden on " + std::to_string(p.overriddenByCount) +
                 (p.overriddenByCount == 1 ? " file by #" : " files by #") +
                 std::to_string(topWinnerFor[i] + 1) + " " + g_paks[(size_t)topWinnerFor[i]].displayName;
            if (!firstOverriddenSample[i].empty()) s += " (" + firstOverriddenSample[i] + ")";
            s += ".";
        }
        if (p.overridesCount > 0 && firstBeatFor[i] >= 0) {
            if (!s.empty()) s += " ";
            s += "Overrides " + std::to_string(p.overridesCount) +
                 (p.overridesCount == 1 ? " file in #" : " files in #") +
                 std::to_string(firstBeatFor[i] + 1) + " " + g_paks[(size_t)firstBeatFor[i]].displayName;
            if (!firstWinSample[i].empty()) s += " (" + firstWinSample[i] + ")";
            s += ".";
        }
        p.conflictSummary = std::move(s);
    }
}

// ---- Config Loading & Saving (mods\pak_loader.ini, mods\load_order.txt, dide_mod.ini) ----

static void LoadSettingsIniLocked() {
    g_cfg = PakLoaderConfig{};
    std::wstring path = ModsDirW() + L"pak_loader.ini";
    if (!FileExistsW(path)) return;
    g_cfg.enabled          = GetPrivateProfileIntW(L"PakLoader", L"Enabled", 1, path.c_str()) != 0;
    g_cfg.loadAfterDlc     = GetPrivateProfileIntW(L"PakLoader", L"LoadAfterDLC", 1, path.c_str()) != 0;
    g_cfg.autoEnableNew    = GetPrivateProfileIntW(L"PakLoader", L"AutoEnableNew", 1, path.c_str()) != 0;
    g_cfg.importDideModIni = GetPrivateProfileIntW(L"PakLoader", L"ImportDideModIni", 1, path.c_str()) != 0;
}

static void SaveSettingsIniLocked() {
    std::string body =
        "; DK_ModSettings .PAK Mod Loader configuration (auto-saved from Pause Menu -> MOD SETTINGS -> PAK MODS)\r\n"
        "[PakLoader]\r\n"
        "Enabled=" + std::string(g_cfg.enabled ? "1" : "0") + "\r\n"
        "LoadAfterDLC=" + std::string(g_cfg.loadAfterDlc ? "1" : "0") + "\r\n"
        "AutoEnableNew=" + std::string(g_cfg.autoEnableNew ? "1" : "0") + "\r\n"
        "ImportDideModIni=" + std::string(g_cfg.importDideModIni ? "1" : "0") + "\r\n";
    if (WriteTextFileAtomic(ModsDirW() + L"pak_loader.ini", body))
        g_cfgDirty = false;
}

static void SaveLoadOrderLocked() {
    std::string body =
        "# DK_ModSettings .PAK Load Order\r\n"
        "# Loads top to bottom: LOWER lines have HIGHER priority and override entries above them.\r\n"
        "# Prefix a line with \"!\" or \"#\" (or toggle in Pause Menu -> MOD SETTINGS -> PAK MODS) to disable.\r\n"
        "# Optional metadata:  <pak_name> | stage=after_main   (default follows LoadAfterDLC setting)\r\n";
    for (const auto& p : g_paks) {
        if (!p.enabled) body += "! ";
        body += p.orderKey;
        std::string meta;
        if (p.stage == PakStage::AfterMain) meta += "stage=after_main";
        else if (p.stage == PakStage::AfterDlc) meta += "stage=after_dlc";
        if (p.fromDideIni) {
            if (!meta.empty()) meta += ", ";
            meta += "source=dide";
        }
        if (!meta.empty()) body += " | " + meta;
        body += "\r\n";
    }
    if (WriteTextFileAtomic(ModsDirW() + L"load_order.txt", body))
        g_orderDirty = false;
}

static bool IsSkippedSubfolder(const wchar_t* name) {
    if (!name || !*name) return true;
    if (wcscmp(name, L".") == 0 || wcscmp(name, L"..") == 0) return true;
    return _wcsicmp(name, L"disabled") == 0 || _wcsicmp(name, L"_disabled") == 0 ||
           _wcsicmp(name, L"backup") == 0 || _wcsicmp(name, L"backups") == 0 ||
           _wcsicmp(name, L"_backup") == 0 || _wcsicmp(name, L".git") == 0;
}

static PakEntry MakePakEntry(const std::wstring& canonFull, const std::string& orderKey,
                             const std::string& displayName, bool enabled, PakStage stage, bool fromDide) {
    PakEntry e;
    e.fullPath = canonFull;
    e.id = ToLowerA(Narrow(canonFull));
    e.orderKey = orderKey;
    e.displayName = displayName;
    e.fsPathAnsi = ToFsAnsiPath(canonFull);
    e.enabled = enabled;
    e.stage = stage;
    e.fromDideIni = fromDide;
    InspectZipPak(e);
    return e;
}

static std::string DisplayNameFromPath(const std::wstring& fullPath, const std::wstring& modsDirCanon) {
    if (fullPath.size() > modsDirCanon.size() &&
        _wcsnicmp(fullPath.c_str(), modsDirCanon.c_str(), modsDirCanon.size()) == 0) {
        std::string rel = Narrow(fullPath.substr(modsDirCanon.size()));
        for (char& c : rel) if (c == '\\') c = '/';
        return rel;
    }
    size_t sl = fullPath.find_last_of(L"\\/");
    return Narrow((sl == std::wstring::npos) ? fullPath : fullPath.substr(sl + 1));
}

static std::string OrderKeyFromPath(const std::wstring& fullPath, const std::wstring& modsDirCanon) {
    if (fullPath.size() > modsDirCanon.size() &&
        _wcsnicmp(fullPath.c_str(), modsDirCanon.c_str(), modsDirCanon.size()) == 0) {
        return Narrow(fullPath.substr(modsDirCanon.size()));
    }
    return Narrow(fullPath);
}

static bool ParseBoolStr(const std::string& s, bool fallback) {
    std::string low = ToLowerA(TrimA(s));
    if (low == "1" || low == "true" || low == "on" || low == "yes") return true;
    if (low == "0" || low == "false" || low == "off" || low == "no") return false;
    return fallback;
}

struct DideParsedItem {
    std::wstring canonPath;
    std::string canonLow;
    bool enabled = false;
    PakStage stage = PakStage::Default;
};

static std::vector<DideParsedItem> ReadDideModIniLocked() {
    std::vector<DideParsedItem> result;
    if (!g_cfg.importDideModIni) return result;
    std::wstring iniPath = GameDir() + L"dide_mod.ini";
    if (!FileExistsW(iniPath)) return result;

    std::string text;
    if (!ReadSmallTextFileUtf8(iniPath, text)) return result;

    bool enableMod = true;
    bool customPak = true;
    struct DideRaw { std::string pathStr; std::string valStr; };
    std::vector<DideRaw> rawEntries;

    std::string curSec;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = (nl == std::string::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? text.size() : (nl + 1);
        line = TrimA(line);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']' && line.size() > 2) {
            curSec = ToLowerA(TrimA(line.substr(1, line.size() - 2)));
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = TrimA(line.substr(0, eq));
        std::string v = TrimA(line.substr(eq + 1));
        if (curSec == "general" && ToLowerA(k) == "enablemod") {
            enableMod = ParseBoolStr(v, true);
        } else if (curSec == "features" && ToLowerA(k) == "custompak") {
            customPak = ParseBoolStr(v, true);
        } else if (curSec == "custompak" && !k.empty()) {
            rawEntries.push_back({std::move(k), std::move(v)});
        }
    }

    if (!enableMod || !customPak) {
        Log("pak_loader: dide_mod.ini found but disabled (EnableMod=%d CustomPak=%d)", (int)enableMod, (int)customPak);
        return result;
    }

    std::unordered_set<std::string> seenDide;
    for (const auto& r : rawEntries) {
        if (result.size() >= kMaxPakCount) break;
        std::string pStr = StripQuotesA(r.pathStr);
        if (pStr.empty() || IsUncOrRootedSlashA(pStr) || HasParentTraversalA(pStr)) {
            Log("pak_loader: dide_mod.ini entry rejected unsafe path: '%s'", r.pathStr.c_str());
            continue;
        }
        for (char& c : pStr) if (c == '/') c = '\\';
        if (!EndsWithPakA(ToLowerA(pStr))) continue;

        std::wstring candW = IsLocalDriveAbsPathA(pStr) ? Widen(pStr) : (GameDir() + Widen(pStr));
        std::wstring canonW = CanonicalizeW(candW);
        if (canonW.empty() || !FileExistsW(canonW)) {
            Log("pak_loader: dide_mod.ini entry missing on disk, skipped: '%s'", r.pathStr.c_str());
            continue;
        }
        std::string canonLow = ToLowerA(Narrow(canonW));
        if (!seenDide.insert(canonLow).second) continue;

        // Parse dide_mod's exact value grammar: "1", "0", "enabled=1,stage=after_dlc", "1,stage=after_main"
        bool en = false;
        PakStage st = PakStage::Default;
        size_t p = 0;
        int positionalIdx = 0;
        while (p <= r.valStr.size()) {
            size_t cm = r.valStr.find(',', p);
            std::string tok = TrimA((cm == std::string::npos) ? r.valStr.substr(p) : r.valStr.substr(p, cm - p));
            if (!tok.empty()) {
                size_t teq = tok.find('=');
                if (teq == std::string::npos) {
                    if (positionalIdx == 0) en = ParseBoolStr(tok, false);
                    ++positionalIdx;
                } else {
                    std::string pk = ToLowerA(TrimA(tok.substr(0, teq)));
                    std::string pv = ToLowerA(TrimA(tok.substr(teq + 1)));
                    if (pk == "enabled") en = ParseBoolStr(pv, en);
                    else if (pk == "stage") {
                        if (pv == "after_main") st = PakStage::AfterMain;
                        else if (pv == "after_dlc") st = PakStage::AfterDlc;
                    }
                }
            }
            if (cm == std::string::npos) break;
            p = cm + 1;
        }

        result.push_back({std::move(canonW), std::move(canonLow), en, st});
    }
    return result;
}

static void ScanAndLoadAllLocked(bool preserveMountedFlags) {
    // Remember live runtime mount flags across rescans so UI status stays truthful
    std::unordered_map<std::string, std::pair<bool, bool>> prevState;
    if (preserveMountedFlags) {
        for (const auto& p : g_paks)
            prevState[p.id] = {p.mounted, p.mountFailed};
    }

    LoadSettingsIniLocked();

    std::wstring modsDir = ModsDirW();
    std::wstring modsDirCanon = CanonicalizeW(modsDir);
    if (!modsDirCanon.empty() && modsDirCanon.back() != L'\\') modsDirCanon.push_back(L'\\');

    // Pre-read live dide_mod.ini (when enabled) so Import dide_mod.ini=OFF and removals take effect immediately
    std::vector<DideParsedItem> liveDide = ReadDideModIniLocked();
    std::unordered_set<std::string> liveDideSet;
    for (const auto& d : liveDide) liveDideSet.insert(d.canonLow);

    std::vector<PakEntry> list;
    std::unordered_set<std::string> seenCanonLow;
    bool hadLoadOrderFile = false;
    bool foundNewDiskPak = false;

    // 1. Parse mods\load_order.txt (authoritative order & enabled state)
    std::wstring orderPath = modsDir + L"load_order.txt";
    std::string orderText;
    if (FileExistsW(orderPath) && ReadSmallTextFileUtf8(orderPath, orderText)) {
        hadLoadOrderFile = true;
        size_t pos = 0;
        while (pos < orderText.size() && list.size() < kMaxPakCount) {
            size_t nl = orderText.find('\n', pos);
            std::string raw = (nl == std::string::npos) ? orderText.substr(pos) : orderText.substr(pos, nl - pos);
            pos = (nl == std::string::npos) ? orderText.size() : (nl + 1);
            std::string line = TrimA(raw);
            if (line.empty()) continue;

            bool en = true;
            if (line[0] == '!' || line[0] == '#' || line[0] == ';') {
                std::string stripped = TrimA(line.substr(1));
                size_t barCheck = stripped.find('|');
                std::string pathCheck = StripQuotesA((barCheck == std::string::npos) ? stripped : stripped.substr(0, barCheck));
                if (!EndsWithPakA(ToLowerA(pathCheck))) continue;  // Pure comment line
                en = false;
                line = std::move(stripped);
            }

            PakStage st = PakStage::Default;
            bool taggedDide = false;
            size_t bar = line.find('|');
            std::string pathPart = StripQuotesA((bar == std::string::npos) ? line : line.substr(0, bar));
            if (bar != std::string::npos) {
                std::string opts = ToLowerA(TrimA(line.substr(bar + 1)));
                if (opts.find("stage=after_main") != std::string::npos) st = PakStage::AfterMain;
                else if (opts.find("stage=after_dlc") != std::string::npos) st = PakStage::AfterDlc;
                if (opts.find("source=dide") != std::string::npos) taggedDide = true;
            }
            if (!EndsWithPakA(ToLowerA(pathPart))) continue;
            if (IsUncOrRootedSlashA(pathPart) || HasParentTraversalA(pathPart)) continue;

            std::string normPart = pathPart;
            for (char& c : normPart) if (c == '/') c = '\\';
            std::wstring fullW = IsLocalDriveAbsPathA(normPart) ? Widen(normPart) : (modsDir + Widen(normPart));
            std::wstring canonW = CanonicalizeW(fullW);
            if (canonW.empty() || !FileExistsW(canonW)) continue;

            bool external = !(canonW.size() > modsDirCanon.size() &&
                              _wcsnicmp(canonW.c_str(), modsDirCanon.c_str(), modsDirCanon.size()) == 0);
            bool fromDide = taggedDide || external;
            std::string canonLow = ToLowerA(Narrow(canonW));

            // Honor Import dide_mod.ini toggle & removals cleanly on Rescan/next launch
            if (fromDide && (!g_cfg.importDideModIni || !liveDideSet.count(canonLow))) continue;
            if (!seenCanonLow.insert(canonLow).second) continue;

            list.push_back(MakePakEntry(canonW, OrderKeyFromPath(canonW, modsDirCanon),
                                        DisplayNameFromPath(canonW, modsDirCanon), en, st, fromDide));
        }
    }

    // 2. Auto-discover *.pak / *.mpak in <GameDir>\mods\ (and 1-level subfolders)
    std::vector<std::wstring> diskPaks;
    auto scanFolder = [&](const std::wstring& folder) {
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((folder + L"*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (!EndsWithPakW(fd.cFileName)) continue;
            std::wstring canonW = CanonicalizeW(folder + fd.cFileName);
            if (!canonW.empty()) diskPaks.push_back(std::move(canonW));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    };

    DWORD modsAttr = GetFileAttributesW(modsDir.c_str());
    if (modsAttr != INVALID_FILE_ATTRIBUTES && (modsAttr & FILE_ATTRIBUTE_DIRECTORY)) {
        scanFolder(modsDir);
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((modsDir + L"*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
                if (IsSkippedSubfolder(fd.cFileName)) continue;
                scanFolder(modsDir + fd.cFileName + L"\\");
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }

    std::sort(diskPaks.begin(), diskPaks.end(), [](const std::wstring& a, const std::wstring& b) {
        return _wcsicmp(a.c_str(), b.c_str()) < 0;
    });

    for (const auto& canonW : diskPaks) {
        if (list.size() >= kMaxPakCount) break;
        std::string canonLow = ToLowerA(Narrow(canonW));
        if (!seenCanonLow.insert(canonLow).second) continue;
        list.push_back(MakePakEntry(canonW, OrderKeyFromPath(canonW, modsDirCanon),
                                    DisplayNameFromPath(canonW, modsDirCanon),
                                    g_cfg.autoEnableNew, PakStage::Default, false));
        foundNewDiskPak = true;
    }

    // 3. Append any newly discovered [CustomPak] entries from dide_mod.ini (read-only)
    int importedNewDide = 0;
    for (const auto& d : liveDide) {
        if (list.size() >= kMaxPakCount) break;
        if (!seenCanonLow.insert(d.canonLow).second) continue;
        list.push_back(MakePakEntry(d.canonPath, OrderKeyFromPath(d.canonPath, modsDirCanon),
                                    DisplayNameFromPath(d.canonPath, modsDirCanon), d.enabled, d.stage, true));
        ++importedNewDide;
    }
    if (importedNewDide > 0)
        Log("pak_loader: imported %d .pak entry/entries from dide_mod.ini ok", importedNewDide);

    // Restore live mount status for previously mounted paks
    if (preserveMountedFlags) {
        for (auto& p : list) {
            auto it = prevState.find(p.id);
            if (it != prevState.end()) {
                p.mounted = it->second.first;
                p.mountFailed = it->second.second;
            }
        }
    }

    g_paks = std::move(list);
    RecomputeConflictsLocked();
    g_configLoaded = true;

    // Persist load_order.txt automatically whenever mods\ contains .pak files and new ones were discovered
    if (!diskPaks.empty() && (!hadLoadOrderFile || foundNewDiskPak))
        SaveLoadOrderLocked();
}

// ---- Chrome Engine 6 VFS Mounting ----

static FsRemSourceFn ResolveRemSource() {
    FsRemSourceFn fn = g_fsRemSource.load(std::memory_order_acquire);
    if (!fn) {
        if (HMODULE fsMod = GetModuleHandleW(L"filesystem_x64_rwdi.dll")) {
            fn = (FsRemSourceFn)GetProcAddress(fsMod, "?rem_source@fs@@YA_NPEBD@Z");
            if (fn) g_fsRemSource.store(fn, std::memory_order_release);
        }
    }
    return fn;
}

static bool CallAddSourceSeh(FsAddSourceFn fn, const char* path, uint32_t flags) {
    if (!fn || !path) return false;
    __try { return fn(path, flags); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool CallRemSourceSeh(FsRemSourceFn fn, const char* path) {
    if (!fn || !path) return false;
    __try { return fn(path); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Mounts (or re-promotes) custom .pak entries in exact load order (0..N-1) so index N-1 sits at the VERY HEAD.
// Caller must hold MountLock (g_mountCs) so concurrent threads never interleave rem_source/add_source.
static void MountCustomPaksLocked(FsAddSourceFn origAdd, bool promoteOnlyAfterDlc, const char* reasonLabel) {
    struct MountJob {
        size_t idx;
        std::string id;
        std::string displayName;
        std::string fsPathAnsi;
        bool wasMounted;
        bool zipValid;
        bool loggedInvalid;
    };
    std::vector<MountJob> jobs;
    bool loaderEnabled = false;
    {
        PakLock lk;
        if (!g_configLoaded) ScanAndLoadAllLocked(false);
        loaderEnabled = g_cfg.enabled;
        if (loaderEnabled) {
            for (size_t i = 0; i < g_paks.size(); ++i) {
                const auto& p = g_paks[i];
                if (!p.enabled) continue;
                if (promoteOnlyAfterDlc && !EffectiveAfterDlc(p)) continue;
                jobs.push_back({i, p.id, p.displayName, p.fsPathAnsi, p.mounted, p.zipValid, p.loggedInvalid});
            }
        }
    }
    if (!loaderEnabled || jobs.empty() || !origAdd) return;

    FsRemSourceFn remFn = ResolveRemSource();
    int okCount = 0;
    int failCount = 0;
    int skippedInvalid = 0;
    ScopedBoolFlag guard(t_inCustomMount);

    for (const auto& j : jobs) {
        if (!j.zipValid) {
            ++skippedInvalid;
            if (!j.loggedInvalid) {
                Log("pak_loader: skipped invalid/corrupt archive '%s' (not a valid ZIP/.pak)", j.displayName.c_str());
                PakLock lk;
                for (auto& p : g_paks) if (p.id == j.id) { p.mountFailed = true; p.loggedInvalid = true; break; }
            }
            continue;
        }
        if (j.wasMounted && remFn)
            CallRemSourceSeh(remFn, j.fsPathAnsi.c_str());
        bool res = CallAddSourceSeh(origAdd, j.fsPathAnsi.c_str(), kPakMountFlags);
        {
            PakLock lk;
            for (auto& p : g_paks) {
                if (p.id == j.id) {
                    p.mounted = res;
                    p.mountFailed = !res;
                    break;
                }
            }
        }
        if (res) {
            ++okCount;
            if (!j.wasMounted)
                Log("pak_loader: mounted #%zu '%s' (%s) ok", j.idx + 1, j.displayName.c_str(), j.fsPathAnsi.c_str());
        } else {
            ++failCount;
            Log("pak_loader: WARNING fs::add_source returned false for '%s'", j.displayName.c_str());
        }
    }

    if (okCount > 0 || failCount > 0 || skippedInvalid > 0) {
        Log("pak_loader: %s -> %d mounted, %d failed, %d invalid skipped",
            reasonLabel ? reasonLabel : "mount", okCount, failCount, skippedInvalid);
    }
}

enum class ExternalPakLoader : int {
    None = 0,
    Dlmm = 1,
    DideMod = 2,
    Other = 3,
};

static INIT_ONCE g_extCheckOnce = INIT_ONCE_STATIC_INIT;
static std::atomic<int> g_extLoader{0};
static std::atomic<bool> g_extLogged{false};
static std::atomic<const char*> g_proxyModuleName{nullptr};

static const char* ExternalLoaderName(ExternalPakLoader kind) {
    switch (kind) {
        case ExternalPakLoader::Dlmm:    return "DLMM";
        case ExternalPakLoader::DideMod: return "dide_mod";
        case ExternalPakLoader::Other:   return "External .PAK Loader";
        default:                         return "none";
    }
}

static bool SectionContainsBytesSeh(const uint8_t* p, size_t sz, const uint8_t* needle, size_t nlen) {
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

static bool ModuleContainsBytesSeh(HMODULE mod, const uint8_t* needle, size_t nlen) {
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
        if (SectionContainsBytesSeh(base + va, sz, needle, nlen)) return true;
    }
    return false;
}

static bool ModuleContainsAsciiOrWideSeh(HMODULE mod, const char* ascii, const wchar_t* wide) {
    if (ascii && ModuleContainsBytesSeh(mod, (const uint8_t*)ascii, strlen(ascii))) return true;
    if (wide && ModuleContainsBytesSeh(mod, (const uint8_t*)wide, wcslen(wide) * sizeof(wchar_t))) return true;
    return false;
}

static BOOL CALLBACK CheckExternalPakLoaderCb(PINIT_ONCE, PVOID, PVOID*) {
    HMODULE ds = GetModuleHandleW(L"dsound.dll");
    if (!ds) return TRUE;

    wchar_t dsBuf[1024]{};
    DWORD dn = GetModuleFileNameW(ds, dsBuf, 1024);
    if (!dn || dn >= 1024) return TRUE;

    std::wstring gd = GameDir();
    if (gd.empty()) return TRUE;
    if (dn <= gd.size() || _wcsnicmp(dsBuf, gd.c_str(), gd.size()) != 0) return TRUE;

    // Ignore our own legacy DK05 dsound.dll if a user left it behind while upgrading to version.dll
    if (ModuleContainsAsciiOrWideSeh(ds, "DKMS_OnAddSource", L"DKMS_OnAddSource") ||
        ModuleContainsAsciiOrWideSeh(ds, "[DK_Loader]", L"[DK_Loader]")) {
        return TRUE;
    }

    // 1. Direct binary markers in dsound.dll (ASCII or UTF-16LE — works even on first run before .ini files exist)
    if (ModuleContainsAsciiOrWideSeh(ds, "dlmm_config.ini", L"dlmm_config.ini")) {
        g_extLoader.store((int)ExternalPakLoader::Dlmm, std::memory_order_release);
        return TRUE;
    }
    if (ModuleContainsAsciiOrWideSeh(ds, "dide_mod", L"dide_mod")) {
        g_extLoader.store((int)ExternalPakLoader::DideMod, std::memory_order_release);
        return TRUE;
    }

    // 2. Generic Chrome Engine filesystem hooking dsound.dll (avoids false positives on audio-only proxies like DSOAL)
    if (ModuleContainsAsciiOrWideSeh(ds, "?add_source@fs@@", L"?add_source@fs@@") ||
        ModuleContainsAsciiOrWideSeh(ds, "filesystem_x64_rwdi.dll", L"filesystem_x64_rwdi.dll")) {
        if (FileExistsW(ModsDirW() + L"dlmm_config.ini") || FileExistsW(ModsDirW() + L"mods.ini"))
            g_extLoader.store((int)ExternalPakLoader::Dlmm, std::memory_order_release);
        else if (FileExistsW(gd + L"dide_mod.ini"))
            g_extLoader.store((int)ExternalPakLoader::DideMod, std::memory_order_release);
        else
            g_extLoader.store((int)ExternalPakLoader::Other, std::memory_order_release);
        return TRUE;
    }

    return TRUE;
}

static ExternalPakLoader ActiveExternalPakLoader() {
    InitOnceExecuteOnce(&g_extCheckOnce, CheckExternalPakLoaderCb, nullptr, nullptr);
    return (ExternalPakLoader)g_extLoader.load(std::memory_order_acquire);
}

static void __cdecl CbNoOpAction(void*) {}

static bool IsDlcPakPathLow(const std::string& low) {
    return low.find("dw_dlc") != std::string::npos || low.find("datadlc") != std::string::npos;
}

static bool IsBaseEarlyPakLow(const std::string& low) {
    auto endsWith = [&](const char* suf) {
        size_t sl = strlen(suf);
        return low.size() >= sl && low.compare(low.size() - sl, sl, suf) == 0;
    };
    return endsWith("/data0.pak") || endsWith("/data1.pak") || endsWith("/data2.pak");
}

bool PakLoaderOnAddSource(const char* path, uint32_t flags, FsAddSourceFn origAddSource) {
    if (origAddSource && !g_origAddSource.load(std::memory_order_acquire))
        g_origAddSource.store(origAddSource, std::memory_order_release);
    FsAddSourceFn fn = origAddSource ? origAddSource : g_origAddSource.load(std::memory_order_acquire);
    if (!fn) return false;

    // If an external .PAK loader (DLMM or live dide_mod via dsound.dll) is active, pass straight through
    // so we never double-mount mods\ or interfere with its VFS hooks.
    ExternalPakLoader ext = ActiveExternalPakLoader();
    if (ext != ExternalPakLoader::None) {
        if (!g_extLogged.exchange(true, std::memory_order_acq_rel)) {
            Log("pak_loader: external .PAK loader detected (%s via dsound.dll) - yielding .PAK mounting to avoid conflicts ok",
                ExternalLoaderName(ext));
        }
        return CallAddSourceSeh(fn, path, flags);
    }

    bool ok = CallAddSourceSeh(fn, path, flags);
    if (!ok || !path || !*path || t_inCustomMount) return ok;

    std::string low = ToLowerA(path);
    for (char& c : low) if (c == '\\') c = '/';
    if (!EndsWithPakA(low)) return ok;

    if (g_gameMountLogCount.fetch_add(1, std::memory_order_relaxed) < 48)
        Log("pak_loader: game mount '%s' flags=0x%X ok", path, flags);

    bool isDlc = IsDlcPakPathLow(low);
    bool appended = (flags & kFsFlagAppend) != 0;

    MountLock mlk;
    if (!g_initialMounted.load(std::memory_order_acquire)) {
        if (!IsBaseEarlyPakLow(low)) {
            g_initialMounted.store(true, std::memory_order_release);
            MountCustomPaksLocked(fn, false, "initial mount");
        }
        return ok;
    }

    // If Dying Light subsequently prepends another .pak (e.g. DW_DLC17/DataDLC17_0.pak or DataEn.pak),
    // re-promote our custom .paks back to the HEAD of the .pak tier so they override cleanly!
    if (!appended) {
        std::string reason = std::string("re-promote above ") + path;
        MountCustomPaksLocked(fn, isDlc, reason.c_str());
    }
    return ok;
}

// Fallback IAT hook used only when DK_ModSettings.asi was loaded by a third-party ASI loader (not our version.dll).
static bool __cdecl FallbackEngineAddSource(const char* path, uint32_t flags) {
    return PakLoaderOnAddSource(path, flags, g_origAddSource.load(std::memory_order_acquire));
}

// Inspects engine_x64_rwdi.dll's fs::add_source IAT slot without modifying it.
static void* ReadEngineAddSourceIatSlot(HMODULE eng) {
    if (!eng) return nullptr;
    __try {
        auto base = (uint8_t*)eng;
        auto dos = (IMAGE_DOS_HEADER*)base;
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
        auto nt = (IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;
        auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (!dir.VirtualAddress) return nullptr;
        for (auto imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; ++imp) {
            if (_stricmp((const char*)(base + imp->Name), "filesystem_x64_rwdi.dll") != 0) continue;
            auto names = (IMAGE_THUNK_DATA64*)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
            auto slots = (IMAGE_THUNK_DATA64*)(base + imp->FirstThunk);
            for (; names->u1.AddressOfData; ++names, ++slots) {
                if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
                auto ibn = (IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);
                if (strcmp((const char*)ibn->Name, "?add_source@fs@@YA_NPEBDW4ENUM@FFSAddSourceFlags@@@Z") == 0)
                    return (void*)slots->u1.Function;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return nullptr;
}

static const char* DetectProxyModuleForSlot(void* curSlot) {
    if (!curSlot) return nullptr;
    if (HMODULE vm = GetModuleHandleW(L"version.dll")) {
        if (IsCodePtrInModule(vm, curSlot)) return "version.dll";
    }
    if (HMODULE ds = GetModuleHandleW(L"dsound.dll")) {
        if (IsCodePtrInModule(ds, curSlot)) return "dsound.dll";
    }
    return nullptr;
}

void PakLoaderSetProxyAddSource(FsAddSourceFn origAddSource) {
    if (origAddSource) {
        g_origAddSource.store(origAddSource, std::memory_order_release);
        g_hookedViaProxy.store(true, std::memory_order_release);
    }
}

void PakLoaderInit() {
    EnsurePakLock();
    MountLock mlk;

    ExternalPakLoader ext = ActiveExternalPakLoader();
    if (ext != ExternalPakLoader::None) {
        if (!g_extLogged.exchange(true, std::memory_order_acq_rel)) {
            Log("pak_loader: external .PAK loader detected (%s via dsound.dll) - yielding .PAK mounting to avoid conflicts ok",
                ExternalLoaderName(ext));
        }
        return;
    }

    HMODULE eng = GetModuleHandleW(L"engine_x64_rwdi.dll");
    void* curSlot = eng ? ReadEngineAddSourceIatSlot(eng) : nullptr;
    const char* proxyName = DetectProxyModuleForSlot(curSlot);
    if (proxyName) g_proxyModuleName.store(proxyName, std::memory_order_release);

    if (g_hookedViaProxy.load(std::memory_order_acquire)) {
        Log("pak_loader: engine fs::add_source hook active via %s proxy ok",
            proxyName ? proxyName : "version.dll");
        return;
    }
    if (!eng) return;

    // Guard against 250 ms FallbackStartThread race: never double-hook if version.dll or legacy dsound.dll owns engine's IAT slot!
    if (proxyName) {
        g_hookedViaProxy.store(true, std::memory_order_release);
        Log("pak_loader: detected active %s proxy fs::add_source hook (skipping duplicate IAT patch) ok", proxyName);
        return;
    }

    void* orig = nullptr;
    if (HookIat(eng, "filesystem_x64_rwdi.dll",
                "?add_source@fs@@YA_NPEBDW4ENUM@FFSAddSourceFlags@@@Z",
                (void*)FallbackEngineAddSource, &orig)) {
        g_origAddSource.store((FsAddSourceFn)orig, std::memory_order_release);
        Log("pak_loader: standalone engine fs::add_source IAT hook: ok (orig=%p)", orig);
    } else {
        Log("pak_loader: standalone engine fs::add_source IAT hook: unavailable");
    }
}

// ---- Native Pause-Menu UI ("PAK MODS" Tab via DKMS_API) ----

static void RegisterPakUiLocked();

static int __cdecl CbGetEnabled(void*) { PakLock lk; return g_cfg.enabled ? 1 : 0; }
static void __cdecl CbSetEnabled(int v, void*) { PakLock lk; g_cfg.enabled = (v != 0); g_cfgDirty = true; }
static int __cdecl CbGetAfterDlc(void*) { PakLock lk; return g_cfg.loadAfterDlc ? 1 : 0; }
static void __cdecl CbSetAfterDlc(int v, void*) { PakLock lk; g_cfg.loadAfterDlc = (v != 0); g_cfgDirty = true; g_uiNeedsRebuild = true; RecomputeConflictsLocked(); }
static int __cdecl CbGetAutoNew(void*) { PakLock lk; return g_cfg.autoEnableNew ? 1 : 0; }
static void __cdecl CbSetAutoNew(int v, void*) { PakLock lk; g_cfg.autoEnableNew = (v != 0); g_cfgDirty = true; }
static int __cdecl CbGetImportDide(void*) { PakLock lk; return g_cfg.importDideModIni ? 1 : 0; }
static void __cdecl CbSetImportDide(int v, void*) { PakLock lk; g_cfg.importDideModIni = (v != 0); g_cfgDirty = true; g_uiNeedsRebuild = true; }

static int __cdecl CbGetPakEnabled(void* ud) {
    auto* tok = (PakUiToken*)ud;
    if (!tok) return 0;
    PakLock lk;
    for (const auto& p : g_paks)
        if (p.id == tok->pakId) return p.enabled ? 1 : 0;
    return 0;
}

static void __cdecl CbSetPakEnabled(int v, void* ud) {
    auto* tok = (PakUiToken*)ud;
    if (!tok) return;
    PakLock lk;
    for (auto& p : g_paks) {
        if (p.id == tok->pakId) {
            bool nxt = (v != 0);
            if (p.enabled != nxt) {
                p.enabled = nxt;
                g_orderDirty = true;
                g_uiNeedsRebuild = true;
                RecomputeConflictsLocked();
                Log("pak_loader: toggled '%s' -> %s (takes effect on restart)", p.displayName.c_str(), nxt ? "ON" : "OFF");
            }
            return;
        }
    }
}

static int __cdecl CbGetPakOrder(void* ud) {
    auto* tok = (PakUiToken*)ud;
    if (!tok) return 1;
    PakLock lk;
    for (size_t i = 0; i < g_paks.size(); ++i)
        if (g_paks[i].id == tok->pakId) return (int)i + 1;
    return 1;
}

static void __cdecl CbSetPakOrder(int newPos1Based, void* ud) {
    auto* tok = (PakUiToken*)ud;
    if (!tok) return;
    bool moved = false;
    {
        PakLock lk;
        if (g_paks.size() < 2) return;
        int oldIdx = -1;
        for (int i = 0; i < (int)g_paks.size(); ++i)
            if (g_paks[(size_t)i].id == tok->pakId) { oldIdx = i; break; }
        if (oldIdx < 0) return;
        int newIdx = std::clamp(newPos1Based - 1, 0, (int)g_paks.size() - 1);
        if (newIdx == oldIdx) return;
        if (newIdx < oldIdx)
            std::rotate(g_paks.begin() + newIdx, g_paks.begin() + oldIdx, g_paks.begin() + oldIdx + 1);
        else
            std::rotate(g_paks.begin() + oldIdx, g_paks.begin() + oldIdx + 1, g_paks.begin() + newIdx + 1);
        g_orderDirty = true;
        g_uiNeedsRebuild = true;
        moved = true;
        Log("pak_loader: moved '%s' priority #%d -> #%d ok",
            g_paks[(size_t)newIdx].displayName.c_str(), oldIdx + 1, newIdx + 1);
    }
    // Refresh all Priority sliders in-place without rebuilding the list mid-drag (zero cursor jump!)
    if (moved) {
        if (const DKMS_API* api = RegistryGetApi()) api->refresh_ui();
    }
}

static void __cdecl CbPakSave(void*) {
    if (ActiveExternalPakLoader() != ExternalPakLoader::None) return;
    PakLock lk;
    if (g_cfgDirty) SaveSettingsIniLocked();
    if (g_orderDirty) {
        RecomputeConflictsLocked();
        SaveLoadOrderLocked();
    }
}

static void __cdecl CbPakReset(void*) {
    if (ActiveExternalPakLoader() != ExternalPakLoader::None) return;
    PakLock lk;
    g_cfg = PakLoaderConfig{};
    for (auto& p : g_paks) p.enabled = true;
    std::sort(g_paks.begin(), g_paks.end(), [](const PakEntry& a, const PakEntry& b) {
        return _stricmp(a.displayName.c_str(), b.displayName.c_str()) < 0;
    });
    RecomputeConflictsLocked();
    SaveSettingsIniLocked();
    if (!g_paks.empty()) SaveLoadOrderLocked();
    RegisterPakUiLocked();
    Log("pak_loader: reset defaults & alphabetical load order ok");
}

static void __cdecl CbPakRescan(void*) {
    if (ActiveExternalPakLoader() != ExternalPakLoader::None) return;
    PakLock lk;
    if (g_cfgDirty) SaveSettingsIniLocked();
    if (g_orderDirty) SaveLoadOrderLocked();
    ScanAndLoadAllLocked(true);
    RegisterPakUiLocked();
    Log("pak_loader: manual rescan complete -> %zu .pak mod(s) ok", g_paks.size());
}

static void __cdecl CbPakPanelOpen(void*) {
    if (ActiveExternalPakLoader() != ExternalPakLoader::None) return;
    PakLock lk;
    if (g_uiNeedsRebuild) {
        g_uiNeedsRebuild = false;
        RecomputeConflictsLocked();
        RegisterPakUiLocked();
    }
}

static std::string BuildPakDescription(const PakEntry& p, size_t idx, size_t total) {
    std::string status;
    if (!p.zipValid) {
        status = "INVALID ZIP (SKIPPED)";
    } else if (!g_cfg.enabled) {
        status = p.mounted ? "MOUNTED (LOADER OFF - RESTART)" : "LOADER DISABLED";
    } else if (p.mounted && p.enabled) {
        status = "MOUNTED";
    } else if (p.mounted && !p.enabled) {
        status = "MOUNTED (RESTART TO DISABLE)";
    } else if (!p.mounted && p.enabled) {
        status = p.mountFailed ? "MOUNT FAILED" : "ENABLED (RESTART TO LOAD)";
    } else {
        status = "DISABLED";
    }

    std::string desc = "Status: " + status + " | Priority: #" + std::to_string(idx + 1) + "/" + std::to_string(total);
    desc += EffectiveAfterDlc(p) ? " (After DLC)" : " (After Main)";
    if (p.zipValid) {
        if (p.zip64) desc += " | ZIP64 (" + FormatByteSize(p.fileSizeBytes) + ")";
        else desc += " | " + std::to_string(p.entryCount) + (p.entryCount == 1 ? " file (" : " files (") + FormatByteSize(p.fileSizeBytes) + ")";
    }
    if (p.fromDideIni) desc += " | Source: dide_mod.ini";
    else desc += " | mods\\" + p.orderKey;

    if (!p.zipValid) {
        desc += "  Warning: File is not a valid ZIP/.pak archive (check if it is .rar/.7z or corrupted).";
    } else if (p.missingDataRoot) {
        desc += "  Warning: No 'data/' root folder inside archive (files may not override vanilla paths).";
    } else if (!p.conflictSummary.empty()) {
        desc += "  " + p.conflictSummary;
    } else {
        desc += "  Restart Dying Light for .pak changes to take effect.";
    }
    return desc;
}

static void RegisterPakUiLocked() {
    const DKMS_API* api = RegistryGetApi();
    if (!api) return;

    if (g_pakModHandle) {
        api->unregister_mod(g_pakModHandle);
        g_pakModHandle = 0;
    }

    DKMS_ModDesc desc{};
    desc.struct_size = sizeof(DKMS_ModDesc);
    desc.id = "dk.pakloader";
    desc.name = "PAK MODS";
    desc.version = DKMS_VERSION;
    desc.author = "DK05";
    desc.description = "Built-in .PAK mod loader & load-order manager. Drop .pak files into Dying Light\\mods\\ (or use an existing dide_mod.ini).";
    desc.on_save = CbPakSave;
    desc.on_reset = CbPakReset;
    desc.on_panel_open = CbPakPanelOpen;

    g_pakModHandle = api->register_mod(&desc);
    if (!g_pakModHandle) return;

    ExternalPakLoader ext = ActiveExternalPakLoader();
    if (ext != ExternalPakLoader::None) {
        DKMS_CatHandle catExt = api->add_category(g_pakModHandle, "external_loader", "External .PAK Loader Active");
        std::string extName = ExternalLoaderName(ext);
        std::string rowLbl = extName + " Detected (dsound.dll)";
        std::string rowDesc =
            extName + " is active via dsound.dll, so DK_ModSettings automatically paused its built-in .PAK loader "
            "to avoid double-mounting mods\\. Manage your .pak mods in " + extName +
            ", or delete dsound.dll to use DK_ModSettings' built-in .PAK loader instead.";
        api->add_action(g_pakModHandle, catExt, "ext_loader_yielded",
                        rowLbl.c_str(), "YIELDED", rowDesc.c_str(), CbNoOpAction, nullptr);
        g_uiRegistered = true;
        g_uiNeedsRebuild = false;
        return;
    }

    // Category 1: Installed .PAK Mods
    DKMS_CatHandle catPaks = api->add_category(g_pakModHandle, "installed_paks", "Installed .PAK Mods");
    if (g_paks.empty()) {
        api->add_action(
            g_pakModHandle, catPaks, "no_paks_rescan",
            "No .PAK Mods Found in mods\\", "RESCAN",
            "Drop any .pak mod files into Dying Light\\mods\\ (subfolders supported) and restart Dying Light, or click Rescan.",
            CbPakRescan, nullptr);
    } else {
        for (size_t i = 0; i < g_paks.size(); ++i) {
            const auto& p = g_paks[i];
            void* ud = InternPakTokenLocked(p.id);

            std::string lbl = "#" + std::to_string(i + 1) + "  " +
                              TruncatePakLabel(p.displayName, p.zipValid ? 30 : 22);
            if (!p.zipValid) lbl += " [INVALID]";
            std::string itemDesc = BuildPakDescription(p, i, g_paks.size());
            std::string itemId = "pak_en_" + std::to_string(i);
            api->add_toggle(g_pakModHandle, catPaks, itemId.c_str(), lbl.c_str(), itemDesc.c_str(),
                            1, CbGetPakEnabled, CbSetPakEnabled, ud);
        }
    }

    // Category 2: Load Order (Priority) — shown whenever 2+ .pak mods exist
    if (g_paks.size() >= 2) {
        DKMS_CatHandle catOrder = api->add_category(g_pakModHandle, "load_order", "Load Order (Priority)");
        int total = (int)g_paks.size();
        for (size_t i = 0; i < g_paks.size(); ++i) {
            const auto& p = g_paks[i];
            void* ud = InternPakTokenLocked(p.id);

            std::string itemId = "pak_ord_" + std::to_string(i);
            std::string oDesc = "Adjust load priority for " + p.displayName +
                                " (#1 = loads first/lowest, #" + std::to_string(total) +
                                " = loads last/highest, overrides lower numbers). Saves to mods\\load_order.txt.";
            std::string shortName = TruncatePakLabel(p.displayName, 26);
            api->add_int(g_pakModHandle, catOrder, itemId.c_str(), shortName.c_str(), oDesc.c_str(),
                         1, total, 1, (int)i + 1, "#%d", CbGetPakOrder, CbSetPakOrder, ud);
        }
    }

    // Category 3: Loader Settings
    DKMS_CatHandle catCfg = api->add_category(g_pakModHandle, "loader_settings", "Loader Settings");
    api->add_toggle(g_pakModHandle, catCfg, "pak_enabled", "Enable .PAK Mod Loader",
                    "Master switch for mounting custom .pak files at game startup. Changes take effect after restarting Dying Light.",
                    1, CbGetEnabled, CbSetEnabled, nullptr);
    api->add_toggle(g_pakModHandle, catCfg, "pak_after_dlc", "Override DLC Files (After DLC)",
                    "Re-promotes custom .pak mods above DLC archives (The Following, Bozak, etc.) so your mods can override DLC files too.",
                    1, CbGetAfterDlc, CbSetAfterDlc, nullptr);
    api->add_toggle(g_pakModHandle, catCfg, "pak_auto_new", "Auto-Enable New .PAK Files",
                    "Automatically enables newly added .pak files dropped into Dying Light\\mods\\ on next launch.",
                    1, CbGetAutoNew, CbSetAutoNew, nullptr);
    api->add_toggle(g_pakModHandle, catCfg, "pak_import_dide", "Import dide_mod.ini",
                    "Automatically loads [CustomPak] entries from an existing dide_mod.ini in the Dying Light folder (read-only).",
                    1, CbGetImportDide, CbSetImportDide, nullptr);
    api->add_action(g_pakModHandle, catCfg, "pak_rescan", "Rescan mods\\ Folder", "RESCAN",
                    "Rescans Dying Light\\mods\\ and dide_mod.ini for added or removed .pak files and refreshes conflict checks.",
                    CbPakRescan, nullptr);

    g_uiRegistered = true;
    g_uiNeedsRebuild = false;
}

void PakLoaderEnsureMountedAndRegisterUi() {
    EnsurePakLock();
    ExternalPakLoader ext = ActiveExternalPakLoader();
    if (ext != ExternalPakLoader::None) {
        if (!g_extLogged.exchange(true, std::memory_order_acq_rel)) {
            Log("pak_loader: external .PAK loader detected (%s via dsound.dll) - yielding .PAK mounting to avoid conflicts ok",
                ExternalLoaderName(ext));
        }
        PakLock lk;
        if (!g_uiRegistered) {
            RegisterPakUiLocked();
            Log("pak_loader: registered 'PAK MODS' tab (external=%s, yielded) ok", ExternalLoaderName(ext));
        }
        return;
    }

    // Fallback mount if DK_ModSettings was loaded late by a third-party ASI loader after Data3.pak
    {
        MountLock mlk;
        if (!g_initialMounted.load(std::memory_order_acquire)) {
            FsAddSourceFn addFn = g_origAddSource.load(std::memory_order_acquire);
            if (!addFn) {
                if (HMODULE fsMod = GetModuleHandleW(L"filesystem_x64_rwdi.dll"))
                    addFn = (FsAddSourceFn)GetProcAddress(fsMod, "?add_source@fs@@YA_NPEBDW4ENUM@FFSAddSourceFlags@@@Z");
            }
            if (addFn) {
                g_initialMounted.store(true, std::memory_order_release);
                MountCustomPaksLocked(addFn, false, "late fallback mount");
            }
        }
    }
    PakLock lk;
    if (!g_configLoaded) ScanAndLoadAllLocked(true);
    if (!g_uiRegistered || g_uiNeedsRebuild) {
        if (g_cfgDirty) SaveSettingsIniLocked();
        if (g_orderDirty) SaveLoadOrderLocked();
        RecomputeConflictsLocked();
        RegisterPakUiLocked();
        Log("pak_loader: registered 'PAK MODS' tab (%zu .pak mod(s), enabled=%d, afterDlc=%d) ok",
            g_paks.size(), (int)g_cfg.enabled, (int)g_cfg.loadAfterDlc);
    }
}

#ifdef DKMS_DEV
struct TtlStrAOut {
    char* data;
    uint32_t size;
    uint32_t cap;
};

static bool CallGetSourceNameSeh(void* fnPtr, const char* virtPath, std::string& outSrc) {
    typedef TtlStrAOut*(__fastcall* GetSrcFn)(TtlStrAOut* ret, const char* path);
    typedef void(__cdecl* FreeFn)(void*);
    HMODULE ucrt = GetModuleHandleW(L"ucrtbase.dll");
    auto freeFn = ucrt ? (FreeFn)GetProcAddress(ucrt, "free") : nullptr;
    __try {
        TtlStrAOut s{};
        ((GetSrcFn)fnPtr)(&s, virtPath);
        if (s.data && s.size > 0) outSrc.assign(s.data, s.size);
        if (s.data && freeFn) freeFn(s.data);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool ReadVfsPreviewSeh(HMODULE fsMod, const char* virtPath, std::string& outPreview, uint64_t& outLen) {
    typedef void*(__cdecl* FsOpenFn)(const char* path, int mode, int flags);
    typedef uint64_t(__cdecl* FsReadFn)(void* f, void* buf, uint64_t n);
    typedef uint64_t(__cdecl* FsLenFn)(void* f);
    typedef void(__cdecl* FsCloseFn)(void* f);
    auto openFn  = (FsOpenFn)GetProcAddress(fsMod, "?open@fs@@YAPEAUSFsFile@@PEBDW4TYPE@EFSMode@@W4FLAGS@FFSOpenFlags@@@Z");
    auto readFn  = (FsReadFn)GetProcAddress(fsMod, "?read@fs@@YA_KPEAUSFsFile@@PEAX_K@Z");
    auto lenFn   = (FsLenFn)GetProcAddress(fsMod, "?length@fs@@YA_KPEAUSFsFile@@@Z");
    auto closeFn = (FsCloseFn)GetProcAddress(fsMod, "?close@fs@@YAXPEAUSFsFile@@@Z");
    if (!openFn || !readFn || !lenFn || !closeFn) return false;
    __try {
        void* f = openFn(virtPath, 0 /*EFSMode::READ*/, 0);
        if (!f) return false;
        outLen = lenFn(f);
        char buf[160]{};
        uint64_t want = std::min<uint64_t>(outLen, sizeof(buf) - 1);
        uint64_t got = (want > 0) ? readFn(f, buf, want) : 0;
        closeFn(f);
        for (uint64_t i = 0; i < got; ++i) {
            if (buf[i] == '\r' || buf[i] == '\n') { buf[i] = '\0'; break; }
            if ((unsigned char)buf[i] < 0x20) buf[i] = ' ';
        }
        outPreview = buf;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void DevPakDump() {
    PakLock lk;
    ExternalPakLoader ext = ActiveExternalPakLoader();
    Log("pakdump: enabled=%d afterDlc=%d autoNew=%d importDide=%d initMounted=%d external=%s count=%zu ok",
        (int)g_cfg.enabled, (int)g_cfg.loadAfterDlc, (int)g_cfg.autoEnableNew,
        (int)g_cfg.importDideModIni, (int)g_initialMounted.load(std::memory_order_acquire),
        ExternalLoaderName(ext), g_paks.size());
    for (size_t i = 0; i < g_paks.size(); ++i) {
        const auto& p = g_paks[i];
        Log("  pak[%zu] name='%s' en=%d mnt=%d fail=%d dide=%d stage=%d valid=%d files=%d noData=%d ov=%d ovBy=%d conflict='%s'",
            i, p.displayName.c_str(), (int)p.enabled, (int)p.mounted, (int)p.mountFailed,
            (int)p.fromDideIni, (int)p.stage, (int)p.zipValid, p.entryCount, (int)p.missingDataRoot,
            p.overridesCount, p.overriddenByCount, p.conflictSummary.c_str());
    }
}

void DevPakCheckFile(const char* virtPath) {
    if (!virtPath || !*virtPath) return;
    HMODULE fsMod = GetModuleHandleW(L"filesystem_x64_rwdi.dll");
    if (!fsMod) { Log("FAIL pakcheck: filesystem_x64_rwdi.dll not loaded"); return; }
    void* getSrcFn = (void*)GetProcAddress(fsMod, "?get_source_name@fs@@YA?AV?$string_base@D@ttl@@PEBD@Z");
    std::string src;
    bool gotSrc = getSrcFn && CallGetSourceNameSeh(getSrcFn, virtPath, src);
    std::string preview;
    uint64_t len = 0;
    bool gotRead = ReadVfsPreviewSeh(fsMod, virtPath, preview, len);
    Log("pakcheck: '%s' -> src='%s' read=%d len=%llu head='%s' ok",
        virtPath, gotSrc ? src.c_str() : "<err>", (int)gotRead, (unsigned long long)len, preview.c_str());
}

void DevPakToggle(int idx, int enableVal) {
    PakLock lk;
    if (idx < 0 || idx >= (int)g_paks.size()) { Log("FAIL dev paktoggle: bad idx %d", idx); return; }
    g_paks[(size_t)idx].enabled = (enableVal != 0);
    RecomputeConflictsLocked();
    SaveLoadOrderLocked();
    g_uiNeedsRebuild = true;
    RegisterPakUiLocked();
    Log("dev paktoggle: [%d] '%s' -> %d ok", idx, g_paks[(size_t)idx].displayName.c_str(), (int)g_paks[(size_t)idx].enabled);
}

void DevPakMove(int idx, int newPos1Based) {
    PakLock lk;
    if (idx < 0 || idx >= (int)g_paks.size()) { Log("FAIL dev pakmove: bad idx %d", idx); return; }
    int newIdx = std::clamp(newPos1Based - 1, 0, (int)g_paks.size() - 1);
    if (newIdx != idx) {
        if (newIdx < idx)
            std::rotate(g_paks.begin() + newIdx, g_paks.begin() + idx, g_paks.begin() + idx + 1);
        else
            std::rotate(g_paks.begin() + idx, g_paks.begin() + idx + 1, g_paks.begin() + newIdx + 1);
    }
    RecomputeConflictsLocked();
    SaveLoadOrderLocked();
    g_uiNeedsRebuild = true;
    RegisterPakUiLocked();
    Log("dev pakmove: %d -> #%d ('%s') ok", idx, newIdx + 1, g_paks[(size_t)newIdx].displayName.c_str());
}

void DevPakRescan() {
    CbPakRescan(nullptr);
}
#endif

}  // namespace dkms

// Exported hooks invoked directly by our shared version.dll proxy (before WinMain mounts any .pak)
extern "C" __declspec(dllexport) void __cdecl DKMS_SetProxyAddSource(dkms::FsAddSourceFn origAddSource) {
    dkms::PakLoaderSetProxyAddSource(origAddSource);
}

extern "C" __declspec(dllexport) bool __cdecl DKMS_OnAddSource(const char* path, uint32_t flags, dkms::FsAddSourceFn origAddSource) {
    return dkms::PakLoaderOnAddSource(path, flags, origAddSource);
}
