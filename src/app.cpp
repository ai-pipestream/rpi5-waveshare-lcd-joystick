#include "app.hpp"

#include "util.hpp"

#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace lcdhat {
namespace {

// Layout: content on the left, soft-key tabs in a column on the right next
// to the HAT's KEY1/KEY2/KEY3 (top to bottom).
constexpr int CX = 8;            // content left margin
constexpr int CR = 190;          // content right edge
constexpr int CWID = CR - CX;    // usable content width
constexpr int CY = 31;           // content top, below the header
constexpr int KEY_CY[3] = {30, 120, 210};
constexpr int HOLD_MS = 1500;    // hold KEY3 this long to confirm
constexpr int CONFIRM_TIMEOUT_MS = 20000;

TextStyle st(double px, uint32_t color = col::text, bool bold = false, Align a = Align::Left, int max_w = 0) {
    TextStyle s;
    s.px = px;
    s.color = color;
    s.bold = bold;
    s.align = a;
    s.max_w = max_w;
    return s;
}

std::string fmt(const char *f, double v) {
    char buf[64];
    std::snprintf(buf, sizeof buf, f, v);
    return buf;
}

std::string pct(double v) { return fmt(v >= 9.95 || v == 0 ? "%.0f%%" : "%.1f%%", v); }

std::string clock_text() {
    time_t t = time(nullptr);
    tm lt{};
    localtime_r(&t, &lt);
    char buf[16];
    strftime(buf, sizeof buf, "%H:%M", &lt);
    return buf;
}

std::string ago(int64_t wall) {
    if (wall <= 0) return "";
    return human_duration((double)(wall_ms() - wall) / 1000.0);
}

std::string weekday(const std::string &date, bool first) {
    if (first) return "Today";
    tm t{};
    if (!strptime(date.c_str(), "%Y-%m-%d", &t)) return date;
    t.tm_hour = 12;
    mktime(&t);
    char buf[8];
    strftime(buf, sizeof buf, "%a", &t);
    return buf;
}

int clock_minutes(const std::string &s) {  // "07:01 AM" -> 421
    int h = 0, m = 0;
    char ap[4] = {};
    if (std::sscanf(s.c_str(), "%d:%d %2s", &h, &m, ap) < 2) return -1;
    if ((ap[0] == 'P' || ap[0] == 'p') && h != 12) h += 12;
    if ((ap[0] == 'A' || ap[0] == 'a') && h == 12) h = 0;
    return h * 60 + m;
}

std::string seen_ago(const std::string &rfc3339) {
    if (rfc3339.empty() || starts_with(rfc3339, "0001")) return "";
    tm t{};
    if (!strptime(rfc3339.c_str(), "%Y-%m-%dT%H:%M:%S", &t)) return "";
    time_t when = timegm(&t);
    return human_duration(difftime(time(nullptr), when));
}

std::string user_name(uid_t uid) {
    if (passwd *pw = getpwuid(uid)) return pw->pw_name;
    return std::to_string(uid);
}

uint32_t state_color(const Agent &a) {
    if (a.busy) return col::good;
    if (a.state == "idle") return col::faint;
    return col::warn;  // a Claude status such as waiting for input
}

std::string short_path(const std::string &p) {
    std::string h = home_dir();
    if (!h.empty() && starts_with(p, h)) return "~" + p.substr(h.size());
    return p;
}

}  // namespace

// ---------------------------------------------------------------------------
// Setup and main loop
// ---------------------------------------------------------------------------

App::~App() {
    bg_.stop();
    if (surface_) cairo_surface_destroy(surface_);
    if (wake_fd_ >= 0) close(wake_fd_);
    if (sig_fd_ >= 0) close(sig_fd_);
}

bool App::init(bool headless, std::string &err) {
    headless_ = headless;

    // Block the signals we handle before any thread starts, then read them
    // through a signalfd in the poll loop.
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGHUP);
    sigaddset(&mask, SIGUSR1);
    sigprocmask(SIG_BLOCK, &mask, nullptr);
    signal(SIGPIPE, SIG_IGN);
    sig_fd_ = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    wake_fd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);

    sys_.init();
    agents_.configure(cfg_.agents, cfg_.claude_dir);

    if (!headless_) {
        if (!display_.open(cfg_.drm_driver, err)) return false;
        W = display_.width();
        H = display_.height();
        std::fprintf(stderr, "lcdhat: panel %s %dx%d\n", display_.card_path().c_str(), W, H);
        std::string ierr;
        if (!input_.start(ierr)) std::fprintf(stderr, "lcdhat: %s\n", ierr.c_str());
        std::fprintf(stderr, "lcdhat: inputs: %s\n", input_.describe().c_str());
    }
    surface_ = cairo_image_surface_create(CAIRO_FORMAT_RGB24, W, H);

    Background::Settings bs;
    bs.weather = cfg_.weather;
    bs.location = cfg_.weather_location;
    bs.units = cfg_.weather_units;
    bs.refresh_min = cfg_.weather_refresh;
    bs.services = cfg_.services;
    bg_.start(bs, wake_fd_);
    last_input_ = now_ms();
    return true;
}

int App::run() {
    int64_t next_sample = now_ms() + 1000, next_scan = now_ms();
    std::string shot = "/tmp/lcdhat-screen.png";
    if (const char *rd = std::getenv("RUNTIME_DIRECTORY")) shot = std::string(rd) + "/screen.png";

    for (;;) {
        std::vector<pollfd> pfds;
        pfds.push_back({sig_fd_, POLLIN, 0});
        pfds.push_back({wake_fd_, POLLIN, 0});
        for (int fd : input_.fds()) pfds.push_back({fd, POLLIN, 0});

        int64_t now = now_ms();
        bool animating = false;
        for (bool b : pressed_) animating |= b;
        if (!stack_.empty() && stack_.back().view == View::Confirm) animating = true;
        int64_t due = std::min(next_sample, next_scan);
        int timeout = (int)std::max<int64_t>(0, due - now);
        if (animating) timeout = std::min(timeout, 40);

        int n = poll(pfds.data(), pfds.size(), timeout);
        if (n < 0 && errno != EINTR) {
            std::perror("poll");
            return 1;
        }
        now = now_ms();
        for (const auto &p : pfds) {
            if (!p.revents) continue;
            if (p.fd == sig_fd_) {
                signalfd_siginfo si{};
                while (read(sig_fd_, &si, sizeof si) == (ssize_t)sizeof si) {
                    if (si.ssi_signo == SIGUSR1) {
                        snapshot(shot);
                    } else if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT) {
                        std::fprintf(stderr, "lcdhat: exiting on signal %u\n", si.ssi_signo);
                        return 0;
                    }
                }
            } else if (p.fd == wake_fd_) {
                uint64_t v;
                while (read(wake_fd_, &v, sizeof v) == (ssize_t)sizeof v) {
                }
                bgs_ = bg_.snapshot();
                dirty_ = true;
            } else {
                for (const auto &ev : input_.handle(p.fd)) on_key(ev.key, ev.down, now_ms());
            }
        }

        now = now_ms();
        if (now >= next_sample) {
            sys_.sample();
            while (next_sample <= now) next_sample += 1000;
            dirty_ = true;
        }
        if (now >= next_scan) {
            bgs_ = bg_.snapshot();
            agents_.scan(bgs_.panes);
            for (const auto &msg : agents_.take_finished()) {
                toast(msg, col::good, 15000);
                if (cfg_.wake_on_agent_done && !cfg_.keep_awake) {
                    last_input_ = now;
                    manual_off_ = false;
                }
            }
            next_scan = now + 2000;
            dirty_ = true;
        }
        for (const auto &r : bg_.take_results()) {
            if (!r.ok)
                while (!stack_.empty() && stack_.back().view == View::Message) stack_.pop_back();
            toast(r.text, r.ok ? col::good : col::bad, r.ok ? 5000 : 8000);
        }
        tick(now);
        if (dirty_) render();
    }
}

void App::tick(int64_t now) {
    // Joystick auto-repeat in lists and detail pages.
    if (!stack_.empty() && (stack_.back().view == View::List || stack_.back().view == View::Info)) {
        for (Key k : {Key::Up, Key::Down}) {
            int i = (int)k;
            if (pressed_[i] && !swallow_[i] && now - held_since_[i] > 450 && now - last_repeat_ > 110) {
                last_repeat_ = now;
                nav(k);
                last_input_ = now;
                dirty_ = true;
            }
        }
    }
    if (!stack_.empty() && stack_.back().view == View::Confirm) {
        Layer &l = stack_.back();
        if (l.hold_start && now - l.hold_start >= HOLD_MS) {
            auto action = l.action;
            stack_.pop_back();
            if (action) action();
            dirty_ = true;
        } else if (!l.hold_start && now - l.opened > CONFIRM_TIMEOUT_MS) {
            stack_.pop_back();
            toast("Cancelled", col::dim);
        }
        dirty_ = true;
    }
    if (toast_.until && now >= toast_.until) {
        toast_.until = 0;
        dirty_ = true;
    }
    update_power(now);
}

void App::update_power(int64_t now) {
    Power want = Power::On;
    bool busy_screen = !stack_.empty() && (stack_.back().view == View::Confirm || stack_.back().view == View::Message);
    if (manual_off_) {
        want = Power::Off;
    } else if (!cfg_.keep_awake && !busy_screen) {
        int64_t idle = now - last_input_;
        if (cfg_.off_after > 0 && idle >= (int64_t)cfg_.off_after * 1000) want = Power::Off;
        else if (cfg_.dim_after > 0 && idle >= (int64_t)cfg_.dim_after * 1000) want = Power::Dim;
    }
    if (want == power_) return;
    if (!headless_) {
        std::string err;
        if (!display_.set_power(want != Power::Off, err)) {
            if (err != last_error_) std::fprintf(stderr, "lcdhat: %s\n", err.c_str());
            last_error_ = err;
            return;
        }
    }
    if (want == Power::Off) stack_.clear();  // wake up on the tiles, never in a half-done action
    power_ = want;
    dirty_ = true;
}

void App::toast(const std::string &text, uint32_t color, int ms) {
    toast_.text = text;
    toast_.color = color;
    toast_.until = now_ms() + ms;
    dirty_ = true;
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------

App::Tile App::tile() const {
    static const Tile grid[3][3] = {
        {Tile::Weather, Tile::Tasks, Tile::Network},
        {Tile::Agents, Tile::Overview, Tile::Health},
        {Tile::Storage, Tile::Memory, Tile::System},
    };
    return grid[tr_][tc_];
}

std::string App::tile_name(Tile t) const {
    switch (t) {
        case Tile::Overview: return sys_.hostname.empty() ? "OVERVIEW" : sys_.hostname;
        case Tile::Agents: return "AGENTS";
        case Tile::Tasks: return "TASKS";
        case Tile::Health: return "CPU & TEMP";
        case Tile::Memory: return "MEMORY";
        case Tile::Storage: return "STORAGE";
        case Tile::Network: return "NETWORK";
        case Tile::Weather: return "WEATHER";
        case Tile::System: return "SYSTEM";
    }
    return "";
}

void App::on_key(Key k, bool down, int64_t now) {
    int i = (int)k;
    dirty_ = true;
    if (!down) {
        pressed_[i] = false;
        held_since_[i] = 0;
        if (swallow_[i]) {
            swallow_[i] = false;
            return;
        }
        if (k == Key::K3 && !stack_.empty() && stack_.back().view == View::Confirm) stack_.back().hold_start = 0;
        return;
    }
    pressed_[i] = true;
    held_since_[i] = now;
    last_repeat_ = now;
    bool was_off = power_ == Power::Off || manual_off_;
    last_input_ = now;
    if (was_off) {
        // The press that wakes the screen does nothing else.
        manual_off_ = false;
        swallow_[i] = true;
        update_power(now);
        return;
    }
    update_power(now);
    nav(k);
}

// One key press (or auto-repeat) in the current view.
void App::nav(Key k) {
    if (stack_.empty()) {
        switch (k) {
            case Key::Up: tr_ = (tr_ + 2) % 3; break;
            case Key::Down: tr_ = (tr_ + 1) % 3; break;
            case Key::Left: tc_ = (tc_ + 2) % 3; break;
            case Key::Right: tc_ = (tc_ + 1) % 3; break;
            case Key::Press:
            case Key::K2: tile_action(); break;
            case Key::K1: open_list(ListId::Menu); break;
            case Key::K3:
                manual_off_ = true;
                update_power(now_ms());
                break;
        }
        return;
    }
    View view = stack_.back().view;
    if (view == View::List) {
        ListId id = stack_.back().list;
        auto its = items(id);
        Layer &l = stack_.back();
        int sel = std::clamp(l.sel, 0, std::max(0, (int)its.size() - 1));
        for (size_t j = 0; j < its.size(); ++j)
            if (its[j].id == l.sel_id) sel = (int)j;
        switch (k) {
            case Key::Up:
            case Key::Down: {
                int ns = std::clamp(sel + (k == Key::Up ? -1 : 1), 0, std::max(0, (int)its.size() - 1));
                l.sel = ns;
                l.sel_id = its.empty() ? "" : its[ns].id;
                break;
            }
            case Key::Left:
            case Key::K1: stack_.pop_back(); break;
            case Key::Right:
            case Key::Press:
            case Key::K2:
                if (!its.empty()) {
                    Item it = its[sel];
                    if (id == ListId::Menu || id == ListId::Power) activate(it, id);
                    else open_info(it, id);
                }
                break;
            case Key::K3:
                if (!its.empty() && its[sel].pid > 0) stop_process(its[sel].pid, its[sel].title);
                else stack_.clear();
                break;
        }
        return;
    }
    if (view == View::Info) {
        Layer &l = stack_.back();
        switch (k) {
            case Key::Up: l.scroll = std::max(0, l.scroll - 1); break;
            case Key::Down: l.scroll++; break;  // clamped while drawing
            case Key::Left:
            case Key::Press:
            case Key::K1: stack_.pop_back(); break;
            case Key::K3:
                if (l.stop_pid > 0) stop_process(l.stop_pid, l.stop_name);
                else stack_.clear();
                break;
            default: break;
        }
        return;
    }
    if (view == View::Confirm) {
        Layer &l = stack_.back();
        if (k == Key::K3) l.hold_start = now_ms();
        else if (k == Key::K1 || k == Key::Left) {
            stack_.pop_back();
            toast("Cancelled", col::dim);
        }
        return;
    }
    if (view == View::Message && k == Key::K1) stack_.pop_back();
}

// ---------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------

void App::tile_action() {
    switch (tile()) {
        case Tile::Overview: open_list(ListId::Tasks); break;
        case Tile::Agents: open_list(ListId::Agents); break;
        case Tile::Tasks: open_list(ListId::Tasks); break;
        case Tile::Health: open_list(ListId::TopCpu); break;
        case Tile::Memory: open_list(ListId::TopMem); break;
        case Tile::Storage: open_list(ListId::Disks); break;
        case Tile::Network:
            if (bgs_.ts.installed) open_list(ListId::Peers);
            else toast("Tailscale is not installed", col::dim);
            break;
        case Tile::Weather:
            if (cfg_.weather) {
                bg_.refresh_weather();
                toast("Updating weather...", col::accent, 2500);
            } else {
                toast("Weather is off in lcdhat.conf", col::dim);
            }
            break;
        case Tile::System: open_list(ListId::Power); break;
    }
}

void App::open_list(ListId id) {
    Layer l;
    l.view = View::List;
    l.list = id;
    stack_.push_back(l);
}

std::string App::list_title(ListId id) const {
    switch (id) {
        case ListId::Menu: return "MENU";
        case ListId::Power: return "POWER";
        case ListId::Agents: return "AGENTS";
        case ListId::Tasks: return "TASKS";
        case ListId::TopCpu: return "TOP CPU";
        case ListId::TopMem: return "TOP MEMORY";
        case ListId::Disks: return "DISKS";
        case ListId::Peers: return "TAILSCALE";
    }
    return "";
}

std::vector<App::Item> App::items(ListId id) {
    std::vector<Item> v;
    uid_t me = getuid();
    switch (id) {
        case ListId::Menu: {
            v.push_back({"keep_awake", "Keep screen on", "never dim or blank", cfg_.keep_awake ? "On" : "Off"});
            std::string t = cfg_.off_after == 0 ? "Never" : std::to_string(cfg_.off_after / 60) + " min";
            if (cfg_.off_after > 0 && cfg_.off_after < 60) t = std::to_string(cfg_.off_after) + " s";
            v.push_back({"timeout", "Screen off after", "idle time before backlight off", t});
            v.push_back({"theme", "Contrast", "high: white on black; soft: greys",
                         cfg_.theme == "high" ? "High" : "Soft"});
            v.push_back({"rotate", "Rotate screen", "if the picture is sideways", std::to_string(cfg_.rotation) + "°"});
            v.push_back({"power", "Power & services", "reboot, shut down, restart", "›"});
            v.push_back({"about", "About this panel", std::string("lcdhat ") + VERSION, "›"});
            break;
        }
        case ListId::Power: {
            for (const auto &s : cfg_.services) {
                bool user = starts_with(s, "user:");
                std::string name = user ? s.substr(5) : s;
                std::string state = "?";
                for (const auto &[n, st] : bgs_.services)
                    if (n == s) state = st;
                Item it{"restart:" + s, "Restart " + name,
                        std::string(user ? "systemctl --user restart " : "systemctl restart ") + name, state};
                it.right_color = state == "active" ? col::good : col::warn;
                v.push_back(it);
            }
            Item r{"reboot", "Reboot", sys_.hostname, ""};
            r.title_color = col::warn;
            v.push_back(r);
            Item o{"poweroff", "Shut down", "needs a power cycle to start", ""};
            o.title_color = col::bad;
            v.push_back(o);
            break;
        }
        case ListId::Agents:
            for (const auto &a : agents_.agents()) {
                Item it;
                it.id = std::to_string(a.pid);
                it.title = a.kind;
                it.sub = a.label.empty() ? a.state : a.label;
                it.right = pct(a.cpu);
                it.dot = state_color(a);
                if (a.mine) it.pid = a.pid;
                v.push_back(it);
            }
            break;
        case ListId::Tasks: {
            std::vector<std::string> covered;
            for (const auto &a : agents_.agents()) {
                Item it;
                it.id = std::to_string(a.pid);
                it.title = a.label.empty() ? a.kind : a.label;
                it.sub = a.kind + " · " + a.state + " " + ago(a.state_since_ms) +
                         (a.tool.empty() ? "" : " · " + a.tool);
                it.dot = state_color(a);
                v.push_back(it);
                if (!a.tmux.empty()) covered.push_back(a.tmux);
            }
            for (const auto &pn : bgs_.panes) {
                if (std::find(covered.begin(), covered.end(), pn.target) != covered.end()) continue;
                Item it;
                it.id = "pane:" + pn.target;
                std::string title = trim(pn.title);
                it.title = (title.empty() || title == sys_.hostname) ? pn.command : title;
                it.sub = "tmux " + pn.target + " · " + pn.command;
                it.dot = col::faint;
                v.push_back(it);
            }
            break;
        }
        case ListId::TopCpu:
        case ListId::TopMem:
            for (const Proc *p : agents_.top(id == ListId::TopMem, 25)) {
                Item it;
                it.id = std::to_string(p->pid);
                it.title = p->comm;
                it.sub = "pid " + std::to_string(p->pid) + " · " + user_name(p->uid);
                it.right = id == ListId::TopMem ? human_bytes(p->rss_kb * 1024.0) : pct(p->cpu);
                if (p->uid == me && p->pid != getpid()) it.pid = p->pid;
                v.push_back(it);
            }
            break;
        case ListId::Disks:
            for (const auto &f : sys_.filesystems) {
                Item it;
                it.id = f.mount;
                it.title = f.mount;
                it.sub = human_bytes(f.used) + " of " + human_bytes(f.size) + " · " + f.fstype;
                it.right = pct(100 * f.frac());
                it.right_color = level_color(f.frac(), 0.8, 0.9) == col::accent ? col::soft : level_color(f.frac(), 0.8, 0.9);
                v.push_back(it);
            }
            break;
        case ListId::Peers:
            for (const auto &p : bgs_.ts.peers) {
                Item it;
                it.id = p.name;
                it.title = p.name;
                it.sub = p.ip + (p.os.empty() ? "" : " · " + p.os) + (p.exit_node ? " · exit" : "");
                it.dot = p.online ? col::good : col::faint;
                it.title_color = p.online ? col::text : col::dim;
                it.right = p.online ? "" : seen_ago(p.last_seen);
                it.right_color = col::faint;
                v.push_back(it);
            }
            break;
    }
    return v;
}

void App::open_info(const Item &it, ListId from) {
    Layer l;
    l.view = View::Info;
    l.title = it.title;
    auto &L = l.lines;
    if (from == ListId::Agents || from == ListId::Tasks) {
        const Agent *a = nullptr;
        for (const auto &x : agents_.agents())
            if (std::to_string(x.pid) == it.id) a = &x;
        if (a) {
            l.title = a->kind;
            if (!a->claude_session.empty()) L.push_back({"Session", a->claude_session});
            else if (!a->label.empty()) L.push_back({"Working on", a->label});
            L.push_back({"State", a->state + " for " + ago(a->state_since_ms)});
            if (!a->tool.empty()) L.push_back({"Running", a->tool});
            if (!a->cwd.empty()) L.push_back({"Directory", short_path(a->cwd)});
            if (!a->tmux.empty()) L.push_back({"tmux", a->tmux + (a->pane_title.empty() ? "" : "  " + a->pane_title)});
            L.push_back({"CPU / memory", pct(a->cpu) + " · " + human_bytes(a->rss_kb * 1024.0) + " (with children)"});
            L.push_back({"Up", human_duration(a->age_s)});
            L.push_back({"PID", std::to_string(a->pid)});
            L.push_back({"Command", a->args});
            if (a->mine) {
                l.stop_pid = a->pid;
                l.stop_name = a->kind;
            }
        } else if (starts_with(it.id, "pane:")) {
            for (const auto &pn : bgs_.panes) {
                if ("pane:" + pn.target != it.id) continue;
                l.title = "tmux " + pn.session;
                L.push_back({"Pane", pn.target + (pn.attached ? " (attached)" : "")});
                L.push_back({"Command", pn.command});
                L.push_back({"Title", pn.title});
                L.push_back({"Directory", short_path(pn.path)});
                L.push_back({"Shell PID", std::to_string(pn.pane_pid)});
            }
        } else {
            L.push_back({"Gone", "this process has exited"});
        }
    } else if (from == ListId::TopCpu || from == ListId::TopMem) {
        auto pi = agents_.procs().find(std::atoi(it.id.c_str()));
        if (pi != agents_.procs().end()) {
            const Proc &p = pi->second;
            L.push_back({"PID / parent", std::to_string(p.pid) + " / " + std::to_string(p.ppid)});
            L.push_back({"User", user_name(p.uid)});
            L.push_back({"CPU", pct(p.cpu) + " of one core"});
            L.push_back({"Memory", human_bytes(p.rss_kb * 1024.0) + " resident"});
            std::string cwd = agents_.cwd_of(p.pid);
            if (!cwd.empty()) L.push_back({"Directory", short_path(cwd)});
            L.push_back({"Command", p.args.empty() ? "[" + p.comm + "]" : p.args});
            if (it.pid > 0) {
                l.stop_pid = p.pid;
                l.stop_name = p.comm;
            }
        } else {
            L.push_back({"Gone", "this process has exited"});
        }
    } else if (from == ListId::Disks) {
        for (const auto &f : sys_.filesystems) {
            if (f.mount != it.id) continue;
            L.push_back({"Device", f.device});
            L.push_back({"Type", f.fstype});
            L.push_back({"Size", human_bytes(f.size)});
            L.push_back({"Used", human_bytes(f.used) + " (" + pct(100 * f.frac()) + ")"});
            L.push_back({"Free", human_bytes(f.avail)});
            if (f.mount == "/" && !sys_.disk_model.empty()) {
                L.push_back({"Disk", sys_.disk_model + " " + human_bytes(sys_.disk_size)});
                if (sys_.nvme_temp_c > 0) L.push_back({"NVMe temp", fmt("%.0f°C", sys_.nvme_temp_c)});
            }
        }
    } else if (from == ListId::Peers) {
        for (const auto &p : bgs_.ts.peers) {
            if (p.name != it.id) continue;
            L.push_back({"Status", p.online ? "online" : "offline, seen " + seen_ago(p.last_seen) + " ago"});
            L.push_back({"Address", p.ip});
            if (!p.os.empty()) L.push_back({"OS", p.os});
            if (p.exit_node) L.push_back({"Exit node", "in use"});
        }
    }
    stack_.push_back(l);
}

void App::activate(const Item &it, ListId from) {
    if (from == ListId::Menu) {
        if (it.id == "keep_awake") {
            cfg_.keep_awake = !cfg_.keep_awake;
            cfg_.save_state();
            toast(cfg_.keep_awake ? "Screen stays on" : "Screen dims when idle", col::accent);
        } else if (it.id == "timeout") {
            static const int steps[] = {60, 300, 900, 3600, 0};
            int next = steps[0];
            for (size_t i = 0; i < 5; ++i)
                if (steps[i] == cfg_.off_after) next = steps[(i + 1) % 5];
            cfg_.off_after = next;
            cfg_.save_state();
        } else if (it.id == "theme") {
            cfg_.theme = next_theme(cfg_.theme);
            set_theme(cfg_.theme);
            cfg_.save_state();
        } else if (it.id == "rotate") {
            cfg_.rotation = (cfg_.rotation + 90) % 360;
            cfg_.save_state();
        } else if (it.id == "power") {
            open_list(ListId::Power);
        } else if (it.id == "about") {
            Layer l;
            l.view = View::Info;
            l.title = "ABOUT";
            l.lines = {
                {"lcdhat", std::string(VERSION) + "  github.com/ai-pipestream/rpi5-waveshare-lcd-joystick"},
                {"Panel", headless_ ? "headless" : display_.card_path() + " " + std::to_string(W) + "x" + std::to_string(H)},
                {"Rotation", std::to_string(cfg_.rotation) + "°"},
                {"Bootloader", bgs_.bootloader.empty() ? "unknown" : bgs_.bootloader},
                {"Inputs", input_.describe()},
                {"Config", cfg_.config_path},
                {"State", cfg_.state_path},
                {"Weather", cfg_.weather ? (cfg_.weather_location.empty() ? "wttr.in, located by IP" : "wttr.in, " + cfg_.weather_location) : "off"},
                {"Agents", [&] {
                     std::string s;
                     for (const auto &a : cfg_.agents) s += (s.empty() ? "" : " ") + a;
                     return s;
                 }()},
            };
            stack_.push_back(l);
        }
        return;
    }
    if (from == ListId::Power) {
        if (starts_with(it.id, "restart:")) {
            std::string svc = it.id.substr(8);
            bool user = starts_with(svc, "user:");
            std::string name = user ? svc.substr(5) : svc;
            confirm("Restart " + name + "?", std::string("Runs systemctl ") + (user ? "--user " : "") + "restart " + name + ".",
                    "HOLD", [this, user, name] {
                        if (user) {
                            auto argv = Background::user_systemctl();
                            argv.push_back("restart");
                            argv.push_back(name);
                            bg_.run_job(argv, name + " restarted", "Restart failed");
                        } else {
                            privileged({"/usr/bin/systemctl", "restart", name}, name + " restarted", "Restart failed");
                        }
                        toast("Restarting " + name + "...", col::accent, 10000);
                    });
        } else if (it.id == "reboot" || it.id == "poweroff") {
            bool reboot = it.id == "reboot";
            int busy = 0;
            for (const auto &a : agents_.agents()) busy += a.busy;
            std::string body = std::to_string(agents_.agents().size()) + " agents (" + std::to_string(busy) +
                               " busy) and " + std::to_string(bgs_.panes.size()) + " tmux panes will stop.";
            if (!reboot) body += " It stays off until power is cycled.";
            confirm(std::string(reboot ? "Reboot " : "Shut down ") + sys_.hostname + "?", body, "HOLD",
                    [this, reboot] {
                        privileged({"/usr/bin/systemctl", reboot ? "reboot" : "poweroff"},
                                   reboot ? "Rebooting..." : "Shutting down...",
                                   reboot ? "Reboot failed" : "Shutdown failed");
                        Layer m;
                        m.view = View::Message;
                        m.msg = reboot ? "Rebooting..." : "Shutting down...";
                        stack_.push_back(m);
                    });
        }
    }
}

void App::confirm(const std::string &title, const std::string &body, const std::string &yes,
                  std::function<void()> action) {
    Layer l;
    l.view = View::Confirm;
    l.title = title;
    l.body = body;
    l.yes = yes;
    l.action = std::move(action);
    l.opened = now_ms();
    stack_.push_back(l);
}

void App::stop_process(int pid, const std::string &name) {
    confirm("Stop " + name + "?", "Sends SIGTERM to pid " + std::to_string(pid) + ". Unsaved work in it may be lost.",
            "HOLD", [this, pid, name] {
                if (kill(pid, SIGTERM) == 0) toast("Sent SIGTERM to " + name, col::good);
                else toast(std::string("Could not stop ") + name + ": " + strerror(errno), col::bad, 6000);
                while (!stack_.empty() && stack_.back().view == View::Info && stack_.back().stop_pid == pid)
                    stack_.pop_back();
            });
}

void App::privileged(const std::vector<std::string> &cmd, const std::string &ok, const std::string &fail) {
    std::vector<std::string> argv;
    if (geteuid() != 0) argv = {"sudo", "-n"};
    argv.insert(argv.end(), cmd.begin(), cmd.end());
    bg_.run_job(argv, ok, fail);
}

// ---------------------------------------------------------------------------
// Status helpers
// ---------------------------------------------------------------------------

std::string App::throttle_text(uint32_t &color) const {
    if (bgs_.throttled.empty()) {
        color = col::dim;
        return "power state unknown";
    }
    unsigned long v = std::strtoul(bgs_.throttled.c_str(), nullptr, 16);
    if (v & 0x1) {
        color = col::bad;
        return "UNDER-VOLTAGE now";
    }
    if (v & 0xe) {
        color = col::bad;
        return "throttled now";
    }
    if (v & 0x10000) {
        color = col::warn;
        return "under-voltage since boot";
    }
    if (v & 0xe0000) {
        color = col::warn;
        return "was throttled since boot";
    }
    color = col::good;
    return "power OK";
}

std::vector<std::pair<std::string, uint32_t>> App::alerts() const {
    std::vector<std::pair<std::string, uint32_t>> a;
    uint32_t tc;
    std::string tt = throttle_text(tc);
    if (tc == col::bad) a.push_back({tt, tc});
    if (sys_.temp_c >= 80) a.push_back({fmt("CPU hot: %.0f°C", sys_.temp_c), col::bad});
    else if (sys_.temp_c >= 70) a.push_back({fmt("CPU warm: %.0f°C", sys_.temp_c), col::warn});
    for (const auto &f : sys_.filesystems) {
        if (f.frac() >= 0.9) a.push_back({f.mount + " " + pct(100 * f.frac()) + " full", col::bad});
        else if (f.frac() >= 0.8 && f.mount == "/") a.push_back({f.mount + " " + pct(100 * f.frac()) + " full", col::warn});
    }
    if (sys_.mem_total > 0 && sys_.mem_avail / sys_.mem_total < 0.1) a.push_back({"memory nearly full", col::warn});
    if (tc == col::warn) a.push_back({tt, tc});
    if (bgs_.ts.installed && bgs_.ts.ok && bgs_.ts.state != "Running")
        a.push_back({"tailscale " + lower(bgs_.ts.state), col::warn});
    for (const auto &[name, state] : bgs_.services)
        if (state != "active" && state != "unknown")
            a.push_back({(starts_with(name, "user:") ? name.substr(5) : name) + " " + state, col::warn});
    if (sys_.reboot_required) a.push_back({"reboot required", col::warn});
    return a;
}

App::SoftKeys App::softkeys() {
    SoftKeys s;
    if (stack_.empty()) {
        s.k[0] = "MENU";
        s.k[2] = "SLEEP";
        switch (tile()) {
            case Tile::Overview: s.k[1] = "TASKS"; break;
            case Tile::Agents: s.k[1] = "LIST"; break;
            case Tile::Tasks: s.k[1] = "LIST"; break;
            case Tile::Health: s.k[1] = "TOP"; break;
            case Tile::Memory: s.k[1] = "TOP"; break;
            case Tile::Storage: s.k[1] = "DISKS"; break;
            case Tile::Network: s.k[1] = bgs_.ts.installed ? "PEERS" : ""; break;
            case Tile::Weather: s.k[1] = cfg_.weather ? "RELOAD" : ""; break;
            case Tile::System: s.k[1] = "POWER"; break;
        }
        return s;
    }
    const Layer &l = stack_.back();
    switch (l.view) {
        case View::List: {
            s.k[0] = "BACK";
            auto its = items(l.list);
            bool menu = l.list == ListId::Menu || l.list == ListId::Power;
            s.k[1] = its.empty() ? "" : (menu ? "OK" : "INFO");
            int sel = std::clamp(l.sel, 0, std::max(0, (int)its.size() - 1));
            for (size_t j = 0; j < its.size(); ++j)
                if (its[j].id == l.sel_id) sel = (int)j;
            if (!its.empty() && its[sel].pid > 0) {
                s.k[2] = "STOP";
                s.color[2] = col::bad;
            } else {
                s.k[2] = "CLOSE";
            }
            break;
        }
        case View::Info:
            s.k[0] = "BACK";
            if (l.stop_pid > 0) {
                s.k[2] = "STOP";
                s.color[2] = col::bad;
            } else {
                s.k[2] = "CLOSE";
            }
            break;
        case View::Confirm:
            s.k[0] = "NO";
            s.k[2] = l.yes;
            s.color[2] = col::bad;
            break;
        case View::Message: s.k[0] = "BACK"; break;
    }
    return s;
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------

void App::render() {
    dirty_ = false;
    if (power_ == Power::Off && !headless_) return;
    cairo_t *cr = cairo_create(surface_);
    {
        Painter p(cr, cfg_.font);
        p.fill_rect(0, 0, W, H, col::bg);
        if (stack_.empty()) {
            draw_header(p, tile_name(tile()), false);
            cairo_save(cr);
            cairo_rectangle(cr, 0, CY - 2, 199, H - CY + 2);
            cairo_clip(cr);
            draw_tile(p, tile());
            cairo_restore(cr);
        } else {
            Layer &l = stack_.back();
            cairo_save(cr);
            switch (l.view) {
                case View::List: draw_list(p, l); break;
                case View::Info: draw_info(p, l); break;
                case View::Confirm: draw_confirm(p, l); break;
                case View::Message: draw_message(p, l); break;
            }
            cairo_restore(cr);
        }
        draw_toast(p);
        draw_softkeys(p);
    }
    cairo_destroy(cr);
    cairo_surface_flush(surface_);
    if (!headless_) {
        std::string err;
        int brightness = power_ == Power::Dim ? cfg_.dim_level : 100;
        if (!display_.present(cairo_image_surface_get_data(surface_), cairo_image_surface_get_stride(surface_),
                              cfg_.rotation, brightness, err)) {
            if (err != last_error_) std::fprintf(stderr, "lcdhat: %s\n", err.c_str());
            last_error_ = err;
        }
    }
}

void App::snapshot(const std::string &path) {
    render();
    cairo_status_t rc = cairo_surface_write_to_png(surface_, path.c_str());
    std::fprintf(stderr, "lcdhat: snapshot %s: %s\n", path.c_str(), cairo_status_to_string(rc));
}

void App::draw_header(Painter &p, const std::string &title, bool back) {
    std::string t = back ? "‹ " + title : title;
    p.text(CX, 5, t, st(15, col::text, true, Align::Left, 132));
    p.text(CR + 2, 6, clock_text(), st(13, col::dim, true, Align::Right));
    p.line(0, 27.5, 198, 27.5, col::raised, 1);
}

void App::draw_softkeys(Painter &p) {
    SoftKeys s = softkeys();
    const bool confirm_hold = !stack_.empty() && stack_.back().view == View::Confirm && stack_.back().hold_start;
    for (int i = 0; i < 3; ++i) {
        const int cy = KEY_CY[i], h = 44, x = 201, w = 39, y = cy - h / 2;
        bool down = pressed_[(int)Key::K1 + i] && !swallow_[(int)Key::K1 + i];
        if (s.k[i].empty()) {
            p.text(x + w / 2.0, cy - 6, std::to_string(i + 1), st(10, col::raised, true, Align::Center));
            continue;
        }
        uint32_t bgc = s.color[i] == col::bad ? col::bad_bg : col::raised;
        if (down && !(i == 2 && confirm_hold)) bgc = s.color[i] == col::bad ? col::bad : col::accent;
        p.fill_round(x, y, w + 10, h, 7, bgc);  // runs off the right edge: a tab
        if (i == 2 && confirm_hold) {
            double f = std::min(1.0, (now_ms() - stack_.back().hold_start) / (double)HOLD_MS);
            cairo_save(p.cr());
            p.round_rect(x, y, w + 10, h, 7);
            cairo_clip(p.cr());
            p.fill_rect(x, y + h * (1 - f), w + 10, h * f, col::bad);
            cairo_restore(p.cr());
        }
        uint32_t numc = (down || (i == 2 && confirm_hold)) ? 0xffffff : col::dim;
        p.text(x + w / 2.0, y + 4, std::to_string(i + 1), st(10, numc, true, Align::Center));
        bool filled = down || (i == 2 && confirm_hold);
        TextStyle ts = st(11.5, filled ? 0xffffff : s.color[i], true, Align::Center);
        ts.condensed = true;
        while (ts.px > 8 && p.measure(s.k[i], ts) > w - 3) ts.px -= 0.5;
        p.text(x + w / 2.0, y + 19, s.k[i], ts);
    }
    if (stack_.empty()) {
        // where we are in the 3x3 grid, between KEY1 and KEY2
        const double sz = 7, gap = 3, ox = 221 - (3 * sz + 2 * gap) / 2, oy = 75 - (3 * sz + 2 * gap) / 2;
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                p.fill_round(ox + c * (sz + gap), oy + r * (sz + gap), sz, sz, 1.5,
                             (r == tr_ && c == tc_) ? col::accent : col::raised);
    }
    // status between KEY2 and KEY3: alert marker, keep-awake marker
    auto al = alerts();
    if (!al.empty()) {
        p.dot(221, 160, 9, al.front().second);
        p.text(221, 151, "!", st(13, col::bg, true, Align::Center));
    }
    if (cfg_.keep_awake) p.text(221, 173, "AWAKE", [] {
            TextStyle t = st(8.5, col::accent, true, Align::Center);
            t.condensed = true;
            return t;
        }());
}

void App::draw_toast(Painter &p) {
    if (!toast_.until || now_ms() >= toast_.until) return;
    TextStyle ts = st(12, col::text, true, Align::Left, 172);
    ts.lines = 2;
    int th = 0;
    p.measure(toast_.text, ts, &th);
    int h = th + 14, y = H - h - 4;
    p.fill_round(4, y, 192, h, 8, col::panel);
    p.stroke_round(4, y, 192, h, 8, toast_.color, 1.5);
    p.fill_round(4, y, 5, h, 2.5, toast_.color);
    p.text(15, y + 7, toast_.text, ts);
}

void App::draw_row(Painter &p, int y, const std::string &label, const std::string &value, double frac,
                   uint32_t color) {
    p.text(CX, y, label, st(12, col::dim, true));
    p.text(CR, y - 1, value, st(13.5, col::text, true, Align::Right));
    p.bar(CX, y + 17, CWID, 5, frac, color);
}

void App::draw_tile(Painter &p, Tile t) {
    switch (t) {
        case Tile::Overview: draw_overview(p); break;
        case Tile::Agents: draw_agents(p); break;
        case Tile::Tasks: draw_tasks(p); break;
        case Tile::Health: draw_health(p); break;
        case Tile::Memory: draw_memory(p); break;
        case Tile::Storage: draw_storage(p); break;
        case Tile::Network: draw_network(p); break;
        case Tile::Weather: draw_weather(p); break;
        case Tile::System: draw_system(p); break;
    }
}

void App::draw_overview(Painter &p) {
    std::string sub = "up " + human_duration(sys_.uptime_s) + " · load " + fmt("%.2f", sys_.load[0]);
    p.text(CX, CY, sub, st(11.5, col::dim, false, Align::Left, CWID));

    int y = CY + 20;
    draw_row(p, y, "CPU", pct(sys_.cpu), sys_.cpu / 100, level_color(sys_.cpu / 100, 0.75, 0.92));
    y += 27;
    draw_row(p, y, "TEMP", fmt("%.0f°C", sys_.temp_c), (sys_.temp_c - 25) / 60,
             sys_.temp_c >= 80 ? col::bad : sys_.temp_c >= 70 ? col::warn : col::good);
    y += 27;
    double mf = sys_.mem_total > 0 ? 1 - sys_.mem_avail / sys_.mem_total : 0;
    draw_row(p, y, "MEM", human_bytes(sys_.mem_total - sys_.mem_avail) + " " + pct(100 * mf), mf,
             level_color(mf, 0.8, 0.9));
    y += 27;
    double df = sys_.filesystems.empty() ? 0 : sys_.filesystems.front().frac();
    std::string dl = sys_.root_disk.rfind("nvme", 0) == 0 ? "NVME" : "DISK";
    std::string dv = sys_.filesystems.empty() ? "?" : human_bytes(sys_.filesystems.front().avail) + " free";
    draw_row(p, y, dl, dv, df, level_color(df, 0.8, 0.9));
    y += 29;

    int busy = 0, idle = 0;
    for (const auto &a : agents_.agents()) (a.busy ? busy : idle)++;
    p.text(CX, y, "AGENTS", st(12, col::dim, true));
    if (busy + idle == 0) {
        p.text(CR, y - 1, "none", st(13.5, col::faint, true, Align::Right));
    } else {
        int x = CR;
        if (idle) x -= p.text(x, y - 1, std::to_string(idle) + " idle", st(13.5, col::soft, true, Align::Right)) + 8;
        if (busy) {
            x -= p.text(x, y - 1, std::to_string(busy) + " busy", st(13.5, col::good, true, Align::Right));
        }
    }
    y += 21;
    std::string ip;
    for (const auto &n : sys_.nets)
        if (n.is_default) ip = n.ipv4;
    p.text(CX, y, ip.empty() ? "no network" : ip, st(13, ip.empty() ? col::bad : col::soft, true));
    if (bgs_.ts.installed) {
        bool ok = bgs_.ts.ok && bgs_.ts.state == "Running";
        p.dot(CR - 22, y + 8, 4, ok ? col::good : col::warn);
        p.text(CR, y + 1, "TS", st(11.5, ok ? col::soft : col::warn, true, Align::Right));
    }
    y += 21;
    auto al = alerts();
    if (al.empty()) p.text(CX, y, "all systems normal", st(12, col::good, false, Align::Left, CWID));
    else p.text(CX, y, al.front().first + (al.size() > 1 ? "  +" + std::to_string(al.size() - 1) : ""),
                st(12, al.front().second, true, Align::Left, CWID));
}

void App::draw_agents(Painter &p) {
    const auto &as = agents_.agents();
    if (as.empty()) {
        p.text(CX + CWID / 2, CY + 52, "No agents running", st(15, col::soft, true, Align::Center));
        std::string w;
        for (const auto &k : cfg_.agents) w += (w.empty() ? "" : "  ") + k;
        TextStyle ts = st(11.5, col::dim, false, Align::Center, CWID);
        ts.lines = 3;
        p.text(CX + CWID / 2, CY + 80, "watching for: " + w, ts);
        p.text(CX + CWID / 2, CY + 150,
               bgs_.tmux_running ? std::to_string(bgs_.panes.size()) + " tmux panes open" : "tmux: no server",
               st(12, col::faint, false, Align::Center));
        return;
    }
    int y = CY;
    size_t shown = 0;
    const int row = 34;
    for (const auto &a : as) {
        if (y + row > H - 4) break;
        p.dot(CX + 4, y + 9, 4.5, state_color(a));
        int rw = p.text(CR, y + 1, pct(a.cpu), st(12, a.busy ? col::text : col::dim, true, Align::Right));
        p.text(CX + 14, y, a.kind, st(13.5, col::text, true, Align::Left, CWID - 18 - rw));
        std::string sub = a.label;
        if (!a.tool.empty()) sub += (sub.empty() ? "" : " · ") + a.tool;
        if (sub.empty()) sub = a.state;
        p.text(CX + 14, y + 17, sub, st(11, col::dim, false, Align::Left, CWID - 14));
        y += row;
        ++shown;
    }
    if (shown < as.size())
        p.text(CR, H - 16, "+" + std::to_string(as.size() - shown) + " more", st(10.5, col::faint, true, Align::Right));
}

void App::draw_tasks(Painter &p) {
    auto its = items(ListId::Tasks);
    if (its.empty()) {
        p.text(CX + CWID / 2, CY + 60, "Nothing in progress", st(15, col::soft, true, Align::Center));
        p.text(CX + CWID / 2, CY + 86, "no agents and no tmux panes", st(11.5, col::dim, false, Align::Center));
        return;
    }
    int y = CY;
    size_t shown = 0;
    for (const auto &it : its) {
        if (y + 34 > H - 4) break;
        p.dot(CX + 4, y + 9, 4.5, it.dot);
        p.text(CX + 14, y, it.title, st(13, col::text, true, Align::Left, CWID - 14));
        p.text(CX + 14, y + 17, it.sub, st(11, col::dim, false, Align::Left, CWID - 14));
        y += 35;
        ++shown;
    }
    if (shown < its.size())
        p.text(CR, H - 16, "+" + std::to_string(its.size() - shown) + " more", st(10.5, col::faint, true, Align::Right));
}

void App::draw_health(Painter &p) {
    p.text(CX, CY + 2, pct(sys_.cpu), st(28, col::text, true));
    p.text(CR, CY + 4, fmt("%.2f GHz", sys_.freq_mhz / 1000), st(13, col::soft, true, Align::Right));
    p.text(CR, CY + 21, fmt("load %.2f", sys_.load[0]), st(11, col::dim, false, Align::Right));
    p.spark(CX, CY + 40, CWID, 30, sys_.h_cpu.v, 100, col::accent);

    // per-core bars
    int n = (int)sys_.cores.size();
    if (n > 0) {
        double cw = (double)CWID / n;
        for (int i = 0; i < n; ++i) {
            double x = CX + i * cw, v = sys_.cores[i];
            p.bar(x, CY + 76, cw - 6, 6, v / 100, level_color(v / 100, 0.75, 0.92));
            p.text(x, CY + 85, "c" + std::to_string(i) + " " + fmt("%.0f", v), st(10, col::dim));
        }
    }
    int y = CY + 106;
    uint32_t tcol = sys_.temp_c >= 80 ? col::bad : sys_.temp_c >= 70 ? col::warn : col::good;
    p.text(CX, y, fmt("%.1f°C", sys_.temp_c), st(18, tcol, true));
    if (sys_.fan_rpm >= 0)
        p.text(CR, y + 4, sys_.fan_rpm > 0 ? std::to_string(sys_.fan_rpm) + " rpm" : "fan off",
               st(12, col::soft, true, Align::Right));
    p.spark(CX, y + 25, CWID, 26, sys_.h_temp.v, 90, tcol);
    y += 58;
    p.text(CX, y, fmt("load %.2f", sys_.load[0]) + fmt("  %.2f", sys_.load[1]) + fmt("  %.2f", sys_.load[2]),
           st(11.5, col::soft));
    uint32_t c;
    std::string tt = throttle_text(c);
    p.text(CX, y + 17, tt, st(11.5, c, true, Align::Left, CWID));
}

void App::draw_memory(Painter &p) {
    double used = sys_.mem_total - sys_.mem_avail;
    double f = sys_.mem_total > 0 ? used / sys_.mem_total : 0;
    p.text(CX, CY, "RAM", st(12, col::dim, true));
    p.text(CR, CY - 1, human_bytes(used) + " / " + human_bytes(sys_.mem_total), st(13.5, col::text, true, Align::Right));
    p.bar(CX, CY + 18, CWID, 7, f, level_color(f, 0.8, 0.9));
    p.text(CX, CY + 29, "available " + human_bytes(sys_.mem_avail) + " · cache " + human_bytes(sys_.mem_cached),
           st(11, col::dim, false, Align::Left, CWID));
    double su = sys_.swap_total - sys_.swap_free;
    double sf = sys_.swap_total > 0 ? su / sys_.swap_total : 0;
    p.text(CX, CY + 50, "SWAP", st(12, col::dim, true));
    p.text(CR, CY + 49, sys_.swap_total > 0 ? human_bytes(su) + " / " + human_bytes(sys_.swap_total) : "none",
           st(13.5, col::text, true, Align::Right));
    p.bar(CX, CY + 68, CWID, 7, sf, level_color(sf, 0.5, 0.8));
    p.text(CX, CY + 86, "LARGEST", st(10.5, col::faint, true));
    int y = CY + 102;
    for (const Proc *pr : agents_.top(true, 5)) {
        int rw = p.text(CR, y, human_bytes(pr->rss_kb * 1024.0), st(12, col::soft, true, Align::Right));
        p.text(CX, y, pr->comm, st(12, col::text, false, Align::Left, CWID - rw - 6));
        y += 19;
    }
}

void App::draw_storage(Painter &p) {
    std::string model = sys_.disk_model.empty() ? sys_.root_disk : sys_.disk_model;
    int tw = 0;
    if (sys_.nvme_temp_c > 0) tw = p.text(CR, CY, fmt("%.0f°C", sys_.nvme_temp_c), st(12, col::soft, true, Align::Right));
    p.text(CX, CY, model, st(12.5, col::text, true, Align::Left, CWID - tw - 6));
    int y = CY + 20;
    if (!sys_.filesystems.empty()) {
        const FsInfo &r = sys_.filesystems.front();
        p.text(CX, y, r.mount, st(12, col::dim, true));
        p.text(CR, y - 1, human_bytes(r.used) + " / " + human_bytes(r.size), st(13.5, col::text, true, Align::Right));
        p.bar(CX, y + 18, CWID, 7, r.frac(), level_color(r.frac(), 0.8, 0.9));
        p.text(CX, y + 29, human_bytes(r.avail) + " free · " + pct(100 * r.frac()) + " used",
               st(11, col::dim, false, Align::Left, CWID));
    }
    y += 50;
    p.text(CX, y, "R " + human_rate(sys_.disk_read_bps), st(11.5, col::cyan, true));
    p.text(CX + 92, y, "W " + human_rate(sys_.disk_write_bps), st(11.5, col::purple, true));
    p.text(CR, y, fmt("%.0f%%", sys_.disk_util), st(11.5, col::dim, true, Align::Right));
    double mx = 1;
    for (double v : sys_.h_read.v) mx = std::max(mx, v);
    for (double v : sys_.h_write.v) mx = std::max(mx, v);
    p.spark(CX, y + 17, CWID, 28, sys_.h_write.v, mx, col::purple);
    p.spark(CX, y + 17, CWID, 28, sys_.h_read.v, mx, col::cyan);
    y += 52;
    for (size_t i = 1; i < sys_.filesystems.size() && y < H - 20; ++i) {
        const FsInfo &f = sys_.filesystems[i];
        int rw = p.text(CR, y, human_bytes(f.used) + "/" + human_bytes(f.size), st(11, col::soft, true, Align::Right));
        p.text(CX, y, f.mount, st(11.5, col::text, false, Align::Left, CWID - rw - 6));
        p.bar(CX, y + 15, CWID, 3, f.frac(), level_color(f.frac(), 0.8, 0.9));
        y += 23;
    }
}

void App::draw_network(Painter &p) {
    int y = CY;
    const NetIf *def = nullptr;
    for (const auto &n : sys_.nets)
        if (n.is_default) def = &n;
    if (def) {
        std::string link = def->wireless ? (def->signal_dbm ? std::to_string(def->signal_dbm) + " dBm" : "wifi")
                                         : (def->speed_mbps >= 1000 ? fmt(def->speed_mbps % 1000 ? "%.1f Gb/s" : "%.0f Gb/s",
                                                                          def->speed_mbps / 1000.0)
                                                                    : std::to_string(def->speed_mbps) + " Mb/s");
        p.text(CX, y, def->name, st(12, col::dim, true));
        p.text(CR, y, link, st(11.5, col::dim, false, Align::Right));
        p.text(CX, y + 15, def->ipv4.empty() ? "no address" : def->ipv4, st(18, col::text, true));
        p.text(CX, y + 39, "↓ " + human_rate(def->rx_bps), st(11.5, col::cyan, true));
        p.text(CX + 92, y + 39, "↑ " + human_rate(def->tx_bps), st(11.5, col::purple, true));
        double mx = 1;
        for (double v : sys_.h_rx.v) mx = std::max(mx, v);
        for (double v : sys_.h_tx.v) mx = std::max(mx, v);
        p.spark(CX, y + 56, CWID, 24, sys_.h_tx.v, mx, col::purple);
        p.spark(CX, y + 56, CWID, 24, sys_.h_rx.v, mx, col::cyan);
        y += 88;
    } else {
        p.text(CX, y, "no default route", st(14, col::bad, true));
        y += 24;
    }
    const Tailscale &ts = bgs_.ts;
    p.text(CX, y, "TAILSCALE", st(10.5, col::faint, true));
    y += 15;
    if (!ts.installed) {
        p.text(CX, y, "not installed", st(12, col::dim));
        y += 20;
    } else if (!ts.ok) {
        p.text(CX, y, ts.err.empty() ? "no status yet" : ts.err, st(12, col::warn, true, Align::Left, CWID));
        y += 20;
    } else {
        bool run = ts.state == "Running";
        p.dot(CX + 4, y + 8, 4.5, run ? col::good : col::warn);
        p.text(CX + 14, y, run ? (ts.ip4.empty() ? "running" : ts.ip4) : lower(ts.state),
               st(14, run ? col::text : col::warn, true));
        y += 20;
        p.text(CX + 14, y, std::to_string(ts.peers_online) + " of " + std::to_string(ts.peers_total) + " peers online" +
                               (ts.exit_node.empty() ? "" : " · exit " + ts.exit_node),
               st(11, col::dim, false, Align::Left, CWID - 14));
        y += 20;
    }
    for (const auto &n : sys_.nets) {
        if (n.is_default || n.ipv4.empty() || starts_with(n.name, "tailscale") || y > H - 20) continue;
        p.text(CX, y, n.name, st(11.5, col::dim, true));
        p.text(CR, y, n.ipv4, st(11.5, col::soft, true, Align::Right));
        y += 17;
    }
}

void App::draw_weather(Painter &p) {
    const Weather &w = bgs_.weather;
    if (!cfg_.weather) {
        p.text(CX + CWID / 2, CY + 70, "Weather is off", st(15, col::soft, true, Align::Center));
        p.text(CX + CWID / 2, CY + 94, "weather = yes in lcdhat.conf", st(11, col::dim, false, Align::Center));
        return;
    }
    if (!w.ok) {
        p.text(CX + CWID / 2, CY + 60, w.err.empty() ? "Fetching weather..." : "No weather yet",
               st(15, col::soft, true, Align::Center));
        TextStyle ts = st(11, col::warn, false, Align::Center, CWID);
        ts.lines = 3;
        if (!w.err.empty()) p.text(CX + CWID / 2, CY + 86, w.err, ts);
        return;
    }
    time_t t = time(nullptr);
    tm lt{};
    localtime_r(&t, &lt);
    int nowm = lt.tm_hour * 60 + lt.tm_min, sr = clock_minutes(w.sunrise), ss = clock_minutes(w.sunset);
    bool night = sr >= 0 && ss >= 0 && (nowm < sr || nowm > ss);

    p.weather_icon(CX + 30, CY + 30, 60, w.code, night);
    std::string unit = w.imperial ? "F" : "C";
    p.text(CX + 66, CY - 2, std::to_string(w.temp) + "°" + unit, st(30, col::text, true));
    p.text(CX + 66, CY + 34, w.desc, st(12, col::soft, true, Align::Left, CR - CX - 66));
    p.text(CX + 66, CY + 50, "feels " + std::to_string(w.feels) + "°", st(11, col::dim, false));
    int y = CY + 68;
    p.text(CX, y, std::to_string(w.humidity) + "% · " + std::to_string(w.wind) + (w.imperial ? " mph " : " km/h ") +
                      w.wind_dir + (w.uv > 0 ? " · UV " + std::to_string(w.uv) : ""),
           st(11.5, col::soft, false, Align::Left, CWID));
    std::string place = w.area + (w.region.empty() ? "" : ", " + w.region);
    p.text(CX, y + 17, place, st(11, col::dim, false, Align::Left, CWID));
    y += 38;
    for (size_t i = 0; i < w.days.size() && i < 3; ++i) {
        const WeatherDay &d = w.days[i];
        p.fill_round(CX - 2, y, CWID + 4, 26, 6, col::panel);
        p.text(CX + 4, y + 5, weekday(d.date, i == 0), st(12.5, col::text, true));
        p.weather_icon(CX + 62, y + 13, 22, d.code, false);
        p.text(CX + 118, y + 5, std::to_string(d.hi) + "°", st(12.5, col::text, true, Align::Right));
        p.text(CX + 146, y + 5, std::to_string(d.lo) + "°", st(12.5, col::dim, true, Align::Right));
        p.text(CR - 2, y + 6, std::to_string(d.rain) + "%", st(11, d.rain >= 50 ? col::accent : col::faint, true, Align::Right));
        y += 29;
    }
    std::string upd = "updated " + ago(w.fetched_wall_ms) + " ago";
    if (!w.err.empty()) upd = "stale: " + w.err;
    p.text(CX, H - 16, upd, st(10, w.err.empty() ? col::faint : col::warn, false, Align::Left, CWID));
}

void App::draw_system(Painter &p) {
    int y = CY;
    p.text(CX, y, sys_.model.empty() ? "Linux" : sys_.model, st(11, col::dim, false, Align::Left, CWID));
    y += 15;
    p.text(CX, y, sys_.os_name, st(13, col::text, true, Align::Left, CWID));
    y += 18;
    p.text(CX, y, sys_.kernel + " " + sys_.arch, st(11, col::soft, false, Align::Left, CWID));
    y += 19;
    auto kv = [&](const std::string &k, const std::string &v, uint32_t c) {
        p.text(CX, y, k, st(11.5, col::dim, true));
        p.text(CR, y, v, st(11.5, c, true, Align::Right, CWID - 60));
        y += 18;
    };
    kv("Uptime", human_duration(sys_.uptime_s) + " · " + std::to_string(sys_.procs) + " procs", col::text);
    uint32_t c;
    std::string tt = throttle_text(c);
    kv("Power", tt, c);
    kv("Reboot", sys_.reboot_required ? "required" : "not needed", sys_.reboot_required ? col::warn : col::dim);
    y += 3;
    p.text(CX, y, "SERVICES", st(10.5, col::faint, true));
    y += 15;
    if (bgs_.services.empty()) {
        p.text(CX, y, cfg_.services.empty() ? "none configured" : "checking...", st(11.5, col::dim));
        return;
    }
    for (const auto &[name, state] : bgs_.services) {
        if (y > H - 18) break;
        bool ok = state == "active";
        bool user = starts_with(name, "user:");
        uint32_t sc = ok ? col::good : (state == "activating" || state == "reloading") ? col::warn : col::bad;
        p.dot(CX + 4, y + 8, 4, sc);
        int rw = p.text(CR, y + 1, state, st(11, ok ? col::dim : sc, true, Align::Right));
        p.text(CX + 14, y, (user ? name.substr(5) + " (user)" : name), st(12, col::text, false, Align::Left, CWID - 20 - rw));
        y += 18;
    }
}

void App::draw_list(Painter &p, Layer &l) {
    auto its = items(l.list);
    bool fixed = l.list == ListId::Menu || l.list == ListId::Power;
    draw_header(p, list_title(l.list) + (!fixed && its.size() > 3 ? " " + std::to_string(its.size()) : ""), true);
    int sel = std::clamp(l.sel, 0, std::max(0, (int)its.size() - 1));
    for (size_t j = 0; j < its.size(); ++j)
        if (its[j].id == l.sel_id) sel = (int)j;
    l.sel = sel;
    if (!its.empty()) l.sel_id = its[sel].id;
    if (its.empty()) {
        p.text(CX + CWID / 2, CY + 70, "Nothing here", st(14, col::dim, true, Align::Center));
        return;
    }
    const int row = 36, top = CY, visible = (H - top - 2) / row;
    if (sel < l.scroll) l.scroll = sel;
    if (sel >= l.scroll + visible) l.scroll = sel - visible + 1;
    l.scroll = std::clamp(l.scroll, 0, std::max(0, (int)its.size() - visible));
    for (int i = l.scroll; i < (int)its.size() && i < l.scroll + visible; ++i) {
        const Item &it = its[i];
        int y = top + (i - l.scroll) * row;
        if (i == sel) {
            p.fill_round(2, y, 194, row - 3, 6, col::raised);
            p.fill_round(2, y + 6, 3, row - 15, 1.5, col::accent);
        }
        int x = 10;
        if (it.dot) {
            p.dot(14, y + 10, 4, it.dot);
            x = 23;
        }
        int rw = it.right.empty() ? 0 : p.text(190, y + 3, it.right, st(12, it.right_color, true, Align::Right)) + 6;
        p.text(x, y + 2, it.title, st(13, it.title_color, true, Align::Left, 190 - x - rw));
        p.text(x, y + 18, it.sub, st(11, col::dim, false, Align::Left, 190 - x));
    }
    if ((int)its.size() > visible) {
        double th = (H - top - 4) * (double)visible / its.size();
        double ty = top + (H - top - 4 - th) * l.scroll / std::max(1, (int)its.size() - visible);
        p.fill_round(196, ty, 2.5, th, 1.2, col::faint);
    }
}

void App::draw_info(Painter &p, Layer &l) {
    draw_header(p, l.title, true);
    // Lay out once to know the total height, then draw with the scroll offset.
    TextStyle vs = st(12, col::text, false, Align::Left, CWID);
    vs.lines = 4;
    std::vector<int> heights;
    int total = 0;
    for (const auto &[k, v] : l.lines) {
        int h = 0;
        p.measure(v.empty() ? "-" : v, vs, &h);
        heights.push_back(h + 18);
        total += h + 18;
    }
    const int step = 24, view_h = H - CY - 4;
    int max_scroll = std::max(0, (total - view_h + step - 1) / step);
    l.scroll = std::clamp(l.scroll, 0, max_scroll);
    cairo_save(p.cr());
    cairo_rectangle(p.cr(), 0, CY - 2, 199, H - CY + 2);
    cairo_clip(p.cr());
    int y = CY - l.scroll * step;
    for (size_t i = 0; i < l.lines.size(); ++i) {
        p.text(CX, y, l.lines[i].first, st(10, col::dim, true));
        p.text(CX, y + 13, l.lines[i].second.empty() ? "-" : l.lines[i].second, vs);
        y += heights[i];
    }
    cairo_restore(p.cr());
    if (max_scroll > 0) {
        double th = view_h * (double)view_h / total;
        double ty = CY + (view_h - th) * l.scroll / max_scroll;
        p.fill_round(196, ty, 2.5, th, 1.2, col::faint);
    }
}

void App::draw_confirm(Painter &p, Layer &l) {
    draw_header(p, "CONFIRM", false);
    TextStyle ts = st(17, col::text, true, Align::Center, CWID);
    ts.lines = 3;
    int h = 0;
    p.text(CX + CWID / 2.0, CY + 10, l.title, ts, &h);
    TextStyle bs = st(12, col::soft, false, Align::Center, CWID);
    bs.lines = 5;
    int bh = 0;
    p.text(CX + CWID / 2.0, CY + 18 + h, l.body, bs, &bh);
    int y = std::max(CY + 30 + h + bh, 160);
    double f = l.hold_start ? std::min(1.0, (now_ms() - l.hold_start) / (double)HOLD_MS) : 0;
    p.bar(CX, y, CWID, 8, f, col::bad);
    p.text(CX + CWID / 2.0, y + 14, l.hold_start ? "keep holding KEY3..." : "hold KEY3 to confirm",
           st(12, l.hold_start ? col::bad : col::text, true, Align::Center));
    p.text(CX + CWID / 2.0, y + 32, "KEY1 cancels", st(11, col::dim, false, Align::Center));
}

void App::draw_message(Painter &p, Layer &l) {
    TextStyle ts = st(18, col::text, true, Align::Center, CWID);
    ts.lines = 3;
    p.text(CX + CWID / 2.0, 96, l.msg, ts);
}

bool App::shots(const std::string &dir) {
    mkdir(dir.c_str(), 0755);
    // Let rates, CPU deltas and the background poller fill in.
    for (int i = 0; i < 3; ++i) {
        usleep(1000 * 1000);
        sys_.sample();
        bgs_ = bg_.snapshot();
        agents_.scan(bgs_.panes);
    }
    for (int i = 0; i < 25 && cfg_.weather && !bgs_.weather.ok && bgs_.weather.err.empty(); ++i) {
        usleep(400 * 1000);
        bgs_ = bg_.snapshot();
    }
    bool ok = true;
    auto save = [&](const std::string &name) {
        render();
        std::string path = dir + "/" + name + ".png";
        ok &= cairo_surface_write_to_png(surface_, path.c_str()) == CAIRO_STATUS_SUCCESS;
    };
    static const char *names[3][3] = {{"weather", "tasks", "network"},
                                      {"agents", "overview", "health"},
                                      {"storage", "memory", "system"}};
    for (tr_ = 0; tr_ < 3; ++tr_)
        for (tc_ = 0; tc_ < 3; ++tc_) save(std::string("tile-") + names[tr_][tc_]);
    tr_ = tc_ = 1;
    open_list(ListId::Menu);
    save("menu");
    stack_.clear();
    open_list(ListId::Power);
    save("power");
    activate(items(ListId::Power).back(), ListId::Power);
    save("confirm");
    stack_.back().hold_start = now_ms() - HOLD_MS / 2;
    save("confirm-holding");
    stack_.clear();
    open_list(ListId::TopCpu);
    save("top-cpu");
    auto its = items(ListId::TopCpu);
    if (!its.empty()) {
        open_info(its.front(), ListId::TopCpu);
        save("info");
    }
    stack_.clear();
    open_list(ListId::Agents);
    save("agents-list");
    stack_.clear();
    toast("claude idle: example session", col::good, 5000);
    save("toast");
    return ok;
}

}  // namespace lcdhat
