// The pill window: what it shows, what the user asks for, and what plays next.
#include "notch.h"

#include <dwmapi.h>
#include <oleacc.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <uiautomationcore.h>
#include <windowsx.h>

#include <initguid.h>  // late on purpose: it defines the GUIDs of the header below and no others
#include <uiautomationcoreapi.h>

#include <algorithm>
#include <chrono>
#include <deque>

namespace fs = std::filesystem;
using namespace notch;

namespace {

constexpr UINT_PTR kLeaveTimer = 1, kMatchTimer = 2, kStatusTimer = 3, kProgressTimer = 4, kBlinkTimer = 5;
constexpr size_t kMaxInput = 800;
constexpr float kSurfaceWidth = 424;  // DIP, of the view's surface; notch.h only gives the height

struct Song {
    uint64_t id = 0;  // given once, so a row stays the same row from the match to the header
    Track track;
    fs::path file;  // empty until downloaded
    std::shared_ptr<const Cover> cover;
    bool sought = false;  // its title has been looked up for the panel, found or not
};

enum class Voice { Ready, Off, Unavailable };

struct App {
    HWND window = nullptr;
    HWND previous = nullptr;  // gets the focus back
    HWND edit = nullptr;      // holds the typed words; the bitmap covers it
    HWND label = nullptr;     // names it for screen readers
    WNDPROC edit_proc = nullptr;
    POINT origin{};
    POINT parked{};  // where the pointer was when the pill came down
    RECT field{};    // where the edit control is
    fs::path data;
    std::wstring hotkey;
    Island island;
    bool open = false;     // the pill is meant to be on screen
    bool visible = false;  // the window is showing, which includes leaving
    bool saver = false;    // battery saver is on
    bool live = false;     // the window is marked as a live region
    Mode mode = Mode::Message;
    Scene shown;        // as last handed to the view
    std::wstring said;  // the last thing announced, until the title moves on

    std::wstring words;                 // what the edit control holds
    size_t cursor = 0, anchor = 0;      // its selection
    std::wstring composing, composed;   // an input method's text, and the words from before it began
    size_t composing_cursor = 0;
    bool blink = true;   // the caret is in its lit half
    bool typed = false;    // the words are the user's, not heard
    bool setting = false;  // the window is writing into the field itself
    std::shared_ptr<Listening> listening;
    WPARAM voice_ticket = 0;
    WPARAM hint = 0;             // the opening that showed the long hint
    Voice voice = Voice::Ready;  // how the last attempt went

    std::wstring message;  // Finding and Message text
    bool working = false;  // the message is waiting on something

    // Late results are recognised by their ticket.
    WPARAM ticket = 0, search_ticket = 0, upcoming_ticket = 0, match_ticket = 0, naming_ticket = 0;
    std::shared_ptr<Lookup> search, upcoming, matching, naming;
    uint64_t naming_id = 0;  // the queued song that `naming` is for
    uint64_t songs = 0;  // ids given out
    std::string seed;    // the song the user asked for, which the radio follows
    Song asked;          // the request being announced
    Song current, coming, next;
    std::deque<Song> queue;  // its front stays here until playback starts or the lookup fails
    bool ends = false;       // a spoken, typed or pasted list: it stops at its end instead of going on to similar songs
    bool want_next = false;  // the current song ended or was skipped before the next one arrived
    bool hold = false;       // pause also applies while a lookup is running

    Song match;           // for the words in the panel; while it is looked up, their text and no track id
    std::wstring adding;  // entered before its match arrived; it is added when that does
    std::wstring status;  // the panel's line where the match would be

    Target focus{Part::Field};
    uint64_t focus_id = 0;  // the song of the focused row
    bool ring = false;
    Target pressed;  // what the mouse went down on
    bool down = false, outside = false, scrubbing = false, selecting = false;
    bool ticking = false;  // the progress timer runs
} g;

PanelRow Row(const Song& song) { return {song.id, song.track.title, song.track.artist, song.cover}; }

std::wstring Named(const std::wstring& title, const std::wstring& artist) { return artist.empty() ? title : title + L", " + artist; }

std::wstring Minutes(float seconds) {
    const int total = static_cast<int>(seconds);
    return std::to_wstring(total / 60) + (total % 60 < 10 ? L":0" : L":") + std::to_wstring(total % 60);
}

std::wstring WindowText(HWND window) {
    std::wstring text(GetWindowTextLengthW(window), L'\0');
    if (!text.empty()) text.resize(GetWindowTextW(window, text.data(), static_cast<int>(text.size()) + 1));
    return text;
}

std::pair<size_t, size_t> Selection() {
    DWORD start = 0, end = 0;
    SendMessageW(g.edit, EM_GETSEL, reinterpret_cast<WPARAM>(&start), reinterpret_cast<LPARAM>(&end));
    return {start, end};
}

// `from` stays put when the selection is extended, as with Shift.
void Select(size_t from, size_t to) {
    g.anchor = from;
    SendMessageW(g.edit, EM_SETSEL, from, to);
}

void Replace(const wchar_t* text) { SendMessageW(g.edit, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(text)); }

// The window's own changes to the field. They start no lookup, and the caller draws the result.
void SetWords(const std::wstring& words) {
    g.setting = true;
    g.words = words;
    g.composing.clear();
    SetWindowTextW(g.edit, words.c_str());
    g.cursor = g.anchor = words.size();
    SendMessageW(g.edit, EM_SETSEL, words.size(), words.size());
    g.setting = false;
}

// Solid while typing, then it blinks as carets do on this machine.
void Blink() {
    g.blink = true;
    const UINT time = GetCaretBlinkTime();
    if (time && time != INFINITE) SetTimer(g.window, kBlinkTimer, time, nullptr);
    else KillTimer(g.window, kBlinkTimer);
}

bool Caret() { return g.blink && (g.mode == Mode::Panel ? g.focus.part == Part::Field : !g.listening); }

// The song the panel names: the one asked for while it is looked up, the one coming after Next, else the current one.
const Song& Header() {
    if (g.search) return g.asked;
    if (g.want_next) {
        if (!g.next.file.empty()) return g.next;
        if (!g.queue.empty()) return g.coming.id == g.queue.front().id ? g.coming : g.queue.front();
        if (!g.coming.track.title.empty()) return g.coming;
    }
    return g.current;
}

// The first queue position that is a row: the front is left out while the header is showing it.
size_t FirstRow() { return !g.search && g.want_next && !g.queue.empty() ? 1 : 0; }

// The queue position behind a row on screen, or the end. By song, so a change since the last paint cannot shift it.
std::deque<Song>::iterator Queued(size_t row) {
    if (row >= g.shown.queue.size()) return g.queue.end();
    const uint64_t id = g.shown.queue[row].id;
    return std::find_if(g.queue.begin(), g.queue.end(), [id](const Song& song) { return song.id == id; });
}

// Sound is coming or about to, so the toggle offers to pause.
bool Sounding() { return !g.hold && (audio::Playing() || g.search || (g.want_next && g.upcoming)); }

Command ToggleCommand() { return Sounding() ? Command::Pause : Command::Resume; }

void Progress() {
    const audio::Time now = audio::Now();
    g.island.SetProgress(now.position, now.duration);
}

// Runs only while the panel is up and its progress line can move.
void ProgressTimer(bool on) {
    if (on == g.ticking) return;
    g.ticking = on;
    if (on) SetTimer(g.window, kProgressTimer, 250, nullptr);
    else KillTimer(g.window, kProgressTimer);
}

// The parts a screen reader and the keyboard reach, in Tab order.
std::vector<Control> Controls() {
    std::vector<Control> controls;
    if (!g.open || (g.mode != Mode::Input && g.mode != Mode::Panel)) return controls;
    const auto add = [&](Target target, long role, std::wstring name, const wchar_t* action, std::wstring value = {}, bool enabled = true) {
        long state = target.part == Part::Remove ? 0 : STATE_SYSTEM_FOCUSABLE;  // Delete on the row does what the button does
        if (!enabled) state |= STATE_SYSTEM_UNAVAILABLE;
        if (target == g.focus) state |= STATE_SYSTEM_FOCUSED;
        const RECT box = g.island.Box(target);
        if (IsRectEmpty(&box)) state |= STATE_SYSTEM_OFFSCREEN;
        controls.push_back({target, role, state, std::move(name), std::move(value), action});
    };
    const bool panel = g.mode == Mode::Panel;
    add({Part::Field}, ROLE_SYSTEM_TEXT, panel ? L"Add a song" : L"Play what?", L"", g.words);
    if (!panel) return controls;

    const Scene& scene = g.shown;
    if (!scene.match.title.empty() && !scene.pending)
        add({Part::Match}, ROLE_SYSTEM_PUSHBUTTON, L"Add " + Named(scene.match.title, scene.match.artist), L"Press");
    if (!scene.text.empty()) {
        const audio::Time now = audio::Now();
        add({Part::Rewind}, ROLE_SYSTEM_PUSHBUTTON, L"Back 10 seconds", L"Press", {}, scene.ready);
        add({Part::Toggle}, ROLE_SYSTEM_PUSHBUTTON, scene.playing ? L"Pause" : L"Play", L"Press");
        add({Part::Next}, ROLE_SYSTEM_PUSHBUTTON, L"Next", L"Press");
        add({Part::Progress}, ROLE_SYSTEM_SLIDER, L"Position", L"",
            scene.ready ? Minutes(now.position) + L" of " + Minutes(now.duration) : std::wstring(), scene.ready && now.duration > 0);
    }
    for (size_t i = 0; i < scene.queue.size(); ++i) {
        const PanelRow& row = scene.queue[i];
        add({Part::Row, i}, ROLE_SYSTEM_LISTITEM,
            Named(row.title, row.artist) + L", " + std::to_wstring(i + 1) + L" of " + std::to_wstring(scene.queue.size()), L"Play");
        if (!scene.similar) add({Part::Remove, i}, ROLE_SYSTEM_PUSHBUTTON, L"Remove " + row.title, L"Press");
    }
    return controls;
}

void NotifyFocus() {
    if (g.focus.part == Part::Field) {
        NotifyWinEvent(EVENT_OBJECT_FOCUS, g.edit, OBJID_CLIENT, CHILDID_SELF);
        return;
    }
    const std::vector<Control> controls = Controls();
    for (size_t i = 0; i < controls.size(); ++i)
        if (controls[i].target == g.focus) NotifyWinEvent(EVENT_OBJECT_FOCUS, g.window, OBJID_CLIENT, static_cast<LONG>(i + 1));
}

// A polite live region, so a running screen reader speaks notices and new songs wherever it is.
void Announce(std::wstring text) {
    BOOL reader = FALSE;
    SystemParametersInfoW(SPI_GETSCREENREADER, 0, &reader, 0);
    if (!reader || !g.open || g.mode == Mode::Input) return;
    g.said = std::move(text);
    if (!g.live) {
        winrt::com_ptr<IAccPropServices> services;
        VARIANT polite{};
        polite.vt = VT_I4;
        polite.lVal = Polite;
        g.live = SUCCEEDED(CoCreateInstance(__uuidof(CAccPropServices), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(services.put()))) &&
                 SUCCEEDED(services->SetHwndProp(g.window, static_cast<DWORD>(OBJID_CLIENT), CHILDID_SELF, LiveSetting_Property_GUID, polite));
    }
    NotifyWinEvent(EVENT_OBJECT_LIVEREGIONCHANGED, g.window, OBJID_CLIENT, CHILDID_SELF);
}

// Rows come and go under the focus: it follows its song, else stays at the same place in the list.
void KeepFocus(const Scene& scene) {
    if (g.focus.part == Part::Row) {
        const auto found = std::find_if(scene.queue.begin(), scene.queue.end(), [](const PanelRow& row) { return row.id == g.focus_id; });
        if (found != scene.queue.end()) g.focus.row = static_cast<size_t>(found - scene.queue.begin());
        else if (!scene.queue.empty()) g.focus.row = std::min(g.focus.row, scene.queue.size() - 1);
        else g.focus = {Part::Field};
        if (g.focus.part == Part::Row) g.focus_id = scene.queue[g.focus.row].id;
    } else if (g.focus.part == Part::Match ? scene.match.title.empty() || scene.pending
                                           : g.focus.part != Part::Field && scene.text.empty()) {
        g.focus = {Part::Field};
    }
}

void Panel(Scene& scene) {
    const Song& header = Header();
    scene.text = header.track.title;
    scene.artist = header.track.artist;
    scene.cover = header.cover;
    scene.status = g.status;
    if (g.matching) {
        // The words are still in the field above, so the row repeats them only once they are being added.
        scene.match = {g.match.id, g.adding.empty() ? L"Searching" : g.match.track.title, g.adding.empty() ? L"" : L"Adding", nullptr};
        scene.pending = true;
    } else if (!g.match.track.id.empty()) {
        scene.match = Row(g.match);
    }
    for (size_t i = FirstRow(); i < g.queue.size(); ++i)
        scene.queue.push_back(Row(i == 0 && g.coming.id == g.queue[i].id ? g.coming : g.queue[i]));
    const Song& pick = g.next.file.empty() ? g.coming : g.next;
    if (g.queue.empty() && !pick.track.title.empty() && pick.id != header.id) {
        scene.queue.push_back(Row(pick));
        scene.similar = true;
    }
    scene.playing = Sounding();
    scene.ready = &header == &g.current && !g.current.file.empty();
    const bool looking = !g.hold && (g.search || (g.want_next && g.upcoming));
    scene.bars = looking ? Bars::Sweep : scene.playing ? Bars::Level : Bars::Rest;
    KeepFocus(scene);
    scene.focus = g.focus;
    scene.ring = g.ring;
}

// A list is queued as typed. While the panel shows it, the words become titles and covers, one lookup at a time.
void NameRows() {
    if (g.naming || g.matching || g.upcoming || g.search) return;
    const auto song = std::find_if(g.queue.begin(), g.queue.end(), [](const Song& s) { return s.track.id.empty() && !s.sought; });
    if (song == g.queue.end()) return;
    song->sought = true;
    g.naming_id = song->id;
    g.naming_ticket = ++g.ticket;
    g.naming = StartMatch(g.window, g.naming_ticket, g.data, song->track.title);
}

void Refresh() {
    if (!g.open) return;
    const Target focused = g.focus;
    Scene scene;
    scene.mode = g.mode;

    // The words as drawn, with what an input method is composing in its place.
    std::wstring words = g.words;
    scene.cursor = g.cursor;
    scene.anchor = g.anchor;
    if (!g.composing.empty()) {
        const size_t from = std::min({g.cursor, g.anchor, words.size()}), to = std::min(std::max(g.cursor, g.anchor), words.size());
        words.replace(from, to - from, g.composing);
        scene.cursor = scene.anchor = from + std::min(g.composing_cursor, g.composing.size());
    }

    switch (g.mode) {
    case Mode::Input:
        scene.placeholder = words.empty();
        if (!words.empty()) {
            scene.text = words;
        } else if (g.voice == Voice::Off) {
            if (!g.hint) g.hint = g.voice_ticket;  // it is read about once, and it is the widest the pill gets
            scene.text = g.hint == g.voice_ticket ? L"Type a song. Tab opens speech settings" : L"Type a song";
        } else {
            scene.text = g.voice == Voice::Unavailable ? L"Type a song" : L"Play what?";
        }
        scene.caret = Caret();
        scene.bars = g.listening ? Bars::Level : Bars::Rest;
        if (audio::Playing()) scene.cover = g.current.cover;
        break;
    case Mode::Finding:
        scene.text = g.message;
        scene.bars = Bars::Sweep;
        break;
    case Mode::Playing:
        scene.text = g.asked.track.title;
        scene.artist = g.asked.track.artist;
        scene.cover = g.asked.cover;
        scene.bars = Bars::Level;
        break;
    case Mode::Message:
        scene.text = g.message;
        scene.bars = g.working ? Bars::Sweep : Bars::Rest;
        break;
    case Mode::Panel:
        Panel(scene);
        scene.field = words;
        scene.caret = Caret();
        break;
    }
    if (g.saver && scene.bars == Bars::Level) scene.bars = Bars::Rest;

    // Screen readers announce the window title.
    std::wstring title = Named(scene.text, scene.artist);
    if (g.mode == Mode::Panel) {
        title = L"SimpleNotchMusic queue, " + (scene.text.empty() ? std::wstring(L"Nothing playing") : title);
        if (scene.pending) title += L". " + (scene.match.artist.empty() ? scene.match.title : scene.match.artist);
        else if (!scene.match.title.empty()) title += L". Press Enter to add " + scene.match.title;
        else if (!scene.status.empty()) title += L". " + scene.status;
    }
    if (title != WindowText(g.window)) {
        SetWindowTextW(g.window, title.c_str());
        g.said.clear();
    }

    const bool rows = !std::equal(scene.queue.begin(), scene.queue.end(), g.shown.queue.begin(), g.shown.queue.end(),
                                  [](const PanelRow& a, const PanelRow& b) { return a.id == b.id; });
    g.shown = std::move(scene);
    g.island.Set(g.shown);
    if (g.mode == Mode::Panel) {
        if (!g.scrubbing) Progress();
        NameRows();
    }
    // A song loaded paused learns its length late, so the timer also waits for that.
    ProgressTimer(g.shown.ready && ((!g.hold && audio::Playing()) || audio::Now().duration <= 0));
    if (rows) NotifyWinEvent(EVENT_OBJECT_REORDER, g.window, OBJID_CLIENT, CHILDID_SELF);
    if (g.focus != focused) NotifyFocus();
}

// What the panel says where the match would be. 0 keeps it until the field changes.
void Note(std::wstring text, UINT milliseconds = 0) {
    g.status = std::move(text);
    KillTimer(g.window, kStatusTimer);
    if (milliseconds) SetTimer(g.window, kStatusTimer, milliseconds, nullptr);
}

uint32_t SystemColour(int index) {
    const COLORREF colour = GetSysColor(index);  // 0xBBGGRR
    return GetRValue(colour) << 16 | GetGValue(colour) << 8 | GetBValue(colour);
}

// What Windows already knows about how this user wants things to look, read as the pill opens.
void ReadSettings() {
    BOOL motion = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &motion, 0);
    g.island.SetMotion(motion);
    Palette palette;
    HIGHCONTRASTW contrast{sizeof contrast};
    if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof contrast, &contrast, 0) && (contrast.dwFlags & HCF_HIGHCONTRASTON))
        palette = {SystemColour(COLOR_WINDOW), SystemColour(COLOR_WINDOWTEXT), SystemColour(COLOR_HIGHLIGHT),
                   SystemColour(COLOR_GRAYTEXT), true};
    g.island.SetPalette(palette);
    SYSTEM_POWER_STATUS power{};
    g.saver = GetSystemPowerStatus(&power) && power.SystemStatusFlag == 1;
}

// Top centre of the monitor being worked on, at that monitor's DPI and the user's text size.
void Place() {
    const HWND front = GetForegroundWindow();
    const HMONITOR monitor = MonitorFromWindow(front ? front : g.window, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO info{sizeof info};
    GetMonitorInfoW(monitor, &info);
    UINT dpi = 96, unused = 96;
    GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpi, &unused);
    DWORD text = 100, size = sizeof text;  // Settings, Accessibility, Text size
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Accessibility", L"TextScaleFactor", RRF_RT_REG_DWORD, nullptr, &text, &size);
    const float wanted = dpi / 96.0f * std::clamp<DWORD>(text, 100, 225) / 100.0f;
    const RECT& work = info.rcWork;
    // A small screen gets a smaller pill, so that the tallest panel still fits on it.
    g.island.SetScale(std::min({wanted, (work.right - work.left) / kSurfaceWidth, (work.bottom - work.top) / kTallest}));
    g.origin = {(work.left + work.right - g.island.Size().cx) / 2, work.top};
}

// Brings the pill down with the current content. It never takes focus by itself.
void Show() {
    if (!g.open) {
        ReadSettings();
        Place();
        GetCursorPos(&g.parked);
    }
    g.open = g.visible = true;
    Refresh();
    g.island.Show();
    SetWindowPos(g.window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

// The hidden control sits where the field is drawn, with its caret on the drawn one, for input methods and Magnifier.
void PlaceField() {
    if (!g.open || (g.mode != Mode::Input && g.mode != Mode::Panel)) return;
    const RECT caret = g.island.CaretBox();
    RECT box = g.island.Box({Part::Field});
    if (IsRectEmpty(&box)) box = g.island.Box({Part::Track});
    if (IsRectEmpty(&box)) box = caret;
    if (!EqualRect(&box, &g.field)) {
        g.field = box;
        MoveWindow(g.edit, box.left, box.top, box.right - box.left, box.bottom - box.top, FALSE);
    }
    const POINT wanted{caret.left - box.left, caret.top - box.top};
    POINT at{};
    if (GetFocus() == g.edit && GetCaretPos(&at) && (at.x != wanted.x || at.y != wanted.y)) SetCaretPos(wanted.x, wanted.y);
}

void StopListening() {
    if (!g.listening) return;
    Cancel(g.listening);
    audio::Duck(false);
}

void StopMatch() {
    KillTimer(g.window, kMatchTimer);
    Cancel(g.matching);
    g.match = {};
    g.adding.clear();
}

void Leave() {
    KillTimer(g.window, kLeaveTimer);
    KillTimer(g.window, kBlinkTimer);
    Note({});
    ProgressTimer(false);
    StopListening();
    if (g.adding.empty()) StopMatch();  // a song already entered is still added once it is found
    g.down = g.scrubbing = g.selecting = false;
    if (GetCapture() == g.window) ReleaseCapture();
    if (!g.open) return;
    g.open = false;
    g.island.Point({}, false);
    g.island.Hide();
}

void GiveFocusBack() {
    if (GetForegroundWindow() == g.window && IsWindow(g.previous)) SetForegroundWindow(g.previous);
}

// A notice that leaves on its own (0: stays until replaced). It never interrupts typing.
void Say(const std::wstring& text, UINT milliseconds, bool working = false) {
    if (g.open && g.mode == Mode::Input) return;
    if (g.open && g.mode == Mode::Panel) {
        Note(text, 4000);
        Refresh();
    } else {
        g.mode = Mode::Message;
        g.message = text;
        g.working = working;
        Show();
        if (milliseconds) SetTimer(g.window, kLeaveTimer, milliseconds, nullptr);
        else KillTimer(g.window, kLeaveTimer);
    }
    Announce(text);
}

void Open() {
    const HWND front = GetForegroundWindow();
    if (front != g.window) g.previous = front;
    KillTimer(g.window, kLeaveTimer);
    StopListening();
    g.mode = Mode::Input;
    g.typed = false;
    g.focus = {Part::Field};
    g.said.clear();
    SetWindowTextW(g.label, L"Play what?");
    SetWords({});
    g.voice_ticket = ++g.ticket;
    g.listening = Listen(g.window, g.voice_ticket);
    audio::Duck(g.voice == Voice::Ready);
    Blink();
    Show();
    SetForegroundWindow(g.window);
    SetFocus(g.edit);
}

void EditSearch();

void OpenPanel() {
    // A song still on its way, else whatever was typed into the pill, comes along into the field.
    const std::wstring words = !g.adding.empty() ? g.adding : g.mode == Mode::Input && g.typed ? g.words : std::wstring();
    const HWND front = GetForegroundWindow();
    if (front != g.window) g.previous = front;
    KillTimer(g.window, kLeaveTimer);
    StopListening();
    g.mode = Mode::Panel;
    g.typed = true;
    g.focus = {Part::Field};
    g.ring = false;
    g.said.clear();
    Note({});
    SetWindowTextW(g.label, L"Add a song");
    SetWords(words);
    Blink();
    Show();
    if (!g.shown.queue.empty()) g.island.Reveal(0);
    SetForegroundWindow(g.window);
    SetFocus(g.edit);
    if (g.adding.empty() && !words.empty()) EditSearch();
}

void Delete(Song& song) {
    std::error_code error;
    if (!song.file.empty()) fs::remove(song.file, error);
    song = {};
}

// Makes `song` the current one and deletes the one it replaces.
void Start(Song song) {
    Song old = std::exchange(g.current, std::move(song));
    g.want_next = false;
    g.scrubbing = false;  // a drag begun on the old song must not seek the new one
    audio::Play(g.current.file, g.current.track, g.hold);
    Delete(old);
}

// One song is prepared ahead: the front of the queue, else the radio's pick.
void EnsureNext() {
    if (g.upcoming || g.search || !g.next.file.empty() || (g.current.file.empty() && !g.want_next)) return;
    if (g.queue.empty() && (g.ends || g.seed.empty())) return;
    g.upcoming_ticket = ++g.ticket;
    if (g.queue.empty()) {
        g.upcoming = StartRadio(g.window, g.upcoming_ticket, g.data, g.seed);
    } else {
        const auto& track = g.queue.front().track;
        g.upcoming = track.id.empty() ? StartSearch(g.window, g.upcoming_ticket, g.data, track.title) :
                     StartTrack(g.window, g.upcoming_ticket, g.data, track);
    }
}

void ResetUpcoming() {
    Cancel(g.upcoming);
    g.coming = {};
    Delete(g.next);
}

void Advance() {
    if (!g.queue.empty()) {
        g.queue.pop_front();
        if (!g.ends) g.seed = g.next.track.id;  // similar songs follow what was last queued
    }
    g.coming = {};
    Start(std::exchange(g.next, {}));
    if (g.mode == Mode::Playing) g.asked = g.current;
    Refresh();
    Announce(Named(g.current.track.title, g.current.track.artist));
}

void Skip() {
    if (g.search) return;
    if (g.ends && g.queue.empty()) {
        audio::Close();
        Delete(g.current);
        g.want_next = false;
        Refresh();
        return;
    }
    if (!g.next.file.empty()) return Advance();
    if (g.current.file.empty() && g.queue.empty()) {  // nothing to wait for
        g.want_next = false;
        return;
    }
    g.want_next = true;
    audio::Pause();
    EnsureNext();
}

void Quit() {
    Leave();
    StopMatch();
    Cancel(g.search);
    Cancel(g.upcoming);
    Cancel(g.naming);
    audio::Close();
    WaitForLookups();
    std::error_code error;
    for (int attempt = 0; attempt < 20; ++attempt) {  // the player lets go of its file a moment after closing
        fs::remove_all(g.data / L"cache", error);
        if (!error) break;
        Sleep(50);
    }
    DestroyWindow(g.window);
}

void Search(const Request& request, const std::wstring& said) {
    Cancel(g.search);
    Cancel(g.naming);
    ResetUpcoming();
    StopMatch();  // the queue is replaced, so a song still on its way into it is dropped
    g.asked = {++g.songs, {{}, request.query}};
    g.queue.clear();
    g.ends = !request.following.empty();
    for (const auto& title : request.following) g.queue.push_back({++g.songs, {{}, title}});
    g.want_next = false;
    g.hold = false;
    g.search_ticket = ++g.ticket;
    g.search = StartSearch(g.window, g.search_ticket, g.data, request.query);
    g.mode = Mode::Finding;
    g.message = said;
    KillTimer(g.window, kLeaveTimer);
    Show();
}

void Transport(Command command) {
    switch (command) {
    case Command::Pause:
        g.hold = true;
        audio::Pause();
        break;
    case Command::Resume:
        g.hold = false;
        if (g.want_next || (g.current.file.empty() && !g.queue.empty())) Skip();
        else audio::Resume();
        break;
    case Command::Next:
        g.hold = false;
        if (g.search && (g.ends || !g.queue.empty())) {
            Cancel(g.search);
        } else if (!g.search && g.want_next && g.next.file.empty() && !g.queue.empty()) {  // skips the song being waited for
            ResetUpcoming();
            g.queue.pop_front();
        }
        Skip();
        break;
    case Command::Rewind: audio::Seek(-10); break;
    case Command::Forward: audio::Seek(10); break;
    case Command::Restart: audio::Restart(); break;
    default: break;
    }
    Refresh();
}

// Typed and spoken requests both end up here.
void Submit(std::wstring text) {
    text.resize(std::min(text.size(), kMaxInput));
    const Request request = ParseRequest(text);
    if (request.command == Command::Nothing) return;
    StopListening();
    g.mode = Mode::Message;  // no longer taking input, so losing focus must not close the pill
    g.message = Tidy(text);
    g.working = false;
    GiveFocusBack();

    if (request.command == Command::Search) return Search(request, g.message);
    if (request.command == Command::Quit) return Quit();

    Transport(request.command);
    if (request.command == Command::Pause) Say(L"Paused", 1200);
    else Leave();
}

// A key in the pill that is a command: nothing was said or typed, so no words for it go on screen.
void Obey(Command command) {
    StopListening();
    Transport(command);      // the pill still takes input here, so nothing on it changes
    g.mode = Mode::Message;  // and from here on, losing the focus must not close it
    GiveFocusBack();
    if (command == Command::Pause) Say(L"Paused", 1200);
    else Leave();
}

// A keyboard move draws the ring and brings a row into view.
void Focus(Target target, bool keyboard = true) {
    const bool moved = target != g.focus;
    g.focus = target;
    g.ring = keyboard;
    if (target.part == Part::Row && target.row < g.shown.queue.size()) g.focus_id = g.shown.queue[target.row].id;
    Blink();
    Refresh();
    if (keyboard && g.focus.part == Part::Row) g.island.Reveal(g.focus.row);
    if (moved) NotifyFocus();
}

// The first typed character cancels listening; it replaces what was heard.
void BeginTyping(bool replace) {
    if (g.typed) return;
    StopListening();
    g.typed = true;
    if (replace) SetWords({});
}

// The words in the panel changed: the old match no longer applies, and a new one is looked for once typing pauses.
void EditSearch() {
    if (g.mode == Mode::Panel) {
        KillTimer(g.window, kLeaveTimer);
        StopMatch();
        Note({});
        // A list is added as typed, so it has no single match.
        if (Tidy(g.words).size() >= 2 && ParseRequest(g.words).following.empty()) SetTimer(g.window, kMatchTimer, 550, nullptr);
        if (g.focus.part != Part::Field) return Focus({Part::Field});
    }
    Refresh();
}

// The field after a key, the mouse or a text change: the words, cursor and selection go on screen.
void Edited() {
    if (g.setting) return;
    std::wstring words = WindowText(g.edit);
    const auto [start, end] = Selection();
    if (start == end) g.anchor = g.cursor = start;
    else if (g.anchor == start) g.cursor = end;
    else if (g.anchor == end) g.cursor = start;
    else g.anchor = start, g.cursor = end;
    const bool changed = words != g.words;
    g.words = std::move(words);
    Blink();
    if (!changed) return Refresh();
    BeginTyping(false);
    EditSearch();
}

void FindMatch() {
    KillTimer(g.window, kMatchTimer);
    if (g.matching || g.mode != Mode::Panel || !g.open) return;
    const std::wstring query = g.adding.empty() ? Tidy(g.words) : g.adding;
    if (query.empty()) return;
    Note({});
    g.match = {++g.songs, {{}, query}};
    g.match_ticket = ++g.ticket;
    g.matching = StartMatch(g.window, g.match_ticket, g.data, query);
    Refresh();
}

// Into the queue. With nothing playing or on its way, it starts at once.
void Enqueue(Song song) {
    const bool idle = !g.search && !g.want_next && g.current.file.empty();
    if (idle || g.queue.empty()) ResetUpcoming();  // what was prepared is no longer next
    if (!idle) {
        g.queue.push_back(std::move(song));
        return EnsureNext();
    }
    if (g.queue.empty()) g.ends = false;  // a song on its own is not the end of the last list
    g.queue.push_front(std::move(song));
    g.hold = false;
    Skip();
}

// The field is ready for the next song; the new row says the last one arrived.
void Added(const std::wstring& what) {
    if (g.open && g.mode == Mode::Panel) {
        SetWords({});
        StopMatch();
        Note({});
        Focus({Part::Field}, g.ring);
        SetTimer(g.window, kLeaveTimer, 6500, nullptr);
    }
    Refresh();
    Announce(L"Added " + what);
}

// Enter in the field, or a press on the match. Without a match yet, the song is added when one arrives.
void AddMatch() {
    if (g.match.track.id.empty()) {
        g.adding = Tidy(g.words);
        if (g.adding.empty()) return;
        if (!g.matching) return FindMatch();
        return Refresh();
    }
    Song song = std::exchange(g.match, {});
    const std::wstring title = song.track.title;
    g.adding.clear();
    Enqueue(std::move(song));
    Added(title);
}

// Several songs are all added, as typed. One is matched first, and words like "next" are a song here.
void AddTyped() {
    Request request = ParseRequest(g.words);
    if (request.following.empty()) return AddMatch();
    request.following.insert(request.following.begin(), std::move(request.query));
    for (const auto& title : request.following) Enqueue({++g.songs, {{}, title}});
    g.ends = true;
    Added(std::to_wstring(request.following.size()) + L" songs");
}

// The row's song is next and waited for; the others keep their order.
void PlayRow(size_t row) {
    if (g.shown.similar) return Transport(Command::Next);  // the radio's pick is what Next plays
    const auto found = Queued(row);
    if (found == g.queue.end()) return;
    if (found != g.queue.begin()) {
        ResetUpcoming();
        std::rotate(g.queue.begin(), found, found + 1);
    }
    Cancel(g.search);
    g.hold = false;
    Skip();
    Refresh();
}

void RemoveRow(size_t row) {
    const auto found = Queued(row);
    if (found == g.queue.end()) return;
    if (found == g.queue.begin()) ResetUpcoming();
    g.queue.erase(found);
    EnsureNext();
    Refresh();
}

// A click, Enter, Space or a screen reader on a part of the panel.
void Act(Target target) {
    if (!g.open || g.mode != Mode::Panel) return;
    KillTimer(g.window, kLeaveTimer);
    switch (target.part) {
    case Part::Rewind:
        if (g.shown.ready) Transport(Command::Rewind);
        break;
    case Part::Toggle: Transport(ToggleCommand()); break;
    case Part::Next: Transport(Command::Next); break;
    case Part::Match: AddMatch(); break;
    case Part::Row: PlayRow(target.row); break;
    case Part::Remove: RemoveRow(target.row); break;
    default: break;
    }
}

void Tab(int by) {
    const std::vector<Control> controls = Controls();
    const int count = static_cast<int>(controls.size());
    int at = 0;
    for (int i = 0; i < count; ++i)
        if (controls[i].target == g.focus) at = i;
    for (int step = 1; step < count; ++step) {
        const Control& control = controls[((at + by * step) % count + count) % count];
        if ((control.state & STATE_SYSTEM_FOCUSABLE) && !(control.state & STATE_SYSTEM_UNAVAILABLE)) return Focus(control.target);
    }
}

// Up and Down walk from the field through the match and the rows; Home and End jump between rows.
void Arrow(WPARAM key) {
    std::vector<Target> list;
    for (const Control& control : Controls()) {
        const Part part = control.target.part;
        if (part == Part::Field || part == Part::Match || part == Part::Row) list.push_back(control.target);
    }
    const auto at = std::find(list.begin(), list.end(), g.focus);
    if (at == list.end()) return;
    if (key == VK_DOWN && at + 1 != list.end()) Focus(at[1]);
    else if (key == VK_UP && at != list.begin()) Focus(at[-1]);
    else if (g.focus.part == Part::Row && (key == VK_HOME || key == VK_END))
        Focus({Part::Row, key == VK_HOME ? 0 : g.shown.queue.size() - 1});
}

void Enter() {
    if (g.mode != Mode::Panel) {
        if (!g.words.empty()) Submit(g.words);
    } else if (g.focus.part == Part::Field) {
        AddTyped();
    } else {
        Act(g.focus);
    }
}

// Keys the pill takes before the field sees them. False leaves the key to the control.
bool Key(WPARAM key) {
    const bool panel = g.mode == Mode::Panel;
    const bool control = GetKeyState(VK_CONTROL) < 0;
    switch (key) {
    case VK_RETURN: Enter(); return true;
    case VK_ESCAPE:
        Leave();
        GiveFocusBack();
        return true;
    case VK_TAB:
        if (panel) {
            Tab(GetKeyState(VK_SHIFT) < 0 ? -1 : 1);
        } else if (g.voice == Voice::Off && !g.typed) {
            g.voice = Voice::Ready;  // they are about to turn it on; the next attempt finds out
            Leave();
            ShellExecuteW(g.window, L"open", L"ms-settings:privacy-speech", nullptr, nullptr, SW_SHOWNORMAL);
        }
        return true;
    case VK_UP:
    case VK_DOWN:
        if (panel) Arrow(key);
        else if (key == VK_DOWN) OpenPanel();
        return true;
    case VK_PRIOR:
    case VK_NEXT:
        if (panel) g.island.Scroll(key == VK_PRIOR ? -3.0f : 3.0f);
        return true;
    case VK_HOME:
    case VK_END:
        if (!panel || g.focus.part != Part::Row) break;
        Arrow(key);
        return true;
    case VK_LEFT:
    case VK_RIGHT: {
        const bool left = key == VK_LEFT;
        if (panel && g.focus.part == Part::Progress && !control) {
            if (!g.shown.ready) return true;
            audio::Seek(left ? -5 : 5);
            Refresh();
            return true;
        }
        if (!g.words.empty()) break;
        if (panel) Act({left ? Part::Rewind : Part::Next});
        else Obey(left ? Command::Rewind : Command::Next);
        return true;
    }
    case VK_SPACE:
        if (!panel || !control) return false;  // what a plain space does is decided by its character
        Transport(ToggleCommand());
        return true;
    case VK_DELETE:
        if (!panel || g.focus.part != Part::Row) break;
        RemoveRow(g.focus.row);
        if (g.focus.part == Part::Row) g.island.Reveal(g.focus.row);
        return true;
    default: return false;
    }
    // The key edits the field, wherever the ring was.
    BeginTyping(false);
    if (panel && g.focus.part != Part::Field) Focus({Part::Field});
    return false;
}

// Ctrl+Backspace, which this control would type as a box.
void EraseWord() {
    auto [start, end] = Selection();
    if (start == end) {
        while (start > 0 && g.words[start - 1] == L' ') --start;
        while (start > 0 && g.words[start - 1] != L' ') --start;
        Select(start, end);
    }
    Replace(L"");
}

// A character on its way into the field. True when it must not get there.
bool Character(wchar_t c) {
    const bool panel = g.mode == Mode::Panel;
    switch (c) {
    case L' ':
        if (panel && GetKeyState(VK_CONTROL) < 0) return true;  // Ctrl+Space has toggled on the way down
        if (panel && g.focus.part != Part::Field) {
            Act(g.focus);
            return true;
        }
        if (!g.words.empty()) break;
        if (panel) Transport(ToggleCommand());
        else if (!g.current.file.empty() || !g.queue.empty()) Obey(ToggleCommand());
        return true;
    case 0x03: return false;  // Ctrl+C
    case 0x01:                // Ctrl+A
    case 0x08:                // Backspace
    case 0x16:                // Ctrl+V
    case 0x18:                // Ctrl+X
    case 0x1A:                // Ctrl+Z
    case 0x7F:                // Ctrl+Backspace
        break;
    default:
        if (c < 0x20) return true;  // Enter, Esc and Tab were handled on the way down; the control beeps at these
    }
    BeginTyping(c >= L' ' && c != 0x7F ? true : c == 0x16);
    if (panel && g.focus.part != Part::Field) Focus({Part::Field});
    const auto [start, end] = Selection();
    switch (c) {
    case 0x01: Select(0, g.words.size()); return true;
    case 0x7F: EraseWord(); return true;
    case 0x08: return end == 0;  // nothing before the cursor, and the control would beep
    default: return c >= L' ' && g.words.size() - (end - start) >= kMaxInput;  // it beeps at its limit too
    }
}

// A list pasted with one song on each line becomes "first; second", which ParseRequest splits again.
void Paste() {
    if (!OpenClipboard(g.edit)) return;
    std::wstring line;
    if (const HANDLE data = GetClipboardData(CF_UNICODETEXT)) {
        if (const auto* text = static_cast<const wchar_t*>(GlobalLock(data))) {
            std::wstring_view rest(text, wcsnlen(text, GlobalSize(data) / sizeof(wchar_t)));
            while (!rest.empty()) {
                const size_t end = std::min(rest.find_first_of(L"\r\n"), rest.size());
                std::wstring_view part = rest.substr(0, end);
                rest.remove_prefix(std::min(end + 1, rest.size()));
                part.remove_prefix(std::min(part.find_first_not_of(L" \t"), part.size()));
                part = part.substr(0, part.find_last_not_of(L" \t") + 1);
                if (part.empty()) continue;
                if (!line.empty()) line += L"; ";
                line += part;
            }
            GlobalUnlock(data);
        }
    }
    CloseClipboard();
    const auto [start, end] = Selection();
    size_t room = kMaxInput - std::min(kMaxInput, g.words.size() - (end - start));
    if (line.size() > room) {
        if (room && IS_HIGH_SURROGATE(line[room - 1])) --room;
        line.resize(room);
    }
    if (!line.empty()) Replace(line.c_str());
}

// What an input method is composing, shown in place when the control has not put it into its own text.
void Composing() {
    g.composing.clear();
    const HIMC context = ImmGetContext(g.edit);
    if (!context) return;
    const LONG bytes = ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0);
    if (bytes > 0 && WindowText(g.edit) == g.composed) {
        g.composing.resize(bytes / sizeof(wchar_t));
        ImmGetCompositionStringW(context, GCS_COMPSTR, g.composing.data(), bytes);
        g.composing_cursor = LOWORD(ImmGetCompositionStringW(context, GCS_CURSORPOS, nullptr, 0));
    }
    // The list of candidates opens under the caret as drawn.
    const RECT caret = g.island.CaretBox();
    COMPOSITIONFORM form{CFS_POINT, {caret.left - g.field.left, caret.top - g.field.top}, {}};
    ImmSetCompositionWindow(context, &form);
    CANDIDATEFORM candidates{0, CFS_CANDIDATEPOS, {caret.left - g.field.left, caret.bottom - g.field.top}, {}};
    ImmSetCandidateWindow(context, &candidates);
    ImmReleaseContext(g.edit, context);
}

// The edit control does the editing. Only the pill's own keys and what the screen must hear about are handled here.
LRESULT CALLBACK FieldProc(HWND edit, UINT message, WPARAM wparam, LPARAM lparam) {
    const bool active = g.open && (g.mode == Mode::Input || g.mode == Mode::Panel);
    switch (message) {
    case WM_NCHITTEST: return HTTRANSPARENT;  // the pill handles the mouse, by what it has drawn
    case WM_CONTEXTMENU: return 0;            // nothing of this control is ever seen
    case WM_MOUSEWHEEL: return SendMessageW(g.window, message, wparam, lparam);
    case WM_SYSCOMMAND:
        if ((wparam & 0xFFF0) == SC_KEYMENU) return 0;
        break;
    case WM_KEYDOWN:
        if (!active) return 0;
        if (g.mode == Mode::Panel) KillTimer(g.window, kLeaveTimer);
        if (Key(wparam)) return 0;
        break;
    case WM_CHAR:
        if (!active || Character(static_cast<wchar_t>(wparam))) return 0;
        break;
    case WM_PASTE:
        if (!active) return 0;
        BeginTyping(true);
        Paste();
        Edited();  // an empty clipboard still cleared what was heard
        return 0;
    case WM_IME_SETCONTEXT: lparam &= ~static_cast<LPARAM>(ISC_SHOWUICOMPOSITIONWINDOW); break;
    case WM_IME_STARTCOMPOSITION:
        BeginTyping(true);
        g.composed = g.words;
        break;
    case WM_IME_ENDCOMPOSITION: g.composing.clear(); break;
    }
    const LRESULT result = CallWindowProcW(g.edit_proc, edit, message, wparam, lparam);
    switch (message) {
    case WM_IME_COMPOSITION: Composing(); [[fallthrough]];
    case WM_IME_ENDCOMPOSITION:
    case WM_KEYDOWN:
    case WM_CHAR:
    case WM_CUT:
    case WM_CLEAR:
    case WM_UNDO:
    case WM_SETTEXT:
    case EM_UNDO:
    case EM_SETSEL:
    case EM_REPLACESEL:
        if (active) Edited();
    }
    return result;
}

// The field takes the mouse as any text field does.
bool OverField(POINT point) {
    return (g.mode == Mode::Panel || (g.mode == Mode::Input && !g.words.empty())) && g.island.Hit(point).part == Part::Field;
}

void SelectWord(size_t at) {
    size_t start = std::min(at, g.words.size()), end = start;
    while (start > 0 && g.words[start - 1] != L' ') --start;
    while (end < g.words.size() && g.words[end] != L' ') ++end;
    Select(start, end);
}

// Hover and press feedback, and the drags that follow the pointer.
void Hover(POINT point) {
    if (g.selecting) return Select(g.anchor, g.island.CharAt(point.x));
    if (g.scrubbing) {
        const float duration = audio::Now().duration;
        g.island.SetProgress(g.island.ProgressAt(point.x) * duration, duration);
        g.island.Point({Part::Progress}, true);
        return;
    }
    const Target over = g.island.Hit(point);
    if (!g.down) return g.island.Point(over, false);
    const bool on = over == g.pressed;  // sliding off a button lets go of it, sliding back takes it again
    g.island.Point(on ? over : Target{}, on);
}

void Press(POINT point, bool twice) {
    if (!g.open) return;
    g.down = true;
    g.pressed = g.island.Hit(point);
    g.outside = !g.island.Inside(point);
    g.selecting = OverField(point);
    SetCapture(g.window);
    if (g.mode == Mode::Panel) {
        KillTimer(g.window, kLeaveTimer);
        g.scrubbing = g.pressed.part == Part::Progress && g.shown.ready && audio::Now().duration > 0;
        const bool takes = g.pressed.part != Part::None && g.pressed.part != Part::Track && g.pressed.part != Part::Remove;
        Focus(takes ? g.pressed : g.focus, false);
    }
    if (!g.selecting) return Hover(point);
    BeginTyping(false);
    const size_t at = g.island.CharAt(point.x);
    if (twice) {
        g.selecting = false;  // the word stays selected even if the pointer moves before letting go
        g.pressed = {Part::Field};
        SelectWord(at);
    } else {
        Select(GetKeyState(VK_SHIFT) < 0 ? g.anchor : at, at);
    }
}

// The action runs on release, and only if the pointer is still on what it went down on.
void Lift(POINT point) {
    if (!g.down) return;
    const bool scrubbed = g.scrubbing, selected = g.selecting || g.pressed.part == Part::Field;
    g.down = g.scrubbing = g.selecting = false;
    ReleaseCapture();
    if (!g.open) return;
    if (scrubbed) {
        audio::SeekTo(g.island.ProgressAt(point.x) * audio::Now().duration);
        Refresh();
    } else if (selected && (g.mode == Mode::Panel || !g.words.empty())) {
        // the press already placed the cursor
    } else if (g.mode != Mode::Panel) {
        if (!g.outside && g.island.Inside(point)) return OpenPanel();
    } else if (g.outside) {
        if (!g.island.Inside(point)) {  // the shadow is outside the panel
            Leave();
            return GiveFocusBack();
        }
    } else if (g.island.Hit(point) == g.pressed) {
        Act(g.pressed);
    }
    if (g.open) Hover(point);
}

// A pointer resting on the pill keeps it, unless it was already parked there when the pill came down.
bool PointerOnPill() {
    POINT at{};
    GetCursorPos(&at);
    if (at.x == g.parked.x && at.y == g.parked.y) return false;
    ScreenToClient(g.window, &at);
    return g.island.Inside(at);
}

void Heard(const Speech& speech) {
    if (speech.kind == Speech::Partial) {
        g.voice = Voice::Ready;
        SetWords(speech.text);
        Refresh();
        return;
    }
    StopListening();
    g.voice = speech.kind == Speech::Off ? Voice::Off : speech.kind == Speech::Unavailable ? Voice::Unavailable : Voice::Ready;
    SetWords(speech.text);
    if (!speech.text.empty()) return Submit(speech.text);
    Blink();
    Refresh();
}

void Finished(const Found& found, WPARAM ticket) {
    std::error_code error;
    if (g.search && ticket == g.search_ticket) {
        g.search = nullptr;
        if (found.status != Status::Ok) {
            g.asked = {};
            Say(found.status == Status::Nothing ? L"Nothing found for that" : L"Couldn\u2019t reach YouTube Music", 2800);
            // A list goes on to its next song, and so does a queue with nothing playing ahead of it.
            if (!g.queue.empty() && !g.hold && (g.ends || g.current.file.empty())) Skip();
            else EnsureNext();
            Refresh();
            return;
        }
        g.seed = found.track.id;
        const bool announced = g.asked.track.id == found.track.id;
        g.asked = {g.asked.id, found.track, found.file, announced ? g.asked.cover : nullptr};
        Start(g.asked);
        if (g.open && g.mode == Mode::Finding) g.mode = Mode::Playing;
        Refresh();
        Announce(Named(found.track.title, found.track.artist));
    } else if (g.upcoming && ticket == g.upcoming_ticket) {
        g.upcoming = nullptr;
        if (found.status == Status::Ok) {
            const bool same = g.coming.track.id == found.track.id;
            const uint64_t id = !g.queue.empty() ? g.queue.front().id : same ? g.coming.id : ++g.songs;
            g.next = {id, found.track, found.file, same ? g.coming.cover : nullptr};
            if (g.want_next && !g.hold) Advance();
        } else if (!g.queue.empty()) {
            const std::wstring missed = g.queue.front().track.title;
            g.queue.pop_front();
            g.coming = {};
            Say(L"Skipped: " + missed, 2300);
            if (g.want_next && !g.hold) Skip();
            else EnsureNext();
            Refresh();
        } else {
            g.coming = {};  // the radio found nothing; Resume asks again
            Refresh();
        }
    } else {
        fs::remove(found.file, error);
    }
}

void Playback(AudioEvent event) {
    switch (event) {
    case AudioEvent::Started:
        if (g.open && g.mode == Mode::Playing && !g.search) SetTimer(g.window, kLeaveTimer, 3500, nullptr);
        EnsureNext();
        Refresh();
        break;
    case AudioEvent::Ended:
        if (!g.hold) Skip();
        break;
    case AudioEvent::Failed:  // no automatic retry: a machine that cannot play would download for ever
        audio::Close();
        Delete(g.current);
        Say(L"Couldn\u2019t play that one", 2800);
        break;
    case AudioEvent::PlayKey: Transport(Command::Resume); break;
    case AudioEvent::PauseKey: Transport(Command::Pause); break;
    case AudioEvent::NextKey: Transport(Command::Next); break;
    }
}

const AccessHost& Host() {
    static const AccessHost host{
        [] { return g.said.empty() ? WindowText(g.window) : g.said; },
        Controls,
        [](Target target) {
            RECT box = g.island.Box(target);
            if (!IsRectEmpty(&box)) MapWindowPoints(g.window, nullptr, reinterpret_cast<POINT*>(&box), 2);
            return box;
        },
        Act,
    };
    return host;
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    const bool typing = g.open && g.mode == Mode::Input;
    const bool panel = g.open && g.mode == Mode::Panel;
    const POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};  // of the mouse messages
    switch (message) {
    case WM_HOTKEY:
        if (typing || panel) {
            Leave();
            GiveFocusBack();
        } else {
            Open();
        }
        return 0;
    case WM_NOTCH_OPEN:
        if (!typing && !panel) Open();
        return 0;
    case WM_SETFOCUS:
        if (typing || panel) SetFocus(g.edit);
        return 0;
    case WM_COMMAND:  // text set from outside, as by a screen reader or voice access
        if (reinterpret_cast<HWND>(lparam) == g.edit && HIWORD(wparam) == EN_CHANGE && (typing || panel)) Edited();
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(wparam) == WA_INACTIVE && (typing || panel)) Leave();
        break;
    case WM_SYSCOMMAND:
        if ((wparam & 0xFFF0) == SC_KEYMENU) return 0;  // letting go of Alt after Alt+M must not start menu mode
        break;
    case WM_MOUSEACTIVATE: return typing || panel ? MA_ACTIVATE : MA_NOACTIVATE;
    case WM_SETCURSOR: {
        POINT at{};
        GetCursorPos(&at);
        ScreenToClient(window, &at);
        if (!g.open || !OverField(at)) break;
        SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
        return TRUE;
    }
    case WM_MOUSEMOVE: {
        TRACKMOUSEEVENT leave{sizeof leave, TME_LEAVE, window, 0};
        TrackMouseEvent(&leave);
        if (g.open) Hover(point);
        return 0;
    }
    case WM_MOUSELEAVE:
        if (!g.down) g.island.Point({}, false);
        return 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:  // a second quick press on a button is still a press
        Press(point, message == WM_LBUTTONDBLCLK);
        return 0;
    case WM_LBUTTONUP:
        Lift(point);
        return 0;
    case WM_CAPTURECHANGED:
        if (g.down) {  // taken away mid press, so the press never finishes
            g.down = g.scrubbing = g.selecting = false;
            g.island.Point({}, false);
            Refresh();
        }
        return 0;
    case WM_MOUSEWHEEL:
        if (panel) {
            KillTimer(window, kLeaveTimer);
            g.island.Scroll(-GET_WHEEL_DELTA_WPARAM(wparam) / 120.0f);
        }
        return 0;
    case WM_TIMER:
        if (wparam == kProgressTimer) {
            if (!audio::Playing()) Refresh();  // the media keys pause without telling us
            else if (!g.scrubbing) Progress();
            return 0;
        }
        if (wparam == kBlinkTimer) {
            g.blink = !g.blink;
            if ((typing || panel) && Caret() != g.shown.caret) {
                g.shown.caret = Caret();
                g.island.Set(g.shown);
            }
            return 0;
        }
        KillTimer(window, wparam);
        if (wparam == kMatchTimer) {
            FindMatch();
        } else if (wparam == kStatusTimer) {
            g.status.clear();
            Refresh();
        } else if (!typing) {
            if (PointerOnPill()) {
                SetTimer(window, kLeaveTimer, 1200, nullptr);
            } else {
                Leave();
                if (panel) GiveFocusBack();
            }
        }
        return 0;
    case WM_NOTCH_VOICE: {
        const auto speech = Take<Speech>(lparam);
        if (g.listening && wparam == g.voice_ticket) Heard(*speech);
        return 0;
    }
    case WM_NOTCH_SETUP:
        if (g.search && wparam == g.search_ticket && g.open && g.mode == Mode::Finding) {
            g.message = L"Setting up, first time only";
            Refresh();
        }
        return 0;
    case WM_NOTCH_READY:
        if (g.open && g.mode == Mode::Message && g.working) {
            const std::wstring how = g.hotkey.empty() ? L"Open the app again" : L"Press " + g.hotkey;
            Say(lparam ? L"Ready. " + how + L" anytime" : L"Couldn\u2019t reach YouTube Music", 4000);
        }
        return 0;
    case WM_NOTCH_TRACK: {
        const auto track = Take<Track>(lparam);
        if (g.search && wparam == g.search_ticket) {
            g.asked = {g.asked.id, *track};
            StartCover(window, track->id);
            if (g.open && g.mode == Mode::Finding) g.mode = Mode::Playing;
            Refresh();
        } else if (g.upcoming && wparam == g.upcoming_ticket) {
            if (g.queue.empty()) {
                g.coming = {++g.songs, *track};
            } else {
                Song& front = g.queue.front();
                if (front.track.id != track->id) front.cover = nullptr;
                front.track = *track;  // the row keeps its title when another song is moved ahead of it
                g.coming = front;
            }
            if (!g.coming.cover) StartCover(window, track->id);
            Refresh();
        }
        return 0;
    }
    case WM_NOTCH_FOUND:
        Finished(*Take<Found>(lparam), wparam);
        return 0;
    case WM_NOTCH_MATCH: {
        const auto found = Take<Found>(lparam);
        if (g.matching && wparam == g.match_ticket) {
            g.matching.reset();
            if (found->status != Status::Ok) {
                g.match = {};
                g.adding.clear();
                Say(found->status == Status::Nothing ? L"Nothing found for that" : L"Couldn\u2019t reach YouTube Music", 2800);
            } else {
                g.match.track = found->track;
                StartCover(window, found->track.id);
                if (g.adding.empty()) Refresh();
                else AddMatch();
            }
        } else if (g.naming && wparam == g.naming_ticket) {
            g.naming.reset();
            const auto song = std::find_if(g.queue.begin(), g.queue.end(), [](const Song& s) { return s.id == g.naming_id; });
            if (found->status == Status::Ok && song != g.queue.end() && song->track.id.empty()) {
                song->track = found->track;
                StartCover(window, found->track.id);
            }
            Refresh();
        }
        return 0;
    }
    case WM_NOTCH_COVER: {
        const auto arrival = Take<CoverArrival>(lparam);
        if (!arrival->cover) return 0;
        for (Song* song : {&g.asked, &g.current, &g.coming, &g.next, &g.match})
            if (song->track.id == arrival->id) song->cover = arrival->cover;
        for (Song& song : g.queue)
            if (song.track.id == arrival->id) song.cover = arrival->cover;
        Refresh();
        return 0;
    }
    case WM_NOTCH_AUDIO:
        if (wparam == audio::Serial()) Playback(static_cast<AudioEvent>(lparam));
        return 0;
    case WM_NOTCH_CALL:
        (*reinterpret_cast<std::function<void()>*>(lparam))();
        return 1;  // tells the screen reader's thread that it ran
    case WM_GETOBJECT: return OnGetObject(window, wparam, lparam, Host());
    case WM_ENDSESSION:
        if (wparam) Quit();
        return 0;
    case WM_CLOSE:
        Quit();
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

// Everything drawing needs is given back once the pill is off screen.
void Hide() {
    ShowWindow(g.window, SW_HIDE);
    g.visible = false;
    g.island.Release();
    ReleaseMeters();
    CoFreeUnusedLibraries();
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

// Draws one frame. False once only a message can change the picture.
bool Frame(float seconds) {
    const bool microphone = g.mode == Mode::Input;
    const float level = g.shown.bars == Bars::Level && (!microphone || g.listening) ? Level(microphone) : 0;
    const bool more = g.island.Step(seconds, level);

    const RECT changed = g.island.Draw();
    if (!IsRectEmpty(&changed)) {
        const POINT source{};
        const SIZE size = g.island.Size();
        const BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        const UPDATELAYEREDWINDOWINFO update{sizeof update, nullptr, &g.origin, &size, g.island.Dc(), &source, 0, &blend, ULW_ALPHA, &changed};
        UpdateLayeredWindowIndirect(g.window, &update);
    }
    PlaceField();
    if (!g.island.Gone()) return more;
    Hide();
    return false;
}

}  // namespace

int WINAPI wWinMain(_In_ HINSTANCE instance, _In_opt_ HINSTANCE, _In_ PWSTR arguments, _In_ int) {
    if (wcsncmp(arguments, L"--uninstall", 11) == 0) {
        Uninstall();
        return 0;
    }
    // The one developer switch: run in place, keep data beside the exe, stay muted.
    wchar_t value[2]{};
    const bool dev = GetEnvironmentVariableW(L"NOTCH_DEV", value, 2) == 1 && value[0] == L'1';
    if (!dev && Install()) return 0;

    const wchar_t* window_class = dev ? L"SimpleNotchMusicDev" : kWindowClass;
    CreateMutexW(nullptr, FALSE, dev ? L"Local\\SimpleNotchMusicDev" : L"Local\\SimpleNotchMusic");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (const HWND other = FindWindowW(window_class, nullptr)) {
            DWORD process_id = 0;
            GetWindowThreadProcessId(other, &process_id);
            AllowSetForegroundWindow(process_id);
            PostMessageW(other, WM_NOTCH_OPEN, 0, 0);
        }
        return 0;
    }

    winrt::init_apartment();  // multithreaded: nothing here needs a UI apartment
    g.data = dev ? ExePath().parent_path() / L"data" : InstallFolder();
    std::error_code error;
    fs::remove_all(g.data / L"cache", error);  // whatever a crash or a killed lookup left
    fs::create_directories(g.data / L"cache", error);
    for (const wchar_t* leftover : {L"yt-dlp.exe.part", L"yt-dlp.exe.old", L"yt-dlp.exe.new"}) fs::remove(g.data / leftover, error);

    WNDCLASSEXW window{sizeof window};
    window.style = CS_DBLCLKS;
    window.lpfnWndProc = WindowProc;
    window.hInstance = instance;
    window.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    window.lpszClassName = window_class;
    RegisterClassExW(&window);
    g.window = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW, window_class, L"SimpleNotchMusic", WS_POPUP,
                               0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
    if (!g.window) return 1;
    // The words are typed into a real edit control, for its cursor, selection, undo, input methods and screen readers.
    // The bitmap covers it. The hidden label before it is its name.
    g.label = CreateWindowExW(0, L"STATIC", L"Play what?", WS_CHILD, 0, 0, 0, 0, g.window, nullptr, instance, nullptr);
    g.edit = CreateWindowExW(0, L"EDIT", nullptr, WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 0, 0, 1, 1, g.window, nullptr, instance,
                             nullptr);
    if (!g.edit) return 1;
    SendMessageW(g.edit, EM_SETLIMITTEXT, kMaxInput, 0);
    g.edit_proc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(g.edit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(FieldProc)));

    constexpr struct { UINT modifiers, key; const wchar_t* name; } hotkeys[] = {
        {MOD_ALT, 'M', L"Alt+M"},
        {MOD_CONTROL | MOD_ALT, VK_SPACE, L"Ctrl+Alt+Space"},
        {MOD_CONTROL | MOD_SHIFT, 'M', L"Ctrl+Shift+M"},
    };
    for (const auto& hotkey : hotkeys) {
        if (!RegisterHotKey(g.window, 1, hotkey.modifiers | MOD_NOREPEAT, hotkey.key)) continue;
        g.hotkey = hotkey.name;
        break;
    }

    audio::Init(g.window, dev);
    if (!fs::exists(g.data / L"yt-dlp.exe", error)) {
        Say(L"Setting up, first time only", 0, true);
        StartSetup(g.window, ++g.ticket, g.data);
    } else {
        SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
    }

    using Clock = std::chrono::steady_clock;
    auto last = Clock::now();
    bool animating = g.visible;
    MSG message{};
    for (;;) {
        // Not GetMessage: a sent message (focus lost, a screen reader) changes the picture too and must wake the loop.
        if (!animating) {
            MsgWaitForMultipleObjectsEx(0, nullptr, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            last = Clock::now() - std::chrono::milliseconds(16);
        } else if (g.island.Ambient()) {
            MsgWaitForMultipleObjectsEx(0, nullptr, 33, QS_ALLINPUT, MWMO_INPUTAVAILABLE);  // only the bars move
        } else if (FAILED(DwmFlush())) {
            Sleep(16);
        }
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) ExitProcess(0);  // detached workers may still be running; skip static destructors
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        const auto now = Clock::now();
        const float seconds = std::min(std::chrono::duration<float>(now - last).count(), 0.05f);
        last = now;
        animating = g.visible && Frame(seconds);
    }
}
