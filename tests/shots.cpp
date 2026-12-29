// Renders every state of the pill to PNG without a window and checks how it moves, what can be hit, what a partial repaint
// leaves behind and what its frames cost.
//   shots.exe <folder> [states|strips|checks|times]     without the last one, all four
#undef NDEBUG
#include "../src/notch.h"  // first: it defines NOMINMAX

#include <wincodec.h>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <functional>
#include <map>
#include <numeric>
#include <random>
#include <set>
#include <vector>

using namespace notch;

namespace {

constexpr float kScale = 2;
constexpr float kFrame = 1.0f / 165;
const Palette kPlain{0x000000, 0xFFFFFF, 0x1AEBFF, 0x3FF23F, true};

std::shared_ptr<const Cover> MakeCover(uint32_t back, uint32_t front) {
    auto cover = std::make_shared<Cover>();
    cover->size = 72;
    for (int y = 0; y < 72; ++y)
        for (int x = 0; x < 72; ++x) {
            const bool disc = (x - 44) * (x - 44) + (y - 30) * (y - 30) < 20 * 20;
            cover->pixels.push_back(0xFF000000u | (disc ? front : back));
        }
    cover->accent = Accent(cover->pixels);
    return cover;
}

const auto warm = MakeCover(0xC2410C, 0xFDE68A);
const auto deep = MakeCover(0x1E1B8F, 0x312E81);  // dark and saturated: the accent has to be lightened
const auto grey = MakeCover(0x444444, 0xBBBBBB);
const auto teal = MakeCover(0x0F3D3E, 0x2DD4BF);
const auto night = MakeCover(0x0B0B0C, 0x151517);  // as dark as the fill

double Contrast(uint32_t a, uint32_t b) {
    const auto luminance = [](uint32_t c) {
        const auto linear = [](uint32_t channel) {
            const double v = channel / 255.0;
            return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * linear((c >> 16) & 255) + 0.7152 * linear((c >> 8) & 255) + 0.0722 * linear(c & 255);
    };
    const double x = luminance(a) + 0.05, y = luminance(b) + 0.05;
    return x > y ? x / y : y / x;
}

uint32_t Blend(uint32_t under, uint32_t over, double alpha) {
    uint32_t out = 0;
    for (int shift = 0; shift <= 16; shift += 8) {
        const double mixed = ((under >> shift) & 255) * (1 - alpha) + ((over >> shift) & 255) * alpha;
        out |= static_cast<uint32_t>(mixed + 0.5) << shift;
    }
    return out;
}

void SavePng(const std::filesystem::path& path, const uint32_t* pixels, SIZE size) {
    winrt::com_ptr<IWICImagingFactory> factory;
    winrt::com_ptr<IWICStream> stream;
    winrt::com_ptr<IWICBitmapEncoder> encoder;
    winrt::com_ptr<IWICBitmapFrameEncode> frame;
    winrt::check_hresult(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.put())));
    winrt::check_hresult(factory->CreateStream(stream.put()));
    winrt::check_hresult(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE));
    winrt::check_hresult(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.put()));
    winrt::check_hresult(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache));
    winrt::check_hresult(encoder->CreateNewFrame(frame.put(), nullptr));
    winrt::check_hresult(frame->Initialize(nullptr));
    winrt::check_hresult(frame->SetSize(size.cx, size.cy));
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    winrt::check_hresult(frame->SetPixelFormat(&format));
    winrt::check_hresult(frame->WritePixels(size.cy, size.cx * 4, size.cx * size.cy * 4,
        reinterpret_cast<BYTE*>(const_cast<uint32_t*>(pixels))));
    winrt::check_hresult(frame->Commit());
    winrt::check_hresult(encoder->Commit());
}

// Blends the premultiplied surface over a flat colour, as the desktop compositor would.
uint32_t Over(uint32_t source, uint32_t background) {
    const uint32_t alpha = source >> 24;
    uint32_t pixel = 0xFF000000u;
    for (int shift = 0; shift <= 16; shift += 8) {
        const uint32_t under = ((background >> shift) & 255) * (255 - alpha) / 255;
        pixel |= std::min(((source >> shift) & 255) + under, 255u) << shift;
    }
    return pixel;
}

void Save(const std::filesystem::path& folder, const std::string& name, Island& island) {
    const SIZE size = island.Size();
    for (const auto& [suffix, background] : {std::pair<const char*, uint32_t>{"light", 0xECEBE8}, {"dark", 0x202124}}) {
        std::vector<uint32_t> out(static_cast<size_t>(size.cx) * size.cy);
        for (size_t i = 0; i < out.size(); ++i) out[i] = Over(island.Pixels()[i], background);
        SavePng(folder / (name + "_" + suffix + ".png"), out.data(), size);
    }
}

std::vector<uint32_t> Copy(const Island& island) {
    return {island.Pixels(), island.Pixels() + static_cast<size_t>(island.Size().cx) * island.Size().cy};
}

// ---- scenes

Scene Input(const std::wstring& text, bool placeholder, Bars bars) {
    Scene scene;
    scene.mode = Mode::Input;
    scene.text = text;
    scene.placeholder = placeholder;
    scene.caret = true;
    scene.cursor = scene.anchor = placeholder ? 0 : text.size();
    scene.bars = bars;
    return scene;
}

Scene EmptyInput() { return Input(L"Play what?", true, Bars::Level); }

Scene Playing(const wchar_t* title, const wchar_t* artist, std::shared_ptr<const Cover> cover) {
    Scene scene;
    scene.mode = Mode::Playing;
    scene.text = title;
    scene.artist = artist;
    scene.cover = std::move(cover);
    scene.bars = Bars::Level;
    return scene;
}

Scene Text(Mode mode, const wchar_t* text, Bars bars) {
    Scene scene;
    scene.mode = mode;
    scene.text = text;
    scene.bars = bars;
    return scene;
}

const std::vector<PanelRow> kSongs = {
    {1, L"Arabesque No. 1", L"Claude Debussy", warm},
    {2, L"Reverie", L"Claude Debussy", grey},
    {3, L"The next song from the pasted list", {}, nullptr},
    {4, L"Spiegel im Spiegel", L"Arvo P\x00E4rt", night},
    {5, L"Nuvole Bianche", L"Ludovico Einaudi", teal},
};
const PanelRow kMatch = {9, L"Gymnop\x00E9\x64ie No. 1", L"Erik Satie", deep};

Scene Queue(size_t rows) {
    Scene scene;
    scene.mode = Mode::Panel;
    scene.text = L"Clair de Lune";
    scene.artist = L"Claude Debussy";
    scene.cover = warm;
    scene.playing = scene.ready = true;
    scene.queue.assign(kSongs.begin(), kSongs.begin() + rows);
    return scene;
}

Scene Matching(size_t rows) {
    Scene scene = Queue(rows);
    scene.field = L"gymnop\x00E9\x64ie";
    scene.cursor = scene.anchor = scene.field.size();
    scene.caret = true;
    scene.match = kMatch;
    return scene;
}

Scene Pending(size_t rows) {
    Scene scene = Matching(rows);
    scene.pending = true;
    scene.match = {0, L"Searching", L"", nullptr};
    return scene;
}

// After Enter the row repeats the words while their song is fetched.
Scene Adding(size_t rows) {
    Scene scene = Pending(rows);
    scene.match = {0, scene.field, L"Adding", nullptr};
    return scene;
}

Scene Ringed(Scene scene, Part part, size_t row = 0) {
    scene.ring = true;
    scene.focus = {part, row};
    return scene;
}

using Act = std::function<void(Island&)>;

struct State {
    std::string name;
    Scene scene;
    float level = 0;
    Act then;  // after the first Set has come to rest
    bool plain = false;
};

std::vector<State> States() {
    Scene playing_input = EmptyInput();
    playing_input.cover = warm;

    Scene selected = Input(L"naatu naatu from RRR", false, Bars::Rest);
    selected.cursor = 6;
    selected.anchor = 11;

    const std::wstring long_words = L"play the slow acoustic version of everything i know about you by the weekend";
    Scene middle = Input(long_words, false, Bars::Rest);
    middle.cursor = middle.anchor = 44;

    Scene paused = Queue(3);
    paused.playing = false;
    paused.bars = Bars::Rest;

    Scene similar = Queue(1);
    similar.similar = true;
    similar.bars = Bars::Level;

    Scene nothing_found = Queue(2);
    nothing_found.field = L"qqqqzzzz";
    nothing_found.status = L"Nothing found for that";

    Scene nothing_loaded;
    nothing_loaded.mode = Mode::Panel;
    nothing_loaded.caret = true;

    Scene loading = Queue(2);
    loading.ready = false;
    loading.bars = Bars::Sweep;

    Scene long_names = Queue(3);
    long_names.text = L"The Night We Met (Original Motion Picture Soundtrack Version) [Remastered]";
    long_names.artist = L"Lord Huron, Phoebe Bridgers, The Cast of Thirteen Reasons Why";
    long_names.queue[0] = {7, L"Symphony No. 9 in D minor, Op. 125: IV. Presto, Allegro assai vivace",
        L"Berliner Philharmoniker", teal};

    const wchar_t* telugu = L"\x0C38\x0C3E\x0C2E\x0C1C\x0C35\x0C30\x0C17\x0C2E\x0C28";
    const wchar_t* telugu_by = L"\x0C38\x0C3F\x0C26\x0C4D \x0C36\x0C4D\x0C30\x0C40\x0C30\x0C3E\x0C2E\x0C4D";
    Scene telugu_panel = Queue(2);
    telugu_panel.text = telugu;
    telugu_panel.artist = telugu_by;
    telugu_panel.queue[0] = {8, telugu_by, telugu, grey};

    Scene bare = Matching(3);
    bare.cover = nullptr;
    bare.match.cover = nullptr;
    for (PanelRow& row : bare.queue) row.cover = nullptr;

    Scene field_selected = Matching(2);
    field_selected.cursor = 0;

    Scene rewind_disabled = loading;
    rewind_disabled.bars = Bars::Rest;

    const auto point = [](Part part, size_t row = 0, bool pressed = false) -> Act {
        return [=](Island& island) { island.Point({part, row}, pressed); };
    };

    return {
        {"01_listening", EmptyInput(), 0.3f},
        {"02_listening_while_playing", playing_input, 0.12f},
        {"03_typed", Input(L"tum hi ho", false, Bars::Rest)},
        {"04_typed_long", Input(long_words, false, Bars::Rest)},
        {"05_finding", Text(Mode::Finding, L"tum hi ho", Bars::Sweep)},
        {"06_playing", Playing(L"Blinding Lights", L"The Weeknd", warm), 0.4f},
        {"07_playing_long", Playing(long_names.text.c_str(), long_names.artist.c_str(), deep), 0.4f},
        {"08_playing_telugu", Playing(telugu, telugu_by, warm), 0.4f},
        {"09_playing_no_cover", Playing(L"Clair de Lune", L"Claude Debussy", nullptr), 0.4f},
        {"10_nothing_found", Text(Mode::Message, L"Nothing found for that", Bars::Rest)},
        {"11_setup", Text(Mode::Message, L"Setting up, first time only", Bars::Sweep)},
        {"12_voice_off", Input(L"Type a song. Tab opens speech settings", true, Bars::Rest)},
        {"13_unreachable", Text(Mode::Message, L"Couldn't reach YouTube Music", Bars::Rest)},
        {"14_ready", Text(Mode::Message, L"Ready. Press Ctrl+Alt+Space anytime", Bars::Rest)},
        {"15_paused", Text(Mode::Message, L"Paused", Bars::Rest)},
        {"16_playing_grey_cover", Playing(L"Hello", L"Adele", grey), 0.4f},
        {"17_typed_selected", selected},
        {"18_typed_long_caret_middle", Input(long_words, false, Bars::Rest), 0, [=](Island& island) { island.Set(middle); }},
        {"20_panel_empty_queue", Queue(0), 0.4f},
        {"21_panel_paused", paused},
        {"22_panel_match_5_rows", Matching(5)},
        {"23_panel_scrolled_middle", Queue(5), 0, [](Island& island) { island.Scroll(0.75f); }},
        {"24_panel_similar_one_row", similar, 0.4f},
        {"25_panel_nothing_found", nothing_found},
        {"26_panel_nothing_loaded", nothing_loaded},
        {"27_panel_loading", loading},
        {"28_panel_long_names", long_names},
        {"29_panel_telugu", telugu_panel},
        {"30_panel_hover_row", Queue(3), 0, point(Part::Row, 1)},
        {"31_panel_hover_cross", Queue(3), 0, point(Part::Remove, 1)},
        {"32_panel_hover_toggle", Queue(2), 0, point(Part::Toggle)},
        {"33_panel_pressed_toggle", Queue(2), 0, point(Part::Toggle, 0, true)},
        {"34_panel_hover_progress", Queue(2), 0, point(Part::Progress)},
        {"35_panel_hover_match", Matching(2), 0, point(Part::Match)},
        {"36_panel_rewind_disabled", rewind_disabled, 0, point(Part::Rewind)},
        {"37_panel_ring_toggle", Ringed(Queue(3), Part::Toggle)},
        {"38_panel_ring_row", Ringed(Queue(3), Part::Row, 2)},
        {"39_panel_ring_field", Ringed(Queue(3), Part::Field)},
        {"40_panel_ring_progress", Ringed(Queue(3), Part::Progress)},
        {"41_panel_pending", Pending(3)},
        {"42_panel_no_cover", bare},
        {"43_panel_field_selected", field_selected},
        {"44_panel_last_row_hovered", Queue(3), 0, point(Part::Row, 2)},
        {"45_panel_match_no_queue", Matching(0)},
        {"46_panel_adding", Adding(3)},
        {"50_plain_panel", Ringed(Matching(3), Part::Row, 1), 0.4f, {}, true},
        {"51_plain_playing", Playing(L"Blinding Lights", L"The Weeknd", warm), 0.4f, {}, true},
        {"52_plain_typed_selected", selected, 0, {}, true},
        {"53_plain_hover_toggle", rewind_disabled, 0, point(Part::Toggle), true},
    };
}

// A state at rest, drawn.
void Put(Island& island, const State& state, float scale) {
    island.SetScale(scale);
    if (state.plain) island.SetPalette(kPlain);
    island.SetProgress(65, 190);
    if (state.scene.mode == Mode::Input) island.Set(EmptyInput());  // typing grows from the empty width
    island.Set(state.scene);
    island.Show();
    island.Snap(state.level);
    if (state.then) state.then(island);
    island.Snap(state.level);
    island.Draw();
}

void SaveStates(const std::filesystem::path& folder) {
    for (const State& state : States()) {
        Island island;
        Put(island, state, kScale);
        Save(folder, state.name, island);
    }
    // Small text and hairlines at the two commonest scales, to be looked at enlarged.
    const std::set<std::string> crops = {"03_typed", "06_playing", "14_ready", "22_panel_match_5_rows", "38_panel_ring_row"};
    for (const State& state : States()) {
        if (!crops.count(state.name)) continue;
        for (const float scale : {1.0f, 1.25f}) {
            Island island;
            Put(island, state, scale);
            Save(folder, "scale" + std::to_string(static_cast<int>(scale * 100)) + "_" + state.name, island);
        }
    }
}

// ---- strips

struct Cue {
    float at;  // milliseconds
    Act act;
};

// Twelve evenly spaced frames in one picture, the screen edge ruled above each and the time under it.
void Strip(const std::filesystem::path& folder, const char* name, Island& island, float length, const std::vector<Cue>& cues) {
    constexpr int frames = 12, label = 30;
    const SIZE cell = island.Size();
    const int columns = cell.cy > cell.cx / 2 ? 4 : 2;
    const SIZE size{cell.cx * columns, (cell.cy + label) * frames / columns};
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), size.cx, -size.cy, 1, 32, BI_RGB};
    void* bits = nullptr;
    const HDC dc = CreateCompatibleDC(nullptr);
    const HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    const HGDIOBJ old = SelectObject(dc, bitmap);
    auto* out = static_cast<uint32_t*>(bits);
    std::fill_n(out, static_cast<size_t>(size.cx) * size.cy, 0xFFECEBE8u);
    SetBkMode(dc, TRANSPARENT);

    size_t cue = 0;
    int taken = 0;
    for (int frame = 1; taken < frames; ++frame) {
        const float time = frame * kFrame * 1000;
        for (; cue < cues.size() && cues[cue].at <= time; ++cue) cues[cue].act(island);
        island.Step(kFrame, 0.25f);
        island.Draw();
        if (time < length * (taken + 1) / frames) continue;
        const int left = (taken % columns) * cell.cx, top = (taken / columns) * (cell.cy + label);
        for (int y = 0; y < cell.cy; ++y)
            for (int x = 0; x < cell.cx; ++x)
                out[static_cast<size_t>(top + y) * size.cx + left + x] = Over(island.Pixels()[y * cell.cx + x], 0xECEBE8);
        for (int x = 0; x < cell.cx; ++x) out[static_cast<size_t>(top) * size.cx + left + x] = 0xFF9A9893u;
        wchar_t text[32];
        const int characters = swprintf_s(text, L"%.0f ms", time);
        TextOutW(dc, left + cell.cx / 2 - 24, top + cell.cy + 4, text, characters);
        ++taken;
    }
    GdiFlush();
    for (size_t i = 0; i < static_cast<size_t>(size.cx) * size.cy; ++i) out[i] |= 0xFF000000u;  // GDI text clears alpha
    SavePng(folder / (std::string(name) + ".png"), out, size);
    SelectObject(dc, old);
    DeleteObject(bitmap);
    DeleteDC(dc);
}

// A strip that starts from a scene at rest.
void StripFrom(const std::filesystem::path& folder, const char* name, const Scene& scene, float length,
               const std::vector<Cue>& cues, float scale) {
    Island island;
    island.SetScale(scale);
    island.SetProgress(65, 190);
    island.Set(scene);
    island.Show();
    island.Snap(0.3f);
    island.Draw();
    Strip(folder, name, island, length, cues);
}

Act To(const Scene& scene) {
    return [scene](Island& island) { island.Set(scene); };
}

void SaveStrips(const std::filesystem::path& folder) {
    {
        Island island;
        island.SetScale(kScale);
        island.Set(EmptyInput());
        island.Show();
        Strip(folder, "strip_arrive", island, 500, {});
    }
    {
        static const std::wstring words = L"naatu naatu";
        std::vector<Cue> cues;
        for (size_t i = 1; i <= words.size(); ++i)
            cues.push_back({i * 90.0f, To(Input(words.substr(0, i), false, Bars::Rest))});
        StripFrom(folder, "strip_type", EmptyInput(), 1200, cues, kScale);
    }
    StripFrom(folder, "strip_find_to_song", Input(L"tum hi ho", false, Bars::Rest), 960,
              {{1, To(Text(Mode::Finding, L"tum hi ho", Bars::Sweep))},
               {400, To(Playing(L"Tum Hi Ho", L"Arijit Singh, Mithoon", nullptr))},
               {720, To(Playing(L"Tum Hi Ho", L"Arijit Singh, Mithoon", warm))}},
              kScale);
    StripFrom(folder, "strip_leave", Playing(L"Blinding Lights", L"The Weeknd", warm), 300,
              {{1, [](Island& pill) { pill.Hide(); }}}, kScale);

    Scene playing = Playing(L"Clair de Lune", L"Claude Debussy", warm);
    Scene panel = Queue(5);
    panel.bars = Bars::Level;
    {
        Island island;
        island.SetScale(1);
        island.SetProgress(65, 190);
        island.Set(panel);  // shown first, so the surface is already tall enough for every cell of the strip
        island.Show();
        island.Draw();
        island.Set(playing);
        island.Snap(0.3f);
        island.Draw();
        Strip(folder, "strip_open", island, 500, {{1, To(panel)}});
    }
    StripFrom(folder, "strip_close", panel, 500, {{1, To(playing)}}, 1);
    StripFrom(folder, "strip_panel_leave", panel, 400, {{1, [](Island& pill) { pill.Hide(); }}}, 1);

    Scene added = Queue(3);
    added.queue.push_back(kMatch);
    StripFrom(folder, "strip_add", Matching(3), 500, {{1, To(added)}}, 1);
    Scene first = Queue(0);
    first.queue.push_back(kMatch);
    StripFrom(folder, "strip_add_first", Matching(0), 500, {{1, To(first)}}, 1);

    Scene removed = Queue(5);
    removed.queue.erase(removed.queue.begin() + 1);
    StripFrom(folder, "strip_remove", Queue(5), 400, {{1, To(removed)}}, 1);

    Scene paused = Queue(2);
    paused.playing = false;
    StripFrom(folder, "strip_play_pause", Queue(2), 300, {{1, To(paused)}}, 1);
    StripFrom(folder, "strip_pending_to_match", Pending(2), 500, {{60, To(Matching(2))}}, 1);
    StripFrom(folder, "strip_pending_to_adding", Pending(2), 300, {{60, To(Adding(2))}}, 1);

    Scene next = Queue(3);
    next.text = L"Arabesque No. 1";
    next.cover = teal;
    StripFrom(folder, "strip_next_song", Queue(3), 400, {{1, To(next)}}, 1);
    StripFrom(folder, "strip_ring", Ringed(Queue(3), Part::Toggle), 300, {{1, To(Ringed(Queue(3), Part::Row, 1))}}, 1);
}

// ---- checks

// Steps until only an event could change the picture and returns how long that took, in seconds.
float Settle(Island& island) {
    int frames = 1;
    while (island.Step(kFrame, 0)) {
        island.Draw();
        assert(++frames < 1000);
    }
    return frames * kFrame;
}

bool Same(const RECT& a, const RECT& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom; }

// From any state, a new target starts from where the pill is: no jump in place or size, and no row jumps either.
void CheckContinuity() {
    std::vector<Scene> scenes = {
        EmptyInput(),
        Input(L"naatu", false, Bars::Rest),
        Input(L"a very long request that fills the whole input and then some more of it", false, Bars::Rest),
        Text(Mode::Finding, L"tum hi ho", Bars::Sweep),
        Playing(L"Blinding Lights", L"The Weeknd", warm),
        Playing(L"Clair de Lune", L"Claude Debussy", warm),
        Playing(L"The Night We Met (Original Motion Picture Soundtrack)", L"Lord Huron, Phoebe Bridgers", nullptr),
        Text(Mode::Message, L"Paused", Bars::Rest),
        Queue(0), Queue(1), Queue(3), Queue(5), Matching(5), Pending(2), Adding(2), Ringed(Queue(5), Part::Row, 4),
    };
    Scene shuffled = Queue(5);
    std::reverse(shuffled.queue.begin(), shuffled.queue.end());
    shuffled.queue.erase(shuffled.queue.begin() + 2);
    shuffled.queue.push_back(kMatch);
    scenes.push_back(shuffled);
    Scene nothing;
    nothing.mode = Mode::Panel;
    scenes.push_back(nothing);

    std::mt19937 random(7);
    Island island;
    island.SetScale(1);
    std::vector<uint64_t> ids;  // of the queue last given to the panel
    bool panel = false;
    for (int frame = 0; frame < 20000; ++frame) {
        if (random() % 25 == 0) {
            const bool hidden = island.Gone();
            const D2D1_RECT_F before = island.Outline().rect;
            const unsigned act = random() % 14;
            if (act == 0) {
                island.Hide();
            } else if (act == 1) {
                island.Show();
            } else if (act == 2) {
                island.Scroll(static_cast<float>(random() % 7) - 3);
            } else if (act == 3) {
                island.Point({static_cast<Part>(random() % 10), random() % 5}, random() % 2);
            } else if (act == 4) {
                island.SetProgress(static_cast<float>(random() % 200), 190);
            } else {
                const Scene& scene = scenes[random() % scenes.size()];
                std::map<uint64_t, LONG> tops;
                for (size_t i = 0; panel && i < ids.size(); ++i)
                    if (const RECT box = island.Box({Part::Row, i}); box.bottom > box.top) tops[ids[i]] = box.top;
                const bool stayed = panel && scene.mode == Mode::Panel;
                island.Set(scene);
                panel = scene.mode == Mode::Panel;
                if (panel) {
                    ids.clear();
                    for (const PanelRow& row : scene.queue) ids.push_back(row.id);
                }
                for (size_t i = 0; stayed && !hidden && i < ids.size(); ++i) {
                    const RECT box = island.Box({Part::Row, i});
                    const auto was = tops.find(ids[i]);
                    if (was != tops.end() && box.bottom > box.top) assert(std::abs(box.top - was->second) <= 1);
                }
            }
            const D2D1_RECT_F after = island.Outline().rect;
            if (!hidden)
                assert(before.left == after.left && before.top == after.top
                    && before.right == after.right && before.bottom == after.bottom);
        }
        const bool hidden = island.Gone();
        const Spring before[] = {island.Top(), island.Width(), island.Height()};
        island.Step(kFrame, 0.2f);
        island.Draw();
        const Spring after[] = {island.Top(), island.Width(), island.Height()};
        for (int i = 0; i < 3 && !hidden; ++i) {
            const float speed = std::max(std::abs(before[i].velocity), std::abs(after[i].velocity));
            // A frame can run one 1 ms tick more than its length, and coming to rest snaps under half a unit.
            assert(std::abs(after[i].value - before[i].value) <= speed * (kFrame + 0.001f) + 0.5f);
        }
        if (!island.Gone()) {
            const D2D1_RECT_F rect = island.Outline().rect;
            assert(rect.left >= 0 && rect.right <= 424 && rect.bottom <= island.Size().cy);  // inside the bitmap
        }
    }
    island.Show();
    island.Set(Text(Mode::Message, L"Paused", Bars::Rest));
    island.Point({}, false);
    Settle(island);
    for (const Spring& spring : {island.Top(), island.Width(), island.Height()})
        assert(spring.velocity == 0 && spring.value == spring.target);
    assert(island.Height().value == 32 && island.Top().value == 10);
    island.Hide();
    Settle(island);
    assert(island.Gone());
}

// The arrival and the leave, measured: the dip, the stretch, the time each takes, and the same path at 60 Hz.
void CheckMotion() {
    const Scene empty = Input(L"Play what?", true, Bars::Rest);
    const auto arriving = [&](Island& island) {
        island.SetScale(1);
        island.Set(empty);
        island.Show();
    };

    Island fast;
    arriving(fast);
    float tallest = 0, flattest = 100, deepest = 0, time = 0;
    do {
        time += kFrame;
        const D2D1_RECT_F rect = fast.Outline().rect;
        deepest = std::max(deepest, fast.Top().value);
        if (fast.Width().value < 31) {
            tallest = std::max(tallest, rect.bottom - rect.top);
            flattest = std::min(flattest, rect.bottom - rect.top);
        }
    } while (fast.Step(kFrame, 0));
    wprintf(L"arrive: still after %.0f ms, dips %.1f below rest, drop %.1f to %.1f tall\n",
        time * 1000, deepest - 10, flattest, tallest);
    assert(time > 0.38f && time < 0.53f && deepest > 14 && deepest < 18);
    assert(tallest > 35 && tallest <= 37.5f && flattest > 25.5f && flattest < 28);

    Island quick, slow;
    arriving(quick);
    arriving(slow);
    for (int i = 0; i < 33; ++i) quick.Step(1.0f / 165, 0);  // 200 ms
    for (int i = 0; i < 12; ++i) slow.Step(1.0f / 60, 0);    // 200 ms
    const D2D1_RECT_F a = quick.Outline().rect, b = slow.Outline().rect;
    assert(std::abs(a.left - b.left) < 1.5f && std::abs(a.top - b.top) < 1.5f && std::abs(a.bottom - b.bottom) < 1.5f);

    fast.Hide();
    const float leaving = Settle(fast);
    wprintf(L"leave: gone after %.0f ms\n", leaving * 1000);
    assert(fast.Gone() && leaving > 0.2f && leaving < 0.4f);

    // With animations off in Windows both ends are immediate.
    Island still;
    still.SetScale(1);
    still.SetMotion(false);
    still.Set(empty);
    still.Show();
    assert(still.Outline().rect.top == 10 && still.Width().value == still.Width().target);
    still.Hide();
    assert(still.Gone());

    // How long the panel takes to open from the playing pill.
    Island opening;
    opening.SetScale(1);
    opening.Set(Playing(L"Clair de Lune", L"Claude Debussy", warm));
    opening.Show();
    opening.Snap(0);
    Scene panel = Queue(3);
    panel.bars = Bars::Rest;
    opening.Set(panel);
    wprintf(L"panel: open after %.0f ms\n", Settle(opening) * 1000);
}

// With animations off every change is at its end state at once, and the picture is the one a fresh start would draw.
void CheckNoMotion() {
    Scene removed = Matching(5);
    removed.queue.erase(removed.queue.begin() + 1);
    removed.match = {};
    removed.playing = false;
    removed.bars = Bars::Rest;
    Island moved, fresh;
    for (Island* island : {&moved, &fresh}) {
        island->SetScale(kScale);
        island->SetMotion(false);
        island->SetProgress(65, 190);
    }
    moved.Set(Playing(L"Clair de Lune", L"Claude Debussy", warm));
    moved.Show();
    moved.Draw();
    moved.Set(Matching(5));
    moved.Draw();
    moved.Set(removed);
    moved.Draw();
    fresh.Set(removed);
    fresh.Show();
    fresh.Draw();
    assert(moved.Height().value == moved.Height().target && moved.Height().value == fresh.Height().value);
    assert(Copy(moved) == Copy(fresh));
}

int partial_failures = 0;

// What a frame that repaints only a part leaves on the surface must be what a full repaint would draw.
void CheckPartial(const char* what, const Scene& scene, float scale, const Act& change, bool plain = false) {
    Island island;
    island.SetScale(scale);
    const Palette palette = plain ? kPlain : Palette{};
    island.SetPalette(palette);
    island.SetProgress(65, 190);
    island.Set(scene);
    island.Show();
    island.Snap(0.1f);
    island.Draw();
    change(island);
    island.Step(1.0f / 60, 0.6f);
    const RECT first = island.Draw();  // a change of the scene repaints everything once
    island.Step(1.0f / 60, 0.3f);
    RECT changed = island.Draw();
    if (IsRectEmpty(&changed)) changed = first;
    const long long area = static_cast<long long>(changed.right - changed.left) * (changed.bottom - changed.top);
    const long long whole = static_cast<long long>(island.Size().cx) * island.Size().cy;
    const std::vector<uint32_t> partial = Copy(island);
    island.SetPalette(palette);  // repaints everything
    island.Draw();
    const std::vector<uint32_t> full = Copy(island);
    size_t different = 0;
    int worst = 0;
    RECT where{LONG_MAX, LONG_MAX, 0, 0};
    for (size_t i = 0; i < full.size(); ++i) {
        if (partial[i] == full[i]) continue;
        ++different;
        const LONG x = static_cast<LONG>(i % island.Size().cx), y = static_cast<LONG>(i / island.Size().cx);
        where = {std::min(where.left, x), std::min(where.top, y), std::max(where.right, x), std::max(where.bottom, y)};
        for (int shift = 0; shift < 32; shift += 8)
            worst = std::max(worst,
                std::abs(static_cast<int>((partial[i] >> shift) & 255) - static_cast<int>((full[i] >> shift) & 255)));
    }
    if (different || area <= 0 || area * 3 >= whole) {
        wprintf(L"partial %hs at %.2f: %zu pixels differ (by up to %d, in %ld,%ld to %ld,%ld), repainted %ld,%ld to %ld,%ld\n",
                what,
                scale, different, worst, different ? where.left : 0, different ? where.top : 0, where.right, where.bottom,
                changed.left, changed.top, changed.right, changed.bottom);
        ++partial_failures;
    }
}

void CheckPartialRepaints() {
    const auto nothing = [](Island&) {};
    const auto point = [](Part part, size_t row = 0, bool pressed = false) -> Act {
        return [=](Island& island) { island.Point({part, row}, pressed); };
    };
    Scene panel = Matching(5);
    panel.bars = Bars::Level;
    Scene quiet = Matching(3);
    Scene blinked = quiet;
    blinked.caret = false;
    Scene moved = quiet;
    moved.cursor = moved.anchor = 3;
    Scene selected = quiet;
    selected.cursor = 1;
    Scene paused = Queue(3);
    paused.playing = false;
    Scene typed = Input(L"tum hi ho", false, Bars::Rest);
    Scene typed_blinked = typed;
    typed_blinked.caret = false;

    for (const float scale : {1.0f, 1.25f, 1.5f, 2.0f}) {
        CheckPartial("bars, input", EmptyInput(), scale, nothing);
        CheckPartial("bars, playing", Playing(L"Hello", L"Adele", warm), scale, nothing);
        CheckPartial("bars, panel", panel, scale, nothing);
        CheckPartial("progress", quiet, scale, [](Island& island) {
            island.Step(1.0f / 60, 0);
            island.Draw();
            island.SetProgress(70, 190);
        });
        CheckPartial("hovered button", quiet, scale, point(Part::Toggle));
        CheckPartial("pressed button", quiet, scale, point(Part::Next, 0, true));
        CheckPartial("hovered row", quiet, scale, point(Part::Row, 1));
        CheckPartial("hovered cross", quiet, scale, point(Part::Remove, 2));
        CheckPartial("hovered match", quiet, scale, point(Part::Match));
        CheckPartial("hovered progress", quiet, scale, point(Part::Progress));
        CheckPartial("hovered button, plain", quiet, scale, point(Part::Toggle), true);
        CheckPartial("caret blink", quiet, scale, To(blinked));
        CheckPartial("caret move", quiet, scale, [&](Island& island) {
            island.Set(moved);
            island.Draw();
            island.Set(quiet);
            island.Draw();
            island.Set(moved);
        });
        CheckPartial("selection", quiet, scale, To(selected));
        CheckPartial("caret blink, pill", typed, scale, To(typed_blinked));
        CheckPartial("play to pause", Queue(3), scale, To(paused));
        CheckPartial("ring glide", Ringed(Queue(3), Part::Row, 0), scale, To(Ringed(Queue(3), Part::Row, 2)));
        CheckPartial("pending bars", Pending(3), scale, nothing);
    }
    assert(!partial_failures);
}

// The centre of every box on screen hits the thing it is the box of.
void CheckHits() {
    Scene similar = Queue(1);
    similar.similar = true;
    Scene loading = Queue(2);
    loading.ready = false;
    Scene nothing;
    nothing.mode = Mode::Panel;
    const struct {
        Scene scene;
        float scrolled;
        int targets;  // how many must be there
    } cases[] = {
        {Matching(5), 0, 14},       // header, progress, three buttons, field, match, four rows, three crosses, one cut off
        {Queue(5), 0.75f, 14},      // scrolled to the middle: five rows, two of them cut at the ends
        {Queue(5), 9, 13},          // to the end: the first row is gone, the second cut
        {similar, 0, 7},
        {loading, 0, 9},             // no progress line to hit
        {nothing, 0, 1},
        {Pending(0), 0, 6},
    };
    for (const float scale : {1.0f, 1.25f, 1.5f, 2.0f}) {
        for (const auto& test : cases) {
            Island island;
            island.SetScale(scale);
            island.SetProgress(65, 190);
            island.Set(test.scene);
            island.Show();
            island.Snap(0);
            island.Scroll(test.scrolled);
            island.Snap(0);
            island.Draw();
            int found = 0;
            for (int part = static_cast<int>(Part::Track); part <= static_cast<int>(Part::Remove); ++part) {
                const bool per_row = part == static_cast<int>(Part::Row) || part == static_cast<int>(Part::Remove);
                for (size_t row = 0; row < (per_row ? test.scene.queue.size() + 1 : 1); ++row) {
                    const Target target{static_cast<Part>(part), row};
                    const RECT box = island.Box(target);
                    if (box.right <= box.left || box.bottom <= box.top) continue;
                    ++found;
                    const Target hit = island.Hit({(box.left + box.right) / 2, (box.top + box.bottom) / 2});
                    if (hit != target) wprintf(L"hit: part %d row %zu at %.2f gave part %d row %zu\n", part, row, scale,
                                               static_cast<int>(hit.part), hit.row);
                    assert(hit == target);
                    // A row the list's edge cuts may be lower than a finger wants; everything else is at least 28.
                    const bool cut = part == static_cast<int>(Part::Row) && box.bottom - box.top < 43 * scale;
                    assert(cut || box.bottom - box.top >= 28 * scale - 1);
                }
            }
            if (found != test.targets) wprintf(L"hit: %d targets, expected %d\n", found, test.targets);
            assert(found == test.targets);
        }

        // A pill is one target, and its shadow is none.
        Island pill;
        pill.SetScale(scale);
        Scene hello = Playing(L"Hello", L"Adele", warm);
        hello.bars = Bars::Rest;  // so that it comes to rest
        pill.Set(hello);
        pill.Show();
        pill.Snap(0);
        const RECT box = pill.Box({Part::Track});
        assert(pill.Hit({(box.left + box.right) / 2, (box.top + box.bottom) / 2}).part == Part::Track);
        assert(pill.Hit({box.left, box.top}).part == Part::None && pill.Hit({box.left, box.bottom + 4}).part == Part::None);
        assert(pill.Box({Part::Toggle}).right == 0);

        // Hovered, it grows by 6 by 2.
        const D2D1_RECT_F before = pill.Outline().rect;
        pill.Point({Part::Track}, false);
        Settle(pill);
        const D2D1_RECT_F after = pill.Outline().rect;
        assert(std::abs((after.right - after.left) - (before.right - before.left) - 6) < 0.1f);
        assert(std::abs((after.bottom - after.top) - (before.bottom - before.top) - 2) < 0.1f);
    }
}

// The caret goes between clusters only, and its box is where the words are.
void CheckCaret() {
    const struct {
        std::wstring words;
        std::set<size_t> stops;
    } cases[] = {
        {L"tum hi", {0, 1, 2, 3, 4, 5, 6}},
        {L"a\xD83D\xDE00z", {0, 1, 3, 4}},                                                        // a surrogate pair
        {L"\xD83D\xDC68\x200D\xD83D\xDC69\x200D\xD83D\xDC67!", {0, 8, 9}},                        // a family, joined
        {L"\x0C38\x0C4D\x0C24\x0C4D\x0C30\x0C40\x0C15", {0, 6, 7}},                               // Telugu "stri" then "ka"
        {L"\x0915\x094D\x0937\x093F", {0, 4}},                                                    // Devanagari "kshi"
    };
    for (const bool panel : {false, true}) {
        for (const auto& test : cases) {
            Scene scene = panel ? Queue(0) : Input(test.words, false, Bars::Rest);
            if (panel) scene.field = test.words;
            Island island;
            island.SetScale(kScale);
            island.Set(EmptyInput());
            island.Set(scene);
            island.Show();
            island.Snap(0);
            std::set<size_t> seen;
            size_t last = 0;
            for (LONG x = 0; x < island.Size().cx; ++x) {
                const size_t at = island.CharAt(x);
                assert(at >= last);
                last = at;
                seen.insert(at);
            }
            if (seen != test.stops) {
                wprintf(L"caret: stops of case %d:", static_cast<int>(&test - cases));
                for (const size_t at : seen) wprintf(L" %zu", at);
                wprintf(L"\n");
            }
            assert(seen == test.stops);
        }
    }

    Island island;
    island.SetScale(kScale);
    Scene scene = Matching(0);
    island.Set(scene);
    island.Show();
    island.Snap(0);
    const RECT field = island.Box({Part::Field}), caret = island.CaretBox();
    assert(caret.left > field.left && caret.right < field.right && caret.top > field.top && caret.bottom < field.bottom);
    assert(std::abs((caret.bottom - caret.top) - 34) <= 1 && caret.right - caret.left <= 4);

    // Long words scroll to keep the caret 14 from the end, and come back when they are deleted.
    scene.field = std::wstring(80, L'm');
    scene.cursor = scene.anchor = 80;
    island.Set(scene);
    island.Snap(0);
    assert(std::abs(island.CaretBox().left / kScale - (40 + 48 + 270 - 14)) <= 1.5f);
    scene.cursor = scene.anchor = 0;
    island.Set(scene);
    island.Snap(0);
    assert(std::abs(island.CaretBox().right / kScale - (40 + 48)) <= 1);  // before the first letter, where the field begins
    scene.field = L"mm";
    scene.cursor = scene.anchor = 2;
    island.Set(scene);
    island.Snap(0);
    assert(island.CaretBox().left / kScale < 40 + 48 + 40);

    // What is drawn is where CaretBox says it is: at the start, between two letters and at the end.
    for (const size_t at : {0, 1, 2}) {
        std::vector<uint32_t> frames[2];
        for (const bool on : {true, false}) {
            scene.cursor = scene.anchor = at;
            scene.caret = on;
            island.Set(scene);
            island.Snap(0);
            island.SetPalette(Palette{});  // both frames are full repaints
            island.Draw();
            frames[on] = Copy(island);
        }
        const RECT box = island.CaretBox();
        size_t drawn = 0;
        for (size_t i = 0; i < frames[0].size(); ++i) {
            if (frames[0][i] == frames[1][i]) continue;
            const POINT pixel{static_cast<LONG>(i % island.Size().cx), static_cast<LONG>(i / island.Size().cx)};
            assert(PtInRect(&box, pixel));
            ++drawn;
        }
        assert(drawn);
    }

    // A selection has no caret, and over the placeholder the caret keeps 1.5 clear of its first letter.
    std::vector<uint32_t> frames[2];
    for (const bool on : {true, false}) {
        scene.cursor = 2;
        scene.anchor = 0;
        scene.caret = on;
        island.Set(scene);
        island.Snap(0);
        island.SetPalette(Palette{});
        island.Draw();
        frames[on] = Copy(island);
    }
    assert(frames[0] == frames[1]);
    scene.field.clear();
    scene.cursor = scene.anchor = 0;
    island.Set(scene);
    island.Snap(0);
    assert(40 + 48 - island.CaretBox().right / kScale >= 1.5f);
}

void CheckStillness() {
    Island island;
    island.SetScale(kScale);
    Scene panel = Matching(5);
    island.SetProgress(65, 190);
    island.Set(panel);
    island.Show();
    Settle(island);
    island.Draw();
    for (int i = 0; i < 100; ++i) {
        assert(!island.Step(kFrame, 0) && island.Ambient());
        const RECT changed = island.Draw();
        assert(IsRectEmpty(&changed));
    }
    // The same scene again, or a time too close to the last one, repaints nothing.
    island.Set(panel);
    island.SetProgress(65.05f, 190);
    const RECT same = island.Draw();
    assert(IsRectEmpty(&same));

    // With the bars going, nothing else moves.
    panel.bars = Bars::Level;
    island.Set(panel);
    for (int i = 0; i < 200; ++i) {
        island.Step(kFrame, 0.3f);
        island.Draw();
    }
    assert(island.Ambient());

    // The surface is small until a panel is shown, and again after it is released.
    Island lone;
    lone.SetScale(kScale);
    lone.Set(EmptyInput());
    assert(lone.Size().cx == 848 && lone.Size().cy == 208);
    lone.Set(Queue(5));
    assert(lone.Size().cy == 936);
    lone.Release();
    lone.Set(EmptyInput());
    lone.SetScale(kScale);
    assert(lone.Size().cy == 208);
}

void CheckContrast() {
    const uint32_t fill = 0x0B0B0C, field = Blend(fill, 0xFFFFFF, 0.09);
    for (const double step : {1.0, 0.62, 0.48}) {
        const double on_fill = Contrast(Blend(fill, 0xFFFFFF, step), fill);
        const double on_field = Contrast(Blend(field, 0xFFFFFF, step), field);
        wprintf(L"contrast: %.0f%% ink %.2f on the fill, %.2f on the field's tint\n", step * 100, on_fill, on_field);
        assert(on_fill >= 4.5 && on_field >= 4.5);
    }
    for (const auto& cover : {warm, deep, teal}) assert(Contrast(cover->accent, fill) >= 4.5 && cover->accent != 0xFFFFFF);
    assert(grey->accent == 0xFFFFFF);
}

void Check() {
    CheckContrast();
    CheckMotion();
    CheckNoMotion();
    CheckStillness();
    CheckHits();
    CheckCaret();
    CheckPartialRepaints();
    CheckContinuity();
}

// ---- timings

struct Frames {
    std::vector<double> ms;
    void Run(Island& island, float seconds, const std::function<void(float)>& before = {}) {
        for (float time = 0; time < seconds; time += kFrame) {
            if (before) before(time);
            const auto start = std::chrono::steady_clock::now();
            island.Step(kFrame, 0.1f + 0.3f * std::abs(std::sin(time * 9)));
            const RECT changed = island.Draw();
            const double took = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            if (!IsRectEmpty(&changed)) ms.push_back(took);
        }
    }
    void Print(const wchar_t* what, float scale) {
        std::sort(ms.begin(), ms.end());
        wprintf(L"%-22s %3.0f%%: %5zu drawn, average %.3f ms, median %.3f, 99th %.3f, worst %.3f (a frame is 6.06)\n", what,
                scale * 100, ms.size(), std::accumulate(ms.begin(), ms.end(), 0.0) / ms.size(), ms[ms.size() / 2],
                ms[ms.size() * 99 / 100], ms.back());
    }
};

// Time to step and draw each frame at 165 Hz through a whole request, and through what the panel does.
void Time(float scale) {
    Frames pill;
    for (int round = 0; round < 3; ++round) {
        Island island;
        island.SetScale(scale);
        island.Set(EmptyInput());
        island.Show();
        pill.Run(island, 1);
        island.Set(Text(Mode::Finding, L"tum hi ho", Bars::Sweep));
        pill.Run(island, 1);
        island.Set(Playing(L"Tum Hi Ho", L"Arijit Singh, Mithoon", warm));
        pill.Run(island, 2);
        island.Hide();
        pill.Run(island, 0.5f);
    }
    pill.Print(L"pill, a whole request", scale);

    Scene playing = Playing(L"Clair de Lune", L"Claude Debussy", warm);
    Scene panel = Matching(5);
    Frames opening;
    for (int round = 0; round < 12; ++round) {
        Island island;
        island.SetScale(scale);
        island.SetProgress(65, 190);
        island.Set(Queue(0));  // the surface is already grown, as after the first time
        island.Set(playing);
        island.Show();
        island.Snap(0);
        island.Draw();
        island.Set(panel);
        opening.Run(island, 0.45f);
    }
    opening.Print(L"panel opening", scale);

    Island island;
    island.SetScale(scale);
    island.SetProgress(0, 190);
    panel.bars = Bars::Level;
    island.Set(panel);
    island.Show();
    island.Snap(0);
    island.Draw();
    Frames bars;
    bars.Run(island, 3);
    bars.Print(L"panel, bars only", scale);

    panel.bars = Bars::Rest;
    island.Set(panel);
    Settle(island);
    island.Draw();
    Frames progress;
    float position = 0;
    progress.Run(island, 1, [&](float) { island.SetProgress(position += 1, 190); });
    progress.Print(L"panel, progress only", scale);

    Frames hover;
    int turn = 0;
    hover.Run(island, 2, [&](float) {
        if (++turn % 40 == 0) island.Point({turn % 80 ? Part::Row : Part::Toggle, 1}, false);
    });
    hover.Print(L"panel, hovering", scale);

    island.Set(Pending(5));
    island.Snap(0);
    island.Draw();
    Frames pending;
    pending.Run(island, 1);
    pending.Print(L"panel, searching", scale);

    Frames scrolling;
    island.Set(Queue(5));
    Settle(island);
    int scrolls = 0;
    scrolling.Run(island, 2, [&](float) {
        if (scrolls++ % 60 == 0) island.Scroll(scrolls % 120 == 1 ? 2.0f : -2.0f);
    });
    scrolling.Print(L"panel, scrolling", scale);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    winrt::init_apartment();
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::filesystem::path folder = argc > 1 ? argv[1] : L"shots";
    const std::wstring only = argc > 2 ? argv[2] : L"";
    std::filesystem::create_directories(folder);

    if (only.empty() || only == L"states") SaveStates(folder);
    if (only.empty() || only == L"strips") SaveStrips(folder);
    if (only.empty() || only == L"checks") Check();
    if (only.empty() || only == L"times") {
        Time(2);
        Time(1);
    }

    wprintf(L"shots: ok (%ls), wrote %ls\n", only.empty() ? L"all" : only.c_str(), folder.c_str());
    return 0;
}
