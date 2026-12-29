#pragma once
#include "common.h"
#include "registry.h"
#include <string>

namespace dkms {

struct MenuHooks {
    bool installed = false;
    void** vtbl = nullptr;
    int hookedSlots = 0;

    bool Install(HMODULE gamedll);
};

extern MenuHooks g_menuHooks;

// Called on the Update Worker Thread (from CInput::Update) for deferred saves & external-hide cleanup
void MenuUiUpdateTick();
bool MenuUiIsPanelOpen();
bool MenuUiIsPauseOpen();

#ifdef DKMS_DEV
// Dev test helpers (compiled out completely in Release builds)
bool DevOpenPause();
bool DevClosePause();
bool DevOpenModSettings();
bool DevCloseModSettings();
bool DevSelectMod(int idx);
bool DevOpenModDir();
bool DevSelectCat(int idx);
bool DevSelectRow(int idx);
bool DevStepRow(int delta);
bool DevClickRow(int idx);
bool DevBindKey(int rowIdx, int vk);
bool DevResetDefaults();
bool DevFocusPauseBtn(const char* id);
bool DevClickElemById(const char* id);
bool DevClickRowMouse(int idx);
void DevSetPlayersOverlayHidden(bool hide);
void DevDumpState();
#endif

}  // namespace dkms
