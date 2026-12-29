#include "xui.h"
#include <cstring>

namespace dkms {

XuiApi g_xui;

// CRT allocator matching Dying Light's engine/gamedll CRT (ucrtbase.dll)
typedef void*(__cdecl* CrtMalloc_t)(size_t);
typedef void(__cdecl* CrtFree_t)(void*);
static CrtMalloc_t s_malloc = nullptr;
static CrtFree_t s_free = nullptr;

// Engine UI export typedefs (all verified in engine_x64_rwdi.dll)
typedef void*(__fastcall* FindElement_t)(void* self, const TtlStrA* name, bool deep);
typedef const TtlStrA*(__fastcall* GetId_t)(const void* obj);
typedef void(__fastcall* SetId_t)(void* obj, const TtlStrA* id);
typedef void*(__fastcall* GetParent_t)(void* self);
typedef int(__fastcall* GetChildrenCount_t)(void* self);
typedef void*(__fastcall* GetChildren_t)(void* self, int idx);
typedef bool(__fastcall* IsVisible_t)(const void* self);
typedef void(__fastcall* SetVisible_t)(void* self, bool vis);
typedef Vec3*(__fastcall* GetRelativePos_t)(const void* self, Vec3* out);
typedef void(__fastcall* SetRelativePos_t)(void* self, const Vec3* pos);
typedef float(__fastcall* GetUnscaledSizeX_t)(const void* self);
typedef void(__fastcall* SetUnscaledSizeX_t)(void* self, float w);
typedef void(__fastcall* SetOpacity_t)(void* self, float a);
typedef void(__fastcall* SetColor4_t)(void* self, float r, float g, float b, float a);
typedef void*(__fastcall* Clone_t)(void* self, void* newParent);
typedef int(__fastcall* CreateFromXui_t)(void* self, TtlStrA* xmlByValCopy, void* outList);
typedef void(__fastcall* DeleteRecursive_t)(void* self);
typedef void*(__fastcall* GetLevel_t)(const void* obj);
typedef int(__fastcall* GetScreenIdByName_t)(void* level, const TtlStrA* scriptName);
typedef void*(__fastcall* GetUIScreen_t)(void* level, int screenId, bool createIfMissing);

typedef bool(__fastcall* CtrlBool_t)(void* ctrl);
typedef void(__fastcall* CtrlSetBool_t)(void* ctrl, bool v);
typedef void(__fastcall* CtrlSetNav_t)(void* ctrl, void* target, int dir);
typedef void(__fastcall* CtrlSetFocus_t)(void* ctrl, bool f, int reason);
typedef bool(__fastcall* CtrlForceFocus_t)(void* ctrl);
typedef void*(__fastcall* CtrlGetFocusElem_t)(void* ctrl);
typedef void(__fastcall* CtrlSetFocusElem_t)(void* ctrl, void* target, int reason);
typedef void(__fastcall* CtrlSetTextW_t)(void* ctrl, const TtlStrW* s, int assoc);
typedef void(__fastcall* TextSetTextW_t)(void* txt, const TtlStrW* s);
typedef void(__fastcall* TextSetColor4_t)(void* txt, float r, float g, float b, float a);
typedef void*(__fastcall* CtrlFindTextPres_t)(void* ctrl, int assoc, bool deep);

static FindElement_t s_findElem = nullptr;
static GetId_t s_getId = nullptr;
static SetId_t s_setId = nullptr;
static GetParent_t s_getParent = nullptr;
static GetChildrenCount_t s_getChildCount = nullptr;
static GetChildren_t s_getChildAt = nullptr;
static IsVisible_t s_isVisible = nullptr;
static IsVisible_t s_isActuallyVisible = nullptr;
static SetVisible_t s_setVisible = nullptr;
static GetRelativePos_t s_getRelPos = nullptr;
static SetRelativePos_t s_setRelPos = nullptr;
static GetUnscaledSizeX_t s_getSizeX = nullptr;
static GetUnscaledSizeX_t s_getSizeY = nullptr;
static GetUnscaledSizeX_t s_getScaledX = nullptr;
static GetUnscaledSizeX_t s_getScaledY = nullptr;
static SetUnscaledSizeX_t s_setSizeX = nullptr;
static SetUnscaledSizeX_t s_setSizeY = nullptr;
static SetOpacity_t s_setOpacity = nullptr;
static SetColor4_t s_setViewColor = nullptr;
static Clone_t s_clone = nullptr;
static CreateFromXui_t s_createFromXui = nullptr;
static DeleteRecursive_t s_deleteRec = nullptr;
static GetLevel_t s_getLevel = nullptr;
static GetScreenIdByName_t s_getScreenIdByName = nullptr;
static GetUIScreen_t s_getUIScreen = nullptr;

static CtrlBool_t s_isEnabled = nullptr;
static CtrlSetBool_t s_setEnable = nullptr;
static CtrlSetBool_t s_setDisable = nullptr;
static CtrlSetBool_t s_setCanFocus = nullptr;
static CtrlSetBool_t s_setCanBeSel = nullptr;
static CtrlSetNav_t s_setNav = nullptr;
static CtrlSetFocus_t s_setFocus = nullptr;
static CtrlForceFocus_t s_forceFocus = nullptr;
static CtrlGetFocusElem_t s_getFocusElem = nullptr;
static CtrlSetFocusElem_t s_setFocusElem = nullptr;
static CtrlBool_t s_isFocus = nullptr;
static CtrlSetTextW_t s_ctrlSetTextW = nullptr;
static TextSetTextW_t s_textSetTextW = nullptr;
static TextSetColor4_t s_textSetColor = nullptr;
static CtrlFindTextPres_t s_findTextPres = nullptr;

// Helper to allocate a narrow ttl string on ucrtbase's heap (used when callee frees it)
static TtlStrA AllocTtlA(const std::string& s) {
    TtlStrA r{nullptr, 0, 0};
    if (!s_malloc || s.empty()) return r;
    char* p = (char*)s_malloc(s.size() + 1);
    if (!p) return r;
    memcpy(p, s.data(), s.size());
    p[s.size()] = '\0';
    r.data = p;
    r.size = (uint32_t)s.size();
    r.cap = (uint32_t)s.size();
    return r;
}

static TtlStrA ViewTtlA(const char* s) {
    if (!s || !*s) return TtlStrA{nullptr, 0, 0};
    uint32_t n = (uint32_t)strlen(s);
    return TtlStrA{s, n, n};
}

bool XuiApi::InitEngine() {
    if (ready) return true;
    engine = GetModuleHandleW(L"engine_x64_rwdi.dll");
    HMODULE crt = GetModuleHandleW(L"ucrtbase.dll");
    if (!engine || !crt) return false;

    s_malloc = (CrtMalloc_t)GetProcAddress(crt, "malloc");
    s_free = (CrtFree_t)GetProcAddress(crt, "free");

    auto get = [&](const char* sym) -> void* { return (void*)GetProcAddress(engine, sym); };
    s_findElem          = (FindElement_t)get("?FindElement@IUIElement@@QEAAPEAV1@AEBV?$string_base@D@ttl@@_N@Z");
    s_getId             = (GetId_t)get("?GetId@IObject@gui@@QEBAAEBV?$string_base@D@ttl@@XZ");
    s_setId             = (SetId_t)get("?SetId@IObject@gui@@QEAAXAEBV?$string_base@D@ttl@@@Z");
    s_getParent         = (GetParent_t)get("?GetParent@IUIElement@@QEAAPEAV1@XZ");
    s_getChildCount     = (GetChildrenCount_t)get("?GetChildrenCount@IUIElement@@QEAAHXZ");
    s_getChildAt        = (GetChildren_t)get("?GetChildren@IUIElement@@QEAAPEAV1@H@Z");
    s_isVisible         = (IsVisible_t)get("?IsVisible@IUIElement@@QEBA_NXZ");
    s_isActuallyVisible = (IsVisible_t)get("?IsActuallyVisible@IUIElement@@QEBA_NXZ");
    s_setVisible        = (SetVisible_t)get("?SetVisible@IUIElement@@QEAAX_N@Z");
    s_getRelPos         = (GetRelativePos_t)get("?GetRelativePos@IUIElement@@QEBA?AVvec3@@XZ");
    s_setRelPos         = (SetRelativePos_t)get("?SetRelativePos@IUIElement@@QEAAXAEBVvec3@@@Z");
    s_getSizeX          = (GetUnscaledSizeX_t)get("?GetUnscaledSizeX@IUIElement@@QEBAMXZ");
    s_getSizeY          = (GetUnscaledSizeX_t)get("?GetUnscaledSizeY@IUIElement@@QEBAMXZ");
    s_getScaledX        = (GetUnscaledSizeX_t)get("?GetSizeX@IUIElement@@QEBAMXZ");
    s_getScaledY        = (GetUnscaledSizeX_t)get("?GetSizeY@IUIElement@@QEBAMXZ");
    s_setSizeX          = (SetUnscaledSizeX_t)get("?SetUnscaledSizeX@IUIElement@@QEAAXM@Z");
    s_setSizeY          = (SetUnscaledSizeX_t)get("?SetUnscaledSizeY@IUIElement@@QEAAXM@Z");
    s_setOpacity        = (SetOpacity_t)get("?SetOpacity@IUIElement@@UEAAXM@Z");
    s_setViewColor      = (SetColor4_t)get("?SetColor@IUIElementView@@QEAAXMMMM@Z");
    s_clone             = (Clone_t)get("?Clone@IUIElement@@QEAAPEAV1@PEAV1@@Z");
    s_createFromXui     = (CreateFromXui_t)get("?CreateFromXuiString@IUIElement@@QEAAHV?$string_base@D@ttl@@AEAV?$list@PEAVIUIElement@@Vallocator@ttl@@@3@@Z");
    s_deleteRec         = (DeleteRecursive_t)get("?DeleteThisRecursive@IUIElement@@QEAAXXZ");
    s_getLevel          = (GetLevel_t)get("?GetLevel@IObject@gui@@QEBAPEAVILevel@@XZ");
    s_getScreenIdByName = (GetScreenIdByName_t)get("?GetUIScreenIdByScriptName@ILevel@@QEAAHAEBV?$string_base@D@ttl@@@Z");
    s_getUIScreen       = (GetUIScreen_t)get("?GetUIScreen@ILevel@@QEAAPEAVIUIElement@@H_N@Z");

    s_isEnabled         = (CtrlBool_t)get("?IsEnabled@IUIElementControl@@QEAA_NXZ");
    s_setEnable         = (CtrlSetBool_t)get("?SetEnable@IUIElementControl@@UEAAX_N@Z");
    s_setDisable        = (CtrlSetBool_t)get("?SetDisable@IUIElementControl@@UEAAX_N@Z");
    s_setCanFocus       = (CtrlSetBool_t)get("?SetCanFocus@IUIElementControl@@UEAAX_N@Z");
    s_setCanBeSel       = (CtrlSetBool_t)get("?SetCanBeSelected@IUIElementControl@@QEAAX_N@Z");
    s_setNav            = (CtrlSetNav_t)get("?SetNewNavigationConnection@IUIElementControl@@QEAAXPEAV1@W4TYPE@EElementControlNavigation@@@Z");
    s_setFocus          = (CtrlSetFocus_t)get("?SetFocus@IUIElementControl@@QEAAX_NW4TYPE@EUIFocusChangeReason@@@Z");
    s_forceFocus        = (CtrlForceFocus_t)get("?ForceFocus@IUIElementControl@@UEAA_NXZ");
    s_getFocusElem      = (CtrlGetFocusElem_t)get("?GetFocusElement@IUIElementControl@@QEAAPEAV1@XZ");
    s_setFocusElem      = (CtrlSetFocusElem_t)get("?SetFocusElement@IUIElementControl@@QEAAXPEAV1@W4TYPE@EUIFocusChangeReason@@@Z");
    s_isFocus           = (CtrlBool_t)get("?IsFocus@IUIElementControl@@QEAA_NXZ");
    s_ctrlSetTextW      = (CtrlSetTextW_t)get("?SetTextExplicit@IUIElementControl@@UEAAXAEBV?$string_base@_W@ttl@@H@Z");
    s_textSetTextW      = (TextSetTextW_t)get("?SetTextExplicit@IUIText@@UEAAXAEBV?$string_base@_W@ttl@@@Z");
    s_textSetColor      = (TextSetColor4_t)get("?SetTextColor@IUIText@@QEAAXMMMM@Z");
    s_findTextPres      = (CtrlFindTextPres_t)get("?FindTextPresenter@IUIElementControl@@QEAAPEAVIUITextPresenter@@H_N@Z");

    bool coreOk = s_malloc && s_free && s_findElem && s_getId && s_setId && s_getParent &&
                  s_getChildCount && s_getChildAt && s_isVisible && s_setVisible &&
                  s_getRelPos && s_setRelPos && s_clone && s_createFromXui &&
                  s_setNav && s_setFocus && s_ctrlSetTextW && s_textSetTextW;
    Log("xui engine exports: %s (Clone=%p CreateFromXui=%p SetTextW=%p)",
        coreOk ? "ok" : "FAIL missing exports", s_clone, s_createFromXui, s_ctrlSetTextW);
    ready = coreOk;
    return ready;
}

bool XuiApi::InitGameDll(HMODULE gm) {
    if (gamedllReady) return true;
    if (!gm) return false;
    gamedll = gm;

    fnAddOption = FindPattern(gm,
        "48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 30 48 8B F1 49 8B E8 "
        "B9 20 00 00 00 4C 8B F2 FF 15 ?? ?? ?? ?? 48 8B F8 48 85 C0 74 56 48 8B 0D",
        "UIOptionTextSelect::AddOption");

    fnSelectByInt = FindPattern(gm,
        "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 20 "
        "8B 81 E0 00 00 00 45 0F B6 F0 8B EA 48 8B F1 85 C0 74 41 48 8B 99 D0 00 00 00",
        "UIOptionTextSelect::SelectByInt");

    fnSliderUpdate = FindPattern(gm,
        "40 55 57 48 8D 6C 24 B1 48 81 EC 98 00 00 00 8B 81 A4 00 00 00 48 8B F9 "
        "8B 89 AC 00 00 00 3B C1 7E 08 89 8F A4 00 00 00",
        "UIOptionSlider::UpdateValue");

    // Resolve AddOffOn + CUIDataInt vtable (verify the LEA at +0x46 points to "&MenuOptionOff&")
    auto offHits = FindPatternAll(gm,
        "48 89 6C 24 08 48 89 74 24 10 48 89 7C 24 18 41 56 48 83 EC 30 48 8B F1 "
        "B9 18 00 00 00 FF 15 ?? ?? ?? ?? 4C 8D 35 ?? ?? ?? ?? 48 8B F8 48 85 C0 "
        "74 10 C6 40 08 00 4C 89 30 C7 40 10 00 00 00 00");
    for (uint8_t* p : offHits) {
        uint8_t* strPtr = RipTarget(p + 0x46, 3, 7);
        char buf[32]{};
        if (strPtr && SafeReadStr((const char*)strPtr, buf, sizeof(buf)) && strcmp(buf, "&MenuOptionOff&") == 0) {
            fnAddOffOn = p;
            vtblDataInt = RipTarget(p + 0x23, 3, 7);
            Log("pattern UIOptionTextSelect::AddOffOn found at +0x%llX (CUIDataInt vtbl +0x%llX) ok",
                (unsigned long long)(p - (uint8_t*)gm),
                (unsigned long long)((uint8_t*)vtblDataInt - (uint8_t*)gm));
            break;
        }
    }
    if (!fnAddOffOn || !vtblDataInt)
        Log("FAIL pattern UIOptionTextSelect::AddOffOn / CUIDataInt vtable not found");

    gamedllReady = fnAddOption && fnAddOffOn && fnSelectByInt && fnSliderUpdate && vtblDataInt;
    Log("xui gamedll helpers: %s", gamedllReady ? "ok" : "FAIL");
    return gamedllReady;
}

void* FindElem(void* root, const char* id, bool deep) {
    if (!root || !id || !s_findElem) return nullptr;
    TtlStrA s = ViewTtlA(id);
    __try { return s_findElem(root, &s, deep); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

void* FindUIScreenByName(void* anyUiObj, const char* scriptName) {
    if (!anyUiObj || !scriptName || !s_getLevel || !s_getScreenIdByName || !s_getUIScreen) return nullptr;
    TtlStrA s = ViewTtlA(scriptName);
    __try {
        void* lvl = s_getLevel(anyUiObj);
        if (!lvl) return nullptr;
        int id = s_getScreenIdByName(lvl, &s);
        if (id < 0) return nullptr;
        return s_getUIScreen(lvl, id, false);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

static const TtlStrA* CallGetId(void* elem) {
    __try { return s_getId(elem); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

std::string GetElemId(void* elem) {
    if (!elem || !s_getId) return {};
    const TtlStrA* s = CallGetId(elem);
    if (!s) return {};
    TtlStrA copy{};
    if (!SafeRead(s, &copy, sizeof(copy)) || !copy.data || copy.size == 0 || copy.size > 512) return {};
    char buf[516]{};
    if (!SafeRead(copy.data, buf, copy.size)) return {};
    return std::string(buf, copy.size);
}

bool SetElemId(void* elem, const char* id) {
    if (!elem || !id || !s_setId) return false;
    TtlStrA s = ViewTtlA(id);
    __try { s_setId(elem, &s); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void* GetParentElem(void* elem) {
    if (!elem || !s_getParent) return nullptr;
    __try { return s_getParent(elem); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

int GetChildCount(void* elem) {
    if (!elem || !s_getChildCount) return 0;
    __try { return s_getChildCount(elem); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

void* GetChildAt(void* elem, int idx) {
    if (!elem || !s_getChildAt || idx < 0) return nullptr;
    __try { return s_getChildAt(elem, idx); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

// Reorders childToMove inside parent's contiguous ttl::vector<CUIElement*> (verified via
// IUIElement::FillChildList at engine+0x56BD3E: impl->vf490() returns { CUIElement** data, int count })
// without detaching/reattaching any sibling (preserving UnfocusedInput, focus, and animations).
bool MoveChildBefore(void* parent, void* childToMove, void* targetSibling) {
    if (!parent || !childToMove || !targetSibling || childToMove == targetSibling) return false;
    bool ok = false;
    bool reordered = false;
    __try {
        void* pImpl = *(void**)((uint8_t*)parent + 0x18);
        void* cImpl = *(void**)((uint8_t*)childToMove + 0x18);
        void* tImpl = *(void**)((uint8_t*)targetSibling + 0x18);
        if (pImpl && cImpl && tImpl) {
            void** pvt = *(void***)pImpl;
            if (pvt && pvt[0x490 / 8]) {
                typedef void*(__fastcall* GetChildrenVec_t)(void*);
                void* vec = ((GetChildrenVec_t)pvt[0x490 / 8])(pImpl);
                if (vec) {
                    void** data = *(void***)vec;
                    int count = *(int*)((uint8_t*)vec + 8);
                    if (data && count > 1 && count <= 512) {
                        int srcIdx = -1, dstIdx = -1;
                        for (int i = 0; i < count; ++i) {
                            if (data[i] == cImpl) srcIdx = i;
                            if (data[i] == tImpl) dstIdx = i;
                        }
                        if (srcIdx >= 0 && dstIdx >= 0) {
                            if (srcIdx + 1 == dstIdx) {
                                ok = true;  // already directly before targetSibling
                            } else {
                                if (srcIdx > dstIdx) {
                                    memmove(&data[dstIdx + 1], &data[dstIdx], (size_t)(srcIdx - dstIdx) * sizeof(void*));
                                    data[dstIdx] = cImpl;
                                } else {
                                    // Move forward so child sits right before targetSibling (at dstIdx - 1)
                                    int finalIdx = dstIdx - 1;
                                    memmove(&data[srcIdx], &data[srcIdx + 1], (size_t)(finalIdx - srcIdx) * sizeof(void*));
                                    data[finalIdx] = cImpl;
                                }
                                reordered = true;
                                ok = true;
                            }
                        }
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    if (reordered) InvalidateControlTree(parent);
    return ok;
}

bool IsElemVisible(void* elem) {
    if (!elem || !s_isVisible) return false;
    __try { return s_isVisible(elem); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool IsElemActuallyVisible(void* elem) {
    if (!elem || !s_isActuallyVisible) return false;
    __try { return s_isActuallyVisible(elem); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void SetElemVisible(void* elem, bool vis) {
    if (!elem || !s_setVisible) return;
    __try { s_setVisible(elem, vis); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

bool GetElemRelPos(void* elem, Vec3& out) {
    if (!elem || !s_getRelPos) return false;
    __try {
        s_getRelPos(elem, &out);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void SetElemRelPos(void* elem, const Vec3& pos) {
    if (!elem || !s_setRelPos) return;
    __try { s_setRelPos(elem, &pos); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

float GetElemWidth(void* elem) {
    if (!elem || !s_getSizeX) return 0.f;
    __try { return s_getSizeX(elem); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0.f; }
}

float GetElemHeight(void* elem) {
    if (!elem || !s_getSizeY) return 0.f;
    __try { return s_getSizeY(elem); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0.f; }
}

float GetElemScaledWidth(void* elem) {
    if (!elem || !s_getScaledX) return 0.f;
    __try { return s_getScaledX(elem); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0.f; }
}

float GetElemScaledHeight(void* elem) {
    if (!elem || !s_getScaledY) return 0.f;
    __try { return s_getScaledY(elem); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0.f; }
}

void SetElemWidth(void* elem, float w) {
    if (!elem || !s_setSizeX) return;
    __try { s_setSizeX(elem, w); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void SetElemHeight(void* elem, float h) {
    if (!elem || !s_setSizeY) return;
    __try { s_setSizeY(elem, h); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void SetElemOpacity(void* elem, float a) {
    if (!elem || !s_setOpacity) return;
    __try { s_setOpacity(elem, a); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void SetViewColor(void* viewElem, float r, float g, float b, float a) {
    if (!viewElem || !s_setViewColor) return;
    __try { s_setViewColor(viewElem, r, g, b, a); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

bool IsCtrlEnabled(void* ctrl) {
    if (!ctrl || !s_isEnabled) return false;
    __try { return s_isEnabled(ctrl); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void SetCtrlEnable(void* ctrl, bool en) {
    if (!ctrl) return;
    __try {
        if (en && s_setEnable) s_setEnable(ctrl, true);
        else if (!en && s_setDisable) s_setDisable(ctrl, true);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void SetCtrlCanFocus(void* ctrl, bool can) {
    if (!ctrl || !s_setCanFocus) return;
    __try { s_setCanFocus(ctrl, can); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void SetCtrlCanBeSelected(void* ctrl, bool can) {
    if (!ctrl || !s_setCanBeSel) return;
    __try { s_setCanBeSel(ctrl, can); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void SetCtrlNav(void* ctrl, void* target, NavDir dir) {
    if (!ctrl || !s_setNav) return;
    __try { s_setNav(ctrl, target, (int)dir); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void SetCtrlFocus(void* ctrl, bool focused) {
    if (!ctrl || !s_setFocus) return;
    __try { s_setFocus(ctrl, focused, 0); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void ForceCtrlFocus(void* ctrl) {
    if (!ctrl || !s_forceFocus) return;
    __try { s_forceFocus(ctrl); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void* GetCtrlFocusElem(void* ctrl) {
    if (!ctrl || !s_getFocusElem) return nullptr;
    __try { return s_getFocusElem(ctrl); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

void SetCtrlFocusElem(void* ctrl, void* target) {
    if (!ctrl || !s_setFocusElem) return;
    __try { s_setFocusElem(ctrl, target, 0); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

bool IsCtrlFocus(void* ctrl) {
    if (!ctrl || !s_isFocus) return false;
    __try { return s_isFocus(ctrl); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Transition a gamedll UIControl/UIButton state machine (+0x4C/+0x50) via vf0x7C8 (UIControl::SetState,
// verified at gamedll+0x115E9E0). State 2 = EUIElementState::Normal, required by UIButton::TriggerPress
// (gamedll+0x116EF90) so visual-less or newly-created <CanFocus>false</CanFocus> buttons accept clicks.
void SetUIControlState(void* ctrl, int state) {
    if (!ctrl) return;
    __try {
        void** vt = *(void***)ctrl;
        if (!vt || !vt[0x7C8 / 8]) return;
        typedef void(__fastcall* SetState_t)(void*, int);
        ((SetState_t)vt[0x7C8 / 8])(ctrl, state);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// Clear cached parentControl ([impl+0x221] & ~0x10) and walk vf0x708 (InvalidateChildControls) up the
// ancestor chain so CUIElementControl::GetChildControls() ([+0x2B0]) includes dynamically added controls.
void InvalidateControlTree(void* elem) {
    if (!elem) return;
    __try {
        void* impl = *(void**)((uint8_t*)elem + 0x18);
        if (!impl) return;
        *(uint8_t*)((uint8_t*)impl + 0x221) &= (uint8_t)~0x10u;
        void** vt = *(void***)impl;
        if (vt && vt[0x708 / 8]) {
            typedef void(__fastcall* Inv_t)(void*);
            ((Inv_t)vt[0x708 / 8])(impl);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static bool CallCtrlSetTextW(void* ctrl, const TtlStrW* s, int assoc) {
    __try { s_ctrlSetTextW(ctrl, s, assoc); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool CallTextSetTextW(void* txt, const TtlStrW* s) {
    __try { s_textSetTextW(txt, s); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool SetCtrlTextW(void* ctrl, const std::string& utf8, int assoc) {
    if (!ctrl || !s_ctrlSetTextW) return false;
    std::wstring w = Widen(utf8);
    TtlStrW s{w.c_str(), (uint32_t)w.size(), (uint32_t)w.size()};
    return CallCtrlSetTextW(ctrl, &s, assoc);
}

bool SetTextW(void* txt, const std::string& utf8) {
    if (!txt || !s_textSetTextW) return false;
    std::wstring w = Widen(utf8);
    TtlStrW s{w.c_str(), (uint32_t)w.size(), (uint32_t)w.size()};
    return CallTextSetTextW(txt, &s);
}

bool SetTextColor(void* txt, float r, float g, float b, float a) {
    if (!txt || !s_textSetColor) return false;
    __try { s_textSetColor(txt, r, g, b, a); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void* FindCtrlTextPresenter(void* ctrl, int assoc, bool deep) {
    if (!ctrl || !s_findTextPres) return nullptr;
    __try { return s_findTextPres(ctrl, assoc, deep); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

void* CloneElem(void* src, void* newParent) {
    if (!src || !newParent || !s_clone) return nullptr;
    __try { return s_clone(src, newParent); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

// ttl::list<IUIElement*> node layout verified in engine_x64_rwdi.dll 0x59E850:
// Node = { IUIElement* value (+0); void* next (+8); void* prev (+16); }
// List = { void* head (+0, points to node+8); void* tail (+8, points to node+8); int count (+16); }
struct TtlElemList {
    void** head;
    void** tail;
    int count;
    int pad;
};

static int CallCreateFromXui(void* parent, TtlStrA* xml, TtlElemList* outList) {
    __try { return s_createFromXui(parent, xml, outList); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

std::vector<void*> CreateFromXui(void* parent, const std::string& xmlUtf8) {
    std::vector<void*> res;
    if (!parent || !s_createFromXui || !s_malloc || !s_free || xmlUtf8.empty()) return res;

    TtlStrA xml = AllocTtlA(xmlUtf8);
    if (!xml.data) return res;
    TtlElemList lst{nullptr, nullptr, 0, 0};

    // NOTE: engine!CreateFromXuiString takes ttl::string_base<char> by value (passed as ptr in RDX)
    // and frees xml.data inside the call via ucrtbase!free.
    int ret = CallCreateFromXui(parent, &xml, &lst);
    if (ret < 0) return res;

    void** cur = lst.head;
    int guard = 0;
    while (cur && guard++ < 4096) {
        void* elem = nullptr;
        void** next = nullptr;
        if (!SafeRead(cur - 1, &elem, 8) || !SafeRead(cur, &next, 8)) break;
        if (elem) res.push_back(elem);
        s_free(cur - 1);
        cur = next;
    }
    return res;
}

void DeleteElemRecursive(void* elem) {
    if (!elem || !s_deleteRec) return;
    __try { s_deleteRec(elem); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// ---- Native UIListBox helpers (verified in MenuOptionsAudio / MenuOptionsControlsKeyboardCJ) ----

void ListConfigureOptions(void* listBox) {
    if (!listBox) return;
    __try {
        uint8_t* lb = (uint8_t*)listBox;
        // Flags from MenuOptionsAudio::OnInit (0x12510E0:69-85): enable focus-follow + auto-scroll
        *(uint32_t*)(lb + 0x64) |= 0x18u;
        *(uint8_t*)(lb + 0x68) |= 0x04u;
        // Enable wrap/scroll on sub-interface +0x58
        void** subVt = *(void***)(lb + 0x58);
        if (subVt && subVt[0x48 / 8]) {
            typedef void(__fastcall* SubSetBool_t)(void*, int);
            ((SubSetBool_t)subVt[0x48 / 8])(lb + 0x58, 1);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void ListClear(void* listBox) {
    if (!listBox) return;
    __try {
        uint8_t* lb = (uint8_t*)listBox;
        void** subVt = *(void***)(lb + 0x58);
        if (subVt && subVt[0x20 / 8]) {
            typedef void(__fastcall* Clear_t)(void*);
            ((Clear_t)subVt[0x20 / 8])(lb + 0x58);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void ListRelayout(void* listBox) {
    if (!listBox) return;
    __try {
        uint8_t* lb = (uint8_t*)listBox;
        void** subVt = *(void***)(lb + 0x58);
        if (subVt && subVt[0x40 / 8]) {
            TtlStrA empty{nullptr, 0, 0};
            typedef void(__fastcall* Relayout_t)(void*, const TtlStrA*);
            ((Relayout_t)subVt[0x40 / 8])(lb + 0x58, &empty);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void* ListAddDummy(void* listBox, const char* dummyName) {
    if (!listBox || !dummyName) return nullptr;
    __try {
        void** vt = *(void***)listBox;
        if (!vt || !vt[0x8D0 / 8] || !vt[0x8A8 / 8]) return nullptr;
        TtlStrA name = ViewTtlA(dummyName);
        typedef int(__fastcall* AddByDummy_t)(void*, const TtlStrA*, int);
        typedef void*(__fastcall* GetItem_t)(void*, int);
        int idx = ((AddByDummy_t)vt[0x8D0 / 8])(listBox, &name, 1);
        if (idx < 0) return nullptr;
        return ((GetItem_t)vt[0x8A8 / 8])(listBox, idx);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

void* ListGetItem(void* listBox, int idx) {
    if (!listBox || idx < 0) return nullptr;
    __try {
        void** vt = *(void***)listBox;
        if (!vt || !vt[0x8A8 / 8]) return nullptr;
        typedef void*(__fastcall* GetItem_t)(void*, int);
        return ((GetItem_t)vt[0x8A8 / 8])(listBox, idx);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}

int ListGetCount(void* listBox) {
    if (!listBox) return 0;
    __try {
        void** vt = *(void***)listBox;
        if (!vt || !vt[0x930 / 8]) return 0;
        typedef int(__fastcall* Count_t)(void*);
        return ((Count_t)vt[0x930 / 8])(listBox);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

int ListGetSelected(void* listBox) {
    if (!listBox) return -1;
    __try {
        void** vt = *(void***)listBox;
        if (!vt || !vt[0x960 / 8]) return -1;
        typedef int(__fastcall* Sel_t)(void*);
        return ((Sel_t)vt[0x960 / 8])(listBox);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

void ListSetSelected(void* listBox, int idx, bool force) {
    if (!listBox) return;
    __try {
        void** vt = *(void***)listBox;
        if (!vt || !vt[0x968 / 8]) return;
        typedef void(__fastcall* SetSel_t)(void*, int, bool);
        ((SetSel_t)vt[0x968 / 8])(listBox, idx, force);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

void ListScrollTo(void* listBox, int idx) {
    if (!listBox || idx < 0) return;
    __try {
        uint8_t* lb = (uint8_t*)listBox;
        void** subVt = *(void***)(lb + 0x58);
        if (subVt && subVt[0x10 / 8]) {
            typedef void(__fastcall* Scroll_t)(void*, int, int);
            ((Scroll_t)subVt[0x10 / 8])(lb + 0x58, idx, 1);
        }
        // Scroll the UIListBox viewport, prev/next arrows, and scrollbar thumb to keep [lb + 0x90] visible
        // (verified in gamedll UIListBox::vt+0x918 @ 0x116B830 -> vt+0x978 + vt+0x940).
        void** vt = *(void***)listBox;
        if (vt && vt[0x918 / 8]) {
            typedef void(__fastcall* EnsureVis_t)(void*);
            ((EnsureVis_t)vt[0x918 / 8])(listBox);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// ---- Native UIOptionTextSelectSimple helpers ----

static void* AllocDataInt(int val) {
    if (!s_malloc || !g_xui.vtblDataInt) return nullptr;
    uint8_t* box = (uint8_t*)s_malloc(0x18);
    if (!box) return nullptr;
    memset(box, 0, 0x18);
    *(void**)(box + 0x00) = g_xui.vtblDataInt;
    *(uint8_t*)(box + 0x08) = 0;
    *(int32_t*)(box + 0x10) = val;
    return box;
}

bool OptAddChoice(void* opt, const std::string& labelUtf8, int intVal) {
    if (!opt || !g_xui.fnAddOption) return false;
    void* box = AllocDataInt(intVal);
    if (!box) return false;
    TtlStrA s = ViewTtlA(labelUtf8.c_str());
    typedef void*(__fastcall* AddOpt_t)(void*, const TtlStrA*, void*);
    __try {
        ((AddOpt_t)g_xui.fnAddOption)(opt, &s, box);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool OptAddOffOn(void* opt) {
    if (!opt || !g_xui.fnAddOffOn) return false;
    typedef void(__fastcall* AddOffOn_t)(void*);
    __try {
        ((AddOffOn_t)g_xui.fnAddOffOn)(opt);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool OptSelectInt(void* opt, int intVal, bool notify) {
    if (!opt || !g_xui.fnSelectByInt) return false;
    typedef bool(__fastcall* SelInt_t)(void*, int, bool);
    __try {
        return ((SelInt_t)g_xui.fnSelectByInt)(opt, intVal, notify);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

int OptGetIndex(void* opt) {
    if (!opt) return -1;
    int idx = -1;
    SafeRead((uint8_t*)opt + 0xF8, &idx, 4);
    return idx;
}

int OptGetValue(void* opt) {
    if (!opt) return -1;
    __try {
        uint8_t* p = (uint8_t*)opt;
        int cnt = *(int*)(p + 0xE0);
        void** node = *(void***)(p + 0xF0);
        if (cnt <= 0 || !node) return OptGetIndex(opt);
        // node points to ttl::list node+8, so node[-1] is OptionItem*
        uint8_t* item = (uint8_t*)node[-1];
        if (!item) return OptGetIndex(opt);
        // OptionItem+0x18 is CUIDataInt* (+0x00 vtbl, +0x08 flag, +0x10 int32 value)
        uint8_t* dataBox = *(uint8_t**)(item + 0x18);
        if (!dataBox) return OptGetIndex(opt);
        int32_t val = 0;
        if (SafeRead(dataBox + 0x10, &val, sizeof(val))) return val;
        return OptGetIndex(opt);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return OptGetIndex(opt); }
}

// ---- Native UIOptionSliderSimple helpers ----

bool SliderSetup(void* slider, int minVal, int maxVal, int curVal, bool notify) {
    if (!slider || !g_xui.fnSliderUpdate) return false;
    if (maxVal < minVal) maxVal = minVal;
    if (curVal < minVal) curVal = minVal;
    if (curVal > maxVal) curVal = maxVal;
    typedef void(__fastcall* Update_t)(void*, bool);
    __try {
        uint8_t* p = (uint8_t*)slider;
        *(int*)(p + 0xB0) = minVal;
        *(int*)(p + 0xAC) = maxVal;
        *(int*)(p + 0xA4) = curVal;
        if (!notify) *(int*)(p + 0xA8) = curVal;
        ((Update_t)g_xui.fnSliderUpdate)(slider, notify);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

int SliderGetValue(void* slider) {
    if (!slider) return 0;
    int v = 0;
    SafeRead((uint8_t*)slider + 0xA4, &v, 4);
    return v;
}

}  // namespace dkms
