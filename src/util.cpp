#include "util.hpp"

#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <sstream>

namespace lcdhat {

bool read_file(const std::string &path, std::string &out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::stringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

std::string read_text(const std::string &path) {
    std::string s;
    if (!read_file(path, s)) return "";
    return trim(s);
}

bool read_long(const std::string &path, long long &v) {
    std::string s;
    if (!read_file(path, s)) return false;
    char *end = nullptr;
    v = std::strtoll(s.c_str(), &end, 10);
    return end != s.c_str();
}

std::string trim(const std::string &s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    size_t b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

std::vector<std::string> split_ws(const std::string &s) {
    std::vector<std::string> out;
    std::istringstream in(s);
    std::string w;
    while (in >> w) out.push_back(w);
    return out;
}

bool starts_with(const std::string &s, const std::string &prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

std::string basename_of(const std::string &path) {
    std::string p = path;
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    size_t slash = p.rfind('/');
    return slash == std::string::npos ? p : p.substr(slash + 1);
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

std::string human_bytes(double n) {
    static const char *units[] = {"B", "K", "M", "G", "T", "P"};
    int u = 0;
    while (std::fabs(n) >= 1024.0 && u < 5) {
        n /= 1024.0;
        ++u;
    }
    char buf[32];
    if (u == 0 || std::fabs(n) >= 100)
        std::snprintf(buf, sizeof buf, "%.0f%s", n, units[u]);
    else
        std::snprintf(buf, sizeof buf, "%.1f%s", n, units[u]);
    return buf;
}

std::string human_rate(double bytes_per_s) {
    return human_bytes(bytes_per_s) + "/s";
}

std::string human_duration(double seconds) {
    if (seconds < 0) seconds = 0;
    long long s = (long long)seconds;
    long long d = s / 86400, h = (s % 86400) / 3600, m = (s % 3600) / 60;
    char buf[32];
    if (d > 0)
        std::snprintf(buf, sizeof buf, "%lldd %lldh", d, h);
    else if (h > 0)
        std::snprintf(buf, sizeof buf, "%lldh %lldm", h, m);
    else if (m > 0)
        std::snprintf(buf, sizeof buf, "%lldm", m);
    else
        std::snprintf(buf, sizeof buf, "%llds", s);
    return buf;
}

int64_t now_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int64_t wall_ms() {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

RunResult run_capture(const std::vector<std::string> &argv, int timeout_ms, size_t max_out) {
    RunResult r;
    if (argv.empty()) return r;

    // Build the argv array before fork: only async-signal-safe calls in the child.
    std::vector<char *> args;
    for (const auto &a : argv) args.push_back(const_cast<char *>(a.c_str()));
    args.push_back(nullptr);

    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) != 0) return r;

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return r;
    }
    if (pid == 0) {
        setpgid(0, 0);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) dup2(devnull, 0);
        dup2(pipefd[1], 1);
        dup2(pipefd[1], 2);
        // Undo the parent's blocked signals so the child behaves normally.
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, nullptr);
        execvp(args[0], args.data());
        _exit(127);
    }
    close(pipefd[1]);

    int64_t deadline = now_ms() + timeout_ms;
    char buf[4096];
    for (;;) {
        int64_t left = deadline - now_ms();
        if (left <= 0) {
            r.timed_out = true;
            break;
        }
        pollfd p{pipefd[0], POLLIN, 0};
        int n = poll(&p, 1, (int)left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) continue;
        ssize_t got = read(pipefd[0], buf, sizeof buf);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        if (r.out.size() < max_out) r.out.append(buf, (size_t)got);
    }
    close(pipefd[0]);

    // The child may close its output and keep running; still honour the deadline.
    int st = 0;
    for (;;) {
        if (r.timed_out) kill(-pid, SIGKILL);
        pid_t w = waitpid(pid, &st, r.timed_out ? 0 : WNOHANG);
        if (w == pid) break;
        if (w < 0 && errno != EINTR) break;
        if (w == 0) {
            if (now_ms() >= deadline) r.timed_out = true;
            else usleep(10000);
        }
    }
    if (!r.timed_out && WIFEXITED(st)) r.status = WEXITSTATUS(st);
    return r;
}

std::string home_dir() {
    const char *h = std::getenv("HOME");
    if (h && *h) return h;
    if (passwd *pw = getpwuid(getuid())) return pw->pw_dir;
    return "/";
}

}  // namespace lcdhat
