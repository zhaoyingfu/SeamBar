#pragma once
#include <windows.h>
#include <atomic>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include "Overlay.h"

static constexpr int kZones = 96;

struct BarState {
    HWND taskbar = nullptr;
    HMONITOR monitor = nullptr;
    RECT barRect{};
    bool isTopBar = false;
    OverlayWindow overlay;

    bool targetMaximized = false;
    HWND maxHwnd = nullptr;
    float curProgress = 0.0f;
    float targetProgress = 0.0f;

    BYTE dstStrip[kZones * 3]{};
    BYTE tmpStrip[kZones * 3]{};
    BYTE waitLast[kZones * 3]{};

    bool waitingLand = false;
    ULONGLONG waitStartMs = 0;
    int waitStableFrames = 0;
    ULONGLONG lastSampleMs = 0;

    HDC stripDC = nullptr;
    HBITMAP stripDib = nullptr;
    HGDIOBJ stripOld = nullptr;
    BYTE* stripBits = nullptr;
    int stripRawW = 0;
    std::vector<BYTE> rawBgra;
};

class TaskbarService {
public:
    static constexpr UINT WM_APP_EVENT = WM_APP + 1;

    TaskbarService();
    ~TaskbarService();

    void Start(HWND notifyWnd);
    void Shutdown();
    void SetEnabled(bool on);
    bool enabled() const { return enabled_.load(); }
    void OnTimer(UINT_PTR id);
    void OnWinEventPosted(DWORD evt);

private:
    static constexpr UINT_PTR kTimerAnim = 1;
    static constexpr UINT_PTR kTimerScan = 2;
    static constexpr UINT_PTR kTimerHouse = 3;

    static void CALLBACK WinEventProc(HWINEVENTHOOK hook, DWORD evt, HWND hwnd, LONG idObject, LONG idChild, DWORD tid, DWORD time);

    void InstallHooks();
    void UninstallHooks();
    void DiscoverTaskbars(bool applyAccent);
    void Evaluate(bool forceSample);
    void OnScanTick();
    void OnHousekeepTick();
    void OnAnimTick();
    void StartAnimTimer();
    void StopAnimTimer();
    void RenderBar(BarState& b);
    void RestoreBars();
    bool TrySampleSeamStrip(BarState& b, BYTE* outRgb, const BYTE* fallback);
    void InjectThreadProc();
    std::wstring StageTapDll();
    void ReleaseSampler(BarState& b);

    HWND notifyWnd_ = nullptr;
    std::atomic<bool> enabled_{ false };
    std::atomic<DWORD> injectedPid_{ 0 };
    std::atomic<bool> injectStop_{ false };
    std::thread injectThread_;
    HANDLE evtReady_ = nullptr;
    HANDLE evtHit_ = nullptr;
    HANDLE evtStop_ = nullptr;
    HANDLE evtRestored_ = nullptr;
    HANDLE injectWake_ = nullptr;
    std::vector<HANDLE> hooks_;
    std::unordered_map<HWND, BarState*> bars_;
    bool animTimerOn_ = false;
    HWND lastFgHwnd_ = nullptr;
    bool lastFgZoomed_ = false;
    ULONGLONG lastEventEvalMs_ = 0;
};
