// Cairo + Pango drawing helpers sized for a 240x240 panel. All coordinates are
// pixels; text sizes are pixel heights, not points.
#pragma once

#include <cairo.h>
#include <pango/pangocairo.h>

#include <cstdint>
#include <deque>
#include <string>

namespace lcdhat {

// Same palette as ai-rpi-touch-kiosk.
namespace col {
constexpr uint32_t bg = 0x101418;
constexpr uint32_t panel = 0x161b22;
constexpr uint32_t raised = 0x21262d;
constexpr uint32_t border = 0x30363d;
constexpr uint32_t text = 0xe6edf3;
constexpr uint32_t soft = 0xc9d1d9;
constexpr uint32_t dim = 0x8b949e;
constexpr uint32_t faint = 0x5a6370;
constexpr uint32_t accent = 0x4493f8;
constexpr uint32_t good = 0x3fb950;
constexpr uint32_t warn = 0xf0b429;
constexpr uint32_t bad = 0xff5c5c;
constexpr uint32_t purple = 0xbc8cff;
constexpr uint32_t cyan = 0x39c5cf;
}  // namespace col

enum class Align { Left, Center, Right };

struct TextStyle {
    double px = 13;
    uint32_t color = col::text;
    bool bold = false;
    bool condensed = false;
    bool mono = false;
    Align align = Align::Left;
    int max_w = 0;     // ellipsize beyond this width (0 = no limit)
    int lines = 1;     // >1 wraps into at most this many lines
};

class Painter {
public:
    Painter(cairo_t *cr, const std::string &family);
    ~Painter();
    cairo_t *cr() const { return cr_; }

    void color(uint32_t rgb, double alpha = 1.0);
    void fill_rect(double x, double y, double w, double h, uint32_t rgb, double alpha = 1.0);
    void round_rect(double x, double y, double w, double h, double r);  // path only
    void fill_round(double x, double y, double w, double h, double r, uint32_t rgb, double alpha = 1.0);
    void stroke_round(double x, double y, double w, double h, double r, uint32_t rgb, double lw = 1);
    void line(double x1, double y1, double x2, double y2, uint32_t rgb, double lw = 1);
    void dot(double cx, double cy, double r, uint32_t rgb);

    // Draws text with its top-left (or top-centre / top-right) at (x, y).
    // Returns the drawn width in pixels; `height` receives the height.
    int text(double x, double y, const std::string &s, const TextStyle &st, int *height = nullptr);
    int measure(const std::string &s, const TextStyle &st, int *height = nullptr);

    // Horizontal bar, frac 0..1.
    void bar(double x, double y, double w, double h, double frac, uint32_t rgb, uint32_t track = col::raised);
    // Area sparkline of the last samples, scaled to vmax (or the series max if vmax <= 0).
    void spark(double x, double y, double w, double h, const std::deque<double> &v, double vmax, uint32_t rgb);
    // Weather pictogram for a wttr.in/WWO weather code.
    void weather_icon(double cx, double cy, double size, int code, bool night);

private:
    PangoLayout *layout(const std::string &s, const TextStyle &st);
    void cloud(double cx, double cy, double s, uint32_t rgb);
    void sun(double cx, double cy, double r, uint32_t rgb, bool rays);

    cairo_t *cr_;
    std::string family_;
    PangoContext *ctx_ = nullptr;
};

uint32_t level_color(double frac, double warn_at, double bad_at);

}  // namespace lcdhat
