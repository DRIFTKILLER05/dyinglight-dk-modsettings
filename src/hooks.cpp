#include "common.h"
#include <cstdlib>
#include <cstring>

namespace dkms {

bool SafeRead(const void* p, void* out, size_t n) {
    if (!p || !out || !n) return false;
    __try {
        memcpy(out, p, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadStr(const char* p, char* out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = '\0';
    if (!p) return false;
    size_t got = 0;
    while (got + 1 < cap) {
        uintptr_t a = (uintptr_t)(p + got);
        size_t chunk = 0x1000 - (a & 0xFFF);
        size_t room = cap - 1 - got;
        if (chunk > room) chunk = room;
        if (!SafeRead(p + got, out + got, chunk)) break;
        if (memchr(out + got, 0, chunk)) return true;
        got += chunk;
    }
    out[got] = '\0';
    return got > 0;
}

bool SafeWrite(void* p, const void* in, size_t n) {
    if (!p || !in || !n) return false;
    __try {
        memcpy(p, in, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Serializes cross-ASI IAT slot patching (e.g. concurrent fallback threads under third-party ASI loaders).
struct ProcessIatLock {
    HANDLE mtx = nullptr;
    bool owned = false;
    ProcessIatLock() {
        wchar_t name[64];
        wsprintfW(name, L"Local\\DK_DL_HookIat_%lu", GetCurrentProcessId());
        mtx = CreateMutexW(nullptr, FALSE, name);
        if (mtx) {
            DWORD r = WaitForSingleObject(mtx, 5000);
            owned = (r == WAIT_OBJECT_0 || r == WAIT_ABANDONED);
        }
    }
    ~ProcessIatLock() {
        if (owned && mtx) ReleaseMutex(mtx);
        if (mtx) CloseHandle(mtx);
    }
};

void* HookIat(HMODULE mod, const char* fromDll, const char* importName, void* repl, void** outOrig) {
    if (!mod || !fromDll || !importName) return nullptr;
    auto base = (uint8_t*)mod;
    auto dos = (IMAGE_DOS_HEADER*)base;
    auto nt = (IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return nullptr;
    for (auto imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; ++imp) {
        if (_stricmp((const char*)(base + imp->Name), fromDll) != 0) continue;
        auto names = (IMAGE_THUNK_DATA64*)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        auto slots = (IMAGE_THUNK_DATA64*)(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
            auto ibn = (IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);
            if (strcmp((const char*)ibn->Name, importName) != 0) continue;
            ProcessIatLock lock;
            DWORD oldp = 0;
            if (!VirtualProtect(&slots->u1.Function, 8, PAGE_READWRITE, &oldp)) return nullptr;
            void* orig = (void*)slots->u1.Function;
            if (outOrig) { *outOrig = orig; MemoryBarrier(); }
            InterlockedExchangePointer((void**)&slots->u1.Function, repl);
            VirtualProtect(&slots->u1.Function, 8, oldp, &oldp);
            return orig;
        }
    }
    return nullptr;
}

bool SwapVtableSlot(void** slot, void* hook, void** outOrig) {
    void* cur = nullptr;
    if (!slot || !SafeRead(slot, &cur, 8) || !cur) return false;
    DWORD op = 0;
    if (!VirtualProtect(slot, 8, PAGE_READWRITE, &op)) return false;
    if (outOrig) { *outOrig = cur; MemoryBarrier(); }
    InterlockedExchangePointer(slot, hook);
    VirtualProtect(slot, 8, op, &op);
    return true;
}

bool RestoreVtableSlotIfEq(void** slot, void* expectedHook, void* orig) {
    if (!slot || !expectedHook || !orig) return false;
    void* cur = nullptr;
    if (!SafeRead(slot, &cur, 8) || cur != expectedHook) return false;
    DWORD op = 0;
    if (!VirtualProtect(slot, 8, PAGE_READWRITE, &op)) return false;
    void* prev = InterlockedCompareExchangePointer(slot, orig, expectedHook);
    VirtualProtect(slot, 8, op, &op);
    return prev == expectedHook;
}

bool IsCodePtrInModule(HMODULE mod, const void* addr) {
    if (!mod || !addr) return false;
    auto base = (const uint8_t*)mod;
    auto p = (const uint8_t*)addr;
    auto dos = (const IMAGE_DOS_HEADER*)base;
    auto nt = (const IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        const uint8_t* start = base + sec->VirtualAddress;
        const uint8_t* end = start + sec->Misc.VirtualSize;
        if (p >= start && p < end) return true;
    }
    return false;
}

static bool ParsePattern(const char* pat, std::vector<int>& out) {
    for (const char* c = pat; *c;) {
        if (*c == ' ') { ++c; continue; }
        if (c[0] == '?') { out.push_back(-1); c += (c[1] == '?') ? 2 : 1; continue; }
        char hex[3] = {c[0], c[1], 0};
        char* end = nullptr;
        long v = strtol(hex, &end, 16);
        if (end != hex + 2) return false;
        out.push_back((int)v);
        c += 2;
    }
    return !out.empty();
}

std::vector<uint8_t*> FindPatternAll(HMODULE mod, const char* pattern) {
    std::vector<uint8_t*> out;
    std::vector<int> pat;
    if (!mod || !ParsePattern(pattern, pat)) return out;
    auto base = (uint8_t*)mod;
    auto nt = (IMAGE_NT_HEADERS64*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        uint8_t* p = base + sec->VirtualAddress;
        size_t n = sec->Misc.VirtualSize;
        if (n < pat.size()) continue;
        for (size_t o = 0; o + pat.size() <= n; ++o) {
            if (pat[0] >= 0 && p[o] != (uint8_t)pat[0]) continue;
            size_t k = 1;
            for (; k < pat.size(); ++k)
                if (pat[k] >= 0 && p[o + k] != (uint8_t)pat[k]) break;
            if (k == pat.size()) out.push_back(p + o);
        }
    }
    return out;
}

uint8_t* FindPattern(HMODULE mod, const char* pattern, const char* name) {
    auto hits = FindPatternAll(mod, pattern);
    if (hits.size() != 1) {
        Log("FAIL pattern %s: %zu match(es) (need 1)", name, hits.size());
        return nullptr;
    }
    Log("pattern %s found at +0x%llX", name, (unsigned long long)(hits[0] - (uint8_t*)mod));
    return hits[0];
}

// Locates the primary vtable (COL.offset == 0) of an MSVC x64 class in `mod` by mangled RTTI name (e.g. ".?AVMenuInGameDI@@").
void** FindVtableByRtti(HMODULE mod, const char* mangledTypeName) {
    if (!mod || !mangledTypeName) return nullptr;
    auto base = (uint8_t*)mod;
    auto nt = (IMAGE_NT_HEADERS64*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    size_t nameLen = strlen(mangledTypeName) + 1;  // include NUL

    // 1. Find TypeDescriptor (.data / .rdata): name sits at td + 16
    uint32_t tdRva = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections && !tdRva; ++i) {
        auto& s = sec[i];
        if ((s.Characteristics & (IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_DISCARDABLE)) ||
            !(s.Characteristics & IMAGE_SCN_MEM_READ))
            continue;
        uint8_t* p = base + s.VirtualAddress;
        size_t n = s.Misc.VirtualSize;
        if (n < nameLen + 16) continue;
        for (size_t o = 16; o + nameLen <= n; ++o) {
            if (p[o] == (uint8_t)mangledTypeName[0] && memcmp(p + o, mangledTypeName, nameLen) == 0) {
                tdRva = s.VirtualAddress + (uint32_t)(o - 16);
                break;
            }
        }
    }
    if (!tdRva) {
        Log("FAIL RTTI: TypeDescriptor not found for %s", mangledTypeName);
        return nullptr;
    }

    // 2. Find CompleteObjectLocator in .rdata: sig==1, offset==0, pTypeDescriptor==tdRva (+12), pSelf==colRva (+20)
    uint64_t colVa = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections && !colVa; ++i) {
        auto& s = sec[i];
        if (memcmp(s.Name, ".rdata", 6) != 0) continue;
        uint8_t* p = base + s.VirtualAddress;
        size_t n = s.Misc.VirtualSize;
        for (size_t o = 0; o + 24 <= n; o += 4) {
            uint32_t sig = *(uint32_t*)(p + o);
            uint32_t off = *(uint32_t*)(p + o + 4);
            uint32_t td  = *(uint32_t*)(p + o + 12);
            uint32_t slf = *(uint32_t*)(p + o + 20);
            uint32_t colRva = s.VirtualAddress + (uint32_t)o;
            if (sig == 1 && off == 0 && td == tdRva && slf == colRva) {
                colVa = (uint64_t)(base + colRva);
                break;
            }
        }
    }
    if (!colVa) {
        Log("FAIL RTTI: COL not found for %s (td +0x%X)", mangledTypeName, tdRva);
        return nullptr;
    }

    // 3. Find vtable in .rdata where slot[-1] == colVa
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        auto& s = sec[i];
        if (memcmp(s.Name, ".rdata", 6) != 0) continue;
        auto q = (uint64_t*)(base + s.VirtualAddress);
        size_t cnt = s.Misc.VirtualSize / 8;
        for (size_t k = 0; k + 1 < cnt; ++k) {
            if (q[k] == colVa) {
                void** vt = (void**)(q + k + 1);
                Log("RTTI %s primary vtable at +0x%llX ok", mangledTypeName,
                    (unsigned long long)((uint8_t*)vt - base));
                return vt;
            }
        }
    }
    Log("FAIL RTTI: vtable not found for %s", mangledTypeName);
    return nullptr;
}

}  // namespace dkms
