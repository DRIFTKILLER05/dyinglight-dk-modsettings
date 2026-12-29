#include "menu_ui.h"
#include "xui.h"
#include "ini_mods.h"
#include "pak_loader.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <unordered_map>

namespace dkms {

MenuHooks g_menuHooks;

// Original MenuInGameDI vtable function pointers
typedef void*(__fastcall* OnDestroy_t)(void* menu, unsigned int flags);
typedef void(__fastcall* OnUpdate_t)(void* menu);
typedef void(__fastcall* OnShow_t)(void* menu, void* arg);
typedef void(__fastcall* OnHide_t)(void* menu, bool arg);
typedef void(__fastcall* SetBtnVis_t)(void* menu, void* btn, bool vis);
typedef void(__fastcall* OnBtnPress_t)(void* menu, void* btn, int mode);
typedef void(__fastcall* OnSlider_t)(void* menu, void* slider);
typedef void(__fastcall* OnOption_t)(void* menu, void* opt);
typedef void(__fastcall* OnListSel_t)(void* menu, void* listBox);
typedef void(__fastcall* OnCancel_t)(void* menu);
typedef void(__fastcall* UpdateBtns_t)(void* menu);
typedef uint8_t(__fastcall* OnBack_t)(void* menu);

static OnDestroy_t  s_origDestroy  = nullptr;
static OnUpdate_t   s_origUpdate   = nullptr;
static OnShow_t     s_origShow     = nullptr;
static OnHide_t     s_origHide     = nullptr;
static SetBtnVis_t  s_origSetVis   = nullptr;
static OnBtnPress_t s_origBtnPress = nullptr;
static OnSlider_t   s_origSlider   = nullptr;
static OnOption_t   s_origOption   = nullptr;
static OnListSel_t  s_origListSel  = nullptr;
static OnCancel_t   s_origCancel   = nullptr;
static UpdateBtns_t s_origUpdBtns  = nullptr;
static OnBack_t     s_origBack     = nullptr;

// Hooks remain pure pass-through until all 12 MenuInGameDI vtable swaps succeed
static std::atomic<bool> s_hooksActive{false};
// Nesting-safe guard around s_origShow so HookUpdateButtons/HookSetBtnVis skip LayoutPauseButton inside OnShow
static int s_inOrigShow = 0;
// Nesting-safe active target inside HookOnShow so first-show destruction is caught even while g_ui.menu == nullptr
static void* s_showingMenu = nullptr;

struct ScopedCounter {
    int& counter;
    explicit ScopedCounter(int& c) : counter(c) { ++counter; }
    ~ScopedCounter() { --counter; }
};

struct ScopedShowTarget {
    void*& slot;
    void* prev;
    ScopedShowTarget(void*& s, void* cur) : slot(s), prev(s) { slot = cur; }
    ~ScopedShowTarget() { slot = prev; }
};

// Top mod-bar slot capacity (up to 4 mods directly, or MODS (N) directory + 4-mod sliding window when 5+ mods installed)
static constexpr int kMaxCatTabs = 6;
static constexpr int kModTabWindowSize = 4;

struct RowBinding {
    void* widget = nullptr;
    SettingEntry setting;
    int listIndex = -1;
    bool isDropdownHeader = false;
    bool isModDirRow = false;
    int modIndex = -1;
    bool expanded = true;
    int childCount = 0;
    std::string sectionKey;
    // Cached non-control child views for O(1) focus highlight (scales cleanly to 200+ mods)
    void* visBg = nullptr;
    void* visAccent = nullptr;
    void* visArrow = nullptr;
    void* visHdrText = nullptr;
    void* visRightVal = nullptr;
};

struct UiState {
    void* menu = nullptr;             // Active MenuInGameDI* (Update Worker Thread owned)
    uint64_t lifetimeGen = 1;         // Monotonic MenuInGameDI lifetime generation (incremented on destroy/reset)
    std::atomic<bool> pauseVisible{false};
    std::atomic<bool> panelOpen{false};
    bool panelBuilt = false;

    // Pause menu elements
    void* menuGroup = nullptr;        // G_MenuGroup
    void* btnOptions = nullptr;       // B_Options
    void* btnResume = nullptr;        // B_Resume
    void* btnModSettings = nullptr;   // Cloned B_ModSettings inside stack

    // Native Mod Settings panel elements (created via IUIElement::CreateFromXuiString)
    void* panel = nullptr;            // G_ModSettings
    void* listBox = nullptr;          // MsOptionsList (UIListBox / ListBoxOptionsV)
    void* txtModTitle = nullptr;      // T_MsModTitle
    void* btnPrevMod = nullptr;       // B_MsPrevMod
    void* btnNextMod = nullptr;       // B_MsNextMod
    void* btnPrevCat = nullptr;       // B_MsPrevCat
    void* btnNextCat = nullptr;       // B_MsNextCat
    void* catBtns[kMaxCatTabs]{};     // B_MsCat0..5
    void* catTexts[kMaxCatTabs]{};    // T_MsCat0..5
    void* catUnderline = nullptr;     // I_MsCatUnderline
    void* txtHintHeader = nullptr;    // T_MsHintHeader
    void* txtHintBody = nullptr;      // T_MsHintBody
    void* txtStatus = nullptr;        // T_MsStatus
    void* btnDefault = nullptr;       // B_MsDefault
    void* btnBack = nullptr;          // B_MsBack

    // Active UI resolution scale (button matches menuH/720; panel scales by min(menuH/720, menuW/1280) for 4:3/5:4/16:10/16:9/21:9)
    float uiScale = 1.0f;
    float btnScale = 1.0f;
    float builtMenuW = 0.0f;
    float builtMenuH = 0.0f;
    float panelX = 258.0f;
    float panelY = 102.0f;
    bool pendingBtnRebuild = false;

    // Cached category tab bar layout (panel-local pixels) for hover highlight
    int hoveredCatIdx = -1;
    int catTotalTabs = 0;
    float catStartX = 0.0f;
    float catTabW = 0.0f;
    float catGap = 0.0f;

    // Separate overlay screen hidden cleanly while Mod Settings panel is open
    void* playersOverlayElem = nullptr;
    bool hidPlayersOverlay = false;

    // Registry snapshot & active mod selection (sorted alphabetically; tracked by stable mod.id)
    std::vector<ModEntry> mods;
    uint64_t seenRegGen = 0;
    uint64_t seenRefGen = 0;
    std::string activeModId;
    int activeModIdx = 0;
    int modWindowStart = 0;
    bool showingModDir = false;       // true when viewing scrollable MODS (N) directory (available when 5+ mods installed)
    int slotModIdx[kMaxCatTabs]{};    // per visible top-bar slot: -1 = MODS directory, >= 0 = index into g_ui.mods
    int activeTabSlot = 0;            // currently underlined top-bar slot (0..catTotalTabs-1)
    int lastSelectedRow = -1;
    int prevHighlightedRow = -1;
    std::vector<RowBinding> rows;

    // Interactive keybind capture state
    bool capturing = false;
    int captureRowIdx = -1;
    ULONGLONG captureStartMs = 0;
    uint8_t prevKeyDown[256]{};
    ULONGLONG suppressBackUntil = 0;
    ULONGLONG suppressPressUntil = 0;
    ULONGLONG suppressSliderUntil = 0;
    ULONGLONG statusClearAt = 0;
    bool prevLbDown = false;
    bool prevRbDown = false;
    bool prevQDown = false;
    bool prevEDown = false;
    bool prevCDown = false;
    bool prevLeftDown = false;
    bool prevRightDown = false;
    bool prevPgUpDown = false;
    bool prevPgDnDown = false;
    bool prevTabKeyDown = false;
    bool prevMKeyDown = false;
    bool prevPadLb = false;
    bool prevPadRb = false;
    bool prevPadX = false;
    bool prevPadY = false;
    bool prevPadLeft = false;
    bool prevPadRight = false;
    bool prevPadLt = false;
    bool prevPadRt = false;
    ULONGLONG lastCatSwitchMs = 0;
    ULONGLONG lastModSwitchMs = 0;
    ULONGLONG lastResetMs = 0;
    ULONGLONG lastSectionToggleMs = 0;

    // Collapsible dropdown section state & deferred rebuilds (persisted per session across mod switches & reopen)
    std::unordered_map<std::string, bool> sectionExpanded;
    bool pendingRebuild = false;
    std::string pendingFocusSectionKey;
    bool pendingJustExpanded = false;
    int pendingOpenModIdx = -1;

    // Debounced slider INI save (flushed immediately on panel close / tab switch / hide)
    bool pendingSave = false;
    ULONGLONG pendingSaveAt = 0;
    DKMS_ModHandle pendingSaveModHandle = 0;
    DKMS_VoidFn pendingSaveFn = nullptr;
    void* pendingSaveUd = nullptr;
};

static UiState g_ui;

// Minimal dynamic XInput structs & loader (zero link dependency; supports LB/RB tabs, X defaults, D-Pad dropdowns, LT/RT mod switch)
struct MsXInputGamepad {
    WORD wButtons;
    BYTE bLeftTrigger;
    BYTE bRightTrigger;
    SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY;
};
struct MsXInputState {
    DWORD dwPacketNumber;
    MsXInputGamepad Gamepad;
};
typedef DWORD(WINAPI* XInputGetState_t)(DWORD, MsXInputState*);

struct PadPollState {
    bool lb = false, rb = false, x = false, y = false;
    bool dLeft = false, dRight = false;
    bool lt = false, rt = false;
};

static PadPollState PollXInputButtons() {
    PadPollState out{};
    static bool s_tried = false;
    static XInputGetState_t s_fn = nullptr;
    if (!s_tried) {
        s_tried = true;
        const wchar_t* dlls[] = {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"};
        for (const wchar_t* name : dlls) {
            HMODULE m = GetModuleHandleW(name);
            if (!m) m = LoadLibraryW(name);
            if (m) {
                s_fn = (XInputGetState_t)GetProcAddress(m, "XInputGetState");
                if (s_fn) break;
            }
        }
    }
    if (!s_fn) return out;
    for (DWORD i = 0; i < 4; ++i) {
        MsXInputState st{};
        if (s_fn(i, &st) != ERROR_SUCCESS) continue;
        WORD b = st.Gamepad.wButtons;
        if (b & 0x0100) out.lb = true;      // XINPUT_GAMEPAD_LEFT_SHOULDER
        if (b & 0x0200) out.rb = true;      // XINPUT_GAMEPAD_RIGHT_SHOULDER
        if (b & 0x4000) out.x = true;       // XINPUT_GAMEPAD_X
        if (b & 0x8000) out.y = true;       // XINPUT_GAMEPAD_Y
        if (b & 0x0004) out.dLeft = true;   // XINPUT_GAMEPAD_DPAD_LEFT
        if (b & 0x0008) out.dRight = true;  // XINPUT_GAMEPAD_DPAD_RIGHT
        if (st.Gamepad.bLeftTrigger > 128) out.lt = true;
        if (st.Gamepad.bRightTrigger > 128) out.rt = true;
    }
    return out;
}

static void SyncHotkeyStates() {
    g_ui.prevLbDown = (GetAsyncKeyState(VK_OEM_4) & 0x8000) != 0;
    g_ui.prevRbDown = (GetAsyncKeyState(VK_OEM_6) & 0x8000) != 0;
    g_ui.prevQDown = (GetAsyncKeyState('Q') & 0x8000) != 0;
    g_ui.prevEDown = (GetAsyncKeyState('E') & 0x8000) != 0;
    g_ui.prevCDown = (GetAsyncKeyState('C') & 0x8000) != 0;
    g_ui.prevLeftDown = (GetAsyncKeyState(VK_LEFT) & 0x8000) != 0;
    g_ui.prevRightDown = (GetAsyncKeyState(VK_RIGHT) & 0x8000) != 0;
    g_ui.prevPgUpDown = (GetAsyncKeyState(VK_PRIOR) & 0x8000) != 0;
    g_ui.prevPgDnDown = (GetAsyncKeyState(VK_NEXT) & 0x8000) != 0;
    g_ui.prevTabKeyDown = (GetAsyncKeyState(VK_TAB) & 0x8000) != 0;
    g_ui.prevMKeyDown = (GetAsyncKeyState('M') & 0x8000) != 0;
    PadPollState pad = PollXInputButtons();
    g_ui.prevPadLb = pad.lb;
    g_ui.prevPadRb = pad.rb;
    g_ui.prevPadX = pad.x;
    g_ui.prevPadY = pad.y;
    g_ui.prevPadLeft = pad.dLeft;
    g_ui.prevPadRight = pad.dRight;
    g_ui.prevPadLt = pad.lt;
    g_ui.prevPadRt = pad.rt;
}

// Native Pause Menu button matching menuingame.xui's B_Options (UiButtonMainDi + ButtonMainNewV)
// Created via CreateFromXui so AutoAdjustWidth natively sizes focus_bg and arrow for "MOD SETTINGS".
static const char* kModSettingsBtnXui = R"XUI(
<AdvButton>
<Properties>
<Id>B_ModSettings</Id>
<Width>400.000000</Width>
<Height>54.000000</Height>
<Position>0.000000,376.000000,0.000000</Position>
<ClassOverride>UiButtonMainDi</ClassOverride>
<Visual>ButtonMainNewV</Visual>
<Text>MOD SETTINGS</Text>
<AutoAdjustWidth>true</AutoAdjustWidth>
<WidthAdjust>13</WidthAdjust>
<AdjustToRight>true</AdjustToRight>
</Properties>
</AdvButton>
)XUI";

// Timeline-immune right-column text for Keybind/Action/Header rows, dead-centered at X=516 (matching OptionTextSelectSimpleV & OptionSliderSimpleV)
static const char* kRightValTextXui = R"XUI(
<MyText>
<Properties>
<Id>T_MsRightVal</Id>
<Width>240.000000</Width>
<Height>30.000000</Height>
<Position>396.000000,0.000000,0.000000</Position>
<Text></Text>
<TextColor>0xff7c7572</TextColor>
<Font>boxed_r_14</Font>
<TextStyle>5120</TextStyle>
<Uppercase>true</Uppercase>
</Properties>
</MyText>
)XUI";

// Subtle native dark bar behind collapsible dropdown section headers
static const char* kHeaderBgXui = R"XUI(
<IUIAARectangle>
<Properties>
<Id>I_MsHdrBg</Id>
<Width>624.000000</Width>
<Height>26.000000</Height>
<Position>18.000000,2.000000,0.000000</Position>
<Opacity>0.680000</Opacity>
<ImagePath>white</ImagePath>
<ClassOverride>IUIAARectangle</ClassOverride>
<Color>0xff171311</Color>
<Material>menu_antialias.mat</Material>
<UseVertexColor>true</UseVertexColor>
</Properties>
</IUIAARectangle>
)XUI";

// Thin left accent stripe on collapsible dropdown section headers (warm bronze collapsed, amber expanded/focused)
static const char* kHeaderAccentXui = R"XUI(
<IUIAARectangle>
<Properties>
<Id>I_MsHdrAccent</Id>
<Width>3.000000</Width>
<Height>26.000000</Height>
<Position>18.000000,2.000000,0.000000</Position>
<Opacity>0.920000</Opacity>
<ImagePath>white</ImagePath>
<ClassOverride>IUIAARectangle</ClassOverride>
<Color>0xffdd8b1b</Color>
<Material>menu_antialias.mat</Material>
<UseVertexColor>true</UseVertexColor>
</Properties>
</IUIAARectangle>
)XUI";

// Native Dying Light chevron (menu_main_arrow): right-pointing when collapsed, 90deg clockwise down-pointing when expanded
static const char* kHeaderArrowCollapsedXui = R"XUI(
<MyImage>
<Properties>
<Id>I_MsHdrArrow</Id>
<Width>7.500000</Width>
<Height>13.500000</Height>
<Position>27.500000,8.250000,0.000000</Position>
<Pivot>3.750000,6.750000,0.000000</Pivot>
<ImagePath>menu_main_arrow</ImagePath>
<Color>0xffdd8b1b</Color>
</Properties>
</MyImage>
)XUI";

static const char* kHeaderArrowExpandedXui = R"XUI(
<MyImage>
<Properties>
<Id>I_MsHdrArrow</Id>
<Width>7.500000</Width>
<Height>13.500000</Height>
<Position>27.500000,8.250000,0.000000</Position>
<Rotation>0.000000,0.000000,0.707107,0.707107</Rotation>
<Pivot>3.750000,6.750000,0.000000</Pivot>
<ImagePath>menu_main_arrow</ImagePath>
<Color>0xffdd8b1b</Color>
</Properties>
</MyImage>
)XUI";

// Timeline-immune amber section header title for collapsible dropdown sections & Mod Directory rows
static const char* kHeaderTextXui = R"XUI(
<MyText>
<Properties>
<Id>T_MsHdr</Id>
<Width>350.000000</Width>
<Height>30.000000</Height>
<Position>44.000000,0.000000,0.000000</Position>
<Text></Text>
<TextColor>0xffee991e</TextColor>
<Font>boxed_r_14</Font>
<TextStyle>4352</TextStyle>
<Uppercase>true</Uppercase>
</Properties>
</MyText>
)XUI";

// Mod Directory row title (sits slightly left since chevron sits on the right edge) & right-edge chevron
static const char* kModDirTextXui = R"XUI(
<MyText>
<Properties>
<Id>T_MsHdr</Id>
<Width>348.000000</Width>
<Height>30.000000</Height>
<Position>30.000000,0.000000,0.000000</Position>
<Text></Text>
<TextColor>0xffee991e</TextColor>
<Font>boxed_r_14</Font>
<TextStyle>4352</TextStyle>
<Uppercase>true</Uppercase>
</Properties>
</MyText>
)XUI";

static const char* kModDirArrowXui = R"XUI(
<MyImage>
<Properties>
<Id>I_MsHdrArrow</Id>
<Width>7.500000</Width>
<Height>13.500000</Height>
<Position>622.000000,8.250000,0.000000</Position>
<Pivot>3.750000,6.750000,0.000000</Pivot>
<ImagePath>menu_main_arrow</ImagePath>
<Color>0xffdd8b1b</Color>
</Properties>
</MyImage>
)XUI";

static std::string TruncateLabel(const std::string& s, size_t maxChars) {
    if (s.size() <= maxChars || maxChars <= 3) return s;
    size_t cut = maxChars - 3;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) --cut;
    return s.substr(0, cut) + "...";
}

static int CountModSettings(const ModEntry& mod) {
    int n = 0;
    for (const auto& it : mod.items)
        if (it.type != DKMS_TYPE_HEADER) ++n;
    return n;
}

static void SortModsAlphabetical(std::vector<ModEntry>& mods) {
    std::sort(mods.begin(), mods.end(), [](const ModEntry& a, const ModEntry& b) {
        int c = _stricmp(a.name.c_str(), b.name.c_str());
        if (c != 0) return c < 0;
        return _stricmp(a.id.c_str(), b.id.c_str()) < 0;
    });
}

static void ResolveActiveModIndex() {
    if (g_ui.mods.empty()) {
        g_ui.activeModIdx = 0;
        g_ui.activeModId.clear();
        g_ui.modWindowStart = 0;
        g_ui.showingModDir = false;
        return;
    }
    if (g_ui.mods.size() <= (size_t)kModTabWindowSize)
        g_ui.showingModDir = false;
    if (!g_ui.activeModId.empty()) {
        for (int i = 0; i < (int)g_ui.mods.size(); ++i) {
            if (g_ui.mods[(size_t)i].id == g_ui.activeModId) {
                g_ui.activeModIdx = i;
                return;
            }
        }
    }
    g_ui.activeModIdx = std::clamp(g_ui.activeModIdx, 0, (int)g_ui.mods.size() - 1);
    g_ui.activeModId = g_ui.mods[(size_t)g_ui.activeModIdx].id;
}

// Native Chrome Engine XUI definition for the Mod Settings panel — uses ONLY verified vanilla visuals,
// fonts (boxed_*), materials (menu_antialias.mat, menu_bg), and Dying Light's amber (#dd8b1b) palette.
static const char* kModSettingsPanelXui = R"XUI(
<AdvGroup>
<Properties>
<Id>G_ModSettings</Id>
<Width>765.000000</Width>
<Height>592.000000</Height>
<Position>258.000000,102.000000,0.000000</Position>
<Show>false</Show>
</Properties>
<IUIAARectangle>
<Properties>
<Id>ms_bg</Id>
<Width>765.000000</Width>
<Height>536.000000</Height>
<Opacity>0.960000</Opacity>
<ImagePath>menu_bg</ImagePath>
<ClassOverride>IUIAARectangle</ClassOverride>
<Material>menu_antialias.mat</Material>
<UseVertexColor>true</UseVertexColor>
</Properties>
</IUIAARectangle>
<IUIAARectangle>
<Properties>
<Id>ms_line_top</Id>
<Width>765.000000</Width>
<Height>1.800000</Height>
<Position>0.000000,2.000000,0.000000</Position>
<Opacity>0.900000</Opacity>
<ImagePath>white</ImagePath>
<ClassOverride>IUIAARectangle</ClassOverride>
<Color>0xff443f3d</Color>
<Material>menu_antialias.mat</Material>
<UseVertexColor>true</UseVertexColor>
</Properties>
</IUIAARectangle>
<IUIAARectangle>
<Properties>
<Id>ms_line_bot</Id>
<Width>765.000000</Width>
<Height>1.800000</Height>
<Position>0.000000,530.200000,0.000000</Position>
<Opacity>0.900000</Opacity>
<ImagePath>white</ImagePath>
<ClassOverride>IUIAARectangle</ClassOverride>
<Color>0xff443f3d</Color>
<Material>menu_antialias.mat</Material>
<UseVertexColor>true</UseVertexColor>
</Properties>
</IUIAARectangle>
<XuiGroup>
<Properties>
<Id>MsTopMenu</Id>
<Width>765.000000</Width>
<Height>34.000000</Height>
<Position>0.000000,10.000000,0.000000</Position>
</Properties>
<IUIAARectangle>
<Properties>
<Id>ms_top_bg</Id>
<Width>765.000000</Width>
<Height>34.000000</Height>
<Opacity>0.720000</Opacity>
<ImagePath>white</ImagePath>
<Color>0xff070402</Color>
<Material>menu_antialias.mat</Material>
<UseVertexColor>true</UseVertexColor>
</Properties>
</IUIAARectangle>
<IUIAARectangle>
<Properties>
<Id>ms_top_l1</Id>
<Width>765.000000</Width>
<Height>1.500000</Height>
<Position>0.000000,2.000000,0.000000</Position>
<ImagePath>white</ImagePath>
<Color>0xff36312e</Color>
<Material>menu_antialias.mat</Material>
<UseVertexColor>true</UseVertexColor>
</Properties>
</IUIAARectangle>
<IUIAARectangle>
<Properties>
<Id>ms_top_l2</Id>
<Width>765.000000</Width>
<Height>1.500000</Height>
<Position>0.000000,31.000000,0.000000</Position>
<ImagePath>white</ImagePath>
<Color>0xff36312e</Color>
<Material>menu_antialias.mat</Material>
<UseVertexColor>true</UseVertexColor>
</Properties>
</IUIAARectangle>
<AdvButton>
<Properties>
<Id>B_MsPrevMod</Id>
<Width>40.000000</Width>
<Height>34.000000</Height>
<Position>122.000000,0.000000,0.000000</Position>
<ClassOverride>UIButton</ClassOverride>
<CanFocus>false</CanFocus>
</Properties>
<MyText>
<Properties>
<Id>T_MsPrevMod</Id>
<Width>40.000000</Width>
<Height>34.000000</Height>
<Position>0.000000,0.000000,0.000000</Position>
<Text>&lt;</Text>
<TextColor>0xffdd8b1b</TextColor>
<Font>boxed_m_13</Font>
<TextStyle>5120</TextStyle>
<Shadow>true</Shadow>
</Properties>
</MyText>
</AdvButton>
<MyText>
<Properties>
<Id>T_MsModTitle</Id>
<Width>435.000000</Width>
<Height>34.000000</Height>
<Position>165.000000,0.000000,0.000000</Position>
<Text>MOD SETTINGS</Text>
<TextColor>0xffdd8b1b</TextColor>
<Font>boxed_m_13</Font>
<TextStyle>5120</TextStyle>
<Uppercase>true</Uppercase>
<Shadow>true</Shadow>
</Properties>
</MyText>
<AdvButton>
<Properties>
<Id>B_MsNextMod</Id>
<Width>40.000000</Width>
<Height>34.000000</Height>
<Position>603.000000,0.000000,0.000000</Position>
<ClassOverride>UIButton</ClassOverride>
<CanFocus>false</CanFocus>
</Properties>
<MyText>
<Properties>
<Id>T_MsNextMod</Id>
<Width>40.000000</Width>
<Height>34.000000</Height>
<Position>0.000000,0.000000,0.000000</Position>
<Text>&gt;</Text>
<TextColor>0xffdd8b1b</TextColor>
<Font>boxed_m_13</Font>
<TextStyle>5120</TextStyle>
<Shadow>true</Shadow>
</Properties>
</MyText>
</AdvButton>
</XuiGroup>
<XuiGroup>
<Properties>
<Id>MsCatBar</Id>
<Width>765.000000</Width>
<Height>30.000000</Height>
<Position>0.000000,46.000000,0.000000</Position>
</Properties>
<IUIAARectangle>
<Properties>
<Id>ms_cat_bg</Id>
<Width>765.000000</Width>
<Height>28.000000</Height>
<Opacity>0.480000</Opacity>
<ImagePath>white</ImagePath>
<Color>0xff0e0b0a</Color>
<Material>menu_antialias.mat</Material>
<UseVertexColor>true</UseVertexColor>
</Properties>
</IUIAARectangle>
<UINaviButton>
<Properties>
<Id>B_MsPrevCat</Id>
<Width>38.000000</Width>
<Height>28.000000</Height>
<Position>10.000000,0.000000,0.000000</Position>
<ClassOverride>UIDialogButton</ClassOverride>
<Visual>ButtonWithHintV</Visual>
<UnfocusedInput>true</UnfocusedInput>
<PressKey>22533</PressKey>
<CanFocus>false</CanFocus>
</Properties>
</UINaviButton>
<AdvButton>
<Properties>
<Id>B_MsCat0</Id>
<Width>106.000000</Width>
<Height>28.000000</Height>
<Position>52.000000,0.000000,0.000000</Position>
<ClassOverride>UIButton</ClassOverride>
<CanFocus>false</CanFocus>
</Properties>
<MyText>
<Properties>
<Id>T_MsCat0</Id>
<Width>106.000000</Width>
<Height>28.000000</Height>
<Position>0.000000,0.000000,0.000000</Position>
<Text>ALL</Text>
<TextColor>0xffdd8b1b</TextColor>
<Font>boxed_m_10</Font>
<TextStyle>5120</TextStyle>
<Uppercase>true</Uppercase>
<Shadow>true</Shadow>
</Properties>
</MyText>
</AdvButton>
<AdvButton>
<Properties>
<Id>B_MsCat1</Id>
<Width>106.000000</Width>
<Height>28.000000</Height>
<Position>162.000000,0.000000,0.000000</Position>
<Show>false</Show>
<ClassOverride>UIButton</ClassOverride>
<CanFocus>false</CanFocus>
</Properties>
<MyText>
<Properties>
<Id>T_MsCat1</Id>
<Width>106.000000</Width>
<Height>28.000000</Height>
<Position>0.000000,0.000000,0.000000</Position>
<Text>CAT1</Text>
<TextColor>0xffb0a8a4</TextColor>
<Font>boxed_m_10</Font>
<TextStyle>5120</TextStyle>
<Uppercase>true</Uppercase>
<Shadow>true</Shadow>
</Properties>
</MyText>
</AdvButton>
<AdvButton>
<Properties>
<Id>B_MsCat2</Id>
<Width>106.000000</Width>
<Height>28.000000</Height>
<Position>272.000000,0.000000,0.000000</Position>
<Show>false</Show>
<ClassOverride>UIButton</ClassOverride>
<CanFocus>false</CanFocus>
</Properties>
<MyText>
<Properties>
<Id>T_MsCat2</Id>
<Width>106.000000</Width>
<Height>28.000000</Height>
<Position>0.000000,0.000000,0.000000</Position>
<Text>CAT2</Text>
<TextColor>0xffb0a8a4</TextColor>
<Font>boxed_m_10</Font>
<TextStyle>5120</TextStyle>
<Uppercase>true</Uppercase>
<Shadow>true</Shadow>
</Properties>
</MyText>
</AdvButton>
<AdvButton>
<Properties>
<Id>B_MsCat3</Id>
<Width>106.000000</Width>
<Height>28.000000</Height>
<Position>382.000000,0.000000,0.000000</Position>
<Show>false</Show>
<ClassOverride>UIButton</ClassOverride>
<CanFocus>false</CanFocus>
</Properties>
<MyText>
<Properties>
<Id>T_MsCat3</Id>
<Width>106.000000</Width>
<Height>28.000000</Height>
<Position>0.000000,0.000000,0.000000</Position>
<Text>CAT3</Text>
<TextColor>0xffb0a8a4</TextColor>
<Font>boxed_m_10</Font>
<TextStyle>5120</TextStyle>
<Uppercase>true</Uppercase>
<Shadow>true</Shadow>
</Properties>
</MyText>
</AdvButton>
<AdvButton>
<Properties>
<Id>B_MsCat4</Id>
<Width>106.000000</Width>
<Height>28.000000</Height>
<Position>492.000000,0.000000,0.000000</Position>
<Show>false</Show>
<ClassOverride>UIButton</ClassOverride>
<CanFocus>false</CanFocus>
</Properties>
<MyText>
<Properties>
<Id>T_MsCat4</Id>
<Width>106.000000</Width>
<Height>28.000000</Height>
<Position>0.000000,0.000000,0.000000</Position>
<Text>CAT4</Text>
<TextColor>0xffb0a8a4</TextColor>
<Font>boxed_m_10</Font>
<TextStyle>5120</TextStyle>
<Uppercase>true</Uppercase>
<Shadow>true</Shadow>
</Properties>
</MyText>
</AdvButton>
<AdvButton>
<Properties>
<Id>B_MsCat5</Id>
<Width>106.000000</Width>
<Height>28.000000</Height>
<Position>602.000000,0.000000,0.000000</Position>
<Show>false</Show>
<ClassOverride>UIButton</ClassOverride>
<CanFocus>false</CanFocus>
</Properties>
<MyText>
<Properties>
<Id>T_MsCat5</Id>
<Width>106.000000</Width>
<Height>28.000000</Height>
<Position>0.000000,0.000000,0.000000</Position>
<Text>CAT5</Text>
<TextColor>0xffb0a8a4</TextColor>
<Font>boxed_m_10</Font>
<TextStyle>5120</TextStyle>
<Uppercase>true</Uppercase>
<Shadow>true</Shadow>
</Properties>
</MyText>
</AdvButton>
<UINaviButton>
<Properties>
<Id>B_MsNextCat</Id>
<Width>38.000000</Width>
<Height>28.000000</Height>
<Position>717.000000,0.000000,0.000000</Position>
<ClassOverride>UIDialogButton</ClassOverride>
<Visual>ButtonWithHintV</Visual>
<UnfocusedInput>true</UnfocusedInput>
<PressKey>22532</PressKey>
<CanFocus>false</CanFocus>
</Properties>
</UINaviButton>
<IUIAARectangle>
<Properties>
<Id>I_MsCatUnderline</Id>
<Width>106.000000</Width>
<Height>2.500000</Height>
<Position>52.000000,26.500000,0.000000</Position>
<ImagePath>white</ImagePath>
<ClassOverride>IUIAARectangle</ClassOverride>
<Color>0xffdd8b1b</Color>
<Material>menu_antialias.mat</Material>
<UseVertexColor>true</UseVertexColor>
</Properties>
</IUIAARectangle>
</XuiGroup>
<UIListBox>
<Properties>
<Id>MsOptionsList</Id>
<Width>682.000000</Width>
<Height>380.000000</Height>
<Position>42.000000,76.000000,0.000000</Position>
<Visual>ListBoxOptionsV</Visual>
<FocusSetSelection>true</FocusSetSelection>
</Properties>
</UIListBox>
<IUIAARectangle>
<Properties>
<Id>ms_hint_sep</Id>
<Width>715.000000</Width>
<Height>1.500000</Height>
<Position>25.000000,456.000000,0.000000</Position>
<Opacity>0.750000</Opacity>
<ImagePath>white</ImagePath>
<ClassOverride>IUIAARectangle</ClassOverride>
<Color>0xff443f3d</Color>
<Material>menu_antialias.mat</Material>
<UseVertexColor>true</UseVertexColor>
</Properties>
</IUIAARectangle>
<MyText>
<Properties>
<Id>T_MsHintHeader</Id>
<Width>710.000000</Width>
<Height>18.000000</Height>
<Position>28.000000,462.000000,0.000000</Position>
<Text>MOD SETTINGS</Text>
<TextColor>0xffdd8b1b</TextColor>
<Font>boxed_b_10</Font>
<Uppercase>true</Uppercase>
</Properties>
</MyText>
<MyText>
<Properties>
<Id>T_MsHintBody</Id>
<Width>710.000000</Width>
<Height>48.000000</Height>
<Position>28.000000,481.000000,0.000000</Position>
<Text>Select a setting to edit. Changes apply immediately and save automatically.</Text>
<TextColor>0xffb5ada9</TextColor>
<Font>boxed_r_10</Font>
<ClassOverride>UISmartText</ClassOverride>
<MultiLine>true</MultiLine>
</Properties>
</MyText>
<XuiGroup>
<Properties>
<Id>MsButtons</Id>
<Width>765.000000</Width>
<Height>44.000000</Height>
<Position>0.000000,542.000000,0.000000</Position>
</Properties>
<UINaviButton>
<Properties>
<Id>B_MsDefault</Id>
<Width>180.000000</Width>
<Height>42.000000</Height>
<Position>0.000000,0.000000,0.000000</Position>
<ClassOverride>UIDialogButton</ClassOverride>
<Visual>ButtonDialogV</Visual>
<UnfocusedInput>true</UnfocusedInput>
<Text>&amp;MenuOptionsDefault&amp;</Text>
<PressKey>22531</PressKey>
<CanFocus>false</CanFocus>
<WidthAdjust>0</WidthAdjust>
</Properties>
</UINaviButton>
<MyText>
<Properties>
<Id>T_MsStatus</Id>
<Width>360.000000</Width>
<Height>32.000000</Height>
<Position>202.000000,6.000000,0.000000</Position>
<Text></Text>
<TextColor>0xffdd8b1b</TextColor>
<Font>boxed_m_13</Font>
<TextStyle>5120</TextStyle>
<Uppercase>true</Uppercase>
<Shadow>true</Shadow>
</Properties>
</MyText>
<UINaviButton>
<Properties>
<Id>B_MsBack</Id>
<Width>120.000000</Width>
<Height>42.000000</Height>
<Position>645.000000,0.000000,0.000000</Position>
<ClassOverride>UIDialogButton</ClassOverride>
<Visual>ButtonDialogV</Visual>
<UnfocusedInput>true</UnfocusedInput>
<Text>&amp;MenuBack&amp;</Text>
<PressKey>22529</PressKey>
<CanFocus>false</CanFocus>
<WidthAdjust>0</WidthAdjust>
</Properties>
</UINaviButton>
</XuiGroup>
</AdvGroup>
)XUI";

// Scale 1280x720-authored XUI XML geometry (<Width>, <Height>, <Position>) to match the live
// screen resolution (e.g., 1.5x at 1080p, 2.0x at 1440p, 3.0x at 4K). CreateFromXuiString does
// not run Chrome Engine's initial load-time resolution scaling pass on dynamically added elements.
static std::string ScaleXuiXml(const char* xml, float scale) {
    if (!xml) return {};
    std::string src(xml);
    if (fabsf(scale - 1.0f) < 1e-4f) return src;

    auto scaleSingleTag = [&](std::string& s, const char* openTag, const char* closeTag) {
        size_t oLen = strlen(openTag), cLen = strlen(closeTag);
        std::string out;
        out.reserve(s.size() + 128);
        size_t pos = 0;
        while (pos < s.size()) {
            size_t a = s.find(openTag, pos);
            if (a == std::string::npos) { out.append(s, pos); break; }
            size_t b = s.find(closeTag, a + oLen);
            if (b == std::string::npos) { out.append(s, pos); break; }
            out.append(s, pos, (a + oLen) - pos);
            float v = strtof(s.c_str() + a + oLen, nullptr);
            char buf[48];
            snprintf(buf, sizeof(buf), "%.6f", (double)(v * scale));
            out.append(buf);
            out.append(closeTag, cLen);
            pos = b + cLen;
        }
        s.swap(out);
    };

    scaleSingleTag(src, "<Width>", "</Width>");
    scaleSingleTag(src, "<Height>", "</Height>");

    // Scale <Position>x,y,z</Position> and <Pivot>x,y,z</Pivot> (scale x and y, preserve z)
    auto scaleVec3Tag = [&](std::string& s, const char* openTag, const char* closeTag) {
        size_t oLen = strlen(openTag), cLen = strlen(closeTag);
        std::string out;
        out.reserve(s.size() + 128);
        size_t pos = 0;
        while (pos < s.size()) {
            size_t a = s.find(openTag, pos);
            if (a == std::string::npos) { out.append(s, pos); break; }
            size_t b = s.find(closeTag, a + oLen);
            if (b == std::string::npos) { out.append(s, pos); break; }
            out.append(s, pos, (a + oLen) - pos);
            float x = 0.0f, y = 0.0f, z = 0.0f;
            std::string inner = s.substr(a + oLen, b - (a + oLen));
            if (sscanf_s(inner.c_str(), "%f,%f,%f", &x, &y, &z) >= 2) {
                char buf[96];
                snprintf(buf, sizeof(buf), "%.6f,%.6f,%.6f", (double)(x * scale), (double)(y * scale), (double)z);
                out.append(buf);
            } else {
                out.append(inner);
            }
            out.append(closeTag, cLen);
            pos = b + cLen;
        }
        s.swap(out);
    };

    scaleVec3Tag(src, "<Position>", "</Position>");
    scaleVec3Tag(src, "<Pivot>", "</Pivot>");
    return src;
}

static void SetStatusToast(const std::string& msg, ULONGLONG durationMs = 2000) {
    if (!g_ui.txtStatus) return;
    SetTextW(g_ui.txtStatus, msg);
    g_ui.statusClearAt = msg.empty() ? 0 : (GetTickCount64() + durationMs);
}

static void SetFooterHint(const std::string& header, const std::string& body) {
    if (g_ui.txtHintHeader) SetTextW(g_ui.txtHintHeader, header);
    if (g_ui.txtHintBody) SetTextW(g_ui.txtHintBody, body);
}

static std::string FormatIntValue(const SettingEntry& s, int v) {
    char buf[64];
    snprintf(buf, sizeof(buf), s.fmt.empty() ? "%d" : s.fmt.c_str(), v);
    return buf;
}

static std::string FormatFloatValue(const SettingEntry& s, float v) {
    char buf[64];
    snprintf(buf, sizeof(buf), s.fmt.empty() ? "%.2f" : s.fmt.c_str(), (double)v);
    return buf;
}

static bool IsGameForeground() {
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

struct PendingSaveSnap {
    bool active = false;
    DKMS_ModHandle modHandle = 0;
    DKMS_VoidFn fn = nullptr;
    void* ud = nullptr;
};

static PendingSaveSnap TakePendingSave() {
    PendingSaveSnap snap{};
    if (!g_ui.pendingSave) return snap;
    snap.active = true;
    snap.modHandle = g_ui.pendingSaveModHandle;
    snap.fn = g_ui.pendingSaveFn;
    snap.ud = g_ui.pendingSaveUd;
    g_ui.pendingSave = false;
    g_ui.pendingSaveAt = 0;
    g_ui.pendingSaveModHandle = 0;
    g_ui.pendingSaveFn = nullptr;
    g_ui.pendingSaveUd = nullptr;
    return snap;
}

static void FlushDetachedSave(const PendingSaveSnap& snap) {
    if (!snap.active || !snap.fn) return;
    if (snap.modHandle && !RegistryHasMod(snap.modHandle)) return;  // Mod unregistered/unloaded while debounce timer was pending
    CallVoid(snap.fn, snap.ud);
}

static void FlushPendingSave() {
    PendingSaveSnap snap = TakePendingSave();
    FlushDetachedSave(snap);
}

static void ScheduleModSave(DKMS_ModHandle modHandle, DKMS_VoidFn fn, void* ud) {
    if (!fn) return;
    g_ui.pendingSave = true;
    g_ui.pendingSaveAt = GetTickCount64() + 200;
    g_ui.pendingSaveModHandle = modHandle;
    g_ui.pendingSaveFn = fn;
    g_ui.pendingSaveUd = ud;
}

static int IntStepCount(const SettingEntry& s) {
    int64_t span = (int64_t)s.maxInt - (int64_t)s.minInt;
    int64_t step = (s.stepInt > 0) ? (int64_t)s.stepInt : 1;
    if (span <= 0) return 1;
    return (int)std::clamp<int64_t>((span + step - 1) / step, 1, 100000);
}

static int FloatStepCount(const SettingEntry& s) {
    double span = (double)s.maxFloat - (double)s.minFloat;
    double step = (s.stepFloat > 0.0001f) ? (double)s.stepFloat : 0.1;
    if (!std::isfinite(span) || !std::isfinite(step) || span <= 0.0) return 1;
    double raw = std::ceil(span / step - 1e-6);
    if (!std::isfinite(raw) || raw < 1.0) return 1;
    if (raw > 100000.0) return 100000;
    return (int)raw;
}

static std::string SliderLabelText(const SettingEntry& s, int curStep) {
    if (s.type == DKMS_TYPE_INT) {
        int val = std::clamp((int)((int64_t)s.minInt + (int64_t)curStep * s.stepInt), s.minInt, s.maxInt);
        return s.label + "   [" + FormatIntValue(s, val) + "]";
    }
    float val = std::clamp(s.minFloat + (float)curStep * s.stepFloat, s.minFloat, s.maxFloat);
    return s.label + "   [" + FormatFloatValue(s, val) + "]";
}

static int IntToStep(const SettingEntry& s, int v) {
    v = std::clamp(v, s.minInt, s.maxInt);
    int steps = IntStepCount(s);
    double raw = std::round((double)((int64_t)v - (int64_t)s.minInt) / (double)((s.stepInt > 0) ? s.stepInt : 1));
    return std::clamp((int)raw, 0, steps);
}

static int FloatToStep(const SettingEntry& s, float v) {
    if (!std::isfinite(v)) v = s.defFloat;
    v = std::clamp(v, s.minFloat, s.maxFloat);
    int steps = FloatStepCount(s);
    double step = (s.stepFloat > 0.0001f) ? (double)s.stepFloat : 0.1;
    double raw = std::round((double)(v - s.minFloat) / step);
    if (!std::isfinite(raw)) return 0;
    return std::clamp((int)raw, 0, steps);
}

static void SetButtonRightText(void* btn, const std::string& rightText, bool amber = false, bool focused = false) {
    if (!btn) return;
    // Clear vanilla IUITextPresenter_2 so ListButtonOptionsV's focus timeline never overlaps or hides our text
    if (void* p2 = FindElem(btn, "IUITextPresenter_2", true)) {
        SetTextW(p2, "");
        SetElemVisible(p2, false);
    }
    void* rv = FindElem(btn, "T_MsRightVal", false);
    if (!rv && !rightText.empty()) {
        CreateFromXui(btn, ScaleXuiXml(kRightValTextXui, g_ui.uiScale));
        rv = FindElem(btn, "T_MsRightVal", false);
    }
    if (rv) {
        SetElemVisible(rv, !rightText.empty());
        SetTextW(rv, rightText);
        if (amber) SetTextColor(rv, 0.93f, 0.60f, 0.12f, 1.0f);
        else if (focused) SetTextColor(rv, 0.85f, 0.85f, 0.85f, 1.0f);
        else SetTextColor(rv, 0.50f, 0.47f, 0.45f, 1.0f);
    }
}

static void ApplyRowFocusVisuals(int idx, bool focused) {
    if (idx < 0 || idx >= (int)g_ui.rows.size()) return;
    const auto& rb = g_ui.rows[(size_t)idx];
    if (!rb.widget) return;
    if (rb.isDropdownHeader || rb.isModDirRow) {
        if (rb.visBg) {
            if (focused) {
                SetViewColor(rb.visBg, 0.16f, 0.13f, 0.11f, 1.0f);
                SetElemOpacity(rb.visBg, 0.86f);
            } else {
                SetViewColor(rb.visBg, 0.09f, 0.075f, 0.067f, 1.0f);
                SetElemOpacity(rb.visBg, 0.68f);
            }
        }
        if (rb.visAccent) {
            bool lit = focused || (rb.isDropdownHeader && rb.expanded) ||
                       (rb.isModDirRow && rb.modIndex == g_ui.activeModIdx);
            if (lit) SetViewColor(rb.visAccent, 0.93f, 0.60f, 0.12f, 1.0f);
            else SetViewColor(rb.visAccent, 0.42f, 0.32f, 0.22f, 1.0f);
        }
        if (rb.visArrow) {
            if (focused) SetViewColor(rb.visArrow, 1.00f, 0.78f, 0.28f, 1.0f);
            else SetViewColor(rb.visArrow, 0.87f, 0.55f, 0.11f, 1.0f);
        }
        if (rb.visHdrText) {
            if (focused) SetTextColor(rb.visHdrText, 1.00f, 0.80f, 0.34f, 1.0f);
            else SetTextColor(rb.visHdrText, 0.93f, 0.60f, 0.12f, 1.0f);
        }
        if (rb.visRightVal) {
            if (focused) SetTextColor(rb.visRightVal, 0.88f, 0.86f, 0.84f, 1.0f);
            else SetTextColor(rb.visRightVal, 0.54f, 0.50f, 0.47f, 1.0f);
        }
    } else if (rb.setting.type == DKMS_TYPE_KEYBIND) {
        if (g_ui.capturing && g_ui.captureRowIdx == idx) return;
        void* rv = rb.visRightVal ? rb.visRightVal : FindElem(rb.widget, "T_MsRightVal", false);
        if (rv) {
            if (focused) SetTextColor(rv, 0.85f, 0.85f, 0.85f, 1.0f);
            else SetTextColor(rv, 0.50f, 0.47f, 0.45f, 1.0f);
        }
    }
}

static void RefreshButtonRowFocusColors(int selIdx) {
    if (g_ui.prevHighlightedRow != selIdx) {
        if (g_ui.prevHighlightedRow >= 0 && g_ui.prevHighlightedRow < (int)g_ui.rows.size())
            ApplyRowFocusVisuals(g_ui.prevHighlightedRow, false);
        if (selIdx >= 0 && selIdx < (int)g_ui.rows.size())
            ApplyRowFocusVisuals(selIdx, true);
        g_ui.prevHighlightedRow = selIdx;
    }
}

static void CancelKeyCapture(bool restoreVisual = true) {
    if (!g_ui.capturing) return;
    int idx = g_ui.captureRowIdx;
    g_ui.capturing = false;
    g_ui.captureRowIdx = -1;
    if (restoreVisual && idx >= 0 && idx < (int)g_ui.rows.size()) {
        const auto& row = g_ui.rows[(size_t)idx];
        int vk = CallGetInt(row.setting, row.setting.defInt);
        int sel = g_ui.listBox ? ListGetSelected(g_ui.listBox) : -1;
        SetButtonRightText(row.widget, "[ " + FormatVkName(vk) + " ]", false, idx == sel);
        SetFooterHint(row.setting.label, row.setting.description);
    }
    SetStatusToast("CANCELLED", 1200);
    SyncHotkeyStates();
}

static void StartKeyCapture(int rowIdx) {
    if (rowIdx < 0 || rowIdx >= (int)g_ui.rows.size()) return;
    const auto& row = g_ui.rows[(size_t)rowIdx];
    if (row.setting.type != DKMS_TYPE_KEYBIND) return;

    g_ui.capturing = true;
    g_ui.captureRowIdx = rowIdx;
    g_ui.captureStartMs = GetTickCount64();
    for (int vk = 0; vk < 256; ++vk)
        g_ui.prevKeyDown[vk] = (GetAsyncKeyState(vk) & 0x8000) ? 1 : 0;

    SetButtonRightText(row.widget, "[ PRESS KEY... ]", true);
    std::string hint = "Press any keyboard key or mouse button (Mouse3/4/5) to bind. Press ESC to cancel.";
    if (row.setting.allowUnbind) hint += " Press BACKSPACE or DELETE to unbind.";
    SetFooterHint(row.setting.label + "  —  REBINDING", hint);
    SetStatusToast("PRESS ANY KEY...", 10000);
    Log("keybind: capture started for '%s'", row.setting.id.c_str());
}

static bool IsBindableVk(int vk) {
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return true;
    if (vk >= VK_F1 && vk <= VK_F12) return true;
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return true;
    switch (vk) {
        case VK_MBUTTON: case VK_XBUTTON1: case VK_XBUTTON2:
        case VK_TAB: case VK_CAPITAL: case VK_SPACE: case VK_BACK:
        case VK_LSHIFT: case VK_RSHIFT: case VK_LCONTROL: case VK_RCONTROL:
        case VK_LMENU: case VK_RMENU:
        case VK_INSERT: case VK_DELETE: case VK_HOME: case VK_END:
        case VK_PRIOR: case VK_NEXT:
        case VK_OEM_1: case VK_OEM_2: case VK_OEM_3: case VK_OEM_4:
        case VK_OEM_5: case VK_OEM_6: case VK_OEM_7:
        case VK_OEM_MINUS: case VK_OEM_PLUS: case VK_OEM_COMMA: case VK_OEM_PERIOD:
        case VK_MULTIPLY: case VK_ADD: case VK_SUBTRACT: case VK_DECIMAL: case VK_DIVIDE:
            return true;
        default:
            return false;
    }
}

static void ApplyKeybind(int rowIdx, int vk) {
    if (rowIdx < 0 || rowIdx >= (int)g_ui.rows.size()) return;
    if (g_ui.activeModIdx < 0 || g_ui.activeModIdx >= (int)g_ui.mods.size()) return;
    SettingEntry s = g_ui.rows[(size_t)rowIdx].setting;
    void* w = g_ui.rows[(size_t)rowIdx].widget;
    DKMS_VoidFn onSave = g_ui.mods[(size_t)g_ui.activeModIdx].onSave;
    void* modUd = g_ui.mods[(size_t)g_ui.activeModIdx].userData;

    FlushPendingSave();
    CallSetInt(s, vk);
    CallVoid(onSave, modUd);
    int sel = g_ui.listBox ? ListGetSelected(g_ui.listBox) : -1;
    if (rowIdx < (int)g_ui.rows.size() && g_ui.rows[(size_t)rowIdx].widget == w)
        SetButtonRightText(w, "[ " + FormatVkName(vk) + " ]", false, rowIdx == sel);
    SetFooterHint(s.label, s.description);
    SetStatusToast("BOUND: " + FormatVkName(vk), 2000);
    Log("keybind: '%s' -> %s (0x%02X) ok", s.id.c_str(), FormatVkName(vk).c_str(), vk);
}

static void PollKeyCapture() {
    if (!g_ui.capturing) return;
    if (!IsGameForeground()) return;
    ULONGLONG now = GetTickCount64();
    if (now < g_ui.captureStartMs + 140) {
        for (int vk = 0; vk < 256; ++vk)
            g_ui.prevKeyDown[vk] = (GetAsyncKeyState(vk) & 0x8000) ? 1 : 0;
        return;
    }
    // Check Escape first
    bool escNow = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;
    if (escNow && !g_ui.prevKeyDown[VK_ESCAPE]) {
        g_ui.suppressBackUntil = now + 260;
        CancelKeyCapture(true);
        return;
    }
    g_ui.prevKeyDown[VK_ESCAPE] = escNow ? 1 : 0;

    for (int vk = 1; vk < 255; ++vk) {
        if (vk == VK_ESCAPE || vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_RETURN) continue;
        if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU) continue;  // use L/R specific keys
        bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
        bool rising = down && !g_ui.prevKeyDown[vk];
        g_ui.prevKeyDown[vk] = down ? 1 : 0;
        if (!rising || !IsBindableVk(vk)) continue;

        int rowIdx = g_ui.captureRowIdx;
        bool unbind = (rowIdx >= 0 && rowIdx < (int)g_ui.rows.size() &&
                       g_ui.rows[(size_t)rowIdx].setting.allowUnbind &&
                       (vk == VK_BACK || vk == VK_DELETE));
        g_ui.capturing = false;
        g_ui.captureRowIdx = -1;
        g_ui.suppressPressUntil = now + 220;
        SyncHotkeyStates();
        ApplyKeybind(rowIdx, unbind ? 0 : vk);
        return;
    }
}

static void RefreshCatTabColors() {
    for (int i = 0; i < g_ui.catTotalTabs && i < kMaxCatTabs; ++i) {
        void* t = g_ui.catTexts[i];
        if (!t) continue;
        if (i == g_ui.activeTabSlot) SetTextColor(t, 0.93f, 0.60f, 0.12f, 1.0f);       // Dying Light amber
        else if (i == g_ui.hoveredCatIdx) SetTextColor(t, 0.96f, 0.94f, 0.92f, 1.0f);  // Crisp white hover
        else SetTextColor(t, 0.72f, 0.69f, 0.67f, 1.0f);                               // Warm muted grey
    }
}

static void EnsureButtonReady(void* btn) {
    if (!btn) return;
    SetCtrlEnable(btn, true);
    SetUIControlState(btn, 2);  // EUIElementState::Normal (required by UIButton::TriggerPress)
    InvalidateControlTree(btn);
}

static void InitPanelButtons() {
    EnsureButtonReady(g_ui.btnPrevMod);
    EnsureButtonReady(g_ui.btnNextMod);
    EnsureButtonReady(g_ui.btnPrevCat);
    EnsureButtonReady(g_ui.btnNextCat);
    for (int i = 0; i < kMaxCatTabs; ++i) EnsureButtonReady(g_ui.catBtns[i]);
    EnsureButtonReady(g_ui.btnDefault);
    EnsureButtonReady(g_ui.btnBack);
    if (g_ui.panel) InvalidateControlTree(g_ui.panel);
    if (g_ui.menu) InvalidateControlTree(g_ui.menu);
}

static void UpdateTabHoverHighlight(bool isFg) {
    if (!g_ui.panelOpen || g_ui.catTotalTabs <= 1 || !isFg) {
        if (g_ui.hoveredCatIdx != -1) {
            g_ui.hoveredCatIdx = -1;
            RefreshCatTabColors();
        }
        return;
    }
    HWND fg = GetForegroundWindow();
    POINT pt{};
    RECT rc{};
    if (!fg || !GetCursorPos(&pt) || !ScreenToClient(fg, &pt) || !GetClientRect(fg, &rc)) return;
    float cw = (float)(rc.right - rc.left);
    float ch = (float)(rc.bottom - rc.top);
    if (cw < 100.0f || ch < 100.0f || g_ui.builtMenuW < 100.0f || g_ui.builtMenuH < 100.0f) return;

    float ux = (float)pt.x * (g_ui.builtMenuW / cw);
    float uy = (float)pt.y * (g_ui.builtMenuH / ch);
    float s = g_ui.uiScale;
    float barTop = g_ui.panelY + 46.0f * s;
    float barBot = barTop + 28.0f * s;

    int hit = -1;
    if (uy >= barTop && uy <= barBot) {
        float lx = ux - g_ui.panelX;
        for (int i = 0; i < g_ui.catTotalTabs && i < kMaxCatTabs; ++i) {
            float tx = g_ui.catStartX + (float)i * (g_ui.catTabW + g_ui.catGap);
            if (lx >= tx && lx <= tx + g_ui.catTabW) {
                hit = i;
                break;
            }
        }
    }
    if (hit != g_ui.hoveredCatIdx) {
        g_ui.hoveredCatIdx = hit;
        RefreshCatTabColors();
    }
}

static void UpdateHeaderAndTabs() {
    if (!g_ui.panelBuilt) return;
    int modCount = (int)g_ui.mods.size();
    for (int i = 0; i < kMaxCatTabs; ++i) g_ui.slotModIdx[i] = -1;
    if (modCount <= 0) {
        if (g_ui.txtModTitle) SetTextW(g_ui.txtModTitle, "MOD SETTINGS");
        if (g_ui.btnPrevMod) SetElemVisible(g_ui.btnPrevMod, false);
        if (g_ui.btnNextMod) SetElemVisible(g_ui.btnNextMod, false);
        if (g_ui.btnPrevCat) SetElemVisible(g_ui.btnPrevCat, false);
        if (g_ui.btnNextCat) SetElemVisible(g_ui.btnNextCat, false);
        if (g_ui.btnDefault) SetElemVisible(g_ui.btnDefault, false);
        for (int i = 0; i < kMaxCatTabs; ++i)
            if (g_ui.catBtns[i]) SetElemVisible(g_ui.catBtns[i], false);
        if (g_ui.catUnderline) SetElemVisible(g_ui.catUnderline, false);
        g_ui.catTotalTabs = 0;
        g_ui.activeTabSlot = 0;
        g_ui.hoveredCatIdx = -1;
        g_ui.showingModDir = false;
        return;
    }

    ResolveActiveModIndex();
    const auto& mod = g_ui.mods[(size_t)g_ui.activeModIdx];
    bool hasModDir = (modCount > kModTabWindowSize);
    if (!hasModDir) g_ui.showingModDir = false;

    // Keep the 4-mod sliding window anchored around activeModIdx so 5..200+ installed mods never crowd the top bar
    if (hasModDir) {
        if (g_ui.activeModIdx < g_ui.modWindowStart)
            g_ui.modWindowStart = g_ui.activeModIdx;
        else if (g_ui.activeModIdx >= g_ui.modWindowStart + kModTabWindowSize)
            g_ui.modWindowStart = g_ui.activeModIdx - (kModTabWindowSize - 1);
        g_ui.modWindowStart = std::clamp(g_ui.modWindowStart, 0, modCount - kModTabWindowSize);
    } else {
        g_ui.modWindowStart = 0;
    }

    if (g_ui.showingModDir) {
        std::string title = "ALL INSTALLED MODS  (" + std::to_string(modCount) + ")";
        if (g_ui.txtModTitle) SetTextW(g_ui.txtModTitle, title);
        if (g_ui.btnPrevMod) SetElemVisible(g_ui.btnPrevMod, false);
        if (g_ui.btnNextMod) SetElemVisible(g_ui.btnNextMod, false);
        if (g_ui.btnDefault) SetElemVisible(g_ui.btnDefault, false);
    } else {
        std::string title = mod.name;
        if (!mod.version.empty()) title += "  v" + TruncateLabel(mod.version, 12);
        title = TruncateLabel(title, 36);
        if (modCount > 1)
            title += "  (" + std::to_string(g_ui.activeModIdx + 1) + "/" + std::to_string(modCount) + ")";
        if (g_ui.txtModTitle) SetTextW(g_ui.txtModTitle, title);
        if (g_ui.btnPrevMod) SetElemVisible(g_ui.btnPrevMod, modCount > 1);
        if (g_ui.btnNextMod) SetElemVisible(g_ui.btnNextMod, modCount > 1);
        if (g_ui.btnDefault) SetElemVisible(g_ui.btnDefault, true);
    }

    // Top bar holds clickable Mod Tabs (replaces old category bar since sections now use collapsible dropdowns):
    // - 1..4 mods: show every mod tab directly
    // - 5+ mods:   slot 0 = "MODS (N)" scrollable directory, slots 1..4 = sliding 4-mod window
    int totalTabs = hasModDir ? (1 + kModTabWindowSize) : modCount;
    if (hasModDir) {
        g_ui.slotModIdx[0] = -1;  // Directory tab
        for (int k = 0; k < kModTabWindowSize; ++k)
            g_ui.slotModIdx[1 + k] = g_ui.modWindowStart + k;
        g_ui.activeTabSlot = g_ui.showingModDir ? 0 : (1 + (g_ui.activeModIdx - g_ui.modWindowStart));
    } else {
        for (int i = 0; i < modCount; ++i) g_ui.slotModIdx[i] = i;
        g_ui.activeTabSlot = g_ui.activeModIdx;
    }

    if (g_ui.btnPrevCat) SetElemVisible(g_ui.btnPrevCat, modCount > 1);
    if (g_ui.btnNextCat) SetElemVisible(g_ui.btnNextCat, modCount > 1);

    // Compute balanced horizontal tab layout between x=52*s and x=713*s (width 661*s)
    float s = g_ui.uiScale;
    float availW = 661.0f * s;
    float gap = 4.0f * s;
    float maxTabW = (totalTabs <= 3) ? (210.0f * s) : (165.0f * s);
    float tabW = (availW - gap * (float)(totalTabs - 1)) / (float)totalTabs;
    if (tabW > maxTabW) tabW = maxTabW;
    float totalW = tabW * (float)totalTabs + gap * (float)(totalTabs - 1);
    float startX = 52.0f * s + (availW - totalW) * 0.5f;
    size_t maxLabelChars = (totalTabs <= 3) ? 20 : (totalTabs == 4 ? 16 : 14);

    g_ui.catTotalTabs = totalTabs;
    g_ui.catStartX = startX;
    g_ui.catTabW = tabW;
    g_ui.catGap = gap;
    g_ui.hoveredCatIdx = -1;

    for (int i = 0; i < kMaxCatTabs; ++i) {
        void* b = g_ui.catBtns[i];
        void* t = g_ui.catTexts[i];
        if (!b) continue;
        if (i >= totalTabs) {
            SetElemVisible(b, false);
            continue;
        }
        std::string lbl;
        if (g_ui.slotModIdx[i] < 0)
            lbl = "MODS (" + std::to_string(modCount) + ")";
        else
            lbl = TruncateLabel(g_ui.mods[(size_t)g_ui.slotModIdx[i]].name, maxLabelChars);

        float x = startX + (float)i * (tabW + gap);
        SetElemVisible(b, true);
        SetElemWidth(b, tabW);
        SetElemRelPos(b, Vec3{x, 0.0f, 0.0f});
        SetCtrlEnable(b, true);
        SetUIControlState(b, 2);

        if (t) {
            SetElemWidth(t, tabW);
            SetTextW(t, lbl);
        }
    }
    RefreshCatTabColors();
    if (g_ui.catUnderline) {
        SetElemVisible(g_ui.catUnderline, totalTabs > 0);
        float ux = startX + (float)g_ui.activeTabSlot * (tabW + gap);
        SetElemWidth(g_ui.catUnderline, tabW);
        SetElemRelPos(g_ui.catUnderline, Vec3{ux, 26.5f * s, 0.0f});
    }
}

static void SyncFooterToSelection() {
    if (!g_ui.panelOpen || g_ui.capturing) return;
    int sel = g_ui.listBox ? ListGetSelected(g_ui.listBox) : -1;
    RefreshButtonRowFocusColors(sel);
    if (sel >= 0 && sel < (int)g_ui.rows.size()) {
        const auto& rb = g_ui.rows[(size_t)sel];
        if (rb.isModDirRow && rb.modIndex >= 0 && rb.modIndex < (int)g_ui.mods.size()) {
            const auto& m = g_ui.mods[(size_t)rb.modIndex];
            std::string hdr = m.name;
            if (!m.version.empty()) hdr += "  V" + m.version;
            if (!m.author.empty()) hdr += "  -  BY " + m.author;
            std::string body = m.description.empty()
                ? (std::to_string(rb.childCount) + (rb.childCount == 1 ? " setting available." : " settings available."))
                : m.description;
            body += "  Click or press Enter to open this mod's settings.";
            SetFooterHint(hdr, body);
            return;
        }
        const auto& s = rb.setting;
        if (rb.isDropdownHeader) {
            std::string cntStr = std::to_string(rb.childCount) + (rb.childCount == 1 ? " SETTING" : " SETTINGS");
            std::string hdr = s.label + "  (" + cntStr + ")";
            std::string actionHint = rb.expanded
                ? "Click or press Enter / Left to collapse this section."
                : "Click or press Enter / Right to expand this section.";
            std::string desc = s.description.empty()
                ? (std::to_string(rb.childCount) + (rb.childCount == 1 ? " setting in this section. " : " settings in this section. ") + actionHint)
                : (s.description + "  " + actionHint);
            SetFooterHint(hdr, desc);
            return;
        }
        std::string desc = s.description;
        if (desc.empty() && !g_ui.mods.empty()) desc = g_ui.mods[(size_t)g_ui.activeModIdx].description;
        SetFooterHint(s.label, desc);
        return;
    }
    if (!g_ui.mods.empty()) {
        const auto& mod = g_ui.mods[(size_t)g_ui.activeModIdx];
        std::string hdr = mod.name;
        if (!mod.author.empty()) hdr += "  BY " + mod.author;
        SetFooterHint(hdr, mod.description.empty()
                               ? "Use arrows or mouse to adjust settings. Changes save automatically."
                               : mod.description);
    } else {
        SetFooterHint("NO MODS REGISTERED",
                      "Install a compatible mod or drop a .ini file into Dying Light\\DK_ModSettings\\ (see HOW_TO_ADD_YOUR_MOD.txt).");
    }
}

static bool GetOrInitSectionExpanded(const std::string& key, bool defaultExpanded) {
    auto it = g_ui.sectionExpanded.find(key);
    if (it != g_ui.sectionExpanded.end()) return it->second;
    g_ui.sectionExpanded[key] = defaultExpanded;
    return defaultExpanded;
}

static void RequestToggleSection(int rowIdx, int forceState = -1) {
    // forceState: -1 = toggle, 0 = collapse, 1 = expand
    if (rowIdx < 0 || rowIdx >= (int)g_ui.rows.size()) return;
    const auto& rb = g_ui.rows[(size_t)rowIdx];
    if (!rb.isDropdownHeader || rb.sectionKey.empty()) return;
    ULONGLONG now = GetTickCount64();
    if (now < g_ui.lastSectionToggleMs + 80) return;
    bool cur = rb.expanded;
    bool nxt = (forceState < 0) ? !cur : (forceState != 0);
    if (nxt == cur) return;
    g_ui.lastSectionToggleMs = now;
    FlushPendingSave();
    g_ui.sectionExpanded[rb.sectionKey] = nxt;
    g_ui.pendingRebuild = true;
    g_ui.pendingFocusSectionKey = rb.sectionKey;
    g_ui.pendingJustExpanded = nxt;
    Log("panel: section '%s' (%s) -> %s",
        rb.setting.label.c_str(), rb.sectionKey.c_str(), nxt ? "expanded" : "collapsed");
}

static void PopulateOptionsList(const std::string& focusSectionKey = {}, bool justExpanded = false) {
    if (!g_ui.listBox) return;
    CancelKeyCapture(false);
    g_ui.rows.clear();
    g_ui.lastSelectedRow = -1;
    g_ui.prevHighlightedRow = -1;

    ListClear(g_ui.listBox);
    ListConfigureOptions(g_ui.listBox);

    if (g_ui.mods.empty()) {
        void* row = ListAddDummy(g_ui.listBox, "ButtonDummy");
        if (row) {
            SetCtrlTextW(row, "NO MODS REGISTERED", 0);
            SetButtonRightText(row, "", false);
            SetCtrlEnable(row, false);
            SetCtrlCanFocus(row, false);
        }
        ListRelayout(g_ui.listBox);
        SyncFooterToSelection();
        return;
    }

    // ---- Mode A: Scrollable Mod Directory (used automatically via MODS (N) tab when 5+ mods installed) ----
    if (g_ui.showingModDir) {
        g_ui.rows.reserve(g_ui.mods.size());
        const std::string scaledBg = ScaleXuiXml(kHeaderBgXui, g_ui.uiScale);
        const std::string scaledAcc = ScaleXuiXml(kHeaderAccentXui, g_ui.uiScale);
        const std::string scaledArr = ScaleXuiXml(kModDirArrowXui, g_ui.uiScale);
        const std::string scaledTxt = ScaleXuiXml(kModDirTextXui, g_ui.uiScale);
        for (int i = 0; i < (int)g_ui.mods.size(); ++i) {
            const auto& m = g_ui.mods[(size_t)i];
            void* w = ListAddDummy(g_ui.listBox, "ButtonDummy");
            if (!w) continue;
            SetCtrlTextW(w, "", 0);
            CreateFromXui(w, scaledBg);
            CreateFromXui(w, scaledAcc);
            CreateFromXui(w, scaledArr);
            CreateFromXui(w, scaledTxt);
            void* bg = FindElem(w, "I_MsHdrBg", false);
            void* acc = FindElem(w, "I_MsHdrAccent", false);
            void* arr = FindElem(w, "I_MsHdrArrow", false);
            void* hdrTxt = FindElem(w, "T_MsHdr", false);
            if (hdrTxt) {
                SetTextW(hdrTxt, TruncateLabel(m.name, 30));
                SetTextColor(hdrTxt, 0.93f, 0.60f, 0.12f, 1.0f);
            }
            int cnt = CountModSettings(m);
            std::string badge = m.version.empty()
                ? (std::to_string(cnt) + (cnt == 1 ? " SETTING" : " SETTINGS"))
                : ("V" + TruncateLabel(m.version, 8) + "   (" + std::to_string(cnt) + ")");
            SetButtonRightText(w, badge, false, false);
            void* rv = FindElem(w, "T_MsRightVal", false);
            SetCtrlEnable(w, true);
            SetCtrlCanFocus(w, true);
            SetCtrlCanBeSelected(w, true);

            RowBinding rb;
            rb.widget = w;
            rb.setting.id = "mod_" + m.id;
            rb.setting.label = m.name;
            rb.listIndex = (int)g_ui.rows.size();
            rb.isModDirRow = true;
            rb.modIndex = i;
            rb.childCount = cnt;
            rb.visBg = bg;
            rb.visAccent = acc;
            rb.visArrow = arr;
            rb.visHdrText = hdrTxt;
            rb.visRightVal = rv;
            g_ui.rows.push_back(std::move(rb));
        }

        ListRelayout(g_ui.listBox);
        for (int i = 0; i < (int)g_ui.rows.size(); ++i) {
            const auto& rb = g_ui.rows[(size_t)i];
            SetCtrlEnable(rb.widget, true);
            SetUIControlState(rb.widget, 2);
            InvalidateControlTree(rb.widget);
            ApplyRowFocusVisuals(i, false);
        }
        InvalidateControlTree(g_ui.listBox);
        if (g_ui.menu) InvalidateControlTree(g_ui.menu);
        g_ui.suppressSliderUntil = GetTickCount64() + 260;

        int targetRow = std::clamp(g_ui.activeModIdx, 0, std::max(0, (int)g_ui.rows.size() - 1));
        if (!g_ui.rows.empty()) {
            ListSetSelected(g_ui.listBox, targetRow, true);
            ListScrollTo(g_ui.listBox, targetRow);
            InvalidateControlTree(g_ui.listBox);
            g_ui.lastSelectedRow = targetRow;
        }
        SyncFooterToSelection();
        Log("panel: populated mod directory -> %zu mod(s) ok", g_ui.rows.size());
        return;
    }

    // ---- Mode B: Selected Mod's Settings Page (100% isolated to the single active mod, with collapsible dropdowns) ----
    ResolveActiveModIndex();
    const auto& mod = g_ui.mods[(size_t)g_ui.activeModIdx];

    auto addDropdownHeaderRow = [&](const SettingEntry& hdr, const std::string& sectionKey, int childCount, bool expanded) {
        void* w = ListAddDummy(g_ui.listBox, "ButtonDummy");
        if (!w) return;
        SetCtrlTextW(w, "", 0);
        // Empty 0-child headers render cleanly as static amber section dividers (not empty clickable dropdowns)
        if (childCount <= 0) {
            CreateFromXui(w, ScaleXuiXml(kHeaderBgXui, g_ui.uiScale));
            CreateFromXui(w, ScaleXuiXml(kHeaderAccentXui, g_ui.uiScale));
            CreateFromXui(w, ScaleXuiXml(kHeaderTextXui, g_ui.uiScale));
            if (void* hdrTxt = FindElem(w, "T_MsHdr", false)) {
                SetTextW(hdrTxt, TruncateLabel(hdr.label, 32));
                SetTextColor(hdrTxt, 0.93f, 0.60f, 0.12f, 1.0f);
            }
            SetButtonRightText(w, "", false, false);
            SetCtrlCanFocus(w, false);
            SetCtrlCanBeSelected(w, false);

            RowBinding rb;
            rb.widget = w;
            rb.setting = hdr;
            rb.listIndex = (int)g_ui.rows.size();
            g_ui.rows.push_back(std::move(rb));
            return;
        }
        // Build native dropdown header visuals in back-to-front order (all non-control views so UIButton owns HitTest)
        CreateFromXui(w, ScaleXuiXml(kHeaderBgXui, g_ui.uiScale));
        CreateFromXui(w, ScaleXuiXml(kHeaderAccentXui, g_ui.uiScale));
        CreateFromXui(w, ScaleXuiXml(expanded ? kHeaderArrowExpandedXui : kHeaderArrowCollapsedXui, g_ui.uiScale));
        CreateFromXui(w, ScaleXuiXml(kHeaderTextXui, g_ui.uiScale));
        void* bg = FindElem(w, "I_MsHdrBg", false);
        void* acc = FindElem(w, "I_MsHdrAccent", false);
        void* arr = FindElem(w, "I_MsHdrArrow", false);
        void* hdrTxt = FindElem(w, "T_MsHdr", false);
        if (hdrTxt) {
            SetTextW(hdrTxt, TruncateLabel(hdr.label, 32));
            SetTextColor(hdrTxt, 0.93f, 0.60f, 0.12f, 1.0f);
        }
        std::string badge = std::to_string(childCount) + (childCount == 1 ? " SETTING  " : " SETTINGS  ") + (expanded ? "[ - ]" : "[ + ]");
        SetButtonRightText(w, badge, false, false);
        void* rv = FindElem(w, "T_MsRightVal", false);
        SetCtrlEnable(w, true);
        SetCtrlCanFocus(w, true);
        SetCtrlCanBeSelected(w, true);

        RowBinding rb;
        rb.widget = w;
        rb.setting = hdr;
        rb.listIndex = (int)g_ui.rows.size();
        rb.isDropdownHeader = true;
        rb.expanded = expanded;
        rb.childCount = childCount;
        rb.sectionKey = sectionKey;
        rb.visBg = bg;
        rb.visAccent = acc;
        rb.visArrow = arr;
        rb.visHdrText = hdrTxt;
        rb.visRightVal = rv;
        g_ui.rows.push_back(std::move(rb));
    };

    auto addItemRow = [&](const SettingEntry& item) {
        void* w = nullptr;
        void* cachedRv = nullptr;
        switch (item.type) {
            case DKMS_TYPE_HEADER: {
                addDropdownHeaderRow(item, mod.id + "|hdr:" + std::to_string(item.handle), 0, true);
                return;
            }
            case DKMS_TYPE_TOGGLE: {
                w = ListAddDummy(g_ui.listBox, "OptionTextDummy");
                if (!w) return;
                SetCtrlTextW(w, item.label, 0);
                OptAddOffOn(w);
                int cur = CallGetInt(item, item.defInt) ? 1 : 0;
                OptSelectInt(w, cur, false);
                break;
            }
            case DKMS_TYPE_CHOICE: {
                w = ListAddDummy(g_ui.listBox, "OptionTextDummy");
                if (!w) return;
                SetCtrlTextW(w, item.label, 0);
                for (int i = 0; i < (int)item.choices.size(); ++i)
                    OptAddChoice(w, item.choices[(size_t)i], i);
                int cur = std::clamp(CallGetInt(item, item.defInt), 0, std::max(0, (int)item.choices.size() - 1));
                OptSelectInt(w, cur, false);
                break;
            }
            case DKMS_TYPE_INT: {
                w = ListAddDummy(g_ui.listBox, "SliderDummy");
                if (!w) return;
                int steps = IntStepCount(item);
                int curStep = IntToStep(item, CallGetInt(item, item.defInt));
                SetCtrlTextW(w, SliderLabelText(item, curStep), 0);
                SliderSetup(w, 0, steps, curStep, false);
                break;
            }
            case DKMS_TYPE_FLOAT: {
                w = ListAddDummy(g_ui.listBox, "SliderDummy");
                if (!w) return;
                int steps = FloatStepCount(item);
                int curStep = FloatToStep(item, CallGetFloat(item, item.defFloat));
                SetCtrlTextW(w, SliderLabelText(item, curStep), 0);
                SliderSetup(w, 0, steps, curStep, false);
                break;
            }
            case DKMS_TYPE_KEYBIND: {
                w = ListAddDummy(g_ui.listBox, "ButtonDummy");
                if (!w) return;
                SetCtrlTextW(w, item.label, 0);
                int vk = CallGetInt(item, item.defInt);
                SetButtonRightText(w, "[ " + FormatVkName(vk) + " ]", false);
                cachedRv = FindElem(w, "T_MsRightVal", false);
                break;
            }
            case DKMS_TYPE_ACTION: {
                w = ListAddDummy(g_ui.listBox, "ButtonDummy");
                if (!w) return;
                SetCtrlTextW(w, item.label, 0);
                SetButtonRightText(w, "[ " + item.buttonText + " ]", true);
                cachedRv = FindElem(w, "T_MsRightVal", false);
                break;
            }
        }
        if (!w) return;
        RowBinding rb;
        rb.widget = w;
        rb.setting = item;
        rb.listIndex = (int)g_ui.rows.size();
        rb.visRightVal = cachedRv;
        g_ui.rows.push_back(std::move(rb));
    };

    // Emits a list of items, turning any mod-registered DKMS_TYPE_HEADER entries into collapsible dropdown sections
    auto emitItemsWithSubHeaders = [&](const std::vector<const SettingEntry*>& list) {
        int hdrCount = 0;
        for (const auto* p : list)
            if (p->type == DKMS_TYPE_HEADER) ++hdrCount;
        if (hdrCount == 0) {
            for (const auto* p : list) addItemRow(*p);
            return;
        }
        bool defaultSubExp = (hdrCount <= 1);
        for (size_t i = 0; i < list.size(); ++i) {
            if (list[i]->type != DKMS_TYPE_HEADER) {
                addItemRow(*list[i]);
                continue;
            }
            size_t j = i + 1;
            while (j < list.size() && list[j]->type != DKMS_TYPE_HEADER) ++j;
            int childCount = (int)(j - (i + 1));
            std::string skey = mod.id + "|hdr:" + std::to_string(list[i]->handle);
            bool exp = GetOrInitSectionExpanded(skey, defaultSubExp);
            addDropdownHeaderRow(*list[i], skey, childCount, exp);
            if (exp) {
                for (size_t k = i + 1; k < j; ++k) addItemRow(*list[k]);
            }
            i = j - 1;
        }
    };

    if (!mod.categories.empty()) {
        // Categorized mod: each category is a collapsible dropdown section (collapsed by default when 2+ categories).
        std::vector<size_t> activeCats;
        for (size_t ci = 0; ci < mod.categories.size(); ++ci) {
            for (const auto& it : mod.items) {
                if (it.cat == mod.categories[ci].handle) {
                    activeCats.push_back(ci);
                    break;
                }
            }
        }
        bool defaultCatExp = (activeCats.size() <= 1);
        for (size_t ci : activeCats) {
            const auto& cat = mod.categories[ci];
            std::vector<const SettingEntry*> catItems;
            int settingCount = 0;
            for (const auto& it : mod.items) {
                if (it.cat == cat.handle) {
                    catItems.push_back(&it);
                    if (it.type != DKMS_TYPE_HEADER) ++settingCount;
                }
            }
            std::string catKey = mod.id + "|cat:" + cat.id + "#" + std::to_string(cat.handle);
            bool exp = GetOrInitSectionExpanded(catKey, defaultCatExp);

            SettingEntry hdr;
            hdr.type = DKMS_TYPE_HEADER;
            hdr.cat = cat.handle;
            hdr.id = "cat_" + cat.id;
            hdr.label = cat.label;
            addDropdownHeaderRow(hdr, catKey, settingCount, exp);

            if (exp) emitItemsWithSubHeaders(catItems);
        }
        // Any uncategorized items
        std::vector<const SettingEntry*> uncatItems;
        for (const auto& it : mod.items)
            if (it.cat == 0) uncatItems.push_back(&it);
        if (!uncatItems.empty()) emitItemsWithSubHeaders(uncatItems);
    } else {
        std::vector<const SettingEntry*> allItems;
        allItems.reserve(mod.items.size());
        for (const auto& it : mod.items) allItems.push_back(&it);
        emitItemsWithSubHeaders(allItems);
    }

    ListRelayout(g_ui.listBox);
    // Prime every dynamically added ButtonDummy row (dropdown headers, keybinds, actions) to EUIElementState::Normal
    // and invalidate cached control trees so first-click mouse HitTest & TriggerPress work reliably.
    for (int i = 0; i < (int)g_ui.rows.size(); ++i) {
        const auto& rb = g_ui.rows[(size_t)i];
        if (!rb.widget) continue;
        if (rb.isDropdownHeader || rb.setting.type == DKMS_TYPE_KEYBIND || rb.setting.type == DKMS_TYPE_ACTION) {
            SetCtrlEnable(rb.widget, true);
            SetUIControlState(rb.widget, 2);
            InvalidateControlTree(rb.widget);
            ApplyRowFocusVisuals(i, false);
        }
    }
    InvalidateControlTree(g_ui.listBox);
    if (g_ui.menu) InvalidateControlTree(g_ui.menu);
    g_ui.suppressSliderUntil = GetTickCount64() + 260;

    // Restore selection to the toggled dropdown header (or focus first interactive row)
    int targetRow = -1;
    if (!focusSectionKey.empty()) {
        for (int i = 0; i < (int)g_ui.rows.size(); ++i) {
            if (g_ui.rows[(size_t)i].isDropdownHeader && g_ui.rows[(size_t)i].sectionKey == focusSectionKey) {
                targetRow = i;
                break;
            }
        }
    }
    if (targetRow < 0) {
        for (int i = 0; i < (int)g_ui.rows.size(); ++i) {
            if (g_ui.rows[(size_t)i].isDropdownHeader || g_ui.rows[(size_t)i].setting.type != DKMS_TYPE_HEADER) {
                targetRow = i;
                break;
            }
        }
    }

    if (targetRow >= 0) {
        ListSetSelected(g_ui.listBox, targetRow, true);
        if (justExpanded && targetRow + 1 < (int)g_ui.rows.size()) {
            int peek = std::min((int)g_ui.rows.size() - 1, targetRow + std::min(g_ui.rows[(size_t)targetRow].childCount, 6));
            ListScrollTo(g_ui.listBox, peek);
        }
        ListScrollTo(g_ui.listBox, targetRow);
        InvalidateControlTree(g_ui.listBox);
        g_ui.lastSelectedRow = targetRow;
    }
    SyncFooterToSelection();
    Log("panel: populated mod '%s' (%d/%zu) -> %zu row(s) ok",
        mod.name.c_str(), g_ui.activeModIdx + 1, g_ui.mods.size(), g_ui.rows.size());
}

static void RefreshWidgetValuesInPlace() {
    if (!g_ui.panelOpen) return;
    g_ui.suppressSliderUntil = GetTickCount64() + 220;
    for (auto& rb : g_ui.rows) {
        if (!rb.widget) continue;
        const auto& s = rb.setting;
        switch (s.type) {
            case DKMS_TYPE_TOGGLE: {
                int v = CallGetInt(s, s.defInt) ? 1 : 0;
                OptSelectInt(rb.widget, v, false);
                break;
            }
            case DKMS_TYPE_CHOICE: {
                int v = std::clamp(CallGetInt(s, s.defInt), 0, std::max(0, (int)s.choices.size() - 1));
                OptSelectInt(rb.widget, v, false);
                break;
            }
            case DKMS_TYPE_INT: {
                int steps = IntStepCount(s);
                int curStep = IntToStep(s, CallGetInt(s, s.defInt));
                SetCtrlTextW(rb.widget, SliderLabelText(s, curStep), 0);
                SliderSetup(rb.widget, 0, steps, curStep, false);
                break;
            }
            case DKMS_TYPE_FLOAT: {
                int steps = FloatStepCount(s);
                int curStep = FloatToStep(s, CallGetFloat(s, s.defFloat));
                SetCtrlTextW(rb.widget, SliderLabelText(s, curStep), 0);
                SliderSetup(rb.widget, 0, steps, curStep, false);
                break;
            }
            case DKMS_TYPE_KEYBIND: {
                int vk = CallGetInt(s, s.defInt);
                SetButtonRightText(rb.widget, "[ " + FormatVkName(vk) + " ]", false);
                break;
            }
            default: break;
        }
    }
    g_ui.prevHighlightedRow = -1;
    SyncFooterToSelection();
}

static void SetPlayersOverlayHidden(void* menu, bool hide);

static bool IsCachedMenuStale(void* menu) {
    if (!menu) return true;
    if (g_ui.menu != menu) return true;
    if (g_ui.btnOptions && FindElem(menu, "B_Options") != g_ui.btnOptions) return true;
    if (g_ui.panel && FindElem(menu, "G_ModSettings", false) != g_ui.panel) return true;
    return false;
}

// Clears all cached UI element pointers, increments lifetimeGen, clears published open/pause atomics,
// and detaches any pending save BEFORE invoking external callbacks (safe for HookOnDestroy & ABA resets).
static PendingSaveSnap ResetUiElementsDetached(void* newMenu) {
    PendingSaveSnap snap = TakePendingSave();
    ++g_ui.lifetimeGen;
    g_ui.menu = newMenu;
    g_ui.panelOpen.store(false, std::memory_order_release);
    if (!newMenu) g_ui.pauseVisible.store(false, std::memory_order_release);
    g_ui.panelBuilt = false;
    g_ui.capturing = false;
    g_ui.captureRowIdx = -1;
    g_ui.lastSelectedRow = -1;
    g_ui.menuGroup = nullptr;
    g_ui.btnOptions = nullptr;
    g_ui.btnResume = nullptr;
    g_ui.btnModSettings = nullptr;
    g_ui.panel = nullptr;
    g_ui.listBox = nullptr;
    g_ui.txtModTitle = nullptr;
    g_ui.btnPrevMod = nullptr;
    g_ui.btnNextMod = nullptr;
    g_ui.btnPrevCat = nullptr;
    g_ui.btnNextCat = nullptr;
    for (int i = 0; i < kMaxCatTabs; ++i) {
        g_ui.catBtns[i] = nullptr;
        g_ui.catTexts[i] = nullptr;
    }
    g_ui.catUnderline = nullptr;
    g_ui.txtHintHeader = nullptr;
    g_ui.txtHintBody = nullptr;
    g_ui.txtStatus = nullptr;
    g_ui.btnDefault = nullptr;
    g_ui.btnBack = nullptr;
    g_ui.playersOverlayElem = nullptr;
    g_ui.hidPlayersOverlay = false;
    g_ui.builtMenuW = 0.0f;
    g_ui.builtMenuH = 0.0f;
    g_ui.pendingBtnRebuild = false;
    g_ui.pendingRebuild = false;
    g_ui.pendingFocusSectionKey.clear();
    g_ui.pendingJustExpanded = false;
    g_ui.pendingOpenModIdx = -1;
    g_ui.prevHighlightedRow = -1;
    g_ui.hoveredCatIdx = -1;
    g_ui.catTotalTabs = 0;
    g_ui.rows.clear();
    return snap;
}

static void ResetUiElements(void* newMenu) {
    PendingSaveSnap snap = ResetUiElementsDetached(newMenu);
    FlushDetachedSave(snap);
}

// Unlinks ALL inbound navigation pointers (both visible AND hidden siblings in stack) and bypasses
// navBefore <-> navAfter cleanly BEFORE deleting B_ModSettings, preventing dangling raw nav pointers ([impl+0x2F0]).
static void UnlinkAndDeletePauseButton() {
    void* btn = g_ui.btnModSettings;
    if (!btn) return;

    void* stack = GetParentElem(btn);
    if (!stack && g_ui.btnOptions) stack = GetParentElem(g_ui.btnOptions);
    if (stack) {
        void* btnImpl = nullptr;
        SafeRead((uint8_t*)btn + 0x18, &btnImpl, 8);

        std::vector<void*> allChildren;
        std::vector<void*> vis;
        int n = GetChildCount(stack);
        if (n > 0) allChildren.reserve((size_t)n);
        for (int i = n - 1; i >= 0; --i) {
            void* ch = GetChildAt(stack, i);
            if (!ch) continue;
            allChildren.push_back(ch);
            if (IsElemVisible(ch)) vis.push_back(ch);
        }

        static constexpr NavDir kDirs[4] = {NAV_UP, NAV_DOWN, NAV_TAB_BACK, NAV_TAB_FWD};
        if (btnImpl) {
            for (void* ch : allChildren) {
                if (ch == btn) continue;
                void* chImpl = nullptr;
                void** navArr = nullptr;
                if (!SafeRead((uint8_t*)ch + 0x18, &chImpl, 8) || !chImpl) continue;
                if (!SafeRead((uint8_t*)chImpl + 0x2F0, &navArr, 8) || !navArr) continue;
                for (NavDir dir : kDirs) {
                    void* targetImpl = nullptr;
                    if (SafeRead(navArr + (int)dir, &targetImpl, 8) && targetImpl == btnImpl) {
                        SetCtrlNav(ch, nullptr, dir);
                    }
                }
            }
        }
        for (NavDir dir : kDirs) {
            SetCtrlNav(btn, nullptr, dir);
        }

        int msIdx = -1;
        for (int i = 0; i < (int)vis.size(); ++i) {
            if (vis[(size_t)i] == btn) { msIdx = i; break; }
        }
        if (msIdx >= 0 && vis.size() >= 3) {
            void* navBefore = vis[(size_t)((msIdx - 1 + (int)vis.size()) % (int)vis.size())];
            void* navAfter  = vis[(size_t)((msIdx + 1) % (int)vis.size())];
            if (navBefore && navAfter && navBefore != btn && navAfter != btn) {
                SetCtrlNav(navBefore, navAfter, NAV_DOWN);
                SetCtrlNav(navBefore, navAfter, NAV_TAB_FWD);
                SetCtrlNav(navAfter, navBefore, NAV_UP);
                SetCtrlNav(navAfter, navBefore, NAV_TAB_BACK);
            }
        } else if (msIdx >= 0 && vis.size() == 2) {
            void* other = vis[(size_t)(1 - msIdx)];
            if (other && other != btn) {
                for (NavDir dir : kDirs) SetCtrlNav(other, nullptr, dir);
            }
        }

        if (g_ui.menu && GetCtrlFocusElem(g_ui.menu) == btn) {
            void* fallback = (g_ui.btnOptions && g_ui.btnOptions != btn) ? g_ui.btnOptions : g_ui.btnResume;
            if (fallback) {
                SetCtrlFocusElem(g_ui.menu, fallback);
                SetCtrlFocus(fallback, true);
            }
        }
    }

    g_ui.btnModSettings = nullptr;
    DeleteElemRecursive(btn);
    if (stack) InvalidateControlTree(stack);
    if (g_ui.menu) InvalidateControlTree(g_ui.menu);
}

static void EnsureMenuElements(void* menu, bool allowDeleteBtn = true) {
    if (!menu || !g_xui.ready || !g_xui.gamedllReady) return;

    // Detect recreated MenuInGameDI screen across level reloads (including LFH ABA address reuse)
    bool recreated = IsCachedMenuStale(menu);

    // Detect live in-game display resolution changes (e.g., Alt+Enter or 1080p <-> 1440p <-> 4K) and rebuild scaled elements
    float menuW = GetElemWidth(menu);
    float menuH = GetElemHeight(menu);
    float btnScale = (menuH > 100.0f) ? (menuH / 720.0f) : 1.0f;
    float panelScale = (menuH > 100.0f && menuW > 100.0f) ? std::min(menuH / 720.0f, menuW / 1280.0f) : btnScale;
    bool resChanged = (!recreated && g_ui.builtMenuH > 100.0f &&
                       (fabsf(menuH - g_ui.builtMenuH) > 2.0f || fabsf(menuW - g_ui.builtMenuW) > 2.0f));
    if (resChanged) {
        Log("ui: resolution changed %.0fx%.0f -> %.0fx%.0f (btnScale=%.2f panelScale=%.2f), rebuilding native XUI",
            (double)g_ui.builtMenuW, (double)g_ui.builtMenuH, (double)menuW, (double)menuH,
            (double)btnScale, (double)panelScale);
        if (allowDeleteBtn) {
            SetPlayersOverlayHidden(menu, false);
            UnlinkAndDeletePauseButton();
            if (g_ui.panel) {
                void* pnl = g_ui.panel;
                g_ui.panel = nullptr;
                DeleteElemRecursive(pnl);
                InvalidateControlTree(menu);
            }
            recreated = true;
        } else {
            // Never synchronously delete btnModSettings while it may be active on UIButton::TriggerPress call stack!
            // Rebuild only the panel now, and defer btnModSettings recreation safely to HookOnUpdate.
            if (g_ui.panel) {
                void* pnl = g_ui.panel;
                g_ui.panel = nullptr;
                DeleteElemRecursive(pnl);
                InvalidateControlTree(menu);
            }
            g_ui.panelBuilt = false;
            g_ui.listBox = nullptr;
            g_ui.txtModTitle = nullptr;
            g_ui.btnPrevMod = nullptr;
            g_ui.btnNextMod = nullptr;
            g_ui.btnPrevCat = nullptr;
            g_ui.btnNextCat = nullptr;
            for (int i = 0; i < kMaxCatTabs; ++i) {
                g_ui.catBtns[i] = nullptr;
                g_ui.catTexts[i] = nullptr;
            }
            g_ui.catUnderline = nullptr;
            g_ui.txtHintHeader = nullptr;
            g_ui.txtHintBody = nullptr;
            g_ui.txtStatus = nullptr;
            g_ui.btnDefault = nullptr;
            g_ui.btnBack = nullptr;
            g_ui.rows.clear();
            g_ui.pendingBtnRebuild = true;
        }
    } else if (!recreated && allowDeleteBtn && g_ui.pendingBtnRebuild) {
        UnlinkAndDeletePauseButton();
        g_ui.pendingBtnRebuild = false;
    }
    if (recreated) ResetUiElements(menu);

    g_ui.uiScale = panelScale;
    g_ui.btnScale = btnScale;
    g_ui.builtMenuW = menuW;
    g_ui.builtMenuH = menuH;

    if (!g_ui.menuGroup)  g_ui.menuGroup  = FindElem(menu, "G_MenuGroup");
    if (!g_ui.btnOptions) g_ui.btnOptions = FindElem(menu, "B_Options");
    if (!g_ui.btnResume)  g_ui.btnResume  = FindElem(menu, "B_Resume");

    // 1. Inject native "MOD SETTINGS" pause button inside B_Options's stack via CreateFromXui
    //    scaled to btnScale so Height, focus_bg, and AutoAdjustWidth match vanilla buttons.
    if (!g_ui.btnModSettings && g_ui.btnOptions) {
        void* stack = GetParentElem(g_ui.btnOptions);
        if (stack) {
            void* existing = FindElem(stack, "B_ModSettings", false);
            if (!existing) {
                CreateFromXui(stack, ScaleXuiXml(kModSettingsBtnXui, btnScale));
                existing = FindElem(stack, "B_ModSettings", false);
            }
            if (!existing) {
                existing = CloneElem(g_ui.btnOptions, stack);
                if (existing) SetElemId(existing, "B_ModSettings");
            }
            g_ui.btnModSettings = existing;
            if (g_ui.btnModSettings) {
                SetCtrlTextW(g_ui.btnModSettings, "MOD SETTINGS", 0);
                // Place B_ModSettings directly before B_Options in UIStackPanel's children vector
                // (UIStackPanel renders children in reverse index order, so right before B_Options
                // puts MOD SETTINGS natively below OPTIONS and above QUIT with zero position fighting).
                bool ordered = MoveChildBefore(stack, g_ui.btnModSettings, g_ui.btnOptions);
                SetElemVisible(g_ui.btnModSettings, true);
                SetCtrlEnable(g_ui.btnModSettings, true);
                Log("pause menu: injected native B_ModSettings %p beside B_Options %p (scale=%.2f ordered=%d) ok",
                    g_ui.btnModSettings, g_ui.btnOptions, (double)btnScale, (int)ordered);
            } else {
                Log("FAIL pause menu: CreateFromXui/CloneElem(B_Options) returned null");
            }
        }
    }

    // 2. Build native Mod Settings XUI panel once per MenuInGameDI instance (scaled to fit all aspect ratios cleanly)
    if (!g_ui.panelBuilt) {
        void* existingPanel = FindElem(menu, "G_ModSettings", false);
        if (!existingPanel) {
            auto created = CreateFromXui(menu, ScaleXuiXml(kModSettingsPanelXui, panelScale));
            Log("panel: CreateFromXui created %zu root element(s) at %.0fx%.0f (scale=%.2f)",
                created.size(), (double)menuW, (double)menuH, (double)panelScale);
            existingPanel = FindElem(menu, "G_ModSettings", false);
        }
        if (existingPanel) {
            g_ui.panel         = existingPanel;
            // Center horizontally & fit vertically on 4:3, 5:4, 16:10, 16:9, and ultrawide 21:9/32:9 monitors
            float px = std::max(0.0f, (menuW - 765.0f * panelScale) * 0.5f);
            float py = std::max(0.0f, (menuH - 720.0f * panelScale) * 0.5f) + 102.0f * panelScale;
            if (py + 592.0f * panelScale > menuH) py = std::max(0.0f, (menuH - 592.0f * panelScale) * 0.5f);
            g_ui.panelX = px;
            g_ui.panelY = py;
            SetElemRelPos(g_ui.panel, Vec3{px, py, 0.0f});
            g_ui.listBox       = FindElem(existingPanel, "MsOptionsList");
            g_ui.txtModTitle   = FindElem(existingPanel, "T_MsModTitle");
            g_ui.btnPrevMod    = FindElem(existingPanel, "B_MsPrevMod");
            g_ui.btnNextMod    = FindElem(existingPanel, "B_MsNextMod");
            g_ui.btnPrevCat    = FindElem(existingPanel, "B_MsPrevCat");
            g_ui.btnNextCat    = FindElem(existingPanel, "B_MsNextCat");
            g_ui.catUnderline  = FindElem(existingPanel, "I_MsCatUnderline");
            g_ui.txtHintHeader = FindElem(existingPanel, "T_MsHintHeader");
            g_ui.txtHintBody   = FindElem(existingPanel, "T_MsHintBody");
            g_ui.txtStatus     = FindElem(existingPanel, "T_MsStatus");
            g_ui.btnDefault    = FindElem(existingPanel, "B_MsDefault");
            g_ui.btnBack       = FindElem(existingPanel, "B_MsBack");
            for (int i = 0; i < kMaxCatTabs; ++i) {
                char id[16];
                snprintf(id, sizeof(id), "B_MsCat%d", i);
                g_ui.catBtns[i] = FindElem(existingPanel, id);
                snprintf(id, sizeof(id), "T_MsCat%d", i);
                g_ui.catTexts[i] = FindElem(existingPanel, id);
            }
            // Fit ListBoxOptionsV internal elements cleanly inside the 380*panelScale MsOptionsList box
            // (Y=76..456 -> zero overlap with MsCatBar Y=46..76 above or ms_hint_sep Y=456 below)
            if (g_ui.listBox) {
                if (void* ig = FindElem(g_ui.listBox, "ItemGroup", true)) {
                    SetElemRelPos(ig, Vec3{0.0f, 22.0f * panelScale, 0.0f});
                    SetElemHeight(ig, 330.0f * panelScale);
                }
                if (void* bar = FindElem(g_ui.listBox, "bar", true)) {
                    SetElemRelPos(bar, Vec3{0.0f, 26.0f * panelScale, 0.0f});
                    SetElemHeight(bar, 322.0f * panelScale);
                }
                if (void* prevArr = FindElem(g_ui.listBox, "B_PrevArrow", true)) {
                    Vec3 p{};
                    if (GetElemRelPos(prevArr, p)) SetElemRelPos(prevArr, Vec3{p.x, 20.0f * panelScale, p.z});
                }
                if (void* nextArr = FindElem(g_ui.listBox, "B_NextArrow", true)) {
                    Vec3 p{};
                    if (GetElemRelPos(nextArr, p)) SetElemRelPos(nextArr, Vec3{p.x, 355.0f * panelScale, p.z});
                }
            }
            InitPanelButtons();
            SetElemVisible(g_ui.panel, false);
            g_ui.panelBuilt = (g_ui.listBox != nullptr);
            Log("panel: built %s (panel=%p list=%p title=%p default=%p back=%p)",
                g_ui.panelBuilt ? "ok" : "FAIL missing MsOptionsList",
                g_ui.panel, g_ui.listBox, g_ui.txtModTitle, g_ui.btnDefault, g_ui.btnBack);
        } else {
            Log("FAIL panel: G_ModSettings not found after CreateFromXui");
        }
    }
}

static void LayoutPauseButton(void* menu) {
    if (!menu || !g_ui.btnOptions || !g_ui.btnModSettings) return;
    void* stack = GetParentElem(g_ui.btnOptions);
    if (!stack) return;

    // Keep B_ModSettings directly before B_Options in UIStackPanel's children vector so
    // UIStackPanel::LayoutChildren itself owns 100% of vertical positioning (zero hover glitches).
    MoveChildBefore(stack, g_ui.btnModSettings, g_ui.btnOptions);
    SetCtrlEnable(g_ui.btnModSettings, true);

    // Trigger UIStackPanel's native layout pass when visibility or stacking is out of sync
    // (e.g., right after MenuInGameDI::OnShow's manual vanilla button loop).
    Vec3 optP{}, msP{};
    float optH = GetElemHeight(g_ui.btnOptions);
    float dy = (optH > 10.0f) ? optH : (54.0f * g_ui.btnScale);
    bool wasVis = IsElemVisible(g_ui.btnModSettings);
    bool needRelayout = !wasVis;
    if (!needRelayout && GetElemRelPos(g_ui.btnOptions, optP) && GetElemRelPos(g_ui.btnModSettings, msP)) {
        if (fabsf((msP.y - optP.y) - dy) > 2.0f) needRelayout = true;
    }
    if (needRelayout) {
        if (wasVis) SetElemVisible(g_ui.btnModSettings, false);
        SetElemVisible(g_ui.btnModSettings, true);
    }

    // Collect visible children in UIStackPanel display order (reverse child index: top -> bottom)
    // and wire Up / Down / Tab keyboard & controller navigation cleanly.
    std::vector<void*> vis;
    int n = GetChildCount(stack);
    for (int i = n - 1; i >= 0; --i) {
        void* ch = GetChildAt(stack, i);
        if (ch && IsElemVisible(ch)) vis.push_back(ch);
    }
    if (vis.size() < 2) return;

    int msIdx = -1;
    for (int i = 0; i < (int)vis.size(); ++i)
        if (vis[(size_t)i] == g_ui.btnModSettings) { msIdx = i; break; }
    if (msIdx < 0) return;

    void* navBefore = vis[(size_t)((msIdx - 1 + (int)vis.size()) % (int)vis.size())];
    void* navAfter  = vis[(size_t)((msIdx + 1) % (int)vis.size())];
    SetCtrlNav(navBefore, g_ui.btnModSettings, NAV_DOWN);
    SetCtrlNav(navBefore, g_ui.btnModSettings, NAV_TAB_FWD);
    SetCtrlNav(g_ui.btnModSettings, navBefore, NAV_UP);
    SetCtrlNav(g_ui.btnModSettings, navBefore, NAV_TAB_BACK);
    SetCtrlNav(g_ui.btnModSettings, navAfter, NAV_DOWN);
    SetCtrlNav(g_ui.btnModSettings, navAfter, NAV_TAB_FWD);
    SetCtrlNav(navAfter, g_ui.btnModSettings, NAV_UP);
    SetCtrlNav(navAfter, g_ui.btnModSettings, NAV_TAB_BACK);
}

static void SetPlayersOverlayHidden(void* menu, bool hide) {
    if (hide) {
        if (!menu) return;
        void* ov = g_ui.playersOverlayElem;
        if (!ov) ov = FindUIScreenByName(menu, "MenuPlayersOverlay.xui");
        if (!ov) ov = FindUIScreenByName(menu, "menuplayersoverlay.xui");
        if (ov) {
            g_ui.playersOverlayElem = ov;
            if (!g_ui.hidPlayersOverlay && IsElemVisible(ov)) {
                SetElemVisible(ov, false);
                g_ui.hidPlayersOverlay = true;
                Log("panel: hid MenuPlayersOverlay %p ok", ov);
            } else if (g_ui.hidPlayersOverlay && IsElemVisible(ov)) {
                SetElemVisible(ov, false);
            }
        }
    } else {
        if (g_ui.hidPlayersOverlay && g_ui.playersOverlayElem) {
            SetElemVisible(g_ui.playersOverlayElem, true);
            Log("panel: restored MenuPlayersOverlay %p ok", g_ui.playersOverlayElem);
        }
        g_ui.hidPlayersOverlay = false;
        g_ui.playersOverlayElem = nullptr;
    }
}

static void OpenPanel(void* menu) {
    if (!menu) return;
    // Never delete btnModSettings synchronously here (OpenPanel is called from HookOnButtonPress while btnModSettings is on stack)
    EnsureMenuElements(menu, false);
    if (!g_ui.panelBuilt || !g_ui.panel) {
        Log("FAIL panel: cannot open (not built)");
        return;
    }

    // Flush any queued debounced save before hot-reloading DK_ModSettings\*.ini & PAK MODS state
    FlushPendingSave();
    IniModsReload();
    PakLoaderEnsureMountedAndRegisterUi();
    g_ui.mods = RegistrySnapshot();
    SortModsAlphabetical(g_ui.mods);
    ResolveActiveModIndex();
    g_ui.seenRegGen = RegistryGeneration();
    g_ui.seenRefGen = RegistryRefreshGeneration();
    g_ui.panelOpen = true;
    SyncHotkeyStates();
    g_ui.pendingRebuild = false;
    g_ui.pendingFocusSectionKey.clear();
    g_ui.pendingJustExpanded = false;
    g_ui.pendingOpenModIdx = -1;
    SetStatusToast("");

    if (!g_ui.mods.empty() && !g_ui.showingModDir) {
        DKMS_VoidFn onOpen = g_ui.mods[(size_t)g_ui.activeModIdx].onPanelOpen;
        void* ud = g_ui.mods[(size_t)g_ui.activeModIdx].userData;
        CallVoid(onOpen, ud);
    }

    if (g_ui.menuGroup) SetElemVisible(g_ui.menuGroup, false);
    SetPlayersOverlayHidden(menu, true);
    SetElemVisible(g_ui.panel, true);
    InitPanelButtons();

    UpdateHeaderAndTabs();
    PopulateOptionsList();

    if (g_ui.listBox) {
        SetCtrlFocusElem(menu, g_ui.listBox);
        SetCtrlFocus(g_ui.listBox, true);
    }
    Log("panel: opened ok (%zu registered mod(s))", g_ui.mods.size());
}

static void ClosePanel(void* menu) {
    if (!g_ui.panelOpen) return;
    CancelKeyCapture(false);
    FlushPendingSave();
    g_ui.pendingRebuild = false;
    g_ui.pendingFocusSectionKey.clear();
    g_ui.pendingJustExpanded = false;
    g_ui.pendingOpenModIdx = -1;
    g_ui.panelOpen = false;
    if (g_ui.panel) SetElemVisible(g_ui.panel, false);
    if (g_ui.menuGroup) SetElemVisible(g_ui.menuGroup, true);
    SetPlayersOverlayHidden(menu, false);
    if (menu) LayoutPauseButton(menu);
    if (menu && g_ui.btnModSettings) {
        SetCtrlFocusElem(menu, g_ui.btnModSettings);
        SetCtrlFocus(g_ui.btnModSettings, true);
    }
    Log("panel: closed -> returned to Pause Menu ok");
}

static void SwitchMod(int newIdx) {
    if (g_ui.mods.empty()) return;
    FlushPendingSave();
    g_ui.pendingRebuild = false;
    g_ui.pendingFocusSectionKey.clear();
    g_ui.pendingJustExpanded = false;
    g_ui.pendingOpenModIdx = -1;
    g_ui.showingModDir = false;
    g_ui.lastModSwitchMs = GetTickCount64();
    g_ui.lastCatSwitchMs = g_ui.lastModSwitchMs;
    int n = (int)g_ui.mods.size();
    g_ui.activeModIdx = ((newIdx % n) + n) % n;
    g_ui.activeModId = g_ui.mods[(size_t)g_ui.activeModIdx].id;
    DKMS_VoidFn onOpen = g_ui.mods[(size_t)g_ui.activeModIdx].onPanelOpen;
    void* ud = g_ui.mods[(size_t)g_ui.activeModIdx].userData;
    CallVoid(onOpen, ud);
    UpdateHeaderAndTabs();
    PopulateOptionsList();
    if (g_ui.menu && g_ui.listBox) {
        SetCtrlFocusElem(g_ui.menu, g_ui.listBox);
        SetCtrlFocus(g_ui.listBox, true);
    }
}

static void OpenModDirectory() {
    if (g_ui.mods.size() <= (size_t)kModTabWindowSize) return;
    FlushPendingSave();
    g_ui.pendingRebuild = false;
    g_ui.pendingFocusSectionKey.clear();
    g_ui.pendingJustExpanded = false;
    g_ui.pendingOpenModIdx = -1;
    g_ui.showingModDir = true;
    g_ui.lastCatSwitchMs = GetTickCount64();
    UpdateHeaderAndTabs();
    PopulateOptionsList();
    if (g_ui.menu && g_ui.listBox) {
        SetCtrlFocusElem(g_ui.menu, g_ui.listBox);
        SetCtrlFocus(g_ui.listBox, true);
    }
}

static void PageJumpList(int delta) {
    if (!g_ui.panelOpen || !g_ui.listBox || g_ui.rows.empty()) return;
    int cur = ListGetSelected(g_ui.listBox);
    if (cur < 0) cur = 0;
    int n = (int)g_ui.rows.size();
    int nxt = std::clamp(cur + delta, 0, n - 1);
    auto isInteractive = [&](int i) {
        const auto& r = g_ui.rows[(size_t)i];
        return r.isDropdownHeader || r.isModDirRow || r.setting.type != DKMS_TYPE_HEADER;
    };
    if (!isInteractive(nxt)) {
        int dir = (delta >= 0) ? 1 : -1;
        int probe = nxt;
        while (probe >= 0 && probe < n && !isInteractive(probe)) probe += dir;
        if (probe < 0 || probe >= n) {
            probe = nxt;
            while (probe >= 0 && probe < n && !isInteractive(probe)) probe -= dir;
        }
        if (probe >= 0 && probe < n && isInteractive(probe)) nxt = probe;
        else return;
    }
    if (nxt == cur) return;
    ListSetSelected(g_ui.listBox, nxt, true);
    ListScrollTo(g_ui.listBox, nxt);
    InvalidateControlTree(g_ui.listBox);
    g_ui.lastSelectedRow = nxt;
    SyncFooterToSelection();
}

static void TriggerResetDefaults() {
    if (g_ui.mods.empty() || g_ui.showingModDir) return;
    ULONGLONG now = GetTickCount64();
    if (now < g_ui.lastResetMs + 250) return;
    g_ui.lastResetMs = now;
    FlushPendingSave();
    ResolveActiveModIndex();
    ModEntry modCopy = g_ui.mods[(size_t)g_ui.activeModIdx];
    ResetModToDefaults(modCopy, 0);
    RefreshWidgetValuesInPlace();
    SetStatusToast("DEFAULTS RESTORED", 2200);
    Log("panel: reset defaults for mod '%s' ok", modCopy.name.c_str());
}

static int FindRowByWidget(void* w) {
    for (int i = 0; i < (int)g_ui.rows.size(); ++i)
        if (g_ui.rows[(size_t)i].widget == w) return i;
    return -1;
}

// ---- MenuInGameDI Vtable Hooks ----

static void* __fastcall HookOnDestroy(void* menu, unsigned int flags) {
    if (s_hooksActive.load(std::memory_order_acquire)) {
        // Unconditionally increment lifetimeGen on any MenuInGameDI destruction so first-show destruction
        // (while g_ui.menu is still nullptr) cannot escape HookOnShow's post-s_origShow revalidation.
        ++g_ui.lifetimeGen;
        if (menu && (menu == g_ui.menu || menu == s_showingMenu)) {
            PendingSaveSnap snap = ResetUiElementsDetached(nullptr);
            uint64_t gen = g_ui.lifetimeGen;
            Log("ui: MenuInGameDI %p destroyed (flags=0x%X, gen=%llu) -> cleared cached pointers",
                menu, flags, (unsigned long long)gen);
            FlushDetachedSave(snap);
        }
    }
    return s_origDestroy(menu, flags);
}

static void __fastcall HookOnShow(void* menu, void* arg) {
    if (!s_hooksActive.load(std::memory_order_acquire)) {
        s_origShow(menu, arg);
        return;
    }
    // Check LFH ABA reuse / stale cached MenuInGameDI pointers BEFORE calling s_origShow
    if (g_ui.menu && IsCachedMenuStale(menu)) {
        ResetUiElements(nullptr);
    }
    uint64_t genBefore = g_ui.lifetimeGen;
    {
        ScopedCounter showGuard(s_inOrigShow);
        ScopedShowTarget showTarget(s_showingMenu, menu);
        s_origShow(menu, arg);
    }
    // Revalidate lifetimeGen after s_origShow returns in case menu was destroyed/reset during show
    if (!menu || g_ui.lifetimeGen != genBefore) return;

    g_ui.pauseVisible.store(true, std::memory_order_release);
    EnsureMenuElements(menu);
    // Always ensure Pause Menu starts in its clean default state (prevents softlock after external hide)
    if (g_ui.panelOpen.load(std::memory_order_acquire)) {
        CancelKeyCapture(false);
        FlushPendingSave();
        g_ui.pendingRebuild = false;
        g_ui.pendingFocusSectionKey.clear();
        g_ui.pendingJustExpanded = false;
        g_ui.pendingOpenModIdx = -1;
        g_ui.panelOpen.store(false, std::memory_order_release);
    }
    if (g_ui.panel) SetElemVisible(g_ui.panel, false);
    if (g_ui.menuGroup) SetElemVisible(g_ui.menuGroup, true);
    SetPlayersOverlayHidden(menu, false);
    LayoutPauseButton(menu);
}

static void __fastcall HookOnHide(void* menu, bool arg) {
    if (!s_hooksActive.load(std::memory_order_acquire)) {
        s_origHide(menu, arg);
        return;
    }
    if (menu && menu == g_ui.menu) {
        if (g_ui.panelOpen.load(std::memory_order_acquire)) {
            CancelKeyCapture(false);
            FlushPendingSave();
            g_ui.pendingRebuild = false;
            g_ui.pendingFocusSectionKey.clear();
            g_ui.pendingJustExpanded = false;
            g_ui.pendingOpenModIdx = -1;
            g_ui.panelOpen.store(false, std::memory_order_release);
            if (g_ui.panel) SetElemVisible(g_ui.panel, false);
            if (g_ui.menuGroup) SetElemVisible(g_ui.menuGroup, true);
            SetPlayersOverlayHidden(menu, false);
        }
        g_ui.pauseVisible.store(false, std::memory_order_release);
    }
    s_origHide(menu, arg);
}

static void __fastcall HookSetBtnVis(void* menu, void* btn, bool vis) {
    s_origSetVis(menu, btn, vis);
    if (!s_hooksActive.load(std::memory_order_acquire) || s_inOrigShow > 0) return;
    if (menu && menu == g_ui.menu && !g_ui.panelOpen.load(std::memory_order_acquire) &&
        g_ui.btnModSettings && btn != g_ui.btnModSettings)
        LayoutPauseButton(menu);
}

static void __fastcall HookUpdateButtons(void* menu) {
    s_origUpdBtns(menu);
    if (!s_hooksActive.load(std::memory_order_acquire) || s_inOrigShow > 0) return;
    if (menu && menu == g_ui.menu && !g_ui.panelOpen.load(std::memory_order_acquire) && g_ui.btnModSettings)
        LayoutPauseButton(menu);
}

static void __fastcall HookOnUpdate(void* menu) {
    s_origUpdate(menu);
    if (!s_hooksActive.load(std::memory_order_acquire) || !menu || menu != g_ui.menu) return;

    // Safely handle live resolution changes (e.g., Alt+Enter) and deferred pause-button rebuilds outside button-press dispatch
    if (g_ui.pauseVisible.load(std::memory_order_acquire) && g_ui.builtMenuH > 100.0f) {
        float mw = GetElemWidth(menu);
        float mh = GetElemHeight(menu);
        bool resChanged = (fabsf(mh - g_ui.builtMenuH) > 2.0f || fabsf(mw - g_ui.builtMenuW) > 2.0f);
        if (resChanged || g_ui.pendingBtnRebuild) {
            bool wasOpen = g_ui.panelOpen.load(std::memory_order_acquire);
            EnsureMenuElements(menu, true);
            LayoutPauseButton(menu);
            if (resChanged && wasOpen && g_ui.panelBuilt) OpenPanel(menu);
        }
    }

    if (!g_ui.panelOpen.load(std::memory_order_acquire)) return;

    if (g_ui.hidPlayersOverlay && g_ui.playersOverlayElem && IsElemVisible(g_ui.playersOverlayElem))
        SetElemVisible(g_ui.playersOverlayElem, false);

    ULONGLONG now = GetTickCount64();
    if (g_ui.statusClearAt && now >= g_ui.statusClearAt) SetStatusToast("");
    if (g_ui.pendingSave && now >= g_ui.pendingSaveAt) FlushPendingSave();

    // Handle active keybind capture (keep hotkey prev states synced so binding C/Q/E/Left/Right never misfires afterward)
    if (g_ui.capturing) {
        SyncHotkeyStates();
        PollKeyCapture();
        return;
    }

    // Check for dynamic registry changes BEFORE executing deferred indices so stale snapshots never fire callbacks
    uint64_t rg = RegistryGeneration();
    uint64_t fg = RegistryRefreshGeneration();
    if (rg != g_ui.seenRegGen) {
        g_ui.seenRegGen = rg;
        g_ui.seenRefGen = fg;
        g_ui.pendingOpenModIdx = -1;
        g_ui.pendingRebuild = false;
        g_ui.pendingFocusSectionKey.clear();
        g_ui.pendingJustExpanded = false;
        g_ui.mods = RegistrySnapshot();
        SortModsAlphabetical(g_ui.mods);
        ResolveActiveModIndex();
        UpdateHeaderAndTabs();
        PopulateOptionsList();
        return;
    }

    // Apply deferred Mod Directory -> Mod Page switch safely outside UIButton::TriggerPress
    if (g_ui.pendingOpenModIdx >= 0) {
        int idx = g_ui.pendingOpenModIdx;
        g_ui.pendingOpenModIdx = -1;
        if (idx < (int)g_ui.mods.size()) SwitchMod(idx);
        return;
    }

    // Apply deferred dropdown section expand/collapse rebuild safely outside UIButton::TriggerPress
    if (g_ui.pendingRebuild) {
        std::string focusKey = std::move(g_ui.pendingFocusSectionKey);
        bool justExp = g_ui.pendingJustExpanded;
        g_ui.pendingRebuild = false;
        g_ui.pendingFocusSectionKey.clear();
        g_ui.pendingJustExpanded = false;
        PopulateOptionsList(focusKey, justExp);
        if (g_ui.menu && g_ui.listBox) {
            SetCtrlFocusElem(g_ui.menu, g_ui.listBox);
            SetCtrlFocus(g_ui.listBox, true);
        }
        return;
    }

    // Keyboard & XInput controller shortcuts while panel is open (foreground window only; skipped during keybind capture)
    // Q/E (LB/RB): switch mods (or page-jump 8 mods when viewing the MODS directory)
    // [/] (LT/RT): jump 4 mods when 5+ mods installed, or switch 1 mod when 2..4 mods installed
    // Tab/M (Y): toggle MODS (N) directory when 5+ mods installed (accessible without a mouse)
    // C (X): reset active mod to defaults; Left/Right (D-Pad): collapse/expand dropdown header (or open mod from directory)
    // PgUp/PgDn: jump 8 rows in long lists
    bool isFg = IsGameForeground();
    if (!isFg || now < g_ui.suppressPressUntil) {
        SyncHotkeyStates();
    } else {
        bool q = (GetAsyncKeyState('Q') & 0x8000) != 0;
        bool e = (GetAsyncKeyState('E') & 0x8000) != 0;
        bool c = (GetAsyncKeyState('C') & 0x8000) != 0;
        bool left = (GetAsyncKeyState(VK_LEFT) & 0x8000) != 0;
        bool right = (GetAsyncKeyState(VK_RIGHT) & 0x8000) != 0;
        bool lb = (GetAsyncKeyState(VK_OEM_4) & 0x8000) != 0;
        bool rb = (GetAsyncKeyState(VK_OEM_6) & 0x8000) != 0;
        bool pgUp = (GetAsyncKeyState(VK_PRIOR) & 0x8000) != 0;
        bool pgDn = (GetAsyncKeyState(VK_NEXT) & 0x8000) != 0;
        bool tabKey = (GetAsyncKeyState(VK_TAB) & 0x8000) != 0;
        bool mKey = (GetAsyncKeyState('M') & 0x8000) != 0;
        PadPollState pad = PollXInputButtons();

        bool prevTab   = (q && !g_ui.prevQDown) || (pad.lb && !g_ui.prevPadLb);
        bool nextTab   = (e && !g_ui.prevEDown) || (pad.rb && !g_ui.prevPadRb);
        bool doReset   = (c && !g_ui.prevCDown) || (pad.x && !g_ui.prevPadX);
        bool toggleDir = (tabKey && !g_ui.prevTabKeyDown) || (mKey && !g_ui.prevMKeyDown) || (pad.y && !g_ui.prevPadY);
        bool goLeft    = (left && !g_ui.prevLeftDown) || (pad.dLeft && !g_ui.prevPadLeft);
        bool goRight   = (right && !g_ui.prevRightDown) || (pad.dRight && !g_ui.prevPadRight);
        bool prevPage  = (lb && !g_ui.prevLbDown) || (pad.lt && !g_ui.prevPadLt);
        bool nextPage  = (rb && !g_ui.prevRbDown) || (pad.rt && !g_ui.prevPadRt);
        bool doPgUp    = (pgUp && !g_ui.prevPgUpDown);
        bool doPgDn    = (pgDn && !g_ui.prevPgDnDown);

        g_ui.prevQDown = q;
        g_ui.prevEDown = e;
        g_ui.prevCDown = c;
        g_ui.prevLeftDown = left;
        g_ui.prevRightDown = right;
        g_ui.prevLbDown = lb;
        g_ui.prevRbDown = rb;
        g_ui.prevPgUpDown = pgUp;
        g_ui.prevPgDnDown = pgDn;
        g_ui.prevTabKeyDown = tabKey;
        g_ui.prevMKeyDown = mKey;
        g_ui.prevPadLb = pad.lb;
        g_ui.prevPadRb = pad.rb;
        g_ui.prevPadX = pad.x;
        g_ui.prevPadY = pad.y;
        g_ui.prevPadLeft = pad.dLeft;
        g_ui.prevPadRight = pad.dRight;
        g_ui.prevPadLt = pad.lt;
        g_ui.prevPadRt = pad.rt;

        int modJump = ((int)g_ui.mods.size() > kModTabWindowSize) ? kModTabWindowSize : 1;
        if (toggleDir && g_ui.mods.size() > (size_t)kModTabWindowSize && now >= g_ui.lastCatSwitchMs + 140) {
            if (g_ui.showingModDir) SwitchMod(g_ui.activeModIdx);
            else OpenModDirectory();
        } else if (doPgUp) {
            PageJumpList(-8);
        } else if (doPgDn) {
            PageJumpList(8);
        } else if (prevTab && now >= g_ui.lastCatSwitchMs + 140) {
            if (g_ui.showingModDir) PageJumpList(-8);
            else if (g_ui.mods.size() > 1) SwitchMod(g_ui.activeModIdx - 1);
        } else if (nextTab && now >= g_ui.lastCatSwitchMs + 140) {
            if (g_ui.showingModDir) PageJumpList(8);
            else if (g_ui.mods.size() > 1) SwitchMod(g_ui.activeModIdx + 1);
        } else if (doReset && !g_ui.showingModDir) {
            TriggerResetDefaults();
        } else if (goLeft || goRight) {
            int sel = g_ui.listBox ? ListGetSelected(g_ui.listBox) : -1;
            if (sel >= 0 && sel < (int)g_ui.rows.size()) {
                const auto& rbSel = g_ui.rows[(size_t)sel];
                if (rbSel.isDropdownHeader) {
                    if (goRight) RequestToggleSection(sel, 1);
                    else if (goLeft) RequestToggleSection(sel, 0);
                } else if (rbSel.isModDirRow && goRight && rbSel.modIndex >= 0) {
                    g_ui.pendingOpenModIdx = rbSel.modIndex;
                }
            }
        } else if (g_ui.mods.size() > 1) {
            if (prevPage && now >= g_ui.lastModSwitchMs + 140) SwitchMod(g_ui.activeModIdx - modJump);
            else if (nextPage && now >= g_ui.lastModSwitchMs + 140) SwitchMod(g_ui.activeModIdx + modJump);
        }
    }

    // Check for external config value refresh requests
    if (fg != g_ui.seenRefGen) {
        g_ui.seenRefGen = fg;
        if (!g_ui.showingModDir) RefreshWidgetValuesInPlace();
    }

    // Keep footer hint synced to the currently highlighted row (mouse hover + keyboard + gamepad)
    UpdateTabHoverHighlight(isFg);
    if (g_ui.listBox) {
        int sel = ListGetSelected(g_ui.listBox);
        if (sel != g_ui.lastSelectedRow) {
            g_ui.lastSelectedRow = sel;
            SyncFooterToSelection();
        }
    }
}

static void __fastcall HookOnButtonPress(void* menu, void* btn, int mode) {
    if (!s_hooksActive.load(std::memory_order_acquire) || !btn || !menu || menu != g_ui.menu) {
        s_origBtnPress(menu, btn, mode);
        return;
    }

    // 1. Clicking "MOD SETTINGS" in Pause Menu
    if (btn == g_ui.btnModSettings) {
        OpenPanel(menu);
        return;
    }

    // 2. While Mod Settings panel is CLOSED, ignore any unfocused hotkeys from our hidden panel buttons
    if (!g_ui.panelOpen) {
        if (btn == g_ui.btnBack || btn == g_ui.btnDefault || btn == g_ui.btnPrevMod || btn == g_ui.btnNextMod ||
            btn == g_ui.btnPrevCat || btn == g_ui.btnNextCat)
            return;
        for (int i = 0; i < kMaxCatTabs; ++i)
            if (btn == g_ui.catBtns[i]) return;
        s_origBtnPress(menu, btn, mode);
        return;
    }

    // 3. While Mod Settings panel is OPEN:
    ULONGLONG now = GetTickCount64();
    if (g_ui.capturing || g_ui.pendingRebuild || g_ui.pendingOpenModIdx >= 0 || now < g_ui.suppressPressUntil) return;

    if (btn == g_ui.btnBack || btn == g_ui.btnResume) {
        if (now < g_ui.suppressBackUntil) return;
        ClosePanel(menu);
        return;
    }
    if (btn == g_ui.btnDefault) {
        if (!g_ui.showingModDir) TriggerResetDefaults();
        return;
    }
    int modJump = ((int)g_ui.mods.size() > kModTabWindowSize) ? kModTabWindowSize : 1;
    if (btn == g_ui.btnPrevMod) {
        if (g_ui.mods.size() > 1 && now >= g_ui.lastModSwitchMs + 140) SwitchMod(g_ui.activeModIdx - modJump);
        return;
    }
    if (btn == g_ui.btnNextMod) {
        if (g_ui.mods.size() > 1 && now >= g_ui.lastModSwitchMs + 140) SwitchMod(g_ui.activeModIdx + modJump);
        return;
    }
    if (btn == g_ui.btnPrevCat) {
        if (now >= g_ui.lastCatSwitchMs + 140) {
            if (g_ui.showingModDir) PageJumpList(-8);
            else if (g_ui.mods.size() > 1) SwitchMod(g_ui.activeModIdx - 1);
        }
        return;
    }
    if (btn == g_ui.btnNextCat) {
        if (now >= g_ui.lastCatSwitchMs + 140) {
            if (g_ui.showingModDir) PageJumpList(8);
            else if (g_ui.mods.size() > 1) SwitchMod(g_ui.activeModIdx + 1);
        }
        return;
    }
    for (int i = 0; i < g_ui.catTotalTabs && i < kMaxCatTabs; ++i) {
        if (btn == g_ui.catBtns[i]) {
            int target = g_ui.slotModIdx[i];
            if (target < 0) {
                if (!g_ui.showingModDir) OpenModDirectory();
            } else if (g_ui.showingModDir || target != g_ui.activeModIdx) {
                SwitchMod(target);
            }
            return;
        }
    }

    int rowIdx = FindRowByWidget(btn);
    if (rowIdx >= 0) {
        const auto& rb = g_ui.rows[(size_t)rowIdx];
        if (rb.isModDirRow && rb.modIndex >= 0) {
            // Defer 1 frame out of UIButton::TriggerPress so ListClear never destroys the clicked button on stack
            g_ui.pendingOpenModIdx = rb.modIndex;
            Log("panel: directory selected mod[%d] '%s'", rb.modIndex, rb.setting.label.c_str());
            return;
        }
        if (rb.isDropdownHeader) {
            RequestToggleSection(rowIdx, -1);
            return;
        }
        SettingEntry settingCopy = rb.setting;
        if (settingCopy.type == DKMS_TYPE_KEYBIND) {
            StartKeyCapture(rowIdx);
        } else if (settingCopy.type == DKMS_TYPE_ACTION) {
            FlushPendingSave();
            Log("panel: action '%s' clicked", settingCopy.id.c_str());
            CallVoid(settingCopy.onClick, settingCopy.userData);
            RefreshWidgetValuesInPlace();
            SetStatusToast(settingCopy.label + "  OK", 1800);
        }
        return;
    }
    // Consume all other button presses while our panel is open
}

static void __fastcall HookOnSliderChanged(void* menu, void* slider) {
    if (s_hooksActive.load(std::memory_order_acquire) && menu && menu == g_ui.menu &&
        g_ui.panelOpen.load(std::memory_order_acquire) && !g_ui.mods.empty()) {
        if (g_ui.capturing || g_ui.pendingRebuild || g_ui.showingModDir) return;
        int rowIdx = FindRowByWidget(slider);
        if (rowIdx >= 0 && g_ui.activeModIdx >= 0 && g_ui.activeModIdx < (int)g_ui.mods.size()) {
            SettingEntry s = g_ui.rows[(size_t)rowIdx].setting;
            const auto& mod = g_ui.mods[(size_t)g_ui.activeModIdx];
            DKMS_ModHandle modH = mod.handle;
            DKMS_VoidFn onSave = mod.onSave;
            void* modUd = mod.userData;
            int stepIdx = SliderGetValue(slider);
            if (GetTickCount64() < g_ui.suppressSliderUntil) return;
            if (s.type == DKMS_TYPE_INT) {
                int val = std::clamp((int)((int64_t)s.minInt + (int64_t)stepIdx * s.stepInt), s.minInt, s.maxInt);
                SetCtrlTextW(slider, SliderLabelText(s, stepIdx), 0);
                int cur = CallGetInt(s, s.defInt);
                if (val == cur) return;
                CallSetInt(s, val);
                ScheduleModSave(modH, onSave, modUd);
                SetStatusToast("SAVED", 1400);
                Log("setting: '%s' -> %d ok", s.id.c_str(), val);
            } else if (s.type == DKMS_TYPE_FLOAT) {
                float val = std::clamp(s.minFloat + (float)stepIdx * s.stepFloat, s.minFloat, s.maxFloat);
                SetCtrlTextW(slider, SliderLabelText(s, stepIdx), 0);
                float cur = CallGetFloat(s, s.defFloat);
                if (fabsf(val - cur) < 1e-4f) return;
                CallSetFloat(s, val);
                ScheduleModSave(modH, onSave, modUd);
                SetStatusToast("SAVED", 1400);
                Log("setting: '%s' -> %.3f ok", s.id.c_str(), (double)val);
            }
            return;
        }
    }
    if (s_origSlider) s_origSlider(menu, slider);
}

static void __fastcall HookOnOptionChanged(void* menu, void* opt) {
    if (s_hooksActive.load(std::memory_order_acquire) && menu && menu == g_ui.menu &&
        g_ui.panelOpen.load(std::memory_order_acquire) && !g_ui.mods.empty()) {
        if (g_ui.capturing || g_ui.pendingRebuild || g_ui.showingModDir) return;
        int rowIdx = FindRowByWidget(opt);
        if (rowIdx >= 0 && g_ui.activeModIdx >= 0 && g_ui.activeModIdx < (int)g_ui.mods.size()) {
            SettingEntry s = g_ui.rows[(size_t)rowIdx].setting;
            DKMS_VoidFn onSave = g_ui.mods[(size_t)g_ui.activeModIdx].onSave;
            void* modUd = g_ui.mods[(size_t)g_ui.activeModIdx].userData;
            int val = OptGetValue(opt);
            if (s.type == DKMS_TYPE_TOGGLE) {
                val = val ? 1 : 0;
                FlushPendingSave();
                CallSetInt(s, val);
                CallVoid(onSave, modUd);
                SetStatusToast("SAVED", 1400);
                Log("setting: '%s' -> %s ok", s.id.c_str(), val ? "ON" : "OFF");
            } else if (s.type == DKMS_TYPE_CHOICE && !s.choices.empty()) {
                if (val < 0 || val >= (int)s.choices.size()) val = OptGetIndex(opt);
                val = std::clamp(val, 0, (int)s.choices.size() - 1);
                FlushPendingSave();
                CallSetInt(s, val);
                CallVoid(onSave, modUd);
                SetStatusToast("SAVED", 1400);
                Log("setting: '%s' -> %d (%s) ok", s.id.c_str(), val, s.choices[(size_t)val].c_str());
            }
            return;
        }
    }
    if (s_origOption) s_origOption(menu, opt);
}

static void __fastcall HookOnListSelect(void* menu, void* listBox) {
    if (s_hooksActive.load(std::memory_order_acquire) && menu && menu == g_ui.menu &&
        g_ui.panelOpen.load(std::memory_order_acquire) && listBox == g_ui.listBox) {
        g_ui.lastSelectedRow = ListGetSelected(listBox);
        SyncFooterToSelection();
        return;
    }
    if (s_origListSel) s_origListSel(menu, listBox);
}

static void __fastcall HookOnCancel(void* menu) {
    if (s_hooksActive.load(std::memory_order_acquire) && menu && menu == g_ui.menu &&
        g_ui.panelOpen.load(std::memory_order_acquire)) {
        ULONGLONG now = GetTickCount64();
        if (g_ui.capturing) {
            g_ui.suppressBackUntil = now + 260;
            CancelKeyCapture(true);
            return;
        }
        if (now < g_ui.suppressBackUntil) return;
        ClosePanel(menu);
        return;
    }
    s_origCancel(menu);
}

static uint8_t __fastcall HookOnBack(void* menu) {
    if (s_hooksActive.load(std::memory_order_acquire) && menu && menu == g_ui.menu &&
        g_ui.panelOpen.load(std::memory_order_acquire)) {
        ULONGLONG now = GetTickCount64();
        if (g_ui.capturing) {
            g_ui.suppressBackUntil = now + 260;
            CancelKeyCapture(true);
            return 0;
        }
        if (now < g_ui.suppressBackUntil) return 0;
        ClosePanel(menu);
        return 0;
    }
    return s_origBack(menu);
}

bool MenuHooks::Install(HMODULE gamedll) {
    if (installed) return true;
    vtbl = FindVtableByRtti(gamedll, ".?AVMenuInGameDI@@");
    if (!vtbl) return false;

    struct SlotSpec {
        size_t off;
        void* hook;
        void** origOut;
        void* origVal;
        bool swapped;
    };
    SlotSpec specs[] = {
        {0x008, (void*)HookOnDestroy,      (void**)&s_origDestroy,  nullptr, false},
        {0x390, (void*)HookOnUpdate,       (void**)&s_origUpdate,   nullptr, false},
        {0x4D0, (void*)HookOnShow,         (void**)&s_origShow,     nullptr, false},
        {0x4D8, (void*)HookOnHide,         (void**)&s_origHide,     nullptr, false},
        {0x870, (void*)HookSetBtnVis,      (void**)&s_origSetVis,   nullptr, false},
        {0x9E8, (void*)HookOnButtonPress,  (void**)&s_origBtnPress, nullptr, false},
        {0x9F8, (void*)HookOnSliderChanged,(void**)&s_origSlider,   nullptr, false},
        {0xA00, (void*)HookOnOptionChanged,(void**)&s_origOption,   nullptr, false},
        {0xA08, (void*)HookOnListSelect,   (void**)&s_origListSel,  nullptr, false},
        {0xB40, (void*)HookOnCancel,       (void**)&s_origCancel,   nullptr, false},
        {0xDD8, (void*)HookUpdateButtons,  (void**)&s_origUpdBtns,  nullptr, false},
        {0xE98, (void*)HookOnBack,         (void**)&s_origBack,     nullptr, false},
    };
    static constexpr int kSlotCount = (int)(sizeof(specs) / sizeof(specs[0]));

    // Pre-validate that every target vtable slot points inside gamedll's executable code
    // and capture all original function pointers BEFORE modifying any slot.
    for (auto& sp : specs) {
        void* cur = nullptr;
        if (!SafeRead(vtbl + (sp.off / 8), &cur, 8) || !cur ||
            (cur != sp.hook && !IsCodePtrInModule(gamedll, cur))) {
            Log("FAIL MenuInGameDI vtable slot +0x%zX (%p) outside gamedll code; aborting hooks safely", sp.off, cur);
            return false;
        }
        if (cur == sp.hook) {
            Log("FAIL MenuInGameDI vtable slot +0x%zX already hooked (%p); aborting", sp.off, cur);
            return false;
        }
        sp.origVal = cur;
    }

    // Publish all 12 s_orig* pointers with a memory barrier BEFORE swapping any slot;
    // hooks stay in pure pass-through mode (s_hooksActive == false) until all 12 swaps succeed.
    s_hooksActive.store(false, std::memory_order_release);
    for (auto& sp : specs) {
        *sp.origOut = sp.origVal;
    }
    MemoryBarrier();

    int ok = 0;
    for (auto& sp : specs) {
        void** slot = vtbl + (sp.off / 8);
        if (SwapVtableSlot(slot, sp.hook, nullptr)) {
            sp.swapped = true;
            ++ok;
        }
    }

    if (ok != kSlotCount) {
        // Atomic CAS rollback: restore ONLY slots still pointing to sp.hook; retain s_orig* so in-flight calls safely forward
        for (auto& sp : specs) {
            if (sp.swapped && sp.origVal) {
                RestoreVtableSlotIfEq(vtbl + (sp.off / 8), sp.hook, sp.origVal);
            }
        }
        hookedSlots = 0;
        installed = false;
        Log("FAIL MenuInGameDI hooks rolled back (%d/%d)", ok, kSlotCount);
        return false;
    }

    s_hooksActive.store(true, std::memory_order_release);
    hookedSlots = ok;
    installed = true;
    Log("MenuInGameDI hooks installed: %d/%d ok", ok, kSlotCount);
    return true;
}

void MenuUiUpdateTick() {
    static ULONGLONG s_lastTickMs = 0;
    ULONGLONG now = GetTickCount64();
    if (now - s_lastTickMs < 15) return;
    s_lastTickMs = now;

    if (g_ui.pendingSave && now >= g_ui.pendingSaveAt) FlushPendingSave();

    // Detect if pause menu was hidden externally without calling OnHide (prevent stuck panel / softlock).
    // Runs on the Update Worker Thread inside CInput::Update even when MenuInGameDI::OnUpdate stops firing.
    if (g_ui.panelOpen.load(std::memory_order_acquire) && g_ui.menu && !IsElemActuallyVisible(g_ui.menu)) {
        CancelKeyCapture(false);
        PendingSaveSnap snap = TakePendingSave();
        // Verify cached UI pointers still belong to a live MenuInGameDI before touching them
        bool validTree = (g_ui.panel && FindElem(g_ui.menu, "G_ModSettings", false) == g_ui.panel);
        g_ui.pendingRebuild = false;
        g_ui.pendingFocusSectionKey.clear();
        g_ui.pendingJustExpanded = false;
        g_ui.pendingOpenModIdx = -1;
        g_ui.panelOpen.store(false, std::memory_order_release);
        g_ui.pauseVisible.store(false, std::memory_order_release);
        if (validTree) {
            SetElemVisible(g_ui.panel, false);
            if (g_ui.menuGroup) SetElemVisible(g_ui.menuGroup, true);
            SetPlayersOverlayHidden(g_ui.menu, false);
        } else {
            ResetUiElementsDetached(nullptr);
        }
        FlushDetachedSave(snap);
    }
}

bool MenuUiIsPanelOpen() { return g_ui.panelOpen.load(std::memory_order_acquire); }
bool MenuUiIsPauseOpen() { return g_ui.pauseVisible.load(std::memory_order_acquire); }

#ifdef DKMS_DEV
// Dev automation helpers for dkcycle tests (compiled out completely in Release)
static void* FindGameDI() {
    static void** s_gdSlot = nullptr;
    if (!s_gdSlot) {
        HMODULE gm = GetModuleHandleW(L"gamedll_x64_rwdi.dll");
        // Unique pattern from GameDI::OpenMenu caller or MenuInGameDI: `48 8B 0D ?? ?? ?? ?? 48 8B 01 FF 90 A8 0B 00 00`
        if (uint8_t* p = FindPattern(gm, "48 8B 0D ?? ?? ?? ?? 48 8B 01 FF 90 A8 0B 00 00 83 F8 07", "GameDI global (dev)"))
            s_gdSlot = (void**)RipTarget(p, 3, 7);
    }
    void* gd = nullptr;
    if (s_gdSlot) SafeRead(s_gdSlot, &gd, 8);
    return gd;
}

bool DevOpenPause() {
    void* gd = FindGameDI();
    if (!gd) { Log("FAIL dev pause: GameDI not found"); return false; }
    void** vt = nullptr;
    if (!SafeRead(gd, &vt, 8) || !vt) return false;
    typedef void(__fastcall* OpenMenu_t)(void*, int, bool, void*);
    __try {
        ((OpenMenu_t)vt[0x818 / 8])(gd, 0, false, nullptr);
        Log("dev pause: GameDI::OpenMenu(0) ok");
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("FAIL dev pause: faulted");
        return false;
    }
}

bool DevClosePause() {
    if (g_ui.panelOpen && g_ui.menu) ClosePanel(g_ui.menu);
    void* gd = FindGameDI();
    if (!gd) return false;
    void** vt = nullptr;
    if (!SafeRead(gd, &vt, 8) || !vt) return false;
    typedef void(__fastcall* Resume_t)(void*, int, int);
    __try {
        ((Resume_t)vt[0x828 / 8])(gd, 0, 0);
        Log("dev resume: GameDI::Resume ok");
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool DevOpenModSettings() {
    if (!g_ui.menu || !g_ui.btnModSettings) { Log("FAIL dev open: pause menu not shown yet"); return false; }
    HookOnButtonPress(g_ui.menu, g_ui.btnModSettings, 0);
    return g_ui.panelOpen;
}

bool DevCloseModSettings() {
    if (!g_ui.menu || !g_ui.panelOpen) { Log("FAIL dev close: panel not open"); return false; }
    HookOnButtonPress(g_ui.menu, g_ui.btnBack, 0);
    return !g_ui.panelOpen;
}

bool DevSelectMod(int idx) {
    if (!g_ui.panelOpen) { Log("FAIL dev mod: panel not open"); return false; }
    SwitchMod(idx);
    return true;
}

bool DevOpenModDir() {
    if (!g_ui.panelOpen) { Log("FAIL dev moddir: panel not open"); return false; }
    OpenModDirectory();
    return g_ui.showingModDir;
}

bool DevSelectCat(int idx) {
    if (!g_ui.panelOpen) { Log("FAIL dev cat: panel not open"); return false; }
    if (idx < 0 || idx >= g_ui.catTotalTabs) {
        Log("FAIL dev cat: bad slot %d (total=%d)", idx, g_ui.catTotalTabs);
        return false;
    }
    int target = g_ui.slotModIdx[idx];
    if (target < 0) OpenModDirectory();
    else SwitchMod(target);
    return true;
}

bool DevSelectRow(int idx) {
    if (!g_ui.panelOpen || !g_ui.listBox || idx < 0 || idx >= (int)g_ui.rows.size()) {
        Log("FAIL dev select: bad row %d (rows=%zu)", idx, g_ui.rows.size());
        return false;
    }
    ListSetSelected(g_ui.listBox, idx, true);
    ListScrollTo(g_ui.listBox, idx);
    InvalidateControlTree(g_ui.listBox);
    g_ui.lastSelectedRow = idx;
    SyncFooterToSelection();
    Log("dev select: row %d '%s' ok", idx, g_ui.rows[(size_t)idx].setting.id.c_str());
    return true;
}

bool DevStepRow(int delta) {
    if (!g_ui.panelOpen || !g_ui.listBox) { Log("FAIL dev step: panel not open"); return false; }
    int idx = ListGetSelected(g_ui.listBox);
    if (idx < 0 || idx >= (int)g_ui.rows.size()) { Log("FAIL dev step: no row selected"); return false; }
    const auto& rb = g_ui.rows[(size_t)idx];
    if (rb.isDropdownHeader) {
        RequestToggleSection(idx, (delta >= 0) ? 1 : 0);
        return true;
    }
    if (rb.setting.type == DKMS_TYPE_TOGGLE) {
        int cur = OptGetValue(rb.widget) ? 1 : 0;
        OptSelectInt(rb.widget, cur ? 0 : 1, true);
        return true;
    }
    if (rb.setting.type == DKMS_TYPE_CHOICE) {
        int cnt = (int)rb.setting.choices.size();
        int cur = OptGetIndex(rb.widget);
        int nxt = ((cur + delta) % cnt + cnt) % cnt;
        OptSelectInt(rb.widget, nxt, true);
        return true;
    }
    if (rb.setting.type == DKMS_TYPE_INT || rb.setting.type == DKMS_TYPE_FLOAT) {
        int cur = SliderGetValue(rb.widget);
        int maxStep = (rb.setting.type == DKMS_TYPE_INT)
            ? IntStepCount(rb.setting)
            : FloatStepCount(rb.setting);
        int nxt = std::clamp(cur + delta, 0, maxStep);
        g_ui.suppressSliderUntil = 0;
        SliderSetup(rb.widget, 0, maxStep, nxt, true);
        FlushPendingSave();
        return true;
    }
    Log("FAIL dev step: row %d type %d not steppable", idx, (int)rb.setting.type);
    return false;
}

bool DevClickRow(int idx) {
    if (!g_ui.panelOpen || idx < 0 || idx >= (int)g_ui.rows.size()) return false;
    HookOnButtonPress(g_ui.menu, g_ui.rows[(size_t)idx].widget, 0);
    return true;
}

bool DevBindKey(int rowIdx, int vk) {
    if (!g_ui.panelOpen || rowIdx < 0 || rowIdx >= (int)g_ui.rows.size()) {
        Log("FAIL dev bind: bad row %d", rowIdx);
        return false;
    }
    StartKeyCapture(rowIdx);
    g_ui.capturing = false;
    g_ui.captureRowIdx = -1;
    ApplyKeybind(rowIdx, vk);
    return true;
}

bool DevResetDefaults() {
    if (!g_ui.panelOpen || !g_ui.btnDefault) { Log("FAIL dev defaults: panel not open"); return false; }
    HookOnButtonPress(g_ui.menu, g_ui.btnDefault, 0);
    return true;
}

bool DevFocusPauseBtn(const char* id) {
    if (!g_ui.menu || !id || !*id) return false;
    void* btn = FindElem(g_ui.menu, id, true);
    if (!btn) { Log("FAIL dev focus: '%s' not found", id); return false; }
    SetCtrlFocusElem(g_ui.menu, btn);
    SetCtrlFocus(btn, true);
    Log("dev focus: '%s' ok", id);
    return true;
}

// Exercises the COMPLETE real mouse-click pipeline from screen pixel coordinates:
// MenuInGameDI->impl->OnMouseButton(0, 1/0, cx, cy) (vf0x8D8, engine+0x5A4260)
// -> childControls HitTest -> UIButton::OnLeftMouseClick -> TriggerPress -> OnPress
// -> SendMessageA(btn, 1, btn, 1) -> ProcessMessages -> MenuInGameDI::OnMessage -> HookOnButtonPress.
static bool ComputeElemScreenCenter(void* elem, float& outX, float& outY) {
    if (!elem || !g_ui.menu) return false;
    float x = 0.0f, y = 0.0f;
    void* cur = elem;
    for (int guard = 0; cur && cur != g_ui.menu && guard < 16; ++guard) {
        Vec3 p{};
        if (GetElemRelPos(cur, p)) { x += p.x; y += p.y; }
        cur = GetParentElem(cur);
    }
    outX = x + GetElemWidth(elem) * 0.5f;
    outY = y + GetElemHeight(elem) * 0.5f;
    return true;
}

static bool DispatchMenuMouseClickRaw(void* menuImpl, void* tgtImpl, float cx, float cy,
                                      uint8_t& outHit, uint8_t& outDown, uint8_t& outUp) {
    __try {
        uint8_t* eng = (uint8_t*)g_xui.engine;
        uint8_t* pConsumed = eng ? (eng + 0xA3EF52) : nullptr;
        typedef uint8_t(__fastcall* HitTest_t)(void* impl, float x, float y);
        if (eng && tgtImpl) outHit = ((HitTest_t)(eng + 0x5901E0))(tgtImpl, cx, cy);
        void** vt = *(void***)menuImpl;
        if (!vt || !vt[0x8D8 / 8]) return false;
        typedef uint8_t(__fastcall* OnMouseBtn_t)(void* impl, int mouseBtn, int state, float x, float y);
        auto fn = (OnMouseBtn_t)vt[0x8D8 / 8];
        if (pConsumed) *pConsumed = 0;
        outDown = fn(menuImpl, 0, 1, cx, cy);  // Left button down -> HitTest + OnLeftMouseClick
        if (pConsumed) *pConsumed = 0;
        outUp = fn(menuImpl, 0, 0, cx, cy);    // Left button up
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool DevClickElemById(const char* id) {
    if (!g_ui.menu || !id || !*id) return false;
    void* btn = FindElem(g_ui.menu, id, true);
    if (!btn) { Log("FAIL dev clickid: '%s' not found", id); return false; }
    void* menuImpl = nullptr;
    void* tgtImpl = nullptr;
    SafeRead((uint8_t*)g_ui.menu + 0x18, &menuImpl, 8);
    SafeRead((uint8_t*)btn + 0x18, &tgtImpl, 8);
    if (!menuImpl) return false;
    float cx = 0.0f, cy = 0.0f;
    ComputeElemScreenCenter(btn, cx, cy);
    uint8_t hit = 0, rDown = 0, rUp = 0;
    bool ok = DispatchMenuMouseClickRaw(menuImpl, tgtImpl, cx, cy, hit, rDown, rUp);
    Log("dev clickid: '%s' mouse(%.1f,%.1f) hit=%u vf8D8=(%u,%u) dispatched=%d ok",
        id, (double)cx, (double)cy, (unsigned)hit, (unsigned)rDown, (unsigned)rUp, (int)ok);
    return ok && hit && rDown;
}

bool DevClickRowMouse(int idx) {
    if (!g_ui.menu || !g_ui.panelOpen || idx < 0 || idx >= (int)g_ui.rows.size()) {
        Log("FAIL dev clickrow: bad row %d (rows=%zu)", idx, g_ui.rows.size());
        return false;
    }
    void* btn = g_ui.rows[(size_t)idx].widget;
    if (!btn) return false;
    void* menuImpl = nullptr;
    void* tgtImpl = nullptr;
    SafeRead((uint8_t*)g_ui.menu + 0x18, &menuImpl, 8);
    SafeRead((uint8_t*)btn + 0x18, &tgtImpl, 8);
    if (!menuImpl) return false;
    float cx = 0.0f, cy = 0.0f;
    ComputeElemScreenCenter(btn, cx, cy);
    uint8_t hit = 0, rDown = 0, rUp = 0;
    bool ok = DispatchMenuMouseClickRaw(menuImpl, tgtImpl, cx, cy, hit, rDown, rUp);
    Log("dev clickrow: row %d '%s' mouse(%.1f,%.1f) hit=%u vf8D8=(%u,%u) dispatched=%d ok",
        idx, g_ui.rows[(size_t)idx].setting.id.c_str(),
        (double)cx, (double)cy, (unsigned)hit, (unsigned)rDown, (unsigned)rUp, (int)ok);
    return ok && hit && rDown;
}

void DevSetPlayersOverlayHidden(bool hide) {
    if (!g_ui.menu) return;
    SetPlayersOverlayHidden(g_ui.menu, hide);
}

void DevDumpState() {
    Vec3 optP{}, msP{}, panP{}, grpP{};
    if (g_ui.btnOptions) GetElemRelPos(g_ui.btnOptions, optP);
    if (g_ui.btnModSettings) GetElemRelPos(g_ui.btnModSettings, msP);
    if (g_ui.panel) GetElemRelPos(g_ui.panel, panP);
    if (g_ui.menuGroup) GetElemRelPos(g_ui.menuGroup, grpP);
    Log("dump: menu=%p(%.0fx%.0f sc=%.0fx%.0f) pauseVis=%d panelOpen=%d panelBuilt=%d mods=%zu activeMod=%d modWin=%d modDir=%d rows=%zu sel=%d optY=%.1f msY=%.1f panel=(%.1f,%.1f %.0fx%.0f sc=%.0fx%.0f)",
        g_ui.menu, (double)GetElemWidth(g_ui.menu), (double)GetElemHeight(g_ui.menu),
        (double)GetElemScaledWidth(g_ui.menu), (double)GetElemScaledHeight(g_ui.menu),
        (int)g_ui.pauseVisible.load(std::memory_order_relaxed), (int)g_ui.panelOpen.load(std::memory_order_relaxed), (int)g_ui.panelBuilt,
        g_ui.mods.size(), g_ui.activeModIdx, g_ui.modWindowStart, (int)g_ui.showingModDir, g_ui.rows.size(),
        g_ui.listBox ? ListGetSelected(g_ui.listBox) : -1, (double)optP.y, (double)msP.y,
        (double)panP.x, (double)panP.y, (double)GetElemWidth(g_ui.panel), (double)GetElemHeight(g_ui.panel),
        (double)GetElemScaledWidth(g_ui.panel), (double)GetElemScaledHeight(g_ui.panel));
    if (g_ui.btnOptions) {
        void* stack = GetParentElem(g_ui.btnOptions);
        if (stack) {
            int n = GetChildCount(stack);
            for (int i = 0; i < n; ++i) {
                void* ch = GetChildAt(stack, i);
                if (!ch || !IsElemVisible(ch)) continue;
                Vec3 p{};
                GetElemRelPos(ch, p);
                Log("  stack[%d] id='%s' pos=(%.1f,%.1f) u=(%.0fx%.0f) s=(%.0fx%.0f)",
                    i, GetElemId(ch).c_str(), (double)p.x, (double)p.y,
                    (double)GetElemWidth(ch), (double)GetElemHeight(ch),
                    (double)GetElemScaledWidth(ch), (double)GetElemScaledHeight(ch));
            }
        }
    }
    for (int i = 0; i < (int)g_ui.rows.size(); ++i) {
        const auto& r = g_ui.rows[(size_t)i];
        if (r.isModDirRow) {
            Log("  row[%d] modDir=1 modIdx=%d cnt=%d id='%s' label='%s' widget=%p",
                i, r.modIndex, r.childCount, r.setting.id.c_str(), r.setting.label.c_str(), r.widget);
        } else if (r.isDropdownHeader) {
            Log("  row[%d] type=%d hdr=1 exp=%d cnt=%d key='%s' id='%s' label='%s' widget=%p",
                i, (int)r.setting.type, (int)r.expanded, r.childCount,
                r.sectionKey.c_str(), r.setting.id.c_str(), r.setting.label.c_str(), r.widget);
        } else {
            Log("  row[%d] type=%d id='%s' label='%s' widget=%p",
                i, (int)r.setting.type, r.setting.id.c_str(), r.setting.label.c_str(), r.widget);
        }
    }
}
#endif

}  // namespace dkms
