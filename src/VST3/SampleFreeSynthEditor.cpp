#include "SampleFreeSynthEditor.hpp"

#include "Vst3EditorEvent.hpp"
#include "pluginterfaces/gui/iplugview.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <cwctype>
#include <string>

namespace sfs::vst3 {
namespace {
constexpr int kEditorWidth = 1120;
constexpr int kEditorHeight = 760;
constexpr COLORREF kBackground = RGB(12, 17, 28);
constexpr COLORREF kSurface = RGB(21, 29, 44);
constexpr COLORREF kRaised = RGB(29, 40, 59);
constexpr COLORREF kBorder = RGB(47, 63, 85);
constexpr COLORREF kText = RGB(239, 244, 251);
constexpr COLORREF kMuted = RGB(145, 163, 187);
constexpr COLORREF kAccent = RGB(58, 213, 184);
constexpr COLORREF kBlue = RGB(99, 162, 247);
constexpr COLORREF kWarning = RGB(245, 181, 91);

struct ParameterView {
    Steinberg::Vst::ParamID id;
    const wchar_t* name;
};

constexpr ParameterView kQuickParameters[] = {
    {kMasterVolumeId, L"MASTER"},
    {kBrightnessId, L"BRIGHTNESS"},
    {kAttackScaleId, L"ATTACK"},
    {kReleaseScaleId, L"RELEASE"}
};

constexpr ParameterView kSoundGroups[3][5] = {
    {
        {kMasterVolumeId, L"Master Volume"},
        {kBrightnessId, L"Brightness"},
        {kReverbId, L"Reverb"},
        {kSympatheticId, L"Sympathetic"},
        {kAttackScaleId, L"Attack Time"}
    },
    {
        {kDecayScaleId, L"Decay Time"},
        {kReleaseScaleId, L"Release Time"},
        {kInharmonicityId, L"Inharmonicity"},
        {kDetuneId, L"Tuning Offset"},
        {kResonanceId, L"Resonance"}
    },
    {
        {kHammerNoiseId, L"Hammer Noise"},
        {kMechanicalNoiseId, L"Mechanical Noise"},
        {kStereoWidthId, L"Stereo Width"},
        {0, nullptr},
        {0, nullptr}
    }
};

} // namespace

SampleFreeSynthEditorView::SampleFreeSynthEditorView(
    SampleFreeSynthController* controller)
    : CPluginView(nullptr), controller_(controller) {
    Steinberg::ViewRect initial{0, 0, kEditorWidth, kEditorHeight};
    setRect(initial);
}

SampleFreeSynthEditorView::~SampleFreeSynthEditorView() {
    releaseAllNotes();
    destroyChildWindow();
}

Steinberg::tresult PLUGIN_API
SampleFreeSynthEditorView::isPlatformTypeSupported(Steinberg::FIDString type) {
    return type && std::strcmp(type, Steinberg::kPlatformTypeHWND) == 0
        ? Steinberg::kResultTrue : Steinberg::kResultFalse;
}

Steinberg::tresult PLUGIN_API
SampleFreeSynthEditorView::getSize(Steinberg::ViewRect* size) {
    if (!size) return Steinberg::kInvalidArgument;
    *size = getRect();
    return Steinberg::kResultTrue;
}

Steinberg::tresult PLUGIN_API
SampleFreeSynthEditorView::onSize(Steinberg::ViewRect* newSize) {
    if (!newSize) return Steinberg::kInvalidArgument;
    const int width = newSize->right - newSize->left;
    const int height = newSize->bottom - newSize->top;
    if (width < 900 || height < 620)
        return Steinberg::kResultFalse;

    setRect(*newSize);
    if (hwnd_) {
        SetWindowPos(hwnd_, nullptr, 0, 0, width, height,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
    return Steinberg::kResultTrue;
}

Steinberg::tresult PLUGIN_API
SampleFreeSynthEditorView::canResize() {
    return Steinberg::kResultTrue;
}

Steinberg::tresult PLUGIN_API
SampleFreeSynthEditorView::checkSizeConstraint(Steinberg::ViewRect* viewRect) {
    if (!viewRect) return Steinberg::kInvalidArgument;
    int width = std::max(900, viewRect->right - viewRect->left);
    int height = std::max(620, viewRect->bottom - viewRect->top);
    width = std::min(width, 1800);
    height = std::min(height, 1200);
    viewRect->right = viewRect->left + width;
    viewRect->bottom = viewRect->top + height;
    return Steinberg::kResultTrue;
}

Steinberg::tresult PLUGIN_API
SampleFreeSynthEditorView::onKeyDown(
    Steinberg::char16 key, Steinberg::int16, Steinberg::int16) {
    return handleKeyDown(static_cast<wchar_t>(key))
        ? Steinberg::kResultTrue : Steinberg::kResultFalse;
}

Steinberg::tresult PLUGIN_API
SampleFreeSynthEditorView::onKeyUp(
    Steinberg::char16 key, Steinberg::int16, Steinberg::int16) {
    return handleKeyUp(static_cast<wchar_t>(key))
        ? Steinberg::kResultTrue : Steinberg::kResultFalse;
}

void SampleFreeSynthEditorView::attachedToParent() {
    createChildWindow();
}

void SampleFreeSynthEditorView::removedFromParent() {
    releaseAllNotes();
    destroyChildWindow();
}

void SampleFreeSynthEditorView::createChildWindow() {
    if (hwnd_ || !systemWindow)
        return;

    HWND parent = static_cast<HWND>(systemWindow);
    RECT client{};
    GetClientRect(parent, &client);
    const int width = std::max(900, static_cast<int>(client.right));
    const int height = std::max(620, static_cast<int>(client.bottom));

    // Subclass a standard child window instead of registering a process-wide
    // class whose window procedure would outlive this plug-in module.
    hwnd_ = CreateWindowExW(
        0, L"STATIC", L"",
        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN |
            WS_TABSTOP | SS_NOTIFY,
        0, 0, width, height, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!hwnd_)
        return;

    SetWindowLongPtrW(hwnd_, GWLP_USERDATA,
                      reinterpret_cast<LONG_PTR>(this));
    previousWndProc_ = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(hwnd_, GWLP_WNDPROC,
                          reinterpret_cast<LONG_PTR>(WndProc)));
    if (!previousWndProc_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
        return;
    }

    SetTimer(hwnd_, 1, 33, nullptr);
    SetFocus(hwnd_);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void SampleFreeSynthEditorView::destroyChildWindow() {
    if (!hwnd_) return;
    KillTimer(hwnd_, 1);
    DestroyWindow(hwnd_);
    hwnd_ = nullptr;
}

LRESULT CALLBACK SampleFreeSynthEditorView::WndProc(
    HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* self = reinterpret_cast<SampleFreeSynthEditorView*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<SampleFreeSynthEditorView*>(create->lpCreateParams);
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
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_TIMER:
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_LBUTTONDOWN:
        SetFocus(hwnd);
        SetCapture(hwnd);
        self->onMouseDown(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        return 0;
    case WM_MOUSEMOVE:
        self->onMouseMove(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        return 0;
    case WM_LBUTTONUP:
        self->onMouseUp();
        if (GetCapture() == hwnd) ReleaseCapture();
        return 0;
    case WM_MOUSEWHEEL:
        self->shiftOctave(GET_WHEEL_DELTA_WPARAM(wParam) > 0 ? 1 : -1);
        return 0;
    case WM_KEYDOWN: {
        const bool repeated =
            (static_cast<std::uint64_t>(lParam) & (1ull << 30)) != 0;
        const wchar_t key = virtualKeyCharacter(wParam);
        if (!repeated && key != 0) self->handleKeyDown(key);
        return key != 0 ? 0 : DefWindowProcW(hwnd, message, wParam, lParam);
    }
    case WM_KEYUP: {
        const wchar_t key = virtualKeyCharacter(wParam);
        if (key != 0) self->handleKeyUp(key);
        return key != 0 ? 0 : DefWindowProcW(hwnd, message, wParam, lParam);
    }
    case WM_KILLFOCUS:
        self->releaseAllNotes();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, 1);
        self->releaseAllNotes();
        return 0;
    case WM_NCDESTROY: {
        const auto previous = self->previousWndProc_;
        const LRESULT result = previous
            ? CallWindowProcW(previous, hwnd, message, wParam, lParam)
            : DefWindowProcW(hwnd, message, wParam, lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        self->previousWndProc_ = nullptr;
        self->hwnd_ = nullptr;
        return result;
    }
    default:
        return self->previousWndProc_
            ? CallWindowProcW(self->previousWndProc_, hwnd, message, wParam, lParam)
            : DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

RECT SampleFreeSynthEditorView::makeRect(
    int left, int top, int right, int bottom) {
    return RECT{left, top, right, bottom};
}

bool SampleFreeSynthEditorView::contains(
    const RECT& area, int x, int y) noexcept {
    return x >= area.left && x < area.right &&
           y >= area.top && y < area.bottom;
}

bool SampleFreeSynthEditorView::isBlackKey(int note) noexcept {
    switch ((note % 12 + 12) % 12) {
    case 1: case 3: case 6: case 8: case 10: return true;
    default: return false;
    }
}

std::wstring SampleFreeSynthEditorView::noteName(int note) {
    static constexpr const wchar_t* names[12] = {
        L"C", L"C#", L"D", L"D#", L"E", L"F",
        L"F#", L"G", L"G#", L"A", L"A#", L"B"
    };
    const int normalized = (note % 12 + 12) % 12;
    return std::wstring(names[normalized]) + std::to_wstring(note / 12 - 1);
}

wchar_t SampleFreeSynthEditorView::virtualKeyCharacter(WPARAM key) noexcept {
    if (key >= 'A' && key <= 'Z')
        return static_cast<wchar_t>(key - 'A' + 'a');
    if (key >= '0' && key <= '9')
        return static_cast<wchar_t>(key);
    if (key == VK_SPACE) return L' ';
    return 0;
}

void SampleFreeSynthEditorView::onPaint() {
    PAINTSTRUCT paint{};
    HDC target = BeginPaint(hwnd_, &paint);
    RECT client{};
    GetClientRect(hwnd_, &client);

    HDC memory = CreateCompatibleDC(target);
    HBITMAP bitmap = CreateCompatibleBitmap(
        target, std::max<LONG>(1, client.right),
        std::max<LONG>(1, client.bottom));
    HGDIOBJ oldBitmap = SelectObject(memory, bitmap);

    HBRUSH background = CreateSolidBrush(kBackground);
    FillRect(memory, &client, background);
    DeleteObject(background);

    drawInterface(memory, client);
    BitBlt(target, 0, 0, client.right, client.bottom,
           memory, 0, 0, SRCCOPY);

    SelectObject(memory, oldBitmap);
    DeleteObject(bitmap);
    DeleteDC(memory);
    EndPaint(hwnd_, &paint);
}

void SampleFreeSynthEditorView::drawText(
    HDC dc, const std::wstring& value, RECT area, int size,
    COLORREF color, bool bold, UINT flags) {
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

void SampleFreeSynthEditorView::drawCard(
    HDC dc, RECT area, COLORREF fill) {
    RECT shadow = area;
    OffsetRect(&shadow, 0, 3);
    HBRUSH shadowBrush = CreateSolidBrush(RGB(8, 12, 21));
    FillRect(dc, &shadow, shadowBrush);
    DeleteObject(shadowBrush);

    HBRUSH brush = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, kBorder);
    HGDIOBJ oldBrush = SelectObject(dc, brush);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    RoundRect(dc, area.left, area.top, area.right, area.bottom, 18, 18);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(brush);
    DeleteObject(pen);
}

void SampleFreeSynthEditorView::line(
    HDC dc, int x1, int y1, int x2, int y2, COLORREF color) {
    HPEN pen = CreatePen(PS_SOLID, 1, color);
    HGDIOBJ old = SelectObject(dc, pen);
    MoveToEx(dc, x1, y1, nullptr);
    LineTo(dc, x2, y2);
    SelectObject(dc, old);
    DeleteObject(pen);
}

void SampleFreeSynthEditorView::drawButton(
    HDC dc, RECT area, const std::wstring& label, bool active) {
    HBRUSH brush = CreateSolidBrush(active ? RGB(31, 69, 75) : kRaised);
    HPEN pen = CreatePen(PS_SOLID, 1, active ? kAccent : kBorder);
    HGDIOBJ oldBrush = SelectObject(dc, brush);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    RoundRect(dc, area.left, area.top, area.right, area.bottom, 14, 14);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(brush);
    DeleteObject(pen);
    drawText(dc, label, area, 10, active ? kAccent : kText, true,
             DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

void SampleFreeSynthEditorView::drawMeter(
    HDC dc, RECT area, float amount, COLORREF color) {
    HBRUSH base = CreateSolidBrush(RGB(39, 51, 70));
    FillRect(dc, &area, base);
    DeleteObject(base);
    const float value = std::clamp(amount, 0.0f, 1.0f);
    if (value <= 0.001f) return;
    RECT active = area;
    active.right = active.left + std::max(
        3, static_cast<int>((active.right - active.left) * value));
    HBRUSH fill = CreateSolidBrush(color);
    FillRect(dc, &active, fill);
    DeleteObject(fill);
}

void SampleFreeSynthEditorView::drawInterface(
    HDC dc, const RECT& client) {
    paramHits_.clear();
    keyHits_.clear();
    const int width = static_cast<int>(client.right);
    const int height = static_cast<int>(client.bottom);
    drawHeader(dc, width);
    drawTabs(dc, width);
    if (activeTab_ == Tab::Play)
        drawPlayPage(dc, width, height);
    else
        drawSoundPage(dc, width, height);

    line(dc, 0, height - 34, width, height - 34, kBorder);
    drawText(dc, L"ASFI  |  VST3 INSTRUMENT",
             makeRect(24, height - 31, 310, height - 4),
             9, kMuted, true);
    drawText(dc, L"PC KEYS: Z S X D C V G B H N J M  /  Q 2 W 3 E R 5 T 6 Y 7 U  /  SPACE: SUSTAIN",
             makeRect(320, height - 31, width - 24, height - 4),
             9, kMuted, false, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
}

void SampleFreeSynthEditorView::drawHeader(HDC dc, int width) {
    RECT header = makeRect(0, 0, width, 74);
    HBRUSH brush = CreateSolidBrush(RGB(17, 24, 38));
    FillRect(dc, &header, brush);
    DeleteObject(brush);
    line(dc, 0, 73, width, 73, kBorder);

    RECT logo = makeRect(24, 16, 66, 58);
    HBRUSH logoBrush = CreateSolidBrush(RGB(34, 66, 78));
    FillRect(dc, &logo, logoBrush);
    DeleteObject(logoBrush);
    drawText(dc, L"A", logo, 25, kAccent, true,
             DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    drawText(dc, L"ASFI", makeRect(82, 9, 190, 42), 23, kText, true);
    drawText(dc, L"ACOUSTIC PIANO  /  SAMPLE-FREE ENGINE",
             makeRect(84, 39, 520, 63), 10, kMuted, true);

    RECT chip = makeRect(width - 246, 17, width - 22, 58);
    drawCard(dc, chip, kSurface);
    drawText(dc, L"HOST MIDI INPUT",
             makeRect(chip.left + 14, chip.top + 5, chip.right - 10,
                      chip.top + 21), 9, kMuted, true);
    drawText(dc, L"READY FOR PLAYBACK",
             makeRect(chip.left + 14, chip.top + 21, chip.right - 10,
                      chip.bottom - 4), 11, kAccent, true);
}

void SampleFreeSynthEditorView::drawTabs(HDC dc, int width) {
    playTab_ = makeRect(24, 88, 180, 130);
    soundTab_ = makeRect(190, 88, 346, 130);
    drawButton(dc, playTab_, L"PLAY", activeTab_ == Tab::Play);
    drawButton(dc, soundTab_, L"SOUND", activeTab_ == Tab::Sound);
    drawText(dc, L"HOST-AUTOMATABLE CONTROLS",
             makeRect(width - 330, 88, width - 24, 130),
             10, kMuted, true, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
}

void SampleFreeSynthEditorView::drawParameter(
    HDC dc, RECT area, Steinberg::Vst::ParamID id) {
    const double raw = controller_ ? controller_->getParamNormalized(id) : 0.0;
    const float value = static_cast<float>(std::clamp(raw, 0.0, 1.0));

    const wchar_t* name = L"PARAMETER";
    for (const auto& item : kQuickParameters)
        if (item.id == id) name = item.name;
    for (const auto& group : kSoundGroups)
        for (const auto& item : group)
            if (item.id == id && item.name) name = item.name;

    drawText(dc, name,
             makeRect(area.left, area.top, area.right - 76, area.top + 22),
             9, kMuted, true);
    drawText(dc, std::to_wstring(static_cast<int>(std::lround(value * 100.0f))) + L"%",
             makeRect(area.right - 72, area.top, area.right, area.top + 22),
             10, kText, true, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

    RECT track = makeRect(area.left, area.top + 34, area.right, area.top + 43);
    HBRUSH base = CreateSolidBrush(RGB(39, 51, 70));
    FillRect(dc, &track, base);
    DeleteObject(base);
    RECT active = track;
    active.right = active.left + static_cast<int>(
        std::max(2L, static_cast<long>((track.right - track.left) * value)));
    HBRUSH fill = CreateSolidBrush(kAccent);
    FillRect(dc, &active, fill);
    DeleteObject(fill);
    const int knobX = std::clamp(active.right, track.left, track.right);
    RECT knob = makeRect(knobX - 5, track.top - 4, knobX + 5, track.bottom + 4);
    HBRUSH knobBrush = CreateSolidBrush(kText);
    FillRect(dc, &knob, knobBrush);
    DeleteObject(knobBrush);

    paramHits_.push_back({makeRect(area.left - 4, area.top - 4,
                                   area.right + 4, area.bottom + 6), id});
}

void SampleFreeSynthEditorView::drawPlayPage(
    HDC dc, int width, int height) {
    drawText(dc, L"Performance",
             makeRect(26, 145, 500, 179), 23, kText, true);
    drawText(dc, L"Play the instrument and shape its core character.",
             makeRect(28, 177, 760, 201), 11, kMuted);

    const int margin = 24;
    const int gap = 14;
    const int cardWidth = (width - margin * 2 - gap * 2) / 3;
    const int statTop = 211;
    const int statBottom = 278;
    const std::array<std::wstring, 3> statNames{
        L"INSTRUMENT", L"VOICE ENGINE", L"HOST CONTROL"
    };
    const std::array<std::wstring, 3> statValues{
        L"Acoustic Piano", L"128 Voice Polyphony", L"MIDI + Automation"
    };
    for (int i = 0; i < 3; ++i) {
        const int left = margin + i * (cardWidth + gap);
        RECT card = makeRect(left, statTop, left + cardWidth, statBottom);
        drawCard(dc, card, kSurface);
        drawText(dc, statNames[static_cast<size_t>(i)],
                 makeRect(left + 16, statTop + 9, left + cardWidth - 14,
                          statTop + 27), 9, kMuted, true);
        drawText(dc, statValues[static_cast<size_t>(i)],
                 makeRect(left + 16, statTop + 30, left + cardWidth - 14,
                          statBottom - 8), 16, kText, true);
    }

    RECT quick = makeRect(margin, 293, width - margin, 392);
    drawCard(dc, quick, kSurface);
    drawText(dc, L"QUICK TONE",
             makeRect(quick.left + 16, quick.top + 8,
                      quick.left + 150, quick.top + 27),
             10, kAccent, true);
    drawText(dc, L"Every control is linked to the host automation system.",
             makeRect(quick.left + 160, quick.top + 8,
                      quick.right - 16, quick.top + 27),
             9, kMuted);
    const int qGap = 30;
    const int qWidth = (quick.right - quick.left - 36 - qGap * 3) / 4;
    for (int i = 0; i < 4; ++i) {
        const int x = quick.left + 18 + i * (qWidth + qGap);
        drawParameter(dc, makeRect(x, quick.top + 39, x + qWidth,
                                   quick.bottom - 10),
                      kQuickParameters[i].id);
    }

    RECT piano = makeRect(margin, 407, width - margin, height - 46);
    drawCard(dc, piano, kSurface);
    drawText(dc, L"VIRTUAL PIANO",
             makeRect(piano.left + 18, piano.top + 11,
                      piano.left + 220, piano.top + 35),
             11, kAccent, true);
    drawText(dc, L"Click or drag across the keys. Use the computer keyboard or sustain pedal.",
             makeRect(piano.left + 18, piano.top + 36,
                      piano.left + 610, piano.top + 58),
             9, kMuted);

    const int controlY = piano.top + 14;
    sustainButton_ = makeRect(piano.right - 388, controlY,
                              piano.right - 268, controlY + 32);
    octaveDownButton_ = makeRect(piano.right - 254, controlY,
                                 piano.right - 216, controlY + 32);
    octaveUpButton_ = makeRect(piano.right - 208, controlY,
                               piano.right - 170, controlY + 32);
    drawButton(dc, sustainButton_, L"SUSTAIN", sustainLatched_ || sustainKeyDown_);
    drawButton(dc, octaveDownButton_, L"-");
    drawButton(dc, octaveUpButton_, L"+");
    drawText(dc, noteName(keyStartNote_) + L"  -  " + noteName(keyStartNote_ + 35),
             makeRect(piano.right - 160, controlY, piano.right - 18,
                      controlY + 32),
             10, kText, true, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

    drawPiano(dc, makeRect(piano.left + 18, piano.top + 70,
                           piano.right - 18, piano.bottom - 16));
}

void SampleFreeSynthEditorView::drawSoundPage(
    HDC dc, int width, int height) {
    drawText(dc, L"Sound design",
             makeRect(26, 145, 500, 179), 23, kText, true);
    drawText(dc, L"13 host-automatable parameters, grouped for fast editing.",
             makeRect(28, 177, 760, 201), 11, kMuted);

    const int margin = 24;
    const int gap = 14;
    const int top = 211;
    const int bottom = height - 46;
    const int cardWidth = (width - margin * 2 - gap * 2) / 3;
    const std::array<const wchar_t*, 3> titles{
        L"PLAY & ENVELOPE", L"RESONANCE & SPACE", L"MICROPHONE CHARACTER"
    };

    for (int column = 0; column < 3; ++column) {
        const int left = margin + column * (cardWidth + gap);
        RECT card = makeRect(left, top, left + cardWidth, bottom);
        drawCard(dc, card, kSurface);
        drawText(dc, titles[static_cast<size_t>(column)],
                 makeRect(card.left + 16, card.top + 13,
                          card.right - 16, card.top + 36),
                 10, kAccent, true);
        line(dc, card.left + 16, card.top + 43,
             card.right - 16, card.top + 43, kBorder);

        int visible = 0;
        for (int row = 0; row < 5; ++row)
            if (kSoundGroups[column][row].name) ++visible;
        const int rowHeight = (card.bottom - card.top - 58) / visible;
        int rowIndex = 0;
        for (int row = 0; row < 5; ++row) {
            const auto& parameter = kSoundGroups[column][row];
            if (!parameter.name) continue;
            const int y = card.top + 52 + rowIndex * rowHeight;
            drawParameter(dc, makeRect(card.left + 18, y + 7,
                card.right - 18, y + rowHeight - 7), parameter.id);
            ++rowIndex;
        }
    }
}

void SampleFreeSynthEditorView::drawPiano(HDC dc, RECT area) {
    constexpr int noteCount = 36;
    int whiteCount = 0;
    for (int offset = 0; offset < noteCount; ++offset)
        if (!isBlackKey(keyStartNote_ + offset)) ++whiteCount;

    const float whiteWidth = static_cast<float>(area.right - area.left) /
                             static_cast<float>(whiteCount);
    const int keyHeight = std::max(60, area.bottom - area.top);
    int whiteIndex = 0;

    for (int offset = 0; offset < noteCount; ++offset) {
        const int note = keyStartNote_ + offset;
        if (isBlackKey(note)) continue;
        const int x1 = area.left + static_cast<int>(
            std::lround(whiteIndex * whiteWidth));
        const int x2 = area.left + static_cast<int>(
            std::lround((whiteIndex + 1) * whiteWidth));
        RECT key = makeRect(x1 + 1, area.top, x2 - 1, area.top + keyHeight);

        HBRUSH brush = CreateSolidBrush(heldNoteSources_[static_cast<size_t>(note)]
            ? RGB(124, 239, 218) : RGB(230, 237, 246));
        HPEN pen = CreatePen(PS_SOLID, 1, heldNoteSources_[static_cast<size_t>(note)]
            ? kAccent : RGB(166, 183, 202));
        HGDIOBJ oldBrush = SelectObject(dc, brush);
        HGDIOBJ oldPen = SelectObject(dc, pen);
        RoundRect(dc, key.left, key.top, key.right, key.bottom, 7, 7);
        SelectObject(dc, oldBrush);
        SelectObject(dc, oldPen);
        DeleteObject(brush);
        DeleteObject(pen);

        if (note % 12 == 0)
            drawText(dc, noteName(note),
                makeRect(key.left + 2, key.bottom - 23,
                         key.right - 2, key.bottom - 5),
                9, RGB(72, 89, 109), true,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        keyHits_.push_back({key, note});
        ++whiteIndex;
    }

    whiteIndex = 0;
    const int blackWidth = std::max(13, static_cast<int>(whiteWidth * 0.58f));
    const int blackHeight = std::max(44, static_cast<int>(keyHeight * 0.62f));
    for (int offset = 0; offset < noteCount; ++offset) {
        const int note = keyStartNote_ + offset;
        if (!isBlackKey(note)) {
            ++whiteIndex;
            continue;
        }
        const int center = area.left + static_cast<int>(
            std::lround(whiteIndex * whiteWidth));
        RECT key = makeRect(center - blackWidth / 2, area.top,
                            center + blackWidth / 2, area.top + blackHeight);
        HBRUSH brush = CreateSolidBrush(heldNoteSources_[static_cast<size_t>(note)]
            ? RGB(33, 139, 132) : RGB(29, 39, 55));
        HPEN pen = CreatePen(PS_SOLID, 1, RGB(8, 12, 20));
        HGDIOBJ oldBrush = SelectObject(dc, brush);
        HGDIOBJ oldPen = SelectObject(dc, pen);
        RoundRect(dc, key.left, key.top, key.right, key.bottom, 6, 6);
        SelectObject(dc, oldBrush);
        SelectObject(dc, oldPen);
        DeleteObject(brush);
        DeleteObject(pen);

        RECT shine = makeRect(key.left + 4, key.top + 4,
                              key.right - 4, key.top + 7);
        HBRUSH shineBrush = CreateSolidBrush(
            heldNoteSources_[static_cast<size_t>(note)]
                ? RGB(145, 255, 232) : RGB(67, 86, 112));
        FillRect(dc, &shine, shineBrush);
        DeleteObject(shineBrush);
        keyHits_.push_back({key, note});
    }
}

void SampleFreeSynthEditorView::onMouseDown(int x, int y) {
    if (contains(playTab_, x, y)) {
        activeTab_ = Tab::Play;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    if (contains(soundTab_, x, y)) {
        activeTab_ = Tab::Sound;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    if (activeTab_ == Tab::Play) {
        if (contains(sustainButton_, x, y)) {
            sustainLatched_ = !sustainLatched_;
            setSustain(sustainLatched_ || sustainKeyDown_);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
        if (contains(octaveDownButton_, x, y)) {
            shiftOctave(-1);
            return;
        }
        if (contains(octaveUpButton_, x, y)) {
            shiftOctave(1);
            return;
        }
        for (auto it = keyHits_.rbegin(); it != keyHits_.rend(); ++it) {
            if (contains(it->area, x, y)) {
                mouseDraggingPiano_ = true;
                updateMouseNote(it->note);
                return;
            }
        }
    }
    for (const auto& hit : paramHits_) {
        if (contains(hit.area, x, y)) {
            beginParameterEdit(hit.id, x);
            return;
        }
    }
}

void SampleFreeSynthEditorView::onMouseMove(int x, int y) {
    if (editingParameter_ != 0) {
        updateParameterEdit(x);
        return;
    }
    if (GetCapture() == hwnd_ && mouseDraggingPiano_) {
        int note = -1;
        for (auto it = keyHits_.rbegin(); it != keyHits_.rend(); ++it) {
            if (contains(it->area, x, y)) {
                note = it->note;
                break;
            }
        }
        updateMouseNote(note);
    }
}

void SampleFreeSynthEditorView::onMouseUp() {
    endParameterEdit();
    mouseDraggingPiano_ = false;
    updateMouseNote(-1);
}

void SampleFreeSynthEditorView::updateMouseNote(int note) {
    if (note == mouseNote_) return;
    if (mouseNote_ >= 0) releaseNote(mouseNote_);
    mouseNote_ = note;
    if (mouseNote_ >= 0) pressNote(mouseNote_);
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void SampleFreeSynthEditorView::pressNote(int note, float velocity) {
    if (!controller_ || note < 0 || note >= 128) return;
    auto& sources = heldNoteSources_[static_cast<size_t>(note)];
    if (sources == 0) {
        EditorEvent event{EditorEventType::NoteOn, note,
                          std::clamp(velocity, 0.0f, 1.0f)};
        controller_->sendEditorEvent(event);
    }
    if (sources < 255) ++sources;
}

void SampleFreeSynthEditorView::releaseNote(int note) {
    if (!controller_ || note < 0 || note >= 128) return;
    auto& sources = heldNoteSources_[static_cast<size_t>(note)];
    if (sources == 0) return;
    --sources;
    if (sources == 0) {
        EditorEvent event{EditorEventType::NoteOff, note, 0.5f};
        controller_->sendEditorEvent(event);
    }
}

void SampleFreeSynthEditorView::releaseAllNotes() {
    if (!controller_) return;
    for (int note = 0; note < 128; ++note) {
        if (heldNoteSources_[static_cast<size_t>(note)] != 0) {
            EditorEvent event{EditorEventType::NoteOff, note, 0.5f};
            controller_->sendEditorEvent(event);
            heldNoteSources_[static_cast<size_t>(note)] = 0;
        }
    }
    computerKeys_.fill(false);
    mouseNote_ = -1;
    mouseDraggingPiano_ = false;
    sustainKeyDown_ = false;
    if (sustainLatched_) {
        sustainLatched_ = false;
        setSustain(false);
    } else {
        setSustain(false);
    }
}

void SampleFreeSynthEditorView::setSustain(bool enabled) {
    if (!controller_) return;
    EditorEvent event{EditorEventType::Sustain, 0, enabled ? 1.0f : 0.0f};
    controller_->sendEditorEvent(event);
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void SampleFreeSynthEditorView::shiftOctave(int amount) {
    const int next = std::clamp(keyStartNote_ + amount * 12, 24, 72);
    if (next == keyStartNote_) return;
    releaseAllNotes();
    keyStartNote_ = next;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void SampleFreeSynthEditorView::beginParameterEdit(
    Steinberg::Vst::ParamID id, int x) {
    if (!controller_) return;
    editingParameter_ = id;
    controller_->beginEdit(id);
    setParameterFromX(id, x);
}

void SampleFreeSynthEditorView::updateParameterEdit(int x) {
    if (editingParameter_ != 0)
        setParameterFromX(editingParameter_, x);
}

void SampleFreeSynthEditorView::endParameterEdit() {
    if (editingParameter_ != 0 && controller_)
        controller_->endEdit(editingParameter_);
    editingParameter_ = 0;
}

void SampleFreeSynthEditorView::setParameterFromX(
    Steinberg::Vst::ParamID id, int x) {
    if (!controller_) return;
    const auto found = std::find_if(paramHits_.begin(), paramHits_.end(),
        [id](const ParamHit& hit) { return hit.id == id; });
    if (found == paramHits_.end()) return;

    const int width = std::max(1L, found->area.right - found->area.left);
    const double value = std::clamp(
        static_cast<double>(x - found->area.left) / width, 0.0, 1.0);
    controller_->performEdit(id, value);
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

bool SampleFreeSynthEditorView::handleKeyDown(wchar_t key) {
    key = static_cast<wchar_t>(std::towlower(key));
    if (key == L' ') {
        if (!sustainKeyDown_) {
            sustainKeyDown_ = true;
            setSustain(true);
        }
        return true;
    }

    static constexpr wchar_t lowerRow[] = L"zsxdcvgbhnjm";
    static constexpr wchar_t upperRow[] = L"q2w3er5t6y7u";
    const auto* first = std::find(std::begin(lowerRow), std::end(lowerRow) - 1, key);
    int note = -1;
    if (first != std::end(lowerRow) - 1) {
        note = 60 + static_cast<int>(first - std::begin(lowerRow));
    } else {
        const auto* second = std::find(std::begin(upperRow), std::end(upperRow) - 1, key);
        if (second != std::end(upperRow) - 1)
            note = 72 + static_cast<int>(second - std::begin(upperRow));
    }
    if (note < 0 || key >= 256) return false;
    const size_t keyIndex = static_cast<size_t>(key);
    if (!computerKeys_[keyIndex]) {
        computerKeys_[keyIndex] = true;
        pressNote(note);
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    }
    return true;
}

bool SampleFreeSynthEditorView::handleKeyUp(wchar_t key) {
    key = static_cast<wchar_t>(std::towlower(key));
    if (key == L' ') {
        if (sustainKeyDown_) {
            sustainKeyDown_ = false;
            setSustain(sustainLatched_);
        }
        return true;
    }

    static constexpr wchar_t lowerRow[] = L"zsxdcvgbhnjm";
    static constexpr wchar_t upperRow[] = L"q2w3er5t6y7u";
    int note = -1;
    const auto* first = std::find(std::begin(lowerRow), std::end(lowerRow) - 1, key);
    if (first != std::end(lowerRow) - 1)
        note = 60 + static_cast<int>(first - std::begin(lowerRow));
    else {
        const auto* second = std::find(std::begin(upperRow), std::end(upperRow) - 1, key);
        if (second != std::end(upperRow) - 1)
            note = 72 + static_cast<int>(second - std::begin(upperRow));
    }
    if (note < 0 || key >= 256) return false;
    const size_t keyIndex = static_cast<size_t>(key);
    if (computerKeys_[keyIndex]) {
        computerKeys_[keyIndex] = false;
        releaseNote(note);
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    }
    return true;
}

} // namespace sfs::vst3
