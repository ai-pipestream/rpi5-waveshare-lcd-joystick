#include "background.hpp"

#include "util.hpp"

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <map>
#include <sstream>

namespace lcdhat {
namespace {

using nlohmann::json;

std::string jstr(const json &j, const char *key) {
    if (!j.is_object() || !j.contains(key)) return "";
    const json &v = j[key];
    if (v.is_string()) return v.get<std::string>();
    if (v.is_array() && !v.empty() && v[0].is_object() && v[0].contains("value") && v[0]["value"].is_string())
        return trim(v[0]["value"].get<std::string>());  // wttr.in's [{"value": "..."}]
    if (v.is_number()) return std::to_string(v.get<long long>());
    return "";
}

int jint(const json &j, const char *key) { return std::atoi(jstr(j, key).c_str()); }

size_t curl_append(char *ptr, size_t size, size_t nmemb, void *userdata) {
    auto *s = static_cast<std::string *>(userdata);
    if (s->size() < (4u << 20)) s->append(ptr, size * nmemb);
    return size * nmemb;
}

std::string url_escape(const std::string &s) {
    std::string out;
    char buf[4];
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == ',') {
            out += (char)c;
        } else if (c == ' ') {
            out += '+';
        } else {
            std::snprintf(buf, sizeof buf, "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

}  // namespace

void Background::start(const Settings &s, int wake_fd) {
    s_ = s;
    wake_fd_ = wake_fd;
    thread_ = std::thread([this] { loop(); });
    job_thread_ = std::thread([this] { job_loop(); });
}

void Background::stop() {
    {
        std::lock_guard<std::mutex> lk(m_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    if (job_thread_.joinable()) job_thread_.join();
}

// Actions run on their own thread so a slow weather fetch never delays a reboot.
void Background::job_loop() {
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lk(m_);
            cv_.wait(lk, [this] { return stop_ || !jobs_.empty(); });
            if (stop_) return;
            job = jobs_.front();
            jobs_.pop_front();
        }
        auto r = run_capture(job.argv, 60000);
        JobResult jr;
        jr.ok = r.status == 0;
        std::string detail = trim(r.out);
        size_t nl = detail.find('\n');
        if (nl != std::string::npos) detail = detail.substr(0, nl);
        if (detail.size() > 80) detail = detail.substr(0, 80);
        jr.text = jr.ok ? job.ok_text : job.fail_text + (detail.empty() ? "" : ": " + detail);
        {
            std::lock_guard<std::mutex> lk(m_);
            results_.push_back(jr);
            ts_now_ = true;  // a service may have changed state
        }
        cv_.notify_all();
        wake();
    }
}

void Background::wake() {
    if (wake_fd_ >= 0) {
        uint64_t one = 1;
        ssize_t r = write(wake_fd_, &one, sizeof one);
        (void)r;
    }
}

BgSnapshot Background::snapshot() {
    std::lock_guard<std::mutex> lk(m_);
    return data_;
}

void Background::refresh_weather() {
    {
        std::lock_guard<std::mutex> lk(m_);
        weather_now_ = true;
    }
    cv_.notify_all();
}

void Background::refresh_tailscale() {
    {
        std::lock_guard<std::mutex> lk(m_);
        ts_now_ = true;
    }
    cv_.notify_all();
}

void Background::run_job(const std::vector<std::string> &argv, const std::string &ok_text,
                         const std::string &fail_text) {
    {
        std::lock_guard<std::mutex> lk(m_);
        jobs_.push_back({argv, ok_text, fail_text});
    }
    cv_.notify_all();
}

std::vector<JobResult> Background::take_results() {
    std::lock_guard<std::mutex> lk(m_);
    std::vector<JobResult> v;
    v.swap(results_);
    return v;
}

void Background::loop() {
    int64_t next_tmux = 0, next_ts = 0, next_thr = 0, next_weather = 0;
    {
        auto r = run_capture({"vcgencmd", "bootloader_version"}, 3000);
        std::string date = r.status == 0 ? trim(r.out.substr(0, r.out.find('\n'))) : "";
        std::lock_guard<std::mutex> lk(m_);
        data_.bootloader = date;
    }
    for (;;) {
        int64_t now = now_ms();
        bool weather_forced = false, ts_forced = false;
        {
            std::lock_guard<std::mutex> lk(m_);
            if (stop_) return;
            weather_forced = weather_now_;
            ts_forced = ts_now_;
            weather_now_ = ts_now_ = false;
        }
        if (now >= next_tmux) {
            poll_tmux();
            next_tmux = now + 3000;
        }
        if (now >= next_ts || ts_forced) {
            poll_tailscale();
            next_ts = now + 10000;
        }
        if (now >= next_thr || ts_forced) {
            poll_throttled();
            poll_services();
            next_thr = now + 10000;
        }
        if (s_.weather && (now >= next_weather || weather_forced)) {
            poll_weather();
            bool ok;
            {
                std::lock_guard<std::mutex> lk(m_);
                ok = data_.weather.ok;
            }
            next_weather = now_ms() + (ok ? (int64_t)s_.refresh_min * 60000 : 120000);
        }
        wake();

        std::unique_lock<std::mutex> lk(m_);
        cv_.wait_for(lk, std::chrono::milliseconds(1000), [this] { return stop_ || weather_now_ || ts_now_; });
        if (stop_) return;
    }
}

void Background::poll_tmux() {
    const std::string sep = "\x1f";
    std::string fmt = "#{session_name}" + sep + "#{window_index}.#{pane_index}" + sep + "#{pane_pid}" + sep +
                      "#{pane_current_command}" + sep + "#{pane_current_path}" + sep + "#{pane_title}" + sep +
                      "#{session_attached}";
    auto r = run_capture({"tmux", "list-panes", "-a", "-F", fmt}, 3000);
    std::vector<TmuxPane> panes;
    bool running = r.status == 0;
    if (running) {
        std::istringstream in(r.out);
        std::string line;
        while (std::getline(in, line)) {
            std::vector<std::string> f;
            size_t pos = 0;
            for (;;) {
                size_t n = line.find(sep, pos);
                f.push_back(line.substr(pos, n == std::string::npos ? std::string::npos : n - pos));
                if (n == std::string::npos) break;
                pos = n + sep.size();
            }
            if (f.size() < 7) continue;
            TmuxPane p;
            p.session = f[0];
            p.target = f[0] + ":" + f[1];
            p.pane_pid = std::atoi(f[2].c_str());
            p.command = f[3];
            p.path = f[4];
            p.title = f[5];
            p.attached = f[6] != "0";
            panes.push_back(p);
        }
    }
    std::lock_guard<std::mutex> lk(m_);
    data_.panes = panes;
    data_.tmux_running = running;
}

void Background::poll_tailscale() {
    Tailscale ts;
    ts.installed = access("/usr/bin/tailscale", X_OK) == 0 || access("/usr/sbin/tailscale", X_OK) == 0;
    if (ts.installed) {
        auto r = run_capture({"tailscale", "status", "--json"}, 5000, 8 << 20);
        try {
            auto j = json::parse(r.out.substr(std::min(r.out.size(), r.out.find('{'))));
            ts.ok = true;
            ts.state = j.value("BackendState", "");
            if (j.contains("Self") && j["Self"].is_object()) {
                const json &self = j["Self"];
                ts.online = self.value("Online", false);
                ts.dns_name = self.value("DNSName", "");
                if (!ts.dns_name.empty() && ts.dns_name.back() == '.') ts.dns_name.pop_back();
                if (self.contains("TailscaleIPs") && self["TailscaleIPs"].is_array())
                    for (const auto &ip : self["TailscaleIPs"])
                        if (ip.is_string() && ip.get<std::string>().find(':') == std::string::npos)
                            ts.ip4 = ip.get<std::string>();
            }
            if (j.contains("Peer") && j["Peer"].is_object()) {
                for (const auto &[key, p] : j["Peer"].items()) {
                    TsPeer peer;
                    peer.name = p.value("HostName", "");
                    std::string dns = p.value("DNSName", "");
                    if (!dns.empty()) peer.name = dns.substr(0, dns.find('.'));
                    peer.os = p.value("OS", "");
                    peer.online = p.value("Online", false);
                    peer.exit_node = p.value("ExitNode", false);
                    peer.last_seen = p.value("LastSeen", "");
                    if (p.contains("TailscaleIPs") && p["TailscaleIPs"].is_array() && !p["TailscaleIPs"].empty() &&
                        p["TailscaleIPs"][0].is_string())
                        peer.ip = p["TailscaleIPs"][0].get<std::string>();
                    if (peer.exit_node) ts.exit_node = peer.name;
                    ts.peers_total++;
                    if (peer.online) ts.peers_online++;
                    ts.peers.push_back(peer);
                }
                std::sort(ts.peers.begin(), ts.peers.end(), [](const TsPeer &a, const TsPeer &b) {
                    if (a.online != b.online) return a.online;
                    return a.name < b.name;
                });
            }
        } catch (...) {
            ts.ok = false;
            std::string first = trim(r.out.substr(0, r.out.find('\n')));
            ts.err = r.timed_out ? "tailscale status timed out" : (first.empty() ? "tailscale status failed" : first);
        }
    }
    std::lock_guard<std::mutex> lk(m_);
    data_.ts = ts;
}

void Background::poll_throttled() {
    auto r = run_capture({"vcgencmd", "get_throttled"}, 3000);
    std::string v;
    size_t eq = r.out.find('=');
    if (r.status == 0 && eq != std::string::npos) v = trim(r.out.substr(eq + 1));
    std::lock_guard<std::mutex> lk(m_);
    data_.throttled = v;
}

std::vector<std::string> Background::user_systemctl() {
    return {"env", "XDG_RUNTIME_DIR=/run/user/" + std::to_string(getuid()), "systemctl", "--user"};
}

void Background::poll_services() {
    std::vector<std::string> sys, user;
    for (const auto &s : s_.services) (starts_with(s, "user:") ? user : sys).push_back(s);
    std::map<std::string, std::string> state;
    auto query = [&](const std::vector<std::string> &names, bool is_user) {
        if (names.empty()) return;
        std::vector<std::string> argv = is_user ? user_systemctl() : std::vector<std::string>{"systemctl"};
        argv.push_back("is-active");
        for (const auto &n : names) argv.push_back(is_user ? n.substr(5) : n);
        auto r = run_capture(argv, 4000);
        std::istringstream in(r.out);
        std::string line;
        for (const auto &n : names) state[n] = std::getline(in, line) ? trim(line) : "unknown";
    };
    query(sys, false);
    query(user, true);
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto &s : s_.services) out.push_back({s, state.count(s) ? state[s] : "unknown"});
    std::lock_guard<std::mutex> lk(m_);
    data_.services = out;
}

void Background::poll_weather() {
    std::string url = "https://wttr.in/" + url_escape(s_.location) + "?format=j1";
    std::string body;
    Weather w;
    CURL *c = curl_easy_init();
    if (!c) return;
    char errbuf[CURL_ERROR_SIZE] = {};
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curl_append);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "lcdhat/1.0 (+https://github.com/ai-pipestream/rpi5-waveshare-lcd-joystick)");
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, errbuf);
    CURLcode rc = curl_easy_perform(c);
    long http = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
    curl_easy_cleanup(c);

    Weather old;
    {
        std::lock_guard<std::mutex> lk(m_);
        old = data_.weather;
    }
    if (rc != CURLE_OK || http != 200) {
        w = old;  // keep showing the last good report
        w.ok = old.ok;
        w.err = rc != CURLE_OK ? std::string(errbuf[0] ? errbuf : curl_easy_strerror(rc))
                               : "wttr.in HTTP " + std::to_string(http);
    } else {
        try {
            auto j = json::parse(body);
            const json &cur = j.at("current_condition").at(0);
            const json &area = j.at("nearest_area").at(0);
            w.area = jstr(area, "areaName");
            w.region = jstr(area, "region");
            w.country = jstr(area, "country");
            if (s_.units == "imperial") w.imperial = true;
            else if (s_.units == "metric") w.imperial = false;
            else w.imperial = w.country.find("United States") != std::string::npos || w.country == "Liberia" ||
                              w.country == "Myanmar";
            w.temp = jint(cur, w.imperial ? "temp_F" : "temp_C");
            w.feels = jint(cur, w.imperial ? "FeelsLikeF" : "FeelsLikeC");
            w.humidity = jint(cur, "humidity");
            w.wind = jint(cur, w.imperial ? "windspeedMiles" : "windspeedKmph");
            w.wind_dir = jstr(cur, "winddir16Point");
            w.code = jint(cur, "weatherCode");
            w.uv = jint(cur, "uvIndex");
            w.desc = jstr(cur, "weatherDesc");
            for (const auto &d : j.at("weather")) {
                WeatherDay wd;
                wd.date = jstr(d, "date");
                wd.hi = jint(d, w.imperial ? "maxtempF" : "maxtempC");
                wd.lo = jint(d, w.imperial ? "mintempF" : "mintempC");
                if (d.contains("hourly") && d["hourly"].is_array() && !d["hourly"].empty()) {
                    const json &h = d["hourly"];
                    const json &noon = h[std::min<size_t>(4, h.size() - 1)];
                    wd.code = jint(noon, "weatherCode");
                    wd.desc = jstr(noon, "weatherDesc");
                    for (const auto &hr : h) wd.rain = std::max(wd.rain, jint(hr, "chanceofrain"));
                }
                if (w.days.empty() && d.contains("astronomy") && d["astronomy"].is_array() && !d["astronomy"].empty()) {
                    w.sunrise = jstr(d["astronomy"][0], "sunrise");
                    w.sunset = jstr(d["astronomy"][0], "sunset");
                }
                w.days.push_back(wd);
            }
            w.ok = true;
            w.fetched_wall_ms = wall_ms();
        } catch (const std::exception &e) {
            w = old;
            w.err = std::string("bad weather data: ") + e.what();
        }
    }
    std::lock_guard<std::mutex> lk(m_);
    data_.weather = w;
}

}  // namespace lcdhat
