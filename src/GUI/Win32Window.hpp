#pragma once

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <windowsx.h>
#include <objbase.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "MainComponent.hpp"

namespace sfs {

// Native Win32 performance UI. Drawing is double-buffered and all controls
// stay on the UI thread; audio commands are forwarded through the callbacks.
class Win32Window {
public:
    Win32Window() = default;
    ~Win32Window() { destroy(); }

    bool create(const std::string&, int clientWidth, int clientHeight,
                MainComponent* component) {
        component_ = component;
        width_ = clientWidth;
        height_ = clientHeight;

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
        wc.lpfnWndProc = WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = L"ASFI_Piano_Performance_Window";
        wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        RegisterClassExW(&wc);

        constexpr DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
        RECT bounds{0, 0, clientWidth, clientHeight};
        AdjustWindowRectEx(&bounds, style, FALSE, 0);
        const int outerWidth = bounds.right - bounds.left;
        const int outerHeight = bounds.bottom - bounds.top;

        hwnd_ = CreateWindowExW(
            0, wc.lpszClassName, L"ASFI  |  Acoustic Piano Instrument",
            style, CW_USEDEFAULT, CW_USEDEFAULT, outerWidth, outerHeight,
            nullptr, nullptr, wc.hInstance, this);
        if (!hwnd_) return false;

        SetWindowLongPtrW(hwnd_, GWLP_USERDATA,
                          reinterpret_cast<LONG_PTR>(this));
        ShowWindow(hwnd_, SW_SHOW);
        UpdateWindow(hwnd_);
        return true;
    }

    void destroy() {
        releaseAllInputNotes_();
        if (hwnd_) {
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
    }

    bool processMessages() {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return false;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return true;
    }

    void requestRedraw() {
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    }

    HWND hwnd() const noexcept { return hwnd_; }

    using NoteFn = std::function<void(int note, float velocity)>;
    using NoteOffFn = std::function<void(int note)>;
    using SustainFn = std::function<void(float amount)>;
    using MeasureFn = std::function<void(const std::string& path)>;
    using CancelMeasureFn = std::function<void()>;

    void setNoteOnCallback(NoteFn cb) { noteOnCb_ = std::move(cb); }
    void setNoteOffCallback(NoteOffFn cb) { noteOffCb_ = std::move(cb); }
    void setSustainCallback(SustainFn cb) { sustainCb_ = std::move(cb); }
    void setMeasureCallback(MeasureFn cb) { measureCb_ = std::move(cb); }
    void setCancelMeasureCallback(CancelMeasureFn cb) {
        cancelMeasureCb_ = std::move(cb);
    }

private:
    enum class Tab { Play = 0, Sound = 1, Measure = 2 };
    struct Hit {
        RECT rect{};
        int value = -1;
    };

    static constexpr COLORREF kBackground = RGB(12, 17, 28);
    static constexpr COLORREF kSurface = RGB(21, 29, 44);
    static constexpr COLORREF kSurfaceRaised = RGB(29, 40, 59);
    static constexpr COLORREF kSurfaceHover = RGB(39, 53, 76);
    static constexpr COLORREF kBorder = RGB(47, 63, 85);
    static constexpr COLORREF kText = RGB(239, 244, 251);
    static constexpr COLORREF kMuted = RGB(145, 163, 187);
    static constexpr COLORREF kAccent = RGB(58, 213, 184);
    static constexpr COLORREF kAccentBlue = RGB(99, 162, 247);
    static constexpr COLORREF kWarning = RGB(245, 181, 91);

    static RECT rect(int left, int top, int right, int bottom) {
        return RECT{left, top, right, bottom};
    }

    static bool contains(const RECT& r, int x, int y) noexcept {
        return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
    }

    static void roundedFill(HDC dc, const RECT& r, COLORREF color,
                            int radius = 12, COLORREF outline = CLR_INVALID) {
        HBRUSH brush = CreateSolidBrush(color);
        HPEN pen = CreatePen(PS_SOLID, 1,
            outline == CLR_INVALID ? color : outline);
        HGDIOBJ oldBrush = SelectObject(dc, brush);
        HGDIOBJ oldPen = SelectObject(dc, pen);
        RoundRect(dc, r.left, r.top, r.right, r.bottom,
                  radius * 2, radius * 2);
        SelectObject(dc, oldBrush);
        SelectObject(dc, oldPen);
        DeleteObject(brush);
        DeleteObject(pen);
    }

    static void line(HDC dc, int x1, int y1, int x2, int y2,
                     COLORREF color, int thickness = 1) {
        HPEN pen = CreatePen(PS_SOLID, thickness, color);
        HGDIOBJ old = SelectObject(dc, pen);
        MoveToEx(dc, x1, y1, nullptr);
        LineTo(dc, x2, y2);
        SelectObject(dc, old);
        DeleteObject(pen);
    }

    static void drawText(HDC dc, const std::wstring& value, RECT area,
                         int size, COLORREF color, bool bold = false,
                         UINT flags = DT_LEFT | DT_VCENTER | DT_SINGLELINE |
                                      DT_END_ELLIPSIS) {
        HFONT font = CreateFontW(
            -size, 0, 0, 0, bold ? FW_SEMIBOLD : FW_NORMAL,
            FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
            CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH,
            L"Segoe UI");
        HGDIOBJ old = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, color);
        DrawTextW(dc, value.c_str(), -1, &area, flags);
        SelectObject(dc, old);
        DeleteObject(font);
    }

    static std::wstring toWide(const std::string& value) {
        if (value.empty()) return {};
        const int count = MultiByteToWideChar(
            CP_UTF8, 0, value.c_str(), -1, nullptr, 0);
        if (count <= 1) return {};
        std::wstring result(static_cast<size_t>(count), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1,
                            result.data(), count);
        result.resize(static_cast<size_t>(count - 1));
        return result;
    }

    static std::wstring valueText(const GuiParameter& p) {
        std::wstring value = std::to_wstring(p.currentValue);
        while (!value.empty() && value.back() == L'0') value.pop_back();
        if (!value.empty() && value.back() == L'.') value.pop_back();
        if (value.empty() || value == L"-") value = L"0";
        if (!p.unit.empty()) value += L" " + toWide(p.unit);
        return value;
    }

    static bool isBlackKey(int note) noexcept {
        switch (note % 12) {
            case 1: case 3: case 6: case 8: case 10: return true;
            default: return false;
        }
    }

    static std::wstring noteName(int note) {
        static constexpr const wchar_t* names[12] = {
            L"C", L"C#", L"D", L"D#", L"E", L"F",
            L"F#", L"G", L"G#", L"A", L"A#", L"B"
        };
        const int normalized = ((note % 12) + 12) % 12;
        return std::wstring(names[normalized]) +
               std::to_wstring(note / 12 - 1);
    }

    static void drawCard(HDC dc, const RECT& area,
                         COLORREF fill = kSurface) {
        RECT shadow = area;
        OffsetRect(&shadow, 0, 3);
        roundedFill(dc, shadow, RGB(8, 12, 21), 14);
        roundedFill(dc, area, fill, 14, kBorder);
    }

    static void drawMeter(HDC dc, RECT area, float amount,
                          COLORREF fill = kAccent) {
        roundedFill(dc, area, RGB(39, 51, 70), 5);
        const float value = clamp(amount, 0.0f, 1.0f);
        if (value <= 0.001f) return;
        RECT active = area;
        active.right = active.left + std::max(
            3, static_cast<int>((active.right - active.left) * value));
        roundedFill(dc, active, fill, 5);
    }

    static bool isMeasureActive(MeasurementStudioState::Phase phase) {
        return phase == MeasurementStudioState::Phase::SelectingLibrary ||
               phase == MeasurementStudioState::Phase::Mapping ||
               phase == MeasurementStudioState::Phase::Analyzing ||
               phase == MeasurementStudioState::Phase::SavingProfile;
    }

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT message,
                                    WPARAM wParam, LPARAM lParam) {
        Win32Window* self = reinterpret_cast<Win32Window*>(
            GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_CREATE) {
            const auto* create =
                reinterpret_cast<const CREATESTRUCTW*>(lParam);
            self = static_cast<Win32Window*>(create->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                              reinterpret_cast<LONG_PTR>(self));
        }
        if (!self) return DefWindowProcW(hwnd, message, wParam, lParam);

        switch (message) {
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT:
                self->onPaint();
                return 0;
            case WM_SIZE:
                self->width_ = LOWORD(lParam);
                self->height_ = HIWORD(lParam);
                self->requestRedraw();
                return 0;
            case WM_GETMINMAXINFO: {
                auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
                info->ptMinTrackSize.x = 1040;
                info->ptMinTrackSize.y = 700;
                return 0;
            }
            case WM_LBUTTONDOWN:
                SetCapture(hwnd);
                self->onMouseDown(GET_X_LPARAM(lParam),
                                  GET_Y_LPARAM(lParam));
                return 0;
            case WM_LBUTTONUP:
                self->onMouseUp();
                if (GetCapture() == hwnd) ReleaseCapture();
                return 0;
            case WM_MOUSEMOVE:
                self->onMouseMove(GET_X_LPARAM(lParam),
                                  GET_Y_LPARAM(lParam));
                return 0;
            case WM_MOUSEWHEEL:
                self->shiftKeyboardOctave(GET_WHEEL_DELTA_WPARAM(wParam) > 0
                                              ? 1 : -1);
                return 0;
            case WM_KEYDOWN:
                self->onKeyDown(static_cast<int>(wParam),
                    (static_cast<uint64_t>(lParam) & (1ull << 30)) != 0);
                return 0;
            case WM_KEYUP:
                self->onKeyUp(static_cast<int>(wParam));
                return 0;
            case WM_KILLFOCUS:
                self->releaseAllInputNotes_();
                return 0;
            case WM_ACTIVATEAPP:
                if (!wParam) self->releaseAllInputNotes_();
                return 0;
            case WM_DESTROY:
                self->releaseAllInputNotes_();
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    void onPaint() {
        PAINTSTRUCT paint{};
        HDC target = BeginPaint(hwnd_, &paint);
        RECT client{};
        GetClientRect(hwnd_, &client);

        HDC buffer = CreateCompatibleDC(target);
        HBITMAP bitmap = CreateCompatibleBitmap(
            target, static_cast<int>(std::max<LONG>(1, client.right)),
            static_cast<int>(std::max<LONG>(1, client.bottom)));
        HGDIOBJ oldBitmap = SelectObject(buffer, bitmap);

        HBRUSH background = CreateSolidBrush(kBackground);
        FillRect(buffer, &client, background);
        DeleteObject(background);

        if (component_) drawInterface(buffer, client);
        BitBlt(target, 0, 0, client.right, client.bottom,
               buffer, 0, 0, SRCCOPY);

        SelectObject(buffer, oldBitmap);
        DeleteObject(bitmap);
        DeleteDC(buffer);
        EndPaint(hwnd_, &paint);
    }

    void drawInterface(HDC dc, const RECT& client) {
        paramHitRects_.clear();
        keyHitRects_.clear();
        const int w = client.right;
        const int h = client.bottom;

        drawHeader(dc, w);
        drawTabs(dc, w);

        const int top = 146;
        const int bottom = h - 42;
        switch (activeTab_) {
            case Tab::Play: drawPlayPage(dc, w, top, bottom); break;
            case Tab::Sound: drawSoundPage(dc, w, top, bottom); break;
            case Tab::Measure: drawMeasurePage(dc, w, top, bottom); break;
        }
        drawFooter(dc, w, h);
    }

    void drawHeader(HDC dc, int width) {
        RECT header = rect(0, 0, width, 74);
        roundedFill(dc, header, RGB(17, 24, 38), 0);
        line(dc, 0, 73, width, 73, kBorder);

        roundedFill(dc, rect(24, 16, 66, 58), RGB(34, 66, 78), 11);
        drawText(dc, L"A", rect(24, 14, 66, 57), 25, kAccent, true,
                 DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        drawText(dc, L"ASFI", rect(82, 11, 180, 43), 23, kText, true);
        drawText(dc, L"ACOUSTIC PIANO  /  SAMPLE-FREE ENGINE",
                 rect(84, 39, 430, 63), 10, kMuted, true);

        const int chipW = 205;
        const int right = width - 22;
        drawStatusChip(dc, rect(right - chipW, 17, right, 58),
                       L"MIDI INPUT", toWide(component_->midiDeviceName),
                       kAccentBlue);
        drawStatusChip(dc, rect(right - chipW * 2 - 12, 17,
                                right - chipW - 12, 58),
                       L"AUDIO OUTPUT", toWide(component_->audioDeviceName),
                       component_->audioDeviceName.find("Offline") !=
                               std::string::npos
                           ? kWarning : kAccent);
    }

    void drawStatusChip(HDC dc, RECT area, const std::wstring& title,
                        const std::wstring& value, COLORREF dot) {
        roundedFill(dc, area, kSurface, 9, kBorder);
        roundedFill(dc, rect(area.left + 11, area.top + 14,
                             area.left + 18, area.top + 21), dot, 4);
        drawText(dc, title,
                 rect(area.left + 27, area.top + 5, area.right - 8,
                      area.top + 21),
                 9, kMuted, true);
        drawText(dc, value,
                 rect(area.left + 27, area.top + 20, area.right - 8,
                      area.bottom - 4),
                 11, kText, true);
    }

    void drawTabs(HDC dc, int width) {
        const int x0 = 24;
        const int y0 = 88;
        const int tabW = 152;
        const int gap = 8;
        const std::array<std::wstring, 3> names{
            L"PLAY", L"SOUND", L"MEASUREMENT"
        };
        const std::array<std::wstring, 3> hints{
            L"F1", L"F2", L"F3"
        };
        for (int i = 0; i < 3; ++i) {
            RECT area = rect(x0 + i * (tabW + gap), y0,
                             x0 + i * (tabW + gap) + tabW, y0 + 42);
            tabRects_[static_cast<size_t>(i)] = area;
            const bool active = static_cast<int>(activeTab_) == i;
            roundedFill(dc, area, active ? RGB(31, 69, 75) : kSurface,
                        9, active ? RGB(56, 139, 132) : kBorder);
            drawText(dc, names[static_cast<size_t>(i)],
                     rect(area.left + 14, area.top + 1,
                          area.right - 42, area.bottom - 1),
                     11, active ? kAccent : kMuted, true);
            drawText(dc, hints[static_cast<size_t>(i)],
                     rect(area.right - 36, area.top + 1,
                          area.right - 10, area.bottom - 1),
                     9, kMuted, true, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        }
        drawText(dc, L"Performance workspace",
                 rect(width - 280, y0, width - 24, y0 + 42),
                 11, kMuted, false, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    }

    void drawFooter(HDC dc, int width, int height) {
        line(dc, 0, height - 34, width, height - 34, kBorder);
        drawText(dc, L"ASFI  |  WINDOWS AUDIO ENGINE",
                 rect(24, height - 31, 340, height - 4), 9, kMuted, true);
        drawText(dc, L"PC KEYS: Z S X D C V G B H N J M  /  Q 2 W 3 E R 5 T 6 Y 7 U  /  SPACE: SUSTAIN",
                 rect(355, height - 31, width - 300, height - 4),
                 9, kMuted);
        drawText(dc, toWide(component_->statusText),
                 rect(width - 286, height - 31, width - 22, height - 4),
                 9, kAccent, true, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    }

    void drawPageHeading(HDC dc, const std::wstring& title,
                         const std::wstring& subtitle) {
        drawText(dc, title, rect(26, 146, 760, 179), 23, kText, true);
        drawText(dc, subtitle, rect(28, 179, 900, 201), 11, kMuted);
    }

    void drawStatCard(HDC dc, RECT area, const std::wstring& label,
                      const std::wstring& value, const std::wstring& detail,
                      float meter, COLORREF accent) {
        drawCard(dc, area);
        drawText(dc, label,
                 rect(area.left + 16, area.top + 10, area.right - 14,
                      area.top + 30),
                 9, kMuted, true);
        drawText(dc, value,
                 rect(area.left + 16, area.top + 29, area.right - 14,
                      area.top + 59),
                 20, kText, true);
        drawText(dc, detail,
                 rect(area.left + 16, area.bottom - 23, area.right - 14,
                      area.bottom - 5),
                 9, kMuted);
        drawMeter(dc, rect(area.left + 16, area.bottom - 8,
                           area.right - 16, area.bottom - 4), meter, accent);
    }

    void drawPlayPage(HDC dc, int width, int top, int bottom) {
        drawPageHeading(dc, L"Performance",
                        L"Play naturally, shape the tone, and keep your instrument at a glance.");

        const int margin = 24;
        const int gap = 14;
        const int cardW = (width - margin * 2 - gap * 2) / 3;
        const int statsTop = top + 58;
        const int statsBottom = statsTop + 86;
        drawStatCard(dc, rect(margin, statsTop, margin + cardW, statsBottom),
                     L"ACTIVE VOICES",
                     std::to_wstring(component_->activeVoices) + L" / " +
                         std::to_wstring(component_->polyphonySetting),
                     L"Polyphony in use",
                     component_->polyphonySetting > 0
                         ? static_cast<float>(component_->activeVoices) /
                               component_->polyphonySetting : 0.0f,
                     kAccent);
        drawStatCard(dc, rect(margin + cardW + gap, statsTop,
                              margin + (cardW + gap) + cardW, statsBottom),
                     L"CPU LOAD",
                     std::to_wstring(static_cast<int>(
                         component_->cpuUsage * 100.0f)) + L"%",
                     L"Audio callback load",
                     component_->cpuUsage, kAccentBlue);
        const auto& meter = component_->meters()[0];
        const int outputLeft = margin + (cardW + gap) * 2;
        drawCard(dc, rect(outputLeft, statsTop, width - margin, statsBottom));
        drawText(dc, L"STEREO OUTPUT",
                 rect(outputLeft + 16, statsTop + 10,
                      width - margin - 14, statsTop + 30),
                 9, kMuted, true);
        drawText(dc, L"L", rect(outputLeft + 16, statsTop + 34,
                                outputLeft + 34, statsTop + 51),
                 9, kMuted, true);
        drawMeter(dc, rect(outputLeft + 42, statsTop + 38,
                           width - margin - 16, statsTop + 47),
                  meter.levelL, kAccent);
        drawText(dc, L"R", rect(outputLeft + 16, statsTop + 55,
                                outputLeft + 34, statsTop + 72),
                 9, kMuted, true);
        drawMeter(dc, rect(outputLeft + 42, statsTop + 59,
                           width - margin - 16, statsTop + 68),
                  meter.levelR, kAccentBlue);

        const int quickTop = statsBottom + 16;
        const int quickBottom = quickTop + 118;
        RECT quick = rect(margin, quickTop, width - margin, quickBottom);
        drawCard(dc, quick);
        drawText(dc, L"QUICK TONE",
                 rect(quick.left + 16, quick.top + 8, quick.left + 190,
                      quick.top + 30),
                 10, kAccent, true);
        drawText(dc, L"Core performance controls",
                 rect(quick.left + 180, quick.top + 8, quick.right - 16,
                      quick.top + 30),
                 9, kMuted);
        const std::array<const char*, 4> quickIds{
            "master_volume", "brightness", "attack", "release"
        };
        const int qGap = 24;
        const int qWidth = (quick.right - quick.left - 36 - qGap * 3) / 4;
        for (int i = 0; i < 4; ++i) {
            const int x = quick.left + 18 + i * (qWidth + qGap);
            const int index = findParameterIndex(quickIds[static_cast<size_t>(i)]);
            if (index >= 0)
                drawParameterControl(dc, rect(x, quick.top + 34,
                    x + qWidth, quick.bottom - 8), index);
        }

        const int pianoTop = quickBottom + 16;
        RECT piano = rect(margin, pianoTop, width - margin, bottom - 6);
        drawCard(dc, piano);
        drawText(dc, L"VIRTUAL PIANO",
                 rect(piano.left + 18, piano.top + 12,
                      piano.left + 230, piano.top + 38),
                 11, kAccent, true);
        drawText(dc, L"Click or drag across the keys to play",
                 rect(piano.left + 18, piano.top + 39,
                      piano.left + 360, piano.top + 58),
                 9, kMuted);

        const int controlY = piano.top + 18;
        sustainButton_ = rect(piano.right - 420, controlY,
                              piano.right - 292, controlY + 34);
        octaveDownButton_ = rect(piano.right - 278, controlY,
                                 piano.right - 240, controlY + 34);
        octaveUpButton_ = rect(piano.right - 232, controlY,
                               piano.right - 194, controlY + 34);
        drawButton(dc, sustainButton_,
                   sustainLatched_ ? L"SUSTAIN  ON" : L"SUSTAIN  OFF",
                   sustainLatched_ ? kAccent : kMuted);
        drawButton(dc, octaveDownButton_, L"-", kMuted);
        drawButton(dc, octaveUpButton_, L"+", kMuted);
        drawText(dc, noteName(keyStartNote_) + L"  -  " +
                     noteName(keyStartNote_ + 35),
                 rect(piano.right - 184, controlY, piano.right - 18,
                      controlY + 34),
                 10, kText, true, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

        const int keyTop = piano.top + 76;
        const int keyBottom = piano.bottom - 18;
        drawPianoKeyboard(dc, rect(piano.left + 18, keyTop,
                                   piano.right - 18, keyBottom));
    }

    void drawButton(HDC dc, RECT area, const std::wstring& label,
                    COLORREF textColor = kText) {
        roundedFill(dc, area, RGB(36, 50, 70), 8, kBorder);
        drawText(dc, label,
                 rect(area.left + 4, area.top + 1, area.right - 4,
                      area.bottom - 1),
                 9, textColor, true,
                 DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    void drawPianoKeyboard(HDC dc, RECT area) {
        const int firstNote = keyStartNote_;
        const int noteCount = 36;
        int whiteCount = 0;
        for (int i = 0; i < noteCount; ++i)
            if (!isBlackKey(firstNote + i)) ++whiteCount;

        const float whiteWidth = static_cast<float>(
            area.right - area.left) / static_cast<float>(whiteCount);
        const int keyHeight = std::max(
            62, static_cast<int>(area.bottom - area.top));
        int whiteIndex = 0;

        // White keys are painted first so the raised black keys can overlap.
        for (int offset = 0; offset < noteCount; ++offset) {
            const int note = firstNote + offset;
            if (isBlackKey(note)) continue;
            const int x1 = area.left +
                static_cast<int>(std::lround(whiteIndex * whiteWidth));
            const int x2 = area.left +
                static_cast<int>(std::lround((whiteIndex + 1) * whiteWidth));
            RECT key = rect(x1 + 1, area.top, x2 - 1, area.top + keyHeight);
            const bool active = component_->keyboard().noteOn[
                static_cast<size_t>(note)];
            roundedFill(dc, key,
                        active ? RGB(124, 239, 218) : RGB(230, 237, 246),
                        4, active ? kAccent : RGB(166, 183, 202));
            if (note % 12 == 0) {
                drawText(dc, noteName(note),
                         rect(key.left + 3, key.bottom - 24,
                              key.right - 3, key.bottom - 6),
                         9, active ? RGB(15, 59, 58) : RGB(72, 89, 109),
                         true, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
            keyHitRects_.push_back({key, note});
            ++whiteIndex;
        }

        // Black keys overlay the white-key borders and have taller hit regions.
        whiteIndex = 0;
        const int blackWidth = std::max(
            13, static_cast<int>(whiteWidth * 0.58f));
        const int blackHeight = std::max(48, static_cast<int>(keyHeight * 0.63f));
        for (int offset = 0; offset < noteCount; ++offset) {
            const int note = firstNote + offset;
            if (!isBlackKey(note)) {
                ++whiteIndex;
                continue;
            }
            const int center = area.left +
                static_cast<int>(std::lround(whiteIndex * whiteWidth));
            RECT key = rect(center - blackWidth / 2, area.top,
                            center + blackWidth / 2, area.top + blackHeight);
            const bool active = component_->keyboard().noteOn[
                static_cast<size_t>(note)];
            roundedFill(dc, key,
                        active ? RGB(33, 139, 132) : RGB(29, 39, 55),
                        4, active ? kAccent : RGB(8, 12, 20));
            RECT shine = rect(key.left + 4, key.top + 4,
                              key.right - 4, key.top + 7);
            roundedFill(dc, shine,
                        active ? RGB(145, 255, 232) : RGB(67, 86, 112), 2);
            keyHitRects_.push_back({key, note});
        }
    }

    void drawSoundPage(HDC dc, int width, int, int bottom) {
        drawPageHeading(dc, L"Sound design",
                        L"Fine-tune the instrument. Changes are applied safely at audio block boundaries.");

        const int margin = 24;
        const int gap = 14;
        const int top = 210;
        const int colW = (width - margin * 2 - gap * 2) / 3;
        const int cardBottom = bottom - 6;
        const std::array<std::wstring, 3> headings{
            L"PLAY & ENVELOPE", L"RESONANCE & SPACE", L"MICROPHONE BLEND"
        };
        const std::array<std::array<const char*, 6>, 3> ids{{
            {{"master_volume", "brightness", "attack", "decay", "release", "polyphony"}},
            {{"inharmonicity", "detune", "resonance", "sympathetic", "reverb", "stereo_width"}},
            {{"mic_close", "mic_player", "mic_room", "mic_ambient",
              "hammer_noise", "mech_noise"}}
        }};
        for (int col = 0; col < 3; ++col) {
            const int x = margin + col * (colW + gap);
            RECT card = rect(x, top, x + colW, cardBottom);
            drawCard(dc, card);
            drawText(dc, headings[static_cast<size_t>(col)],
                     rect(card.left + 16, card.top + 12, card.right - 12,
                          card.top + 38),
                     10, kAccent, true);
            line(dc, card.left + 16, card.top + 44,
                 card.right - 16, card.top + 44, kBorder);
            const int rowHeight = (card.bottom - card.top - 58) / 6;
            for (int row = 0; row < 6; ++row) {
                const int index = findParameterIndex(
                    ids[static_cast<size_t>(col)][static_cast<size_t>(row)]);
                if (index < 0) continue;
                const int y = card.top + 52 + row * rowHeight;
                drawParameterControl(dc, rect(card.left + 16, y,
                    card.right - 16, y + rowHeight - 2), index);
            }
        }
    }

    void drawMeasurePage(HDC dc, int width, int top, int bottom) {
        drawPageHeading(dc, L"Measurement studio",
                        L"Analyze a sample library and create a measured acoustic instrument profile.");

        const int margin = 24;
        const int leftW = (width - margin * 2) * 62 / 100;
        RECT libraryCard = rect(margin, top + 58, margin + leftW, bottom - 6);
        RECT progressCard = rect(libraryCard.right + 16, top + 58,
                                 width - margin, bottom - 6);
        drawCard(dc, libraryCard);
        drawCard(dc, progressCard);

        drawText(dc, L"SAMPLE LIBRARY",
                 rect(libraryCard.left + 18, libraryCard.top + 14,
                      libraryCard.right - 16, libraryCard.top + 42),
                 10, kAccent, true);
        drawText(dc, L"Choose the folder that contains your WAV / AIFF / FLAC samples.",
                 rect(libraryCard.left + 18, libraryCard.top + 43,
                      libraryCard.right - 18, libraryCard.top + 67),
                 10, kMuted);
        RECT pathBox = rect(libraryCard.left + 18, libraryCard.top + 88,
                            libraryCard.right - 18, libraryCard.top + 140);
        roundedFill(dc, pathBox, RGB(15, 22, 35), 8, kBorder);
        const std::string path = component_->measurement().libraryPath.empty()
            ? "No folder selected" : component_->measurement().libraryPath;
        drawText(dc, toWide(path),
                 rect(pathBox.left + 14, pathBox.top + 2,
                      pathBox.right - 14, pathBox.bottom - 2),
                 11, component_->measurement().libraryPath.empty()
                         ? kMuted : kText);

        folderButton_ = rect(libraryCard.left + 18, pathBox.bottom + 18,
                             libraryCard.left + 190, pathBox.bottom + 58);
        drawButton(dc, folderButton_, L"CHOOSE FOLDER", kText);

        const bool active = isMeasureActive(component_->measurement().phase);
        measureButton_ = rect(folderButton_.right + 12, folderButton_.top,
                              folderButton_.right + 190, folderButton_.bottom);
        drawButton(dc, measureButton_,
                   active ? L"CANCEL ANALYSIS" : L"START ANALYSIS",
                   active ? kWarning : kAccent);

        const auto& measurement = component_->measurement();
        const int infoTop = folderButton_.bottom + 36;
        drawText(dc, L"ANALYSIS LOG",
                 rect(libraryCard.left + 18, infoTop, libraryCard.right - 18,
                      infoTop + 24),
                 10, kAccentBlue, true);
        int logY = infoTop + 30;
        const int visibleLogs = std::min<int>(
            5, static_cast<int>(measurement.logLines.size()));
        const int first = static_cast<int>(measurement.logLines.size()) -
                          visibleLogs;
        for (int i = 0; i < visibleLogs; ++i) {
            drawText(dc, L"| " + toWide(measurement.logLines[
                static_cast<size_t>(first + i)]),
                rect(libraryCard.left + 18, logY,
                     libraryCard.right - 18, logY + 25),
                9, kMuted);
            logY += 27;
        }

        drawText(dc, L"PROFILE ANALYSIS",
                 rect(progressCard.left + 18, progressCard.top + 14,
                      progressCard.right - 18, progressCard.top + 42),
                 10, kAccent, true);
        drawText(dc, phaseName(measurement.phase),
                 rect(progressCard.left + 18, progressCard.top + 68,
                      progressCard.right - 18, progressCard.top + 101),
                 20, kText, true);
        const int percent = static_cast<int>(
            clamp(measurement.progress, 0.0f, 1.0f) * 100.0f);
        drawText(dc, std::to_wstring(percent) + L"%",
                 rect(progressCard.left + 18, progressCard.top + 116,
                      progressCard.right - 18, progressCard.top + 160),
                 30, kAccent, true);
        drawMeter(dc, rect(progressCard.left + 18, progressCard.top + 168,
                           progressCard.right - 18, progressCard.top + 180),
                  measurement.progress, kAccent);
        drawText(dc, toWide(measurement.statusMessage),
                 rect(progressCard.left + 18, progressCard.top + 197,
                      progressCard.right - 18, progressCard.top + 252),
                 10, kMuted, false, DT_LEFT | DT_TOP | DT_WORDBREAK);
        line(dc, progressCard.left + 18, progressCard.top + 250,
             progressCard.right - 18, progressCard.top + 250, kBorder);
        drawText(dc, L"KEYS COMPLETED",
                 rect(progressCard.left + 18, progressCard.top + 265,
                      progressCard.right - 18, progressCard.top + 287),
                 9, kMuted, true);
        drawText(dc, std::to_wstring(measurement.keysCompleted) + L" / 88",
                 rect(progressCard.left + 18, progressCard.top + 288,
                      progressCard.right - 18, progressCard.top + 322),
                 18, kText, true);
        drawText(dc, L"CURRENT PROFILE",
                 rect(progressCard.left + 18, progressCard.top + 334,
                      progressCard.right - 18, progressCard.top + 354),
                 9, kMuted, true);
        drawText(dc, toWide(component_->currentProfileName()),
                 rect(progressCard.left + 18, progressCard.top + 356,
                      progressCard.right - 18, progressCard.top + 390),
                 11, kText, true);
    }

    static std::wstring phaseName(MeasurementStudioState::Phase phase) {
        switch (phase) {
            case MeasurementStudioState::Phase::Idle: return L"Ready";
            case MeasurementStudioState::Phase::SelectingLibrary: return L"Scanning";
            case MeasurementStudioState::Phase::Mapping: return L"Mapping";
            case MeasurementStudioState::Phase::Analyzing: return L"Analyzing";
            case MeasurementStudioState::Phase::Reviewing: return L"Reviewing";
            case MeasurementStudioState::Phase::SavingProfile: return L"Saving profile";
            case MeasurementStudioState::Phase::Done: return L"Complete";
            case MeasurementStudioState::Phase::Cancelled: return L"Cancelled";
            case MeasurementStudioState::Phase::Error: return L"Error";
        }
        return L"Unknown";
    }

    void drawParameterControl(HDC dc, RECT area, int index) {
        const auto& parameters = component_->parameters();
        if (index < 0 || index >= static_cast<int>(parameters.size())) return;
        const auto& p = parameters[static_cast<size_t>(index)];

        drawText(dc, toWide(p.name),
                 rect(area.left, area.top + 1, area.right - 92,
                      area.top + 23),
                 10, kText, true);
        drawText(dc, valueText(p),
                 rect(area.right - 94, area.top + 1, area.right,
                      area.top + 23),
                 9, kAccent, true,
                 DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

        const int trackY = area.bottom - 18;
        RECT track = rect(area.left, trackY, area.right, trackY + 7);
        roundedFill(dc, track, RGB(48, 61, 80), 4);
        const float range = std::max(1.0e-6f, p.maxValue - p.minValue);
        const float norm = clamp((p.currentValue - p.minValue) / range,
                                 0.0f, 1.0f);
        RECT active = track;
        active.right = active.left + static_cast<int>(
            (active.right - active.left) * norm);
        if (active.right > active.left)
            roundedFill(dc, active, kAccentBlue, 4);
        const int knobX = track.left + static_cast<int>(
            (track.right - track.left) * norm);
        RECT knob = rect(knobX - 6, trackY - 5, knobX + 6, trackY + 12);
        roundedFill(dc, knob, kText, 6, RGB(174, 196, 219));

        paramHitRects_.push_back({rect(track.left - 4, area.top,
                                       track.right + 4, area.bottom), index});
    }

    int findParameterIndex(const char* id) const {
        const auto& parameters = component_->parameters();
        for (size_t i = 0; i < parameters.size(); ++i)
            if (parameters[i].id == id) return static_cast<int>(i);
        return -1;
    }

    void updateParameterFromMouse(int x, int index) {
        if (!component_) return;
        auto& parameters = component_->parameters();
        if (index < 0 || index >= static_cast<int>(parameters.size())) return;

        const auto hitIt = std::find_if(
            paramHitRects_.begin(), paramHitRects_.end(),
            [index](const Hit& item) { return item.value == index; });
        if (hitIt == paramHitRects_.end()) return;

        const auto& p = parameters[static_cast<size_t>(index)];
        const RECT& hit = hitIt->rect;
        const float norm = clamp(
            static_cast<float>(x - hit.left) /
                static_cast<float>(std::max(1L, hit.right - hit.left)),
            0.0f, 1.0f);
        const float value = p.minValue + norm * (p.maxValue - p.minValue);
        component_->setParameter(p.id, p.isDiscrete
            ? std::round(value) : value);
        requestRedraw();
    }

    int hitKeyboardNote(int x, int y) const noexcept {
        // Black-key hit targets are appended after white keys and win overlap.
        for (auto it = keyHitRects_.rbegin(); it != keyHitRects_.rend(); ++it)
            if (contains(it->rect, x, y)) return it->value;
        return -1;
    }

    void beginMouseNote(int note) {
        if (note < 0 || note >= 128 || note == pressedKey_) return;
        if (pressedKey_ >= 0) endMouseNote();
        pressedKey_ = note;
        component_->noteOnVisual(note, 0.82f);
        if (noteOnCb_) noteOnCb_(note, 0.82f);
        requestRedraw();
    }

    void endMouseNote() {
        if (pressedKey_ < 0) return;
        const int note = pressedKey_;
        pressedKey_ = -1;
        component_->noteOffVisual(note);
        if (noteOffCb_) noteOffCb_(note);
        requestRedraw();
    }

    void shiftKeyboardOctave(int direction) {
        releaseAllInputNotes_();
        keyStartNote_ = std::clamp(keyStartNote_ + direction * 12, 24, 72);
        requestRedraw();
    }

    void sendSustain() {
        if (sustainCb_)
            sustainCb_((sustainLatched_ || sustainKeyDown_) ? 1.0f : 0.0f);
        requestRedraw();
    }

    int keyToSemitoneOffset(int key) const noexcept {
        // Two staggered computer-keyboard rows, chromatic C-to-B layout.
        switch (key) {
            case 'Z': return 0;  case 'S': return 1;
            case 'X': return 2;  case 'D': return 3;
            case 'C': return 4;  case 'V': return 5;
            case 'G': return 6;  case 'B': return 7;
            case 'H': return 8;  case 'N': return 9;
            case 'J': return 10; case 'M': return 11;
            case 'Q': return 12; case '2': return 13;
            case 'W': return 14; case '3': return 15;
            case 'E': return 16; case 'R': return 17;
            case '5': return 18; case 'T': return 19;
            case '6': return 20; case 'Y': return 21;
            case '7': return 22; case 'U': return 23;
            default: return -1;
        }
    }

    void onKeyDown(int key, bool repeated) {
        if (!component_) return;
        if (key == VK_ESCAPE) {
            PostQuitMessage(0);
            return;
        }
        if (key == VK_F1) { activeTab_ = Tab::Play; requestRedraw(); return; }
        if (key == VK_F2) { activeTab_ = Tab::Sound; requestRedraw(); return; }
        if (key == VK_F3) { activeTab_ = Tab::Measure; requestRedraw(); return; }
        if (key == VK_SPACE) {
            if (!sustainKeyDown_) {
                sustainKeyDown_ = true;
                sendSustain();
            }
            return;
        }

        const int offset = keyToSemitoneOffset(key);
        if (offset >= 0) {
            const int note = keyStartNote_ + offset;
            if (note < 0 || note >= 128) return;
            if (keyboardHeldNotes_[static_cast<size_t>(note)] || repeated)
                return;
            keyboardHeldNotes_[static_cast<size_t>(note)] = true;
            component_->noteOnVisual(note, 0.82f);
            if (noteOnCb_) noteOnCb_(note, 0.82f);
            requestRedraw();
        }
    }

    void onKeyUp(int key) {
        if (key == VK_SPACE) {
            if (sustainKeyDown_) {
                sustainKeyDown_ = false;
                sendSustain();
            }
            return;
        }
        const int offset = keyToSemitoneOffset(key);
        if (offset < 0) return;
        const int note = keyStartNote_ + offset;
        if (note < 0 || note >= 128) return;
        auto& held = keyboardHeldNotes_[static_cast<size_t>(note)];
        if (!held) return;
        held = false;
        component_->noteOffVisual(note);
        if (noteOffCb_) noteOffCb_(note);
        requestRedraw();
    }

    void releaseAllInputNotes_() noexcept {
        for (size_t note = 0; note < keyboardHeldNotes_.size(); ++note) {
            if (!keyboardHeldNotes_[note]) continue;
            keyboardHeldNotes_[note] = false;
            if (component_) component_->noteOffVisual(static_cast<int>(note));
            if (noteOffCb_) noteOffCb_(static_cast<int>(note));
        }
        if (pressedKey_ >= 0) {
            if (component_) component_->noteOffVisual(pressedKey_);
            if (noteOffCb_) noteOffCb_(pressedKey_);
            pressedKey_ = -1;
        }
        sustainKeyDown_ = false;
        sustainLatched_ = false;
        if (sustainCb_) sustainCb_(0.0f);
        requestRedraw();
    }

    void onMouseDown(int x, int y) {
        if (!component_) return;
        for (int i = 0; i < 3; ++i) {
            if (contains(tabRects_[static_cast<size_t>(i)], x, y)) {
                activeTab_ = static_cast<Tab>(i);
                requestRedraw();
                return;
            }
        }

        if (activeTab_ == Tab::Play) {
            if (contains(sustainButton_, x, y)) {
                sustainLatched_ = !sustainLatched_;
                sendSustain();
                return;
            }
            if (contains(octaveDownButton_, x, y)) {
                shiftKeyboardOctave(-1);
                return;
            }
            if (contains(octaveUpButton_, x, y)) {
                shiftKeyboardOctave(1);
                return;
            }
        }

        if (activeTab_ == Tab::Measure) {
            if (contains(folderButton_, x, y)) {
                chooseLibraryFolder_();
                return;
            }
            if (contains(measureButton_, x, y)) {
                if (isMeasureActive(component_->measurement().phase)) {
                    if (cancelMeasureCb_) cancelMeasureCb_();
                } else {
                    std::string path = component_->measurement().libraryPath;
                    if (path.empty()) path = ".";
                    if (measureCb_) measureCb_(path);
                }
                requestRedraw();
                return;
            }
        }

        for (auto it = paramHitRects_.rbegin(); it != paramHitRects_.rend(); ++it) {
            if (contains(it->rect, x, y)) {
                draggingParam_ = it->value;
                updateParameterFromMouse(x, draggingParam_);
                return;
            }
        }

        if (activeTab_ == Tab::Play) {
            const int note = hitKeyboardNote(x, y);
            if (note >= 0) beginMouseNote(note);
        }
    }

    void onMouseUp() {
        endMouseNote();
        draggingParam_ = -1;
    }

    void onMouseMove(int x, int y) {
        if (draggingParam_ >= 0) {
            updateParameterFromMouse(x, draggingParam_);
            return;
        }
        if (pressedKey_ >= 0) {
            const int note = hitKeyboardNote(x, y);
            if (note != pressedKey_) {
                if (note >= 0) beginMouseNote(note);
                else endMouseNote();
            }
        }
    }

    void chooseLibraryFolder_() {
        BROWSEINFOW browseInfo{};
        browseInfo.hwndOwner = hwnd_;
        browseInfo.lpszTitle = L"Choose a piano sample library folder";
        browseInfo.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE |
                             BIF_EDITBOX | BIF_VALIDATE;

        const HRESULT comResult =
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const bool uninitializeCom = SUCCEEDED(comResult);
        PIDLIST_ABSOLUTE selected = nullptr;
        if (SUCCEEDED(comResult) || comResult == RPC_E_CHANGED_MODE)
            selected = SHBrowseForFolderW(&browseInfo);

        if (selected) {
            wchar_t path[MAX_PATH]{};
            if (SHGetPathFromIDListW(selected, path)) {
                const int required = WideCharToMultiByte(
                    CP_UTF8, WC_ERR_INVALID_CHARS, path, -1,
                    nullptr, 0, nullptr, nullptr);
                if (required > 1) {
                    std::string utf8(static_cast<size_t>(required), '\0');
                    const int written = WideCharToMultiByte(
                        CP_UTF8, WC_ERR_INVALID_CHARS, path, -1,
                        utf8.data(), required, nullptr, nullptr);
                    if (written == required) {
                        utf8.resize(static_cast<size_t>(required - 1));
                        component_->measurement().libraryPath = std::move(utf8);
                        component_->measurement().statusMessage =
                            "Selected sample library folder.";
                        component_->statusText = "Library folder selected.";
                    }
                }
            }
            CoTaskMemFree(selected);
        }
        if (uninitializeCom) CoUninitialize();
        requestRedraw();
    }

    HWND hwnd_ = nullptr;
    MainComponent* component_ = nullptr;
    int width_ = 1200;
    int height_ = 860;
    Tab activeTab_ = Tab::Play;
    int keyStartNote_ = 48; // C3 through B5, three playable octaves.
    int draggingParam_ = -1;
    int pressedKey_ = -1;
    bool sustainLatched_ = false;
    bool sustainKeyDown_ = false;

    RECT sustainButton_{};
    RECT octaveDownButton_{};
    RECT octaveUpButton_{};
    RECT folderButton_{};
    RECT measureButton_{};
    std::array<RECT, 3> tabRects_{};
    std::array<bool, 128> keyboardHeldNotes_{};
    std::vector<Hit> paramHitRects_;
    std::vector<Hit> keyHitRects_;

    NoteFn noteOnCb_;
    NoteOffFn noteOffCb_;
    SustainFn sustainCb_;
    MeasureFn measureCb_;
    CancelMeasureFn cancelMeasureCb_;
};

} // namespace sfs

#endif // _WIN32
