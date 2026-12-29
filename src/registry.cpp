#include "registry.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace dkms {

static SRWLOCK g_regLock = SRWLOCK_INIT;
static std::vector<ModEntry> g_mods;
static uint32_t g_nextHandle = 1;
static std::atomic<uint64_t> g_regGen{1};
static std::atomic<uint64_t> g_refreshGen{1};

struct SrwEx {
    SRWLOCK& lk;
    explicit SrwEx(SRWLOCK& l) : lk(l) { AcquireSRWLockExclusive(&lk); }
    ~SrwEx() { ReleaseSRWLockExclusive(&lk); }
};
struct SrwSh {
    SRWLOCK& lk;
    explicit SrwSh(SRWLOCK& l) : lk(l) { AcquireSRWLockShared(&lk); }
    ~SrwSh() { ReleaseSRWLockShared(&lk); }
};

static ModEntry* FindModLocked(DKMS_ModHandle h) {
    for (auto& m : g_mods)
        if (m.handle == h) return &m;
    return nullptr;
}

static std::string SafeStr(const char* s) { return s ? std::string(s) : std::string(); }

// Validate printf format string so a third-party mod cannot crash snprintf via UCRT invalid-parameter fastfail.
static bool IsValidNumericFmt(const char* fmt, bool isFloat) {
    if (!fmt || !*fmt || strlen(fmt) > 32) return false;
    int specs = 0;
    for (const char* p = fmt; *p; ++p) {
        if (*p != '%') continue;
        ++p;
        if (*p == '%') continue;  // literal %%
        if (*p == '\0') return false;
        // Optional flags: -, +, space, #, 0
        while (*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0') ++p;
        // Optional width (up to 2 digits only; reject * dynamic width or huge padding)
        int wDigits = 0;
        while (*p >= '0' && *p <= '9') {
            if (++wDigits > 2) return false;
            ++p;
        }
        // Optional precision (.digits, up to 2 digits only)
        if (*p == '.') {
            ++p;
            int pDigits = 0;
            while (*p >= '0' && *p <= '9') {
                if (++pDigits > 2) return false;
                ++p;
            }
        }
        bool okType = isFloat
            ? (*p == 'f' || *p == 'F' || *p == 'g' || *p == 'G' || *p == 'e' || *p == 'E')
            : (*p == 'd' || *p == 'i' || *p == 'u' || *p == 'x' || *p == 'X');
        if (!okType) return false;
        ++specs;
    }
    return specs == 1;
}

static constexpr uint32_t kModDescV1Size = (uint32_t)sizeof(DKMS_ModDesc);

static DKMS_ModHandle __cdecl ApiRegisterMod(const DKMS_ModDesc* desc) {
    if (!desc || desc->struct_size < kModDescV1Size || !desc->id || !*desc->id || !desc->name || !*desc->name)
        return 0;
    SrwEx lk(g_regLock);
    // Replace existing registration with the same id (supports dev hot-reload)
    for (auto it = g_mods.begin(); it != g_mods.end(); ++it) {
        if (it->id == desc->id) {
            g_mods.erase(it);
            break;
        }
    }
    ModEntry m;
    m.handle = g_nextHandle++;
    m.id = SafeStr(desc->id);
    m.name = SafeStr(desc->name);
    m.version = SafeStr(desc->version);
    m.author = SafeStr(desc->author);
    m.description = SafeStr(desc->description);
    m.userData = desc->user_data;
    m.onSave = desc->on_save;
    m.onReset = desc->on_reset;
    m.onPanelOpen = desc->on_panel_open;
    g_mods.push_back(std::move(m));
    g_regGen.fetch_add(1, std::memory_order_release);
    Log("registry: registered mod '%s' (%s v%s, author %s) handle=%u ok",
        desc->name, desc->id, desc->version ? desc->version : "?", desc->author ? desc->author : "?", g_mods.back().handle);
    return g_mods.back().handle;
}

static void __cdecl ApiUnregisterMod(DKMS_ModHandle mod) {
    if (!mod) return;
    SrwEx lk(g_regLock);
    for (auto it = g_mods.begin(); it != g_mods.end(); ++it) {
        if (it->handle == mod) {
            Log("registry: unregistered mod '%s' handle=%u", it->name.c_str(), mod);
            g_mods.erase(it);
            g_regGen.fetch_add(1, std::memory_order_release);
            return;
        }
    }
}

static DKMS_CatHandle __cdecl ApiAddCategory(DKMS_ModHandle mod, const char* id, const char* label) {
    if (!mod || !label || !*label) return 0;
    SrwEx lk(g_regLock);
    ModEntry* m = FindModLocked(mod);
    if (!m) return 0;
    CategoryEntry c;
    c.handle = g_nextHandle++;
    c.id = (id && *id) ? std::string(id) : std::string(label);
    c.label = label;
    m->categories.push_back(std::move(c));
    g_regGen.fetch_add(1, std::memory_order_release);
    return m->categories.back().handle;
}

static DKMS_ItemHandle AddItemLocked(ModEntry* m, SettingEntry s) {
    s.handle = g_nextHandle++;
    DKMS_ItemHandle h = s.handle;
    m->items.push_back(std::move(s));
    g_regGen.fetch_add(1, std::memory_order_release);
    return h;
}

static DKMS_ItemHandle __cdecl ApiAddHeader(
    DKMS_ModHandle mod, DKMS_CatHandle cat, const char* label, const char* desc) {
    if (!mod || !label || !*label) return 0;
    SrwEx lk(g_regLock);
    ModEntry* m = FindModLocked(mod);
    if (!m) return 0;
    SettingEntry s;
    s.cat = cat;
    s.type = DKMS_TYPE_HEADER;
    s.label = label;
    s.description = SafeStr(desc);
    return AddItemLocked(m, std::move(s));
}

static DKMS_ItemHandle __cdecl ApiAddToggle(
    DKMS_ModHandle mod, DKMS_CatHandle cat,
    const char* id, const char* label, const char* desc,
    int defaultVal, DKMS_GetIntFn getFn, DKMS_SetIntFn setFn, void* userData) {
    if (!mod || !label || !*label) return 0;
    SrwEx lk(g_regLock);
    ModEntry* m = FindModLocked(mod);
    if (!m) return 0;
    SettingEntry s;
    s.cat = cat;
    s.type = DKMS_TYPE_TOGGLE;
    s.id = (id && *id) ? std::string(id) : std::string(label);
    s.label = label;
    s.description = SafeStr(desc);
    s.defInt = defaultVal ? 1 : 0;
    s.getInt = getFn;
    s.setInt = setFn;
    s.userData = userData;
    return AddItemLocked(m, std::move(s));
}

static DKMS_ItemHandle __cdecl ApiAddChoice(
    DKMS_ModHandle mod, DKMS_CatHandle cat,
    const char* id, const char* label, const char* desc,
    const char* const* choices, int choiceCount, int defaultIdx,
    DKMS_GetIntFn getFn, DKMS_SetIntFn setFn, void* userData) {
    if (!mod || !label || !*label || !choices || choiceCount <= 0) return 0;
    SrwEx lk(g_regLock);
    ModEntry* m = FindModLocked(mod);
    if (!m) return 0;
    SettingEntry s;
    s.cat = cat;
    s.type = DKMS_TYPE_CHOICE;
    s.id = (id && *id) ? std::string(id) : std::string(label);
    s.label = label;
    s.description = SafeStr(desc);
    for (int i = 0; i < choiceCount; ++i)
        s.choices.push_back(choices[i] ? choices[i] : "");
    s.defInt = std::clamp(defaultIdx, 0, choiceCount - 1);
    s.getInt = getFn;
    s.setInt = setFn;
    s.userData = userData;
    return AddItemLocked(m, std::move(s));
}

static DKMS_ItemHandle __cdecl ApiAddInt(
    DKMS_ModHandle mod, DKMS_CatHandle cat,
    const char* id, const char* label, const char* desc,
    int minVal, int maxVal, int step, int defaultVal, const char* fmt,
    DKMS_GetIntFn getFn, DKMS_SetIntFn setFn, void* userData) {
    if (!mod || !label || !*label) return 0;
    SrwEx lk(g_regLock);
    ModEntry* m = FindModLocked(mod);
    if (!m) return 0;
    SettingEntry s;
    s.cat = cat;
    s.type = DKMS_TYPE_INT;
    s.id = (id && *id) ? std::string(id) : std::string(label);
    s.label = label;
    s.description = SafeStr(desc);
    s.minInt = minVal;
    s.maxInt = (maxVal > minVal) ? maxVal : (minVal < INT_MAX ? minVal + 1 : INT_MAX);
    s.stepInt = (step > 0) ? step : 1;
    s.defInt = std::clamp(defaultVal, s.minInt, s.maxInt);
    if (fmt && *fmt) {
        if (IsValidNumericFmt(fmt, false)) s.fmt = fmt;
        else { Log("registry: invalid int fmt '%s' for '%s', using %%d", fmt, s.id.c_str()); s.fmt = "%d"; }
    } else {
        s.fmt = "%d";
    }
    s.getInt = getFn;
    s.setInt = setFn;
    s.userData = userData;
    return AddItemLocked(m, std::move(s));
}

static DKMS_ItemHandle __cdecl ApiAddFloat(
    DKMS_ModHandle mod, DKMS_CatHandle cat,
    const char* id, const char* label, const char* desc,
    float minVal, float maxVal, float step, float defaultVal, const char* fmt,
    DKMS_GetFloatFn getFn, DKMS_SetFloatFn setFn, void* userData) {
    if (!mod || !label || !*label) return 0;
    SrwEx lk(g_regLock);
    ModEntry* m = FindModLocked(mod);
    if (!m) return 0;
    SettingEntry s;
    s.cat = cat;
    s.type = DKMS_TYPE_FLOAT;
    s.id = (id && *id) ? std::string(id) : std::string(label);
    s.label = label;
    s.description = SafeStr(desc);
    if (!std::isfinite(minVal)) minVal = 0.0f;
    if (!std::isfinite(maxVal)) maxVal = minVal + 1.0f;
    if (!std::isfinite(step)) step = 0.1f;
    if (!std::isfinite(defaultVal)) defaultVal = minVal;
    s.minFloat = minVal;
    s.maxFloat = (maxVal > minVal) ? maxVal : minVal + 1.0f;
    s.stepFloat = (step > 0.0001f) ? step : 0.1f;
    s.defFloat = std::clamp(defaultVal, s.minFloat, s.maxFloat);
    if (fmt && *fmt) {
        if (IsValidNumericFmt(fmt, true)) s.fmt = fmt;
        else { Log("registry: invalid float fmt '%s' for '%s', using %%.2f", fmt, s.id.c_str()); s.fmt = "%.2f"; }
    } else {
        s.fmt = "%.2f";
    }
    s.getFloat = getFn;
    s.setFloat = setFn;
    s.userData = userData;
    return AddItemLocked(m, std::move(s));
}

static DKMS_ItemHandle __cdecl ApiAddKeybind(
    DKMS_ModHandle mod, DKMS_CatHandle cat,
    const char* id, const char* label, const char* desc,
    int defaultVk, int allowUnbind,
    DKMS_GetIntFn getFn, DKMS_SetIntFn setFn, void* userData) {
    if (!mod || !label || !*label) return 0;
    SrwEx lk(g_regLock);
    ModEntry* m = FindModLocked(mod);
    if (!m) return 0;
    SettingEntry s;
    s.cat = cat;
    s.type = DKMS_TYPE_KEYBIND;
    s.id = (id && *id) ? std::string(id) : std::string(label);
    s.label = label;
    s.description = SafeStr(desc);
    s.defInt = defaultVk;
    s.allowUnbind = allowUnbind != 0;
    s.getInt = getFn;
    s.setInt = setFn;
    s.userData = userData;
    return AddItemLocked(m, std::move(s));
}

static DKMS_ItemHandle __cdecl ApiAddAction(
    DKMS_ModHandle mod, DKMS_CatHandle cat,
    const char* id, const char* label, const char* buttonText, const char* desc,
    DKMS_VoidFn onClick, void* userData) {
    if (!mod || !label || !*label) return 0;
    SrwEx lk(g_regLock);
    ModEntry* m = FindModLocked(mod);
    if (!m) return 0;
    SettingEntry s;
    s.cat = cat;
    s.type = DKMS_TYPE_ACTION;
    s.id = (id && *id) ? std::string(id) : std::string(label);
    s.label = label;
    s.buttonText = (buttonText && *buttonText) ? std::string(buttonText) : "RUN";
    s.description = SafeStr(desc);
    s.onClick = onClick;
    s.userData = userData;
    return AddItemLocked(m, std::move(s));
}

static void __cdecl ApiRefreshUI() {
    g_refreshGen.fetch_add(1, std::memory_order_release);
}

static void __cdecl ApiFormatKey(int vk, char* outBuf, int bufCap) {
    if (!outBuf || bufCap <= 0) return;
    std::string s = FormatVkName(vk);
    strncpy_s(outBuf, (size_t)bufCap, s.c_str(), _TRUNCATE);
}

static const DKMS_API g_api = {
    DKMS_API_VERSION,
    (uint32_t)sizeof(DKMS_API),
    ApiRegisterMod,
    ApiUnregisterMod,
    ApiAddCategory,
    ApiAddHeader,
    ApiAddToggle,
    ApiAddChoice,
    ApiAddInt,
    ApiAddFloat,
    ApiAddKeybind,
    ApiAddAction,
    ApiRefreshUI,
    ApiFormatKey,
};

void RegistryInit() {
    // Static SRWLOCK already initialized; nothing else required.
}

std::vector<ModEntry> RegistrySnapshot() {
    SrwSh lk(g_regLock);
    return g_mods;
}

bool RegistryHasMod(DKMS_ModHandle handle) {
    if (!handle) return false;
    SrwSh lk(g_regLock);
    return FindModLocked(handle) != nullptr;
}

bool RegistryHasModId(const std::string& id) {
    if (id.empty()) return false;
    SrwSh lk(g_regLock);
    for (const auto& m : g_mods)
        if (_stricmp(m.id.c_str(), id.c_str()) == 0) return true;
    return false;
}

const DKMS_API* RegistryGetApi() { return &g_api; }

uint64_t RegistryGeneration() { return g_regGen.load(std::memory_order_acquire); }
void RegistryBumpRefresh() { g_refreshGen.fetch_add(1, std::memory_order_release); }
uint64_t RegistryRefreshGeneration() { return g_refreshGen.load(std::memory_order_acquire); }

int CallGetInt(const SettingEntry& s, int fallback) {
    if (!s.getInt) return fallback;
    __try { return s.getInt(s.userData); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return fallback; }
}

void CallSetInt(const SettingEntry& s, int v) {
    if (!s.setInt) return;
    __try { s.setInt(v, s.userData); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

float CallGetFloat(const SettingEntry& s, float fallback) {
    if (!s.getFloat) return fallback;
    __try { return s.getFloat(s.userData); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return fallback; }
}

void CallSetFloat(const SettingEntry& s, float v) {
    if (!s.setFloat) return;
    __try { s.setFloat(v, s.userData); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void CallVoid(DKMS_VoidFn fn, void* ud) {
    if (!fn) return;
    __try { fn(ud); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void ResetModToDefaults(const ModEntry& mod, DKMS_CatHandle catFilter) {
    if (catFilter == 0 && mod.onReset) {
        CallVoid(mod.onReset, mod.userData);
    } else {
        for (const auto& it : mod.items) {
            if (catFilter != 0 && it.cat != catFilter) continue;
            switch (it.type) {
                case DKMS_TYPE_TOGGLE:
                case DKMS_TYPE_CHOICE:
                case DKMS_TYPE_INT:
                case DKMS_TYPE_KEYBIND:
                    CallSetInt(it, it.defInt);
                    break;
                case DKMS_TYPE_FLOAT:
                    CallSetFloat(it, it.defFloat);
                    break;
                default:
                    break;
            }
        }
    }
    CallVoid(mod.onSave, mod.userData);
}

}  // namespace dkms

extern "C" __declspec(dllexport) const DKMS_API* __cdecl DKMS_GetAPI(void) {
    return &dkms::g_api;
}
