// Settings: /etc/lcdhat.conf (key = value), then a small state file that
// remembers what was changed from the on-screen menu (rotation, screen timeout,
// keep-awake).
#pragma once

#include <string>
#include <vector>

namespace lcdhat {

struct Config {
    int rotation = 0;          // 0, 90, 180, 270 (clockwise, applied in software)
    int dim_after = 90;        // seconds without input before dimming, 0 = never
    int off_after = 300;       // seconds without input before backlight off, 0 = never
    int dim_level = 50;        // brightness in percent while dimmed
    bool keep_awake = false;   // never dim or blank
    std::string theme = "high";  // "high" contrast or "soft" (see draw.cpp)
    std::vector<std::string> agents{"claude", "codex", "cursor-agent", "kimi", "muse", "junie"};
    bool weather = true;
    std::string weather_location;     // empty: located by IP address
    std::string weather_units = "auto";  // auto, metric, imperial
    int weather_refresh = 30;         // minutes
    bool wake_on_agent_done = true;   // light the screen when a Claude session goes idle
    std::vector<std::string> services{"tailscaled"};  // restartable from the menu
    std::string drm_driver = "panel-mipi-dbi";
    std::string font = "DejaVu Sans";
    std::string claude_dir;           // default ~/.claude
    bool keyboard = false;            // also accept arrows/Enter/F1-F3 from keyboards

    std::string config_path;
    std::string state_path;

    bool load(const std::string &path, std::string &err);
    void load_state();
    void save_state() const;
};

}  // namespace lcdhat
