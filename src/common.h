#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

#define DKMS_VERSION "1.0.3"

namespace dkms {

extern DWORD g_mainTid;
extern HMODULE g_selfMod;

// Paths & UTF helpers
std::wstring GameDir();
std::wstring DocsModDir();
std::string Narrow(const std::wstring& w);
std::wstring Widen(const std::string& s);

// Logging (Documents\DyingLight\out\DK_ModSettings\DK_ModSettings.log, tag [DK_MS])
void LogInit();
void Log(const char* fmt, ...);
void LogClose();

// Safe memory + IAT / vtable / RTTI / pattern helpers
bool SafeRead(const void* p, void* out, size_t n);
bool SafeReadStr(const char* p, char* out, size_t cap);
bool SafeWrite(void* p, const void* in, size_t n);

void* HookIat(HMODULE mod, const char* fromDll, const char* importName, void* repl, void** outOrig = nullptr);
bool SwapVtableSlot(void** slot, void* hook, void** outOrig = nullptr);
bool RestoreVtableSlotIfEq(void** slot, void* expectedHook, void* orig);
bool IsCodePtrInModule(HMODULE mod, const void* addr);
uint8_t* FindPattern(HMODULE mod, const char* pattern, const char* name);
std::vector<uint8_t*> FindPatternAll(HMODULE mod, const char* pattern);
void** FindVtableByRtti(HMODULE mod, const char* mangledTypeName);

inline uint8_t* RipTarget(uint8_t* ins, int dispOff, int insLen) {
    int32_t d = 0;
    if (!SafeRead(ins + dispOff, &d, 4)) return nullptr;
    return ins + insLen + d;
}

// Win32 VK name formatting & parsing (shared by UI, INI mod loader, and public C ABI)
std::string FormatVkName(int vk);
int ParseVkName(const std::string& name);

}  // namespace dkms
