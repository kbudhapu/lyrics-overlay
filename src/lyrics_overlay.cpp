// Lyrics overlay: an always-on-top, click-through box that shows the lyric
// line Spotify is currently playing, with the next line beneath it.
//
// The box has a fixed size that only the user changes. Text is fitted to it.
//
// Mouse:    hover over the box to reveal its two controls.
//           Padlock (top-right)     press and drag to move the box. A plain
//                                   click unlocks it so the whole box can be
//                                   dragged; click again to lock.
//           Grip (bottom-right)     drag to resize the box from that corner.
// Hotkeys:  Ctrl+Alt+L  show / hide
//           Ctrl+Alt+M  unlock / lock
//           Ctrl+Alt+]  lyrics 50 ms later     Ctrl+Alt+[  50 ms earlier
// The tray icon's menu has the same commands plus Quit.

#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <share.h>
#include <d2d1.h>
#include <dwrite.h>

#include "lyrics.h"
#include "spotify_session.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <iterator>
#include <string>
#include <thread>
#include <utility>

using namespace winrt;

namespace {

constexpr wchar_t kOverlayClass[] = L"LyricsOverlayWindow";
constexpr wchar_t kControlClass[] = L"LyricsOverlayControl";
constexpr wchar_t kIniSection[] = L"overlay";

constexpr UINT WM_APP_STATE = WM_APP + 1;   // Spotify's state changed
constexpr UINT WM_APP_LYRICS = WM_APP + 2;  // a lyrics fetch finished
constexpr UINT WM_APP_TRAY = WM_APP + 3;    // tray icon was clicked

enum : UINT_PTR { TIMER_LINE = 1, TIMER_SETTLE, TIMER_TOAST, TIMER_HOVER, TIMER_WATCH };

// Windows' media events are occasionally missed, which would leave the
// overlay blank while music plays. Re-reading Spotify's state this often
// bounds how long that can last.
constexpr UINT kWatchMs = 5000;
enum { CMD_TOGGLE = 1, CMD_MOVE, CMD_LATER, CMD_EARLIER, CMD_QUIT };

// A skip reports the new position ~80 ms before the new title. Waiting for
// the track to hold still avoids looking up a mix of two songs.
constexpr UINT kSettleMs = 250;
constexpr UINT kToastMs = 1500;
constexpr int kOffsetStepMs = 50;

// The window is click-through, so it gets no mouse messages; hovering is
// detected by polling the cursor position instead.
constexpr UINT kHoverPollMs = 60;
constexpr DWORD kControlLingerMs = 600;  // controls stay this long after leaving

// Sizes in 96-dpi units. The window is exactly the box.
constexpr float kDefaultW = 600.0f;
constexpr float kDefaultH = 96.0f;
// Text sizes before fitting; the fit scales both by the same factor.
constexpr float kMainSize = 28.0f;
constexpr float kSubSize = 17.0f;
constexpr float kLineGap = 3.0f;
constexpr float kMinMainPx = 11.0f;  // never fit smaller than this (96 dpi)
constexpr float kMinW = 260.0f;
constexpr float kMinH = 56.0f;
constexpr float kMaxH = 360.0f;
constexpr float kLockSize = 22.0f;
constexpr float kGripSize = 22.0f;
constexpr float kCornerMargin = 6.0f;
constexpr float kSideColumn = 34.0f;  // kept clear of text, for the controls

struct App {
    HWND overlay = nullptr;  // the visible box
    HWND control = nullptr;  // hidden window owning the tray icon and hotkeys
    SpotifySession session;
    std::wstring cacheDir;
    std::wstring iniPath;

    // Settings
    bool visible = true;
    bool moveMode = false;  // unlocked: takes clicks and can be dragged
    int offsetMs = 0;       // positive = show lyrics later
    bool sample = false;    // started with --sample: show fixed text

    // Track and lyrics
    TrackInfo shownTrack;  // the track `lyrics` belongs to
    bool haveShown = false;
    TrackInfo pending;     // a new track waiting to settle
    bool havePending = false;
    unsigned generation = 0;
    Lyrics lyrics;

    // What is on screen
    std::wstring mainText;
    std::wstring subText;
    std::wstring toast;

    // Mouse
    bool controlsShown = false;
    bool overControl = false;  // cursor is on a control, so clicks must land
    bool lockPressed = false;  // mouse is down on the padlock
    bool moving = false;       // ...and has been dragged, so this is a move
    bool resizing = false;
    DWORD lastHoverTick = 0;
    POINT dragStart{};         // cursor when the press began
    POINT dragStartPos{};      // window position then
    SIZE dragStartSize{};      // box size then

    // Drawing
    com_ptr<ID2D1Factory> d2d;
    com_ptr<IDWriteFactory> dwrite;
    com_ptr<ID2D1DCRenderTarget> target;
    com_ptr<IDWriteTextFormat> mainFormat;  // at kMainSize; layouts rescale it
    com_ptr<IDWriteTextFormat> iconFormat;
    HDC memDC = nullptr;
    HBITMAP dib = nullptr;
    int width = 0;   // box size in pixels
    int height = 0;
    int maxWidth = 0;
    float scale = 1.0f;  // monitor DPI / 96
};

App g;

std::wstring ExeDir() {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring p(path, n < MAX_PATH ? n : 0);
    auto slash = p.find_last_of(L'\\');
    return slash == std::wstring::npos ? L"" : p.substr(0, slash + 1);
}

// Appends a timestamped line to overlay.log beside the exe: what the overlay
// saw and did, for working out afterwards why lyrics did not show.
void Log(std::string const& text) {
    static FILE* file = nullptr;
    if (!file) {
        std::wstring path = ExeDir() + L"overlay.log";
        WIN32_FILE_ATTRIBUTE_DATA info{};
        bool big = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info) &&
                   (info.nFileSizeHigh || info.nFileSizeLow > 1024 * 1024);
        // Start over past 1 MB. Shared, so it can be read while this runs.
        file = _wfsopen(path.c_str(), big ? L"w" : L"a", _SH_DENYNO);
        if (!file) return;
    }
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(file, "%04d-%02d-%02d %02d:%02d:%02d  %s\n", t.wYear, t.wMonth, t.wDay, t.wHour,
            t.wMinute, t.wSecond, text.c_str());
    fflush(file);
}

std::string Describe(TrackInfo const& t) {
    return to_string(t.artist + L" - " + t.title);
}

bool SameTrack(TrackInfo const& a, TrackInfo const& b) {
    // Length is part of the identity: it is what picks the right version.
    return a.SameSong(b) && std::fabs(a.duration - b.duration) < 1.0;
}

bool Contains(D2D1_RECT_F const& r, POINT p) {
    return p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom;
}

// The padlock sits inside the box's top-right corner.
D2D1_RECT_F LockRect() {
    float size = kLockSize * g.scale, m = kCornerMargin * g.scale;
    return D2D1::RectF(g.width - m - size, m, g.width - m, m + size);
}

// The resize grip fills the box's bottom-right corner.
D2D1_RECT_F GripRect() {
    float size = kGripSize * g.scale;
    return D2D1::RectF(g.width - size, g.height - size, static_cast<float>(g.width),
                       static_cast<float>(g.height));
}

// ---- settings --------------------------------------------------------------

int ReadSetting(const wchar_t* key, int fallback) {
    return static_cast<int>(GetPrivateProfileIntW(kIniSection, key, fallback, g.iniPath.c_str()));
}

void WriteSetting(const wchar_t* key, int value) {
    WritePrivateProfileStringW(kIniSection, key, std::to_wstring(value).c_str(),
                               g.iniPath.c_str());
}

void SavePlacement() {
    RECT r;
    GetWindowRect(g.overlay, &r);
    WriteSetting(L"x", r.left);
    WriteSetting(L"y", r.top);
    WriteSetting(L"width", g.width);
    WriteSetting(L"height", g.height);
}

// ---- drawing ---------------------------------------------------------------

void CreateTarget() {
    auto props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);  // 96 dpi: one unit is one pixel, scaling is done by hand
    g.target = nullptr;
    check_hresult(g.d2d->CreateDCRenderTarget(&props, g.target.put()));
}

com_ptr<IDWriteTextFormat> MakeFormat(const wchar_t* family, DWRITE_FONT_WEIGHT weight,
                                      float size) {
    com_ptr<IDWriteTextFormat> f;
    check_hresult(g.dwrite->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                             DWRITE_FONT_STRETCH_NORMAL, size, L"", f.put()));
    f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    return f;
}

// Sets the box size and rebuilds the drawing surface: a 32-bit bitmap with
// per-pixel alpha that the layered window is updated from.
void SizeCanvas(int width, int height) {
    g.width = width;
    g.height = height;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(bmi.bmiHeader);
    bmi.bmiHeader.biWidth = g.width;
    bmi.bmiHeader.biHeight = -g.height;  // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(g.memDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    SelectObject(g.memDC, dib);
    if (g.dib) DeleteObject(g.dib);
    g.dib = dib;
}

// The next-line preview stays on one line and is cut with an ellipsis. The
// ellipsis takes its size from the format, so the format is made per size.
com_ptr<IDWriteTextFormat> MakeSubFormat(float size) {
    auto f = MakeFormat(L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, size);
    f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    com_ptr<IDWriteInlineObject> ellipsis;
    g.dwrite->CreateEllipsisTrimmingSign(f.get(), ellipsis.put());
    DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    f->SetTrimming(&trimming, ellipsis.get());
    return f;
}

void CreateGraphics() {
    check_hresult(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, g.d2d.put()));
    check_hresult(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                      reinterpret_cast<IUnknown**>(g.dwrite.put())));
    g.iconFormat = MakeFormat(L"Segoe MDL2 Assets", DWRITE_FONT_WEIGHT_NORMAL, 11.5f * g.scale);
    g.iconFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    g.mainFormat = MakeFormat(L"Segoe UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, kMainSize);
    g.memDC = CreateCompatibleDC(nullptr);
    SizeCanvas(g.width, g.height);
    CreateTarget();
}

com_ptr<IDWriteTextLayout> MakeLayout(std::wstring const& text,
                                      com_ptr<IDWriteTextFormat> const& format,
                                      float maxWidth, DWRITE_TEXT_METRICS& metrics) {
    com_ptr<IDWriteTextLayout> layout;
    metrics = {};
    if (text.empty()) return layout;
    if (FAILED(g.dwrite->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()),
                                          format.get(), maxWidth,
                                          static_cast<float>(g.height), layout.put())))
        return nullptr;
    layout->GetMetrics(&metrics);
    return layout;
}

void DrawControls(ID2D1SolidColorBrush* fill, ID2D1SolidColorBrush* ink,
                  ID2D1SolidColorBrush* dim) {
    const float s = g.scale;

    // Padlock, from the Windows icon font: open when unlocked.
    D2D1_RECT_F lock = LockRect();
    D2D1_POINT_2F c = D2D1::Point2F((lock.left + lock.right) / 2, (lock.top + lock.bottom) / 2);
    g.target->FillEllipse(D2D1::Ellipse(c, kLockSize * s / 2, kLockSize * s / 2), fill);
    g.target->DrawText(g.moveMode ? L"" : L"", 1, g.iconFormat.get(), lock, ink);

    // Resize grip: three diagonal strokes in the corner.
    const float m = 5.0f * s, step = 4.5f * s;
    const float right = g.width - m, bottom = g.height - m;
    for (int i = 1; i <= 3; ++i) {
        g.target->DrawLine(D2D1::Point2F(right - i * step, bottom),
                           D2D1::Point2F(right, bottom - i * step), dim, 1.5f * s);
    }
}

void Render() {
    std::wstring main = g.toast.empty() ? g.mainText : g.toast;
    std::wstring sub = g.toast.empty() ? g.subText : L"";
    if (g.moveMode) {
        if (main.empty()) main = L"Lyrics appear here";
        sub = L"Drag to move. Click the lock when done.";
    }
    bool show = g.moveMode || (g.visible && !main.empty());
    if (!show) {
        ShowWindow(g.overlay, SW_HIDE);
        return;
    }

    const float w = static_cast<float>(g.width);
    const float h = static_cast<float>(g.height);
    const float maxText = std::max(40.0f, w - 2 * kSideColumn * g.scale);
    const float maxHeight = std::max(20.0f, h - 2 * std::max(6.0f * g.scale, h * 0.09f));
    const DWRITE_TEXT_RANGE all{0, static_cast<UINT32>(main.size())};

    // The box never changes size, so the text is fitted to it. `fit` scales
    // the current line and the preview together; it is the largest value at
    // which both fit the box's width and height, with the preview always
    // shown. Text width and line height grow in proportion to font size, so
    // the line is measured once at its base size.
    DWRITE_TEXT_METRICS mm{}, sm{};
    auto mainLayout = MakeLayout(main, g.mainFormat, 100000.0f, mm);
    float fit = 1.0f;
    bool wrap = false;
    if (mainLayout) {
        mainLayout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        mainLayout->GetMetrics(&mm);
        const float lineW = std::max(1.0f, mm.width);
        const float lineH = std::max(1.0f, mm.height);
        const float below = sub.empty() ? 0.0f : kLineGap + kSubSize * lineH / kMainSize;

        // Option 1: the line on one row.
        fit = std::min(maxHeight / (lineH + below), maxText / lineW);

        // Option 2: the line on two rows, when that allows clearly larger
        // text (a long line in a narrow or tall box). Word breaks decide
        // whether a size really wraps to two rows, so step down until one does.
        float two = maxHeight / (2 * lineH + below);
        for (int i = 0; i < 14 && two > fit * 1.25f; ++i, two *= 0.94f) {
            mainLayout->SetMaxWidth(maxText);
            mainLayout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            mainLayout->SetFontSize(kMainSize * two, all);
            mainLayout->GetMetrics(&mm);
            if (mm.lineCount <= 2 && mm.width <= maxText + 0.5f) {
                fit = two;
                wrap = true;
                break;
            }
        }

        fit = std::max(fit, kMinMainPx * g.scale / kMainSize);
        mainLayout->SetMaxWidth(maxText);
        mainLayout->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP
                                         : DWRITE_WORD_WRAPPING_NO_WRAP);
        mainLayout->SetFontSize(kMainSize * fit, all);
        mainLayout->GetMetrics(&mm);
    }
    const float gap = kLineGap * fit;
    auto subLayout = MakeLayout(sub, MakeSubFormat(kSubSize * fit), maxText, sm);
    float contentH = mm.height + (subLayout ? gap + sm.height : 0.0f);
    float left = (w - maxText) / 2;
    float top = std::max(0.0f, (h - contentH) / 2);

    RECT rc{0, 0, g.width, g.height};
    g.target->BindDC(g.memDC, &rc);
    g.target->BeginDraw();
    g.target->Clear(D2D1::ColorF(0, 0, 0, 0));

    com_ptr<ID2D1SolidColorBrush> back, chip, text, dim;
    g.target->CreateSolidColorBrush(D2D1::ColorF(0.04f, 0.04f, 0.05f, 0.80f), back.put());
    g.target->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.16f), chip.put());
    g.target->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1.0f), text.put());
    g.target->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.62f), dim.put());

    // The same box locked or unlocked; unlocked only adds an outline.
    float radius = std::min(14.0f * g.scale, h / 4);
    D2D1_ROUNDED_RECT box = D2D1::RoundedRect(D2D1::RectF(1, 1, w - 1, h - 1), radius, radius);
    g.target->FillRoundedRectangle(box, back.get());
    if (g.moveMode) g.target->DrawRoundedRectangle(box, dim.get(), 1.5f * g.scale);

    if (mainLayout)
        g.target->DrawTextLayout(D2D1::Point2F(left, top), mainLayout.get(), text.get());
    if (subLayout)
        g.target->DrawTextLayout(D2D1::Point2F(left, top + mm.height + gap), subLayout.get(),
                                 dim.get());
    if (g.controlsShown || g.moveMode) DrawControls(chip.get(), text.get(), dim.get());

    if (g.target->EndDraw() == D2DERR_RECREATE_TARGET) {
        CreateTarget();
        return;  // drawn again on the next update
    }

    POINT src{0, 0};
    SIZE size{g.width, g.height};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(g.overlay, nullptr, nullptr, &size, g.memDC, &src, 0, &blend, ULW_ALPHA);
    // Re-assert topmost on every draw: other topmost windows can cover it.
    SetWindowPos(g.overlay, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void ShowToast(std::wstring text) {
    g.toast = std::move(text);
    SetTimer(g.overlay, TIMER_TOAST, kToastMs, nullptr);
    Render();
}

// ---- mouse -----------------------------------------------------------------

// Clicks pass through the box except while it is unlocked, being resized, or
// the cursor is on one of its controls.
void ApplyClickThrough() {
    bool passThrough = !(g.moveMode || g.resizing || g.lockPressed || g.overControl);
    LONG_PTR ex = GetWindowLongPtrW(g.overlay, GWL_EXSTYLE);
    LONG_PTR want = passThrough ? (ex | WS_EX_TRANSPARENT) : (ex & ~WS_EX_TRANSPARENT);
    if (want != ex) SetWindowLongPtrW(g.overlay, GWL_EXSTYLE, want);
}

void PollHover() {
    bool show = false, over = false;
    if (IsWindowVisible(g.overlay)) {
        POINT p;
        GetCursorPos(&p);
        ScreenToClient(g.overlay, &p);
        bool inBox = p.x >= 0 && p.y >= 0 && p.x < g.width && p.y < g.height;
        DWORD now = GetTickCount();
        bool active = g.moveMode || g.resizing || g.lockPressed || inBox;
        if (active) g.lastHoverTick = now;
        show = active || (g.controlsShown && now - g.lastHoverTick < kControlLingerMs);
        over = show && (Contains(LockRect(), p) || Contains(GripRect(), p));
    }
    bool changed = show != g.controlsShown;
    g.controlsShown = show;
    g.overControl = over;
    ApplyClickThrough();
    if (changed) Render();
}

// Resizes the box, keeping its top-left corner where it is.
void SetSize(int width, int height) {
    width = std::clamp(width, static_cast<int>(kMinW * g.scale), g.maxWidth);
    height = std::clamp(height, static_cast<int>(kMinH * g.scale),
                        static_cast<int>(kMaxH * g.scale));
    if (width == g.width && height == g.height) return;
    SizeCanvas(width, height);
    SetWindowPos(g.overlay, nullptr, 0, 0, width, height,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    Render();
}

void SetMoveMode(bool on) {
    g.moveMode = on;
    ApplyClickThrough();
    if (!on) SavePlacement();
    Render();
}

// ---- lyrics ----------------------------------------------------------------

void StartFetch() {
    unsigned gen = ++g.generation;
    TrackInfo track = g.shownTrack;
    std::wstring dir = g.cacheDir;
    HWND hwnd = g.overlay;
    std::thread([gen, track, dir, hwnd] {
        auto* result = new Lyrics;
        try {
            init_apartment();
            *result = GetLyrics(track, dir);
        } catch (...) {
            *result = Lyrics{};
        }
        if (!PostMessageW(hwnd, WM_APP_LYRICS, gen, reinterpret_cast<LPARAM>(result)))
            delete result;
    }).detach();
}

// Works out what should be on screen right now and when to look again.
void Update() {
    KillTimer(g.overlay, TIMER_LINE);
    std::wstring main, sub;
    if (g.sample) {
        // --sample: fixed text, to check how the box fits a long line.
        g.mainText = L"A fairly long sample line that has to fit inside the box somehow";
        g.subText = L"And a shorter line that comes up next";
        Render();
        return;
    }

    PlaybackState st = g.session.State();
    static bool wasRunning = false;
    if (st.running != wasRunning) {
        wasRunning = st.running;
        Log(st.running ? "Spotify session found" : "Spotify session lost");
    }
    bool ready = st.running && st.hasTimeline && !st.track.title.empty();
    if (!ready) {
        g.havePending = false;
        KillTimer(g.overlay, TIMER_SETTLE);
    } else if (!g.haveShown || !SameTrack(st.track, g.shownTrack)) {
        // A different track: show nothing until it settles and is looked up.
        if (!g.havePending || !SameTrack(st.track, g.pending)) {
            g.pending = st.track;
            g.havePending = true;
            SetTimer(g.overlay, TIMER_SETTLE, kSettleMs, nullptr);
        }
    } else {
        if (g.havePending) {
            g.havePending = false;
            KillTimer(g.overlay, TIMER_SETTLE);
        }
        if (g.lyrics.found && st.playing) {
            double pos = st.PositionNow() - g.offsetMs / 1000.0;
            auto const& lines = g.lyrics.lines;
            auto next = std::upper_bound(
                lines.begin(), lines.end(), pos,
                [](double p, LyricLine const& l) { return p < l.time; });
            if (next != lines.begin()) main = std::prev(next)->text;
            if (next != lines.end()) {
                // Intro or instrumental gap with more lyrics still to come.
                if (main.empty()) main = L"♪";
                sub = next->text;
                double ms = (next->time - pos) * 1000.0 + 1.0;
                SetTimer(g.overlay, TIMER_LINE,
                         static_cast<UINT>(std::clamp(ms, 10.0, 3600000.0)), nullptr);
            }
        }
    }

    if (main != g.mainText || sub != g.subText) {
        g.mainText = std::move(main);
        g.subText = std::move(sub);
        Render();
    }
}

void OnSettled() {
    KillTimer(g.overlay, TIMER_SETTLE);
    if (g.havePending) {
        PlaybackState st = g.session.State();
        if (st.running && SameTrack(st.track, g.pending)) {
            g.shownTrack = g.pending;
            g.haveShown = true;
            g.havePending = false;
            g.lyrics = Lyrics{};
            StartFetch();
        } else {
            g.havePending = false;  // it changed again; Update starts over
        }
    }
    Update();
}

// ---- commands --------------------------------------------------------------

void RunCommand(int cmd) {
    switch (cmd) {
    case CMD_TOGGLE:
        g.visible = !g.visible;
        WriteSetting(L"visible", g.visible);
        if (g.visible) ShowToast(L"Lyrics on");
        else Render();
        break;
    case CMD_MOVE:
        SetMoveMode(!g.moveMode);
        break;
    case CMD_LATER:
    case CMD_EARLIER:
        g.offsetMs += cmd == CMD_LATER ? kOffsetStepMs : -kOffsetStepMs;
        WriteSetting(L"offset_ms", g.offsetMs);
        Update();
        ShowToast(L"Lyrics delay " + std::to_wstring(g.offsetMs) + L" ms");
        break;
    case CMD_QUIT:
        DestroyWindow(g.overlay);
        break;
    }
}

void ShowTrayMenu() {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | (g.visible ? MF_CHECKED : 0), CMD_TOGGLE,
                L"Show lyrics\tCtrl+Alt+L");
    AppendMenuW(menu, MF_STRING | (g.moveMode ? MF_CHECKED : 0), CMD_MOVE,
                L"Unlock to move\tCtrl+Alt+M");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, CMD_LATER, L"Lyrics 50 ms later\tCtrl+Alt+]");
    AppendMenuW(menu, MF_STRING, CMD_EARLIER, L"Lyrics 50 ms earlier\tCtrl+Alt+[");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, CMD_QUIT, L"Quit");
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g.control);  // so the menu closes when clicking away
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, g.control, nullptr);
    PostMessageW(g.control, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

void AddTrayIcon(bool add) {
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g.control;
    nid.uID = 1;
    if (add) {
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = WM_APP_TRAY;
        nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        wcscpy_s(nid.szTip, L"Lyrics Overlay");
        Shell_NotifyIconW(NIM_ADD, &nid);
    } else {
        Shell_NotifyIconW(NIM_DELETE, &nid);
    }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_APP_STATE:
        Update();
        return 0;
    case WM_APP_LYRICS: {
        auto* result = reinterpret_cast<Lyrics*>(lp);
        if (static_cast<unsigned>(wp) == g.generation) {
            g.lyrics = std::move(*result);
            Log(Describe(g.shownTrack) + ": " +
                (g.lyrics.found ? std::to_string(g.lyrics.lines.size()) + " lines, "
                                : "no lyrics, ") + g.lyrics.source);
            Update();
        }
        delete result;
        return 0;
    }
    case WM_TIMER:
        if (wp == TIMER_LINE) {
            Update();
        } else if (wp == TIMER_SETTLE) {
            OnSettled();
        } else if (wp == TIMER_HOVER) {
            PollHover();
        } else if (wp == TIMER_WATCH) {
            g.session.Poll();
        } else if (wp == TIMER_TOAST) {
            KillTimer(hwnd, TIMER_TOAST);
            g.toast.clear();
            Render();
        }
        return 0;
    case WM_HOTKEY:
        RunCommand(static_cast<int>(wp));
        return 0;
    case WM_COMMAND:
        RunCommand(LOWORD(wp));
        return 0;
    case WM_APP_TRAY:
        if (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_LBUTTONUP) ShowTrayMenu();
        return 0;

    case WM_NCHITTEST:
        if (hwnd == g.overlay) {
            POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &p);
            if (Contains(LockRect(), p) || Contains(GripRect(), p)) return HTCLIENT;
            // Unlocked, dragging anywhere else on the box moves it.
            return g.moveMode ? HTCAPTION : HTTRANSPARENT;
        }
        break;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;  // clicking a control must not steal focus
    case WM_SETCURSOR:
        if (hwnd == g.overlay && LOWORD(lp) == HTCLIENT) {
            POINT p;
            GetCursorPos(&p);
            ScreenToClient(hwnd, &p);
            SetCursor(LoadCursorW(nullptr, Contains(GripRect(), p) ? IDC_SIZENWSE : IDC_HAND));
            return TRUE;
        }
        break;
    case WM_LBUTTONDOWN: {
        POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        bool onGrip = Contains(GripRect(), p), onLock = Contains(LockRect(), p);
        if (onGrip || onLock) {
            g.resizing = onGrip;
            g.lockPressed = onLock;
            g.moving = false;
            g.dragStartSize = SIZE{g.width, g.height};
            RECT r;
            GetWindowRect(hwnd, &r);
            g.dragStartPos = POINT{r.left, r.top};
            GetCursorPos(&g.dragStart);
            SetCapture(hwnd);
            ApplyClickThrough();
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (g.resizing || g.lockPressed) {
            POINT c;
            GetCursorPos(&c);
            int dx = c.x - g.dragStart.x, dy = c.y - g.dragStart.y;
            if (g.resizing) {
                // The corner follows the cursor, as when resizing a window.
                SetSize(g.dragStartSize.cx + dx, g.dragStartSize.cy + dy);
            } else {
                // Holding the padlock and dragging moves the box; a press
                // that stays put is a click, handled on release.
                int slop = static_cast<int>(4 * g.scale);
                if (!g.moving && (std::abs(dx) > slop || std::abs(dy) > slop)) g.moving = true;
                if (g.moving)
                    SetWindowPos(hwnd, nullptr, g.dragStartPos.x + dx, g.dragStartPos.y + dy, 0,
                                 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
        return 0;
    case WM_LBUTTONUP: {
        POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        bool clickedLock = g.lockPressed && !g.moving && Contains(LockRect(), p);
        if (g.resizing || g.lockPressed) ReleaseCapture();  // ends in WM_CAPTURECHANGED
        if (clickedLock) SetMoveMode(!g.moveMode);
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (g.resizing || g.lockPressed) {
            bool changed = g.resizing || g.moving;
            g.resizing = g.lockPressed = g.moving = false;
            if (changed) SavePlacement();
            ApplyClickThrough();
        }
        return 0;
    case WM_EXITSIZEMOVE:
        if (hwnd == g.overlay) SavePlacement();
        return 0;

    case WM_DESTROY:
        if (hwnd == g.overlay) {
            AddTrayIcon(false);
            PostQuitMessage(0);
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void CreateWindows(HINSTANCE inst) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_SIZEALL);
    wc.lpszClassName = kOverlayClass;
    RegisterClassW(&wc);
    wc.lpszClassName = kControlClass;
    RegisterClassW(&wc);

    g.control = CreateWindowExW(WS_EX_TOOLWINDOW, kControlClass, L"Lyrics Overlay", WS_POPUP,
                                0, 0, 0, 0, nullptr, nullptr, inst, nullptr);

    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    HDC screen = GetDC(nullptr);
    g.scale = GetDeviceCaps(screen, LOGPIXELSX) / 96.0f;
    ReleaseDC(nullptr, screen);
    int workW = work.right - work.left;
    g.maxWidth = workW;

    // The saved box, or a default one centred near the bottom of the screen.
    g.width = std::clamp(ReadSetting(L"width", static_cast<int>(kDefaultW * g.scale)),
                         static_cast<int>(kMinW * g.scale), g.maxWidth);
    g.height = std::clamp(ReadSetting(L"height", static_cast<int>(kDefaultH * g.scale)),
                          static_cast<int>(kMinH * g.scale), static_cast<int>(kMaxH * g.scale));
    int x = ReadSetting(L"x", INT_MIN);
    int y = ReadSetting(L"y", INT_MIN);
    POINT probe{x + g.width / 2, y + g.height / 2};
    if (x == INT_MIN || y == INT_MIN || !MonitorFromPoint(probe, MONITOR_DEFAULTTONULL)) {
        x = work.left + (workW - g.width) / 2;
        y = work.bottom - g.height - static_cast<int>(40 * g.scale);
    }
    // Keep the whole box on its monitor so the corner controls are reachable.
    MONITORINFO mi{sizeof(mi)};
    probe = POINT{x + g.width / 2, y + g.height / 2};
    if (GetMonitorInfoW(MonitorFromPoint(probe, MONITOR_DEFAULTTONEAREST), &mi)) {
        x = std::clamp(x, static_cast<int>(mi.rcWork.left),
                       std::max(static_cast<int>(mi.rcWork.left),
                                static_cast<int>(mi.rcWork.right) - g.width));
        y = std::clamp(y, static_cast<int>(mi.rcWork.top),
                       std::max(static_cast<int>(mi.rcWork.top),
                                static_cast<int>(mi.rcWork.bottom) - g.height));
    }

    // Layered = per-pixel transparency; transparent = clicks pass through;
    // toolwindow + noactivate = no taskbar button and never takes focus.
    g.overlay = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kOverlayClass, L"Lyrics Overlay", WS_POPUP, x, y, g.width, g.height, nullptr, nullptr,
        inst, nullptr);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmdLine, int) {
    HANDLE once = CreateMutexW(nullptr, TRUE, L"LyricsOverlay.SingleInstance");
    if (!once || GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    g.sample = cmdLine && wcsstr(cmdLine, L"--sample") != nullptr;

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    std::wstring dir = ExeDir();
    g.cacheDir = dir + L"cache";
    g.iniPath = dir + L"settings.ini";
    g.visible = ReadSetting(L"visible", 1) != 0;
    g.offsetMs = ReadSetting(L"offset_ms", 0);

    try {
        init_apartment();
        CreateWindows(inst);
        if (!g.overlay || !g.control) return 1;
        CreateGraphics();
        HWND hwnd = g.overlay;
        g.session.Start([hwnd] { PostMessageW(hwnd, WM_APP_STATE, 0, 0); });
    } catch (hresult_error const& e) {
        MessageBoxW(nullptr, e.message().c_str(), L"Lyrics Overlay could not start",
                    MB_ICONERROR);
        return 1;
    }

    AddTrayIcon(true);
    const UINT mods = MOD_CONTROL | MOD_ALT | MOD_NOREPEAT;
    RegisterHotKey(g.control, CMD_TOGGLE, mods, 'L');
    RegisterHotKey(g.control, CMD_MOVE, mods, 'M');
    RegisterHotKey(g.control, CMD_LATER, mods, VK_OEM_6);    // ]
    RegisterHotKey(g.control, CMD_EARLIER, mods, VK_OEM_4);  // [
    SetTimer(g.overlay, TIMER_HOVER, kHoverPollMs, nullptr);
    SetTimer(g.overlay, TIMER_WATCH, kWatchMs, nullptr);
    Log("overlay started");
    Update();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    // Skip static teardown: media callbacks may still be arriving.
    ExitProcess(0);
}
