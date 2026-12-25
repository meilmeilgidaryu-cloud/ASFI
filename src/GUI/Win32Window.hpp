#pragma once

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <windowsx.h>
#include <objbase.h>
#include <shlobj.h>
#include <array>
#include <algorithm>
#include <string>
#include <functional>
#include <vector>
#include <cmath>
#include "MainComponent.hpp"

namespace sfs {

class Win32Window {
public:
    Win32Window() = default;
    ~Win32Window() { destroy(); }

    bool create(const std::string& /*title*/, int width, int height, MainComponent* component) {
        component_ = component;
        width_ = width;
        height_ = height;

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
        wc.lpfnWndProc = WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
        wc.lpszClassName = L"SampleFreeSynthWindow";
        wc.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
        RegisterClassExW(&wc);

        hwnd_ = CreateWindowExW(0, L"SampleFreeSynthWindow",
            L"SampleFreeSynth – Sample-Free Instrument Platform",
            WS_OVERLAPPEDWINDOW,
            CW_USEDEFAULT, CW_USEDEFAULT, width, height,
            nullptr, nullptr, GetModuleHandleW(nullptr), this);

        if (!hwnd_) return false;
        SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        ShowWindow(hwnd_, SW_SHOW);
        UpdateWindow(hwnd_);
        return true;
    }

    void destroy() {
        if (hwnd_) { DestroyWindow(hwnd_); hwnd_ = nullptr; }
    }

    bool processMessages() {
        MSG msg;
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

    HWND hwnd() const { return hwnd_; }

    using NoteFn = std::function<void(int note, float vel)>;
    using NoteOffFn = std::function<void(int note)>;
    using MeasureFn = std::function<void(const std::string& path)>;
    using CancelMeasureFn = std::function<void()>;
    void setNoteOnCallback(NoteFn cb) { noteOnCb_ = std::move(cb); }
    void setNoteOffCallback(NoteOffFn cb) { noteOffCb_ = std::move(cb); }
    void setMeasureCallback(MeasureFn cb) { measureCb_ = std::move(cb); }
    void setCancelMeasureCallback(CancelMeasureFn cb) { cancelMeasureCb_ = std::move(cb); }

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        Win32Window* self = reinterpret_cast<Win32Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self && msg != WM_CREATE)
            return DefWindowProcW(hwnd, msg, wParam, lParam);

        switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = reinterpret_cast<Win32Window*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            return 0;
        }
        case WM_PAINT: if (self) self->onPaint(); return 0;
        case WM_KEYDOWN: if (self) self->onKeyDown(static_cast<int>(wParam)); return 0;
        case WM_KEYUP: if (self) self->onKeyUp(static_cast<int>(wParam)); return 0;
        case WM_LBUTTONDOWN: if (self) self->onMouseDown(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)); return 0;
        case WM_LBUTTONUP: if (self) self->onMouseUp(); return 0;
        case WM_MOUSEMOVE: if (self) self->onMouseMove(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)); return 0;
        case WM_KILLFOCUS:
            if (self) self->releaseAllInputNotes_();
            return 0;
        case WM_ACTIVATEAPP:
            if (self && !wParam) self->releaseAllInputNotes_();
            return 0;
        case WM_DESTROY:
            if (self) self->releaseAllInputNotes_();
            PostQuitMessage(0);
            return 0;
        case WM_SIZE:
            if (self) { self->width_ = LOWORD(lParam); self->height_ = HIWORD(lParam); }
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    void onPaint() {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd_, &ps);
        RECT rc; GetClientRect(hwnd_, &rc);

        HBRUSH bg = CreateSolidBrush(RGB(28, 28, 34));
        FillRect(hdc, &rc, bg);
        DeleteObject(bg);
        SetBkMode(hdc, TRANSPARENT);

        if (!component_) { EndPaint(hwnd_, &ps); return; }

        int y = 10;
        auto text = [&](const std::wstring& s, int sz, COLORREF c = RGB(220,220,220)) {
            HFONT f = CreateFontW(sz, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
            HFONT old = (HFONT)SelectObject(hdc, f);
            SetTextColor(hdc, c);
            TextOutW(hdc, 14, y, s.c_str(), (int)s.size());
            SelectObject(hdc, old); DeleteObject(f);
            y += sz + 3;
        };
        auto textAt = [&](const std::wstring& s, int x, int top, int sz,
                          COLORREF color = RGB(220,220,220)) {
            HFONT f = CreateFontW(sz, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
            HFONT old = (HFONT)SelectObject(hdc, f);
            SetTextColor(hdc, color);
            TextOutW(hdc, x, top, s.c_str(), static_cast<int>(s.size()));
            SelectObject(hdc, old);
            DeleteObject(f);
        };

        text(L"SampleFreeSynth v0.1.0", 20, RGB(90, 170, 255));
        text(L"Profile: " + toWide(component_->currentProfileName()), 15, RGB(160, 220, 160));
        text(L"Status: " + toWide(component_->statusText), 14);
        text(L"Audio: " + toWide(component_->audioDeviceName) + L"  |  MIDI: " + toWide(component_->midiDeviceName), 13, RGB(150,150,150));
        text(L"Voices: " + std::to_wstring(component_->activeVoices) + L" / " + std::to_wstring(component_->polyphonySetting) +
             L"   CPU: " + std::to_wstring((int)(component_->cpuUsage * 100)) + L"%", 14);

        // Meters
        y += 6;
        text(L"Output", 13, RGB(180,180,90));
        auto& m = component_->meters()[0];
        drawMeterBar(hdc, 14, y, 320, 10, m.levelL, RGB(50, 180, 70));
        y += 14;
        drawMeterBar(hdc, 14, y, 320, 10, m.levelR, RGB(50, 180, 70));
        y += 22;

        // Compact two-column parameter layout leaves the measurement panel
        // and playable keyboard visible in the fixed-height standalone window.
        text(L"Parameters (drag sliders or use keys 1-9)", 13, RGB(180,180,90));
        paramHitRects_.clear();
        const auto& guiParameters = component_->parameters();
        constexpr int kParameterColumnWidth = 360;
        constexpr int kParameterSliderWidth = 300;
        constexpr int kParameterRowHeight = 34;
        const int parameterStartY = y;
        for (size_t index = 0; index < guiParameters.size(); ++index) {
            const auto& parameter = guiParameters[index];
            const int column = static_cast<int>(index % 2);
            const int row = static_cast<int>(index / 2);
            const int columnX = 14 + column * kParameterColumnWidth;
            const int rowY = parameterStartY + row * kParameterRowHeight;
            const float norm = (parameter.currentValue - parameter.minValue) /
                (parameter.maxValue - parameter.minValue + 1e-9f);
            const std::wstring label = toWide(parameter.name) + L"  " +
                std::to_wstring(parameter.currentValue).substr(0, 5);
            textAt(label, columnX, rowY, 12, RGB(200,200,200));

            RECT slider = {
                columnX, rowY + 16,
                columnX + kParameterSliderWidth, rowY + 29
            };
            paramHitRects_.push_back({slider, static_cast<int>(index)});
            HBRUSH track = CreateSolidBrush(RGB(50, 50, 60));
            FillRect(hdc, &slider, track);
            DeleteObject(track);

            RECT fill = slider;
            fill.right = fill.left + static_cast<int>(
                clamp(norm, 0.0f, 1.0f) * kParameterSliderWidth);
            HBRUSH fillBrush = CreateSolidBrush(RGB(70, 140, 220));
            FillRect(hdc, &fill, fillBrush);
            DeleteObject(fillBrush);
        }
        const int parameterRows =
            static_cast<int>((guiParameters.size() + 1) / 2);
        y = parameterStartY + parameterRows * kParameterRowHeight;

        // Measurement Studio panel
        y += 8;
        const auto measurementPhase = component_->measurement().phase;
        const bool measurementActive =
            measurementPhase == MeasurementStudioState::Phase::SelectingLibrary ||
            measurementPhase == MeasurementStudioState::Phase::Mapping ||
            measurementPhase == MeasurementStudioState::Phase::Analyzing;
        text(L"Measurement Studio", 15, RGB(180, 140, 255));
        text(L"Phase: " + toWide(phaseName(measurementPhase)), 13);
        text(L"Progress: " + std::to_wstring((int)(component_->measurement().progress * 100)) + L"%", 13);
        drawMeterBar(hdc, 14, y, 300, 8, component_->measurement().progress, RGB(140, 100, 220));
        y += 16;
        text(L"Msg: " + toWide(component_->measurement().statusMessage), 12, RGB(160,160,180));

        // The measure control becomes a cancel control while work is active.
        y += 10;
        measureBtn_ = {14, y, 160, y + 28};
        openFolderBtn_ = {170, y, 320, y + 28};
        drawButton(hdc, measureBtn_, measurementActive ? L"Cancel Measure" : L"Measure Folder");
        drawButton(hdc, openFolderBtn_, L"Choose Library Folder");
        y += 36;

        // Piano keys
        text(L"Keyboard (A S D F G H J K / click)", 13, RGB(140,140,140));
        keyHitRects_.clear();
        int keyX = 14;
        for (int n = 48; n <= 72; ++n) {
            bool black = isBlackKey(n);
            bool on = component_->keyboard().noteOn[n];
            int kw = black ? 12 : 16;
            int kh = black ? 30 : 44;
            RECT kr = {keyX, y, keyX + kw, y + kh};
            keyHitRects_.push_back({kr, n});
            HBRUSH br = CreateSolidBrush(on ? RGB(90, 190, 255) : (black ? RGB(35,35,40) : RGB(215,215,215)));
            FillRect(hdc, &kr, br); DeleteObject(br);
            keyX += black ? 13 : 17;
        }

        y += 56;
        text(L"Esc=Quit  |  M=Start Measure  |  Drag sliders  |  Click keys", 12, RGB(120,120,130));

        EndPaint(hwnd_, &ps);
    }

    void drawMeterBar(HDC hdc, int x, int y, int w, int h, float level, COLORREF col) {
        RECT track = {x, y, x + w, y + h};
        HBRUSH t = CreateSolidBrush(RGB(45, 45, 55));
        FillRect(hdc, &track, t); DeleteObject(t);
        RECT fill = {x, y, x + (int)(std::min(level, 1.0f) * w), y + h};
        HBRUSH f = CreateSolidBrush(col);
        FillRect(hdc, &fill, f); DeleteObject(f);
    }

    void drawButton(HDC hdc, RECT r, const std::wstring& label) {
        HBRUSH b = CreateSolidBrush(RGB(55, 55, 70));
        FillRect(hdc, &r, b); DeleteObject(b);
        FrameRect(hdc, &r, (HBRUSH)GetStockObject(GRAY_BRUSH));
        SetTextColor(hdc, RGB(210, 210, 220));
        HFONT f = CreateFontW(14, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
            0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HFONT old = (HFONT)SelectObject(hdc, f);
        DrawTextW(hdc, label.c_str(), -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(hdc, old); DeleteObject(f);
    }

    void onKeyDown(int vk) {
        if (!component_) return;
        int note = keyToNote(vk);
        if (note >= 0) {
            const size_t noteIndex = static_cast<size_t>(note);
            // Windows sends repeated WM_KEYDOWN messages while a key is held.
            // A musical key should emit one Note On until its matching Note Up.
            if (keyboardHeldNotes_[noteIndex])
                return;
            keyboardHeldNotes_[noteIndex] = true;
            component_->noteOnVisual(note, 0.85f);
            if (noteOnCb_) noteOnCb_(note, 0.85f);
            requestRedraw();
            return;
        }
        if (vk == VK_ESCAPE) { PostQuitMessage(0); return; }
        if (vk == 'M') {
            const auto phase = component_->measurement().phase;
            const bool active =
                phase == MeasurementStudioState::Phase::SelectingLibrary ||
                phase == MeasurementStudioState::Phase::Mapping ||
                phase == MeasurementStudioState::Phase::Analyzing;
            if (active) {
                if (cancelMeasureCb_) cancelMeasureCb_();
            } else {
                std::string path = component_->measurement().libraryPath;
                if (path.empty()) path = ".";
                if (measureCb_) measureCb_(path);
            }
            requestRedraw();
            return;
        }
        if (vk >= '1' && vk <= '9') {
            int idx = vk - '1';
            auto& params = component_->parameters();
            if (idx < (int)params.size()) {
                auto& p = const_cast<GuiParameter&>(params[idx]);
                float step = (p.maxValue - p.minValue) * 0.05f;
                component_->setParameter(p.id, p.currentValue + step);
                requestRedraw();
            }
        }
    }

    void onKeyUp(int vk) {
        int note = keyToNote(vk);
        if (note >= 0) {
            const size_t noteIndex = static_cast<size_t>(note);
            if (!keyboardHeldNotes_[noteIndex])
                return;
            keyboardHeldNotes_[noteIndex] = false;
            component_->noteOffVisual(note);
            if (noteOffCb_) noteOffCb_(note);
            requestRedraw();
        }
    }

    void releaseAllInputNotes_() noexcept {
        for (size_t note = 0; note < keyboardHeldNotes_.size(); ++note) {
            if (!keyboardHeldNotes_[note])
                continue;
            keyboardHeldNotes_[note] = false;
            if (component_)
                component_->noteOffVisual(static_cast<int>(note));
            if (noteOffCb_)
                noteOffCb_(static_cast<int>(note));
        }

        if (pressedKey_ >= 0) {
            if (component_)
                component_->noteOffVisual(pressedKey_);
            if (noteOffCb_)
                noteOffCb_(pressedKey_);
            pressedKey_ = -1;
        }
        requestRedraw();
    }

    void onMouseDown(int x, int y) {
        // Parameter sliders
        for (auto& [r, idx] : paramHitRects_) {
            if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) {
                draggingParam_ = idx;
                updateParamFromMouse(x, idx);
                return;
            }
        }
        // Piano keys
        for (auto& [r, note] : keyHitRects_) {
            if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) {
                component_->noteOnVisual(note, 0.8f);
                if (noteOnCb_) noteOnCb_(note, 0.8f);
                pressedKey_ = note;
                requestRedraw();
                return;
            }
        }
        // Choose the source sample library folder.
        if (x >= openFolderBtn_.left && x <= openFolderBtn_.right &&
            y >= openFolderBtn_.top && y <= openFolderBtn_.bottom) {
            BROWSEINFOW browseInfo{};
            browseInfo.hwndOwner = hwnd_;
            browseInfo.lpszTitle = L"Select a sample library folder";
            browseInfo.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE |
                                 BIF_EDITBOX | BIF_VALIDATE;

            // WASAPI setup may have already initialized this UI thread as MTA;
            // offline mode may have no COM apartment at all. Balance only a
            // successful initialization, and allow an existing COM mode.
            const HRESULT comResult =
                CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            const bool uninitializeCom = SUCCEEDED(comResult);
            PIDLIST_ABSOLUTE selected = nullptr;
            if (SUCCEEDED(comResult) || comResult == RPC_E_CHANGED_MODE)
                selected = SHBrowseForFolderW(&browseInfo);
            if (selected) {
                wchar_t selectedPath[MAX_PATH]{};
                if (SHGetPathFromIDListW(selected, selectedPath)) {
                    const int required = WideCharToMultiByte(
                        CP_UTF8, WC_ERR_INVALID_CHARS, selectedPath, -1,
                        nullptr, 0, nullptr, nullptr);
                    if (required > 1) {
                        // Include the terminator in the conversion buffer,
                        // then remove it from the stored UTF-8 path.
                        std::string utf8Path(static_cast<size_t>(required), '\\0');
                        const int written = WideCharToMultiByte(
                            CP_UTF8, WC_ERR_INVALID_CHARS, selectedPath, -1,
                            utf8Path.data(), required, nullptr, nullptr);
                        if (written == required) {
                            utf8Path.resize(static_cast<size_t>(required - 1));
                            component_->measurement().libraryPath = std::move(utf8Path);
                            component_->measurement().statusMessage =
                                "Selected library folder.";
                            component_->statusText = "Library folder selected.";
                        }
                    }
                }
                CoTaskMemFree(selected);
            }
            if (uninitializeCom)
                CoUninitialize();
            requestRedraw();
            return;
        }

        // Measure / cancel button
        if (x >= measureBtn_.left && x <= measureBtn_.right &&
            y >= measureBtn_.top && y <= measureBtn_.bottom) {
            const auto phase = component_->measurement().phase;
            const bool active =
                phase == MeasurementStudioState::Phase::SelectingLibrary ||
                phase == MeasurementStudioState::Phase::Mapping ||
                phase == MeasurementStudioState::Phase::Analyzing;
            if (active) {
                if (cancelMeasureCb_) cancelMeasureCb_();
            } else {
                std::string path = component_->measurement().libraryPath.empty()
                    ? "." : component_->measurement().libraryPath;
                if (measureCb_) measureCb_(path);
            }
            requestRedraw();
        }
    }

    void onMouseUp() {
        if (pressedKey_ >= 0) {
            component_->noteOffVisual(pressedKey_);
            if (noteOffCb_) noteOffCb_(pressedKey_);
            pressedKey_ = -1;
            requestRedraw();
        }
        draggingParam_ = -1;
    }

    void onMouseMove(int x, int y) {
        if (draggingParam_ >= 0) {
            updateParamFromMouse(x, draggingParam_);
        }
    }

    void updateParamFromMouse(int x, int idx) {
        auto& params = component_->parameters();
        if (idx < 0 || idx >= (int)params.size()) return;
        auto& p = const_cast<GuiParameter&>(params[idx]);
        if (idx >= static_cast<int>(paramHitRects_.size()))
            return;
        const RECT& slider = paramHitRects_[static_cast<size_t>(idx)].r;
        const int width = std::max(1L, slider.right - slider.left);
        const float norm = clamp(
            static_cast<float>(x - slider.left) / static_cast<float>(width),
            0.0f, 1.0f);
        float val = p.minValue + norm * (p.maxValue - p.minValue);
        component_->setParameter(p.id, val);
        requestRedraw();
    }

    static int keyToNote(int vk) {
        switch (vk) {
            case 'A': return 60; case 'S': return 62; case 'D': return 64;
            case 'F': return 65; case 'G': return 67; case 'H': return 69;
            case 'J': return 71; case 'K': return 72; case VK_SPACE: return 48;
            default: return -1;
        }
    }
    static bool isBlackKey(int midi) {
        int n = midi % 12;
        return n==1||n==3||n==6||n==8||n==10;
    }
    static std::wstring toWide(const std::string& s) {
        if (s.empty()) return L"";
        int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
        std::wstring w(n, 0);
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
        if (!w.empty() && w.back()==0) w.pop_back();
        return w;
    }
    static std::string phaseName(MeasurementStudioState::Phase p) {
        switch (p) {
            case MeasurementStudioState::Phase::Idle: return "Idle";
            case MeasurementStudioState::Phase::SelectingLibrary: return "Selecting";
            case MeasurementStudioState::Phase::Mapping: return "Mapping";
            case MeasurementStudioState::Phase::Analyzing: return "Analyzing";
            case MeasurementStudioState::Phase::Reviewing: return "Reviewing";
            case MeasurementStudioState::Phase::SavingProfile: return "Saving";
            case MeasurementStudioState::Phase::Done: return "Done";
            case MeasurementStudioState::Phase::Cancelled: return "Cancelled";
            case MeasurementStudioState::Phase::Error: return "Error";
        }
        return "?";
    }

    HWND hwnd_ = nullptr;
    MainComponent* component_ = nullptr;
    int width_ = 800, height_ = 700;
    NoteFn noteOnCb_;
    NoteOffFn noteOffCb_;
    MeasureFn measureCb_;
    CancelMeasureFn cancelMeasureCb_;

    struct Hit { RECT r; int id; };
    std::vector<Hit> paramHitRects_;
    std::vector<Hit> keyHitRects_;
    RECT measureBtn_{}, openFolderBtn_{};
    int draggingParam_ = -1;
    int pressedKey_ = -1;
    std::array<bool, 128> keyboardHeldNotes_{};
};

} // namespace sfs

#endif
