#pragma once

#include "SampleFreeSynthController.hpp"
#include "public.sdk/source/common/pluginview.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <windowsx.h>

#include <array>
#include <string>
#include <vector>

namespace sfs::vst3 {

class SampleFreeSynthEditorView final : public Steinberg::CPluginView {
public:
    explicit SampleFreeSynthEditorView(SampleFreeSynthController* controller);
    ~SampleFreeSynthEditorView() SMTG_OVERRIDE;

    Steinberg::tresult PLUGIN_API isPlatformTypeSupported(
        Steinberg::FIDString type) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API getSize(
        Steinberg::ViewRect* size) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API onSize(
        Steinberg::ViewRect* newSize) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API canResize() SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API checkSizeConstraint(
        Steinberg::ViewRect* rect) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API onKeyDown(
        Steinberg::char16 key, Steinberg::int16 keyCode,
        Steinberg::int16 modifiers) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API onKeyUp(
        Steinberg::char16 key, Steinberg::int16 keyCode,
        Steinberg::int16 modifiers) SMTG_OVERRIDE;

    void attachedToParent() SMTG_OVERRIDE;
    void removedFromParent() SMTG_OVERRIDE;

private:
    enum class Tab { Play, Sound };
    struct ParamHit {
        RECT area{};
        Steinberg::Vst::ParamID id = 0;
    };
    struct KeyHit {
        RECT area{};
        int note = -1;
    };

    static LRESULT CALLBACK WndProc(
        HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    static RECT makeRect(int left, int top, int right, int bottom);
    static bool contains(const RECT& rect, int x, int y) noexcept;
    static bool isBlackKey(int note) noexcept;
    static std::wstring noteName(int note);
    static wchar_t virtualKeyCharacter(WPARAM key) noexcept;

    void createChildWindow();
    void destroyChildWindow();
    void onPaint();
    void drawInterface(HDC dc, const RECT& client);
    void drawHeader(HDC dc, int width);
    void drawTabs(HDC dc, int width);
    void drawPlayPage(HDC dc, int width, int height);
    void drawSoundPage(HDC dc, int width, int height);
    void drawPiano(HDC dc, RECT area);
    void drawParameter(HDC dc, RECT area, Steinberg::Vst::ParamID id);
    void drawCard(HDC dc, RECT area, COLORREF fill);
    void drawText(HDC dc, const std::wstring& text, RECT area,
                  int size, COLORREF color, bool bold = false,
                  UINT flags = DT_LEFT | DT_VCENTER | DT_SINGLELINE |
                               DT_END_ELLIPSIS);
    void drawButton(HDC dc, RECT area, const std::wstring& text,
                    bool active = false);
    void line(HDC dc, int x1, int y1, int x2, int y2, COLORREF color);

    void onMouseDown(int x, int y);
    void onMouseMove(int x, int y);
    void onMouseUp();
    void updateMouseNote(int note);
    void pressNote(int note, float velocity = 0.85f);
    void releaseNote(int note);
    void releaseAllNotes();
    void setSustain(bool enabled);
    void shiftOctave(int amount);
    void beginParameterEdit(Steinberg::Vst::ParamID id, int x);
    void updateParameterEdit(int x);
    void endParameterEdit();
    void setParameterFromX(Steinberg::Vst::ParamID id, int x);
    bool handleKeyDown(wchar_t key);
    bool handleKeyUp(wchar_t key);

    SampleFreeSynthController* controller_ = nullptr;
    HWND hwnd_ = nullptr;
    WNDPROC previousWndProc_ = nullptr;
    Tab activeTab_ = Tab::Play;
    int keyStartNote_ = 48;
    int mouseNote_ = -1;
    Steinberg::Vst::ParamID editingParameter_ = 0;
    bool mouseDraggingPiano_ = false;
    bool sustainLatched_ = false;
    bool sustainKeyDown_ = false;
    std::array<unsigned char, 128> heldNoteSources_{};
    std::array<bool, 256> computerKeys_{};
    std::vector<ParamHit> paramHits_;
    std::vector<KeyHit> keyHits_;
    RECT sustainButton_{};
    RECT octaveDownButton_{};
    RECT octaveUpButton_{};
    RECT playTab_{};
    RECT soundTab_{};
};

} // namespace sfs::vst3
