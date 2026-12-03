#include "agents.hpp"

#include "util.hpp"

#include <nlohmann/json.hpp>

#include <dirent.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <set>
#include <sstream>

namespace lcdhat {
namespace {

bool name_matches(const std::string &name, const std::string &kind) {
    if (name == kind) return true;
    if (name.size() > kind.size() && starts_with(name, kind)) {
        char c = name[kind.size()];
        return c == '-' || c == '_' || c == '.';
    }
    return false;
}

bool is_interpreter(const std::string &comm) {
    return comm == "node" || comm == "bun" || comm == "deno" || comm == "java" || comm == "uv" ||
           starts_with(comm, "python") || starts_with(comm, "MainThread");
}

bool read_proc(int pid, Proc &p) {
    std::string s;
    std::string base = "/proc/" + std::to_string(pid);
    if (!read_file(base + "/stat", s)) return false;
    size_t open = s.find('('), close = s.rfind(')');
    if (open == std::string::npos || close == std::string::npos || close < open) return false;
    p.pid = pid;
    p.comm = s.substr(open + 1, close - open - 1);
    auto f = split_ws(s.substr(close + 1));
    if (f.size() < 22) return false;
    p.ppid = std::atoi(f[1].c_str());
    p.ticks = std::strtoull(f[11].c_str(), nullptr, 10) + std::strtoull(f[12].c_str(), nullptr, 10);
    p.start_ticks = std::strtoull(f[19].c_str(), nullptr, 10);
    p.rss_kb = std::atol(f[21].c_str()) * (sysconf(_SC_PAGESIZE) / 1024);
    struct stat st{};
    if (stat(base.c_str(), &st) == 0) p.uid = st.st_uid;
    std::string cmd;
    if (read_file(base + "/cmdline", cmd)) {
        if (cmd.size() > 400) cmd.resize(400);
        for (char &c : cmd)
            if (c == '\0') c = ' ';
        p.args = trim(cmd);
    }
    return true;
}

}  // namespace

void Agents::configure(const std::vector<std::string> &kinds, const std::string &claude_dir) {
    kinds_ = kinds;
    claude_dir_ = claude_dir;
    clk_tck_ = sysconf(_SC_CLK_TCK);
    std::string s;
    if (read_file("/proc/stat", s)) {
        size_t b = s.find("\nbtime ");
        if (b != std::string::npos) boot_time_s_ = std::atof(s.c_str() + b + 7);
    }
}

std::string Agents::cwd_of(int pid) const {
    char buf[PATH_MAX];
    std::string link = "/proc/" + std::to_string(pid) + "/cwd";
    ssize_t n = readlink(link.c_str(), buf, sizeof buf - 1);
    if (n <= 0) return "";
    buf[n] = 0;
    return buf;
}

std::string Agents::match_kind(const Proc &p) const {
    std::string arg0 = p.args.substr(0, p.args.find(' '));
    std::string base0 = basename_of(arg0);
    for (const auto &k : kinds_)
        if (name_matches(p.comm, k) || name_matches(base0, k)) return k;
    if (!is_interpreter(p.comm)) return "";
    // node .../cursor-agent/versions/x/index.js, python -m kimi, ...
    for (const auto &a : split_ws(p.args)) {
        for (const auto &k : kinds_) {
            if (a.find("/" + k + "/") != std::string::npos || name_matches(basename_of(a), k)) return k;
        }
    }
    return "";
}

void Agents::read_claude_sessions() {
    claude_.clear();
    std::string dir = claude_dir_ + "/sessions";
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    while (dirent *e = readdir(d)) {
        std::string n = e->d_name;
        // Only "<pid>.json"; the "<pid>.<hash>.key" files are secrets and are never opened.
        if (n.size() < 6 || n.substr(n.size() - 5) != ".json") continue;
        std::string stem = n.substr(0, n.size() - 5);
        if (stem.empty() || stem.find_first_not_of("0123456789") != std::string::npos) continue;
        int pid = std::atoi(stem.c_str());
        auto pit = procs_.find(pid);
        if (pit == procs_.end()) continue;  // stale file from a session that ended
        std::string text;
        if (!read_file(dir + "/" + n, text)) continue;
        try {
            auto j = nlohmann::json::parse(text);
            ClaudeSession cs;
            cs.name = j.value("name", "");
            cs.status = j.value("status", "");
            cs.cwd = j.value("cwd", "");
            cs.proc_start = j.value("procStart", "");
            if (j.contains("statusUpdatedAt") && j["statusUpdatedAt"].is_number())
                cs.status_ms = j["statusUpdatedAt"].get<int64_t>();
            if (!cs.proc_start.empty() && cs.proc_start != std::to_string(pit->second.start_ticks))
                continue;  // pid was reused by another process
            claude_[pid] = cs;
        } catch (...) {
        }
    }
    closedir(d);
}

void Agents::scan(const std::vector<TmuxPane> &panes) {
    int64_t now = now_ms();
    double dt = prev_scan_ms_ ? (now - prev_scan_ms_) / 1000.0 : 0;
    prev_scan_ms_ = now;

    std::unordered_map<int, Proc> fresh;
    if (DIR *d = opendir("/proc")) {
        while (dirent *e = readdir(d)) {
            if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
            int pid = std::atoi(e->d_name);
            Proc p;
            if (!read_proc(pid, p)) continue;
            auto old = procs_.find(pid);
            if (old != procs_.end() && dt > 0 && old->second.start_ticks == p.start_ticks)
                p.cpu = 100.0 * (double)(p.ticks - old->second.ticks) / (dt * (double)clk_tck_);
            fresh.emplace(pid, std::move(p));
        }
        closedir(d);
    }
    procs_.swap(fresh);
    read_claude_sessions();

    std::unordered_map<int, std::vector<int>> children;
    for (const auto &[pid, p] : procs_) children[p.ppid].push_back(pid);

    std::unordered_map<int, std::string> kind_of;
    for (const auto &[pid, p] : procs_) {
        std::string k = match_kind(p);
        if (!k.empty()) kind_of[pid] = k;
    }
    std::map<int, const TmuxPane *> pane_by_pid;
    for (const auto &pn : panes) pane_by_pid[pn.pane_pid] = &pn;

    double uptime = 0;
    std::string up;
    if (read_file("/proc/uptime", up)) uptime = std::atof(up.c_str());
    uid_t me = getuid();
    std::string host;
    {
        char h[256] = {};
        gethostname(h, sizeof h - 1);
        host = h;
    }

    std::vector<Agent> out;
    std::set<int> alive;
    for (const auto &[pid, kind] : kind_of) {
        const Proc &p = procs_.at(pid);
        // Skip helpers whose ancestor is the same kind of agent (codex's proxy, node workers).
        bool nested = false;
        const TmuxPane *pane = nullptr;
        int cur = p.ppid;
        for (int depth = 0; cur > 1 && depth < 64; ++depth) {
            auto ki = kind_of.find(cur);
            if (ki != kind_of.end() && ki->second == kind) nested = true;
            if (!pane && pane_by_pid.count(cur)) pane = pane_by_pid[cur];
            auto pi = procs_.find(cur);
            if (pi == procs_.end()) break;
            cur = pi->second.ppid;
        }
        if (nested) continue;

        Agent a;
        a.pid = pid;
        a.kind = kind;
        a.args = p.args;
        a.mine = p.uid == me;
        a.age_s = uptime - (double)p.start_ticks / (double)clk_tck_;
        a.cwd = cwd_of(pid);
        if (pane) {
            a.tmux = pane->target;
            a.pane_title = pane->title;
        }

        // Whole tree: CPU, memory and the newest descendant.
        const Proc *newest = nullptr;
        std::function<void(int, int)> walk = [&](int id, int depth) {
            if (depth > 32) return;
            const Proc &q = procs_.at(id);
            a.cpu += q.cpu;
            a.rss_kb += q.rss_kb;
            if (id != pid && q.start_ticks > p.start_ticks + 5 * (uint64_t)clk_tck_) {
                double age = uptime - (double)q.start_ticks / (double)clk_tck_;
                if ((age < 1800 || q.cpu > 1.0) && (!newest || q.start_ticks > newest->start_ticks))
                    newest = &q;
            }
            auto ch = children.find(id);
            if (ch == children.end()) return;
            for (int c : ch->second)
                if (procs_.count(c)) walk(c, depth + 1);
        };
        walk(pid, 0);
        if (newest && newest->comm != p.comm) a.tool = newest->comm;

        double &ema = cpu_ema_[pid];
        ema = ema * 0.5 + a.cpu * 0.5;

        auto cs = claude_.find(pid);
        bool from_session = cs != claude_.end() && !cs->second.status.empty();
        if (from_session) {
            a.claude_session = cs->second.name;
            a.state = cs->second.status;
            a.busy = a.state == "busy" || a.state == "running" || a.state == "working";
            a.state_since_ms = cs->second.status_ms;
            if (!cs->second.cwd.empty()) a.cwd = cs->second.cwd;
        } else {
            a.busy = ema >= 2.0;
            a.state = a.busy ? "busy" : "idle";
        }
        auto &bs = busy_since_[pid];
        bool known = bs.second != 0;
        if (known && bs.first && !a.busy && from_session) {
            std::string who = a.claude_session.empty() ? basename_of(a.cwd) : a.claude_session;
            finished_.push_back("claude " + a.state + ": " + who);
        }
        if (!known || bs.first != a.busy) bs = {a.busy, wall_ms()};
        if (!a.state_since_ms) a.state_since_ms = bs.second;

        std::string title = trim(a.pane_title);
        bool useful_title = !title.empty() && title != host && !starts_with(title, host + ":") &&
                            title.find('@') == std::string::npos;
        if (!a.claude_session.empty()) a.label = a.claude_session;
        else if (useful_title) a.label = title;
        else if (a.args.find("app-server proxy") != std::string::npos) a.label = "app-server proxy";
        else if (a.args.find("app-server") != std::string::npos) a.label = "app-server";
        else if (a.cwd == home_dir()) a.label = "~";
        else a.label = a.cwd.empty() ? "" : basename_of(a.cwd);

        alive.insert(pid);
        last_seen_[pid] = kind + (a.label.empty() ? "" : " (" + a.label + ")");
        out.push_back(std::move(a));
    }
    for (auto it = last_seen_.begin(); it != last_seen_.end();) {
        if (!alive.count(it->first)) {
            finished_.push_back(it->second + " exited");
            busy_since_.erase(it->first);
            cpu_ema_.erase(it->first);
            it = last_seen_.erase(it);
        } else {
            ++it;
        }
    }
    std::sort(out.begin(), out.end(), [](const Agent &a, const Agent &b) {
        if (a.busy != b.busy) return a.busy;
        if (a.kind != b.kind) return a.kind < b.kind;
        return a.pid < b.pid;
    });
    agents_ = std::move(out);
}

std::vector<const Proc *> Agents::top(bool by_mem, size_t n) const {
    std::vector<const Proc *> v;
    v.reserve(procs_.size());
    for (const auto &[pid, p] : procs_)
        if (p.rss_kb > 0 || p.cpu > 0) v.push_back(&p);
    std::sort(v.begin(), v.end(), [by_mem](const Proc *a, const Proc *b) {
        if (by_mem) return a->rss_kb > b->rss_kb;
        if (a->cpu != b->cpu) return a->cpu > b->cpu;
        return a->rss_kb > b->rss_kb;
    });
    if (v.size() > n) v.resize(n);
    return v;
}

std::vector<std::string> Agents::take_finished() {
    std::vector<std::string> v;
    v.swap(finished_);
    return v;
}

}  // namespace lcdhat
