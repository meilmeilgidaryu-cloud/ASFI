#pragma once

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <windowsx.h>
#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <chrono>
#include <functional>
#include <memory>
#include <cstring>
#include <limits>
#include <new>
#include <string>
#include <thread>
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
        RECT workArea{};
        if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0)) {
            const int availableWidth = std::max(
                960, static_cast<int>(workArea.right - workArea.left) - 80);
            const int availableHeight = std::max(
                660, static_cast<int>(workArea.bottom - workArea.top) - 100);
            clientWidth = std::min(clientWidth, availableWidth);
            clientHeight = std::min(clientHeight, availableHeight);
        }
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

        int initialX = CW_USEDEFAULT;
        int initialY = CW_USEDEFAULT;
        if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0)) {
            initialX = workArea.left + std::max(
                0, (static_cast<int>(workArea.right - workArea.left) -
                    outerWidth) / 2);
            initialY = workArea.top + std::max(
                0, (static_cast<int>(workArea.bottom - workArea.top) -
                    outerHeight) / 2);
        }

        hwnd_ = CreateWindowExW(
            0, wc.lpszClassName, L"ASFI  |  Acoustic Piano Instrument",
            style, initialX, initialY, outerWidth, outerHeight,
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
    using FolderPathFn = std::function<void(const std::string& path)>;
    using CancelMeasureFn = std::function<void()>;
    using DeviceFn = std::function<void(const std::string& deviceId)>;
    using PresetActionFn = std::function<void(int presetIndex)>;

    void setNoteOnCallback(NoteFn cb) { noteOnCb_ = std::move(cb); }
    void setNoteOffCallback(NoteOffFn cb) { noteOffCb_ = std::move(cb); }
    void setSustainCallback(SustainFn cb) { sustainCb_ = std::move(cb); }
    void setMeasureCallback(MeasureFn cb) { measureCb_ = std::move(cb); }
    void setResultDirectoryCallback(FolderPathFn cb) {
        resultDirectoryCb_ = std::move(cb);
    }
    void setCancelMeasureCallback(CancelMeasureFn cb) {
        cancelMeasureCb_ = std::move(cb);
    }
    void setAudioDeviceCallback(DeviceFn cb) {
        audioDeviceCb_ = std::move(cb);
    }
    void setAudioDriverCallback(DeviceFn cb) {
        audioDriverCb_ = std::move(cb);
    }
    void setAudioSampleRateCallback(DeviceFn cb) {
        audioSampleRateCb_ = std::move(cb);
    }
    void setAudioBufferSizeCallback(DeviceFn cb) {
        audioBufferSizeCb_ = std::move(cb);
    }
    void setMidiDeviceCallback(DeviceFn cb) {
        midiDeviceCb_ = std::move(cb);
    }
    void setLoadPresetCallback(PresetActionFn cb) {
        loadPresetCb_ = std::move(cb);
    }
    void setDeletePresetCallback(PresetActionFn cb) {
        deletePresetCb_ = std::move(cb);
    }

private:
    enum class Tab { Play = 0, Sound = 1, Measure = 2, Settings = 3, Presets = 4 };
    static constexpr UINT kFolderDialogResultMessage = WM_APP + 0x31;

    struct FolderDialogResult {
        std::string path;
        std::string error;
        bool isResultDirectory = false;
    };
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
                info->ptMinTrackSize.x = 960;
                info->ptMinTrackSize.y = 660;
                return 0;
            }
            case kFolderDialogResultMessage: {
                std::unique_ptr<FolderDialogResult> result(
                    reinterpret_cast<FolderDialogResult*>(lParam));
                if (result && self->component_) {
                    if (!result->path.empty()) {
                        if (result->isResultDirectory) {
                            if (isMeasureActive(
                                    self->component_->measurement().phase)) {
                                self->component_->measurement().statusMessage =
                                    "The output folder cannot change during measurement.";
                                self->component_->statusText =
                                    self->component_->measurement().statusMessage;
                            } else {
                                self->component_->measurement().resultDirectory =
                                    result->path;
                                self->component_->measurement().statusMessage =
                                    "Measurement output folder selected.";
                                self->component_->measurement().addLog(
                                    "Measurement output directory: " + result->path);
                                if (self->resultDirectoryCb_)
                                    self->resultDirectoryCb_(result->path);
                                self->component_->statusText =
                                    "Measurement output folder selected.";
                            }
                        } else {
                            self->component_->measurement().libraryPath =
                                std::move(result->path);
                            self->component_->measurement().statusMessage =
                                "Sample library folder selected.";
                            self->component_->statusText =
                                "Library folder selected.";
                        }
                    } else if (!result->error.empty()) {
                        self->component_->measurement().statusMessage =
                            result->error;
                        self->component_->statusText =
                            "Folder selection failed.";
                    }
                    self->requestRedraw();
                }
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
            case WM_MOUSEWHEEL: {
                POINT cursor{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                ScreenToClient(hwnd, &cursor);
                if (self->activeTab_ == Tab::Measure) {
                    if (contains(self->logViewport_, cursor.x, cursor.y) ||
                        contains(self->logScrollbarTrack_, cursor.x, cursor.y)) {
                        const int notches =
                            GET_WHEEL_DELTA_WPARAM(wParam) / WHEEL_DELTA;
                        self->scrollMeasurementLogBy_(-notches * 72);
                    }
                } else if (self->activeTab_ == Tab::Presets) {
                    if (contains(self->presetListViewport_, cursor.x, cursor.y)) {
                        const int notches =
                            GET_WHEEL_DELTA_WPARAM(wParam) / WHEEL_DELTA;
                        self->scrollPresetList_(-notches);
                    }
                } else {
                    self->shiftKeyboardOctave(
                        GET_WHEEL_DELTA_WPARAM(wParam) > 0 ? 1 : -1);
                }
                return 0;
            }
            case WM_KEYDOWN:
                if (self->activeTab_ == Tab::Measure &&
                    wParam == 'C' &&
                    (GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                    self->copyMeasurementLogToClipboard_();
                    return 0;
                }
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
            case Tab::Settings: drawSettingsPage(dc, w, top, bottom); break;
            case Tab::Presets: drawPresetsPage(dc, w, top, bottom); break;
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
        const int tabW = 132;
        const int gap = 8;
        const std::array<std::wstring, 5> names{
            L"PLAY", L"SOUND", L"MEASUREMENT", L"SETTINGS", L"PRESETS"
        };
        const std::array<std::wstring, 5> hints{
            L"F1", L"F2", L"F3", L"F4", L"F5"
        };
        for (int i = 0; i < 5; ++i) {
            RECT area = rect(x0 + i * (tabW + gap), y0,
                             x0 + i * (tabW + gap) + tabW, y0 + 42);
            tabRects_[static_cast<size_t>(i)] = area;
            const bool active = static_cast<int>(activeTab_) == i;
            roundedFill(dc, area, active ? RGB(31, 69, 75) : kSurface,
                        9, active ? RGB(56, 139, 132) : kBorder);
            drawText(dc, names[static_cast<size_t>(i)],
                     rect(area.left + 10, area.top + 1,
                          area.right - 35, area.bottom - 1),
                     10, active ? kAccent : kMuted, true);
            drawText(dc, hints[static_cast<size_t>(i)],
                     rect(area.right - 31, area.top + 1,
                          area.right - 8, area.bottom - 1),
                     9, kMuted, true, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        }
        drawText(dc, L"Performance workspace",
                 rect(width - 270, y0, width - 24, y0 + 42),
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

        const auto& measurement = component_->measurement();
        const int contentLeft = libraryCard.left + 18;
        const int contentRight = libraryCard.right - 18;
        const int contentWidth = contentRight - contentLeft;
        const int columnGap = 12;
        const int columnWidth = (contentWidth - columnGap) / 2;
        const int outputLeft = contentLeft + columnWidth + columnGap;

        drawText(dc, L"SAMPLE LIBRARY",
                 rect(contentLeft, libraryCard.top + 14,
                      contentLeft + columnWidth, libraryCard.top + 42),
                 10, kAccent, true);
        drawText(dc, L"MEASUREMENT OUTPUT",
                 rect(outputLeft, libraryCard.top + 14,
                      contentRight, libraryCard.top + 42),
                 10, kAccentBlue, true);
        drawText(dc, L"Source samples to analyze",
                 rect(contentLeft, libraryCard.top + 43,
                      contentLeft + columnWidth, libraryCard.top + 65),
                 9, kMuted);
        drawText(dc, L"Profile (.sfsp) + report (.txt)",
                 rect(outputLeft, libraryCard.top + 43,
                      contentRight, libraryCard.top + 65),
                 9, kMuted);

        const RECT sourcePathBox = rect(
            contentLeft, libraryCard.top + 70,
            contentLeft + columnWidth, libraryCard.top + 124);
        const RECT resultPathBox = rect(
            outputLeft, libraryCard.top + 70,
            contentRight, libraryCard.top + 124);
        roundedFill(dc, sourcePathBox, RGB(15, 22, 35), 8, kBorder);
        roundedFill(dc, resultPathBox, RGB(15, 22, 35), 8, kBorder);
        const std::string sourcePath = measurement.libraryPath.empty()
            ? "No source folder selected" : measurement.libraryPath;
        const std::string resultPath = measurement.resultDirectory.empty()
            ? "Default preset folder" : measurement.resultDirectory;
        drawText(dc, toWide(sourcePath),
                 rect(sourcePathBox.left + 12, sourcePathBox.top + 2,
                      sourcePathBox.right - 12, sourcePathBox.bottom - 2),
                 10, measurement.libraryPath.empty() ? kMuted : kText);
        drawText(dc, toWide(resultPath),
                 rect(resultPathBox.left + 12, resultPathBox.top + 2,
                      resultPathBox.right - 12, resultPathBox.bottom - 2),
                 10, measurement.resultDirectory.empty() ? kMuted : kText);

        folderButton_ = rect(contentLeft, libraryCard.top + 136,
                             contentLeft + columnWidth, libraryCard.top + 176);
        resultFolderButton_ = rect(outputLeft, libraryCard.top + 136,
                                   contentRight, libraryCard.top + 176);
        drawButton(dc, folderButton_, L"CHOOSE SOURCE FOLDER",
                   isMeasureActive(measurement.phase) ? kMuted : kText);
        drawButton(dc, resultFolderButton_, L"CHOOSE SAVE LOCATION",
                   isMeasureActive(measurement.phase) ? kMuted : kAccentBlue);

        const bool active = isMeasureActive(measurement.phase);
        measureButton_ = rect(contentLeft, libraryCard.top + 188,
                              contentRight, libraryCard.top + 232);
        drawButton(dc, measureButton_,
                   active ? L"CANCEL ANALYSIS" : L"START ANALYSIS",
                   active ? kWarning : kAccent);

        const int infoTop = measureButton_.bottom + 16;
        drawText(dc, L"ANALYSIS LOG",
                 rect(libraryCard.left + 18, infoTop,
                      libraryCard.right - 190, infoTop + 24),
                 10, kAccentBlue, true);
        drawText(dc, std::to_wstring(measurement.logLines.size()) +
                          L" ENTRIES",
                 rect(libraryCard.right - 300, infoTop,
                      libraryCard.right - 170, infoTop + 24),
                 8, kMuted, true, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        logCopyButton_ = rect(libraryCard.right - 156, infoTop - 2,
                              libraryCard.right - 42, infoTop + 24);
        drawButton(dc, logCopyButton_, L"COPY ALL", kAccentBlue);

        // Reserve a dedicated rail beside the log viewport. The viewport
        // scrolls through every retained entry and wraps long messages.
        logViewport_ = rect(libraryCard.left + 18, infoTop + 30,
                            libraryCard.right - 42, libraryCard.bottom - 18);
        logScrollbarTrack_ = rect(libraryCard.right - 28,
                                  logViewport_.top,
                                  libraryCard.right - 18,
                                  logViewport_.bottom);
        drawMeasurementLog_(dc, measurement);

        drawText(dc, L"PROFILE ANALYSIS",
                 rect(progressCard.left + 18, progressCard.top + 14,
                      progressCard.right - 18, progressCard.top + 42),
                 10, kAccent, true);
        const std::string stageText = measurement.stageMessage.empty()
            ? std::string("Waiting for measurement") : measurement.stageMessage;
        drawText(dc, toWide(stageText),
                 rect(progressCard.left + 18, progressCard.top + 51,
                      progressCard.right - 18, progressCard.top + 84),
                 13, kText, true, DT_LEFT | DT_VCENTER | DT_SINGLELINE |
                                  DT_END_ELLIPSIS);
        const int percent = static_cast<int>(
            clamp(measurement.progress, 0.0f, 1.0f) * 100.0f);
        drawText(dc, std::to_wstring(percent) + L"%",
                 rect(progressCard.left + 18, progressCard.top + 88,
                      progressCard.right - 18, progressCard.top + 130),
                 28, kAccent, true);
        drawText(dc, L"OVERALL MEASUREMENT",
                 rect(progressCard.left + 112, progressCard.top + 101,
                      progressCard.right - 18, progressCard.top + 122),
                 8, kMuted, true);
        drawMeter(dc, rect(progressCard.left + 18, progressCard.top + 137,
                           progressCard.right - 18, progressCard.top + 149),
                  measurement.progress, kAccent);
        drawText(dc, toWide(measurement.detailMessage.empty()
                                ? measurement.statusMessage
                                : measurement.detailMessage),
                 rect(progressCard.left + 18, progressCard.top + 161,
                      progressCard.right - 18, progressCard.top + 225),
                 10, kMuted, false, DT_LEFT | DT_TOP | DT_WORDBREAK);
        line(dc, progressCard.left + 18, progressCard.top + 231,
             progressCard.right - 18, progressCard.top + 231, kBorder);
        drawText(dc, L"CURRENT STAGE ITEMS",
                 rect(progressCard.left + 18, progressCard.top + 242,
                      progressCard.left + 170, progressCard.top + 263),
                 9, kMuted, true);
        if (measurement.phase == MeasurementStudioState::Phase::Analyzing &&
            measurement.hasProgressTimestamp) {
            const auto age = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - measurement.lastProgressAt);
            const long long tenths = std::max<long long>(
                0, (age.count() + 50) / 100);
            const std::wstring ageText =
                L"Last report: " + std::to_wstring(tenths / 10) + L"." +
                std::to_wstring(tenths % 10) + L"s ago";
            drawText(dc, ageText,
                     rect(progressCard.left + 170, progressCard.top + 242,
                          progressCard.right - 18, progressCard.top + 263),
                     8, kMuted, false,
                     DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        }
        const std::wstring itemCount =
            measurement.stageTotal > 0
                ? std::to_wstring(measurement.stageCompleted) + L" / " +
                      std::to_wstring(measurement.stageTotal)
                : L"Working";
        drawText(dc, itemCount,
                 rect(progressCard.left + 18, progressCard.top + 264,
                      progressCard.right - 18, progressCard.top + 291),
                 16, kText, true);
        const float stageProgress = measurement.stageTotal > 0
            ? clamp(static_cast<float>(measurement.stageCompleted) /
                        static_cast<float>(measurement.stageTotal),
                    0.0f, 1.0f)
            : 0.0f;
        drawMeter(dc, rect(progressCard.left + 18, progressCard.top + 296,
                           progressCard.right - 18, progressCard.top + 305),
                  stageProgress, kAccentBlue);
        drawText(dc, L"ACTIVE WORKERS",
                 rect(progressCard.left + 18, progressCard.top + 315,
                      progressCard.left + 160, progressCard.top + 336),
                 8, kMuted, true);
        drawText(dc, std::to_wstring(measurement.activeWorkers),
                 rect(progressCard.left + 170, progressCard.top + 311,
                      progressCard.right - 18, progressCard.top + 339),
                 13, kAccentBlue, true);
        drawText(dc, L"NOTE KEYS",
                 rect(progressCard.left + 18, progressCard.top + 346,
                      progressCard.left + 160, progressCard.top + 367),
                 8, kMuted, true);
        drawText(dc, std::to_wstring(measurement.keysCompleted) + L" / 88",
                 rect(progressCard.left + 170, progressCard.top + 342,
                      progressCard.right - 18, progressCard.top + 370),
                 13, kText, true);
        drawText(dc, L"CURRENT PROFILE",
                 rect(progressCard.left + 18, progressCard.top + 385,
                      progressCard.right - 18, progressCard.top + 405),
                 9, kMuted, true);
        drawText(dc, toWide(component_->currentProfileName()),
                 rect(progressCard.left + 18, progressCard.top + 408,
                      progressCard.right - 18, progressCard.top + 446),
                 11, kText, true, DT_LEFT | DT_TOP | DT_WORDBREAK);
    }

    void drawMeasurementLog_(HDC dc,
                             const MeasurementStudioState& measurement) {
        roundedFill(dc, logViewport_, RGB(15, 22, 35), 7, kBorder);

        const int textLeft = logViewport_.left + 9;
        const int textRight = logViewport_.right - 8;
        const int textWidth = std::max(1, textRight - textLeft);
        HFONT logFont = CreateFontW(
            -9, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
            DEFAULT_PITCH, L"Segoe UI");

        const int saved = SaveDC(dc);
        SelectObject(dc, logFont);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, kMuted);

        std::vector<int> entryHeights;
        entryHeights.reserve(measurement.logLines.size());
        int contentHeight = 0;
        for (const auto& entry : measurement.logLines) {
            const std::wstring text = L"• " + toWide(entry);
            RECT measured{0, 0, textWidth, 0};
            DrawTextW(dc, text.c_str(), -1, &measured,
                      DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
            const int entryHeight = std::max(
                22, static_cast<int>(measured.bottom - measured.top) + 8);
            entryHeights.push_back(entryHeight);
            contentHeight += entryHeight + 2;
        }

        const int viewportHeight = std::max(
            1, static_cast<int>(logViewport_.bottom - logViewport_.top));
        logContentHeight_ = contentHeight;
        logMaxScrollPx_ = std::max(0, contentHeight - viewportHeight);
        if (logFollowLatest_) {
            logScrollOffsetPx_ = logMaxScrollPx_;
        } else {
            logScrollOffsetPx_ = std::clamp(
                logScrollOffsetPx_, 0, logMaxScrollPx_);
        }

        const int clipState = SaveDC(dc);
        IntersectClipRect(dc, logViewport_.left, logViewport_.top,
                          logViewport_.right, logViewport_.bottom);
        int entryTop = logViewport_.top - logScrollOffsetPx_;
        for (size_t i = 0; i < measurement.logLines.size(); ++i) {
            const int entryHeight = entryHeights[i];
            const int entryBottom = entryTop + entryHeight;
            if (entryBottom > logViewport_.top &&
                entryTop < logViewport_.bottom) {
                RECT textArea{
                    textLeft, entryTop + 3, textRight, entryBottom - 3};
                const std::wstring text =
                    L"• " + toWide(measurement.logLines[i]);
                DrawTextW(dc, text.c_str(), -1, &textArea,
                          DT_LEFT | DT_TOP | DT_WORDBREAK | DT_NOPREFIX);
                if (i + 1 < measurement.logLines.size()) {
                    HPEN separator = CreatePen(
                        PS_SOLID, 1, RGB(34, 45, 62));
                    HGDIOBJ oldPen = SelectObject(dc, separator);
                    MoveToEx(dc, logViewport_.left + 7, entryBottom + 1,
                             nullptr);
                    LineTo(dc, logViewport_.right - 7, entryBottom + 1);
                    SelectObject(dc, oldPen);
                    DeleteObject(separator);
                }
            }
            entryTop += entryHeight + 2;
        }
        RestoreDC(dc, clipState);

        // Always show the scroll rail. Its thumb fills the rail when all
        // entries fit and shrinks proportionally when history overflows.
        roundedFill(dc, logScrollbarTrack_, RGB(11, 17, 28), 4, kBorder);
        const int trackHeight = std::max(
            1, static_cast<int>(logScrollbarTrack_.bottom -
                               logScrollbarTrack_.top));
        int thumbHeight = trackHeight;
        if (contentHeight > viewportHeight) {
            thumbHeight = std::max(
                28, static_cast<int>(std::lround(
                    static_cast<double>(trackHeight) * viewportHeight /
                    static_cast<double>(contentHeight))));
            thumbHeight = std::min(trackHeight, thumbHeight);
        }
        const int thumbTravel = std::max(0, trackHeight - thumbHeight);
        const double scrollRatio = logMaxScrollPx_ > 0
            ? static_cast<double>(logScrollOffsetPx_) / logMaxScrollPx_
            : 0.0;
        const int thumbTop = logScrollbarTrack_.top +
            static_cast<int>(std::lround(thumbTravel * scrollRatio));
        logScrollbarThumb_ = rect(
            logScrollbarTrack_.left + 1, thumbTop,
            logScrollbarTrack_.right - 1, thumbTop + thumbHeight);
        roundedFill(dc, logScrollbarThumb_, RGB(76, 105, 133), 4,
                    RGB(91, 126, 157));

        RestoreDC(dc, saved);
        DeleteObject(logFont);
    }

    void copyMeasurementLogToClipboard_() {
        if (!component_) return;
        auto& measurement = component_->measurement();
        if (measurement.logLines.empty()) {
            measurement.statusMessage = "There are no measurement log entries to copy.";
            component_->statusText = measurement.statusMessage;
            requestRedraw();
            return;
        }

        const std::string utf8 = measurement.joinedLogText();
        const std::wstring wide = toWide(utf8);
        if (wide.empty() && !utf8.empty()) {
            measurement.statusMessage = "Could not convert the measurement log to Unicode text.";
            component_->statusText = measurement.statusMessage;
            requestRedraw();
            return;
        }
        if (wide.size() >=
            (std::numeric_limits<SIZE_T>::max() / sizeof(wchar_t))) {
            measurement.statusMessage = "Measurement log is too large for the Windows clipboard.";
            component_->statusText = measurement.statusMessage;
            requestRedraw();
            return;
        }

        const SIZE_T byteCount =
            (static_cast<SIZE_T>(wide.size()) + 1) * sizeof(wchar_t);
        HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, byteCount);
        if (!memory) {
            measurement.statusMessage = "Could not allocate memory for clipboard export.";
            component_->statusText = measurement.statusMessage;
            requestRedraw();
            return;
        }

        void* destination = GlobalLock(memory);
        if (!destination) {
            GlobalFree(memory);
            measurement.statusMessage = "Could not lock clipboard export memory.";
            component_->statusText = measurement.statusMessage;
            requestRedraw();
            return;
        }
        std::memcpy(destination, wide.c_str(), byteCount);
        GlobalUnlock(memory);

        if (!OpenClipboard(hwnd_)) {
            GlobalFree(memory);
            measurement.statusMessage = "Windows clipboard is busy; try copying again.";
            component_->statusText = measurement.statusMessage;
            requestRedraw();
            return;
        }

        bool transferred = false;
        if (EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, memory)) {
            transferred = true;
            memory = nullptr; // Clipboard owns the movable global memory now.
        }
        CloseClipboard();
        if (memory)
            GlobalFree(memory);

        if (transferred) {
            measurement.statusMessage =
                std::to_string(measurement.logLines.size()) +
                " measurement log entries copied to clipboard.";
        } else {
            measurement.statusMessage = "Could not place the measurement log on the Windows clipboard.";
        }
        component_->statusText = measurement.statusMessage;
        requestRedraw();
    }

    void scrollMeasurementLogBy_(int amount) {
        if (logMaxScrollPx_ <= 0 || amount == 0) return;
        logScrollOffsetPx_ = std::clamp(
            logScrollOffsetPx_ + amount, 0, logMaxScrollPx_);
        logFollowLatest_ = logScrollOffsetPx_ >= logMaxScrollPx_;
        requestRedraw();
    }

    void updateMeasurementLogScrollFromMouse_(int y) {
        const int thumbHeight = static_cast<int>(
            logScrollbarThumb_.bottom - logScrollbarThumb_.top);
        const int trackHeight = static_cast<int>(
            logScrollbarTrack_.bottom - logScrollbarTrack_.top);
        const int travel = trackHeight - thumbHeight;
        if (travel <= 0 || logMaxScrollPx_ <= 0) return;

        const int thumbTop = std::clamp(
            y - logThumbGrabOffset_,
            static_cast<int>(logScrollbarTrack_.top),
            static_cast<int>(logScrollbarTrack_.top) + travel);
        const double ratio = static_cast<double>(
            thumbTop - logScrollbarTrack_.top) / travel;
        logScrollOffsetPx_ = static_cast<int>(
            std::lround(ratio * logMaxScrollPx_));
        logFollowLatest_ = logScrollOffsetPx_ >= logMaxScrollPx_;
        requestRedraw();
    }

    void drawPresetsPage(HDC dc, int width, int top, int bottom) {
        drawPageHeading(dc, L"Instrument presets",
                        L"Choose a measured instrument, switch its tone, or remove a preset from your library.");

        const auto& browser = component_->presets();
        const int margin = 24;
        const int gap = 16;
        const int listWidth = (width - margin * 2 - gap) * 62 / 100;
        presetListCard_ = rect(margin, top + 58,
                               margin + listWidth, bottom - 6);
        const int detailLeft = presetListCard_.right + gap;
        RECT detailCard = rect(detailLeft, top + 58, width - margin, bottom - 6);
        drawCard(dc, presetListCard_);
        drawCard(dc, detailCard);

        drawText(dc, L"PRESET LIBRARY",
                 rect(presetListCard_.left + 18, presetListCard_.top + 14,
                      presetListCard_.right - 18, presetListCard_.top + 40),
                 10, kAccent, true);
        drawText(dc, std::to_wstring(browser.presets.size()) + L" PRESETS",
                 rect(presetListCard_.right - 150, presetListCard_.top + 14,
                      presetListCard_.right - 18, presetListCard_.top + 40),
                 8, kMuted, true, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

        const int rowTop = presetListCard_.top + 52;
        const int rowBottom = presetListCard_.bottom - 18;
        presetListViewport_ = rect(presetListCard_.left + 14, rowTop,
                                   presetListCard_.right - 14, rowBottom);
        constexpr int rowHeight = 62;
        const int visibleRows = std::max(
            1, static_cast<int>(
                (presetListViewport_.bottom - presetListViewport_.top) / rowHeight));
        const int maxOffset = std::max(
            0, static_cast<int>(browser.presets.size()) - visibleRows);
        presetScrollOffset_ = std::clamp(presetScrollOffset_, 0, maxOffset);
        // Follow selection changes made by a click, preset load, or
        // measurement completion, but do not snap the list back while the
        // user is intentionally scrolling an off-screen selection.
        if (browser.selectedIndex != lastPresetSelectedIndex_) {
            if (browser.selectedIndex >= 0 &&
                browser.selectedIndex < static_cast<int>(browser.presets.size())) {
                if (browser.selectedIndex < presetScrollOffset_)
                    presetScrollOffset_ = browser.selectedIndex;
                else if (browser.selectedIndex >= presetScrollOffset_ + visibleRows)
                    presetScrollOffset_ = browser.selectedIndex - visibleRows + 1;
            }
            lastPresetSelectedIndex_ = browser.selectedIndex;
        }

        presetRowRects_.clear();
        presetRowIndices_.clear();
        for (int row = 0; row < visibleRows; ++row) {
            const int index = presetScrollOffset_ + row;
            if (index >= static_cast<int>(browser.presets.size()))
                break;
            const auto& entry = browser.presets[static_cast<size_t>(index)];
            const int y = presetListViewport_.top + row * rowHeight;
            RECT area = rect(presetListViewport_.left, y,
                             presetListViewport_.right, y + rowHeight - 6);
            const bool selected = index == browser.selectedIndex;
            const bool active = entry.name == component_->currentProfileName();
            roundedFill(dc, area,
                        selected ? RGB(32, 70, 75) : kSurfaceRaised,
                        8, selected ? RGB(56, 139, 132) : kBorder);
            drawText(dc, toWide(entry.name),
                     rect(area.left + 14, area.top + 5,
                          area.right - 100, area.top + 29),
                     12, selected ? kAccent : kText, true,
                     DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            const std::wstring typeLabel = entry.isBuiltin
                ? L"BUILT-IN" : toWide(entry.category);
            drawText(dc, typeLabel,
                     rect(area.left + 14, area.top + 31,
                          area.right - 100, area.bottom - 3),
                     8, kMuted, true, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            if (active) {
                roundedFill(dc, rect(area.right - 88, area.top + 14,
                                     area.right - 12, area.top + 38),
                            RGB(28, 75, 67), 6);
                drawText(dc, L"ACTIVE",
                         rect(area.right - 84, area.top + 15,
                              area.right - 16, area.top + 37),
                         8, kAccent, true,
                         DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            } else if (entry.isBuiltin) {
                drawText(dc, L"DEFAULT",
                         rect(area.right - 88, area.top + 12,
                              area.right - 12, area.bottom - 8),
                         8, kMuted, true,
                         DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
            presetRowRects_.push_back(area);
            presetRowIndices_.push_back(index);
        }

        drawText(dc, L"PRESET DETAILS",
                 rect(detailCard.left + 18, detailCard.top + 14,
                      detailCard.right - 18, detailCard.top + 40),
                 10, kAccentBlue, true);
        const bool hasSelection =
            browser.selectedIndex >= 0 &&
            browser.selectedIndex < static_cast<int>(browser.presets.size());
        const PresetEntry* selectedEntry = hasSelection
            ? &browser.presets[static_cast<size_t>(browser.selectedIndex)]
            : nullptr;
        drawText(dc, selectedEntry ? toWide(selectedEntry->name) : L"No preset selected",
                 rect(detailCard.left + 18, detailCard.top + 58,
                      detailCard.right - 18, detailCard.top + 100),
                 17, kText, true, DT_LEFT | DT_TOP | DT_WORDBREAK);
        line(dc, detailCard.left + 18, detailCard.top + 112,
             detailCard.right - 18, detailCard.top + 112, kBorder);

        drawText(dc, L"ACTIVE INSTRUMENT",
                 rect(detailCard.left + 18, detailCard.top + 132,
                      detailCard.right - 18, detailCard.top + 152),
                 8, kMuted, true);
        drawText(dc, toWide(component_->currentProfileName()),
                 rect(detailCard.left + 18, detailCard.top + 155,
                      detailCard.right - 18, detailCard.top + 196),
                 12, kText, true, DT_LEFT | DT_TOP | DT_WORDBREAK);
        drawText(dc, L"LIBRARY STATUS",
                 rect(detailCard.left + 18, detailCard.top + 214,
                      detailCard.right - 18, detailCard.top + 234),
                 8, kMuted, true);
        drawText(dc, toWide(browser.statusMessage),
                 rect(detailCard.left + 18, detailCard.top + 237,
                      detailCard.right - 18, detailCard.top + 304),
                 9, kMuted, false, DT_LEFT | DT_TOP | DT_WORDBREAK);
        const bool canLoad = selectedEntry != nullptr;
        const bool canDelete = selectedEntry != nullptr &&
                               isPresetDeletable(*selectedEntry);
        presetLoadButton_ = rect(detailCard.left + 18, detailCard.bottom - 108,
                                 detailCard.right - 18, detailCard.bottom - 62);
        presetDeleteButton_ = rect(detailCard.left + 18, detailCard.bottom - 54,
                                   detailCard.right - 18, detailCard.bottom - 12);
        drawButton(dc, presetLoadButton_, L"LOAD SELECTED PRESET",
                   canLoad ? kAccent : kMuted);
        drawButton(dc, presetDeleteButton_,
                   canDelete ? L"DELETE PRESET" : L"BUILT-IN PRESET",
                   canDelete ? kWarning : kMuted);
        drawText(dc, L"DELETE removes the saved preset file. The sound already loaded in memory remains active until you switch instruments.",
                 rect(detailCard.left + 18, detailCard.bottom - 176,
                      detailCard.right - 18, detailCard.bottom - 116),
                 8, kMuted, false, DT_LEFT | DT_TOP | DT_WORDBREAK);
    }

    void scrollPresetList_(int delta) {
        if (!component_)
            return;
        const int step = delta < 0 ? -3 : 3;
        const int maxOffset = std::max(
            0, static_cast<int>(component_->presets().presets.size()) - 1);
        presetScrollOffset_ = std::clamp(presetScrollOffset_ + step, 0, maxOffset);
        requestRedraw();
    }

    void drawSettingsPage(HDC dc, int width, int top, int bottom) {
        drawPageHeading(dc, L"Device & performance settings",
                        L"Select Windows audio and MIDI devices and set the maximum simultaneous voices.");

        const int margin = 24;
        const int gap = 14;
        const int cardW = (width - margin * 2 - gap * 2) / 3;
        const int cardTop = top + 58;
        const int cardBottom = bottom - 6;

        const RECT audioCard = rect(margin, cardTop,
                                    margin + cardW, cardBottom);
        const RECT midiCard = rect(margin + cardW + gap, cardTop,
                                   margin + (cardW + gap) + cardW,
                                   cardBottom);
        const RECT polyCard = rect(margin + (cardW + gap) * 2, cardTop,
                                   width - margin, cardBottom);

        drawCard(dc, audioCard);
        drawText(dc, L"AUDIO OUTPUT",
                 rect(audioCard.left + 18, audioCard.top + 16,
                      audioCard.right - 18, audioCard.top + 44),
                 10, kAccent, true);

        drawText(dc, L"DRIVER",
                 rect(audioCard.left + 18, audioCard.top + 49,
                      audioCard.right - 18, audioCard.top + 66),
                 9, kMuted, true);
        audioDriverButton_ = rect(audioCard.left + 18, audioCard.top + 68,
                                  audioCard.right - 18, audioCard.top + 105);
        drawButton(dc, audioDriverButton_,
                   toWide(component_->audioDriverName), kAccent);

        drawText(dc, L"OUTPUT DEVICE",
                 rect(audioCard.left + 18, audioCard.top + 111,
                      audioCard.right - 18, audioCard.top + 128),
                 9, kMuted, true);
        drawText(dc, toWide(component_->audioDeviceName),
                 rect(audioCard.left + 18, audioCard.top + 130,
                      audioCard.right - 18, audioCard.top + 158),
                 11, kText, true, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        audioDeviceButton_ = rect(audioCard.left + 18, audioCard.top + 162,
                                  audioCard.right - 18, audioCard.top + 199);
        drawButton(dc, audioDeviceButton_, L"SELECT OUTPUT DEVICE", kAccentBlue);

        drawText(dc, L"SAMPLE RATE",
                 rect(audioCard.left + 18, audioCard.top + 205,
                      audioCard.right - 18, audioCard.top + 222),
                 9, kMuted, true);
        audioSampleRateButton_ = rect(
            audioCard.left + 18, audioCard.top + 224,
            audioCard.right - 18, audioCard.top + 261);
        drawButton(dc, audioSampleRateButton_,
                   toWide(component_->audioSampleRateName), kAccentBlue);

        drawText(dc, L"BUFFER SIZE",
                 rect(audioCard.left + 18, audioCard.top + 267,
                      audioCard.right - 18, audioCard.top + 284),
                 9, kMuted, true);
        audioBufferSizeButton_ = rect(
            audioCard.left + 18, audioCard.top + 286,
            audioCard.right - 18, audioCard.top + 323);
        drawButton(dc, audioBufferSizeButton_,
                   toWide(component_->audioBufferSizeName), kAccentBlue);

        drawText(dc, toWide(component_->audioConfigurationStatus),
                 rect(audioCard.left + 18, audioCard.top + 330,
                      audioCard.right - 14, audioCard.top + 369),
                 8, component_->audioDeviceName.find("Offline") !=
                        std::string::npos ? kWarning : kMuted,
                 false, DT_LEFT | DT_TOP | DT_WORDBREAK);
        line(dc, audioCard.left + 18, audioCard.top + 378,
             audioCard.right - 18, audioCard.top + 378, kBorder);
        drawText(dc, L"REAL-TIME AUDIO DIAGNOSTICS",
                 rect(audioCard.left + 18, audioCard.top + 382,
                      audioCard.right - 18, audioCard.top + 399),
                 8, kAccentBlue, true);

        const auto shortMs = [](float value) {
            std::wstring text = std::to_wstring(value);
            const size_t decimal = text.find(L'.');
            if (decimal != std::wstring::npos)
                text.resize(std::min(text.size(), decimal + 3));
            return text;
        };
        const auto waitMs = [](uint64_t value) {
            return static_cast<float>(value) / 1000000.0f;
        };
        const std::wstring diagnostics[9] = {
            L"CB " + std::to_wstring(component_->audioCallbackCount) +
                L" | " + std::to_wstring(component_->audioSampleRate) +
                L"Hz | Buf " + std::to_wstring(component_->audioBufferSize),
            L"PACKET " + std::to_wstring(component_->audioFramesAvailable) +
                L"/" + std::to_wstring(component_->audioPaddingFrames) +
                L" frames | Budget " + shortMs(component_->audioBudgetMs) + L"ms",
            L"RENDER " + shortMs(component_->audioRenderMs) + L"ms / max " +
                shortMs(component_->audioMaxRenderMs) + L"ms",
            L"TOTAL " + shortMs(component_->audioCallbackMs) + L"ms / max " +
                shortMs(component_->audioMaxCallbackMs) + L"ms",
            L"LOAD R/T " +
                std::to_wstring(static_cast<int>(component_->audioRenderLoad * 100.0f)) +
                L"/" +
                std::to_wstring(static_cast<int>(component_->audioCallbackLoad * 100.0f)) +
                L"% | OVERRUN R/T " +
                std::to_wstring(component_->audioRenderDeadlineMisses) + L"/" +
                std::to_wstring(component_->audioCallbackDeadlineMisses),
            L"NO-FRAMES " +
                std::to_wstring(component_->audioNoFramesWakeups),
            L"CALLBACK EXCEPTIONS " +
                std::to_wstring(component_->audioCallbackExceptions) +
                L" | GET/RELEASE " +
                std::to_wstring(component_->audioGetBufferFailures) + L"/" +
                std::to_wstring(component_->audioReleaseBufferFailures),
            L"WORKERS " + std::to_wstring(component_->audioParallelWorkerCount) +
                L" | WAIT " +
                shortMs(waitMs(component_->audioParallelLastWaitNs)) + L"/" +
                shortMs(waitMs(component_->audioParallelMaxWaitNs)) + L"ms",
            L"DISPATCH " +
                shortMs(waitMs(component_->audioParallelLastDispatchNs)) + L"/" +
                shortMs(waitMs(component_->audioParallelMaxDispatchNs)) +
                L"ms | " + toWide(component_->audioDiagnosticsFile)
        };
        for (size_t row = 0; row < 9; ++row) {
            const int y = audioCard.top + 401 + static_cast<int>(row) * 14;
            const bool warning =
                (row == 4 && component_->audioCallbackDeadlineMisses > 0) ||
                (row == 6 && component_->audioCallbackExceptions > 0);
            drawText(dc, diagnostics[row],
                     rect(audioCard.left + 18, y,
                          audioCard.right - 14, y + 14),
                     8, warning ? kWarning : kMuted,
                     row == 4 || row == 6, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        }

        drawCard(dc, midiCard);
        drawText(dc, L"WINMM MIDI INPUT",
                 rect(midiCard.left + 18, midiCard.top + 16,
                      midiCard.right - 18, midiCard.top + 44),
                 10, kAccent, true);
        drawText(dc, L"ACTIVE INPUT",
                 rect(midiCard.left + 18, midiCard.top + 68,
                      midiCard.right - 18, midiCard.top + 88),
                 9, kMuted, true);
        drawText(dc, toWide(component_->midiDeviceName),
                 rect(midiCard.left + 18, midiCard.top + 94,
                      midiCard.right - 18, midiCard.top + 151),
                 15, kText, true, DT_LEFT | DT_TOP | DT_WORDBREAK);
        midiDeviceButton_ = rect(midiCard.left + 18, midiCard.top + 176,
                                 midiCard.right - 18, midiCard.top + 222);
        drawButton(dc, midiDeviceButton_, L"SELECT MIDI INPUT", kAccentBlue);
        line(dc, midiCard.left + 18, midiCard.top + 244,
             midiCard.right - 18, midiCard.top + 244, kBorder);
        drawText(dc, L"INPUT ROUTING",
                 rect(midiCard.left + 18, midiCard.top + 264,
                      midiCard.right - 18, midiCard.top + 288),
                 9, kAccentBlue, true);
        drawText(dc, L"Note On/Off, sustain pedal, all-notes-off and pitch bend are routed to the synthesizer.",
                 rect(midiCard.left + 18, midiCard.top + 294,
                      midiCard.right - 18, midiCard.top + 390),
                 10, kMuted, false, DT_LEFT | DT_TOP | DT_WORDBREAK);

        drawCard(dc, polyCard);
        drawText(dc, L"POLYPHONY",
                 rect(polyCard.left + 18, polyCard.top + 16,
                      polyCard.right - 18, polyCard.top + 44),
                 10, kAccent, true);
        const int voices = static_cast<int>(std::lround(
            component_->getParameter("polyphony")));
        drawText(dc, std::to_wstring(voices) + L" VOICES",
                 rect(polyCard.left + 18, polyCard.top + 74,
                      polyCard.right - 18, polyCard.top + 126),
                 26, kText, true);
        drawText(dc, L"MAXIMUM SIMULTANEOUS NOTES",
                 rect(polyCard.left + 18, polyCard.top + 132,
                      polyCard.right - 18, polyCard.top + 154),
                 9, kMuted, true);

        const std::array<int, 4> presets{64, 128, 256, 384};
        const int presetGap = 8;
        const int presetW = (cardW - 44 - presetGap) / 2;
        for (int i = 0; i < 4; ++i) {
            const int row = i / 2;
            const int col = i % 2;
            const int x = polyCard.left + 18 + col * (presetW + presetGap);
            const int y = polyCard.top + 178 + row * 48;
            polyphonyPresetButtons_[static_cast<size_t>(i)] =
                rect(x, y, x + presetW, y + 38);
            const bool selected = voices == presets[static_cast<size_t>(i)];
            drawButton(dc, polyphonyPresetButtons_[static_cast<size_t>(i)],
                       std::to_wstring(presets[static_cast<size_t>(i)]) +
                           L" VOICES",
                       selected ? kAccent : kMuted);
        }

        const int parameterIndex = findParameterIndex("polyphony");
        if (parameterIndex >= 0) {
            drawText(dc, L"CUSTOM LIMIT",
                     rect(polyCard.left + 18, polyCard.top + 294,
                          polyCard.right - 18, polyCard.top + 316),
                     9, kMuted, true);
            drawParameterControl(dc,
                rect(polyCard.left + 18, polyCard.top + 322,
                     polyCard.right - 18, polyCard.top + 380),
                parameterIndex);
        }
        drawText(dc, L"All voice slots are preallocated before audio starts.",
                 rect(polyCard.left + 18, cardBottom - 48,
                      polyCard.right - 18, cardBottom - 20),
                 9, kMuted);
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
        if (key == VK_F4) { activeTab_ = Tab::Settings; requestRedraw(); return; }
        if (key == VK_F5) { activeTab_ = Tab::Presets; requestRedraw(); return; }
        if (activeTab_ == Tab::Presets && key == VK_DELETE) {
            const auto& presets = component_->presets().presets;
            const int selected = component_->presets().selectedIndex;
            if (selected >= 0 && selected < static_cast<int>(presets.size()) &&
                isPresetDeletable(presets[static_cast<size_t>(selected)]) &&
                MessageBoxW(hwnd_,
                    L"Delete the selected preset from your library? This cannot be undone.",
                    L"Delete instrument preset",
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES) {
                if (deletePresetCb_)
                    deletePresetCb_(selected);
                requestRedraw();
            }
            return;
        }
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
        if (activeTab_ == Tab::Measure &&
            contains(logCopyButton_, x, y)) {
            copyMeasurementLogToClipboard_();
            return;
        }
        if (activeTab_ == Tab::Measure &&
            contains(logScrollbarTrack_, x, y)) {
            if (contains(logScrollbarThumb_, x, y)) {
                draggingLogScrollbar_ = true;
                logThumbGrabOffset_ = y - logScrollbarThumb_.top;
            } else {
                scrollMeasurementLogBy_(
                    y < logScrollbarThumb_.top
                        ? -static_cast<int>(logViewport_.bottom -
                                            logViewport_.top)
                        : static_cast<int>(logViewport_.bottom -
                                           logViewport_.top));
            }
            return;
        }
        for (size_t i = 0; i < tabRects_.size(); ++i) {
            if (contains(tabRects_[i], x, y)) {
                activeTab_ = static_cast<Tab>(i);
                requestRedraw();
                return;
            }
        }

        if (activeTab_ == Tab::Presets) {
            for (size_t row = 0; row < presetRowRects_.size(); ++row) {
                if (contains(presetRowRects_[row], x, y)) {
                    component_->presets().selectedIndex =
                        presetRowIndices_[row];
                    requestRedraw();
                    return;
                }
            }
            if (contains(presetLoadButton_, x, y)) {
                const int selected = component_->presets().selectedIndex;
                if (loadPresetCb_)
                    loadPresetCb_(selected);
                requestRedraw();
                return;
            }
            if (contains(presetDeleteButton_, x, y)) {
                const auto& presets = component_->presets().presets;
                const int selected = component_->presets().selectedIndex;
                if (selected >= 0 && selected < static_cast<int>(presets.size()) &&
                    isPresetDeletable(presets[static_cast<size_t>(selected)]) &&
                    MessageBoxW(hwnd_,
                        L"Delete the selected preset from your library? This cannot be undone.",
                        L"Delete instrument preset",
                        MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES) {
                    if (deletePresetCb_)
                        deletePresetCb_(selected);
                }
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
                if (!isMeasureActive(component_->measurement().phase))
                    chooseLibraryFolder_();
                return;
            }
            if (contains(resultFolderButton_, x, y)) {
                if (!isMeasureActive(component_->measurement().phase))
                    chooseResultDirectory_();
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

        if (activeTab_ == Tab::Settings) {
            if (contains(audioDriverButton_, x, y)) {
                showDeviceMenu_(component_->audioDriverChoices,
                                component_->selectedAudioDriverId,
                                audioDriverButton_, audioDriverCb_);
                requestRedraw();
                return;
            }
            if (contains(audioDeviceButton_, x, y)) {
                showDeviceMenu_(component_->audioDeviceChoices,
                                component_->selectedAudioDeviceId,
                                audioDeviceButton_, audioDeviceCb_);
                requestRedraw();
                return;
            }
            if (contains(audioSampleRateButton_, x, y)) {
                showDeviceMenu_(component_->audioSampleRateChoices,
                                component_->selectedAudioSampleRateId,
                                audioSampleRateButton_, audioSampleRateCb_);
                requestRedraw();
                return;
            }
            if (contains(audioBufferSizeButton_, x, y)) {
                showDeviceMenu_(component_->audioBufferSizeChoices,
                                component_->selectedAudioBufferSizeId,
                                audioBufferSizeButton_, audioBufferSizeCb_);
                requestRedraw();
                return;
            }
            if (contains(midiDeviceButton_, x, y)) {
                showDeviceMenu_(component_->midiDeviceChoices,
                                component_->selectedMidiDeviceId,
                                midiDeviceButton_, midiDeviceCb_);
                requestRedraw();
                return;
            }
            const std::array<int, 4> presets{64, 128, 256, 384};
            for (size_t i = 0; i < polyphonyPresetButtons_.size(); ++i) {
                if (contains(polyphonyPresetButtons_[i], x, y)) {
                    component_->setParameter(
                        "polyphony", static_cast<float>(presets[i]));
                    requestRedraw();
                    return;
                }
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
        draggingLogScrollbar_ = false;
    }

    void onMouseMove(int x, int y) {
        if (draggingLogScrollbar_) {
            updateMeasurementLogScrollFromMouse_(y);
            return;
        }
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

    void showDeviceMenu_(
        const std::vector<GuiDeviceOption>& devices,
        const std::string& selectedId,
        const RECT& anchor,
        const DeviceFn& callback) {
        if (!hwnd_ || devices.empty() || !callback)
            return;

        HMENU menu = CreatePopupMenu();
        if (!menu)
            return;

        for (size_t i = 0; i < devices.size(); ++i) {
            const auto& item = devices[i];
            const UINT flags = MF_STRING |
                (item.id == selectedId ? MF_CHECKED : 0);
            const std::wstring label = toWide(item.name);
            AppendMenuW(menu, flags, static_cast<UINT_PTR>(i + 1),
                        label.empty() ? L"(Unnamed device)" : label.c_str());
        }

        POINT point{anchor.left, anchor.bottom};
        ClientToScreen(hwnd_, &point);
        const UINT command = TrackPopupMenu(
            menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
            point.x, point.y, 0, hwnd_, nullptr);
        DestroyMenu(menu);

        if (command == 0 || command > devices.size())
            return;
        callback(devices[static_cast<size_t>(command - 1)].id);
    }

    static std::wstring utf8ToWide_(const std::string& value) {
        if (value.empty()) return {};
        const int required = MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, value.c_str(), -1, nullptr, 0);
        if (required <= 1) return {};
        std::wstring result(static_cast<size_t>(required), L'\0');
        const int written = MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, value.c_str(), -1,
            result.data(), required);
        if (written != required) return {};
        result.resize(static_cast<size_t>(required - 1));
        return result;
    }

    static std::string widePathToUtf8_(const wchar_t* path) {
        if (!path || !*path)
            return {};
        const int required = WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, path, -1,
            nullptr, 0, nullptr, nullptr);
        if (required <= 1)
            return {};
        std::string utf8(static_cast<size_t>(required), '\0');
        const int written = WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, path, -1,
            utf8.data(), required, nullptr, nullptr);
        if (written != required)
            return {};
        utf8.resize(static_cast<size_t>(required - 1));
        return utf8;
    }

    void chooseLibraryFolder_() {
        chooseMeasurementFolder_(false);
    }

    void chooseResultDirectory_() {
        chooseMeasurementFolder_(true);
    }

    void chooseMeasurementFolder_(bool isResultDirectory) {
        if (!hwnd_ || !component_)
            return;

        bool expected = false;
        const auto active = folderDialogActive_;
        if (!active->compare_exchange_strong(
                expected, true, std::memory_order_acq_rel))
            return;

        component_->measurement().statusMessage = isResultDirectory
            ? "Opening the measurement output folder picker..."
            : "Opening the sample library folder picker...";
        component_->statusText = isResultDirectory
            ? "Choose where measurement files are saved..."
            : "Choose a sample library folder...";
        requestRedraw();

        const HWND owner = hwnd_;
        const std::string initialPath = isResultDirectory
            ? component_->measurement().resultDirectory
            : component_->measurement().libraryPath;
        try {
            std::thread([owner, active, initialPath, isResultDirectory]() {
                auto result = std::make_unique<FolderDialogResult>();
                result->isResultDirectory = isResultDirectory;
                const HRESULT comResult =
                    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                const bool comReady = SUCCEEDED(comResult);
                if (!comReady) {
                    result->error =
                        "Windows folder picker could not initialize its STA apartment.";
                } else {
                    IFileDialog* dialog = nullptr;
                    HRESULT hr = CoCreateInstance(
                        CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                        IID_PPV_ARGS(&dialog));
                    if (SUCCEEDED(hr) && dialog) {
                        DWORD options = 0;
                        hr = dialog->GetOptions(&options);
                        if (SUCCEEDED(hr)) {
                            hr = dialog->SetOptions(
                                options | FOS_PICKFOLDERS |
                                FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST |
                                FOS_NOCHANGEDIR);
                        }
                        if (SUCCEEDED(hr)) {
                            dialog->SetTitle(isResultDirectory
                                ? L"Choose where ASFI saves measurement results"
                                : L"Choose a piano sample library folder");
                            dialog->SetOkButtonLabel(L"Select Folder");

                            if (!initialPath.empty()) {
                                const std::wstring initialWide =
                                    utf8ToWide_(initialPath);
                                IShellItem* initialItem = nullptr;
                                if (!initialWide.empty() &&
                                    SUCCEEDED(SHCreateItemFromParsingName(
                                        initialWide.c_str(), nullptr,
                                        IID_PPV_ARGS(&initialItem)))) {
                                    dialog->SetFolder(initialItem);
                                    initialItem->Release();
                                }
                            }

                            hr = dialog->Show(owner);
                            if (SUCCEEDED(hr)) {
                                IShellItem* selected = nullptr;
                                if (SUCCEEDED(dialog->GetResult(&selected)) &&
                                    selected) {
                                    PWSTR path = nullptr;
                                    if (SUCCEEDED(selected->GetDisplayName(
                                            SIGDN_FILESYSPATH, &path))) {
                                        result->path =
                                            widePathToUtf8_(path);
                                        CoTaskMemFree(path);
                                    }
                                    selected->Release();
                                }
                            } else if (hr != HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
                                result->error =
                                    "Windows could not display the folder picker.";
                            }
                        } else {
                            result->error =
                                "Windows could not configure the folder picker.";
                        }
                        dialog->Release();
                    } else {
                        result->error =
                            "Windows folder picker service is unavailable.";
                    }
                    CoUninitialize();
                }

                active->store(false, std::memory_order_release);
                auto* payload = result.release();
                if (!PostMessageW(owner, kFolderDialogResultMessage, 0,
                                  reinterpret_cast<LPARAM>(payload))) {
                    delete payload;
                }
            }).detach();
        } catch (...) {
            active->store(false, std::memory_order_release);
            component_->measurement().statusMessage =
                "Could not start the Windows folder picker.";
            component_->statusText = "Folder selection failed.";
            requestRedraw();
        }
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
    RECT resultFolderButton_{};
    RECT measureButton_{};
    RECT logCopyButton_{};
    RECT logViewport_{};
    RECT logScrollbarTrack_{};
    RECT logScrollbarThumb_{};
    int logContentHeight_ = 0;
    int logMaxScrollPx_ = 0;
    int logScrollOffsetPx_ = 0;
    int logThumbGrabOffset_ = 0;
    bool logFollowLatest_ = true;
    bool draggingLogScrollbar_ = false;
    std::array<RECT, 5> tabRects_{};
    RECT presetListCard_{};
    RECT presetListViewport_{};
    RECT presetLoadButton_{};
    RECT presetDeleteButton_{};
    int presetScrollOffset_ = 0;
    int lastPresetSelectedIndex_ = -1;
    std::vector<RECT> presetRowRects_;
    std::vector<int> presetRowIndices_;
    RECT audioDeviceButton_{};
    RECT audioDriverButton_{};
    RECT audioSampleRateButton_{};
    RECT audioBufferSizeButton_{};
    RECT midiDeviceButton_{};
    std::array<RECT, 4> polyphonyPresetButtons_{};
    std::array<bool, 128> keyboardHeldNotes_{};
    std::shared_ptr<std::atomic<bool>> folderDialogActive_ =
        std::make_shared<std::atomic<bool>>(false);
    std::vector<Hit> paramHitRects_;
    std::vector<Hit> keyHitRects_;

    NoteFn noteOnCb_;
    NoteOffFn noteOffCb_;
    SustainFn sustainCb_;
    MeasureFn measureCb_;
    FolderPathFn resultDirectoryCb_;
    CancelMeasureFn cancelMeasureCb_;
    DeviceFn audioDeviceCb_;
    DeviceFn audioDriverCb_;
    DeviceFn audioSampleRateCb_;
    DeviceFn audioBufferSizeCb_;
    DeviceFn midiDeviceCb_;
    PresetActionFn loadPresetCb_;
    PresetActionFn deletePresetCb_;
};

} // namespace sfs

#endif // _WIN32
