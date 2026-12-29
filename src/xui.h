// Chrome Engine 6 native XUI bridge (verified against Dying Light 1.55 EE engine_x64_rwdi.dll & gamedll_x64_rwdi.dll).
#pragma once
#include "common.h"
#include <vector>

namespace dkms {

struct Vec3 { float x, y, z; };
struct Vec4 { float x, y, z, w; };

// Chrome Engine ttl::string_base<T> layout (16 bytes on x64: ptr, len, cap)
struct TtlStrA {
    const char* data;
    uint32_t size;
    uint32_t cap;
};
struct TtlStrW {
    const wchar_t* data;
    uint32_t size;
    uint32_t cap;
};

// Navigation enum verified in MenuInGameDI::vfDD8 (0x8BEE80)
enum NavDir : int {
    NAV_UP = 0,
    NAV_DOWN = 1,
    NAV_TAB_BACK = 2,
    NAV_TAB_FWD = 3,
};

struct XuiApi {
    bool ready = false;
    bool gamedllReady = false;
    HMODULE engine = nullptr;
    HMODULE gamedll = nullptr;

    // Resolved gamedll option helpers
    void* fnAddOption = nullptr;      // (UIOptionTextSelect*, const TtlStrA*, void* dataBox)
    void* fnAddOffOn = nullptr;       // (UIOptionTextSelect*)
    void* fnSelectByInt = nullptr;    // (UIOptionTextSelect*, int val, bool notify)
    void* fnSliderUpdate = nullptr;   // (UIOptionSliderSimple*, bool notify)
    void* vtblDataInt = nullptr;      // CUIDataInt vtable for OptionTextSelect item values

    bool InitEngine();
    bool InitGameDll(HMODULE gm);
};

extern XuiApi g_xui;

// Basic IUIElement / IObject wrappers (SEH-guarded, main-thread only)
void* FindElem(void* root, const char* id, bool deep = true);
void* FindUIScreenByName(void* anyUiObj, const char* scriptName);
std::string GetElemId(void* elem);
bool SetElemId(void* elem, const char* id);
void* GetParentElem(void* elem);
int GetChildCount(void* elem);
void* GetChildAt(void* elem, int idx);
bool MoveChildBefore(void* parent, void* childToMove, void* targetSibling);
bool IsElemVisible(void* elem);
bool IsElemActuallyVisible(void* elem);
void SetElemVisible(void* elem, bool vis);
bool GetElemRelPos(void* elem, Vec3& out);
void SetElemRelPos(void* elem, const Vec3& pos);
float GetElemWidth(void* elem);
float GetElemHeight(void* elem);
float GetElemScaledWidth(void* elem);
float GetElemScaledHeight(void* elem);
void SetElemWidth(void* elem, float w);
void SetElemHeight(void* elem, float h);
void SetElemOpacity(void* elem, float a);
void SetViewColor(void* viewElem, float r, float g, float b, float a);

// Control & focus helpers
bool IsCtrlEnabled(void* ctrl);
void SetCtrlEnable(void* ctrl, bool en);
void SetCtrlCanFocus(void* ctrl, bool can);
void SetCtrlCanBeSelected(void* ctrl, bool can);
void SetCtrlNav(void* ctrl, void* target, NavDir dir);
void SetCtrlFocus(void* ctrl, bool focused);
void ForceCtrlFocus(void* ctrl);
void* GetCtrlFocusElem(void* ctrl);
void SetCtrlFocusElem(void* ctrl, void* target);
bool IsCtrlFocus(void* ctrl);
void SetUIControlState(void* ctrl, int state);
void InvalidateControlTree(void* elem);

// Text helpers (exact UTF-8 -> UTF-16 SetTextExplicit)
bool SetCtrlTextW(void* ctrl, const std::string& utf8, int assoc = 0);
bool SetTextW(void* txt, const std::string& utf8);
bool SetTextColor(void* txt, float r, float g, float b, float a);
void* FindCtrlTextPresenter(void* ctrl, int assoc = 0, bool deep = false);

// Creation & cloning (heap-safe via ucrtbase malloc/free)
void* CloneElem(void* src, void* newParent);
std::vector<void*> CreateFromXui(void* parent, const std::string& xmlUtf8);
void DeleteElemRecursive(void* elem);

// Native UIListBox (ListBoxOptionsV) operations
void ListClear(void* listBox);
void ListRelayout(void* listBox);
void ListConfigureOptions(void* listBox);
void* ListAddDummy(void* listBox, const char* dummyName);
void* ListGetItem(void* listBox, int idx);
int ListGetCount(void* listBox);
int ListGetSelected(void* listBox);
void ListSetSelected(void* listBox, int idx, bool force = false);
void ListScrollTo(void* listBox, int idx);

// Native UIOptionTextSelectSimple (OptionTextDummy) operations
bool OptAddChoice(void* opt, const std::string& labelUtf8, int intVal);
bool OptAddOffOn(void* opt);
bool OptSelectInt(void* opt, int intVal, bool notify = false);
int OptGetIndex(void* opt);
int OptGetValue(void* opt);

// Native UIOptionSliderSimple (SliderDummy) operations
bool SliderSetup(void* slider, int minVal, int maxVal, int curVal, bool notify = false);
int SliderGetValue(void* slider);

}  // namespace dkms
