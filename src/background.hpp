// Everything slow or external runs on one worker thread so a hung command can
// never freeze the panel: tmux list-panes (3 s), tailscale status --json (10 s),
// vcgencmd get_throttled (10 s), the weather (wttr.in, every N minutes) and
// actions such as "systemctl restart tailscaled".
#pragma once

#include "agents.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace lcdhat {

struct TsPeer {
    std::string name, os, ip, last_seen;
    bool online = false, exit_node = false;
};

struct Tailscale {
    bool installed = false, ok = false;
    std::string state, ip4, dns_name, err;
    bool online = false;
    int peers_online = 0, peers_total = 0;
    std::vector<TsPeer> peers;
    std::string exit_node;
};

struct WeatherDay {
    std::string date;  // YYYY-MM-DD
    int hi = 0, lo = 0, code = 0, rain = 0;
    std::string desc;
};

struct Weather {
    bool ok = false;
    std::string err;
    int64_t fetched_wall_ms = 0;
    bool imperial = false;
    std::string area, region, country;
    int temp = 0, feels = 0, humidity = 0, wind = 0, code = 0, uv = 0;
    std::string desc, wind_dir, sunrise, sunset;
    std::vector<WeatherDay> days;
};

struct BgSnapshot {
    std::vector<TmuxPane> panes;
    bool tmux_running = false;
    Tailscale ts;
    std::string throttled;  // "0x0", "" if unknown
    // configured services and their systemctl is-active state ("user:x" = user unit)
    std::vector<std::pair<std::string, std::string>> services;
    Weather weather;
    std::string bootloader;
};

struct JobResult {
    std::string text;
    bool ok;
};

class Background {
public:
    struct Settings {
        bool weather = true;
        std::string location, units;
        int refresh_min = 30;
        std::vector<std::string> services;
    };
    void start(const Settings &s, int wake_fd);
    void stop();
    BgSnapshot snapshot();
    void refresh_weather();
    void refresh_tailscale();
    // Run a command off the UI thread; the outcome comes back through take_results().
    void run_job(const std::vector<std::string> &argv, const std::string &ok_text,
                 const std::string &fail_text);
    std::vector<JobResult> take_results();
    // argv prefix to reach the service user's systemd instance
    static std::vector<std::string> user_systemctl();

private:
    void loop();
    void job_loop();
    void poll_tmux();
    void poll_tailscale();
    void poll_throttled();
    void poll_services();
    void poll_weather();
    void wake();

    Settings s_;
    int wake_fd_ = -1;
    std::thread thread_, job_thread_;
    std::mutex m_;
    std::condition_variable cv_;
    bool stop_ = false, weather_now_ = false, ts_now_ = false;
    BgSnapshot data_;
    struct Job {
        std::vector<std::string> argv;
        std::string ok_text, fail_text;
    };
    std::deque<Job> jobs_;
    std::vector<JobResult> results_;
};

}  // namespace lcdhat
