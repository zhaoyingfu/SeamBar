#pragma once
#include <windows.h>

class OverlayWindow {
public:
    OverlayWindow() = default;
    ~OverlayWindow() { Destroy(); }

    bool Create();
    void Destroy();
    void Show(HWND insertAfter);
    void Hide();
    void EnsureZOrder(HWND insertAfter);
    void Render(int x, int y, int w, int h, const BYTE* stripRgb, int zones, float progress, HWND insertAfter);
    bool visible() const { return visible_; }
    HWND hwnd() const { return hwnd_; }

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    bool EnsureSurface(int w, int h);
    void ReleaseSurface();

    HWND hwnd_ = nullptr;
    HDC memDc_ = nullptr;
    HBITMAP dib_ = nullptr;
    HGDIOBJ oldBmp_ = nullptr;
    BYTE* bits_ = nullptr;
    int surfW_ = 0;
    int surfH_ = 0;
    bool visible_ = false;
};
