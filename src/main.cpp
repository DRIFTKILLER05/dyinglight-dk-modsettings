// DK_ModSettings — Native Pause-Menu Mod Settings Framework for Dying Light (author: DK05)
#include "common.h"
#include "xui.h"
#include "registry.h"
#include "ini_mods.h"
#include "pak_loader.h"
#include "menu_ui.h"
#include "dev.h"
#include <atomic>

namespace dkms {

typedef void(__fastcall* OnPaint_t)(void* igame);
typedef void(__fastcall* InputUpdate_t)(void* cinput);
static OnPaint_t s_origOnPaint = nullptr;
static InputUpdate_t s_origInputUpdate = nullptr;
static std::atomic<bool> s_hooksDone{false};
static bool s_hooksFailed = false;
static bool s_engineTried = false;
static bool s_gameTried = false;
static ULONGLONG s_lastTickMs = 0;
static INIT_ONCE s_startOnce = INIT_ONCE_STATIC_INIT;
static std::atomic<bool> s_inInputUpdate{false};

struct ReentryGuard {
    bool& flag;
    explicit ReentryGuard(bool& f) : flag(f) { flag = true; }
    ~ReentryGuard() { flag = false; }
};

struct AtomicFlagGuard {
    std::atomic<bool>& flag;
    bool outer;
    explicit AtomicFlagGuard(std::atomic<bool>& f)
        : flag(f), outer(!f.exchange(true, std::memory_order_acquire)) {}
    ~AtomicFlagGuard() {
        if (outer) flag.store(false, std::memory_order_release);
    }
};

// Runs on the Update Worker Thread every frame via CInput::Update (vtable +0x20, engine+0x27F2D0).
// s_origInputUpdate enters and leaves cinput+0x4AE0 CS before returning, so our tick runs unlocked on the Update Thread.
static void __fastcall HookInputUpdate(void* cinput) {
    AtomicFlagGuard guard(s_inInputUpdate);
    if (s_origInputUpdate) s_origInputUpdate(cinput);
    if (!guard.outer || !s_hooksDone.load(std::memory_order_acquire)) return;
    MenuUiUpdateTick();
    DevTickUpdate();
}

static void TryInitGameHooks() {
    if (s_hooksDone.load(std::memory_order_acquire) || s_hooksFailed) return;

    if (!s_engineTried) {
        HMODULE eng = GetModuleHandleW(L"engine_x64_rwdi.dll");
        if (!eng) return;
        s_engineTried = true;
        if (!g_xui.InitEngine()) {
            s_hooksFailed = true;
            Log("FAIL initialization aborted: engine UI exports missing");
            return;
        }
        // Hardware-atomic 8-byte vtable swap on CInput::Update (.?AVCInput@@ vt+0x20 -> engine+0x27F2D0)
        // — zero multi-byte code patching or instruction tearing, even under late ASI loading.
        void** cinputVt = FindVtableByRtti(eng, ".?AVCInput@@");
        void* origUpdate = nullptr;
        if (!cinputVt || !SafeRead(cinputVt + (0x20 / 8), &origUpdate, 8) ||
            !IsCodePtrInModule(eng, origUpdate) ||
            !SwapVtableSlot(cinputVt + (0x20 / 8), (void*)HookInputUpdate, (void**)&s_origInputUpdate)) {
            s_hooksFailed = true;
            Log("FAIL initialization aborted: CInput::Update vtable hook unavailable on this build");
            return;
        }
        Log("CInput::Update vtable hook installed (+0x20 -> +0x%llX) ok",
            (unsigned long long)((uint8_t*)origUpdate - (uint8_t*)eng));
    }

    if (!s_gameTried) {
        HMODULE gm = GetModuleHandleW(L"gamedll_x64_rwdi.dll");
        if (!gm) return;
        s_gameTried = true;
        if (!g_xui.InitGameDll(gm) || !g_menuHooks.Install(gm)) {
            s_hooksFailed = true;
            Log("FAIL initialization aborted: gamedll UI hooks unavailable on this build");
            return;
        }
        IniModsReload();
        PakLoaderEnsureMountedAndRegisterUi();
        s_hooksDone.store(true, std::memory_order_release);
        Log("initialization complete: native pause-menu Mod Settings ready ok");
    }
}

static void __fastcall HookOnPaint(void* self) {
    // Latch main thread ID from IGame::OnPaint itself so loading from a helper thread cannot stall init
    static DWORD s_paintTid = 0;
    DWORD curTid = GetCurrentThreadId();
    if (s_paintTid == 0) {
        s_paintTid = curTid;
        g_mainTid = curTid;
    }

    // Install game hooks BEFORE forwarding s_origOnPaint so initialization completes cleanly before update dispatch.
    if (curTid == s_paintTid && !s_hooksDone.load(std::memory_order_acquire) && !s_hooksFailed) {
        static bool s_reenter = false;
        if (!s_reenter) {
            ULONGLONG now = GetTickCount64();
            if (now - s_lastTickMs >= 15) {
                s_lastTickMs = now;
                ReentryGuard guard(s_reenter);
                TryInitGameHooks();
            }
        }
    }

    if (s_origOnPaint) s_origOnPaint(self);
}

static BOOL CALLBACK StartOnceCb(PINIT_ONCE, PVOID param, PVOID*) {
    DWORD mainTid = (DWORD)(uintptr_t)param;
    g_mainTid = mainTid;
    LogInit();
    RegistryInit();
    Log("DK_ModSettings %s build %s %s loaded (mainTid=%lu)", DKMS_VERSION, __DATE__, __TIME__, mainTid);
    DevInit();
    PakLoaderInit();

    // If engine & gamedll are already loaded (e.g., late third-party ASI loader), install hooks while quiescent
    // BEFORE wiring HookOnPaint so StartOnceCb and HookOnPaint cannot race.
    if (GetModuleHandleW(L"engine_x64_rwdi.dll") && GetModuleHandleW(L"gamedll_x64_rwdi.dll")) {
        TryInitGameHooks();
    }

    // Hook DyingLightGame.exe's IAT synchronously before returning to the ASI loader,
    // preventing any concurrent IAT VirtualProtect race with subsequent .asi mods.
    HMODULE exe = GetModuleHandleW(nullptr);
    void* orig = HookIat(exe, "engine_x64_rwdi.dll", "?OnPaint@IGame@@QEAAXXZ",
                         (void*)HookOnPaint, (void**)&s_origOnPaint);
    Log("IGame::OnPaint IAT hook: %s (orig=%p)", orig ? "ok" : "FAIL", orig);
    return TRUE;
}

static void StartOnce(DWORD mainTid) {
    // InitOnceExecuteOnce guarantees DKMS_Start blocks until LogInit + HookIat finish even if FallbackStartThread raced in.
    InitOnceExecuteOnce(&s_startOnce, StartOnceCb, (PVOID)(uintptr_t)mainTid, nullptr);
}

// Fallback bootstrap for third-party ASI loaders that do not call DKMS_Start.
static DWORD WINAPI FallbackStartThread(void*) {
    Sleep(250);
    StartOnce(0);
    return 0;
}

}  // namespace dkms

extern "C" __declspec(dllexport) void __cdecl DKMS_Start(DWORD mainTid) {
    dkms::StartOnce(mainTid);
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID lpReserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        dkms::g_selfMod = h;
        HANDLE t = CreateThread(nullptr, 0, dkms::FallbackStartThread, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    } else if (reason == DLL_PROCESS_DETACH) {
        // Only close the log on explicit FreeLibrary; during process exit other threads may
        // have been terminated while holding the log critical section.
        if (lpReserved == nullptr)
            dkms::LogClose();
    }
    return TRUE;
}
