// Types shared by the window (main), drawing (view), music (player), voice and install.
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d2d1.h>
#include <dwrite.h>
#include <winrt/base.h>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "request.h"

namespace notch {

inline constexpr wchar_t kWindowClass[] = L"SimpleNotchMusic";

enum : UINT {
    WM_NOTCH_OPEN = WM_APP + 1,  // sent by a second copy of the exe
    WM_NOTCH_SETUP,              // wParam ticket: yt-dlp.exe is being downloaded
    WM_NOTCH_READY,              // wParam ticket, lParam BOOL: the download finished
    WM_NOTCH_TRACK,              // wParam ticket, lParam Track*: title known, audio still loading
    WM_NOTCH_FOUND,              // wParam ticket, lParam Found*
    WM_NOTCH_COVER,              // lParam CoverArrival*
    WM_NOTCH_AUDIO,              // wParam play serial, lParam AudioEvent
    WM_NOTCH_VOICE,              // wParam ticket, lParam Speech*
    WM_NOTCH_MATCH,              // wParam ticket, lParam Found* (metadata only)
    WM_NOTCH_CALL,               // lParam std::function<void()>*, sent by a screen reader's thread
};

// Hands a value to the window thread, which takes ownership with Take.
template <class T>
void Post(HWND window, UINT message, WPARAM id, T value) {
    auto held = std::make_unique<T>(std::move(value));
    if (PostMessageW(window, message, id, reinterpret_cast<LPARAM>(held.get()))) held.release();
}

template <class T>
std::unique_ptr<T> Take(LPARAM lparam) {
    return std::unique_ptr<T>(reinterpret_cast<T*>(lparam));
}

// ---- view.cpp

struct Cover {
    int size = 0;
    std::vector<uint32_t> pixels;  // size * size, premultiplied BGRA
    uint32_t accent = 0xFFFFFF;    // 0xRRGGBB
};

enum class Mode { Input, Finding, Playing, Message, Panel };
enum class Bars { Rest, Level, Sweep };

// Everything that can be pointed at, focused or pressed. Track is the cover and words of the current song.
enum class Part { None, Track, Progress, Rewind, Toggle, Next, Field, Match, Row, Remove };
struct Target {
    Part part = Part::None;
    size_t row = 0;  // position in Scene::queue, for Row and Remove
    bool operator==(const Target& other) const { return part == other.part && row == other.row; }
    bool operator!=(const Target& other) const { return !(*this == other); }
};

struct PanelRow {
    uint64_t id = 0;  // a song keeps its id, so its row moves instead of being redrawn elsewhere
    std::wstring title, artist;
    std::shared_ptr<const Cover> cover;
};

// Colours as 0xRRGGBB. `plain` is Windows high contrast: nothing dimmed or tinted, states shown by outlines.
struct Palette {
    uint32_t fill = 0x0B0B0C, ink = 0xFFFFFF, accent = 0xFFFFFF, disabled = 0xFFFFFF;
    bool plain = false;
};

// What the pill shows. The view works out size, position and motion from this.
struct Scene {
    Mode mode = Mode::Message;
    Bars bars = Bars::Rest;
    std::wstring text;    // placeholder, typed or heard words, title, or message; in the panel, empty with nothing loaded
    std::wstring artist;  // Playing and Panel
    bool placeholder = false;
    bool caret = false;             // drawn now; the window blinks it
    size_t cursor = 0, anchor = 0;  // in the typed words, UTF-16 units; when they differ, what is between is selected
    std::shared_ptr<const Cover> cover;

    // Panel only.
    std::wstring field;           // the words typed into it
    std::wstring status;          // shown where the match would be
    PanelRow match;               // no title: none
    bool pending = false;         // the match is being looked up: its title is "Searching" and it has no artist, or, after
                                  // Enter, the typed words, with "Adding" as the artist
    std::vector<PanelRow> queue;  // all of it; the view scrolls
    bool similar = false;         // the queue is the app's own pick, which has no remove button
    bool playing = false;
    bool ready = false;  // the song is loaded, so it can be rewound and scrubbed
    Target focus;
    bool ring = false;  // the focus was moved with the keyboard, so it is drawn
};

// A damped spring, stepped by its owner in small fixed ticks.
struct Spring {
    float value = 0, velocity = 0, target = 0;
    float response = 0.3f, damping = 1;  // seconds of one undamped swing; damping 1 never overshoots

    void Step(float seconds) {
        const float omega = 6.2831853f / response;
        velocity += (omega * omega * (target - value) - 2 * damping * omega * velocity) * seconds;
        value += velocity * seconds;
    }
    bool Settled(float tolerance) const { return std::abs(value - target) < tolerance && std::abs(velocity) < tolerance * 20; }
    void Jump() {
        value = target;
        velocity = 0;
    }
};

uint32_t Accent(const std::vector<uint32_t>& bgra);

inline constexpr float kTallest = 468;  // DIP, the surface with the panel open; the window must fit the screen

class Island {
public:
    Island() = default;
    ~Island() { Release(); }
    Island(const Island&) = delete;
    Island& operator=(const Island&) = delete;

    void SetScale(float scale);
    void Release();              // drops the surface while hidden
    void SetMotion(bool animate) { animate_ = animate; }
    void SetPalette(const Palette& palette);

    void Set(const Scene& scene);           // new size targets; crossfades when what it shows changes
    void SetProgress(float position, float duration);  // seconds; repaints only when the picture changes
    void Point(Target over, bool pressed);             // hover and press feedback
    void Scroll(float rows);                           // the queue, by the wheel; fractions are fine
    void Reveal(size_t row);                           // brings a queue row into view

    // Points and boxes are in window pixels.
    bool Inside(POINT point) const;  // on the shape, not on its shadow
    Target Hit(POINT point) const;
    RECT Box(Target target) const;   // empty while it is not on screen
    float ProgressAt(LONG x) const;  // 0 to 1
    size_t CharAt(LONG x) const;     // the caret position in the typed words nearest to x
    RECT CaretBox() const;           // for the system caret: input methods, the emoji panel and Magnifier follow it
    void Show();                            // falls in, or falls back if it was leaving
    void Hide();                            // gathers into a drop and leaves upwards
    void Snap(float level);                 // jump to the end state
    bool Step(float seconds, float level);  // false once only an event can change anything
    bool Ambient() const;                   // nothing moves but the bars, so frames can be far apart
    bool Gone() const { return phase_ == Phase::Hidden; }
    RECT Draw();                            // the pixels repainted since the last call, empty if none

    HDC Dc() const { return dc_; }
    SIZE Size() const { return size_; }
    const uint32_t* Pixels() const { return pixels_; }
    D2D1_ROUNDED_RECT Outline() const;  // the shape as drawn now, in DIP
    const Spring& Top() const { return y_; }
    const Spring& Width() const { return width_; }
    const Spring& Height() const { return height_; }

private:
    enum class Phase { Hidden, Falling, Resting, Gathering, Rising };
    enum Style { kTitle, kBody, kNote, kMeta, kTime, kSmallTitle, kTen, kStyles };

    // The pill, DIP. The surface holds the widest shape, the dip below the rest line and the shadow.
    static constexpr float kSurfaceWidth = 424, kPillSurface = 104, kCentre = kSurfaceWidth / 2;
    static constexpr float kShadowReach = 21, kPillCorner = 20, kPanelCorner = 26;
    static constexpr float kPad = 13, kSmallBars = 22.5f, kBigBars = 27;
    static constexpr float kTextAfterBars = kPad + kSmallBars + 9;
    static constexpr float kBesideCover = 9 + 20 + 6;  // gap, cover and margin at the right end of the input
    static constexpr float kTextAfterCover = 8 + 44 + 12, kAfterText = 14 + kBigBars + 18;
    static constexpr float kMaxWidth = 380, kHigh = 32, kTypingHigh = 34, kPlayingHigh = 60;
    static constexpr float kPillBaseline = 21;  // placeholder, typed words and messages sit here, whatever the pill's height

    // The panel's grid. x is from the left edge or back from the right one, as they are now; y is from the top. The cover,
    // the times, the field, "Up next" and the row covers keep 14 from each side. The match and row backgrounds keep 8, so
    // at the bottom their corners are concentric with the panel's: 26 - 8 = 18. Words start 12 after the header's cover (74)
    // and 10 after a row's (58), and stop 18 from the right, or 26 in the field. The field's plus is 32 from the left; the
    // match's plus and a row's cross are 28 from the right.
    static constexpr float kWide = 344, kMargin = 14, kInset = 8, kEnd = 18, kFieldEnd = 26, kTool = 28;
    static constexpr float kHeader = 64, kLine = 80, kButtons = 118, kSpread = 64;
    static constexpr float kFieldHigh = 34, kFieldWords = 48, kBelow = 6, kRow = 44, kStatus = 34, kLabel = 28;
    static constexpr float kList = 3.5f * kRow, kCard = 12, kBottomCard = kPanelCorner - kInset, kListFade = 18;
    static constexpr float kSwap = 0.25f, kSlotSwap = 0.22f, kGhostFade = 0.12f;  // seconds

    // How a queue row is drawn now; rows_[i] belongs to the last panel's queue[i].
    struct RowState {
        uint64_t id = 0;
        Spring y{0, 0, 0, 0.32f, 0.85f}, lift{0, 0, 0, 0.14f}, cross{0, 0, 0, 0.14f};
        float in = 1, art = 1, glow = 0;  // fade of the row and of its cover, and the tint of one just added
        bool travelling = false;          // on its way from the match, above the others
    };
    struct Ghost { PanelRow item; float y = 0, age = 0; };  // a removed row, fading
    struct Slot { PanelRow item; std::wstring status; bool pending = false; };  // what is under the field
    struct Words {
        std::wstring text;
        Style style = kBody;
        winrt::com_ptr<IDWriteTextLayout> layout;
        float width = 0, base = 0;  // base: from the top of the layout to the baseline
        bool used = true;
    };
    struct Art {
        std::shared_ptr<const Cover> cover;
        float side = 0;  // DIP it was cut for
        winrt::com_ptr<ID2D1Bitmap> bitmap;
        bool used = true;
    };
    struct Halo { D2D1_RECT_F box{}; float radius = 0, bottom = 0; };  // the shape the focus ring goes round
    struct Line { float x, width, baseline; };                        // where typed words sit
    struct Sections { float field, list, height; };  // where a panel's come to rest; "Up next" starts at list

    // What layout and painting both ask.
    static float Ramp(float value, float from, float to);  // 0 up to from, 1 from to
    static float Lerp(float from, float to, float at);
    static bool Empty(D2D1_RECT_F box);
    static D2D1_RECT_F Grow(D2D1_RECT_F box, float by);
    static D2D1_RECT_F Around(float x, float y, float reach);
    static float Sweep(float time, int bar);  // the wait's sweep over the five bars, 0 to 1
    static float Offset(const winrt::com_ptr<IDWriteTextLayout>& layout, size_t position);
    static const std::wstring& TypedWords(const Scene& scene);
    static std::wstring Clock(int seconds);
    static Sections Arrange(const Scene& scene);
    static D2D1_RECT_F PillBars(float width, float height, float top, float side);

    bool Shown() const { return phase_ == Phase::Falling || phase_ == Phase::Resting; }
    bool Still() const;
    bool Moving() const;  // something is changing place, so nothing is snapped to pixels
    float Stretch() const;
    void Tick();
    void Finish();
    void Retarget(D2D1_SIZE_F size, float response, float damping, float trail = 1.25f);
    void CreateFormats();
    void CreateSurface();
    float BarTarget(int bar, float level) const;
    Words Layout(const std::wstring& text, Style style) const;  // cached
    D2D1_SIZE_F RestSize(const Scene& scene) const;
    void Rearrange(const Scene& scene, bool live);
    void Aim();
    void ScrollTo(float offset);
    void MoveCaret(const Scene& scene);
    void ScrollToCaret();
    template <class Self, class Visit> static void Locals(Self& self, Visit visit);

    float Wide() const;  // of the panel now: what hangs on its right is measured from this
    float View() const;
    float RowTop(size_t row) const;
    float SlotTop() const { return field_.value + kFieldHigh + kBelow; }
    D2D1_RECT_F RowBox(float top) const;
    D2D1_POINT_2F LineEnds() const;         // x and y: where the progress line starts and ends
    D2D1_RECT_F Spot(Target target) const;  // in the panel, from its left edge and top
    D2D1_RECT_F At(D2D1_RECT_F box) const;  // from there to the surface
    RECT Cells(D2D1_RECT_F box) const;      // the pixels a box touches
    Halo HaloOf(Target target) const;
    Halo RingNow() const;
    Line TypedLine(const Scene& scene, D2D1_SIZE_F rest) const;
    float CaretX(const Scene& scene, Line line, float scroll) const;
    D2D1_RECT_F CaretRect(const Scene& scene, Line line, float scroll) const;
    D2D1_RECT_F BarBox() const;
    float BarAlpha() const;
    void Mark(D2D1_RECT_F box);

    // draw.cpp
    void Ground(const D2D1_ROUNDED_RECT& shape, const RECT& area);
    void Edge(const D2D1_ROUNDED_RECT& shape, const RECT& area);
    void Contents(const D2D1_ROUNDED_RECT& shape);
    bool Seen(D2D1_RECT_F box) const;
    D2D1_COLOR_F Ink(float alpha) const;
    float Tone(float step) const { return palette_.plain ? 1 : step; }
    winrt::com_ptr<ID2D1LinearGradientBrush> Gradient(std::initializer_list<D2D1_GRADIENT_STOP> stops, D2D1_POINT_2F from,
                                                      D2D1_POINT_2F to);
    void Fill(D2D1_RECT_F box, float radius, D2D1_COLOR_F colour);
    void Card(D2D1_RECT_F box, float radius, float bottom, D2D1_COLOR_F colour, float stroke = 0);
    void Disc(D2D1_POINT_2F centre, float radius, D2D1_COLOR_F colour, float stroke = 0);
    void Cross(D2D1_POINT_2F centre, float arm, bool upright, D2D1_COLOR_F colour);
    void Text(const std::wstring& text, Style style, float x, float baseline, float width, D2D1_COLOR_F colour, float scroll = 0);
    void Artwork(const std::shared_ptr<const Cover>& cover, D2D1_RECT_F box, float radius, float alpha, float side);
    void Dots(D2D1_POINT_2F centre, bool sweeping, float alpha);
    void Header(const PanelRow& item, float open, float pill_width, float alpha);
    void Typed(const Scene& scene, Line line, const std::wstring& placeholder, float alpha, float scroll);
    void Pill(const Scene& scene, D2D1_SIZE_F rest, float alpha, float scroll);
    void Panel(const Scene& scene, float header, float body);
    void Scrub(const Scene& scene, float y, float alpha);
    void Transport(const Scene& scene, float y, float alpha);
    void SlotContent(const Slot& slot, float y, float alpha, float plus, float mark);
    void Song(const PanelRow& item, float y, float stop, float art, float alpha);
    void List(const Scene& scene, float alpha);
    void DrawBars();

    winrt::com_ptr<ID2D1Factory> d2d_;
    winrt::com_ptr<IDWriteFactory> dwrite_;
    winrt::com_ptr<IDWriteTextFormat> formats_[kStyles];
    winrt::com_ptr<IDWriteTypography> tabular_;
    winrt::com_ptr<ID2D1StrokeStyle> round_;
    winrt::com_ptr<ID2D1PathGeometry> next_, rewind_, toggle_shape_;
    float toggle_at_ = -1;  // the morph toggle_shape_ was built for
    winrt::com_ptr<ID2D1RenderTarget> target_;  // draws straight into the window's bitmap
    winrt::com_ptr<ID2D1SolidColorBrush> brush_;
    winrt::com_ptr<ID2D1LinearGradientBrush> veil_;  // fades the ends of the list into the fill
    mutable std::vector<Words> words_;
    std::vector<Art> art_;

    HDC dc_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    HGDIOBJ old_bitmap_ = nullptr;
    uint32_t* pixels_ = nullptr;
    SIZE size_{};
    float scale_ = 0;
    bool tall_ = false;  // the surface holds the panel
    Palette palette_;

    Scene scene_, previous_;
    D2D1_SIZE_F rest_{}, previous_rest_{};  // where each is laid out, DIP
    float empty_width_ = 0;                 // the input grows from the width it had with nothing typed
    uint32_t accent_ = 0xFFFFFF;
    float typed_scroll_ = 0, previous_scroll_ = 0;
    float position_ = 0, duration_ = 0;
    Target pointed_;
    bool pressed_ = false;

    Phase phase_ = Phase::Hidden;
    Spring y_, width_, height_;
    Spring side_{0, 0, 0, 0.32f};  // bars: 0 left, 0.5 centre, 1 right
    Spring tint_{0, 0, 0, 0.32f}, fade_{0, 0, 0, 0.22f}, ink_{0, 0, 0, 0.12f};
    Spring swell_{0, 0, 0, 0.25f, 0.7f};  // a hovered pill
    Spring open_{0, 0, 0, 0.36f, 0.86f};  // pill to panel
    Spring field_{14, 0, 14, 0.36f, 0.86f}, list_{48, 0, 48, 0.32f, 0.85f}, scroll_{0, 0, 0, 0.2f};
    Spring hover_[3] = {{0, 0, 0, 0.14f}, {0, 0, 0, 0.14f}, {0, 0, 0, 0.14f}};  // Rewind, Toggle, Next
    Spring press_[3] = {{0, 0, 0, 0.25f, 0.6f}, {0, 0, 0, 0.25f, 0.6f}, {0, 0, 0, 0.25f, 0.6f}};
    Spring toggle_{0, 0, 0, 0.22f, 0.9f}, knob_{0, 0, 0, 0.2f, 0.9f}, match_{0, 0, 0, 0.14f}, ring_{1, 0, 1, 0.18f};
    Spring line_{0, 0, 0, 0.3f, 0.9f};  // the progress line: 0 from margin to margin, 1 drawn back between the two times
    Halo ring_from_;

    std::vector<RowState> rows_;
    std::vector<Ghost> ghosts_;
    PanelRow header_, old_header_;
    Slot old_slot_;
    float swap_ = 1, slot_swap_ = 1, cover_in_ = 1;  // seconds since the header and the slot changed; the header cover's fade
    bool morph_ = false;                             // the playing pill's cover and words are on their way to or from the panel
    float pill_width_ = 240;
    D2D1_RECT_F pill_bars_{};  // where the bars start or end that way, from the top of the shape

    float tick_ = 0, gathered_ = 0;
    float bar_[5] = {};  // 0 to 1 of the travel a bar has
    float time_ = 0;
    bool held_ = false;    // still a drop: it spreads when it lands
    bool follow_ = false;  // typing: the words move with the edge of the shape
    bool animate_ = true;
    bool full_ = true, bars_moved_ = false, snap_ = false;
    D2D1_RECT_F marked_{}, clip_{};  // what to repaint when not all of it, and what the repaint under way covers
    RECT painted_{};                 // the pixels the shape and its shadow were last drawn in
};

// ---- player.cpp

enum class Status { Ok, Nothing, Unreachable };

struct Found {
    Status status = Status::Unreachable;
    Track track;
    std::filesystem::path file;
};

struct CoverArrival {
    std::string id;
    std::shared_ptr<const Cover> cover;  // null if it could not be loaded
};

struct Lookup;
std::shared_ptr<Lookup> StartSearch(HWND window, WPARAM ticket, const std::filesystem::path& data, const std::wstring& query);
std::shared_ptr<Lookup> StartTrack(HWND window, WPARAM ticket, const std::filesystem::path& data, const Track& track);
std::shared_ptr<Lookup> StartMatch(HWND window, WPARAM ticket, const std::filesystem::path& data, const std::wstring& query);
std::shared_ptr<Lookup> StartRadio(HWND window, WPARAM ticket, const std::filesystem::path& data, const std::string& seed);
void Cancel(std::shared_ptr<Lookup>& lookup);
void StartSetup(HWND window, WPARAM ticket, const std::filesystem::path& data);
void WaitForLookups();
void StartCover(HWND window, const std::string& id);

enum class AudioEvent : LPARAM { Started, Ended, Failed, PlayKey, PauseKey, NextKey };

namespace audio {
void Init(HWND window, bool muted);
void Play(const std::filesystem::path& file, const Track& track, bool paused);
void Pause();
void Resume();
void Seek(int seconds);        // relative
void SeekTo(float seconds);    // absolute
struct Time { float position = 0, duration = 0; };  // seconds
Time Now();
void Restart();
void Close();
void Duck(bool quiet);
bool Playing();
unsigned Serial();  // of the current Play, to discard events from an earlier one
}  // namespace audio

float Level(bool microphone);  // peak of the default endpoint, 0 to 1
void ReleaseMeters();

// ---- voice.cpp

struct Speech {
    enum Kind { Partial, Final, Off, Unavailable } kind;  // Off: "Online speech recognition" is disabled
    std::wstring text;
};

struct Listening;
std::shared_ptr<Listening> Listen(HWND window, WPARAM ticket);
void Cancel(std::shared_ptr<Listening>& listening);

// ---- access.cpp: the parts of the window for screen readers

struct Control {
    Target target;
    long role = 0, state = 0;  // ROLE_SYSTEM_*, STATE_SYSTEM_*
    std::wstring name, value, action;
};

// Called on the window thread only.
struct AccessHost {
    std::function<std::wstring()> name;               // of the window: what it is saying now
    std::function<std::vector<Control>()> controls;   // in reading order; child ids are positions in it, from 1
    std::function<RECT(Target)> box;                  // screen pixels
    std::function<void(Target)> act;                  // what a click would do
};
LRESULT OnGetObject(HWND window, WPARAM wparam, LPARAM lparam, const AccessHost& host);

// ---- install.cpp

std::filesystem::path ExePath();
std::filesystem::path InstallFolder();
bool Install();  // true when the installed copy has taken over and this process should exit
void Uninstall();

}  // namespace notch
