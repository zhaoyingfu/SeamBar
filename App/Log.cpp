#include "Log.h"
#include <windows.h>
#include <stdarg.h>
#include <cstdio>
#include <string>

static CRITICAL_SECTION g_cs;
static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK InitCs(PINIT_ONCE, PVOID, PVOID*) {
    InitializeCriticalSection(&g_cs);
    return TRUE;
}

void Log(const wchar_t* fmt, ...) {
    InitOnceExecuteOnce(&g_once, InitCs, nullptr, nullptr);

    wchar_t buf[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);

    wchar_t dir[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;

    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t line[1500];
    _snwprintf_s(line, _countof(line), _TRUNCATE,
        L"%04u-%02u-%02u %02u:%02u:%02u.%03u %s\r\n",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, buf);

    std::wstring path = std::wstring(dir) + L"\\SeamBar";
    CreateDirectoryW(path.c_str(), nullptr);
    path += L"\\seambar.log";

    EnterCriticalSection(&g_cs);
    HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(f, line, (DWORD)(wcslen(line) * sizeof(wchar_t)), &written, nullptr);
        CloseHandle(f);
    }
    LeaveCriticalSection(&g_cs);
}
