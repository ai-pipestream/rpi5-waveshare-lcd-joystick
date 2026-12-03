// Process table and agent detection.
//
// Every two seconds /proc is scanned once. Agents (claude, codex, cursor-agent,
// kimi, muse, ... from the config) are recognised by process name, by argv[0],
// or, for node/python/bun launched CLIs, by a path element in argv. Child
// processes of an agent count towards its CPU and memory and the newest one is
// shown as the tool it is running. Claude Code sessions also publish their own
// state in ~/.claude/sessions/<pid>.json (name, busy/idle), which is used when
// present; only those .json files are read, never the .key files beside them.
#pragma once

#include <sys/types.h>

#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace lcdhat {

struct Proc {
    int pid = 0, ppid = 0;
    uid_t uid = 0;
    std::string comm, args;
    uint64_t ticks = 0;        // utime + stime
    uint64_t start_ticks = 0;  // since boot
    long rss_kb = 0;
    double cpu = 0;            // percent of one core over the last interval
};

struct TmuxPane {
    std::string session, target, command, path, title;  // target = "sess:win.pane"
    int pane_pid = 0;
    bool attached = false;
};

struct Agent {
    int pid = 0;
    std::string kind;          // "claude", "codex", ...
    std::string label;         // session name, pane title or project directory
    std::string cwd, args;
    std::string state;         // "busy", "idle", or a Claude status such as "waiting"
    bool busy = false;
    int64_t state_since_ms = 0;  // wall clock
    double cpu = 0;            // whole process tree
    long rss_kb = 0;           // whole process tree
    double age_s = 0;
    std::string tool;          // newest descendant command, "" if none
    std::string tmux;          // pane target, "" if not under tmux
    std::string pane_title;
    std::string claude_session;  // Claude session name if known
    bool mine = false;         // owned by our uid (can be signalled)
};

class Agents {
public:
    void configure(const std::vector<std::string> &kinds, const std::string &claude_dir);
    // Rescan /proc; `panes` comes from the background poller.
    void scan(const std::vector<TmuxPane> &panes);

    const std::vector<Agent> &agents() const { return agents_; }
    const std::unordered_map<int, Proc> &procs() const { return procs_; }
    // Processes sorted by CPU or RSS, largest first.
    std::vector<const Proc *> top(bool by_mem, size_t n) const;
    // Agent ids that went from busy to idle, or exited, in the last scan.
    std::vector<std::string> take_finished();
    std::string cwd_of(int pid) const;

private:
    std::string match_kind(const Proc &p) const;
    void read_claude_sessions();

    std::vector<std::string> kinds_;
    std::string claude_dir_;
    std::unordered_map<int, Proc> procs_;
    int64_t prev_scan_ms_ = 0;
    long clk_tck_ = 100;
    double boot_time_s_ = 0;
    std::vector<Agent> agents_;
    struct ClaudeSession {
        std::string name, status, cwd, proc_start;
        int64_t status_ms = 0;
    };
    std::map<int, ClaudeSession> claude_;
    std::map<int, std::pair<bool, int64_t>> busy_since_;  // pid -> (busy, since wall ms)
    std::map<int, double> cpu_ema_;
    std::map<int, std::string> last_seen_;  // pid -> "kind label" for exit notices
    std::vector<std::string> finished_;
};

}  // namespace lcdhat
