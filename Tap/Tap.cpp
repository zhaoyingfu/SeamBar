// Explorer-side COM XAML TAP for SeamBar.
// Hides Win11 taskbar background nodes (BackgroundFill / BackgroundStroke / ScreenEdgeStroke)
// by setting their Opacity to 0 through IVisualTreeService, keeping Fill/AcrylicBrush intact
// so ClearProperty restores the native look exactly.

#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#include <ocidl.h>
#include <xamlOM.h>
#include <tlhelp32.h>
#include <stdarg.h>
#include <atomic>
#include <new>
#include <string>
#include <vector>
#include <algorithm>
#include <thread>
#include <memory>
#include <unordered_map>
#include "../Common/TapClsid.h"

static HINSTANCE g_hinst = nullptr;
static std::atomic<LONG> g_live{ 0 };
static std::atomic<bool> g_connected{ false };

static CRITICAL_SECTION g_logCs;
static INIT_ONCE g_logOnce = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK InitLogCs(PINIT_ONCE, PVOID, PVOID*) {
    InitializeCriticalSection(&g_logCs);
    return TRUE;
}

static void TapLog(const wchar_t* fmt, ...) {
    InitOnceExecuteOnce(&g_logOnce, InitLogCs, nullptr, nullptr);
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
        L"%04u-%02u-%02u %02u:%02u:%02u.%03u [tap] %s\r\n",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, buf);

    std::wstring path = std::wstring(dir) + L"\\SeamBar";
    CreateDirectoryW(path.c_str(), nullptr);
    path += L"\\seambar-tap.log";

    EnterCriticalSection(&g_logCs);
    HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(f, line, (DWORD)(wcslen(line) * sizeof(wchar_t)), &written, nullptr);
        CloseHandle(f);
    }
    LeaveCriticalSection(&g_logCs);
}

static void FreeBstr(BSTR b) {
    if (b) SysFreeString(b);
}

static bool EndsWithI(const std::wstring& s, const wchar_t* suffix) {
    size_t n = wcslen(suffix);
    if (s.size() < n) return false;
    return _wcsicmp(s.c_str() + s.size() - n, suffix) == 0;
}

static bool ContainsI(const std::wstring& s, const wchar_t* needle) {
    if (needle[0] == 0) return true;
    std::wstring a = s, b = needle;
    std::transform(a.begin(), a.end(), a.begin(), towlower);
    std::transform(b.begin(), b.end(), b.begin(), towlower);
    return a.find(b) != std::wstring::npos;
}

// ---------- DWM accent restore ----------

struct AccentPolicy { int AccentState; DWORD AccentFlags; DWORD GradientColor; DWORD AnimationId; };
struct WindowCompositionAttributeData { int Attribute; PVOID Data; SIZE_T SizeOfData; };
typedef BOOL(WINAPI* SetWindowCompositionAttributeFn)(HWND, WindowCompositionAttributeData*);

static void RestoreSingleTaskbar(HWND hwnd) {
    AccentPolicy policy{ 0, 0, 0, 0 };
    WindowCompositionAttributeData data{ 19, &policy, sizeof(policy) };
    auto fn = (SetWindowCompositionAttributeFn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute");
    if (fn) fn(hwnd, &data);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    SendMessageTimeoutW(hwnd, WM_DWMCOMPOSITIONCHANGED, 0, 0, SMTO_ABORTIFHUNG, 500, nullptr);
    SendMessageTimeoutW(hwnd, WM_THEMECHANGED, 0, 0, SMTO_ABORTIFHUNG, 500, nullptr);
    SendMessageTimeoutW(hwnd, WM_SETTINGCHANGE, 0, (LPARAM)L"ImmersiveColorSet", SMTO_ABORTIFHUNG, 500, nullptr);
}

static void RestoreAllTaskbarsDwmAccent() {
    if (HWND primary = FindWindowW(L"Shell_TrayWnd", nullptr))
        RestoreSingleTaskbar(primary);
    HWND sec = nullptr;
    int guard = 0;
    while (guard++ < 16) {
        sec = FindWindowExW(nullptr, sec, L"Shell_SecondaryTrayWnd", nullptr);
        if (!sec) break;
        RestoreSingleTaskbar(sec);
    }
}

static bool HostProcessAlive() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return true;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"SeamBar.exe") == 0) { found = true; break; }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

// ---------- TapSite ----------

static const UINT WM_APP_RESTORE = WM_APP + 0x41;
static const UINT WM_APP_BOOTSTRAP = WM_APP + 0x42;

class TapSite;

struct UiThreadSlot {
    DWORD tid = 0;
    HWND msgHwnd = nullptr;
    WNDPROC origProc = nullptr;
    std::vector<InstanceHandle> handles;
    TapSite* owner = nullptr;
};

static LRESULT CALLBACK SlotWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

// Minimal WinRT ABI for walking the XAML visual tree in-process on the UI
// thread (unchanged slots 0..3 precede GetChild/GetChildrenCount).
struct IimbVtHelperStatics : IInspectable {
    virtual HRESULT STDMETHODCALLTYPE m0() = 0;
    virtual HRESULT STDMETHODCALLTYPE m1() = 0;
    virtual HRESULT STDMETHODCALLTYPE m2() = 0;
    virtual HRESULT STDMETHODCALLTYPE m3() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetChild(IInspectable* reference, INT32 childIndex, IInspectable** result) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetChildrenCount(IInspectable* reference, INT32* result) = 0;
    virtual HRESULT STDMETHODCALLTYPE m6() = 0;
    virtual HRESULT STDMETHODCALLTYPE m7() = 0;
};
static const GUID IID_ImbVtHelperStaticsUwp = { 0xE75758C4, 0xD25D, 0x4B1D, { 0x97, 0x1F, 0x59, 0x6F, 0x17, 0xF1, 0x2B, 0xAA } };
static const GUID IID_ImbDependencyObjectUwp = { 0x5C526665, 0xF60E, 0x4912, { 0xAF, 0x59, 0x5F, 0xE0, 0x68, 0x0F, 0x08, 0x9D } };
static const GUID IID_ImbVtHelperStaticsWui = { 0x5AECE43C, 0x7651, 0x5BB5, { 0x85, 0x5C, 0x21, 0x98, 0x49, 0x6E, 0x45, 0x5E } };
static const GUID IID_ImbDependencyObjectWui = { 0xE7BEAEE7, 0x160E, 0x50F7, { 0x87, 0x89, 0xD6, 0x34, 0x63, 0xF9, 0x79, 0xFA } };
typedef HRESULT(WINAPI* RoGetActivationFactoryFn)(void* hstring, REFIID iid, void** factory);
typedef HRESULT(WINAPI* DllGetActivationFactoryFn)(void* hstring, REFIID iid, void** factory);
typedef HRESULT(WINAPI* WindowsCreateStringFn)(const wchar_t* src, UINT32 len, void** hstring);
typedef HRESULT(WINAPI* WindowsDeleteStringFn)(void* hstring);

// Foreign vtable/activation calls are wrapped so a bad factory or tree object
// raises a caught AV instead of taking down the shell host.
static HRESULT ImbSafeRoGet(RoGetActivationFactoryFn fn, void* hstr, REFIID iid, void** out) {
    __try { return fn(hstr, iid, out); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return (HRESULT)0x8000FFFF; }
}
static HRESULT ImbSafeDllGet(DllGetActivationFactoryFn fn, void* hstr, REFIID iid, void** out) {
    __try { return fn(hstr, iid, out); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return (HRESULT)0x8000FFFF; }
}
static HRESULT ImbSafeGetChildrenCount(IimbVtHelperStatics* vt, IInspectable* cur, INT32* cnt) {
    __try { return vt->GetChildrenCount(cur, cnt); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return (HRESULT)0x8000FFFF; }
}
static HRESULT ImbSafeGetChild(IimbVtHelperStatics* vt, IInspectable* cur, INT32 i, IInspectable** child) {
    __try { return vt->GetChild(cur, i, child); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return (HRESULT)0x8000FFFF; }
}
static HRESULT ImbSafeGetPropChain(IVisualTreeService* vts, InstanceHandle h, unsigned int* sc, PropertyChainSource** s,
                                   unsigned int* vc, PropertyChainValue** v) {
    __try { return vts->GetPropertyValuesChain(h, sc, s, vc, v); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return (HRESULT)0x8000FFFF; }
}
static HRESULT ImbSafeGetHandleFromObj(IXamlDiagnostics* xd, IInspectable* obj, InstanceHandle* h) {
    __try { return xd->GetHandleFromIInspectable(obj, h); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return (HRESULT)0x8000FFFF; }
}

class TapSite final : public IObjectWithSite, public IVisualTreeServiceCallback2 {
public:
    LONG refCount_ = 1;
    CRITICAL_SECTION cs_{};
    IUnknown* site_ = nullptr;
    IVisualTreeService* vts_ = nullptr;
    IXamlDiagnostics* xd_ = nullptr;
    std::atomic<bool> bootstrapped_{ false };
    DWORD uiTid_ = 0;
    int cbCount_ = 0;
    std::atomic<bool> advised_{ false };
    std::atomic<bool> shuttingDown_{ false };
    LONG detachStarted_ = 0;
    std::unordered_map<InstanceHandle, InstanceHandle> parentMap_;
    std::unordered_map<InstanceHandle, std::wstring> typeMap_;
    std::unordered_map<DWORD, UiThreadSlot*> slots_;
    std::unordered_map<InstanceHandle, DWORD> handleToTid_;
    InstanceHandle zeroHandle_ = 0;
    HANDLE evtReady_ = nullptr;
    HANDLE evtHit_ = nullptr;
    HANDLE evtStop_ = nullptr;
    HANDLE evtRestored_ = nullptr;

    TapSite() {
        InitializeCriticalSection(&cs_);
        g_live.fetch_add(1);
        EnsureEvents();
        TapLog(L"TapSite created");
    }

    ~TapSite() {
        shuttingDown_ = true;
        // Never join or block here: Release is called by XAML from its UI
        // thread, sometimes while AdviseVisualTreeChange is still waiting for
        // that same thread. Background threads hold their own references.
        if (evtReady_) CloseHandle(evtReady_);
        if (evtHit_) CloseHandle(evtHit_);
        if (evtStop_) CloseHandle(evtStop_);
        if (evtRestored_) CloseHandle(evtRestored_);
        DeleteCriticalSection(&cs_);
        g_live.fetch_sub(1);
    }

    void EnsureEvents() {
        if (!evtReady_) evtReady_ = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, IMB_EVT_READY);
        if (!evtReady_) evtReady_ = CreateEventW(nullptr, TRUE, FALSE, IMB_EVT_READY);
        if (!evtHit_) evtHit_ = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, IMB_EVT_HIT);
        if (!evtHit_) evtHit_ = CreateEventW(nullptr, TRUE, FALSE, IMB_EVT_HIT);
        if (!evtStop_) evtStop_ = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, IMB_EVT_STOP);
        if (!evtStop_) evtStop_ = CreateEventW(nullptr, TRUE, FALSE, IMB_EVT_STOP);
        if (!evtRestored_) evtRestored_ = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, IMB_EVT_RESTORED);
        if (!evtRestored_) evtRestored_ = CreateEventW(nullptr, TRUE, FALSE, IMB_EVT_RESTORED);
    }

    void SignalEvt(HANDLE h) {
        if (h) SetEvent(h);
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IObjectWithSite)) {
            *ppv = static_cast<IObjectWithSite*>(this);
        } else if (riid == __uuidof(IVisualTreeServiceCallback) || riid == __uuidof(IVisualTreeServiceCallback2)) {
            *ppv = static_cast<IVisualTreeServiceCallback2*>(this);
        } else {
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refCount_); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG c = InterlockedDecrement(&refCount_);
        if (c == 0) delete this;
        return (ULONG)c;
    }

    // IObjectWithSite
    HRESULT STDMETHODCALLTYPE SetSite(IUnknown* pUnkSite) override {
        TapLog(L"SetSite pUnkSite=%p tid=%lu", (void*)pUnkSite, GetCurrentThreadId());
        if (!pUnkSite) {
            DetachAndRestore();
            return S_OK;
        }
        EnsureEvents();
        ResetEvent(evtStop_);
        shuttingDown_ = false;
        InterlockedExchange(&detachStarted_, 0);

        EnterCriticalSection(&cs_);
        if (site_) { site_->Release(); site_ = nullptr; }
        if (vts_) { vts_->Release(); vts_ = nullptr; }
        if (xd_) { xd_->Release(); xd_ = nullptr; }
        site_ = pUnkSite;
        site_->AddRef();

        IVisualTreeService* vts = nullptr;
        HRESULT hr = pUnkSite->QueryInterface(__uuidof(IVisualTreeService), (void**)&vts);
        if (FAILED(hr) || !vts) {
            TapLog(L"SetSite: QI(IVisualTreeService) failed hr=0x%08X", (unsigned)hr);
            vts = nullptr;
        }
        vts_ = vts;
        IXamlDiagnostics* xd = nullptr;
        HRESULT hrd = pUnkSite->QueryInterface(__uuidof(IXamlDiagnostics), (void**)&xd);
        TapLog(L"SetSite: QI(IXamlDiagnostics) hr=0x%08X xd=%p", (unsigned)hrd, (void*)xd);
        if (FAILED(hrd)) xd = nullptr;
        xd_ = xd;
        UiThreadSlot* slot = (vts && xd) ? EnsureSlotLocked(GetCurrentThreadId()) : nullptr;
        uiTid_ = slot ? slot->tid : 0;
        LeaveCriticalSection(&cs_);

        // Background threads keep this object alive via their own AddRef;
        // XAML may drop the sink reference at any time, including while
        // AdviseVisualTreeChange is still running.
        AddRef();
        std::thread([this, vts]() {
            // XAML's advising path marshals COM objects; a raw thread without an
            // apartment deadlocks inside AdviseVisualTreeChange.
            HRESULT cohr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            TapLog(L"advise thread start tid=%lu vts=%p cohr=0x%08X", GetCurrentThreadId(), (void*)vts, (unsigned)cohr);
            if (!vts) {
                SignalEvt(evtReady_);
                if (SUCCEEDED(cohr)) CoUninitialize();
                Release();
                return;
            }
            HRESULT ahr = vts->AdviseVisualTreeChange(this);
            if (SUCCEEDED(ahr)) {
                advised_ = true;
                TapLog(L"AdviseVisualTreeChange OK tid=%lu", GetCurrentThreadId());
            } else {
                TapLog(L"AdviseVisualTreeChange failed hr=0x%08X tid=%lu", (unsigned)ahr, GetCurrentThreadId());
            }
            SignalEvt(evtReady_);
            if (SUCCEEDED(cohr)) CoUninitialize();
            if (SUCCEEDED(ahr)) {
                // Keep one permanent reference: XAML may never AddRef the
                // callback, and future callbacks must find this object alive.
                AddRef();
                std::thread([this]() {
                    WatchHostExit();
                    Release();
                }).detach();
                // HitTest requires an active advise and UI-thread execution.
                EnterCriticalSection(&cs_);
                auto sit = slots_.find(uiTid_);
                HWND bootHwnd = sit != slots_.end() ? sit->second->msgHwnd : nullptr;
                LeaveCriticalSection(&cs_);
                if (bootHwnd && !PostMessageW(bootHwnd, WM_APP_BOOTSTRAP, 0, 0)) {
                    TapLog(L"hit: PostMessage(BOOTSTRAP) failed err=%lu", GetLastError());
                }
            }
            Release();
        }).detach();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetSite(REFIID riid, void** ppvSite) override {
        if (!ppvSite) return E_POINTER;
        if (site_) return site_->QueryInterface(riid, ppvSite);
        *ppvSite = nullptr;
        return S_OK;
    }

    // IVisualTreeServiceCallback
    HRESULT STDMETHODCALLTYPE OnVisualTreeChange(ParentChildRelation relation, VisualElement element, VisualMutationType mutationType) override {
        std::wstring typeName, elemName;
        if (mutationType == VisualMutationType::Add) {
            if (element.Type) typeName.assign(element.Type, SysStringLen(element.Type));
            if (element.Name) elemName.assign(element.Name, SysStringLen(element.Name));
        }
        if (cbCount_ < 12 || ContainsI(elemName, L"Background") || ContainsI(elemName, L"Stroke") ||
            ContainsI(elemName, L"ScreenEdge") || ContainsI(typeName, L"Taskbar") || ContainsI(typeName, L"Tray")) {
            cbCount_++;
            TapLog(L"OnVisualTreeChange tid=%lu mt=%d handle=0x%llX parent=0x%llX type=%s name=%s",
                   GetCurrentThreadId(), (int)mutationType, (unsigned long long)element.Handle,
                   (unsigned long long)relation.Parent, typeName.c_str(), elemName.c_str());
        }
        FreeBstr(element.SrcInfo.FileName);
        FreeBstr(element.SrcInfo.Hash);
        FreeBstr(element.Type);
        FreeBstr(element.Name);

        if (shuttingDown_.load()) return S_OK;
        HandleTreeChange(relation, element.Handle, typeName, elemName, mutationType);
        return S_OK;
    }

    // IVisualTreeServiceCallback2
    HRESULT STDMETHODCALLTYPE OnElementStateChanged(InstanceHandle, VisualElementState, LPCWSTR) override {
        return S_OK;
    }

    bool IsUnderTaskbarLocked(InstanceHandle handle) {
        InstanceHandle cur = handle;
        for (int depth = 0; depth < 32; depth++) {
            auto it = parentMap_.find(cur);
            if (it == parentMap_.end() || it->second == 0) break;
            InstanceHandle p = it->second;
            auto tit = typeMap_.find(p);
            if (tit != typeMap_.end() && ContainsI(tit->second, L"taskbar")) return true;
            cur = p;
        }
        return false;
    }

    void HandleTreeChange(const ParentChildRelation& relation, InstanceHandle handle, const std::wstring& typeName,
                          const std::wstring& elemName, VisualMutationType mt) {
        if (mt == VisualMutationType::Remove) {
            EnterCriticalSection(&cs_);
            parentMap_.erase(handle);
            typeMap_.erase(handle);
            auto it = handleToTid_.find(handle);
            if (it != handleToTid_.end()) {
                DWORD tid = it->second;
                handleToTid_.erase(it);
                auto sit = slots_.find(tid);
                if (sit != slots_.end()) {
                    auto& v = sit->second->handles;
                    v.erase(std::remove(v.begin(), v.end(), handle), v.end());
                }
            }
            LeaveCriticalSection(&cs_);
            return;
        }

        bool shouldHide = false;
        EnterCriticalSection(&cs_);
        if (shuttingDown_.load()) { LeaveCriticalSection(&cs_); return; }
        parentMap_[handle] = relation.Parent;
        typeMap_[handle] = typeName;
        if ((elemName == L"BackgroundFill" || elemName == L"BackgroundStroke" || elemName == L"ScreenEdgeStroke") &&
            (IsUnderTaskbarLocked(handle) || EndsWithI(typeName, L"Rectangle"))) {
            shouldHide = true;
            TapLog(L"candidate name=%s type=%s handle=0x%llX tid=%lu", elemName.c_str(), typeName.c_str(),
                   (unsigned long long)handle, GetCurrentThreadId());
        }
        LeaveCriticalSection(&cs_);

        if (shouldHide) HideOnUiThread(handle, elemName);
    }

    uint32_t FindPropertyIndex(IVisualTreeService* vts, InstanceHandle handle, const wchar_t* target) {
        unsigned int srcCount = 0, valCount = 0;
        PropertyChainSource* sources = nullptr;
        PropertyChainValue* values = nullptr;
        uint32_t result = UINT32_MAX;
        if (SUCCEEDED(vts->GetPropertyValuesChain(handle, &srcCount, &sources, &valCount, &values))) {
            for (unsigned int i = 0; i < valCount; i++) {
                if (values[i].PropertyName && wcscmp(values[i].PropertyName, target) == 0) {
                    result = values[i].Index;
                    break;
                }
            }
        }
        if (sources) {
            for (unsigned int i = 0; i < srcCount; i++) {
                FreeBstr(sources[i].Name);
                FreeBstr(sources[i].TargetType);
                FreeBstr(sources[i].SrcInfo.FileName);
                FreeBstr(sources[i].SrcInfo.Hash);
            }
            CoTaskMemFree(sources);
        }
        if (values) {
            for (unsigned int i = 0; i < valCount; i++) {
                FreeBstr(values[i].Type);
                FreeBstr(values[i].DeclaringType);
                FreeBstr(values[i].ValueType);
                FreeBstr(values[i].ItemType);
                FreeBstr(values[i].Value);
                FreeBstr(values[i].PropertyName);
            }
            CoTaskMemFree(values);
        }
        return result;
    }

    UiThreadSlot* EnsureSlotLocked(DWORD tid) {
        auto it = slots_.find(tid);
        if (it != slots_.end()) return it->second;
        HWND w = CreateWindowExW(0, L"STATIC", L"SeamBarTapRestore", 0, 0, 0, 0, 0,
                                 HWND_MESSAGE, nullptr, g_hinst, nullptr);
        if (!w) {
            TapLog(L"EnsureSlot: CreateWindowEx failed err=%lu", GetLastError());
            return nullptr;
        }
        UiThreadSlot* slot = new (std::nothrow) UiThreadSlot();
        if (!slot) { DestroyWindow(w); return nullptr; }
        slot->tid = tid;
        slot->msgHwnd = w;
        slot->owner = this;
        SetWindowLongPtrW(w, GWLP_USERDATA, (LONG_PTR)slot);
        slot->origProc = (WNDPROC)SetWindowLongPtrW(w, GWLP_WNDPROC, (LONG_PTR)SlotWndProc);
        slots_[tid] = slot;
        TapLog(L"EnsureSlot created hwnd=%p tid=%lu", (void*)w, tid);
        return slot;
    }

    void HideOnUiThread(InstanceHandle handle, const std::wstring& name) {
        TapLog(L"HideOnUiThread enter tid=%lu name=%s", GetCurrentThreadId(), name.c_str());
        EnterCriticalSection(&cs_);
        if (shuttingDown_.load() || !vts_) { LeaveCriticalSection(&cs_); TapLog(L"HideOnUiThread skipped (shuttingDown)"); return; }
        if (handleToTid_.count(handle)) { LeaveCriticalSection(&cs_); return; }
        uint32_t idx = FindPropertyIndex(vts_, handle, L"Opacity");
        TapLog(L"HideOnUiThread FindPropertyIndex(%s) -> %u", name.c_str(), idx);
        if (idx != UINT32_MAX) {
            if (!zeroHandle_) {
                BSTR tn = SysAllocString(L"Windows.Foundation.Double");
                BSTR val = SysAllocString(L"0");
                InstanceHandle h = 0;
                HRESULT hr = vts_->CreateInstance(tn, val, &h);
                SysFreeString(tn);
                SysFreeString(val);
                if (SUCCEEDED(hr)) zeroHandle_ = h;
                else TapLog(L"CreateInstance failed hr=0x%08X", (unsigned)hr);
            }
            if (zeroHandle_) {
                HRESULT hr = vts_->SetProperty(handle, zeroHandle_, idx);
                if (SUCCEEDED(hr)) {
                    DWORD tid = GetCurrentThreadId();
                    UiThreadSlot* slot = EnsureSlotLocked(tid);
                    if (slot) {
                        slot->handles.push_back(handle);
                        handleToTid_[handle] = tid;
                    }
                    TapLog(L"hid %s on tid=%lu", name.c_str(), tid);
                    if (name == L"BackgroundFill") SignalEvt(evtHit_);
                } else {
                    TapLog(L"SetProperty(%s) failed hr=0x%08X", name.c_str(), (unsigned)hr);
                }
            }
        } else {
            TapLog(L"Opacity property not found on %s", name.c_str());
        }
        LeaveCriticalSection(&cs_);
    }

    // Advise does not replay islands (taskbar XAML is an island root on this
    // shell), so existing taskbar nodes are discovered through a HitTest over
    // the taskbar window rectangles. Runs on the XAML UI thread (posted via
    // WM_APP_BOOTSTRAP) because diagnostics calls hang from other threads.
    void BootstrapOnUiThread(UiThreadSlot* slot) {
        if (bootstrapped_.exchange(true)) return;
        if (shuttingDown_.load()) return;
        TapLog(L"hit: bootstrap start tid=%lu", GetCurrentThreadId());
        IVisualTreeService* vts = nullptr;
        IXamlDiagnostics* xd = nullptr;
        EnterCriticalSection(&cs_);
        vts = vts_; if (vts) vts->AddRef();
        xd = xd_; if (xd) xd->AddRef();
        LeaveCriticalSection(&cs_);
        if (!xd || !vts) {
            TapLog(L"hit: missing vts=%p xd=%p", (void*)vts, (void*)xd);
            if (vts) vts->Release();
            if (xd) xd->Release();
            return;
        }

        HWND hwnds[8]; int n = 0;
        if (HWND p = FindWindowW(L"Shell_TrayWnd", nullptr)) hwnds[n++] = p;
        HWND sec = nullptr; int guard = 0;
        while (n < 8 && guard++ < 8) {
            sec = FindWindowExW(nullptr, sec, L"Shell_SecondaryTrayWnd", nullptr);
            if (!sec) break;
            hwnds[n++] = sec;
        }
        TapLog(L"hit: taskbar windows=%d", n);
        for (int i = 0; i < n; i++) {
            RECT rc{};
            if (!GetWindowRect(hwnds[i], &rc)) continue;
            HitTestRect(xd, vts, slot, rc, i == 0 ? L"primary" : L"secondary");
        }
        // HitTest fails in island hosts; walk the existing tree from the UI layer instead.
        {
            IInspectable* layer = nullptr;
            HRESULT lhr = xd->GetUiLayer(&layer);
            TapLog(L"hit: GetUiLayer hr=0x%08X layer=%p", (unsigned)lhr, (void*)layer);
            if (SUCCEEDED(lhr) && layer) {
                IInspectable* root = nullptr;
                HRESULT qhr = layer->QueryInterface(IID_ImbDependencyObjectUwp, (void**)&root);
                TapLog(L"hit: QI(layer->DO uwp) hr=0x%08X root=%p", (unsigned)qhr, (void*)root);
                if (SUCCEEDED(qhr) && root) {
                    WalkUiTree(vts, xd, slot, root, L"uwp", L"Windows.UI.Xaml.Media.VisualTreeHelper",
                               IID_ImbVtHelperStaticsUwp, L"Windows.UI.Xaml.dll");
                    root->Release();
                    root = nullptr;
                } else {
                    qhr = layer->QueryInterface(IID_ImbDependencyObjectWui, (void**)&root);
                    TapLog(L"hit: QI(layer->DO wui) hr=0x%08X root=%p", (unsigned)qhr, (void*)root);
                    if (SUCCEEDED(qhr) && root) {
                        WalkUiTree(vts, xd, slot, root, L"wui", L"Microsoft.UI.Xaml.Media.VisualTreeHelper",
                                   IID_ImbVtHelperStaticsWui, L"Microsoft.UI.Xaml.dll");
                        root->Release();
                        root = nullptr;
                    }
                }
                if (layer) layer->Release();
            }
        }
        if (n == 0) {
            // Diagnostic fallback for non-shell hosts: probe the screen area.
            RECT rc{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
            HitTestRect(xd, vts, slot, rc, L"screen");
        }
        vts->Release();
        xd->Release();
    }

    void HitTestRect(IXamlDiagnostics* xd, IVisualTreeService* vts, UiThreadSlot* slot, const RECT& rc, const wchar_t* label) {
        unsigned int count = 0;
        InstanceHandle* handles = nullptr;
        TapLog(L"hit: %s HitTest enter rect=%ld,%ld,%ld,%ld tid=%lu", label, rc.left, rc.top, rc.right, rc.bottom, GetCurrentThreadId());
        HRESULT hr = xd->HitTest(rc, &count, &handles);
        TapLog(L"hit: %s HitTest hr=0x%08X count=%u handles=%p", label, (unsigned)hr, count, (void*)handles);
        if (SUCCEEDED(hr) && handles) {
            if (count > 400) count = 400;
            for (unsigned int i = 0; i < count; i++) InspectHitHandle(vts, slot, handles[i], i < 2);
            if (count > 0) {
                IInspectable* obj = nullptr;
                if (SUCCEEDED(xd->GetIInspectableFromHandle(handles[0], &obj)) && obj) {
                    IInspectable* droot = nullptr;
                    HRESULT qhr = obj->QueryInterface(IID_ImbDependencyObjectUwp, (void**)&droot);
                    TapLog(L"hit: walk probe QI(handle0->DO) hr=0x%08X droot=%p", (unsigned)qhr, (void*)droot);
                    if (droot) {
                        WalkUiTree(vts, xd, slot, droot, L"hit0", L"Windows.UI.Xaml.Media.VisualTreeHelper",
                                   IID_ImbVtHelperStaticsUwp, L"Windows.UI.Xaml.dll");
                        droot->Release();
                    }
                    obj->Release();
                }
            }
            CoTaskMemFree(handles);
        }
    }

    void WalkUiTree(IVisualTreeService* vts, IXamlDiagnostics* xd, UiThreadSlot* slot, IInspectable* root,
                    const wchar_t* label, const wchar_t* cls, REFIID staticsIid, const wchar_t* moduleName) {
        TapLog(L"walk[%s]: enter root=%p tid=%lu", label, (void*)root, GetCurrentThreadId());
        HMODULE comb = GetModuleHandleW(L"combase.dll");
        HMODULE wstr = GetModuleHandleW(L"api-ms-win-core-winrt-string-l1-1-0.dll");
        HMODULE xamlMod = GetModuleHandleW(moduleName);
        auto roGet = comb ? (RoGetActivationFactoryFn)GetProcAddress(comb, "RoGetActivationFactory") : nullptr;
        auto dllGet = xamlMod ? (DllGetActivationFactoryFn)GetProcAddress(xamlMod, "DllGetActivationFactory") : nullptr;
        auto createStr = wstr ? (WindowsCreateStringFn)GetProcAddress(wstr, "WindowsCreateString") : nullptr;
        auto deleteStr = wstr ? (WindowsDeleteStringFn)GetProcAddress(wstr, "WindowsDeleteString") : nullptr;
        TapLog(L"walk[%s]: entrypoints comb=%p wstr=%p mod=%p roGet=%p dllGet=%p", label, (void*)comb, (void*)wstr,
               (void*)xamlMod, (void*)roGet, (void*)dllGet);
        if (!createStr || !deleteStr) return;
        void* hstr = nullptr;
        HRESULT chr = createStr(cls, (UINT32)wcslen(cls), &hstr);
        IimbVtHelperStatics* vt = nullptr;
        HRESULT fhr = E_FAIL;
        if (SUCCEEDED(chr) && hstr) {
            if (roGet) {
                fhr = ImbSafeRoGet(roGet, hstr, staticsIid, (void**)&vt);
                TapLog(L"walk[%s]: RoGet hr=0x%08X vt=%p", label, (unsigned)fhr, (void*)vt);
            }
            // Direct DllGetActivationFactory on WinUI3's Microsoft.UI.Xaml.dll
            // access-violates inside the DLL (reproduced offline), so only
            // UWP's Windows.UI.Xaml.dll is called this way.
            bool isWui = _wcsicmp(moduleName, L"Microsoft.UI.Xaml.dll") == 0;
            if (!vt && dllGet && !isWui) {
                fhr = ImbSafeDllGet(dllGet, hstr, staticsIid, (void**)&vt);
                TapLog(L"walk[%s]: DllGet hr=0x%08X vt=%p", label, (unsigned)fhr, (void*)vt);
            }
            if (!vt && isWui) TapLog(L"walk[%s]: WinUI3 factory unavailable, skipping dllGet", label);
        }
        if (hstr && deleteStr) deleteStr(hstr);
        if (!vt) return;

        std::vector<IInspectable*> stack;
        root->AddRef();
        stack.push_back(root);
        int visited = 0, named = 0, matches = 0;
        const int maxNodes = 20000;
        while (!stack.empty() && visited < maxNodes) {
            IInspectable* cur = stack.back();
            stack.pop_back();
            visited++;
            InstanceHandle h = 0;
            if (SUCCEEDED(ImbSafeGetHandleFromObj(xd, cur, &h)) && h) {
                std::wstring name, opacityVal;
                uint32_t opacityIdx = UINT32_MAX;
                if (ReadChain(vts, h, &name, &opacityIdx, &opacityVal)) {
                    if (!name.empty()) {
                        named++;
                        if (named <= 40) {
                            TapLog(L"walk[%s]: named handle=0x%llX name=%s opacityIdx=%u opacity=%s",
                                   label, (unsigned long long)h, name.c_str(), opacityIdx, opacityVal.c_str());
                        }
                    }
                    if (name == L"BackgroundFill" || name == L"BackgroundStroke" || name == L"ScreenEdgeStroke") {
                        matches++;
                        TapLog(L"walk[%s]: candidate name=%s handle=0x%llX opacityIdx=%u opacity=%s",
                               label, name.c_str(), (unsigned long long)h, opacityIdx, opacityVal.c_str());
                        if (opacityIdx != UINT32_MAX) HideDirect(vts, slot, h, name, opacityIdx);
                    }
                }
            }
            INT32 cnt = 0;
            HRESULT cntHr = ImbSafeGetChildrenCount(vt, cur, &cnt);
            if (visited == 1) TapLog(L"walk[%s]: root children hr=0x%08X cnt=%d", label, (unsigned)cntHr, cnt);
            if (SUCCEEDED(cntHr) && cnt > 0) {
                if (cnt > 4096) cnt = 4096;
                for (INT32 i = cnt - 1; i >= 0; i--) {
                    IInspectable* child = nullptr;
                    if (SUCCEEDED(ImbSafeGetChild(vt, cur, i, &child)) && child) stack.push_back(child);
                }
            }
            cur->Release();
        }
        TapLog(L"walk[%s]: done visited=%d named=%d matches=%d left=%zu", label, visited, named, matches, stack.size());
        while (!stack.empty()) { stack.back()->Release(); stack.pop_back(); }
        vt->Release();
    }

    bool ReadChain(IVisualTreeService* vts, InstanceHandle handle, std::wstring* name, uint32_t* opacityIdx, std::wstring* opacityVal) {
        unsigned int srcCount = 0, valCount = 0;
        PropertyChainSource* sources = nullptr;
        PropertyChainValue* values = nullptr;
        HRESULT hr = ImbSafeGetPropChain(vts, handle, &srcCount, &sources, &valCount, &values);
        if (FAILED(hr)) return false;
        for (unsigned int i = 0; i < valCount; i++) {
            const wchar_t* pn = values[i].PropertyName ? values[i].PropertyName : L"";
            const wchar_t* pv = values[i].Value ? values[i].Value : L"";
            if (wcscmp(pn, L"Name") == 0) { if (name) *name = pv; }
            else if (wcscmp(pn, L"Opacity") == 0) { if (opacityIdx) *opacityIdx = values[i].Index; if (opacityVal) *opacityVal = pv; }
        }
        for (unsigned int i = 0; i < srcCount; i++) {
            FreeBstr(sources[i].Name); FreeBstr(sources[i].TargetType);
            FreeBstr(sources[i].SrcInfo.FileName); FreeBstr(sources[i].SrcInfo.Hash);
        }
        if (sources) CoTaskMemFree(sources);
        for (unsigned int i = 0; i < valCount; i++) {
            FreeBstr(values[i].Type); FreeBstr(values[i].DeclaringType); FreeBstr(values[i].ValueType);
            FreeBstr(values[i].ItemType); FreeBstr(values[i].Value); FreeBstr(values[i].PropertyName);
        }
        if (values) CoTaskMemFree(values);
        return true;
    }

    void InspectHitHandle(IVisualTreeService* vts, UiThreadSlot* slot, InstanceHandle handle, bool verbose) {
        unsigned int srcCount = 0, valCount = 0;
        PropertyChainSource* sources = nullptr;
        PropertyChainValue* values = nullptr;
        HRESULT hr = vts->GetPropertyValuesChain(handle, &srcCount, &sources, &valCount, &values);
        if (FAILED(hr)) { TapLog(L"hit: GetPropertyValuesChain(0x%llX) hr=0x%08X", (unsigned long long)handle, (unsigned)hr); return; }
        std::wstring name, elemType;
        uint32_t opacityIdx = UINT32_MAX;
        std::wstring dump;
        for (unsigned int i = 0; i < valCount; i++) {
            const wchar_t* pn = values[i].PropertyName ? values[i].PropertyName : L"";
            const wchar_t* pv = values[i].Value ? values[i].Value : L"";
            if (wcscmp(pn, L"Name") == 0) name = pv;
            else if (wcscmp(pn, L"Opacity") == 0) opacityIdx = values[i].Index;
            else if (wcscmp(pn, L"Type") == 0) elemType = pv;
            if (verbose && dump.size() < 300 && i < 24) { size_t pvl = wcslen(pv); if (pvl > 24) pvl = 24; dump += pn; dump += L'='; dump.append(pv, pvl); dump += L';'; }
        }
        if (verbose) {
            TapLog(L"hit: sample handle=0x%llX name=%s type=%s opacityIdx=%u props=[%s]",
                   (unsigned long long)handle, name.c_str(), elemType.c_str(), opacityIdx, dump.c_str());
        }
        for (unsigned int i = 0; i < srcCount; i++) {
            FreeBstr(sources[i].Name); FreeBstr(sources[i].TargetType);
            FreeBstr(sources[i].SrcInfo.FileName); FreeBstr(sources[i].SrcInfo.Hash);
        }
        if (sources) CoTaskMemFree(sources);
        for (unsigned int i = 0; i < valCount; i++) {
            FreeBstr(values[i].Type); FreeBstr(values[i].DeclaringType); FreeBstr(values[i].ValueType);
            FreeBstr(values[i].ItemType); FreeBstr(values[i].Value); FreeBstr(values[i].PropertyName);
        }
        if (values) CoTaskMemFree(values);

        if (name == L"BackgroundFill" || name == L"BackgroundStroke" || name == L"ScreenEdgeStroke") {
            TapLog(L"hit: candidate name=%s handle=0x%llX opacityIdx=%u", name.c_str(), (unsigned long long)handle, opacityIdx);
            if (opacityIdx != UINT32_MAX) HideDirect(vts, slot, handle, name, opacityIdx);
        }
    }

    void HideDirect(IVisualTreeService* vts, UiThreadSlot* slot, InstanceHandle handle, const std::wstring& name, uint32_t opacityIdx) {
        HRESULT hr = E_FAIL;
        EnterCriticalSection(&cs_);
        if (shuttingDown_.load()) { LeaveCriticalSection(&cs_); return; }
        if (handleToTid_.count(handle)) { LeaveCriticalSection(&cs_); return; }
        if (!zeroHandle_) {
            BSTR tn = SysAllocString(L"Windows.Foundation.Double");
            BSTR val = SysAllocString(L"0");
            InstanceHandle h = 0;
            HRESULT zhr = vts->CreateInstance(tn, val, &h);
            SysFreeString(tn); SysFreeString(val);
            if (SUCCEEDED(zhr)) zeroHandle_ = h;
            else TapLog(L"hit: CreateInstance failed hr=0x%08X", (unsigned)zhr);
        }
        InstanceHandle zero = zeroHandle_;
        if (zero) {
            hr = vts->SetProperty(handle, zero, opacityIdx);
            if (SUCCEEDED(hr)) {
                slot->handles.push_back(handle);
                handleToTid_[handle] = slot->tid;
                if (name == L"BackgroundFill") SignalEvt(evtHit_);
            }
        }
        LeaveCriticalSection(&cs_);
        TapLog(L"hit: hid %s handle=0x%llX hr=0x%08X tid=%lu", name.c_str(), (unsigned long long)handle, (unsigned)hr, GetCurrentThreadId());
    }

    void RestoreSlotOnUiThread(UiThreadSlot* slot) {
        std::vector<InstanceHandle> handles;
        IVisualTreeService* vts = nullptr;
        EnterCriticalSection(&cs_);
        handles.swap(slot->handles);
        vts = vts_;
        slots_.erase(slot->tid);
        for (InstanceHandle h : handles) {
            auto hit = handleToTid_.find(h);
            if (hit != handleToTid_.end() && hit->second == slot->tid) handleToTid_.erase(hit);
        }
        LeaveCriticalSection(&cs_);

        int restored = 0;
        if (vts) {
            for (InstanceHandle h : handles) {
                uint32_t idx = FindPropertyIndex(vts, h, L"Opacity");
                if (idx != UINT32_MAX && SUCCEEDED(vts->ClearProperty(h, idx))) restored++;
            }
        }
        if (slot->msgHwnd) {
            HWND w = slot->msgHwnd;
            slot->msgHwnd = nullptr;
            SetWindowLongPtrW(w, GWLP_USERDATA, 0);
            SetWindowLongPtrW(w, GWLP_WNDPROC, (LONG_PTR)slot->origProc);
            DestroyWindow(w);
        }
        TapLog(L"UI thread %lu restored %d/%zu nodes", slot->tid, restored, handles.size());
        delete slot;
    }

    void DetachAndRestore() {
        if (InterlockedExchange(&detachStarted_, 1) != 0) return;
        TapLog(L"DetachAndRestore enter tid=%lu slots=%zu", GetCurrentThreadId(), slots_.size());

        std::vector<UiThreadSlot*> slots;
        EnterCriticalSection(&cs_);
        shuttingDown_ = true;
        for (auto& kv : slots_) slots.push_back(kv.second);
        slots_.clear();
        handleToTid_.clear();
        LeaveCriticalSection(&cs_);

        DWORD cur = GetCurrentThreadId();
        for (UiThreadSlot* slot : slots) {
            DWORD tid = slot->tid;
            HWND w = slot->msgHwnd;
            if (tid == cur) {
                RestoreSlotOnUiThread(slot);
            } else if (w) {
                SendMessageTimeoutW(w, WM_APP_RESTORE, 0, 0, SMTO_ABORTIFHUNG, 1500, nullptr);
            }
        }

        IVisualTreeService* vts = nullptr;
        bool wasAdvised = false;
        EnterCriticalSection(&cs_);
        vts = vts_;
        wasAdvised = advised_.load();
        advised_ = false;
        if (xd_) { xd_->Release(); xd_ = nullptr; }
        vts_ = nullptr;
        parentMap_.clear();
        typeMap_.clear();
        IUnknown* s = site_;
        site_ = nullptr;
        LeaveCriticalSection(&cs_);

        if (vts && wasAdvised) vts->UnadviseVisualTreeChange(this);
        if (vts) vts->Release();
        if (s) s->Release();

        RestoreAllTaskbarsDwmAccent();
        g_connected = false;
        SignalEvt(evtRestored_);
        TapLog(L"TAP detached, taskbar restored");
    }

    void WatchHostExit() {
        TapLog(L"watch thread start tid=%lu", GetCurrentThreadId());
        while (!shuttingDown_.load()) {
            if (evtStop_) {
                if (WaitForSingleObject(evtStop_, 1500) == WAIT_OBJECT_0) break;
            } else {
                Sleep(1500);
            }
            if (shuttingDown_.load()) break;
            if (!HostProcessAlive()) {
                TapLog(L"host process gone, restoring");
                break;
            }
        }
        if (!shuttingDown_.load()) DetachAndRestore();
    }
};

static LRESULT CALLBACK SlotWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    UiThreadSlot* slot = (UiThreadSlot*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (!slot) return DefWindowProcW(hwnd, msg, wp, lp);
    if (msg == WM_APP_RESTORE) {
        if (slot->owner) slot->owner->RestoreSlotOnUiThread(slot);
        return 0;
    }
    if (msg == WM_APP_BOOTSTRAP) {
        if (slot->owner) slot->owner->BootstrapOnUiThread(slot);
        return 0;
    }
    return CallWindowProcW(slot->origProc, hwnd, msg, wp, lp);
}

// ---------- class factory & exports ----------

class TapFactory final : public IClassFactory {
public:
    LONG refCount_ = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IClassFactory)) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refCount_); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG c = InterlockedDecrement(&refCount_);
        if (c == 0) delete this;
        return (ULONG)c;
    }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppv) override {
        TapLog(L"CreateInstance outer=%p riid=%08X-%04X-%04X", (void*)pUnkOuter, riid.Data1, riid.Data2, riid.Data3);
        if (pUnkOuter) return CLASS_E_NOAGGREGATION;
        TapSite* site = new (std::nothrow) TapSite();
        if (!site) return E_OUTOFMEMORY;
        HRESULT hr = site->QueryInterface(riid, ppv);
        site->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL f) override {
        if (f) g_live.fetch_add(1); else g_live.fetch_sub(1);
        return S_OK;
    }
};

extern "C" HRESULT __stdcall DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    TapLog(L"DllGetClassObject rclsid=%08X-%04X-%04X riid=%08X-%04X-%04X", rclsid.Data1, rclsid.Data2, rclsid.Data3, riid.Data1, riid.Data2, riid.Data3);
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (IsEqualGUID(rclsid, CLSID_SeamBarTap)) {
        TapFactory* f = new (std::nothrow) TapFactory();
        if (!f) return E_OUTOFMEMORY;
        HRESULT hr = f->QueryInterface(riid, ppv);
        f->Release();
        TapLog(L"DllGetClassObject -> hr=0x%08X ppv=%p", (unsigned)hr, ppv ? *ppv : nullptr);
        return hr;
    }
    TapLog(L"DllGetClassObject CLSID mismatch");
    return CLASS_E_CLASSNOTAVAILABLE;
}

extern "C" HRESULT __stdcall DllCanUnloadNow() {
    return g_live.load() == 0 ? S_OK : S_FALSE;
}

// ---------- in-process XAML diagnostics bootstrap ----------
// The host injects this DLL into explorer.exe with SetWindowsHookEx(WH_CALLWNDPROC).
// Once resident, we connect the XAML diagnostics channel from inside explorer itself
// (proven approach; cross-process InitializeXamlDiagnosticsEx is unreliable).

static std::atomic<bool> g_installerStarted{ false };
static std::atomic<bool> g_installerRunning{ false };

static void StartInstallerThread();

extern "C" LRESULT CALLBACK SeamBarCallWndProc(int nCode, WPARAM wParam, LPARAM lParam) {
    // WH_CALLWNDPROC also serves as the re-trigger hook: a fresh poke after a failed
    // bootstrap starts another installer round (XAML diagnostics is stateful per process).
    if (!g_connected.load() && !g_installerRunning.load()) StartInstallerThread();
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

static HMODULE LoadFrameworkUdk() {
    wchar_t dir[MAX_PATH];
    if (GetWindowsDirectoryW(dir, MAX_PATH)) {
        std::wstring sysApps = std::wstring(dir) + L"\\SystemApps";
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((sysApps + L"\\Microsoft.WindowsAppRuntime.CBS*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            std::wstring found;
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
                std::wstring cand = sysApps + L"\\" + fd.cFileName + L"\\Microsoft.Internal.FrameworkUdk.dll";
                DWORD attr = GetFileAttributesW(cand.c_str());
                if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
                    found = cand;
                    break;
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
            if (!found.empty()) {
                HMODULE m = LoadLibraryW(found.c_str());
                if (m) return m;
            }
        }
    }
    return LoadLibraryExW(L"Microsoft.Internal.FrameworkUdk.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

static DWORD WINAPI InstallerThreadProc(LPVOID) {
    g_installerRunning = true;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    using InitFn = HRESULT(__stdcall*)(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, CLSID, LPCWSTR);

    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(g_hinst, self, MAX_PATH);

    struct Backend { const wchar_t* lib; const wchar_t* prefix; int first; HMODULE mod; InitFn init; };
    HMODULE winuiMod = LoadFrameworkUdk();
    HMODULE uapMod = LoadLibraryExW(L"Windows.UI.Xaml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!uapMod) uapMod = LoadLibraryW(L"Windows.UI.Xaml.dll");
    Backend backends[] = {
        { L"WinUI3", L"WinUIVisualDiagConnection", 0, winuiMod, winuiMod ? (InitFn)GetProcAddress(winuiMod, "InitializeXamlDiagnosticsEx") : nullptr },
        { L"UWP", L"VisualDiagConnection", 1, uapMod, uapMod ? (InitFn)GetProcAddress(uapMod, "InitializeXamlDiagnosticsEx") : nullptr },
    };
    TapLog(L"installer start tid=%lu winui=%p/%p uap=%p/%p self=%s", GetCurrentThreadId(),
           (void*)winuiMod, (void*)backends[0].init, (void*)uapMod, (void*)backends[1].init, self);

    bool connected = false;
    for (int b = 0; b < 2 && !connected; b++) {
        Backend& be = backends[b];
        if (!be.init) { TapLog(L"installer: backend %s unavailable", be.lib); continue; }
        for (int i = be.first; i < be.first + 64 && !connected; i++) {
            if (g_connected.load()) { connected = true; break; }
            wchar_t conn[64];
            swprintf_s(conn, L"%s%d", be.prefix, i);
            struct CallState { HRESULT hr = E_FAIL; HANDLE done = nullptr; };
            auto st = std::make_shared<CallState>();
            st->done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            std::wstring connStr(conn), dllStr(self);
            InitFn init = be.init;
            std::thread([st, connStr, dllStr, init]() {
                CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                st->hr = init(connStr.c_str(), GetCurrentProcessId(), L"", dllStr.c_str(),
                              CLSID_SeamBarTap, nullptr);
                SetEvent(st->done);
            }).detach();
            DWORD w = WaitForSingleObject(st->done, 4000);
            HRESULT hr = st->hr;
            CloseHandle(st->done);
            if (w != WAIT_OBJECT_0 || hr != S_OK) {
                TapLog(L"installer: %s wait=%lu hr=0x%08X", conn, w, (unsigned)hr);
            }
            if (w == WAIT_OBJECT_0 && hr == S_OK) {
                connected = true;
                TapLog(L"installer: connected via %s (%s)", be.lib, conn);
            }
        }
    }

    if (connected) {
        g_connected = true;
        // XAML will hold the TAP object; pin the module for the rest of the session.
        HMODULE selfMod = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           (LPCWSTR)&InstallerThreadProc, &selfMod);
    } else {
        TapLog(L"installer: gave up");
    }
    g_installerRunning = false;
    g_installerStarted = false; // allow a later poke to retry
    CoUninitialize();
    return 0;
}

static void StartInstallerThread() {
    bool expected = false;
    if (!g_installerStarted.compare_exchange_strong(expected, true)) return;
    HANDLE t = CreateThread(nullptr, 0, InstallerThreadProc, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
        g_hinst = hinst;
        wchar_t exe[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, exe, MAX_PATH)) {
            const wchar_t* base = wcsrchr(exe, L'\\');
            base = base ? base + 1 : exe;
            if (lstrcmpiW(base, L"explorer.exe") == 0 ||
                lstrcmpiW(base, L"StartMenuExperienceHost.exe") == 0 ||
                lstrcmpiW(base, L"ShellHost.exe") == 0) {
                StartInstallerThread();
            }
        }
    }
    return TRUE;
}
