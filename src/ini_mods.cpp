// Declarative drop-in INI mod settings loader for DK_ModSettings (author: DK05)
// Allows any mod maker to expose settings in Dying Light's Pause Menu by dropping a simple
// .ini schema file into <Dying Light>\DK_ModSettings\<ModName>.ini — zero C++ required.
#include "ini_mods.h"
#include "registry.h"
#include <shlobj.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dkms {

static constexpr size_t kMaxIniFiles     = 256;
static constexpr DWORD  kMaxIniFileBytes = 512 * 1024;
static constexpr size_t kMaxIniSettings  = 512;
static constexpr size_t kMaxIniChoices   = 64;
static constexpr size_t kMaxIniCats      = 32;

struct IniModData;

struct IniSettingData {
    IniModData* owner = nullptr;
    DKMS_SettingType type = DKMS_TYPE_TOGGLE;
    std::string id;
    std::string category;
    std::string label;
    std::string description;
    std::string fmt;

    // Target config INI mapping
    std::wstring targetSection;
    std::wstring targetKey;

    // Typed bounds / choices
    int minInt = 0, maxInt = 100, stepInt = 1, defInt = 0;
    float minFloat = 0.0f, maxFloat = 1.0f, stepFloat = 0.1f, defFloat = 0.0f;
    bool allowUnbind = false;
    std::vector<std::string> choices;

    // Formatting style when writing back to target ConfigFile
    enum class ToggleStyle { Int01, BoolTF, OnOff };
    ToggleStyle toggleStyle = ToggleStyle::Int01;
    bool choiceStoreName = true;
    bool keyStoreHex = false;

    // Live cached value
    int curInt = 0;
    float curFloat = 0.0f;
    bool dirty = false;
};

struct IniModData {
    DKMS_ModHandle handle = 0;
    std::string id;
    std::string name;
    std::string version;
    std::string author;
    std::string description;
    std::wstring configPath;
    std::vector<std::unique_ptr<IniSettingData>> settings;
};

static std::vector<std::unique_ptr<IniModData>> g_iniMods;
static std::string g_lastDirSig;
static bool g_scannedOnce = false;

static std::string Trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

static std::string ToLowerAscii(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

static bool EndsWithIni(const wchar_t* name) {
    if (!name) return false;
    size_t n = wcslen(name);
    if (n < 5) return false;
    const wchar_t* ext = name + (n - 4);
    return ext[0] == L'.' &&
           (ext[1] == L'i' || ext[1] == L'I') &&
           (ext[2] == L'n' || ext[2] == L'N') &&
           (ext[3] == L'i' || ext[3] == L'I');
}

static std::wstring DocsOutRoot() {
    static const std::wstring cached = []() {
        wchar_t* docs = nullptr;
        std::wstring base;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs)) && docs) {
            base = docs;
            CoTaskMemFree(docs);
        } else {
            base = GameDir();
        }
        if (!base.empty() && base.back() != L'\\') base += L'\\';
        return base + L"DyingLight\\out\\";
    }();
    return cached;
}

static bool EndsWithAllowedConfigExt(const std::string& low) {
    if (low.size() < 5) return false;
    std::string ext = low.substr(low.size() - 4);
    return ext == ".ini" || ext == ".cfg";
}

static std::wstring CanonicalizePath(const std::wstring& path) {
    wchar_t buf[MAX_PATH * 2]{};
    DWORD n = GetFullPathNameW(path.c_str(), (DWORD)(sizeof(buf) / sizeof(buf[0])), buf, nullptr);
    if (n == 0 || n >= (DWORD)(sizeof(buf) / sizeof(buf[0]))) return {};
    return std::wstring(buf, n);
}

static bool PathStartsWithDir(const std::wstring& fullPath, const std::wstring& dirPrefix) {
    if (dirPrefix.empty() || fullPath.size() <= dirPrefix.size()) return false;
    return _wcsnicmp(fullPath.c_str(), dirPrefix.c_str(), dirPrefix.size()) == 0;
}

// Resolve ConfigFile safely inside <GameDir> or <Documents\DyingLight\out\>
// Enforces .ini/.cfg extension, blocks path traversal/illegal chars, and protects DK_ModSettings\ & saves.
static std::wstring ResolveConfigPath(const std::string& relUtf8) {
    std::string p = Trim(relUtf8);
    if (p.empty() || p.size() > 240) return {};
    for (unsigned char c : p) {
        if (c < 0x20 || c == '<' || c == '>' || c == ':' || c == '"' || c == '|' || c == '?' || c == '*')
            return {};
    }
    if (p.find("..") != std::string::npos) return {};
    for (char& c : p) if (c == '/') c = '\\';
    if (p.front() == '\\' || p.back() == '\\') return {};

    std::string low = ToLowerAscii(p);
    if (!EndsWithAllowedConfigExt(low)) return {};

    bool underDocs = (low.rfind("documents\\", 0) == 0);
    std::wstring root = underDocs ? DocsOutRoot() : GameDir();
    std::string tail = underDocs ? p.substr(10) : p;
    if (tail.empty() || tail.front() == '\\') return {};

    std::wstring canonRoot = CanonicalizePath(root);
    if (canonRoot.empty()) return {};
    if (canonRoot.back() != L'\\') canonRoot.push_back(L'\\');

    std::wstring canonTarget = CanonicalizePath(canonRoot + Widen(tail));
    if (canonTarget.empty() || !PathStartsWithDir(canonTarget, canonRoot)) return {};

    // Never allow ConfigFile to overwrite mod schema files in DK_ModSettings\ or game saves in Documents\DyingLight\out\save(s)\!
    if (!underDocs) {
        std::wstring schemaDir = canonRoot + L"DK_ModSettings\\";
        if (PathStartsWithDir(canonTarget, schemaDir)) return {};
    } else {
        if (PathStartsWithDir(canonTarget, canonRoot + L"save\\") ||
            PathStartsWithDir(canonTarget, canonRoot + L"saves\\"))
            return {};
    }
    return canonTarget;
}

static std::string ReadTargetStr(const IniSettingData& st) {
    if (!st.owner || st.owner->configPath.empty() || st.targetSection.empty() || st.targetKey.empty())
        return {};
    wchar_t buf[256]{};
    DWORD n = GetPrivateProfileStringW(st.targetSection.c_str(), st.targetKey.c_str(), L"\x01__MISSING__",
                                       buf, 256, st.owner->configPath.c_str());
    if (n == 0 || wcscmp(buf, L"\x01__MISSING__") == 0) return {};
    return Trim(Narrow(std::wstring(buf, n)));
}

static void EnsureParentDir(const std::wstring& filePath) {
    size_t sl = filePath.find_last_of(L"\\/");
    if (sl != std::wstring::npos && sl > 2) {
        std::wstring dir = filePath.substr(0, sl);
        SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    }
}

static std::string FormatFloatClean(float v) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%.6f", (double)v);
    std::string s = buf;
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    if (s == "-0" || s.empty()) s = "0";
    return s;
}

static void LoadSettingFromConfig(IniSettingData& st) {
    st.dirty = false;
    std::string raw = ReadTargetStr(st);
    switch (st.type) {
        case DKMS_TYPE_TOGGLE: {
            if (raw.empty()) { st.curInt = st.defInt ? 1 : 0; return; }
            std::string low = ToLowerAscii(raw);
            if (low == "true" || low == "false") st.toggleStyle = IniSettingData::ToggleStyle::BoolTF;
            else if (low == "on" || low == "off") st.toggleStyle = IniSettingData::ToggleStyle::OnOff;
            st.curInt = (low == "1" || low == "true" || low == "on" || low == "yes") ? 1 : 0;
            break;
        }
        case DKMS_TYPE_CHOICE: {
            if (st.choices.empty()) { st.curInt = 0; return; }
            if (raw.empty()) { st.curInt = st.defInt; return; }
            std::string low = ToLowerAscii(raw);
            for (int i = 0; i < (int)st.choices.size(); ++i) {
                if (ToLowerAscii(st.choices[(size_t)i]) == low) {
                    st.curInt = i;
                    return;
                }
            }
            char* end = nullptr;
            long idx = strtol(raw.c_str(), &end, 10);
            if (end && *end == '\0')
                st.curInt = std::clamp((int)idx, 0, (int)st.choices.size() - 1);
            else
                st.curInt = st.defInt;
            break;
        }
        case DKMS_TYPE_INT: {
            if (raw.empty()) { st.curInt = st.defInt; return; }
            char* end = nullptr;
            long v = strtol(raw.c_str(), &end, 10);
            st.curInt = (end && *end == '\0') ? std::clamp((int)v, st.minInt, st.maxInt) : st.defInt;
            break;
        }
        case DKMS_TYPE_FLOAT: {
            if (raw.empty()) { st.curFloat = st.defFloat; return; }
            char* end = nullptr;
            float v = strtof(raw.c_str(), &end);
            st.curFloat = (end && *end == '\0' && std::isfinite(v))
                ? std::clamp(v, st.minFloat, st.maxFloat)
                : st.defFloat;
            break;
        }
        case DKMS_TYPE_KEYBIND: {
            if (raw.empty()) { st.curInt = st.defInt; return; }
            st.curInt = ParseVkName(raw);
            break;
        }
        default: break;
    }
}

static void WriteSettingToConfig(const IniSettingData& st) {
    if (!st.owner || st.owner->configPath.empty() || st.targetSection.empty() || st.targetKey.empty())
        return;
    std::string val;
    switch (st.type) {
        case DKMS_TYPE_TOGGLE: {
            if (st.toggleStyle == IniSettingData::ToggleStyle::BoolTF) val = st.curInt ? "true" : "false";
            else if (st.toggleStyle == IniSettingData::ToggleStyle::OnOff) val = st.curInt ? "on" : "off";
            else val = st.curInt ? "1" : "0";
            break;
        }
        case DKMS_TYPE_CHOICE: {
            int idx = std::clamp(st.curInt, 0, std::max(0, (int)st.choices.size() - 1));
            if (st.choiceStoreName && !st.choices.empty()) val = st.choices[(size_t)idx];
            else val = std::to_string(idx);
            break;
        }
        case DKMS_TYPE_INT:
            val = std::to_string(st.curInt);
            break;
        case DKMS_TYPE_FLOAT: {
            val = FormatFloatClean(st.curFloat);
            break;
        }
        case DKMS_TYPE_KEYBIND: {
            if (st.keyStoreHex) {
                char buf[16];
                snprintf(buf, sizeof(buf), "0x%02X", st.curInt & 0xFF);
                val = buf;
            } else {
                val = FormatVkName(st.curInt);
            }
            break;
        }
        default: return;
    }
    WritePrivateProfileStringW(st.targetSection.c_str(), st.targetKey.c_str(),
                               Widen(val).c_str(), st.owner->configPath.c_str());
}

static int __cdecl IniGetInt(void* ud) {
    auto* st = (IniSettingData*)ud;
    return st ? st->curInt : 0;
}
static void __cdecl IniSetInt(int v, void* ud) {
    auto* st = (IniSettingData*)ud;
    if (st) { st->curInt = v; st->dirty = true; }
}
static float __cdecl IniGetFloat(void* ud) {
    auto* st = (IniSettingData*)ud;
    return st ? st->curFloat : 0.0f;
}
static void __cdecl IniSetFloat(float v, void* ud) {
    auto* st = (IniSettingData*)ud;
    if (st) { st->curFloat = v; st->dirty = true; }
}
static void __cdecl IniOnPanelOpen(void* ud) {
    auto* m = (IniModData*)ud;
    if (!m) return;
    for (auto& st : m->settings) LoadSettingFromConfig(*st);
}
static void __cdecl IniOnSave(void* ud) {
    auto* m = (IniModData*)ud;
    if (!m || m->configPath.empty()) return;
    bool anyDirty = false;
    for (const auto& st : m->settings) {
        if (st && st->dirty) { anyDirty = true; break; }
    }
    if (!anyDirty) return;
    EnsureParentDir(m->configPath);
    for (auto& st : m->settings) {
        if (st && st->dirty) {
            WriteSettingToConfig(*st);
            st->dirty = false;
        }
    }
}

struct RawSection {
    std::string header;
    std::vector<std::pair<std::string, std::string>> kv;
};

static std::string FindVal(const RawSection& sec, const char* keyLow) {
    for (const auto& p : sec.kv)
        if (ToLowerAscii(p.first) == keyLow) return p.second;
    return {};
}

static bool ReadSmallUtf8File(const std::wstring& path, std::string& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    bool ok = false;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart <= (LONGLONG)kMaxIniFileBytes) {
        out.resize((size_t)sz.QuadPart);
        DWORD rd = 0;
        ok = ReadFile(h, out.data(), (DWORD)sz.QuadPart, &rd, nullptr) && rd == (DWORD)sz.QuadPart;
    }
    CloseHandle(h);
    // Convert UTF-16LE (BOM FF FE) to UTF-8, or strip UTF-8 BOM (EF BB BF)
    if (ok && out.size() >= 2 && (unsigned char)out[0] == 0xFF && (unsigned char)out[1] == 0xFE) {
        size_t wchars = (out.size() - 2) / 2;
        if (wchars == 0) {
            out.clear();
        } else {
            const wchar_t* wptr = (const wchar_t*)(out.data() + 2);
            int needed = WideCharToMultiByte(CP_UTF8, 0, wptr, (int)wchars, nullptr, 0, nullptr, nullptr);
            if (needed > 0) {
                std::string conv((size_t)needed, '\0');
                WideCharToMultiByte(CP_UTF8, 0, wptr, (int)wchars, conv.data(), needed, nullptr, nullptr);
                out = std::move(conv);
            } else {
                ok = false;
            }
        }
    } else if (ok && out.size() >= 3 && (unsigned char)out[0] == 0xEF && (unsigned char)out[1] == 0xBB && (unsigned char)out[2] == 0xBF) {
        out.erase(0, 3);
    }
    return ok;
}

static std::vector<RawSection> ParseIniOrdered(const std::string& text) {
    std::vector<RawSection> secs;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = (nl == std::string::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? text.size() : (nl + 1);
        line = Trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line.front() == '[' && line.back() == ']' && line.size() > 2) {
            RawSection sec;
            sec.header = Trim(line.substr(1, line.size() - 2));
            secs.push_back(std::move(sec));
            continue;
        }
        if (secs.empty()) continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = Trim(line.substr(0, eq));
        std::string v = Trim(line.substr(eq + 1));
        if (!k.empty()) secs.back().kv.emplace_back(std::move(k), std::move(v));
    }
    return secs;
}

static std::vector<std::string> SplitComma(const std::string& s, size_t maxItems) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos <= s.size() && out.size() < maxItems) {
        size_t c = s.find(',', pos);
        std::string part = (c == std::string::npos) ? s.substr(pos) : s.substr(pos, c - pos);
        part = Trim(part);
        if (!part.empty()) out.push_back(std::move(part));
        if (c == std::string::npos) break;
        pos = c + 1;
    }
    return out;
}

static std::string ClampLen(std::string s, size_t maxLen) {
    if (s.size() > maxLen) {
        size_t cut = maxLen;
        while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) --cut;
        s.resize(cut);
    }
    return s;
}

static bool TryParseIntStrict(const std::string& s, int& out) {
    if (s.empty()) return false;
    char* end = nullptr;
    long v = strtol(s.c_str(), &end, 10);
    if (!end || *end != '\0') return false;
    out = (int)v;
    return true;
}

static void ParseAndRegisterIniFile(const std::wstring& fullPath, const std::wstring& fileName,
                                    const DKMS_API* api, std::unordered_set<std::string>& seenIniIds) {
    std::string text;
    if (!ReadSmallUtf8File(fullPath, text)) {
        Log("ini_mods: skipped unreadable/oversized file '%s'", Narrow(fileName).c_str());
        return;
    }
    auto secs = ParseIniOrdered(text);
    const RawSection* modSec = nullptr;
    for (const auto& s : secs) {
        if (ToLowerAscii(s.header) == "mod") { modSec = &s; break; }
    }
    if (!modSec) {
        Log("ini_mods: skipped '%s' (missing [Mod] section)", Narrow(fileName).c_str());
        return;
    }

    std::string stem = Narrow(fileName);
    if (stem.size() > 4) stem.resize(stem.size() - 4);
    std::string id = ClampLen(FindVal(*modSec, "id"), 96);
    if (id.empty()) id = "ini." + ToLowerAscii(stem);
    std::string name = ClampLen(FindVal(*modSec, "name"), 96);
    if (name.empty()) name = stem;

    // Never shadow a native C++ .asi mod or duplicate an earlier INI mod with the same ID
    std::string idLow = ToLowerAscii(id);
    if (seenIniIds.count(idLow)) {
        Log("ini_mods: skipped '%s' (duplicate INI mod id '%s')", Narrow(fileName).c_str(), id.c_str());
        return;
    }
    if (RegistryHasModId(id)) {
        Log("ini_mods: skipped '%s' (mod id '%s' already registered natively)", Narrow(fileName).c_str(), id.c_str());
        return;
    }

    auto mod = std::make_unique<IniModData>();
    mod->id = id;
    mod->name = name;
    mod->version = ClampLen(FindVal(*modSec, "version"), 32);
    mod->author = ClampLen(FindVal(*modSec, "author"), 48);
    mod->description = ClampLen(FindVal(*modSec, "description"), 320);

    std::string cfgRel = FindVal(*modSec, "configfile");
    if (!cfgRel.empty()) {
        mod->configPath = ResolveConfigPath(cfgRel);
        if (mod->configPath.empty()) {
            Log("ini_mods: '%s' rejected unsafe ConfigFile '%s'", Narrow(fileName).c_str(), cfgRel.c_str());
            return;
        }
    }

    DKMS_ModDesc desc{};
    desc.struct_size = sizeof(DKMS_ModDesc);
    desc.id = mod->id.c_str();
    desc.name = mod->name.c_str();
    desc.version = mod->version.empty() ? nullptr : mod->version.c_str();
    desc.author = mod->author.empty() ? nullptr : mod->author.c_str();
    desc.description = mod->description.empty() ? nullptr : mod->description.c_str();
    desc.user_data = mod.get();
    desc.on_save = IniOnSave;
    desc.on_panel_open = IniOnPanelOpen;

    DKMS_ModHandle mh = api->register_mod(&desc);
    if (!mh) return;
    mod->handle = mh;

    std::unordered_map<std::string, DKMS_CatHandle> catMap;
    auto getOrCreateCat = [&](const std::string& catLabel) -> DKMS_CatHandle {
        std::string lbl = ClampLen(Trim(catLabel), 48);
        if (lbl.empty()) return 0;
        std::string low = ToLowerAscii(lbl);
        auto it = catMap.find(low);
        if (it != catMap.end()) return it->second;
        if (catMap.size() >= kMaxIniCats) return 0;
        DKMS_CatHandle ch = api->add_category(mh, low.c_str(), lbl.c_str());
        catMap[low] = ch;
        return ch;
    };

    // Pre-create ordered categories if [Mod] Categories = ... is provided
    for (const auto& c : SplitComma(FindVal(*modSec, "categories"), kMaxIniCats))
        getOrCreateCat(c);

    int addedCount = 0;
    for (const auto& sec : secs) {
        if (ToLowerAscii(sec.header) == "mod") continue;
        if (mod->settings.size() >= kMaxIniSettings) break;

        size_t colon = sec.header.find(':');
        std::string typeStr = ToLowerAscii(Trim((colon == std::string::npos) ? sec.header : sec.header.substr(0, colon)));
        std::string itemId = ClampLen(Trim((colon == std::string::npos) ? sec.header : sec.header.substr(colon + 1)), 96);
        if (itemId.empty()) itemId = "item_" + std::to_string(addedCount);

        std::string catStr = FindVal(sec, "category");
        DKMS_CatHandle ch = getOrCreateCat(catStr);
        std::string label = ClampLen(FindVal(sec, "label"), 96);
        if (label.empty()) label = itemId;
        std::string sDesc = ClampLen(FindVal(sec, "description"), 320);

        if (typeStr == "header") {
            api->add_header(mh, ch, label.c_str(), sDesc.empty() ? nullptr : sDesc.c_str());
            ++addedCount;
            continue;
        }

        auto st = std::make_unique<IniSettingData>();
        st->owner = mod.get();
        st->id = itemId;
        st->category = catStr;
        st->label = label;
        st->description = sDesc;
        st->fmt = ClampLen(FindVal(sec, "format"), 32);

        std::string tSec = FindVal(sec, "section");
        if (tSec.empty()) tSec = catStr.empty() ? "General" : catStr;
        std::string tKey = FindVal(sec, "key");
        if (tKey.empty()) tKey = itemId;
        st->targetSection = Widen(tSec);
        st->targetKey = Widen(tKey);

        std::string defStr = FindVal(sec, "default");
        std::string minStr = FindVal(sec, "min");
        std::string maxStr = FindVal(sec, "max");
        std::string stepStr = FindVal(sec, "step");
        std::string storeAs = ToLowerAscii(FindVal(sec, "storeas"));
        std::string valStyle = ToLowerAscii(FindVal(sec, "valuestyle"));

        bool registered = false;
        if (typeStr == "toggle" || typeStr == "bool") {
            st->type = DKMS_TYPE_TOGGLE;
            std::string dLow = ToLowerAscii(defStr);
            st->defInt = (dLow == "1" || dLow == "true" || dLow == "on" || dLow == "yes") ? 1 : 0;
            if (valStyle == "bool" || dLow == "true" || dLow == "false")
                st->toggleStyle = IniSettingData::ToggleStyle::BoolTF;
            else if (valStyle == "onoff" || dLow == "on" || dLow == "off")
                st->toggleStyle = IniSettingData::ToggleStyle::OnOff;
            LoadSettingFromConfig(*st);
            registered = api->add_toggle(mh, ch, st->id.c_str(), st->label.c_str(),
                                         st->description.c_str(), st->defInt,
                                         IniGetInt, IniSetInt, st.get()) != 0;
        } else if (typeStr == "choice" || typeStr == "dropdown" || typeStr == "list") {
            st->type = DKMS_TYPE_CHOICE;
            st->choices = SplitComma(FindVal(sec, "options"), kMaxIniChoices);
            if (!st->choices.empty()) {
                st->defInt = 0;
                bool matchedName = false;
                std::string dLow = ToLowerAscii(defStr);
                for (int i = 0; i < (int)st->choices.size(); ++i) {
                    if (ToLowerAscii(st->choices[(size_t)i]) == dLow) {
                        st->defInt = i;
                        matchedName = true;
                        break;
                    }
                }
                bool parsedIdx = false;
                if (!matchedName && !defStr.empty()) {
                    int parsedVal = 0;
                    if (TryParseIntStrict(defStr, parsedVal)) {
                        st->defInt = std::clamp(parsedVal, 0, (int)st->choices.size() - 1);
                        parsedIdx = true;
                    }
                }
                if (storeAs == "index" || storeAs == "int") st->choiceStoreName = false;
                else if (storeAs == "name" || storeAs == "text") st->choiceStoreName = true;
                else st->choiceStoreName = !parsedIdx;
                LoadSettingFromConfig(*st);
                std::vector<const char*> ptrs;
                ptrs.reserve(st->choices.size());
                for (const auto& opt : st->choices) ptrs.push_back(opt.c_str());
                registered = api->add_choice(mh, ch, st->id.c_str(), st->label.c_str(),
                                             st->description.c_str(), ptrs.data(), (int)ptrs.size(), st->defInt,
                                             IniGetInt, IniSetInt, st.get()) != 0;
            }
        } else if (typeStr == "float" ||
                   (typeStr == "slider" && (minStr.find('.') != std::string::npos ||
                                            maxStr.find('.') != std::string::npos ||
                                            stepStr.find('.') != std::string::npos ||
                                            defStr.find('.') != std::string::npos))) {
            st->type = DKMS_TYPE_FLOAT;
            st->minFloat = minStr.empty() ? 0.0f : strtof(minStr.c_str(), nullptr);
            st->maxFloat = maxStr.empty() ? 1.0f : strtof(maxStr.c_str(), nullptr);
            st->stepFloat = stepStr.empty() ? 0.1f : strtof(stepStr.c_str(), nullptr);
            st->defFloat = defStr.empty() ? st->minFloat : strtof(defStr.c_str(), nullptr);
            if (!std::isfinite(st->minFloat)) st->minFloat = 0.0f;
            if (!std::isfinite(st->maxFloat) || st->maxFloat <= st->minFloat) st->maxFloat = st->minFloat + 1.0f;
            if (!std::isfinite(st->stepFloat) || st->stepFloat < 0.0001f) st->stepFloat = 0.1f;
            st->defFloat = std::clamp(std::isfinite(st->defFloat) ? st->defFloat : st->minFloat, st->minFloat, st->maxFloat);
            LoadSettingFromConfig(*st);
            registered = api->add_float(mh, ch, st->id.c_str(), st->label.c_str(),
                                        st->description.c_str(), st->minFloat, st->maxFloat, st->stepFloat, st->defFloat,
                                        st->fmt.empty() ? nullptr : st->fmt.c_str(),
                                        IniGetFloat, IniSetFloat, st.get()) != 0;
        } else if (typeStr == "int" || typeStr == "slider") {
            st->type = DKMS_TYPE_INT;
            st->minInt = minStr.empty() ? 0 : atoi(minStr.c_str());
            st->maxInt = maxStr.empty() ? 100 : atoi(maxStr.c_str());
            if (st->maxInt <= st->minInt) st->maxInt = (st->minInt < INT_MAX) ? st->minInt + 1 : INT_MAX;
            st->stepInt = std::max(1, stepStr.empty() ? 1 : atoi(stepStr.c_str()));
            st->defInt = std::clamp(defStr.empty() ? st->minInt : atoi(defStr.c_str()), st->minInt, st->maxInt);
            LoadSettingFromConfig(*st);
            registered = api->add_int(mh, ch, st->id.c_str(), st->label.c_str(),
                                      st->description.c_str(), st->minInt, st->maxInt, st->stepInt, st->defInt,
                                      st->fmt.empty() ? nullptr : st->fmt.c_str(),
                                      IniGetInt, IniSetInt, st.get()) != 0;
        } else if (typeStr == "keybind" || typeStr == "key") {
            st->type = DKMS_TYPE_KEYBIND;
            st->defInt = ParseVkName(defStr);
            std::string unb = ToLowerAscii(FindVal(sec, "allowunbind"));
            st->allowUnbind = (unb == "1" || unb == "true" || unb == "yes");
            st->keyStoreHex = (storeAs == "hex");
            LoadSettingFromConfig(*st);
            registered = api->add_keybind(mh, ch, st->id.c_str(), st->label.c_str(),
                                          st->description.c_str(), st->defInt, st->allowUnbind ? 1 : 0,
                                          IniGetInt, IniSetInt, st.get()) != 0;
        }

        if (registered) {
            mod->settings.push_back(std::move(st));
            ++addedCount;
        }
    }

    if (addedCount == 0) {
        api->unregister_mod(mh);
        Log("ini_mods: skipped '%s' (0 valid settings defined)", Narrow(fileName).c_str());
        return;
    }

    Log("ini_mods: loaded '%s' (%s, %d setting(s), cfg='%s') ok",
        mod->name.c_str(), Narrow(fileName).c_str(), addedCount, cfgRel.empty() ? "memory-only" : cfgRel.c_str());
    seenIniIds.insert(idLow);
    g_iniMods.push_back(std::move(mod));
}

void IniModsReload() {
    const DKMS_API* api = RegistryGetApi();
    if (!api) return;

    std::wstring dir = GameDir() + L"DK_ModSettings\\";
    struct FileRec {
        std::wstring name;
        uint64_t mtime;
        uint64_t size;
    };
    std::vector<FileRec> files;

    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"*.ini").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (fd.cFileName[0] == L'_') continue;  // Skip templates/disabled files like _example.ini
            if (!EndsWithIni(fd.cFileName)) continue;
            ULARGE_INTEGER ft{};
            ft.LowPart = fd.ftLastWriteTime.dwLowDateTime;
            ft.HighPart = fd.ftLastWriteTime.dwHighDateTime;
            ULARGE_INTEGER sz{};
            sz.LowPart = fd.nFileSizeLow;
            sz.HighPart = fd.nFileSizeHigh;
            files.push_back({fd.cFileName, ft.QuadPart, sz.QuadPart});
            if (files.size() >= kMaxIniFiles) {
                Log("ini_mods: hit max %zu descriptor files in DK_ModSettings\\", kMaxIniFiles);
                break;
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    std::sort(files.begin(), files.end(), [](const FileRec& a, const FileRec& b) {
        return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
    });

    // Compute fast change signature so repeated opens with unchanged files are an O(N) no-op
    std::string sig;
    sig.reserve(files.size() * 48);
    for (const auto& f : files) {
        sig += Narrow(f.name);
        sig.push_back('|');
        sig += std::to_string(f.mtime);
        sig.push_back('|');
        sig += std::to_string(f.size);
        sig.push_back('\n');
    }
    if (g_scannedOnce && sig == g_lastDirSig) return;
    g_scannedOnce = true;
    g_lastDirSig = std::move(sig);

    // Unregister previous INI-backed mods before rebuilding
    for (const auto& m : g_iniMods) {
        if (m && m->handle) api->unregister_mod(m->handle);
    }
    g_iniMods.clear();

    std::unordered_set<std::string> seenIniIds;
    for (const auto& f : files)
        ParseAndRegisterIniFile(dir + f.name, f.name, api, seenIniIds);
}

}  // namespace dkms
