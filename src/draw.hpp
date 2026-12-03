// Cairo + Pango drawing helpers sized for a 240x240 panel. All coordinates are
// pixels; text sizes are pixel heights, not points.
#pragma once

#include <cairo.h>
#include <pango/pangocairo.h>

#include <cstdint>
#include <deque>
#include <string>

namespace lcdhat {

// The palette lives in one table per theme (draw.cpp) and is switched at
// runtime with set_theme(). Everything draws with these names.
namespace col {
extern uint32_t bg, panel, raised, border;  // backgrounds, darkest first
extern uint32_t text, soft, dim, faint;      // text, brightest first
extern uint32_t accent, good, warn, bad, purple, cyan;
extern uint32_t bad_bg;                       // background of a destructive soft key
}  // namespace col

// "high" (default): true black, white text, saturated accents, bold type with
// full hinting. "soft": the original dark-grey look of ai-rpi-touch-kiosk.
bool set_theme(const std::string &name);  // false (and no change) if unknown
const std::string &theme_name();
const char *next_theme(const std::string &name);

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
