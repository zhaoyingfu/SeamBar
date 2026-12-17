#include "Overlay.h"
#include <algorithm>
#include <cmath>
#include <cstring>

static const wchar_t* kOverlayClass = L"SeamBarOverlay";

LRESULT CALLBACK OverlayWindow::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool OverlayWindow::Create() {
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kOverlayClass;
        if (!RegisterClassExW(&wc)) return false;
        registered = true;
    }
    hwnd_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_TOPMOST,
        kOverlayClass, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    return hwnd_ != nullptr;
}

void OverlayWindow::Destroy() {
    Hide();
    ReleaseSurface();
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
}

void OverlayWindow::Show(HWND insertAfter) {
    if (!hwnd_) return;
    // 放到 insertAfter（任务栏窗口）之后 = 在任务栏窗口背后，借任务栏透明背景透出，不遮挡图标
    SetWindowPos(hwnd_, insertAfter, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    visible_ = true;
}

void OverlayWindow::Hide() {
    if (!hwnd_) return;
    if (visible_) {
        ShowWindow(hwnd_, SW_HIDE);
        visible_ = false;
    }
}

void OverlayWindow::EnsureZOrder(HWND insertAfter) {
    if (!hwnd_ || !visible_ || !insertAfter) return;
    SetWindowPos(hwnd_, insertAfter, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOREDRAW);
}

bool OverlayWindow::EnsureSurface(int w, int h) {
    if (bits_ && surfW_ == w && surfH_ == h) return true;
    ReleaseSurface();

    HDC screenDc = GetDC(nullptr);
    if (!screenDc) return false;
    BITMAPINFOHEADER bi{};
    bi.biSize = sizeof(bi);
    bi.biWidth = w;
    bi.biHeight = -h;
    bi.biPlanes = 1;
    bi.biBitCount = 32;
    void* bits = nullptr;
    dib_ = CreateDIBSection(screenDc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib_ || !bits) {
        ReleaseDC(nullptr, screenDc);
        ReleaseSurface();
        return false;
    }
    memDc_ = CreateCompatibleDC(screenDc);
    ReleaseDC(nullptr, screenDc);
    if (!memDc_) {
        ReleaseSurface();
        return false;
    }
    oldBmp_ = SelectObject(memDc_, dib_);
    bits_ = static_cast<BYTE*>(bits);
    surfW_ = w;
    surfH_ = h;
    return true;
}

void OverlayWindow::ReleaseSurface() {
    if (memDc_) {
        if (oldBmp_) SelectObject(memDc_, oldBmp_);
        DeleteDC(memDc_);
        memDc_ = nullptr;
        oldBmp_ = nullptr;
    }
    if (dib_) {
        DeleteObject(dib_);
        dib_ = nullptr;
    }
    bits_ = nullptr;
    surfW_ = 0;
    surfH_ = 0;
}

void OverlayWindow::Render(int x, int y, int w, int h, const BYTE* stripRgb, int zones, float progress, HWND insertAfter) {
    if (!hwnd_ || w <= 0 || h <= 0 || zones < 2) return;
    if (!EnsureSurface(w, h)) return;

    int a = (int)lroundf(std::clamp(progress, 0.0f, 1.0f) * 255.0f);
    if (a < 0) a = 0;
    if (a > 255) a = 255;

    const int stride = w * 4;
    BYTE* row = bits_;
    const float maxZ = (float)(zones - 1);
    const float invW = 1.0f / (float)std::max(1, w - 1);
    for (int px = 0; px < w; px++) {
        float fz = px * invW * maxZ;
        int z0 = (int)fz;
        int z1 = std::min(z0 + 1, zones - 1);
        float t = fz - (float)z0;
        int i0 = z0 * 3;
        int i1 = z1 * 3;
        float r = stripRgb[i0] + (stripRgb[i1] - stripRgb[i0]) * t;
        float g = stripRgb[i0 + 1] + (stripRgb[i1 + 1] - stripRgb[i0 + 1]) * t;
        float b = stripRgb[i0 + 2] + (stripRgb[i1 + 2] - stripRgb[i0 + 2]) * t;
        int o = px * 4;
        // premultiplied BGRA for Format32bppPArgb / ULW_ALPHA
        row[o + 0] = (BYTE)((b * a) / 255.0f + 0.5f);
        row[o + 1] = (BYTE)((g * a) / 255.0f + 0.5f);
        row[o + 2] = (BYTE)((r * a) / 255.0f + 0.5f);
        row[o + 3] = (BYTE)a;
    }
    for (int yy = 1; yy < h; yy++) {
        memcpy(bits_ + yy * stride, row, stride);
    }

    HDC screenDc = GetDC(nullptr);
    if (screenDc) {
        POINT ptDst{ x, y };
        SIZE sz{ w, h };
        POINT ptSrc{ 0, 0 };
        BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        UpdateLayeredWindow(hwnd_, screenDc, &ptDst, &sz, memDc_, &ptSrc, 0, &bf, ULW_ALPHA);
        ReleaseDC(nullptr, screenDc);
    }
    if (insertAfter) EnsureZOrder(insertAfter);
}
