#include "draw.hpp"

#include <algorithm>
#include <cmath>
#include <set>
#include <string>

namespace lcdhat {
namespace {

void set_rgb(cairo_t *cr, uint32_t rgb, double a) {
    cairo_set_source_rgba(cr, ((rgb >> 16) & 0xff) / 255.0, ((rgb >> 8) & 0xff) / 255.0, (rgb & 0xff) / 255.0, a);
}

enum class Sky { Clear, Partly, Cloudy, Overcast, Fog, Rain, Snow, Thunder };

Sky sky_of(int code) {
    static const std::set<int> fog = {143, 248, 260};
    static const std::set<int> rain = {176, 263, 266, 281, 284, 293, 296, 299, 302, 305, 308, 311, 314, 353, 356, 359};
    static const std::set<int> snow = {179, 182, 185, 227, 230, 317, 320, 323, 326, 329, 332, 335,
                                       338, 350, 362, 365, 368, 371, 374, 377};
    static const std::set<int> thunder = {200, 386, 389, 392, 395};
    if (code == 113) return Sky::Clear;
    if (code == 116) return Sky::Partly;
    if (code == 119) return Sky::Cloudy;
    if (code == 122) return Sky::Overcast;
    if (fog.count(code)) return Sky::Fog;
    if (thunder.count(code)) return Sky::Thunder;
    if (snow.count(code)) return Sky::Snow;
    if (rain.count(code)) return Sky::Rain;
    return Sky::Cloudy;
}

struct Palette {
    const char *name;
    uint32_t bg, panel, raised, border, text, soft, dim, faint, accent, good, warn, bad, purple, cyan, bad_bg;
    bool heavy;  // draw regular-weight text bold (condensed) and hint fully
};

const Palette kThemes[] = {
    // name    bg        panel     raised    border    text      soft      dim       faint
    {"high", 0x000000, 0x161616, 0x2e2e2e, 0x444444, 0xffffff, 0xf2f2f2, 0xd4d8de, 0xa8aeb6,
     // accent  good      warn      bad       purple    cyan      bad_bg
     0x2a8cff, 0x22e05c, 0xffc400, 0xff3838, 0xc77dff, 0x00d8ff, 0x5c0a0e, true},
    {"soft", 0x101418, 0x161b22, 0x21262d, 0x30363d, 0xe6edf3, 0xc9d1d9, 0x8b949e, 0x5a6370,
     0x4493f8, 0x3fb950, 0xf0b429, 0xff5c5c, 0xbc8cff, 0x39c5cf, 0x3d1a1d, false},
};
const Palette *g_theme = &kThemes[0];

}  // namespace

namespace col {
uint32_t bg, panel, raised, border, text, soft, dim, faint, accent, good, warn, bad, purple, cyan, bad_bg;
}  // namespace col

bool set_theme(const std::string &name) {
    for (const auto &p : kThemes) {
        if (name != p.name) continue;
        g_theme = &p;
        col::bg = p.bg;
        col::panel = p.panel;
        col::raised = p.raised;
        col::border = p.border;
        col::text = p.text;
        col::soft = p.soft;
        col::dim = p.dim;
        col::faint = p.faint;
        col::accent = p.accent;
        col::good = p.good;
        col::warn = p.warn;
        col::bad = p.bad;
        col::purple = p.purple;
        col::cyan = p.cyan;
        col::bad_bg = p.bad_bg;
        return true;
    }
    return false;
}

const std::string &theme_name() {
    static std::string n;
    n = g_theme->name;
    return n;
}

const char *next_theme(const std::string &name) {
    size_t n = sizeof kThemes / sizeof kThemes[0];
    for (size_t i = 0; i < n; ++i)
        if (name == kThemes[i].name) return kThemes[(i + 1) % n].name;
    return kThemes[0].name;
}

// Make sure the colours are set even if nobody calls set_theme().
[[maybe_unused]] static const bool g_theme_init = set_theme("high");

uint32_t level_color(double frac, double warn_at, double bad_at) {
    if (frac >= bad_at) return col::bad;
    if (frac >= warn_at) return col::warn;
    return col::accent;
}

Painter::Painter(cairo_t *cr, const std::string &family) : cr_(cr), family_(family) {
    ctx_ = pango_cairo_create_context(cr_);
    cairo_font_options_t *fo = cairo_font_options_create();
    cairo_font_options_set_antialias(fo, CAIRO_ANTIALIAS_GRAY);
    // Full hinting snaps DejaVu's stems to whole pixels: crisper, darker text.
    cairo_font_options_set_hint_style(fo, g_theme->heavy ? CAIRO_HINT_STYLE_FULL : CAIRO_HINT_STYLE_SLIGHT);
    cairo_font_options_set_hint_metrics(fo, CAIRO_HINT_METRICS_ON);
    pango_cairo_context_set_font_options(ctx_, fo);
    cairo_font_options_destroy(fo);
}

Painter::~Painter() {
    if (ctx_) g_object_unref(ctx_);
}

void Painter::color(uint32_t rgb, double alpha) { set_rgb(cr_, rgb, alpha); }

void Painter::fill_rect(double x, double y, double w, double h, uint32_t rgb, double alpha) {
    set_rgb(cr_, rgb, alpha);
    cairo_rectangle(cr_, x, y, w, h);
    cairo_fill(cr_);
}

void Painter::round_rect(double x, double y, double w, double h, double r) {
    r = std::min({r, w / 2, h / 2});
    cairo_new_sub_path(cr_);
    cairo_arc(cr_, x + w - r, y + r, r, -M_PI / 2, 0);
    cairo_arc(cr_, x + w - r, y + h - r, r, 0, M_PI / 2);
    cairo_arc(cr_, x + r, y + h - r, r, M_PI / 2, M_PI);
    cairo_arc(cr_, x + r, y + r, r, M_PI, 3 * M_PI / 2);
    cairo_close_path(cr_);
}

void Painter::fill_round(double x, double y, double w, double h, double r, uint32_t rgb, double alpha) {
    round_rect(x, y, w, h, r);
    set_rgb(cr_, rgb, alpha);
    cairo_fill(cr_);
}

void Painter::stroke_round(double x, double y, double w, double h, double r, uint32_t rgb, double lw) {
    round_rect(x + lw / 2, y + lw / 2, w - lw, h - lw, r);
    set_rgb(cr_, rgb, 1);
    cairo_set_line_width(cr_, lw);
    cairo_stroke(cr_);
}

void Painter::line(double x1, double y1, double x2, double y2, uint32_t rgb, double lw) {
    set_rgb(cr_, rgb, 1);
    cairo_set_line_width(cr_, lw);
    cairo_move_to(cr_, x1, y1);
    cairo_line_to(cr_, x2, y2);
    cairo_stroke(cr_);
}

void Painter::dot(double cx, double cy, double r, uint32_t rgb) {
    set_rgb(cr_, rgb, 1);
    cairo_arc(cr_, cx, cy, r, 0, 2 * M_PI);
    cairo_fill(cr_);
}

PangoLayout *Painter::layout(const std::string &s, const TextStyle &st) {
    PangoLayout *l = pango_layout_new(ctx_);
    PangoFontDescription *fd = pango_font_description_new();
    pango_font_description_set_family(fd, st.mono ? "DejaVu Sans Mono" : family_.c_str());
    pango_font_description_set_absolute_size(fd, st.px * PANGO_SCALE);
    // In the high-contrast theme regular text is drawn bold condensed: about the
    // same width as regular, but with stems thick enough to read as solid white
    // instead of anti-aliased grey at 11-12 px.
    bool heavy = g_theme->heavy && !st.bold && !st.mono;
    pango_font_description_set_weight(fd, (st.bold || heavy) ? PANGO_WEIGHT_BOLD : PANGO_WEIGHT_NORMAL);
    if (st.condensed || heavy) pango_font_description_set_stretch(fd, PANGO_STRETCH_CONDENSED);
    pango_layout_set_font_description(l, fd);
    pango_font_description_free(fd);
    if (st.max_w > 0) {
        pango_layout_set_width(l, st.max_w * PANGO_SCALE);
        if (st.lines > 1) {
            pango_layout_set_wrap(l, PANGO_WRAP_WORD_CHAR);
            pango_layout_set_height(l, -st.lines);
        }
        pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
    }
    pango_layout_set_text(l, s.c_str(), -1);
    return l;
}

int Painter::measure(const std::string &s, const TextStyle &st, int *height) {
    PangoLayout *l = layout(s, st);
    int w = 0, h = 0;
    pango_layout_get_pixel_size(l, &w, &h);
    g_object_unref(l);
    if (height) *height = h;
    return w;
}

int Painter::text(double x, double y, const std::string &s, const TextStyle &st, int *height) {
    if (s.empty()) {
        if (height) *height = 0;
        return 0;
    }
    PangoLayout *l = layout(s, st);
    int w = 0, h = 0;
    pango_layout_get_pixel_size(l, &w, &h);
    double dx = x;
    if (st.align == Align::Center) dx = x - w / 2.0;
    else if (st.align == Align::Right) dx = x - w;
    if (st.lines > 1 && st.align != Align::Left) {
        pango_layout_set_alignment(l, st.align == Align::Center ? PANGO_ALIGN_CENTER : PANGO_ALIGN_RIGHT);
        dx = st.align == Align::Center ? x - st.max_w / 2.0 : x - st.max_w;
    }
    set_rgb(cr_, st.color, 1);
    cairo_move_to(cr_, std::round(dx), std::round(y));
    pango_cairo_show_layout(cr_, l);
    g_object_unref(l);
    if (height) *height = h;
    return w;
}

void Painter::bar(double x, double y, double w, double h, double frac, uint32_t rgb, uint32_t track) {
    frac = std::clamp(frac, 0.0, 1.0);
    fill_round(x, y, w, h, h / 2, track);
    if (frac > 0) fill_round(x, y, std::max(h, w * frac), h, h / 2, rgb);
}

void Painter::spark(double x, double y, double w, double h, const std::deque<double> &v, double vmax, uint32_t rgb) {
    fill_round(x, y, w, h, 3, col::panel);
    if (v.size() < 2) return;
    double mx = vmax;
    if (mx <= 0) {
        mx = 1e-9;
        for (double d : v) mx = std::max(mx, d);
    }
    size_t n = v.size();
    double step = w / (double)(n - 1);
    cairo_save(cr_);
    round_rect(x, y, w, h, 3);
    cairo_clip(cr_);
    cairo_move_to(cr_, x, y + h);
    for (size_t i = 0; i < n; ++i) {
        double f = std::clamp(v[i] / mx, 0.0, 1.0);
        cairo_line_to(cr_, x + i * step, y + h - 1 - f * (h - 2));
    }
    cairo_line_to(cr_, x + w, y + h);
    cairo_close_path(cr_);
    set_rgb(cr_, rgb, 0.28);
    cairo_fill(cr_);
    for (size_t i = 0; i < n; ++i) {
        double f = std::clamp(v[i] / mx, 0.0, 1.0);
        double px = x + i * step, py = y + h - 1 - f * (h - 2);
        if (i == 0) cairo_move_to(cr_, px, py);
        else cairo_line_to(cr_, px, py);
    }
    set_rgb(cr_, rgb, 1);
    cairo_set_line_width(cr_, 1.5);
    cairo_stroke(cr_);
    cairo_restore(cr_);
}

void Painter::sun(double cx, double cy, double r, uint32_t rgb, bool rays) {
    dot(cx, cy, r, rgb);
    if (!rays) return;
    set_rgb(cr_, rgb, 1);
    cairo_set_line_width(cr_, std::max(1.5, r * 0.22));
    cairo_set_line_cap(cr_, CAIRO_LINE_CAP_ROUND);
    for (int i = 0; i < 8; ++i) {
        double a = i * M_PI / 4;
        cairo_move_to(cr_, cx + std::cos(a) * r * 1.35, cy + std::sin(a) * r * 1.35);
        cairo_line_to(cr_, cx + std::cos(a) * r * 1.75, cy + std::sin(a) * r * 1.75);
    }
    cairo_stroke(cr_);
    cairo_set_line_cap(cr_, CAIRO_LINE_CAP_BUTT);
}

void Painter::cloud(double cx, double cy, double s, uint32_t rgb) {
    set_rgb(cr_, rgb, 1);
    cairo_new_path(cr_);
    cairo_arc(cr_, cx - s * 0.22, cy + s * 0.02, s * 0.2, 0, 2 * M_PI);
    cairo_new_sub_path(cr_);
    cairo_arc(cr_, cx + s * 0.05, cy - s * 0.08, s * 0.26, 0, 2 * M_PI);
    cairo_new_sub_path(cr_);
    cairo_arc(cr_, cx + s * 0.27, cy + s * 0.05, s * 0.17, 0, 2 * M_PI);
    cairo_fill(cr_);
    round_rect(cx - s * 0.42, cy + s * 0.02, s * 0.86, s * 0.2, s * 0.1);
    cairo_fill(cr_);
}

void Painter::weather_icon(double cx, double cy, double size, int code, bool night) {
    Sky sky = sky_of(code);
    const uint32_t sun_c = col::warn, moon_c = col::soft, cloud_c = col::soft, dark_c = col::faint;
    auto celestial = [&](double x, double y, double r) {
        if (night) {
            dot(x, y, r, moon_c);
            // crescent: cut with background colour
            dot(x + r * 0.45, y - r * 0.35, r * 0.85, col::bg);
        } else {
            sun(x, y, r, sun_c, true);
        }
    };
    switch (sky) {
        case Sky::Clear: celestial(cx, cy, size * 0.24); break;
        case Sky::Partly:
            celestial(cx - size * 0.14, cy - size * 0.14, size * 0.17);
            cloud(cx + size * 0.06, cy + size * 0.08, size * 0.8, cloud_c);
            break;
        case Sky::Cloudy: cloud(cx, cy, size * 0.95, cloud_c); break;
        case Sky::Overcast:
            cloud(cx + size * 0.12, cy - size * 0.1, size * 0.7, dark_c);
            cloud(cx - size * 0.04, cy + size * 0.06, size * 0.85, cloud_c);
            break;
        case Sky::Fog:
            for (int i = 0; i < 4; ++i)
                fill_round(cx - size * 0.38 + (i % 2) * size * 0.08, cy - size * 0.24 + i * size * 0.15,
                           size * 0.68, size * 0.07, size * 0.035, cloud_c);
            break;
        case Sky::Rain:
        case Sky::Snow:
        case Sky::Thunder: {
            cloud(cx, cy - size * 0.12, size * 0.9, sky == Sky::Thunder ? dark_c : cloud_c);
            if (sky == Sky::Rain) {
                set_rgb(cr_, col::accent, 1);
                cairo_set_line_width(cr_, std::max(1.5, size * 0.06));
                cairo_set_line_cap(cr_, CAIRO_LINE_CAP_ROUND);
                for (int i = 0; i < 3; ++i) {
                    double x = cx - size * 0.22 + i * size * 0.2;
                    cairo_move_to(cr_, x, cy + size * 0.2);
                    cairo_line_to(cr_, x - size * 0.06, cy + size * 0.36);
                }
                cairo_stroke(cr_);
                cairo_set_line_cap(cr_, CAIRO_LINE_CAP_BUTT);
            } else if (sky == Sky::Snow) {
                for (int i = 0; i < 3; ++i)
                    dot(cx - size * 0.2 + i * size * 0.2, cy + size * 0.27 + (i % 2) * size * 0.08, size * 0.05,
                        col::text);
            } else {
                set_rgb(cr_, sun_c, 1);
                cairo_move_to(cr_, cx + size * 0.02, cy + size * 0.08);
                cairo_line_to(cr_, cx - size * 0.12, cy + size * 0.28);
                cairo_line_to(cr_, cx - size * 0.01, cy + size * 0.28);
                cairo_line_to(cr_, cx - size * 0.08, cy + size * 0.44);
                cairo_line_to(cr_, cx + size * 0.12, cy + size * 0.2);
                cairo_line_to(cr_, cx + size * 0.01, cy + size * 0.2);
                cairo_close_path(cr_);
                cairo_fill(cr_);
            }
            break;
        }
    }
}

}  // namespace lcdhat
