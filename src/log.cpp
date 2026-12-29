#include "common.h"
#include <shlobj.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>

namespace dkms {

DWORD g_mainTid = 0;
HMODULE g_selfMod = nullptr;

static HANDLE g_logFile = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_logCs;
static std::atomic<bool> g_logReady{false};

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n);
    return out;
}

std::wstring GameDir() {
    static const std::wstring cached = []() {
        wchar_t buf[1024]{};
        DWORD n = GetModuleFileNameW(nullptr, buf, 1024);
        std::wstring p(buf, n);
        size_t sl = p.find_last_of(L"\\/");
        if (sl != std::wstring::npos) p.resize(sl + 1);
        return p;
    }();
    return cached;
}

std::wstring DocsModDir() {
    static const std::wstring cached = []() {
        wchar_t* docs = nullptr;
        std::wstring base;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs)) && docs) {
            base = docs;
            CoTaskMemFree(docs);
        } else {
            base = GameDir();
        }
        if (!base.empty() && base.back() != L'\\') base += L'\\';
        std::wstring d = base + L"DyingLight\\out\\DK_ModSettings\\";
        SHCreateDirectoryExW(nullptr, d.c_str(), nullptr);
        return d;
    }();
    return cached;
}

void LogInit() {
    if (g_logReady.load(std::memory_order_acquire)) return;
    InitializeCriticalSection(&g_logCs);
    std::wstring path = DocsModDir() + L"DK_ModSettings.log";
    g_logFile = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    g_logReady.store(true, std::memory_order_release);
}

void Log(const char* fmt, ...) {
    if (!g_logReady.load(std::memory_order_acquire)) return;
    char body[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);
    if (n < 0) return;

    SYSTEMTIME st{};
    GetLocalTime(&st);
    char line[2200];
    int len = snprintf(line, sizeof(line), "%02u:%02u:%02u.%03u [DK_MS] %s\r\n",
                       st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, body);
    if (len <= 0) return;
    if (len >= (int)sizeof(line)) len = (int)sizeof(line) - 1;

    EnterCriticalSection(&g_logCs);
    if (g_logFile != INVALID_HANDLE_VALUE) {
        DWORD wrote = 0;
        WriteFile(g_logFile, line, (DWORD)len, &wrote, nullptr);
        if (strstr(body, "FAIL") != nullptr) FlushFileBuffers(g_logFile);
    }
    LeaveCriticalSection(&g_logCs);
}

void LogClose() {
    if (!g_logReady.load(std::memory_order_acquire)) return;
    EnterCriticalSection(&g_logCs);
    if (g_logFile != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(g_logFile);
        CloseHandle(g_logFile);
        g_logFile = INVALID_HANDLE_VALUE;
    }
    LeaveCriticalSection(&g_logCs);
}

std::string FormatVkName(int vk) {
    if (vk <= 0) return "UNBOUND";
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::string(1, (char)vk);
    if (vk >= VK_F1 && vk <= VK_F24) return "F" + std::to_string(vk - VK_F1 + 1);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return "NUMPAD" + std::to_string(vk - VK_NUMPAD0);
    switch (vk) {
        case VK_LBUTTON:  return "MOUSE1";
        case VK_RBUTTON:  return "MOUSE2";
        case VK_MBUTTON:  return "MOUSE3";
        case VK_XBUTTON1: return "MOUSE4";
        case VK_XBUTTON2: return "MOUSE5";
        case VK_TAB:      return "TAB";
        case VK_CAPITAL:  return "CAPSLOCK";
        case VK_SPACE:    return "SPACE";
        case VK_BACK:     return "BACKSPACE";
        case VK_RETURN:   return "ENTER";
        case VK_LSHIFT:   return "LSHIFT";
        case VK_RSHIFT:   return "RSHIFT";
        case VK_SHIFT:    return "SHIFT";
        case VK_LCONTROL: return "LCTRL";
        case VK_RCONTROL: return "RCTRL";
        case VK_CONTROL:  return "CTRL";
        case VK_LMENU:    return "LALT";
        case VK_RMENU:    return "RALT";
        case VK_MENU:     return "ALT";
        case VK_INSERT:   return "INSERT";
        case VK_DELETE:   return "DELETE";
        case VK_HOME:     return "HOME";
        case VK_END:      return "END";
        case VK_PRIOR:    return "PAGEUP";
        case VK_NEXT:     return "PAGEDOWN";
        case VK_UP:       return "UP";
        case VK_DOWN:     return "DOWN";
        case VK_LEFT:     return "LEFT";
        case VK_RIGHT:    return "RIGHT";
        case VK_OEM_3:    return "TILDE";
        case VK_OEM_MINUS:return "MINUS";
        case VK_OEM_PLUS: return "EQUALS";
        case VK_OEM_4:    return "LBRACKET";
        case VK_OEM_6:    return "RBRACKET";
        case VK_OEM_1:    return "SEMICOLON";
        case VK_OEM_7:    return "QUOTE";
        case VK_OEM_COMMA:return "COMMA";
        case VK_OEM_PERIOD:return "PERIOD";
        case VK_OEM_2:    return "SLASH";
        case VK_OEM_5:    return "BACKSLASH";
        case VK_MULTIPLY: return "NUM*";
        case VK_ADD:      return "NUM+";
        case VK_SUBTRACT: return "NUM-";
        case VK_DECIMAL:  return "NUM.";
        case VK_DIVIDE:   return "NUM/";
        default: break;
    }
    char buf[16];
    snprintf(buf, sizeof(buf), "0x%02X", vk & 0xFF);
    return buf;
}

int ParseVkName(const std::string& raw) {
    std::string s;
    for (char c : raw) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        s.push_back(c);
    }
    if (s.empty() || s == "NONE" || s == "UNBOUND") return 0;
    if (s.size() == 1 && ((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= '0' && s[0] <= '9')))
        return (int)(unsigned char)s[0];
    if (s.size() >= 2 && s[0] == 'F') {
        char* fEnd = nullptr;
        long n = strtol(s.c_str() + 1, &fEnd, 10);
        if (fEnd && *fEnd == '\0' && n >= 1 && n <= 24) return VK_F1 + (int)(n - 1);
    }
    if (s.rfind("NUMPAD", 0) == 0 && s.size() == 7 && s[6] >= '0' && s[6] <= '9')
        return VK_NUMPAD0 + (s[6] - '0');
    struct KeyMap { const char* name; int vk; };
    static const KeyMap kMap[] = {
        {"MOUSE1", VK_LBUTTON}, {"LMB", VK_LBUTTON},
        {"MOUSE2", VK_RBUTTON}, {"RMB", VK_RBUTTON},
        {"MOUSE3", VK_MBUTTON}, {"MMB", VK_MBUTTON},
        {"MOUSE4", VK_XBUTTON1}, {"XBUTTON1", VK_XBUTTON1},
        {"MOUSE5", VK_XBUTTON2}, {"XBUTTON2", VK_XBUTTON2},
        {"TAB", VK_TAB}, {"CAPSLOCK", VK_CAPITAL}, {"CAPS", VK_CAPITAL},
        {"SPACE", VK_SPACE}, {"SPACEBAR", VK_SPACE},
        {"BACKSPACE", VK_BACK}, {"BACK", VK_BACK},
        {"ENTER", VK_RETURN}, {"RETURN", VK_RETURN},
        {"LSHIFT", VK_LSHIFT}, {"RSHIFT", VK_RSHIFT}, {"SHIFT", VK_LSHIFT},
        {"LCTRL", VK_LCONTROL}, {"RCTRL", VK_RCONTROL}, {"CTRL", VK_LCONTROL},
        {"LALT", VK_LMENU}, {"RALT", VK_RMENU}, {"ALT", VK_LMENU},
        {"INSERT", VK_INSERT}, {"INS", VK_INSERT},
        {"DELETE", VK_DELETE}, {"DEL", VK_DELETE},
        {"HOME", VK_HOME}, {"END", VK_END},
        {"PAGEUP", VK_PRIOR}, {"PGUP", VK_PRIOR},
        {"PAGEDOWN", VK_NEXT}, {"PGDN", VK_NEXT},
        {"UP", VK_UP}, {"DOWN", VK_DOWN}, {"LEFT", VK_LEFT}, {"RIGHT", VK_RIGHT},
        {"TILDE", VK_OEM_3}, {"GRAVE", VK_OEM_3},
        {"MINUS", VK_OEM_MINUS}, {"EQUALS", VK_OEM_PLUS}, {"PLUS", VK_OEM_PLUS},
        {"LBRACKET", VK_OEM_4}, {"RBRACKET", VK_OEM_6},
        {"SEMICOLON", VK_OEM_1}, {"QUOTE", VK_OEM_7},
        {"COMMA", VK_OEM_COMMA}, {"PERIOD", VK_OEM_PERIOD},
        {"SLASH", VK_OEM_2}, {"BACKSLASH", VK_OEM_5},
        {"NUM*", VK_MULTIPLY}, {"NUM+", VK_ADD}, {"NUM-", VK_SUBTRACT},
        {"NUM.", VK_DECIMAL}, {"NUM/", VK_DIVIDE},
    };
    for (const auto& kv : kMap)
        if (s == kv.name) return kv.vk;
    // Allow hex (0x47) or decimal VK code
    char* end = nullptr;
    long v = strtol(s.c_str(), &end, 0);
    if (end && *end == '\0' && v > 0 && v < 255) return (int)v;
    return 0;
}

}  // namespace dkms
