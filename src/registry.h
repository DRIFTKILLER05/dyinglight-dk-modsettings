#pragma once
#include "common.h"
#include "../include/dk_modsettings.h"
#include <atomic>
#include <string>
#include <vector>

namespace dkms {

struct SettingEntry {
    DKMS_ItemHandle handle = 0;
    DKMS_CatHandle cat = 0;
    DKMS_SettingType type = DKMS_TYPE_HEADER;
    std::string id;
    std::string label;
    std::string description;
    std::string buttonText;
    std::string fmt;
    std::vector<std::string> choices;

    int minInt = 0, maxInt = 100, stepInt = 1, defInt = 0;
    float minFloat = 0.f, maxFloat = 1.f, stepFloat = 0.1f, defFloat = 0.f;
    bool allowUnbind = false;

    DKMS_GetIntFn getInt = nullptr;
    DKMS_SetIntFn setInt = nullptr;
    DKMS_GetFloatFn getFloat = nullptr;
    DKMS_SetFloatFn setFloat = nullptr;
    DKMS_VoidFn onClick = nullptr;
    void* userData = nullptr;
};

struct CategoryEntry {
    DKMS_CatHandle handle = 0;
    std::string id;
    std::string label;
};

struct ModEntry {
    DKMS_ModHandle handle = 0;
    std::string id;
    std::string name;
    std::string version;
    std::string author;
    std::string description;
    void* userData = nullptr;
    DKMS_VoidFn onSave = nullptr;
    DKMS_VoidFn onReset = nullptr;
    DKMS_VoidFn onPanelOpen = nullptr;

    std::vector<CategoryEntry> categories;
    std::vector<SettingEntry> items;
};

void RegistryInit();

// Snapshot copies for safe main-thread UI rendering without holding the lock during callbacks
std::vector<ModEntry> RegistrySnapshot();
bool RegistryHasMod(DKMS_ModHandle handle);
bool RegistryHasModId(const std::string& id);
const DKMS_API* RegistryGetApi();
uint64_t RegistryGeneration();
void RegistryBumpRefresh();
uint64_t RegistryRefreshGeneration();

// Invokes mod callbacks safely under SEH
int CallGetInt(const SettingEntry& s, int fallback = 0);
void CallSetInt(const SettingEntry& s, int v);
float CallGetFloat(const SettingEntry& s, float fallback = 0.f);
void CallSetFloat(const SettingEntry& s, float v);
void CallVoid(DKMS_VoidFn fn, void* ud);

// Resets all items in `mod` (or only category `catFilter` if != 0) to defaults, or calls mod.onReset when resetting whole mod
void ResetModToDefaults(const ModEntry& mod, DKMS_CatHandle catFilter = 0);

}  // namespace dkms
