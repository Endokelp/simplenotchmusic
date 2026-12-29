// Paints what view.cpp has laid out, straight into the window's bitmap. Direct2D draws what is on the shape; the fill under
// it, and the shadow, the edge and the rim of light around it, are worked out here.
#include "notch.h"

#include <wincodec.h>

#include <algorithm>
#include <array>
#include <cstring>

namespace notch {
namespace {

constexpr float kShadowSigma = 7, kShadowDrop = 6;
constexpr float kSecondary = 0.62f, kHint = 0.48f;  // the type scale has these two opacities and full

D2D1_COLOR_F Colour(uint32_t rgb, float alpha = 1) { return D2D1::ColorF(rgb, alpha); }

// The columns [first, second) of the pixel row at y that lie within grow of the shape, kept inside [left, right).
std::pair<LONG, LONG> Span(const D2D1_ROUNDED_RECT& shape, float y, float grow, float scale, LONG left, LONG right) {
    const float radius = shape.radiusX, edge = radius + grow;
    const float middle = (shape.rect.top + shape.rect.bottom) / 2,
        half_height = (shape.rect.bottom - shape.rect.top) / 2 - radius;
    const float ey = std::max(std::abs(y - middle) - half_height, 0.0f);
    if (ey >= edge) return {right, right};
    const float centre = (shape.rect.left + shape.rect.right) / 2 * scale;
    const float inner = ((shape.rect.right - shape.rect.left) / 2 - radius + std::sqrt(edge * edge - ey * ey)) * scale;
    const LONG from = std::clamp(static_cast<LONG>(std::ceil(centre - inner)), left, right);
    return {from, std::clamp(static_cast<LONG>(centre + inner), from, right)};
}

template <class Draw>
winrt::com_ptr<ID2D1PathGeometry> Path(ID2D1Factory* factory, Draw draw) {
    winrt::com_ptr<ID2D1PathGeometry> path;
    winrt::com_ptr<ID2D1GeometrySink> sink;
    winrt::check_hresult(factory->CreatePathGeometry(path.put()));
    winrt::check_hresult(path->Open(sink.put()));
    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
    draw(sink.get());
    winrt::check_hresult(sink->Close());
    return path;
}

void Polygon(ID2D1GeometrySink* sink, const D2D1_POINT_2F* points, UINT32 count) {
    sink->BeginFigure(points[0], D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLines(points + 1, count - 1);
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
}

// Two shapes as one, so it can be filled once at any opacity.
winrt::com_ptr<ID2D1PathGeometry> Union(ID2D1Factory* factory, ID2D1Geometry* a, ID2D1Geometry* b) {
    return Path(factory, [&](ID2D1GeometrySink* sink) {
        winrt::check_hresult(a->CombineWithGeometry(b, D2D1_COMBINE_MODE_UNION, nullptr, 0.02f, sink));
    });
}

// Grown by half the width, with corners of that radius: the shape joined with its own outline.
winrt::com_ptr<ID2D1PathGeometry> Soften(ID2D1Factory* factory, ID2D1Geometry* shape, float width, ID2D1StrokeStyle* round) {
    const auto edge = Path(factory, [&](ID2D1GeometrySink* sink) {
        winrt::check_hresult(shape->Widen(width, round, nullptr, 0.02f, sink));
    });
    return Union(factory, shape, edge.get());
}

// A rectangle whose bottom corners differ from its top ones.
winrt::com_ptr<ID2D1PathGeometry> TwoRadii(ID2D1Factory* factory, D2D1_RECT_F box, float top, float bottom) {
    return Path(factory, [&](ID2D1GeometrySink* sink) {
        const auto corner = [&](float x, float y, float radius) {
            sink->AddArc(D2D1::ArcSegment({x, y}, {radius, radius}, 0, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        };
        sink->BeginFigure({box.left + top, box.top}, D2D1_FIGURE_BEGIN_FILLED);
        sink->AddLine({box.right - top, box.top});
        corner(box.right, box.top + top, top);
        sink->AddLine({box.right, box.bottom - bottom});
        corner(box.right - bottom, box.bottom, bottom);
        sink->AddLine({box.left + bottom, box.bottom});
        corner(box.left, box.bottom - bottom, bottom);
        sink->AddLine({box.left, box.top + top});
        corner(box.left + top, box.top, top);
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    });
}

// The window's bitmap as Direct2D asks for one, so it draws straight into it: no second surface to hold or to copy.
struct PixelLock : winrt::implements<PixelLock, IWICBitmapLock> {
    BYTE* data;
    UINT width, height, stride;
    PixelLock(BYTE* data, UINT width, UINT height, UINT stride) : data(data), width(width), height(height), stride(stride) {}
    HRESULT __stdcall GetSize(UINT* w, UINT* h) noexcept override { *w = width; *h = height; return S_OK; }
    HRESULT __stdcall GetStride(UINT* out) noexcept override { *out = stride; return S_OK; }
    HRESULT __stdcall GetDataPointer(UINT* bytes, BYTE** out) noexcept override {
        *bytes = stride * (height - 1) + width * 4;
        *out = data;
        return S_OK;
    }
    HRESULT __stdcall GetPixelFormat(WICPixelFormatGUID* format) noexcept override {
        *format = GUID_WICPixelFormat32bppPBGRA;
        return S_OK;
    }
};

struct DibBitmap : winrt::implements<DibBitmap, IWICBitmap, IWICBitmapSource> {
    BYTE* bits;
    UINT width, height;
    DibBitmap(void* bits, UINT width, UINT height) : bits(static_cast<BYTE*>(bits)), width(width), height(height) {}
    BYTE* At(const WICRect& part) const { return bits + (static_cast<size_t>(part.Y) * width + part.X) * 4; }
    WICRect Part(const WICRect* part) const {
        return part ? *part : WICRect{0, 0, static_cast<INT>(width), static_cast<INT>(height)};
    }
    HRESULT __stdcall GetSize(UINT* w, UINT* h) noexcept override { *w = width; *h = height; return S_OK; }
    HRESULT __stdcall GetPixelFormat(WICPixelFormatGUID* format) noexcept override {
        *format = GUID_WICPixelFormat32bppPBGRA;
        return S_OK;
    }
    HRESULT __stdcall GetResolution(double* x, double* y) noexcept override { *x = *y = 96; return S_OK; }
    HRESULT __stdcall SetResolution(double, double) noexcept override { return S_OK; }
    HRESULT __stdcall CopyPalette(IWICPalette*) noexcept override { return E_NOTIMPL; }
    HRESULT __stdcall SetPalette(IWICPalette*) noexcept override { return E_NOTIMPL; }
    HRESULT __stdcall CopyPixels(const WICRect* wanted, UINT stride, UINT, BYTE* out) noexcept override {
        const WICRect part = Part(wanted);
        for (int row = 0; row < part.Height; ++row)
            std::memcpy(out + static_cast<size_t>(row) * stride, At(part) + static_cast<size_t>(row) * width * 4, part.Width * 4);
        return S_OK;
    }
    HRESULT __stdcall Lock(const WICRect* wanted, DWORD, IWICBitmapLock** out) noexcept override {
        const WICRect part = Part(wanted);
        *out = winrt::make<PixelLock>(At(part), part.Width, part.Height, width * 4).detach();
        return S_OK;
    }
};

}  // namespace

// ---- resources

void Island::CreateFormats() {
    if (round_) return;
    winrt::check_hresult(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_.put()));
    winrt::check_hresult(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown**>(dwrite_.put())));

    winrt::com_ptr<IDWriteFontCollection> fonts;
    winrt::check_hresult(dwrite_->GetSystemFontCollection(fonts.put()));
    UINT32 index = 0;
    BOOL found = FALSE;
    fonts->FindFamilyName(L"Segoe UI Variable Text", &index, &found);
    const wchar_t* family = found ? L"Segoe UI Variable Text" : L"Segoe UI";

    const auto create = [&](Style style, DWRITE_FONT_WEIGHT weight, float size) {
        winrt::check_hresult(dwrite_->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
                                                       size, L"en-us", formats_[style].put()));
        formats_[style]->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    };
    create(kTitle, DWRITE_FONT_WEIGHT_SEMI_BOLD, 14);
    create(kBody, DWRITE_FONT_WEIGHT_NORMAL, 14);
    create(kNote, DWRITE_FONT_WEIGHT_NORMAL, 13);
    create(kMeta, DWRITE_FONT_WEIGHT_NORMAL, 12);
    create(kTime, DWRITE_FONT_WEIGHT_NORMAL, 12);
    create(kSmallTitle, DWRITE_FONT_WEIGHT_SEMI_BOLD, 12);
    create(kTen, DWRITE_FONT_WEIGHT_BOLD, 8.5f);
    winrt::check_hresult(dwrite_->CreateTypography(tabular_.put()));
    winrt::check_hresult(tabular_->AddFontFeature({DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1}));

    ID2D1Factory* const factory = d2d_.get();
    winrt::check_hresult(factory->CreateStrokeStyle(
        D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
        nullptr, 0, round_.put()));

    // Icons are drawn around the centre of their button. Their corners are 1.75, to sit among the rounds: a core, grown by that.
    const auto triangle = Path(factory, [](ID2D1GeometrySink* sink) {
        const D2D1_POINT_2F points[] = {{-6.5f, -5.5f}, {2, 0}, {-6.5f, 5.5f}};
        Polygon(sink, points, 3);
    });
    const auto bar = TwoRadii(factory, {5, -7.25f, 8.25f, 7.25f}, 1.625f, 1.625f);
    next_ = Union(factory, Soften(factory, triangle.get(), 3.5f, round_.get()).get(), bar.get());

    // An arrow running backwards round a circle of 7.5, open at the upper left. Heavy enough to stand beside the solid icons.
    const auto arc = Path(factory, [](ID2D1GeometrySink* sink) {
        sink->BeginFigure({0, -6.75f}, D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddArc(D2D1::ArcSegment({-5.303f, -4.553f}, {7.5f, 7.5f}, 0, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_LARGE));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
    });
    const auto head = Path(factory, [](ID2D1GeometrySink* sink) {
        const D2D1_POINT_2F points[] = {{-3.8f, -6.75f}, {0.6f, -9.5f}, {0.6f, -4.0f}};
        Polygon(sink, points, 3);
    });
    const auto line = Path(factory, [&](ID2D1GeometrySink* sink) {
        winrt::check_hresult(arc->Widen(2.25f, round_.get(), nullptr, 0.02f, sink));
    });
    rewind_ = Union(factory, line.get(), Soften(factory, head.get(), 1, round_.get()).get());
}

// Layouts are kept: most are asked for again on the next frame, and the caret asks on every one.
Island::Words Island::Layout(const std::wstring& text, Style style) const {
    for (Words& words : words_) {
        if (words.style != style || words.text != text) continue;
        words.used = true;
        return words;
    }
    Words words{text, style};
    const auto length = static_cast<UINT32>(text.size());
    winrt::check_hresult(dwrite_->CreateTextLayout(text.c_str(), length, formats_[style].get(), 10000, 100, words.layout.put()));
    if (style == kTime) words.layout->SetTypography(tabular_.get(), {0, length});
    DWRITE_TEXT_METRICS metrics{};
    words.layout->GetMetrics(&metrics);
    DWRITE_LINE_METRICS line{};
    UINT32 lines = 0;
    words.layout->GetLineMetrics(&line, 1, &lines);
    words.width = metrics.widthIncludingTrailingWhitespace;
    words.base = line.baseline;
    if (words_.size() > 64) words_.clear();  // times change every second and pile up between full repaints
    words_.push_back(words);
    return words;
}

void Island::SetScale(float scale) {
    CreateFormats();
    if (dc_ && scale == scale_) return;
    scale_ = scale;
    CreateSurface();
}

void Island::CreateSurface() {
    const bool tall = tall_ || scene_.mode == Mode::Panel;
    Release();
    tall_ = tall;
    size_ = {static_cast<LONG>(std::ceil(kSurfaceWidth * scale_)),
             static_cast<LONG>(std::ceil((tall ? kTallest : kPillSurface) * scale_))};

    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), size_.cx, -size_.cy, 1, 32, BI_RGB};
    void* bits = nullptr;
    dc_ = CreateCompatibleDC(nullptr);
    bitmap_ = CreateDIBSection(dc_, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    winrt::check_pointer(bitmap_);
    old_bitmap_ = SelectObject(dc_, bitmap_);
    pixels_ = static_cast<uint32_t*>(bits);

    // Software only: a D3D device costs more memory than the whole app. A DC render target keeps a surface of its own behind
    // its back, at several times the cost of the frame; a WIC target can be given ours.
    const auto properties = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96 * scale_, 96 * scale_);
    const auto wrapped = winrt::make<DibBitmap>(bits, size_.cx, size_.cy);
    winrt::check_hresult(d2d_->CreateWicBitmapRenderTarget(wrapped.get(), properties, target_.put()));
    winrt::check_hresult(target_->CreateSolidColorBrush(Colour(0xFFFFFF), brush_.put()));
    target_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);  // ClearType needs an opaque surface
    painted_ = {0, 0, size_.cx, size_.cy};  // the window has nothing yet
    full_ = true;
}

void Island::Release() {
    art_.clear();
    veil_ = nullptr;
    brush_ = nullptr;
    target_ = nullptr;
    if (dc_) {
        SelectObject(dc_, old_bitmap_);
        DeleteObject(bitmap_);
        DeleteDC(dc_);
    }
    dc_ = nullptr;
    pixels_ = nullptr;
    tall_ = false;
}

void Island::SetPalette(const Palette& palette) {
    palette_ = palette;
    art_.clear();  // their edge is drawn in the ink
    veil_ = nullptr;
    full_ = true;
}

// ---- the shape

// The fill, everywhere the rim does not reach. Direct2D draws over it.
void Island::Ground(const D2D1_ROUNDED_RECT& shape, const RECT& area) {
    const float rim = palette_.plain ? 1.5f : 1.0f;
    for (LONG row = area.top; row < area.bottom; ++row) {
        const auto [from, to] = Span(shape, (row + 0.5f) / scale_, -rim - 0.5f / scale_, scale_, area.left, area.right);
        std::fill_n(pixels_ + static_cast<size_t>(row) * size_.cx + from, to - from, 0xFF000000u | palette_.fill);
    }
}

// Everything the fill is not: the shadow, the shape's antialiased edge and the rim of light just inside it, stronger at the
// top. It is written after Direct2D, so nothing drawn there stays past a rounded corner, and a partial repaint comes out as a
// full one does. The shadow is a blurred rounded rectangle worked out from its distance field, since blur effects need a D3D
// device.
void Island::Edge(const D2D1_ROUNDED_RECT& shape, const RECT& area) {
    static const auto falloff = [] {
        std::array<uint32_t, 512> table{};
        for (int i = 0; i < 511; ++i) {
            const float distance = i * (2 * kShadowReach / 511) - kShadowReach;
            table[i] = static_cast<uint32_t>(0.4f * 0.5f * std::erfc(distance / (kShadowSigma * 1.4142f)) * 255 + 0.5f);
        }
        return table;
    }();
    const bool hidden = phase_ == Phase::Hidden;
    const float radius = shape.radiusX, rim = palette_.plain ? 1.5f : 1.0f;
    const float half_width = (shape.rect.right - shape.rect.left) / 2 - radius;
    const float half_height = (shape.rect.bottom - shape.rect.top) / 2 - radius;
    const float middle = (shape.rect.top + shape.rect.bottom) / 2;
    // How far a column's centre is past the straight part of the top and bottom.
    const auto beyond = [&](LONG column) { return std::max(std::abs((column + 0.5f) / scale_ - kCentre) - half_width, 0.0f); };

    const uint32_t* last = nullptr;
    float last_dy = 0;
    LONG last_from = 0, last_to = 0;
    for (LONG row = area.top; row < area.bottom; ++row) {
        uint32_t* const line = pixels_ + static_cast<size_t>(row) * size_.cx;
        if (hidden) {
            std::fill(line + area.left, line + area.right, 0u);
            continue;
        }
        const float y = (row + 0.5f) / scale_;
        const float dy = std::max(std::abs(y - middle - kShadowDrop) - half_height, 0.0f);
        const auto shadow = [&](float dx) {
            const float distance = std::sqrt(dx * dx + dy * dy) - radius;
            return falloff[static_cast<int>(std::clamp((distance + kShadowReach) * (511 / (2 * kShadowReach)), 0.0f, 511.0f))];
        };
        // Outside the shape only the shadow shows: one value between the corners, and whole rows alike down the sides.
        const auto [from, to] = Span(shape, y, 0.5f / scale_, scale_, area.left, area.right);
        if (last && dy == last_dy && from == last_from && to == last_to) {
            std::memcpy(line + area.left, last + area.left, (from - area.left) * sizeof *line);
            std::memcpy(line + to, last + to, (area.right - to) * sizeof *line);
        } else {
            const uint32_t flat_value = shadow(0) << 24;
            const auto shade = [&](LONG begin, LONG end) {
                const auto edge = [&](float x) {
                    return std::clamp(static_cast<LONG>(std::ceil(x * scale_ - 0.5f)), begin, end); };
                const LONG flat = edge(kCentre - half_width), past = std::max(flat, edge(kCentre + half_width));
                for (LONG column = begin; column < flat; ++column) line[column] = shadow(beyond(column)) << 24;
                std::fill(line + flat, line + past, flat_value);
                for (LONG column = past; column < end; ++column) line[column] = shadow(beyond(column)) << 24;
            };
            shade(area.left, from);
            shade(to, area.right);
        }
        last = line;
        last_dy = dy;
        last_from = from;
        last_to = to;

        // The edge and the rim: what Ground left out of the shape.
        const auto [in, out] = Span(shape, y, -rim - 0.5f / scale_, scale_, area.left, area.right);
        const LONG left = std::clamp(in, from, to), right = std::clamp(out, left, to);
        const float qy = std::max(std::abs(y - middle) - half_height, 0.0f);
        const float light = palette_.plain ? 1 : Lerp(0.22f, 0.08f, Ramp(y, shape.rect.top, shape.rect.bottom));
        for (LONG column = from; column < to; ++column) {
            if (column == left && right > left) column = right;
            if (column >= to) break;
            const float dx = beyond(column), distance = std::sqrt(dx * dx + qy * qy) - radius;
            const float whole = std::clamp(0.5f - distance * scale_, 0.0f, 1.0f);
            const float band = whole - std::clamp(0.5f - (distance + rim) * scale_, 0.0f, 1.0f);
            uint32_t pixel = static_cast<uint32_t>(whole * 255 + shadow(dx) * (1 - whole) + 0.5f) << 24;
            for (const int shift : {0, 8, 16}) {
                const float fill = static_cast<float>((palette_.fill >> shift) & 255);
                const float ink = static_cast<float>((palette_.ink >> shift) & 255);
                pixel |= static_cast<uint32_t>(fill * whole + (ink - fill) * light * band + 0.5f) << shift;
            }
            line[column] = pixel;
        }
    }
}

// ---- what is on it

bool Island::Seen(D2D1_RECT_F box) const {
    return box.left < clip_.right && clip_.left < box.right && box.top < clip_.bottom && clip_.top < box.bottom;
}

D2D1_COLOR_F Island::Ink(float alpha) const { return Colour(palette_.ink, alpha); }

winrt::com_ptr<ID2D1LinearGradientBrush> Island::Gradient(std::initializer_list<D2D1_GRADIENT_STOP> stops, D2D1_POINT_2F from,
                                                          D2D1_POINT_2F to) {
    winrt::com_ptr<ID2D1GradientStopCollection> collection;
    winrt::check_hresult(target_->CreateGradientStopCollection(stops.begin(), static_cast<UINT32>(stops.size()),
        collection.put()));
    winrt::com_ptr<ID2D1LinearGradientBrush> brush;
    winrt::check_hresult(target_->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(from, to),
        collection.get(), brush.put()));
    return brush;
}

void Island::Fill(D2D1_RECT_F box, float radius, D2D1_COLOR_F colour) { Card(box, radius, radius, colour); }

// A background or, with a stroke width, an outline just inside the box. `bottom` rounds the lower corners.
void Island::Card(D2D1_RECT_F box, float radius, float bottom, D2D1_COLOR_F colour, float stroke) {
    if (colour.a <= 0.003f || Empty(box) || !Seen(box)) return;
    box = Grow(box, -stroke / 2);
    radius -= stroke / 2;
    bottom -= stroke / 2;
    brush_->SetColor(colour);
    if (radius == bottom) {
        const auto shape = D2D1::RoundedRect(box, radius, radius);
        if (stroke > 0) target_->DrawRoundedRectangle(shape, brush_.get(), stroke);
        else target_->FillRoundedRectangle(shape, brush_.get());
        return;
    }
    const auto shape = TwoRadii(d2d_.get(), box, radius, bottom);
    if (stroke > 0) target_->DrawGeometry(shape.get(), brush_.get(), stroke);
    else target_->FillGeometry(shape.get(), brush_.get());
}

void Island::Disc(D2D1_POINT_2F centre, float radius, D2D1_COLOR_F colour, float stroke) {
    if (colour.a <= 0.003f || !Seen(Around(centre.x, centre.y, radius + stroke))) return;
    brush_->SetColor(colour);
    if (stroke > 0) target_->DrawEllipse(D2D1::Ellipse(centre, radius, radius), brush_.get(), stroke);
    else target_->FillEllipse(D2D1::Ellipse(centre, radius, radius), brush_.get());
}

// A plus or a cross of 1.5 strokes, centred on a pixel so both arms come out the same.
void Island::Cross(D2D1_POINT_2F centre, float arm, bool upright, D2D1_COLOR_F colour) {
    if (colour.a <= 0.003f || !Seen(Around(centre.x, centre.y, arm + 2))) return;
    if (snap_) centre = {(std::floor(centre.x * scale_) + 0.5f) / scale_, (std::floor(centre.y * scale_) + 0.5f) / scale_};
    brush_->SetColor(colour);
    const float x = centre.x, y = centre.y, dy = upright ? 0 : arm;
    target_->DrawLine({x - arm, y - dy}, {x + arm, y + dy}, brush_.get(), 1.5f, round_.get());
    target_->DrawLine({x - (upright ? 0 : arm), y + arm}, {x + (upright ? 0 : arm), y - arm}, brush_.get(), 1.5f, round_.get());
}

// One line on its baseline. Words that pass the width fade out over their last 20; scrolled ones also over their first 14.
void Island::Text(const std::wstring& text, Style style, float x, float baseline, float width,
                  D2D1_COLOR_F colour, float scroll) {
    if (text.empty() || width <= 0 || colour.a <= 0.003f || !Seen({x - 2, baseline - 20, x + width + 2, baseline + 10})) return;
    const Words words = Layout(text, style);
    D2D1_POINT_2F origin{x - scroll, baseline};
    if (snap_) origin = {std::round(origin.x * scale_) / scale_, std::round(origin.y * scale_) / scale_};
    origin.y -= words.base;
    const auto snapping = snap_ ? D2D1_DRAW_TEXT_OPTIONS_NONE : D2D1_DRAW_TEXT_OPTIONS_NO_SNAP;
    const auto options = static_cast<D2D1_DRAW_TEXT_OPTIONS>(D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT | snapping);
    brush_->SetColor(colour);
    const bool lead = scroll > 0.5f, tail = words.width - scroll > width + 0.5f;
    if (!lead && !tail) {
        target_->DrawTextLayout(origin, words.layout.get(), brush_.get(), options);
        return;
    }
    D2D1_COLOR_F none = colour;
    none.a = 0;
    const auto fading = Gradient({{0, lead ? none : colour},
                                  {lead ? std::min(14 / width, 0.5f) : 0, colour},
                                  {tail ? std::max(1 - 20 / width, 0.5f) : 1, colour},
                                  {1, tail ? none : colour}},
                                 {x, 0}, {x + width, 0});
    target_->PushAxisAlignedClip({x, baseline - 20, x + width, baseline + 10}, D2D1_ANTIALIAS_MODE_ALIASED);
    target_->DrawTextLayout(origin, words.layout.get(), fading.get(), options);
    target_->PopAxisAlignedClip();
}

// Five small bars: sweeping while a song is looked up, at rest as dots where there is no cover.
void Island::Dots(D2D1_POINT_2F centre, bool sweeping, float alpha) {
    const float thick = 14.0f / 9;
    for (int i = 0; i < 5; ++i) {
        const float x = centre.x - 7 + i * 2 * thick, high = thick + (sweeping ? 9 * Sweep(time_, i) : 0);
        Fill({x, centre.y - high / 2, x + thick, centre.y + high / 2}, thick / 2, Ink(alpha));
    }
}

// A cover is cut once for each size, rounded and edged, then stamped: filling through a bitmap brush every frame costs several
// times as much. `side` is its size at rest; on the way between two it is scaled.
void Island::Artwork(const std::shared_ptr<const Cover>& cover, D2D1_RECT_F box, float radius, float alpha, float side) {
    if (alpha <= 0.003f || !Seen(box)) return;
    const float cells = std::round(side * scale_), full = cells / scale_;
    if (snap_) {
        const float x = std::round(box.left * scale_) / scale_, y = std::round(box.top * scale_) / scale_;
        box = {x, y, x + full, y + full};
    }
    const int n = cover ? cover->size : 0;
    if (n <= 0 || cover->pixels.size() < static_cast<size_t>(n) * n) {
        if (palette_.plain) Card(box, radius, radius, Ink(alpha), 1);
        else Fill(box, radius, Ink(0.08f * alpha));
        Dots({(box.left + box.right) / 2, (box.top + box.bottom) / 2}, false, Tone(kSecondary) * alpha);
        return;
    }
    auto art = std::find_if(art_.begin(), art_.end(), [&](const Art& held) { return held.cover == cover && held.side == side; });
    if (art == art_.end()) {
        const D2D1_SIZE_F size{full, full};
        const D2D1_SIZE_U pixels{static_cast<UINT32>(cells), static_cast<UINT32>(cells)};
        winrt::com_ptr<ID2D1BitmapRenderTarget> cut;
        winrt::check_hresult(target_->CreateCompatibleRenderTarget(&size, &pixels, nullptr,
                                                                   D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, cut.put()));
        const auto format = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        winrt::com_ptr<ID2D1Bitmap> source;
        winrt::com_ptr<ID2D1BitmapBrush> texture;
        winrt::check_hresult(cut->CreateBitmap(D2D1::SizeU(n, n), cover->pixels.data(), n * 4, format, source.put()));
        winrt::check_hresult(cut->CreateBitmapBrush(source.get(), texture.put()));
        texture->SetTransform(D2D1::Matrix3x2F::Scale(full / n, full / n));
        cut->BeginDraw();
        cut->Clear(D2D1::ColorF(0, 0.0f));
        cut->FillRoundedRectangle(D2D1::RoundedRect({0, 0, full, full}, radius, radius), texture.get());
        brush_->SetColor(Ink(palette_.plain ? 1 : 0.08f));  // a faint inner edge, so a dark cover does not dissolve into the fill
        cut->DrawRoundedRectangle(D2D1::RoundedRect({0.5f, 0.5f, full - 0.5f, full - 0.5f}, radius - 0.5f, radius - 0.5f),
                                  brush_.get(), 1);
        winrt::check_hresult(cut->EndDraw());
        art = art_.insert(art_.end(), Art{cover, side});
        winrt::check_hresult(cut->GetBitmap(art->bitmap.put()));
    }
    art->used = true;
    target_->DrawBitmap(art->bitmap.get(), box, alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
}

// The cover and words of the current song: the playing pill's at 0, the panel's header at 1, or on the way between.
void Island::Header(const PanelRow& item, float open, float pill_width, float alpha) {
    if (alpha <= 0.01f) return;
    const float edge = Outline().rect.left, pill = kCentre - pill_width / 2, size = Lerp(44, 48, open);
    const float x = Lerp(pill + 8, edge + kMargin, open), y = y_.value + Lerp(8, kMargin, open), side = open > 0 ? 48.0f : 44.0f;
    const D2D1_RECT_F art{x, y, x + size, y + size};
    if (cover_in_ < 1 && item.cover) Artwork(nullptr, art, 10, alpha, side);
    Artwork(item.cover, art, 10, alpha * (item.cover ? cover_in_ : 1), side);
    const float words = Lerp(pill + kTextAfterCover, edge + 74, open), top = y_.value;
    // In the panel the words stop 12 short of the bars.
    const float width = Lerp(pill_width - kTextAfterCover - kAfterText, Wide() - 74 - 12 - kBigBars - kEnd, open);
    const bool alone = item.artist.empty();
    Text(item.title, kTitle, words, top + Lerp(alone ? 35.0f : 26.0f, alone ? 43.0f : 34.0f, open), width, Ink(alpha));
    Text(item.artist, kMeta, words, top + Lerp(43, 51, open), width, Ink(Tone(kSecondary) * alpha));
}

// The typed words with their selection or caret, or the placeholder.
void Island::Typed(const Scene& scene, Line line, const std::wstring& placeholder, float alpha, float scroll) {
    const std::wstring& words = TypedWords(scene);
    if (words.empty()) {
        Text(placeholder, kBody, line.x, line.baseline, line.width, Ink(Tone(kHint) * alpha));
    } else {
        D2D1_RECT_F selected{};
        if (scene.cursor != scene.anchor) {
            const auto layout = Layout(words, kBody).layout;
            const float from = line.x - scroll + Offset(layout, std::min(std::min(scene.cursor, scene.anchor), words.size()));
            const float to = line.x - scroll + Offset(layout, std::min(std::max(scene.cursor, scene.anchor), words.size()));
            selected = {std::max(from, line.x), line.baseline - 15, std::min(to, line.x + line.width), line.baseline + 5};
            Fill(selected, 3, palette_.plain ? Colour(palette_.accent, alpha) : Ink(0.26f * alpha));
        }
        Text(words, kBody, line.x, line.baseline, line.width, Ink(alpha), scroll);
        if (palette_.plain && !Empty(selected)) {
            target_->PushAxisAlignedClip(selected, D2D1_ANTIALIAS_MODE_ALIASED);
            Text(words, kBody, line.x, line.baseline, line.width, Colour(palette_.fill, alpha), scroll);
            target_->PopAxisAlignedClip();
        }
    }
    if (!scene.caret || scene.cursor != scene.anchor) return;
    const D2D1_RECT_F caret = CaretRect(scene, line, scroll);
    Fill(caret, (caret.right - caret.left) / 2, Ink(alpha));
}

// A pill, laid out where the state will come to rest, so nothing slides or stretches; the shape only uncovers it.
void Island::Pill(const Scene& scene, D2D1_SIZE_F rest, float alpha, float scroll) {
    if (alpha <= 0.01f) return;
    const float left = kCentre - rest.width / 2, middle = y_.value + rest.height / 2;
    switch (scene.mode) {
    case Mode::Playing: Header({0, scene.text, scene.artist, scene.cover}, 0, rest.width, alpha); return;
    case Mode::Message:
        Text(scene.text, kNote, left + kTextAfterBars, y_.value + kPillBaseline, rest.width - kTextAfterBars - kPad, Ink(alpha));
        return;
    case Mode::Input: break;
    default: return;  // finding shows only the bars
    }
    if (scene.cover) {
        const float right = kCentre + (follow_ && &scene == &scene_ ? width_.value : rest.width) / 2;
        Artwork(scene.cover, {right - 26, middle - 10, right - 6, middle + 10}, 6, alpha, 20);
    }
    Typed(scene, TypedLine(scene, rest), scene.placeholder ? scene.text : std::wstring(), alpha, scroll);
}

// The line of the song's time, with the time gone and the time left either side.
void Island::Scrub(const Scene& scene, float y, float alpha) {
    const float left = Outline().rect.left, thick = 4 + 2 * knob_.value;
    const D2D1_POINT_2F ends = LineEnds();
    const D2D1_RECT_F track{left + ends.x, y + kLine - thick / 2, left + ends.y, y + kLine + thick / 2};
    if (palette_.plain) Card(track, thick / 2, thick / 2, Ink(alpha), 1);
    else Fill(track, thick / 2, Ink(0.16f * alpha));
    if (!scene.ready || duration_ <= 0) return;

    const float played = std::clamp(position_ / duration_, 0.0f, 1.0f) * (ends.y - ends.x);
    if (played > 0) {
        Fill({track.left, track.top, track.left + played, track.bottom}, std::min(thick, played) / 2,
             palette_.plain ? Colour(palette_.accent, alpha) : Ink(0.9f * alpha));
    }
    Disc({track.left + played, y + kLine}, 6 * knob_.value, Ink(knob_.value > 0.01f ? alpha : 0));

    const int gone = static_cast<int>(position_), rest = std::max(0, static_cast<int>(duration_) - gone);
    // The times come in once the line's ends have drawn clear of where they stand.
    const D2D1_COLOR_F colour = Ink(Tone(kSecondary) * alpha * Ramp(line_.value, 0.7f, 1));
    Text(Clock(gone), kTime, left + kMargin, y + kLine + 4, kWide / 2, colour);
    const std::wstring remaining = L"-" + Clock(rest);
    const float width = Layout(remaining, kTime).width;
    Text(remaining, kTime, left + Wide() - kMargin - width, y + kLine + 4, width + 1, colour);
}

void Island::Transport(const Scene& scene, float y, float alpha) {
    if (toggle_.value != toggle_at_) {
        // The triangle is two quads, which part into the two bars of pause: cores again, 18 high once grown.
        toggle_at_ = toggle_.value;
        static constexpr D2D1_POINT_2F play[2][4] = {{{-3.83f, -7.25f}, {1.92f, -3.625f}, {1.92f, 3.625f}, {-3.83f, 7.25f}},
                                                     {{1.92f, -3.625f}, {7.67f, 0}, {7.67f, 0}, {1.92f, 3.625f}}};
        static constexpr D2D1_POINT_2F pause[2][4] = {{{-5.75f, -7.25f}, {-4.25f, -7.25f}, {-4.25f, 7.25f}, {-5.75f, 7.25f}},
                                                      {{4.25f, -7.25f}, {5.75f, -7.25f}, {5.75f, 7.25f}, {4.25f, 7.25f}}};
        const auto quads = Path(d2d_.get(), [&](ID2D1GeometrySink* sink) {
            for (int half = 0; half < 2; ++half) {
                D2D1_POINT_2F points[4];
                for (int i = 0; i < 4; ++i)
                    points[i] = {Lerp(play[half][i].x, pause[half][i].x, toggle_at_),
                            Lerp(play[half][i].y, pause[half][i].y, toggle_at_)};
                Polygon(sink, points, 4);
            }
        });
        toggle_shape_ = Soften(d2d_.get(), quads.get(), 3.5f, round_.get());
    }
    D2D1_MATRIX_3X2_F base;
    target_->GetTransform(&base);
    for (int i = 0; i < 3; ++i) {
        const D2D1_POINT_2F centre{kCentre + (i - 1) * kSpread, y + kButtons};
        if (!Seen(Around(centre.x, centre.y, 24))) continue;
        const float hover = std::clamp(hover_[i].value, 0.0f, 1.0f), press = press_[i].value;
        const bool enabled = i > 0 || scene.ready;
        if (palette_.plain) {
            if (hover_[i].target > 0) Disc(centre, 20, Colour(palette_.accent, alpha), 1.5f);
        } else {
            Disc(centre, 21, Ink(std::max(0.10f * hover, 0.16f * std::clamp(press, 0.0f, 1.0f)) * alpha));
        }
        const D2D1_COLOR_F colour = enabled ? Ink(alpha) : palette_.plain ? Colour(palette_.disabled, alpha) : Ink(0.3f * alpha);
        const float size = 1 - 0.12f * press;
        target_->SetTransform(D2D1::Matrix3x2F::Scale(size, size) * D2D1::Matrix3x2F::Translation(centre.x, centre.y) *
                              *D2D1::Matrix3x2F::ReinterpretBaseType(&base));
        brush_->SetColor(colour);
        target_->FillGeometry(i == 0 ? rewind_.get() : i == 1 ? toggle_shape_.get() : next_.get(), brush_.get());
        if (i == 0) {
            const Words ten = Layout(L"10", kTen);
            target_->DrawTextLayout({-ten.width / 2, 3.75f - ten.base}, ten.layout.get(), brush_.get(),
                D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
        }
        target_->SetTransform(base);
    }
}

// A queue row: cover, title and artist. The match is one too. The words stop `stop` short of the right edge.
void Island::Song(const PanelRow& item, float y, float stop, float art, float alpha) {
    const D2D1_RECT_F shape = Outline().rect;
    const D2D1_RECT_F box{shape.left + kMargin, y + 5, shape.left + kMargin + 34, y + 39};
    if (art < 1 && item.cover) Artwork(nullptr, box, 7, alpha, 34);
    Artwork(item.cover, box, 7, alpha * (item.cover ? art : 1), 34);
    const float x = box.right + 10, width = shape.right - stop - x;
    const bool alone = item.artist.empty();
    Text(item.title, kBody, x, y + (alone ? 27 : 19), width, Ink(alpha));
    Text(item.artist, kMeta, x, y + 35, width, Ink(Tone(kSecondary) * alpha));
}

// What is under the field besides the card: the match, the lookup that will give one, or a line of status. `mark` is the
// strength of the lookup's dots, which stay while only its words change.
void Island::SlotContent(const Slot& slot, float y, float alpha, float plus, float mark) {
    const D2D1_RECT_F shape = Outline().rect;
    if (slot.item.title.empty()) {
        Text(slot.status, kNote, shape.left + kMargin, y + 22, Wide() - 2 * kMargin, Ink(Tone(kSecondary) * alpha));
        return;
    }
    if (slot.pending) {
        const D2D1_RECT_F box{shape.left + kMargin, y + 5, shape.left + kMargin + 34, y + 39};
        const float x = box.right + 10, width = shape.right - kTool - 20 - x;
        const bool alone = slot.item.artist.empty();
        Fill(box, 7, Ink(palette_.plain ? 0 : 0.08f * mark));
        Dots({(box.left + box.right) / 2, (box.top + box.bottom) / 2}, true, mark);
        Text(slot.item.title, kBody, x, y + (alone ? 27 : 19), width, Ink(Tone(kSecondary) * alpha));
        Text(slot.item.artist, kMeta, x, y + 35, width, Ink(Tone(kHint) * alpha));
        return;
    }
    Song(slot.item, y, kTool + 20, 1, alpha);
    const D2D1_POINT_2F centre{shape.right - kTool, y + kRow / 2};
    const float size = 0.6f + 0.4f * plus;
    if (palette_.plain) Disc(centre, 13.5f * size, Ink(alpha), 1);
    else Disc(centre, 14 * size, Ink(0.14f * alpha));
    Cross(centre, 5 * size, true, Ink(alpha));
}

void Island::List(const Scene& scene, float alpha) {
    if (rows_.empty() && ghosts_.empty()) return;
    const D2D1_RECT_F shape = Outline().rect;
    const float y = y_.value, list = list_.value, top = list + kLabel, height = height_.value;
    const float scroll = scroll_.value, count = static_cast<float>(rows_.size());
    float view = View(), fading = 0;
    for (const Ghost& ghost : ghosts_) {
        view = std::max(view, std::min(ghost.y - scroll + kRow, kList));
        fading = std::max(fading, 1 - ghost.age / kGhostFade);
    }
    float label = alpha * Ramp(height, top - 14, top + 2) * (rows_.empty() ? fading : 1);
    if (rows_.size() == 1) label *= Ramp(RowTop(0) - list, 20, kLabel);  // the first song travels down through its place
    Text(L"Up next", kSmallTitle, shape.left + kMargin, y + list + 18, 120, Ink(Tone(kSecondary) * label));
    const std::wstring about = scene.similar ? L"Similar songs" :
        rows_.size() > 3 ? std::to_wstring(rows_.size()) + L" songs" : L"";
    if (!about.empty()) {
        const float width = Layout(about, kMeta).width;
        Text(about, kMeta, shape.right - kMargin - width, y + list + 18, width + 1, Ink(Tone(kSecondary) * label));
    }

    // Where the panel's height has a row's bottom corners, they follow the panel's.
    const float floor = Arrange(scene).height - kInset - 0.5f;
    // While the panel's edge is on its way the rows stop short of its corners, as they do at rest.
    const D2D1_RECT_F window{shape.left, y + top, shape.right, std::min(y + top + view, shape.bottom - kInset)};
    if (!Seen(window) && std::none_of(rows_.begin(), rows_.end(), [](const RowState& r) { return r.travelling; })) return;
    target_->PushAxisAlignedClip(window, D2D1_ANTIALIAS_MODE_ALIASED);
    for (const Ghost& ghost : ghosts_) {
        const float left = 1 - ghost.age / kGhostFade;
        Song(ghost.item, y + top + ghost.y - scroll, kEnd, 1, alpha * left * left);
    }
    for (size_t i = 0; i < rows_.size() && i < scene.queue.size(); ++i) {
        const RowState& row = rows_[i];
        const float at = RowTop(i);
        if (row.travelling || at >= top + view || at + kRow <= top) continue;
        const float bottom = std::min(at + kRow, top + view), shown = alpha * row.in * Ramp(height, bottom - 14, bottom + 2);
        const D2D1_RECT_F box = At(RowBox(at));
        const float corner = at + kRow >= floor ? kBottomCard : kCard;
        const float lift = row.lift.value, cross = row.cross.value;
        const float tint = std::max(0.08f * std::clamp(lift, 0.0f, 1.0f) + 0.08f * std::max(lift - 1, 0.0f), 0.08f * row.glow);
        if (!palette_.plain) Card(box, kCard, corner, Ink(tint * shown));
        else if (row.lift.target > 0) Card(box, kCard, corner, Colour(palette_.accent, shown), 1.5f);
        if (cross > 0.01f) {
            const D2D1_POINT_2F centre{shape.right - kTool, y + at + kRow / 2};
            if (pointed_.part == Part::Remove && pointed_.row == i) {
                if (palette_.plain) Disc(centre, 13, Colour(palette_.accent, shown), 1.5f);
                else Disc(centre, 13, Ink(0.14f * shown));
            }
            Cross(centre, 4.5f, false, Ink(Tone(kSecondary) * shown * std::min(cross, 1.0f)));
        }
        Song(scene.queue[i], y + at, kEnd + 30 * std::clamp(cross, 0.0f, 1.0f), row.art, shown);
    }
    if (!palette_.plain) {
        // More above or below fades into the fill.
        const auto veil = [&](float from, float to, float strength) {
            const D2D1_RECT_F box{shape.left + kInset, y + std::min(from, to), shape.right - kInset, y + std::max(from, to)};
            if (strength <= 0 || !Seen(box)) return;
            if (!veil_) veil_ = Gradient({{0, Colour(palette_.fill)}, {1, Colour(palette_.fill, 0)}}, {0, 0}, {0, 1});
            veil_->SetStartPoint({0, y + from});
            veil_->SetEndPoint({0, y + to});
            veil_->SetOpacity(strength);
            target_->FillRectangle(box, veil_.get());
        };
        veil(top, top + kListFade, Ramp(scroll, 0, kListFade));
        veil(top + view, top + view - kListFade, Ramp(count * kRow - scroll - view, 0, kListFade));
    }
    target_->PopAxisAlignedClip();

    for (size_t i = 0; i < rows_.size() && i < scene.queue.size(); ++i) {
        if (!rows_[i].travelling) continue;
        const float at = RowTop(i);
        const D2D1_RECT_F box = At(RowBox(at));
        Card(box, kCard, kCard, Colour(palette_.fill, alpha));
        if (palette_.plain) Card(box, kCard, kCard, Ink(alpha), 1);
        else Card(box, kCard, at + kRow >= floor ? kBottomCard : kCard, Ink(0.08f * alpha));
        Song(scene.queue[i], y + at, kEnd, rows_[i].art, alpha);
    }
}

// Laid out against the panel's edges where they are now, so the shape never cuts anything off at the sides.
void Island::Panel(const Scene& scene, float header, float body) {
    const D2D1_RECT_F shape = Outline().rect;
    const float y = y_.value, height = height_.value, field = field_.value;
    // A section appears as the edge passes its bottom, and rises 6 into place; none while the shape is too narrow to hold it.
    const auto edge = [&](float bottom) { return Ramp(height, bottom - 14, bottom + 2); };
    const float room = Ramp(width_.value, 172, 188);
    const float here = Ramp(field, 90, 150);  // the header's sections go as the field moves up into their place
    body *= room;

    const float top_alpha = morph_ ? header : header * room * edge(kHeader) * here;
    if (top_alpha > 0) {
        const float open = morph_ ? open_.value : 1, half = kSwap / 2;
        if (swap_ < half) Header(old_header_, open, pill_width_, top_alpha * (1 - swap_ / half));
        else Header(header_, open, pill_width_, top_alpha * std::min(1.0f, (swap_ - half) / half));
    }
    const float line = edge(104) * here, buttons = edge(140) * here;  // gone before the edge reaches its digits
    if (body * line > 0.01f) Scrub(scene, y + 6 * (1 - line), body * line);
    if (body * buttons > 0.01f) Transport(scene, y + 6 * (1 - buttons), body * buttons);

    const float typing = edge(field + kFieldHigh), typed = body * typing, field_top = y + field + 6 * (1 - typing);
    const D2D1_RECT_F box{shape.left + kMargin, field_top, shape.right - kMargin, field_top + kFieldHigh};
    if (typed > 0.01f && Seen(box)) {
        if (palette_.plain) Card(box, kFieldHigh / 2, kFieldHigh / 2, Ink(typed), 1);
        else Fill(box, kFieldHigh / 2, Ink(0.09f * typed));
        Cross({shape.left + 32, field_top + kFieldHigh / 2}, 5, true, Ink(Tone(kSecondary) * typed));
        const Line words{shape.left + kFieldWords, Wide() - kFieldWords - kFieldEnd, field_top + 22};
        Typed(scene, words, L"Add a song", typed, typed_scroll_);
    }

    // The match or the status, crossfading in place: the old words go before the new ones come.
    const Slot now{scene.match, scene.match.title.empty() ? scene.status : L"", scene.pending};
    const float slot = SlotTop(), under = edge(slot + (now.item.title.empty() ? kStatus : kRow));
    const float shown = body * under, at = std::min(slot_swap_ / kSlotSwap, 1.0f);
    const float slot_y = y + slot + 6 * (1 - under);
    const bool had = at < 1 && !old_slot_.item.title.empty(), has = !now.item.title.empty();
    const float card = shown * (has && had ? 1 : has ? Ramp(at, 0.5f, 1) : had ? 1 - Ramp(at, 0, 0.5f) : 0);
    if (card > 0.01f) {
        const D2D1_RECT_F back{shape.left + kInset, slot_y, shape.right - kInset, slot_y + kRow};
        const float bottom = rows_.empty() ? kBottomCard : kCard;
        const bool over = match_.target > 0;
        if (!palette_.plain) Card(back, kCard, bottom, Ink((0.09f + 0.05f * match_.value) * card));
        else Card(back, kCard, bottom, over ? Colour(palette_.accent, card) : Ink(card), over ? 1.5f : 1);
    }
    const bool same = now.pending && old_slot_.pending;  // one lookup under new words
    const float words_alpha = shown * std::abs(2 * at - 1), mark = same ? shown : words_alpha;
    if (at < 0.5f) SlotContent(old_slot_, slot_y, words_alpha, 1, mark);
    else SlotContent(now, slot_y, words_alpha, 2 * at - 1, mark);

    List(scene, body);

    if (scene.ring && scene.focus.part != Part::None) {
        const Halo halo = RingNow();
        if (halo.radius > 0) Card(Grow(At(halo.box), 4), halo.radius + 4, halo.bottom + 4, Ink(body), 2);
    }
}

void Island::DrawBars() {
    const D2D1_RECT_F box = BarBox();
    const float alpha = BarAlpha();
    if (alpha <= 0.003f || !Seen(box)) return;
    const float thick = (box.right - box.left) / 9, middle = (box.top + box.bottom) / 2;
    const float big = std::clamp(((box.bottom - box.top) / 2 - 7) / 4, 0.0f, 1.0f);
    const float tint = palette_.plain ? 0 : std::clamp(tint_.value, 0.0f, 1.0f);
    // The bars keep a song's colour for as long as its cover is still on screen.
    const Cover* const leaving = scene_.mode == Mode::Panel ? (swap_ < kSwap / 2 ? old_header_.cover.get() : nullptr)
                                                            : (fade_.value < 0.25f ? previous_.cover.get() : nullptr);
    const uint32_t accent = leaving ? leaving->accent : accent_;
    const auto mix = [&](int shift) { return Lerp(((palette_.ink >> shift) & 255) / 255.0f,
        ((accent >> shift) & 255) / 255.0f, tint); };
    const D2D1_COLOR_F colour = D2D1::ColorF(mix(16), mix(8), mix(0), alpha);
    for (int i = 0; i < 5; ++i) {
        const float x = box.left + i * 2 * thick, half = (3 + big + bar_[i] * (11 + 7 * big)) / 2;
        Fill({x, middle - half, x + thick, middle + half}, thick / 2, colour);
    }
}

// Everything on the shape, crossfading from the state before.
void Island::Contents(const D2D1_ROUNDED_RECT& shape) {
    const bool panel = scene_.mode == Mode::Panel;
    const float ink = std::clamp(ink_.value, 0.0f, 1.0f);
    float out = 1, in = fade_.value;
    if (previous_.mode != scene_.mode || previous_.text != scene_.text) {
        // Different words are never readable on top of each other.
        out = std::max(0.0f, 1 - 2.5f * fade_.value);
        if (fade_.value < 1) in = std::max(0.0f, (fade_.value - 0.25f) / 0.75f);
    }
    // A pill's content shows only once the shape can hold it, so the edge never cuts it. Typing follows the edge instead.
    const auto fits = [&](D2D1_SIZE_F rest) {
        return std::min(Ramp(width_.value, rest.width - 14, rest.width - 2),
                Ramp(height_.value, rest.height - 10, rest.height - 2));
    };
    // Nothing reaches the edge's own pixels: on a moving shape it would harden them.
    target_->PushAxisAlignedClip(Grow(shape.rect, -2), D2D1_ANTIALIAS_MODE_ALIASED);
    const bool was_panel = previous_.mode == Mode::Panel && previous_rest_.width > 0;
    if (!panel && was_panel && (fade_.value < 1 || height_.value > rest_.height + 1)) {
        // The panel goes as the edge rises over it. Only what the pill's own words cover goes with the crossfade.
        const float header = morph_ ? 0 : out * ink;
        Panel(previous_, header, previous_.text.empty() ? out * ink : ink);
    } else if (!was_panel && !morph_ && fade_.value < 1 && previous_rest_.width > 0) {
        Pill(previous_, previous_rest_, out * ink * fits(previous_rest_), previous_scroll_);
    }
    if (panel) {
        // Likewise on the way in: only where the old pill's words were does a section wait for them.
        const float header = (morph_ || previous_rest_.width == 0 ? 1 : in) * ink;
        Panel(scene_, header, scene_.text.empty() ? header : ink);
    } else if (morph_) {
        Header({0, scene_.text, scene_.artist, scene_.cover}, open_.value, pill_width_, ink);
    } else {
        Pill(scene_, rest_, in * ink * (follow_ ? 1.0f : fits(rest_)), typed_scroll_);
    }
    DrawBars();
    target_->PopAxisAlignedClip();
}

RECT Island::Draw() {
    if (!target_ || (!full_ && !bars_moved_ && Empty(marked_))) return {};
    const D2D1_ROUNDED_RECT shape = Outline();
    const bool hidden = phase_ == Phase::Hidden;

    RECT area{};
    if (full_) {
        // Where the shape and its shadow are now, and where they were.
        const D2D1_RECT_F cast{shape.rect.left, shape.rect.top + kShadowDrop, shape.rect.right, shape.rect.bottom + kShadowDrop};
        const RECT now = hidden ? RECT{} : Cells(Grow(cast, kShadowReach));
        UnionRect(&area, &now, &painted_);
        painted_ = now;
        for (Words& words : words_) words.used = false;
        for (Art& art : art_) art.used = false;
    } else {
        // Voice, music and the pointer change only a part, which sits on the plain fill: repainting its box is enough.
        if (bars_moved_) {
            if (BarAlpha() > 0) Mark(Grow(BarBox(), 1));
            if (scene_.mode == Mode::Panel && scene_.pending) Mark(At({kMargin, SlotTop() + 5, kMargin + 34, SlotTop() + 39}));
        }
        area = Cells(marked_);
    }
    const bool full = full_;
    full_ = bars_moved_ = false;
    marked_ = {};
    if (IsRectEmpty(&area)) return {};

    if (!hidden) {
        clip_ = {area.left / scale_, area.top / scale_, area.right / scale_, area.bottom / scale_};
        snap_ = !Moving();
        Ground(shape, area);
        target_->BeginDraw();
        target_->PushAxisAlignedClip(clip_, D2D1_ANTIALIAS_MODE_ALIASED);
        Contents(shape);
        target_->PopAxisAlignedClip();
        winrt::check_hresult(target_->EndDraw());
    }
    Edge(shape, area);
    if (full) {
        words_.erase(std::remove_if(words_.begin(), words_.end(), [](const Words& words) { return !words.used; }), words_.end());
        art_.erase(std::remove_if(art_.begin(), art_.end(), [](const Art& art) { return !art.used; }), art_.end());
    }
    return area;
}

}  // namespace notch
