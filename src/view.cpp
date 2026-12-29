// What the pill shows, where it is and how it moves: a drop falls in from the screen edge, then one shape resizes to fit what
// it shows, from the small pill to the open panel. Units are DIP, y grows downwards. draw.cpp paints it.
#include "notch.h"

#include <algorithm>
#include <tuple>

namespace notch {
namespace {

constexpr float kTop = 10, kDrop = 30, kAbove = -kDrop - 2;
constexpr float kTick = 0.001f;   // fixed, so the path is the same at 60 Hz and 165 Hz
constexpr float kGravity = 2900;  // reaches the rest line in about 170 ms
constexpr float kFullStretchSpeed = 480;
constexpr float kFadeIn = 0.18f, kGlow = 1.2f;  // seconds: a new row, and the tint of one just added

bool Contains(D2D1_RECT_F box, float x, float y) { return x >= box.left && x < box.right && y >= box.top && y < box.bottom; }

bool Holds(const D2D1_ROUNDED_RECT& shape, float x, float y) {
    const float r = shape.radiusX;
    const float dx = std::max({shape.rect.left + r - x, x - (shape.rect.right - r), 0.0f});
    const float dy = std::max({shape.rect.top + r - y, y - (shape.rect.bottom - r), 0.0f});
    return x >= shape.rect.left && x <= shape.rect.right && y >= shape.rect.top && y <= shape.rect.bottom &&
        dx * dx + dy * dy <= r * r;
}

double Luminance(int red, int green, int blue) {
    const auto linear = [](int channel) {
        const double c = channel / 255.0;
        return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * linear(red) + 0.7152 * linear(green) + 0.0722 * linear(blue);
}

bool Same(const PanelRow& a, const PanelRow& b) {
    return a.id == b.id && a.title == b.title && a.artist == b.artist && a.cover == b.cover;
}

bool SameButCaret(const Scene& a, const Scene& b) {
    const auto rest = [](const Scene& s) {
        return std::tie(s.mode, s.bars, s.text, s.artist, s.placeholder, s.cover, s.field, s.status, s.pending, s.similar,
                        s.playing, s.ready, s.focus.part, s.focus.row, s.ring);
    };
    return rest(a) == rest(b) && Same(a.match, b.match) &&
           std::equal(a.queue.begin(), a.queue.end(), b.queue.begin(), b.queue.end(), Same);
}

}  // namespace

// The average of the saturated pixels, lightened until it reads against the pill (4.5:1).
uint32_t Accent(const std::vector<uint32_t>& bgra) {
    uint64_t red = 0, green = 0, blue = 0, count = 0;
    for (const uint32_t pixel : bgra) {
        const int r = (pixel >> 16) & 255, g = (pixel >> 8) & 255, b = pixel & 255;
        const int high = std::max({r, g, b}), low = std::min({r, g, b});
        if (high < 64 || (high - low) * 100 < high * 35) continue;
        red += r;
        green += g;
        blue += b;
        ++count;
    }
    if (count == 0 || count < bgra.size() / 50) return 0xFFFFFF;  // a grey cover

    const uint32_t dark = Palette{}.fill;
    const double fill = Luminance((dark >> 16) & 255, (dark >> 8) & 255, dark & 255);
    int r = static_cast<int>(red / count), g = static_cast<int>(green / count), b = static_cast<int>(blue / count);
    while ((Luminance(r, g, b) + 0.05) / (fill + 0.05) < 4.5) {
        r += (255 - r + 15) / 16;
        g += (255 - g + 15) / 16;
        b += (255 - b + 15) / 16;
    }
    return static_cast<uint32_t>(r << 16 | g << 8 | b);
}

// ---- what layout and painting both ask

float Island::Ramp(float value, float from, float to) { return std::clamp((value - from) / (to - from), 0.0f, 1.0f); }
float Island::Lerp(float from, float to, float at) { return from + (to - from) * at; }
bool Island::Empty(D2D1_RECT_F box) { return box.right <= box.left || box.bottom <= box.top; }
D2D1_RECT_F Island::Grow(D2D1_RECT_F box, float by) { return {box.left - by, box.top - by, box.right + by, box.bottom + by}; }
D2D1_RECT_F Island::Around(float x, float y, float reach) { return {x - reach, y - reach, x + reach, y + reach}; }
float Island::Sweep(float time, int bar) {
    return std::max(0.0f, 1 - std::abs(std::fmod(time * 7.0f, 8.0f) - 1.5f - bar) / 1.6f); }

float Island::Offset(const winrt::com_ptr<IDWriteTextLayout>& layout, size_t position) {
    float x = 0, y = 0;
    DWRITE_HIT_TEST_METRICS hit{};
    layout->HitTestTextPosition(static_cast<UINT32>(position), FALSE, &x, &y, &hit);
    return x;
}

const std::wstring& Island::TypedWords(const Scene& scene) {
    static const std::wstring none;
    if (scene.mode == Mode::Panel) return scene.field;
    return scene.mode == Mode::Input && !scene.placeholder ? scene.text : none;
}

std::wstring Island::Clock(int seconds) {
    return std::to_wstring(seconds / 60) + (seconds % 60 < 10 ? L":0" : L":") + std::to_wstring(seconds % 60);
}

Island::Sections Island::Arrange(const Scene& scene) {
    const float slot = !scene.match.title.empty() ? kRow : !scene.status.empty() ? kStatus : 0;
    const float field = scene.text.empty() ? kMargin : 150;
    // Under a match or a status the queue's label stands 6 further off.
    const float list = field + kFieldHigh + (slot > 0 ? kBelow + slot + (scene.queue.empty() ? 0 : kBelow) : 0);
    const float view = std::min(scene.queue.size() * kRow, kList);
    return {field, list, view > 0 ? list + kLabel + view + kInset : list + (slot > 0 ? kInset : kMargin)};
}

D2D1_RECT_F Island::PillBars(float width, float height, float top, float side) {
    const float big = Ramp(height, kTypingHigh, kPlayingHigh), span = Lerp(kSmallBars, kBigBars, big);
    const float pad = std::min(kPad + 5 * big, (width - span) / 2);  // centred while there is no room to spare
    const float x = kCentre - width / 2 + pad + (width - span - 2 * pad) * side;
    const float middle = top + height / 2, half = 7 + 4 * big;
    return {x, middle - half, x + span, middle + half};
}

// ---- what is shown

D2D1_SIZE_F Island::RestSize(const Scene& scene) const {
    switch (scene.mode) {
    case Mode::Finding: return {58, 28};  // the wait is long, so it is as small as it gets
    case Mode::Playing: {
        const float words = std::max(Layout(scene.text, kTitle).width, Layout(scene.artist, kMeta).width);
        return {std::clamp(std::ceil(kTextAfterCover + words + 1 + kAfterText), 200.0f, 330.0f), kPlayingHigh};
    }
    case Mode::Message:
        return {std::min(std::ceil(kTextAfterBars + Layout(scene.text, kNote).width + 1 + kPad), kMaxWidth), kHigh};
    case Mode::Panel: return {kWide, Arrange(scene).height};
    case Mode::Input: break;
    }
    const float words = Layout(scene.text, kBody).width;
    const float hug = kTextAfterBars + words + 2 + (scene.cover ? kBesideCover : kPad);
    if (scene.placeholder) return {std::ceil(hug), kHigh};
    // It grows from the first letter on and ends up hugging the words.
    return {std::min(std::ceil(std::max(empty_width_ + 0.6f * words, hug + 10)), kMaxWidth), kTypingHigh};
}

void Island::Retarget(D2D1_SIZE_F size, float response, float damping, float trail) {
    width_.target = size.width;
    width_.response = response;
    height_.target = size.height;
    height_.response = response * trail;  // the height trails the width, so the shape feels liquid
    width_.damping = height_.damping = damping;
}

void Island::Set(const Scene& scene) {
    CreateFormats();
    if (rest_.width > 0 && SameButCaret(scene, scene_)) return MoveCaret(scene);
    const bool panel = scene.mode == Mode::Panel, was_panel = scene_.mode == Mode::Panel;
    const bool live = panel && was_panel && Shown();
    const bool typing = scene.mode == Mode::Input && scene_.mode == Mode::Input;
    const bool words = scene.mode != scene_.mode || (scene.mode != Mode::Input && !panel && scene.text != scene_.text);
    const bool cover = scene.mode == Mode::Playing && scene.cover && !scene_.cover;
    const Halo halo = live && scene_.ring && scene.ring && scene.focus != scene_.focus ? RingNow() : Halo{};

    if (panel != was_panel) {
        // Between the playing pill and the panel the same song's cover and words travel instead of crossfading.
        const Scene& pill = panel ? scene_ : scene;
        const Scene& open = panel ? scene : scene_;
        morph_ = Shown() && pill.mode == Mode::Playing && !open.text.empty() && pill.text == open.text;
        if (panel) {
            const D2D1_RECT_F bars = BarBox();
            pill_bars_ = {bars.left, bars.top - y_.value, bars.right, bars.bottom - y_.value};
            if (scene_.mode == Mode::Playing) pill_width_ = rest_.width;
        }
    } else if (words) {
        morph_ = false;
    }
    if (Shown() && (words || cover)) {
        previous_ = scene_;
        previous_rest_ = rest_;
        previous_scroll_ = typed_scroll_;
        fade_.value = fade_.velocity = 0;
        fade_.target = 1;
    }
    if (words) follow_ = false;

    if (panel && !tall_) {
        tall_ = true;
        if (dc_) CreateSurface();
    }
    if (panel) Rearrange(scene, live);
    const bool appended = panel && !rows_.empty() && live &&
        (rows_.back().travelling || (rows_.back().in == 0 && !scene.similar));
    scene_ = scene;
    if (appended) Reveal(rows_.size() - 1);

    const D2D1_SIZE_F rest = RestSize(scene_);
    if (scene_.mode == Mode::Input && scene_.placeholder) empty_width_ = rest.width;
    if (rest.width != rest_.width || rest.height != rest_.height) {
        rest_ = rest;
        follow_ = typing;
        if (Shown() && !held_) {
            if (panel || was_panel) Retarget(rest_, 0.36f, 0.86f, 1.1f);
            else Retarget(rest_, typing ? 0.18f : 0.32f, typing ? 1.0f : 0.8f);
        }
    }
    if (was_panel && !panel) {
        // Where the pill's bars will be, so they ride back with the words.
        if (scene.mode == Mode::Playing) pill_width_ = rest_.width;
        pill_bars_ = PillBars(rest_.width, rest_.height, 0, scene.mode == Mode::Playing ? 1.0f : 0.0f);
    }
    open_.target = panel ? 1.0f : 0.0f;
    if (!Shown()) open_.Jump();
    side_.target = panel || scene.mode == Mode::Playing ? 1.0f : scene.mode == Mode::Finding ? 0.5f : 0.0f;
    tint_.target = (panel || scene.mode == Mode::Playing) && scene.cover ? 1.0f : 0.0f;
    if ((panel || scene.mode == Mode::Playing) && scene.cover) accent_ = scene.cover->accent;
    ScrollToCaret();
    full_ = true;
    Aim();
    if (!live) {
        toggle_.Jump();
        line_.Jump();
    }

    // The ring glides from the old target to the new one.
    if (halo.radius > 0) {
        ring_from_ = halo;
        ring_.value = ring_.velocity = 0;
    } else if (!live || !scene.ring) {
        ring_.Jump();
    }
    if (!animate_ && Shown()) Finish();
}

// Carries the panel from what it showed to what it shows now. rows_ still match scene_.queue here.
void Island::Rearrange(const Scene& scene, bool live) {
    const Sections at = Arrange(scene);
    field_.target = at.field;
    list_.target = at.list;
    if (!live) {
        field_.Jump();
        list_.Jump();
        scroll_ = {0, 0, 0, scroll_.response};
        rows_.clear();
        ghosts_.clear();
        for (size_t i = 0; i < scene.queue.size(); ++i) {
            RowState row;
            row.id = scene.queue[i].id;
            row.y.value = row.y.target = i * kRow;
            rows_.push_back(row);
        }
        header_ = {0, scene.text, scene.artist, scene.cover};
        old_slot_ = {};
        swap_ = kSwap;
        slot_swap_ = kSlotSwap;
        cover_in_ = 1;
        toggle_.target = scene.playing ? 1.0f : 0.0f;
        return;
    }
    if (rows_.empty()) list_.Jump();

    if (!scene.text.empty()) {
        if (!scene_.text.empty() && header_.title != scene.text) {
            // Fade out what is showing; a change in mid fade keeps the strength it had.
            if (swap_ >= kSwap / 2) {
                old_header_ = header_;
                swap_ = kSwap / 2 * (1 - std::min(1.0f, (swap_ - kSwap / 2) / (kSwap / 2)));
            }
        } else if (header_.title == scene.text && !header_.cover && scene.cover) {
            cover_in_ = 0;
        }
        header_ = {0, scene.text, scene.artist, scene.cover};
    }

    // 0 nothing, 1 being looked up, 2 a match, 3 a status line.
    const auto kind = [](const Scene& s) { return !s.match.title.empty() ? (s.pending ? 1 : 2) : s.status.empty() ? 0 : 3; };
    const int was = kind(scene_), now = kind(scene);
    const bool added = was == 2 && std::any_of(scene.queue.begin(), scene.queue.end(),
                                               [&](const PanelRow& item) { return item.id == scene_.match.id; });
    if (now != was || (now == 2 && scene.match.id != scene_.match.id)) {
        old_slot_ = added ? Slot{} : Slot{scene_.match, scene_.match.title.empty() ? scene_.status : L"", scene_.pending};
        slot_swap_ = added ? kSlotSwap : was == 0 ? kSlotSwap / 2 : 0;
    } else if (now == 1 && scene.match.title != scene_.match.title && slot_swap_ >= kSlotSwap) {
        // The same lookup under new words: they cross over and the row stays. Still arriving, it just takes them.
        old_slot_ = {scene_.match, L"", true};
        slot_swap_ = 0;
    }

    std::vector<RowState> next;
    std::vector<bool> kept(rows_.size(), false);
    for (size_t i = 0; i < scene.queue.size(); ++i) {
        const PanelRow& item = scene.queue[i];
        size_t old = 0;
        while (old < rows_.size() && (kept[old] || rows_[old].id != item.id)) ++old;
        RowState row;
        if (old < rows_.size()) {
            kept[old] = true;
            row = rows_[old];
            if (!scene_.queue[old].cover && item.cover) row.art = 0;
        } else {
            row.id = item.id;
            row.y.value = i * kRow;
            row.in = 0;
            if (was == 2 && item.id == scene_.match.id) {
                // The song being added leaves the match's place and travels down to its row.
                row.y.value = SlotTop() - (list_.value + kLabel) + scroll_.value;
                row.in = row.glow = 1;
                row.travelling = true;
            }
        }
        row.y.target = i * kRow;
        next.push_back(row);
    }
    for (size_t i = 0; i < rows_.size(); ++i)
        if (!kept[i]) ghosts_.push_back({scene_.queue[i], rows_[i].y.value});
    rows_ = std::move(next);
    scroll_.target = std::clamp(scroll_.target, 0.0f, std::max(0.0f, rows_.size() * kRow - View()));
}

// The targets of the springs that answer the pointer, the focus and playback.
void Island::Aim() {
    const bool panel = scene_.mode == Mode::Panel;
    for (int i = 0; i < 3; ++i) {
        const Part part = static_cast<Part>(static_cast<int>(Part::Rewind) + i);
        const bool over = panel && pointed_.part == part && (part != Part::Rewind || scene_.ready);
        hover_[i].target = over ? 1.0f : 0.0f;
        press_[i].target = over && pressed_ ? 1.0f : 0.0f;
    }
    const bool seek = panel && scene_.ready && duration_ > 0;
    if (panel) {
        toggle_.target = scene_.playing ? 1.0f : 0.0f;
        line_.target = seek ? 1.0f : 0.0f;
    }
    knob_.target = seek && (pointed_.part == Part::Progress || (scene_.ring && scene_.focus.part == Part::Progress))
        ? 1.0f : 0.0f;
    match_.target = panel && pointed_.part == Part::Match && !scene_.pending ? 1.0f : 0.0f;
    swell_.target = (scene_.mode == Mode::Playing || scene_.mode == Mode::Message) && pointed_.part == Part::Track ? 1.0f : 0.0f;
    const auto row_of = [](Target target) { return target.part == Part::Row || target.part == Part::Remove; };
    for (size_t i = 0; i < rows_.size(); ++i) {
        const bool over = panel && row_of(pointed_) && pointed_.row == i;
        const bool focused = panel && scene_.ring && row_of(scene_.focus) && scene_.focus.row == i;
        rows_[i].lift.target = over && pressed_ && pointed_.part == Part::Row ? 1.6f : over || focused ? 1.0f : 0.0f;
        rows_[i].cross.target = (over || focused) && !scene_.similar ? 1.0f : 0.0f;
    }
}

void Island::MoveCaret(const Scene& scene) {
    if (scene.caret == scene_.caret && scene.cursor == scene_.cursor && scene.anchor == scene_.anchor) return;
    if (!dc_ || (scene.mode != Mode::Input && scene.mode != Mode::Panel)) {
        scene_ = scene;
        return;
    }
    const D2D1_RECT_F before = CaretRect(scene_, TypedLine(scene_, rest_), typed_scroll_);
    const float scroll = typed_scroll_;
    const bool selected = scene_.cursor != scene_.anchor || scene.cursor != scene.anchor;
    scene_ = scene;
    ScrollToCaret();
    const Line line = TypedLine(scene_, rest_);
    if (selected || scroll != typed_scroll_) {
        Mark({line.x - 4, line.baseline - 17, line.x + line.width + 2, line.baseline + 7});
    } else {
        Mark(Grow(before, 1));
        Mark(Grow(CaretRect(scene_, line, typed_scroll_), 1));
    }
}

// The words move only as far as it takes to keep the caret in view with 14 to spare.
void Island::ScrollToCaret() {
    const std::wstring& words = TypedWords(scene_);
    const float width = scene_.mode == Mode::Panel ? kWide - kFieldWords - kFieldEnd : TypedLine(scene_, rest_).width;
    const Words typed = Layout(words, kBody);
    if (words.empty() || typed.width + 2 <= width) {
        typed_scroll_ = 0;
        return;
    }
    const float caret = Offset(typed.layout, std::min(scene_.cursor, words.size()));
    typed_scroll_ = std::max(std::min(typed_scroll_, caret - 14), caret - width + 14);
    typed_scroll_ = std::clamp(typed_scroll_, 0.0f, typed.width + 14 - width);
}

void Island::SetProgress(float position, float duration) {
    const bool panel = scene_.mode == Mode::Panel;
    if (panel) {
        const D2D1_POINT_2F ends = LineEnds();
        const auto played = [&](float at, float of) {
            return of > 0 ? std::clamp(at / of, 0.0f, 1.0f) * (ends.y - ends.x) : 0.0f; };
        if (static_cast<int>(position) == static_cast<int>(position_) &&
            static_cast<int>(duration) == static_cast<int>(duration_) &&
            std::abs(played(position, duration) - played(position_, duration_)) * scale_ < 0.5f) return;
    }
    position_ = position;
    duration_ = duration;
    if (!panel) return;
    Mark(At({0, kLine - 16, Wide(), kLine + 16}));
    Aim();
}

void Island::Point(Target over, bool pressed) {
    if (over == pointed_ && pressed == pressed_) return;
    if (scene_.mode == Mode::Panel) {
        for (const Target target : {pointed_, over})
            if (const D2D1_RECT_F box = Spot(target); !Empty(box)) Mark(At(Grow(box, 6)));
    }
    pointed_ = over;
    pressed_ = pressed;
    Aim();
    if (!animate_ && Shown()) Finish();
}

void Island::ScrollTo(float offset) {
    scroll_.target = std::clamp(offset, 0.0f, std::max(0.0f, rows_.size() * kRow - View()));
    if (!animate_ && Shown()) Finish();
}

void Island::Scroll(float rows) { ScrollTo(scroll_.target + rows * kRow); }

// The row ends up clear of the fades.
void Island::Reveal(size_t row) {
    if (row >= rows_.size()) return;
    const float top = row * kRow;
    ScrollTo(std::max(std::min(scroll_.target, top - kListFade), top + kRow + kListFade - View()));
}

// ---- motion

void Island::Show() {
    if (Shown()) return;
    if (phase_ == Phase::Hidden) {
        y_ = {kAbove, 0, kTop};
        width_ = height_ = {kDrop, 0, kDrop};
        side_.Jump();
        tint_.Jump();
        open_.Jump();
        pointed_ = {};
        pressed_ = false;
        Aim();
        swell_.Jump();
        morph_ = false;
        ink_.value = 1;
        fade_.value = fade_.velocity = 0;
        fade_.target = 1;
        previous_rest_ = {};
        follow_ = false;
        tick_ = 0;
    }
    // It falls in, or falls back from wherever leaving had taken it.
    phase_ = Phase::Falling;
    y_.target = kTop;
    y_.response = 0.134f;
    y_.damping = 0.5f;
    ink_.target = 1;
    ink_.response = 0.12f;
    held_ = width_.value < kDrop + 6;
    if (!held_) Retarget(rest_, 0.32f, 0.8f);
    full_ = true;
    if (!animate_) Finish();
}

void Island::Hide() {
    if (!Shown()) return;
    full_ = true;
    if (!animate_) {
        phase_ = Phase::Hidden;
        return;
    }
    // It gathers into a drop and dips before it goes up.
    phase_ = Phase::Gathering;
    gathered_ = 0;
    held_ = false;
    y_.target = kTop + 3;
    y_.response = 0.12f;
    y_.damping = 1;
    ink_.response = 0.06f;
    ink_.target = 0;
}

// Every spring that changes nothing but its own box, with that box: what moves one repaints only that.
template <class Self, class Visit>
void Island::Locals(Self& self, Visit visit) {
    const float wide = self.Wide(), slot = self.SlotTop();
    for (int i = 0; i < 3; ++i) {
        const D2D1_RECT_F box = Around(wide / 2 + (i - 1) * kSpread, kButtons, 24);
        visit(self.hover_[i], box);
        visit(self.press_[i], box);
        if (i == 1) visit(self.toggle_, box);
    }
    const D2D1_RECT_F scrub{0, kLine - 16, wide, kLine + 16};  // the line, its knob, its ring and the times
    visit(self.knob_, scrub);
    visit(self.line_, scrub);
    visit(self.match_, D2D1_RECT_F{kInset - 1, slot - 1, wide - kInset + 1, slot + kRow + 1});
    for (size_t i = 0; i < self.rows_.size(); ++i) {
        const D2D1_RECT_F box = Grow(self.RowBox(self.RowTop(i)), 1);
        visit(self.rows_[i].lift, box);
        visit(self.rows_[i].cross, box);
    }
    D2D1_RECT_F glide{};
    if (self.ring_.value != self.ring_.target) {
        const D2D1_RECT_F a = self.ring_from_.box, b = self.HaloOf(self.scene_.focus).box;
        glide = Grow({std::min(a.left, b.left), std::min(a.top, b.top),
            std::max(a.right, b.right), std::max(a.bottom, b.bottom)}, 6);
    }
    visit(self.ring_, glide);
}

bool Island::Moving() const {
    if (phase_ != Phase::Resting || held_) return true;
    for (const Spring* spring : {&y_, &width_, &height_, &side_, &open_, &field_, &list_, &scroll_})
        if (spring->value != spring->target || spring->velocity != 0) return true;
    return std::any_of(rows_.begin(), rows_.end(), [](const RowState& row) { return row.y.value != row.y.target; });
}

bool Island::Still() const {
    if (Moving() || swap_ < kSwap || slot_swap_ < kSlotSwap || cover_in_ < 1 || !ghosts_.empty()) return false;
    for (const Spring* spring : {&tint_, &fade_, &ink_, &swell_})
        if (spring->value != spring->target || spring->velocity != 0) return false;
    bool still = std::all_of(rows_.begin(), rows_.end(),
                             [](const RowState& row) { return row.in == 1 && row.art == 1 && row.glow == 0; });
    Locals(*this, [&](const Spring& spring, D2D1_RECT_F) {
        still = still && spring.value == spring.target && spring.velocity == 0; });
    return still;
}

bool Island::Ambient() const { return Still() && !full_ && Empty(marked_); }

void Island::Finish() {
    if (!Still()) full_ = true;
    phase_ = Phase::Resting;
    held_ = false;
    y_.target = kTop;
    width_.target = rest_.width;
    height_.target = rest_.height;
    for (Spring* spring : {&y_, &width_, &height_, &side_, &tint_, &fade_, &ink_, &swell_, &open_, &field_, &list_, &scroll_})
        spring->Jump();
    Locals(*this, [](Spring& spring, D2D1_RECT_F) { spring.Jump(); });
    for (RowState& row : rows_) {
        row.y.Jump();
        row.in = row.art = 1;
        row.glow = 0;
        row.travelling = false;
    }
    ghosts_.clear();
    swap_ = kSwap;
    slot_swap_ = kSlotSwap;
    cover_in_ = 1;
    morph_ = false;
}

void Island::Tick() {
    // True while it moves; it ends exactly on its target.
    const auto run = [](Spring& spring, float tolerance) {
        if (spring.value == spring.target && spring.velocity == 0) return false;
        spring.Step(kTick);
        if (spring.Settled(tolerance)) spring.Jump();
        return true;
    };
    if (phase_ != Phase::Resting || y_.value != y_.target || y_.velocity != 0) full_ = true;
    switch (phase_) {
    case Phase::Hidden: return;
    case Phase::Falling:
        y_.velocity += kGravity * kTick;
        y_.value += y_.velocity * kTick;
        if (y_.value >= kTop) phase_ = Phase::Resting;  // the spring takes over with the speed of the fall
        break;
    case Phase::Resting: run(y_, 0.2f); break;
    case Phase::Gathering:
        y_.Step(kTick);
        gathered_ += kTick;
        // The content goes first, so the closing shape never cuts through it.
        if (gathered_ >= 0.04f && width_.target != kDrop) Retarget({kDrop, kDrop}, 0.15f, 1);
        if (gathered_ >= 0.13f) phase_ = Phase::Rising;
        break;
    case Phase::Rising:
        y_.velocity -= kGravity * kTick;
        y_.value += y_.velocity * kTick;
        if (Outline().rect.bottom <= 0) phase_ = Phase::Hidden;
        break;
    }
    // The bottom of the dip: it has landed, so now it spreads.
    if (held_ && phase_ == Phase::Resting && y_.velocity <= 0) {
        held_ = false;
        Retarget(rest_, 0.25f, 0.75f);
    }
    for (Spring* spring : {&width_, &height_})
        if (run(*spring, 0.4f)) full_ = true;
    for (Spring* spring : {&side_, &tint_, &ink_, &swell_, &open_})
        if (run(*spring, 0.004f)) full_ = true;
    for (Spring* spring : {&field_, &list_, &scroll_})
        if (run(*spring, 0.2f)) full_ = true;
    if (!held_ && run(fade_, 0.004f)) full_ = true;  // new words wait for the shape to open
    if (open_.value == open_.target) morph_ = false;
    for (size_t i = 0; i < rows_.size(); ++i) {
        RowState& row = rows_[i];
        if (run(row.y, 0.2f)) full_ = true;
        else row.travelling = false;
        if (row.in == 1 && row.art == 1 && row.glow == 0) continue;
        row.in = std::min(1.0f, row.in + kTick / kFadeIn);
        row.art = std::min(1.0f, row.art + kTick / kFadeIn);
        row.glow = std::max(0.0f, row.glow - kTick / kGlow);
        Mark(At(Grow(RowBox(RowTop(i)), 1)));
    }
    if (!ghosts_.empty()) {
        for (Ghost& ghost : ghosts_) ghost.age += kTick;
        ghosts_.erase(std::remove_if(ghosts_.begin(), ghosts_.end(),
                [](const Ghost& g) { return g.age >= kGhostFade; }), ghosts_.end());
        full_ = true;
    }
    Locals(*this, [&](Spring& spring, D2D1_RECT_F box) {
        if (run(spring, 0.004f)) Mark(At(box));
    });
    if (swap_ < kSwap || cover_in_ < 1) {
        swap_ = std::min(kSwap, swap_ + kTick);
        cover_in_ = std::min(1.0f, cover_in_ + kTick / kFadeIn);
        Mark(At({0, 0, Wide(), kHeader + 6}));
    }
    if (slot_swap_ < kSlotSwap) {
        slot_swap_ += kTick;
        Mark(At({kInset - 1, SlotTop() - 1, Wide() - kInset + 1, SlotTop() + kRow + 7}));
    }
}

// Long along its path while it moves fast, and flat where it lands.
float Island::Stretch() const {
    const float speed = Ramp(std::abs(y_.velocity), 0, kFullStretchSpeed), landed = Ramp(y_.value, kTop, kTop + 4);
    return 1 + 0.25f * speed * (1 - landed) - 0.12f * landed;
}

float Island::BarTarget(int bar, float level) const {
    if (scene_.bars == Bars::Level) {
        constexpr float weight[5] = {0.6f, 0.85f, 1.0f, 0.8f, 0.65f};
        const float loud = std::sqrt(std::min(level * 1.5f, 1.0f));
        const float wobble = 0.72f + 0.28f * std::sin(time_ * (9.0f + 1.7f * bar) + 2.1f * bar);  // so they never move as a block
        return loud * weight[bar] * wobble;
    }
    return scene_.bars == Bars::Sweep ? 0.5f * Sweep(time_, bar) : 0;
}

void Island::Snap(float level) {
    Finish();
    time_ = 0.4f;
    for (int i = 0; i < 5; ++i) bar_[i] = BarTarget(i, level);
    full_ = true;
}

bool Island::Step(float seconds, float level) {
    if (phase_ == Phase::Hidden) return false;
    time_ += seconds;
    if (!animate_) {
        Finish();
    } else {
        for (tick_ += seconds; tick_ >= kTick; tick_ -= kTick) Tick();
    }
    bool moving = false;
    for (int i = 0; i < 5; ++i) {
        const float target = BarTarget(i, level);
        const float rate = target > bar_[i] ? 40.0f : 7.0f;  // fast attack, slow release
        float next = bar_[i] + (target - bar_[i]) * (1 - std::exp(-seconds * rate));
        if (std::abs(next - target) < 0.004f) next = target;
        else moving = true;
        if (next != bar_[i]) bars_moved_ = true;
        bar_[i] = next;
    }
    const bool searching = Shown() && scene_.mode == Mode::Panel && scene_.pending;
    if (searching) bars_moved_ = true;  // the small bars in the match's place sweep
    if (phase_ == Phase::Hidden) return false;
    return moving || searching || !Still() || (Shown() && scene_.bars != Bars::Rest);
}

// ---- where things are

D2D1_ROUNDED_RECT Island::Outline() const {
    // Stretching keeps the area, and the middle stays where the unstretched shape would have it.
    const float stretch = Stretch();
    const float width = std::min(width_.value / stretch, kSurfaceWidth - 2 * kShadowReach) + 6 * swell_.value;
    const float height = height_.value * stretch + 2 * swell_.value;
    const float middle = y_.value + height_.value / 2;
    const float corner = Lerp(kPillCorner, kPanelCorner, std::clamp(open_.value, 0.0f, 1.0f));
    const float radius = std::min({width / 2, height / 2, corner});
    return D2D1::RoundedRect(D2D1::RectF(kCentre - width / 2, middle - height / 2, kCentre + width / 2, middle + height / 2),
        radius, radius);
}

bool Island::Inside(POINT point) const {
    if (phase_ == Phase::Hidden || !dc_) return false;
    return Holds(Outline(), (point.x + 0.5f) / scale_, (point.y + 0.5f) / scale_);
}

float Island::Wide() const {
    const D2D1_RECT_F shape = Outline().rect;
    return shape.right - shape.left;
}

float Island::View() const { return std::min(rows_.size() * kRow, kList); }

float Island::RowTop(size_t row) const { return list_.value + kLabel + rows_[row].y.value - scroll_.value; }

D2D1_RECT_F Island::RowBox(float top) const { return {kInset, top, Wide() - kInset, top + kRow}; }

D2D1_POINT_2F Island::LineEnds() const {
    // 13 clear of the widest either time gets for this song, so the ends never move while it plays.
    const std::wstring all = Clock(static_cast<int>(duration_));
    const float wide = Wide(), drawn = line_.value;
    return {Lerp(kMargin, kMargin + Layout(all, kTime).width + 13, drawn),
            Lerp(wide - kMargin, wide - kMargin - Layout(L"-" + all, kTime).width - 13, drawn)};
}

D2D1_RECT_F Island::At(D2D1_RECT_F box) const {
    if (Empty(box)) return box;
    const float left = Outline().rect.left;
    return {box.left + left, box.top + y_.value, box.right + left, box.bottom + y_.value};
}

RECT Island::Cells(D2D1_RECT_F box) const {
    RECT out{static_cast<LONG>(std::floor(box.left * scale_)), static_cast<LONG>(std::floor(box.top * scale_)),
             static_cast<LONG>(std::ceil(box.right * scale_)), static_cast<LONG>(std::ceil(box.bottom * scale_))};
    const RECT surface{0, 0, size_.cx, size_.cy};
    if (Empty(box) || !IntersectRect(&out, &out, &surface)) out = {};
    return out;
}

D2D1_RECT_F Island::Spot(Target target) const {
    if (scene_.mode != Mode::Panel) return {};
    const bool header = !scene_.text.empty();
    const float wide = Wide(), field = field_.value, slot = SlotTop();
    switch (target.part) {
    case Part::Track: return header ? D2D1_RECT_F{0, 0, wide, kHeader} : D2D1_RECT_F{};
    case Part::Progress: {
        if (!header || !scene_.ready || duration_ <= 0) return {};
        const D2D1_POINT_2F ends = LineEnds();
        return {ends.x - 6, kLine - 14, ends.y + 6, kLine + 14};
    }
    case Part::Rewind:
    case Part::Toggle:
    case Part::Next:
        if (!header) return {};
        return Around(wide / 2 + (static_cast<int>(target.part) - static_cast<int>(Part::Toggle)) * kSpread, kButtons, 22);
    case Part::Field: return {kMargin, field, wide - kMargin, field + kFieldHigh};
    case Part::Match:
        if (scene_.match.title.empty() || scene_.pending) return {};
        return {kInset, slot, wide - kInset, slot + kRow};
    case Part::Row:
    case Part::Remove: {
        if (target.row >= rows_.size() || (target.part == Part::Remove && scene_.similar)) return {};
        const float y = RowTop(target.row), top = list_.value + kLabel;
        D2D1_RECT_F box = target.part == Part::Row ? RowBox(y) : Around(wide - kTool, y + kRow / 2, 16);
        box.top = std::max(box.top, top);
        box.bottom = std::min(box.bottom, top + View());
        const bool cut = target.part == Part::Remove && box.bottom - box.top < 28;
        return Empty(box) || cut ? D2D1_RECT_F{} : box;
    }
    case Part::None: break;
    }
    return {};
}

Target Island::Hit(POINT point) const {
    if (!Shown() || !Inside(point)) return {};
    if (scene_.mode != Mode::Panel) return {Part::Track};
    if (width_.value < kWide - 14) return {};
    const float x = (point.x + 0.5f) / scale_ - Outline().rect.left, y = (point.y + 0.5f) / scale_ - y_.value;
    for (size_t i = 0; i < rows_.size(); ++i)
        for (const Part part : {Part::Remove, Part::Row})
            if (Contains(Spot({part, i}), x, y)) return {part, i};
    for (const Part part : {Part::Rewind, Part::Toggle, Part::Next, Part::Progress, Part::Field, Part::Match, Part::Track})
        if (Contains(Spot({part}), x, y)) return {part};
    return {};
}

RECT Island::Box(Target target) const {
    if (!Shown() || !dc_) return {};
    const D2D1_RECT_F shape = Outline().rect;
    if (scene_.mode != Mode::Panel) return target.part == Part::Track ? Cells(shape) : RECT{};
    if (width_.value < kWide - 14) return {};
    const D2D1_RECT_F box = At(Spot(target));
    if (Empty(box)) return {};
    return Cells({std::max(box.left, shape.left), std::max(box.top, shape.top), std::min(box.right, shape.right),
                  std::min(box.bottom, shape.bottom)});
}

float Island::ProgressAt(LONG x) const {
    if (!dc_) return 0;
    const D2D1_POINT_2F ends = LineEnds();
    return std::clamp(((x + 0.5f) / scale_ - Outline().rect.left - ends.x) / (ends.y - ends.x), 0.0f, 1.0f);
}

Island::Line Island::TypedLine(const Scene& scene, D2D1_SIZE_F rest) const {
    if (scene.mode == Mode::Panel)
        return {Outline().rect.left + kFieldWords, Wide() - kFieldWords - kFieldEnd, y_.value + field_.value + 22};
    const float shown = follow_ && &scene == &scene_ ? width_.value : rest.width;
    return {kCentre - shown / 2 + kTextAfterBars, rest.width - kTextAfterBars - (scene.cover ? kBesideCover : kPad),
            y_.value + kPillBaseline};
}

float Island::CaretX(const Scene& scene, Line line, float scroll) const {
    const std::wstring& words = TypedWords(scene);
    if (words.empty()) return line.x;
    return line.x - scroll + Offset(Layout(words, kBody).layout, std::min(scene.cursor, words.size()));
}

// On whole pixels, about 1.25 wide and 17 high. Between two letters it is centred on the join; at either end it stands clear of
// the letter, and 1.5 clear of the placeholder, whose first letter would otherwise touch it.
D2D1_RECT_F Island::CaretRect(const Scene& scene, Line line, float scroll) const {
    const float width = std::max(1.0f, std::ceil(1.25f * scale_ - 0.5f)) / scale_;  // the nearest pixel, halves down
    const std::wstring& words = TypedWords(scene);
    const float back = words.empty() ? width + 1.5f : scene.cursor == 0 ? width : scene.cursor >= words.size() ? 0 : width / 2;
    const float at = (CaretX(scene, line, scroll) - back) * scale_;
    const float x = (words.empty() ? std::floor(at) : std::round(at)) / scale_;
    return {x, line.baseline - 13.5f, x + width, line.baseline + 3.5f};
}

size_t Island::CharAt(LONG x) const {
    const std::wstring& words = TypedWords(scene_);
    if (words.empty() || !dc_) return 0;
    const Words typed = Layout(words, kBody);
    BOOL trailing = FALSE, inside = FALSE;
    DWRITE_HIT_TEST_METRICS hit{};
    typed.layout->HitTestPoint((x + 0.5f) / scale_ - TypedLine(scene_, rest_).x + typed_scroll_, typed.base / 2, &trailing,
                               &inside, &hit);
    return std::min<size_t>(hit.textPosition + (trailing ? hit.length : 0), words.size());
}

RECT Island::CaretBox() const {
    if (!Shown() || !dc_ || (scene_.mode != Mode::Input && scene_.mode != Mode::Panel)) return {};
    return Cells(CaretRect(scene_, TypedLine(scene_, rest_), typed_scroll_));
}

// The shape a ring goes round.
Island::Halo Island::HaloOf(Target target) const {
    const D2D1_RECT_F box = Spot(target);
    if (Empty(box)) return {};
    const float x = (box.left + box.right) / 2, y = (box.top + box.bottom) / 2;
    switch (target.part) {
    case Part::Rewind:
    case Part::Toggle:
    case Part::Next: return {Around(x, y, 21), 21, 21};
    case Part::Remove: return {Around(Wide() - kTool, RowTop(target.row) + kRow / 2, 13), 13, 13};
    case Part::Progress: return {{box.left, kLine - 6, box.right, kLine + 6}, 6, 6};  // 3 short of the times
    case Part::Field: return {box, kFieldHigh / 2, kFieldHigh / 2};
    case Part::Track: return {{11, 11, Wide() - 11, 65}, 14, 14};
    default: break;
    }
    const bool lowest = box.bottom >= Arrange(scene_).height - kInset - 0.5f;
    return {box, kCard, lowest ? kBottomCard : kCard};
}

Island::Halo Island::RingNow() const {
    const Halo to = HaloOf(scene_.focus);
    const float at = ring_.value;
    if (at == 1 || to.radius == 0) return to;
    return {{Lerp(ring_from_.box.left, to.box.left, at), Lerp(ring_from_.box.top, to.box.top, at),
             Lerp(ring_from_.box.right, to.box.right, at), Lerp(ring_from_.box.bottom, to.box.bottom, at)},
            Lerp(ring_from_.radius, to.radius, at), Lerp(ring_from_.bottom, to.bottom, at)};
}

D2D1_RECT_F Island::BarBox() const {
    if (open_.value == 0 && open_.target == 0) return PillBars(width_.value, height_.value, y_.value, side_.value);
    // In the panel they end the header's line; on the way they ride with the words.
    const float at = std::clamp(open_.value, 0.0f, 1.0f), y = y_.value, end = Outline().rect.right - kEnd;
    return {Lerp(pill_bars_.left, end - kBigBars, at), y + Lerp(pill_bars_.top, 27, at), Lerp(pill_bars_.right, end, at),
            y + Lerp(pill_bars_.bottom, 49, at)};
}

float Island::BarAlpha() const {
    const float alpha = std::clamp(ink_.value, 0.0f, 1.0f) * Ramp(width_.value, kDrop, kDrop + 20);  // none in the drop
    // With nothing loaded the panel has no header for them.
    return alpha * Lerp(1, Ramp(field_.value, 90, 150), std::clamp(open_.value, 0.0f, 1.0f));
}

void Island::Mark(D2D1_RECT_F box) {
    if (Empty(box)) return;
    if (Empty(marked_)) marked_ = box;
    else
        marked_ = {std::min(marked_.left, box.left), std::min(marked_.top, box.top), std::max(marked_.right, box.right),
                   std::max(marked_.bottom, box.bottom)};
}

}  // namespace notch
