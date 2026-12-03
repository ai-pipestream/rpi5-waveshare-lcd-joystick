#include "config.hpp"

#include "util.hpp"

#include <sys/stat.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>

namespace lcdhat {
namespace {

std::map<std::string, std::string> parse_kv(const std::string &text) {
    std::map<std::string, std::string> kv;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = nl == std::string::npos ? text.size() + 1 : nl + 1;
        size_t hash = line.find('#');
        if (hash != std::string::npos) line = line.substr(0, hash);
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(line.substr(0, eq));
        std::string v = trim(line.substr(eq + 1));
        if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
        if (!k.empty()) kv[k] = v;
    }
    return kv;
}

bool to_bool(const std::string &v) {
    std::string l = lower(v);
    return l == "1" || l == "yes" || l == "true" || l == "on";
}

int to_int(const std::string &v, int fallback) {
    char *end = nullptr;
    long n = std::strtol(v.c_str(), &end, 10);
    return end == v.c_str() ? fallback : (int)n;
}

int normalise_rotation(int r) {
    r = ((r % 360) + 360) % 360;
    return (r / 90) * 90;
}

void apply_settings(Config &c, const std::map<std::string, std::string> &kv) {
    for (const auto &[k, v] : kv) {
        if (k == "rotation") c.rotation = normalise_rotation(to_int(v, 0));
        else if (k == "dim_after") c.dim_after = to_int(v, c.dim_after);
        else if (k == "off_after") c.off_after = to_int(v, c.off_after);
        else if (k == "dim_level") c.dim_level = to_int(v, c.dim_level);
        else if (k == "keep_awake") c.keep_awake = to_bool(v);
        else if (k == "theme") c.theme = lower(v);
        else if (k == "agents") c.agents = split_ws(v);
        else if (k == "weather") c.weather = to_bool(v);
        else if (k == "weather_location") c.weather_location = v;
        else if (k == "weather_units") c.weather_units = lower(v);
        else if (k == "weather_refresh") c.weather_refresh = to_int(v, c.weather_refresh);
        else if (k == "wake_on_agent_done") c.wake_on_agent_done = to_bool(v);
        else if (k == "services") c.services = split_ws(v);
        else if (k == "drm_driver") c.drm_driver = v;
        else if (k == "font") c.font = v;
        else if (k == "claude_dir") c.claude_dir = v;
        else if (k == "keyboard") c.keyboard = to_bool(v);
        else std::fprintf(stderr, "lcdhat: ignoring unknown setting '%s'\n", k.c_str());
    }
    if (c.dim_level < 5) c.dim_level = 5;
    if (c.dim_level > 100) c.dim_level = 100;
    if (c.weather_refresh < 5) c.weather_refresh = 5;
}

}  // namespace

bool Config::load(const std::string &path, std::string &err) {
    config_path = path;
    std::string text;
    if (!path.empty()) {
        if (!read_file(path, text)) {
            err = "cannot read " + path + " (using defaults)";
        } else {
            apply_settings(*this, parse_kv(text));
        }
    }
    if (claude_dir.empty()) claude_dir = home_dir() + "/.claude";

    // systemd's StateDirectory= sets $STATE_DIRECTORY; otherwise ~/.local/state.
    const char *sd = std::getenv("STATE_DIRECTORY");
    std::string dir = (sd && *sd) ? std::string(sd) : home_dir() + "/.local/state/lcdhat";
    size_t colon = dir.find(':');  // several directories are ':'-separated
    if (colon != std::string::npos) dir = dir.substr(0, colon);
    state_path = dir + "/state";
    return err.empty();
}

void Config::load_state() {
    std::string text;
    if (!read_file(state_path, text)) return;
    auto kv = parse_kv(text);
    std::map<std::string, std::string> allowed;
    for (const char *k : {"rotation", "dim_after", "off_after", "keep_awake", "theme"})
        if (kv.count(k)) allowed[k] = kv[k];
    apply_settings(*this, allowed);
}

void Config::save_state() const {
    std::string dir = state_path.substr(0, state_path.rfind('/'));
    // mkdir -p for the ~/.local/state fallback
    for (size_t i = 1; i <= dir.size(); ++i)
        if (i == dir.size() || dir[i] == '/') mkdir(dir.substr(0, i).c_str(), 0755);
    std::string tmp = state_path + ".tmp";
    std::ofstream out(tmp);
    if (!out) return;
    out << "# written by lcdhat from the on-screen menu; overrides " << config_path << "\n"
        << "rotation = " << rotation << "\n"
        << "dim_after = " << dim_after << "\n"
        << "off_after = " << off_after << "\n"
        << "keep_awake = " << (keep_awake ? "yes" : "no") << "\n"
        << "theme = " << theme << "\n";
    out.close();
    std::rename(tmp.c_str(), state_path.c_str());
}

}  // namespace lcdhat
