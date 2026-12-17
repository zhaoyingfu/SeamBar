#include <windows.h>
#include <shellapi.h>
#include <objbase.h>
#include <cstring>
#include <string>
#include "Service.h"
#include "Log.h"

static const UINT WM_TRAYICON = WM_APP + 20;
static const UINT kCmdToggle = 1;
static const UINT kCmdExit = 2;
static const UINT kCmdAutostart = 3;
static const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t* kRunValue = L"SeamBar";

static TaskbarService* g_svc = nullptr;
static bool g_enabled = true;
static bool g_trayAdded = false;
static UINT g_taskbarCreatedMsg = 0;
static NOTIFYICONDATAW g_nid{};

static void UpdateTrayTip() {
    if (!g_trayAdded) return;
    swprintf_s(g_nid.szTip, _countof(g_nid.szTip), L"SeamBar - %s", g_enabled ? L"已启用" : L"已暂停");
    g_nid.uFlags = NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

static void AddTray(HWND hwnd) {
    ZeroMemory(&g_nid, sizeof(g_nid));
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(101));
    wcscpy_s(g_nid.szTip, L"SeamBar");
    Shell_NotifyIconW(NIM_ADD, &g_nid);
    g_trayAdded = true;
    UpdateTrayTip();
}

static void RemoveTray() {
    if (!g_trayAdded) return;
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
    g_trayAdded = false;
}

static void ToggleEnabled() {
    g_enabled = !g_enabled;
    if (g_svc) g_svc->SetEnabled(g_enabled);
    UpdateTrayTip();
}

static std::wstring AutostartCommand() {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    return L"\"" + std::wstring(path, n) + L"\"";
}

static bool IsAutostartEnabled() {
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return false;
    wchar_t buf[MAX_PATH + 2]{};
    DWORD size = sizeof(buf) - sizeof(wchar_t);
    DWORD type = 0;
    bool enabled = false;
    if (RegQueryValueExW(key, kRunValue, nullptr, &type, (BYTE*)buf, &size) == ERROR_SUCCESS && type == REG_SZ) {
        enabled = _wcsicmp(buf, AutostartCommand().c_str()) == 0;
    }
    RegCloseKey(key);
    return enabled;
}

static bool SetAutostart(bool on) {
    HKEY key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS) return false;
    LONG r;
    if (on) {
        std::wstring cmd = AutostartCommand();
        r = RegSetValueExW(key, kRunValue, 0, REG_SZ, (const BYTE*)cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        r = RegDeleteValueW(key, kRunValue);
        if (r == ERROR_FILE_NOT_FOUND) r = ERROR_SUCCESS;
    }
    RegCloseKey(key);
    Log(L"autostart %s (%ld)", on ? L"on" : L"off", r);
    return r == ERROR_SUCCESS;
}

static void ShowTrayMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, kCmdToggle, g_enabled ? L"暂停" : L"恢复");
    AppendMenuW(menu, MF_STRING | (IsAutostartEnabled() ? MF_CHECKED : MF_UNCHECKED), kCmdAutostart, L"开机自启");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdExit, L"退出");
    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    UINT cmd = (UINT)TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
    if (cmd == kCmdToggle) {
        ToggleEnabled();
    } else if (cmd == kCmdAutostart) {
        SetAutostart(!IsAutostartEnabled());
    } else if (cmd == kCmdExit) {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
    PostMessageW(hwnd, WM_NULL, 0, 0);
}

static LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_TIMER:
        if (g_svc) g_svc->OnTimer((UINT_PTR)wp);
        return 0;
    case TaskbarService::WM_APP_EVENT:
        if (g_svc) g_svc->OnWinEventPosted((DWORD)wp);
        return 0;
    case WM_TRAYICON:
        if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) ShowTrayMenu(hwnd);
        else if (lp == WM_LBUTTONDBLCLK) ToggleEnabled();
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        if (msg == g_taskbarCreatedMsg) {
            RemoveTray();
            AddTray(hwnd);
            return 0;
        }
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\SeamBarSingleton");
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mutex);
        return 0;
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = HostWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"SeamBarHost";
    RegisterClassExW(&wc);
    HWND host = CreateWindowExW(0, L"SeamBarHost", L"SeamBar", WS_POPUP, 0, 0, 1, 1,
                                nullptr, nullptr, hInst, nullptr);

    Log(L"==== SeamBar start ====");
    g_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
    g_svc = new TaskbarService();
    AddTray(host);
    g_svc->Start(host);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    RemoveTray();
    g_svc->Shutdown();
    delete g_svc;
    g_svc = nullptr;
    if (mutex) {
        ReleaseMutex(mutex);
        CloseHandle(mutex);
    }
    CoUninitialize();
    return 0;
}
