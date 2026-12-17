#include "Service.h"
#include "Log.h"
#include "../Common/TapClsid.h"
#include <dwmapi.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#ifndef DWMWA_CLOAKED
#define DWMWA_CLOAKED 14
#endif

static TaskbarService* g_hookSvc = nullptr;

// ---------- small helpers ----------

struct AccentPolicy { int AccentState; DWORD AccentFlags; DWORD GradientColor; DWORD AnimationId; };
struct WindowCompositionAttributeData { int Attribute; PVOID Data; SIZE_T SizeOfData; };
typedef BOOL(WINAPI* SetWindowCompositionAttributeFn)(HWND, WindowCompositionAttributeData*);

static void ApplyAccent(HWND hwnd, int state, DWORD flags, DWORD abgr) {
    static SetWindowCompositionAttributeFn fn = nullptr;
    static bool looked = false;
    if (!looked) {
        looked = true;
        fn = (SetWindowCompositionAttributeFn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute");
    }
    if (!fn) return;
    AccentPolicy p{ state, flags, abgr, 0 };
    WindowCompositionAttributeData d{ 19, &p, sizeof(p) };
    fn(hwnd, &d);
}

static void RestoreTaskbarAccent(HWND taskbar) {
    ApplyAccent(taskbar, 0, 0, 0);
    SetWindowPos(taskbar, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    SendMessageTimeoutW(taskbar, WM_DWMCOMPOSITIONCHANGED, 0, 0, SMTO_ABORTIFHUNG, 500, nullptr);
    SendMessageTimeoutW(taskbar, WM_THEMECHANGED, 0, 0, SMTO_ABORTIFHUNG, 500, nullptr);
    SendMessageTimeoutW(taskbar, WM_SETTINGCHANGE, 0, (LPARAM)L"ImmersiveColorSet", SMTO_ABORTIFHUNG, 500, nullptr);
}

static double WindowScale(HWND hwnd) {
    static UINT(WINAPI * getDpi)(HWND) = nullptr;
    static bool looked = false;
    if (!looked) {
        looked = true;
        getDpi = (UINT(WINAPI*)(HWND))GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
    }
    UINT dpi = 96;
    if (getDpi) {
        UINT d = getDpi(hwnd);
        if (d >= 48) dpi = d;
    }
    return dpi / 96.0;
}

static bool IsIgnoredWindow(HWND h) {
    wchar_t cls[64];
    if (!GetClassNameW(h, cls, 64)) return false;
    if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
        wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
        wcscmp(cls, L"Windows.UI.Core.CoreWindow") == 0 || wcscmp(cls, L"SeamBarOverlay") == 0)
        return true;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0)
        return true;
    return false;
}

static void CalcStripDiff(const BYTE* a, const BYTE* b, int& meanDiff, int& maxDiff) {
    int sum = 0, mx = 0;
    for (int i = 0; i < kZones; i++) {
        int o = i * 3;
        int d = abs((int)a[o] - (int)b[o]) + abs((int)a[o + 1] - (int)b[o + 1]) + abs((int)a[o + 2] - (int)b[o + 2]);
        sum += d;
        if (d > mx) mx = d;
    }
    meanDiff = sum / kZones;
    maxDiff = mx;
}

static inline void Sort5(BYTE a[5]) {
    for (int i = 1; i < 5; i++) {
        BYTE v = a[i];
        int j = i - 1;
        while (j >= 0 && a[j] > v) { a[j + 1] = a[j]; j--; }
        a[j + 1] = v;
    }
}

// ---------- lifecycle ----------

TaskbarService::TaskbarService() {}

TaskbarService::~TaskbarService() {
    Shutdown();
}

void TaskbarService::Start(HWND notifyWnd) {
    notifyWnd_ = notifyWnd;
    evtReady_ = CreateEventW(nullptr, TRUE, FALSE, IMB_EVT_READY);
    evtHit_ = CreateEventW(nullptr, TRUE, FALSE, IMB_EVT_HIT);
    evtStop_ = CreateEventW(nullptr, TRUE, FALSE, IMB_EVT_STOP);
    evtRestored_ = CreateEventW(nullptr, TRUE, FALSE, IMB_EVT_RESTORED);
    injectWake_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ResetEvent(evtReady_);
    ResetEvent(evtHit_);
    ResetEvent(evtStop_);
    ResetEvent(evtRestored_);
    ResetEvent(injectWake_);
    injectStop_ = false;
    injectedPid_ = 0;
    enabled_ = true;

    InstallHooks();
    DiscoverTaskbars(true);
    Evaluate(true);
    SetTimer(notifyWnd_, kTimerScan, 180, nullptr);
    SetTimer(notifyWnd_, kTimerHouse, 1200, nullptr);
    injectThread_ = std::thread(&TaskbarService::InjectThreadProc, this);
    Log(L"started pid=%lu", GetCurrentProcessId());
}

void TaskbarService::Shutdown() {
    if (!notifyWnd_ && !injectThread_.joinable() && bars_.empty()) return;

    enabled_ = false;
    injectStop_ = true;
    if (injectWake_) SetEvent(injectWake_);
    if (injectThread_.joinable()) injectThread_.join();

    if (notifyWnd_) {
        KillTimer(notifyWnd_, kTimerAnim);
        KillTimer(notifyWnd_, kTimerScan);
        KillTimer(notifyWnd_, kTimerHouse);
    }
    animTimerOn_ = false;
    UninstallHooks();
    g_hookSvc = nullptr;

    bool had = injectedPid_.exchange(0) != 0;
    if (evtRestored_) ResetEvent(evtRestored_);
    if (evtStop_) SetEvent(evtStop_);
    if (had && evtRestored_) WaitForSingleObject(evtRestored_, 1500);

    for (auto& kv : bars_) {
        BarState* b = kv.second;
        b->overlay.Hide();
        if (IsWindow(b->taskbar)) RestoreTaskbarAccent(b->taskbar);
        ReleaseSampler(*b);
        b->overlay.Destroy();
        delete b;
    }
    bars_.clear();

    auto closeEvt = [](HANDLE& h) { if (h) { CloseHandle(h); h = nullptr; } };
    closeEvt(evtReady_);
    closeEvt(evtHit_);
    closeEvt(evtStop_);
    closeEvt(evtRestored_);
    closeEvt(injectWake_);
    notifyWnd_ = nullptr;
    Log(L"stopped");
}

void TaskbarService::SetEnabled(bool on) {
    if (on == enabled_.load()) return;
    if (on) {
        if (evtStop_) ResetEvent(evtStop_);
        injectedPid_ = 0;
        enabled_ = true;
        DiscoverTaskbars(true);
        Evaluate(true);
        Log(L"resumed");
    } else {
        enabled_ = false;
        bool had = injectedPid_.exchange(0) != 0;
        if (evtRestored_) ResetEvent(evtRestored_);
        if (evtStop_) SetEvent(evtStop_);
        if (had && evtRestored_) WaitForSingleObject(evtRestored_, 1500);
        StopAnimTimer();
        RestoreBars();
        Log(L"paused");
    }
}

void TaskbarService::RestoreBars() {
    for (auto& kv : bars_) {
        BarState& b = *kv.second;
        b.overlay.Hide();
        if (IsWindow(b.taskbar)) RestoreTaskbarAccent(b.taskbar);
        b.curProgress = 0.0f;
        b.targetProgress = 0.0f;
        b.targetMaximized = false;
        b.maxHwnd = nullptr;
        b.waitingLand = false;
        b.lastSampleMs = 0;
    }
}

void TaskbarService::OnTimer(UINT_PTR id) {
    if (!enabled_.load()) return;
    if (id == kTimerAnim) OnAnimTick();
    else if (id == kTimerScan) OnScanTick();
    else if (id == kTimerHouse) OnHousekeepTick();
}

void TaskbarService::OnWinEventPosted(DWORD evt) {
    if (!enabled_.load()) return;
    Evaluate(evt != EVENT_OBJECT_LOCATIONCHANGE);
}

void TaskbarService::StartAnimTimer() {
    if (!animTimerOn_ && notifyWnd_) {
        animTimerOn_ = true;
        SetTimer(notifyWnd_, kTimerAnim, 16, nullptr);
    }
}

void TaskbarService::StopAnimTimer() {
    if (animTimerOn_ && notifyWnd_) {
        animTimerOn_ = false;
        KillTimer(notifyWnd_, kTimerAnim);
    }
}

// ---------- WinEvent hooks ----------

void CALLBACK TaskbarService::WinEventProc(HWINEVENTHOOK, DWORD evt, HWND hwnd, LONG idObject, LONG idChild, DWORD, DWORD) {
    TaskbarService* self = g_hookSvc;
    if (!self || !self->enabled_.load()) return;
    if (idObject != 0 || idChild != 0) return;
    if (evt == EVENT_OBJECT_LOCATIONCHANGE) {
        HWND fg = GetForegroundWindow();
        bool zoomed = IsZoomed(hwnd) != FALSE;
        bool zoomStateChanged = (hwnd == fg && (hwnd != self->lastFgHwnd_ || zoomed != self->lastFgZoomed_));
        if (hwnd == fg) {
            self->lastFgHwnd_ = hwnd;
            self->lastFgZoomed_ = zoomed;
        }
        if (!zoomStateChanged) {
            ULONGLONG now = GetTickCount64();
            if (now - self->lastEventEvalMs_ < 60) return;
            if (hwnd != fg && !zoomed) return;
        }
    }
    self->lastEventEvalMs_ = GetTickCount64();
    PostMessageW(self->notifyWnd_, WM_APP_EVENT, (WPARAM)evt, 0);
}

void TaskbarService::InstallHooks() {
    UninstallHooks();
    g_hookSvc = this;
    DWORD flags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
    auto add = [&](DWORD lo, DWORD hi) {
        HWINEVENTHOOK h = SetWinEventHook(lo, hi, nullptr, WinEventProc, 0, 0, flags);
        if (h) hooks_.push_back((HANDLE)h);
    };
    add(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND);
    add(EVENT_SYSTEM_MOVESIZEEND, EVENT_SYSTEM_MOVESIZEEND);
    add(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND);
    add(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE);
    Log(L"hooks installed: %zu", hooks_.size());
}

void TaskbarService::UninstallHooks() {
    for (HANDLE h : hooks_) UnhookWinEvent((HWINEVENTHOOK)h);
    hooks_.clear();
}

// ---------- taskbars ----------

void TaskbarService::ReleaseSampler(BarState& b) {
    if (b.stripDC) {
        if (b.stripOld) SelectObject(b.stripDC, b.stripOld);
        DeleteDC(b.stripDC);
    }
    if (b.stripDib) DeleteObject(b.stripDib);
    b.stripDC = nullptr;
    b.stripDib = nullptr;
    b.stripOld = nullptr;
    b.stripBits = nullptr;
    b.stripRawW = 0;
    b.rawBgra.clear();
}

void TaskbarService::DiscoverTaskbars(bool applyAccent) {
    std::vector<HWND> found;
    if (HWND p = FindWindowW(L"Shell_TrayWnd", nullptr)) found.push_back(p);
    HWND sec = nullptr;
    int guard = 0;
    while (guard++ < 16) {
        sec = FindWindowExW(nullptr, sec, L"Shell_SecondaryTrayWnd", nullptr);
        if (!sec) break;
        found.push_back(sec);
    }

    for (auto it = bars_.begin(); it != bars_.end();) {
        HWND h = it->first;
        bool present = std::find(found.begin(), found.end(), h) != found.end();
        if (!present || !IsWindow(h)) {
            BarState* b = it->second;
            b->overlay.Hide();
            ReleaseSampler(*b);
            b->overlay.Destroy();
            delete b;
            it = bars_.erase(it);
        } else {
            ++it;
        }
    }

    for (HWND h : found) {
        BarState* b = nullptr;
        auto it = bars_.find(h);
        if (it != bars_.end()) b = it->second;
        if (!b) {
            b = new BarState();
            b->taskbar = h;
            b->overlay.Create();
            bars_[h] = b;
            Log(L"new taskbar hwnd=%p", (void*)h);
        }
        b->monitor = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
        if (GetWindowRect(h, &b->barRect)) {
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(b->monitor, &mi)) {
                int monH = mi.rcMonitor.bottom - mi.rcMonitor.top;
                b->isTopBar = (b->barRect.top - mi.rcMonitor.top) < monH / 2 &&
                              (b->barRect.bottom - b->barRect.top) < monH / 3;
            }
        }
        if (applyAccent && IsWindow(h)) ApplyAccent(h, 2, 2, 0x00000000);
    }
}

// ---------- state evaluation ----------

void TaskbarService::Evaluate(bool forceSample) {
    if (bars_.empty()) DiscoverTaskbars(true);
    if (bars_.empty()) return;

    std::unordered_map<HMONITOR, HWND> maxByMon;
    struct Ctx { std::unordered_map<HMONITOR, HWND>* map; } ctx{ &maxByMon };
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        Ctx* c = (Ctx*)lp;
        if (!IsWindowVisible(h) || IsIconic(h) || !IsZoomed(h)) return TRUE;
        if (IsIgnoredWindow(h)) return TRUE;
        HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
        if (mon && c->map->find(mon) == c->map->end()) (*c->map)[mon] = h;
        return TRUE;
    }, (LPARAM)&ctx);

    ULONGLONG now = GetTickCount64();
    bool needAnim = false;

    for (auto& kv : bars_) {
        BarState& b = *kv.second;
        auto mit = maxByMon.find(b.monitor);
        bool hasMax = mit != maxByMon.end();
        HWND maxH = hasMax ? mit->second : nullptr;
        bool stateChanged = hasMax != b.targetMaximized;
        b.targetMaximized = hasMax;
        b.maxHwnd = maxH;
        b.targetProgress = hasMax ? 1.0f : 0.0f;

        if (stateChanged && hasMax) {
            TrySampleSeamStrip(b, b.waitLast, nullptr);
            b.waitStartMs = now;
            b.waitStableFrames = 0;
            b.waitingLand = true;
            needAnim = true;
        } else if (!hasMax) {
            b.waitingLand = false;
        }

        if (hasMax && !b.waitingLand && !stateChanged) {
            if (forceSample || now - b.lastSampleMs >= 180) {
                b.lastSampleMs = now;
                if (TrySampleSeamStrip(b, b.tmpStrip, b.dstStrip)) {
                    int meanDiff = 0, maxDiff = 0;
                    CalcStripDiff(b.tmpStrip, b.dstStrip, meanDiff, maxDiff);
                    if (b.curProgress < 0.05f) {
                        memcpy(b.dstStrip, b.tmpStrip, sizeof(b.dstStrip));
                    } else if (meanDiff >= 18 || maxDiff >= 48) {
                        memcpy(b.dstStrip, b.tmpStrip, sizeof(b.dstStrip));
                        RenderBar(b);
                    } else if (meanDiff >= 2 || maxDiff >= 6) {
                        for (int i = 0; i < kZones * 3; i++) {
                            int cur = b.dstStrip[i], dst = b.tmpStrip[i];
                            int step = (dst - cur) / 2;
                            if (step == 0 && dst != cur) step = dst > cur ? 1 : -1;
                            b.dstStrip[i] = (BYTE)(cur + step);
                        }
                        RenderBar(b);
                    }
                }
            }
        }

        if (b.waitingLand || fabsf(b.curProgress - b.targetProgress) > 0.002f) needAnim = true;
    }

    if (needAnim) StartAnimTimer();
}

void TaskbarService::OnScanTick() {
    Evaluate(false);
}

void TaskbarService::OnHousekeepTick() {
    DiscoverTaskbars(true);
    for (auto& kv : bars_) {
        BarState& b = *kv.second;
        if (b.overlay.visible()) b.overlay.EnsureZOrder(b.taskbar);
    }
}

// ---------- seam sampling ----------

bool TaskbarService::TrySampleSeamStrip(BarState& b, BYTE* outRgb, const BYTE* fallback) {
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(b.monitor, &mi)) return false;
    int bw = b.barRect.right - b.barRect.left;
    int monH = mi.rcMonitor.bottom - mi.rcMonitor.top;
    if (bw < 100 || monH < 200) return false;

    int sampleY = b.isTopBar ? std::min(mi.rcMonitor.bottom - 2, b.barRect.bottom + 2)
                             : std::max(mi.rcMonitor.top + 2, b.barRect.top - 2);

    HDC screenDc = GetDC(nullptr);
    if (!screenDc) return false;

    if (b.stripRawW != bw || !b.stripDC || !b.stripBits) {
        ReleaseSampler(b);
        BITMAPINFOHEADER bi{};
        bi.biSize = sizeof(bi);
        bi.biWidth = bw;
        bi.biHeight = -1;
        bi.biPlanes = 1;
        bi.biBitCount = 32;
        void* bits = nullptr;
        b.stripDib = CreateDIBSection(screenDc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!b.stripDib || !bits) {
            ReleaseDC(nullptr, screenDc);
            ReleaseSampler(b);
            return false;
        }
        b.stripDC = CreateCompatibleDC(screenDc);
        if (!b.stripDC) {
            ReleaseDC(nullptr, screenDc);
            ReleaseSampler(b);
            return false;
        }
        b.stripOld = SelectObject(b.stripDC, b.stripDib);
        b.stripBits = static_cast<BYTE*>(bits);
        b.stripRawW = bw;
        b.rawBgra.resize((size_t)bw * 4);
    }

    BOOL ok = BitBlt(b.stripDC, 0, 0, bw, 1, screenDc, b.barRect.left, sampleY, SRCCOPY);
    if (ok) memcpy(b.rawBgra.data(), b.stripBits, (size_t)bw * 4);
    ReleaseDC(nullptr, screenDc);
    if (!ok) return false;

    const BYTE* raw = b.rawBgra.data();
    int maxPx = bw - 5;
    int minPx = std::min(4, maxPx);
    for (int z = 0; z < kZones; z++) {
        double zx0 = z * (double)bw / kZones;
        double zx1 = (z + 1) * (double)bw / kZones;
        BYTE sr[5], sg[5], sb[5];
        for (int k = 0; k < 5; k++) {
            int px = (int)(zx0 + (k + 0.5) * (zx1 - zx0) / 5.0);
            px = std::max(minPx, std::min(maxPx, px));
            int off = px * 4;
            sb[k] = raw[off];
            sg[k] = raw[off + 1];
            sr[k] = raw[off + 2];
        }
        Sort5(sr);
        Sort5(sg);
        Sort5(sb);
        outRgb[z * 3 + 0] = sr[2];
        outRgb[z * 3 + 1] = sg[2];
        outRgb[z * 3 + 2] = sb[2];
    }

    if (fallback) {
        double sc = WindowScale(b.taskbar);
        int hoverHalfW = (int)llround(56 * sc);
        POINT cur{};
        bool hasCur = GetCursorPos(&cur) != FALSE;
        bool cursorOnCaption = hasCur && abs(cur.y - sampleY) <= hoverHalfW &&
                               cur.x >= b.barRect.left && cur.x <= b.barRect.right;

        long long otherDiffSum = 0;
        int otherCount = 0;
        for (int z = 0; z < kZones; z++) {
            int centerX = b.barRect.left + (int)((z + 0.5) * (double)bw / kZones);
            if (!cursorOnCaption || abs(centerX - cur.x) > hoverHalfW) {
                int o = z * 3;
                otherDiffSum += abs((int)outRgb[o] - (int)fallback[o]) +
                                abs((int)outRgb[o + 1] - (int)fallback[o + 1]) +
                                abs((int)outRgb[o + 2] - (int)fallback[o + 2]);
                otherCount++;
            }
        }
        if (cursorOnCaption && otherCount > 0 && (otherDiffSum / otherCount) < 12) {
            for (int z = 0; z < kZones; z++) {
                int centerX = b.barRect.left + (int)((z + 0.5) * (double)bw / kZones);
                if (abs(centerX - cur.x) <= hoverHalfW) {
                    int o = z * 3;
                    outRgb[o] = fallback[o];
                    outRgb[o + 1] = fallback[o + 1];
                    outRgb[o + 2] = fallback[o + 2];
                }
            }
        }

        int btnSpanPx = (int)llround(152 * sc);
        int btnZones = std::clamp((int)ceil(btnSpanPx * (double)kZones / bw), 2, kZones / 4);
        int refZone = std::max(0, kZones - 1 - btnZones);
        int ro = refZone * 3;
        for (int z = refZone + 1; z < kZones; z++) {
            int o = z * 3;
            int d = abs((int)outRgb[o] - (int)outRgb[ro]) +
                    abs((int)outRgb[o + 1] - (int)outRgb[ro + 1]) +
                    abs((int)outRgb[o + 2] - (int)outRgb[ro + 2]);
            if (d >= 22) {
                outRgb[o] = outRgb[ro];
                outRgb[o + 1] = outRgb[ro + 1];
                outRgb[o + 2] = outRgb[ro + 2];
            }
        }
    }

    for (int z = 1; z < kZones - 1; z++) {
        int o = z * 3, l = o - 3, r = o + 3;
        int dL = abs((int)outRgb[o] - (int)outRgb[l]) +
                 abs((int)outRgb[o + 1] - (int)outRgb[l + 1]) +
                 abs((int)outRgb[o + 2] - (int)outRgb[l + 2]);
        int dR = abs((int)outRgb[o] - (int)outRgb[r]) +
                 abs((int)outRgb[o + 1] - (int)outRgb[r + 1]) +
                 abs((int)outRgb[o + 2] - (int)outRgb[r + 2]);
        if (dL < 16 && dR < 16) {
            outRgb[o] = (BYTE)((outRgb[l] + outRgb[o] * 2 + outRgb[r] + 2) >> 2);
            outRgb[o + 1] = (BYTE)((outRgb[l + 1] + outRgb[o + 1] * 2 + outRgb[r + 1] + 2) >> 2);
            outRgb[o + 2] = (BYTE)((outRgb[l + 2] + outRgb[o + 2] * 2 + outRgb[r + 2] + 2) >> 2);
        }
    }
    return true;
}

// ---------- animation & rendering ----------

void TaskbarService::RenderBar(BarState& b) {
    float p = std::clamp(b.curProgress, 0.0f, 1.0f);
    if (p <= 0.004f) {
        if (b.overlay.visible()) b.overlay.Hide();
        return;
    }
    int bw = b.barRect.right - b.barRect.left;
    int bh = b.barRect.bottom - b.barRect.top;
    if (bw < 100 || bh < 16) return;
    const int seamOverlap = 1;
    int outY = b.isTopBar ? b.barRect.top : (b.barRect.top - seamOverlap);
    int outH = bh + seamOverlap;
    if (!b.overlay.visible()) b.overlay.Show(b.taskbar);
    b.overlay.Render(b.barRect.left, outY, bw, outH, b.dstStrip, kZones, p, b.taskbar);
}

void TaskbarService::OnAnimTick() {
    ULONGLONG now = GetTickCount64();
    bool anyMoving = false;
    for (auto& kv : bars_) {
        BarState& b = *kv.second;

        if (b.waitingLand && b.targetMaximized) {
            ULONGLONG elapsed = now - b.waitStartMs;
            bool sampled = TrySampleSeamStrip(b, b.tmpStrip, nullptr);
            bool landed = false;
            if (sampled) {
                int meanPrev = 0, maxPrev = 0;
                CalcStripDiff(b.tmpStrip, b.waitLast, meanPrev, maxPrev);
                if (meanPrev <= 3 && maxPrev <= 10) b.waitStableFrames++;
                else b.waitStableFrames = 0;
                memcpy(b.waitLast, b.tmpStrip, sizeof(b.waitLast));
                if ((elapsed >= 250 && b.waitStableFrames >= 2) || elapsed >= 380) landed = true;
            } else if (elapsed >= 300) {
                landed = true;
            }
            if (!landed) {
                anyMoving = true;
                continue;
            }
            b.waitingLand = false;
            memcpy(b.dstStrip, b.waitLast, sizeof(b.dstStrip));
            b.lastSampleMs = now;
            Log(L"landed after %llums", (unsigned long long)elapsed);
        }

        float dp = b.targetProgress - b.curProgress;
        float pStep = dp > 0 ? 0.08f : 0.10f;
        if (fabsf(dp) <= pStep) {
            b.curProgress = b.targetProgress;
        } else {
            b.curProgress += (dp > 0 ? pStep : -pStep);
            anyMoving = true;
        }
        RenderBar(b);
    }
    if (!anyMoving) StopAnimTimer();
}

// ---------- TAP staging & injection ----------

std::wstring TaskbarService::StageTapDll() {
    HMODULE mod = GetModuleHandleW(nullptr);
    HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(100), RT_RCDATA);
    if (!res) {
        Log(L"embedded TAP resource missing");
        return L"";
    }
    DWORD size = SizeofResource(mod, res);
    HGLOBAL hg = LoadResource(mod, res);
    const BYTE* data = hg ? static_cast<const BYTE*>(LockResource(hg)) : nullptr;
    if (!data || size == 0) return L"";

    ULONGLONG hash = 1469598103934665603ULL;
    for (DWORD i = 0; i < size; i++) {
        hash ^= data[i];
        hash *= 1099511628211ULL;
    }

    wchar_t dir[MAX_PATH];
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH) == 0) return L"";
    std::wstring base = std::wstring(dir) + L"\\SeamBar";
    CreateDirectoryW(base.c_str(), nullptr);

    wchar_t name[96];
    swprintf_s(name, L"\\tap_%016llX.dll", hash);
    std::wstring path = base + name;

    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) {
            Log(L"create tap dll failed err=%lu", GetLastError());
            return L"";
        }
        DWORD written = 0;
        BOOL ok = WriteFile(f, data, size, &written, nullptr);
        CloseHandle(f);
        if (!ok || written != size) {
            DeleteFileW(path.c_str());
            Log(L"write tap dll failed");
            return L"";
        }
    }
    return path;
}

void TaskbarService::InjectThreadProc() {
    std::wstring tapDll;
    HMODULE hookMod = nullptr;
    HHOOK hook = nullptr;
    ULONGLONG retryAt = 0;

    while (!injectStop_.load()) {
        WaitForSingleObject(injectWake_, 150);
        if (injectStop_.load()) break;
        if (!enabled_.load()) continue;

        HWND primary = FindWindowW(L"Shell_TrayWnd", nullptr);
        if (!primary) continue;
        DWORD pid = 0;
        DWORD tid = GetWindowThreadProcessId(primary, &pid);
        if (!pid || !tid) continue;

        if (injectedPid_.load() == pid) {
            if (hook) { UnhookWindowsHookEx(hook); hook = nullptr; }
            continue;
        }

        ULONGLONG now = GetTickCount64();
        if (now < retryAt) continue;

        if (tapDll.empty()) {
            tapDll = StageTapDll();
            if (tapDll.empty()) {
                retryAt = now + 8000;
                continue;
            }
            Log(L"TAP staged at %s", tapDll.c_str());
        }

        if (!hookMod) {
            hookMod = LoadLibraryW(tapDll.c_str());
            if (!hookMod) {
                Log(L"load TAP module failed err=%lu", GetLastError());
                retryAt = now + 8000;
                continue;
            }
        }
        auto hookProc = (HOOKPROC)GetProcAddress(hookMod, "SeamBarCallWndProc");
        if (!hookProc) {
            Log(L"TAP hook export missing");
            retryAt = now + 60000;
            continue;
        }

        if (hook) { UnhookWindowsHookEx(hook); hook = nullptr; }
        ResetEvent(evtReady_);
        ResetEvent(evtHit_);

        Log(L"hooking explorer pid=%lu tid=%lu", pid, tid);
        hook = SetWindowsHookExW(WH_CALLWNDPROC, hookProc, hookMod, tid);
        if (!hook) {
            Log(L"SetWindowsHookEx failed err=%lu", GetLastError());
            retryAt = GetTickCount64() + 15000;
            continue;
        }

        // WH_CALLWNDPROC fires on dispatched sent messages; poke the taskbar to load the DLL.
        SendMessageTimeoutW(primary, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 1000, nullptr);

        // The in-explorer bootstrap connects the XAML diagnostics channel itself.
        DWORD wr = WAIT_TIMEOUT;
        ULONGLONG waitStart = GetTickCount64();
        while (!injectStop_.load() && enabled_.load() && (GetTickCount64() - waitStart) < 60000) {
            if (WaitForSingleObject(evtReady_, 200) == WAIT_OBJECT_0) { wr = WAIT_OBJECT_0; break; }
        }
        if (injectStop_.load() || !enabled_.load()) {
            UnhookWindowsHookEx(hook);
            hook = nullptr;
            continue;
        }
        if (wr == WAIT_OBJECT_0) {
            injectedPid_ = pid;
            if (WaitForSingleObject(evtHit_, 1500) == WAIT_OBJECT_0) {
                Log(L"TAP injected into explorer pid=%lu (nodes hidden)", pid);
            } else {
                Log(L"TAP ready in explorer pid=%lu (no BackgroundFill seen yet)", pid);
            }
            // XAML diagnostics pins the DLL once connected; the hook is no longer needed.
            UnhookWindowsHookEx(hook);
            hook = nullptr;
        } else {
            Log(L"TAP ready timeout (pid=%lu), retry in 15s", pid);
            UnhookWindowsHookEx(hook);
            hook = nullptr;
            retryAt = GetTickCount64() + 15000;
        }
    }

    if (hook) UnhookWindowsHookEx(hook);
    if (hookMod) FreeLibrary(hookMod);
    Log(L"inject thread exit");
}
