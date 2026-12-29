#ifdef DKMS_DEV
#include "dev.h"
#include "menu_ui.h"
#include "pak_loader.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <sstream>

namespace dkms {

struct QueuedDevCmd {
    uint64_t reqId = 0;
    std::string line;
};

static bool g_devEnabled = false;
static std::wstring g_devDir;
static ULONGLONG g_sleepUntil = 0;
static ULONGLONG g_lastFilePollMs = 0;
static std::deque<std::string> g_fileQueue;
static std::deque<QueuedDevCmd> g_pendingExec;

static SRWLOCK g_execLock = SRWLOCK_INIT;
static std::vector<QueuedDevCmd> g_execInbox;
static std::atomic<bool> g_execHasItems{false};
static std::atomic<uint64_t> g_nextReqId{1};
static constexpr size_t kMaxExecQueue = 4096;

bool DevEnabled() { return g_devEnabled; }

void DevInit() {
    g_devDir = DocsModDir() + L"dev\\";
    std::wstring marker = g_devDir + L"dev.enabled";
    g_devEnabled = (GetFileAttributesW(marker.c_str()) != INVALID_FILE_ATTRIBUTES);
    Log("dev mode: %s", g_devEnabled ? "ON" : "off");
}

static bool ExecLine(const std::string& raw) {
    std::string line = raw;
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) line.pop_back();
    if (line.empty() || line[0] == '#') return true;

    std::istringstream iss(line);
    std::string cmd;
    iss >> cmd;
    std::string arg;
    std::getline(iss, arg);
    while (!arg.empty() && arg.front() == ' ') arg.erase(arg.begin());

    if (cmd == "echo") {
        Log("%s", arg.c_str());
        return true;
    } else if (cmd == "sleep") {
        double sec = atof(arg.c_str());
        if (sec > 0.0) g_sleepUntil = GetTickCount64() + (ULONGLONG)(sec * 1000.0);
        return true;
    } else if (cmd == "pause") {
        return DevOpenPause();
    } else if (cmd == "resume") {
        return DevClosePause();
    } else if (cmd == "open") {
        return DevOpenModSettings();
    } else if (cmd == "close") {
        return DevCloseModSettings();
    } else if (cmd == "mod") {
        return DevSelectMod(atoi(arg.c_str()));
    } else if (cmd == "moddir") {
        return DevOpenModDir();
    } else if (cmd == "cat") {
        return DevSelectCat(atoi(arg.c_str()));
    } else if (cmd == "select") {
        return DevSelectRow(atoi(arg.c_str()));
    } else if (cmd == "step") {
        return DevStepRow(arg.empty() ? 1 : atoi(arg.c_str()));
    } else if (cmd == "click") {
        return DevClickRow(atoi(arg.c_str()));
    } else if (cmd == "bind") {
        int row = -1, vk = 0;
        if (sscanf_s(arg.c_str(), "%d %i", &row, &vk) == 2) return DevBindKey(row, vk);
        Log("FAIL dev bind: usage bind <row> <vk>");
        return false;
    } else if (cmd == "defaults") {
        return DevResetDefaults();
    } else if (cmd == "focus") {
        return DevFocusPauseBtn(arg.c_str());
    } else if (cmd == "clickid") {
        return DevClickElemById(arg.c_str());
    } else if (cmd == "clickrow") {
        return DevClickRowMouse(atoi(arg.c_str()));
    } else if (cmd == "hideoverlay") {
        DevSetPlayersOverlayHidden(atoi(arg.c_str()) != 0);
        return true;
    } else if (cmd == "dump") {
        DevDumpState();
        return true;
    } else if (cmd == "pakdump") {
        DevPakDump();
        return true;
    } else if (cmd == "pakcheck") {
        DevPakCheckFile(arg.c_str());
        return true;
    } else if (cmd == "paktoggle") {
        int idx = -1, en = 0;
        if (sscanf_s(arg.c_str(), "%d %d", &idx, &en) == 2) { DevPakToggle(idx, en); return true; }
        Log("FAIL dev paktoggle: usage paktoggle <idx> <0|1>");
        return false;
    } else if (cmd == "pakmove") {
        int idx = -1, pos = 1;
        if (sscanf_s(arg.c_str(), "%d %d", &idx, &pos) == 2) { DevPakMove(idx, pos); return true; }
        Log("FAIL dev pakmove: usage pakmove <idx> <newPos1Based>");
        return false;
    } else if (cmd == "pakrescan") {
        DevPakRescan();
        return true;
    } else if (cmd == "done") {
        HANDLE h = CreateFileW((g_devDir + L"done").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        Log("DONE");
        return true;
    } else {
        Log("FAIL dev: unknown command '%s'", cmd.c_str());
        return false;
    }
}

void DevTickUpdate() {
    // 1. Always drain non-blocking DKMS_DevExec inbox on the Update Worker Thread
    //    (e.g. external `ms <cmd>` calls from DK_ApexPredator's Main Thread).
    if (g_execHasItems.load(std::memory_order_acquire)) {
        std::vector<QueuedDevCmd> batch;
        AcquireSRWLockExclusive(&g_execLock);
        batch.swap(g_execInbox);  // O(1) swap; never hold lock during command execution
        g_execHasItems.store(false, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_execLock);
        for (auto& item : batch) {
            g_pendingExec.push_back(std::move(item));
        }
    }

    while (!g_pendingExec.empty() && GetTickCount64() >= g_sleepUntil) {
        QueuedDevCmd item = std::move(g_pendingExec.front());
        g_pendingExec.pop_front();
        bool ok = ExecLine(item.line);
        if (ok) Log("dev exec #%llu ok", (unsigned long long)item.reqId);
        else Log("FAIL dev exec #%llu", (unsigned long long)item.reqId);
    }

    // 2. Poll local DK_ModSettings\dev\commands.txt when dev.enabled is present (throttled ~15 ms).
    if (!g_devEnabled) return;
    ULONGLONG now = GetTickCount64();
    if (now < g_sleepUntil) return;

    if (g_fileQueue.empty() && (now - g_lastFilePollMs >= 15)) {
        g_lastFilePollMs = now;
        std::wstring p = g_devDir + L"commands.txt";
        HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD sz = GetFileSize(h, nullptr);
            if (sz > 0 && sz < 1024 * 1024) {
                std::string buf(sz, '\0');
                DWORD rd = 0;
                if (ReadFile(h, buf.data(), sz, &rd, nullptr)) {
                    CloseHandle(h);
                    DeleteFileW(p.c_str());
                    std::istringstream iss(buf);
                    std::string ln;
                    while (std::getline(iss, ln)) g_fileQueue.push_back(ln);
                } else {
                    CloseHandle(h);
                }
            } else {
                CloseHandle(h);
            }
        }
    }

    while (!g_fileQueue.empty() && GetTickCount64() >= g_sleepUntil) {
        std::string ln = std::move(g_fileQueue.front());
        g_fileQueue.pop_front();
        ExecLine(ln);
    }
}

}  // namespace dkms

extern "C" __declspec(dllexport) void __cdecl DKMS_DevExec(const char* cmdLine) {
    if (!cmdLine || !*cmdLine) return;
    uint64_t reqId = dkms::g_nextReqId.fetch_add(1, std::memory_order_relaxed);
    bool locked = false;
    bool droppedFull = false;
    {
        std::string cmd(cmdLine);
        for (int attempt = 0; attempt < 20; ++attempt) {
            if (TryAcquireSRWLockExclusive(&dkms::g_execLock)) {
                locked = true;
                break;
            }
            Sleep(1);
        }
        if (locked) {
            if (dkms::g_execInbox.size() < dkms::kMaxExecQueue) {
                dkms::g_execInbox.push_back(dkms::QueuedDevCmd{reqId, std::move(cmd)});
                dkms::g_execHasItems.store(true, std::memory_order_release);
            } else {
                droppedFull = true;
            }
            ReleaseSRWLockExclusive(&dkms::g_execLock);
        }
    }
    if (!locked) {
        dkms::Log("WARN dev queue busy (timeout): dropped req #%llu '%s'",
                  (unsigned long long)reqId, cmdLine);
    } else if (droppedFull) {
        dkms::Log("WARN dev queue full (cap=%zu): dropped req #%llu '%s'",
                  dkms::kMaxExecQueue, (unsigned long long)reqId, cmdLine);
    }
}
#endif
