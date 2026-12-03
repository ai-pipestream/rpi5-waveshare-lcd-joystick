#include "sysstats.hpp"

#include "util.hpp"

#include <arpa/inet.h>
#include <dirent.h>
#include <ifaddrs.h>
#include <limits.h>
#include <netinet/in.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <map>
#include <set>
#include <sstream>

namespace lcdhat {
namespace {

std::string find_hwmon(const std::string &name, const std::string &file) {
    std::string found;
    if (DIR *d = opendir("/sys/class/hwmon")) {
        while (dirent *e = readdir(d)) {
            if (e->d_name[0] == '.') continue;
            std::string base = std::string("/sys/class/hwmon/") + e->d_name;
            if (read_text(base + "/name") == name && access((base + "/" + file).c_str(), R_OK) == 0) {
                found = base + "/" + file;
                break;
            }
        }
        closedir(d);
    }
    return found;
}

std::string os_pretty_name() {
    std::string s;
    if (!read_file("/etc/os-release", s)) return "Linux";
    std::istringstream in(s);
    std::string line;
    while (std::getline(in, line)) {
        if (starts_with(line, "PRETTY_NAME=")) {
            std::string v = line.substr(12);
            if (v.size() >= 2 && v.front() == '"') v = v.substr(1, v.size() - 2);
            // "Debian GNU/Linux 13 (trixie)" reads better without "GNU/Linux"
            size_t g = v.find(" GNU/Linux");
            if (g != std::string::npos) v.erase(g, 10);
            return v;
        }
    }
    return "Linux";
}

// Block device that holds "/" ("nvme0n1p2" -> disk "nvme0n1").
std::string root_disk_name(std::string &root_dev) {
    std::string mounts;
    read_file("/proc/mounts", mounts);
    std::istringstream in(mounts);
    std::string dev, mnt, rest;
    while (in >> dev >> mnt && std::getline(in, rest)) {
        if (mnt == "/" && starts_with(dev, "/dev/")) root_dev = dev;
    }
    if (root_dev.empty()) return "";
    char buf[PATH_MAX];
    std::string link = "/sys/class/block/" + basename_of(root_dev);
    ssize_t n = readlink(link.c_str(), buf, sizeof buf - 1);
    if (n <= 0) return basename_of(root_dev);
    buf[n] = 0;
    std::string target = buf;  // ../../devices/.../nvme0n1/nvme0n1p2
    std::string part = basename_of(target);
    std::string parent = basename_of(target.substr(0, target.size() - part.size()));
    // A whole-disk device has "block" as its parent directory.
    return parent == "block" ? part : parent;
}

}  // namespace

void SysStats::init() {
    ncpu = (int)std::max(1L, sysconf(_SC_NPROCESSORS_ONLN));
    char host[256] = {};
    gethostname(host, sizeof host - 1);
    hostname = host;
    utsname u{};
    if (uname(&u) == 0) {
        kernel = u.release;
        arch = u.machine;
    }
    os_name = os_pretty_name();
    std::string m;
    if (read_file("/proc/device-tree/model", m)) model = m.c_str();  // NUL-terminated
    thermal_path_ = "/sys/class/thermal/thermal_zone0/temp";
    fan_path_ = find_hwmon("pwmfan", "fan1_input");
    nvme_temp_path_ = find_hwmon("nvme", "temp1_input");
    long long khz = 0;
    if (read_long("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq", khz)) max_mhz = khz / 1000.0;

    std::string root_dev;
    root_disk = root_disk_name(root_dev);
    if (!root_disk.empty()) {
        disk_model = read_text("/sys/block/" + root_disk + "/device/model");
        long long sectors = 0;
        if (read_long("/sys/block/" + root_disk + "/size", sectors)) disk_size = sectors * 512.0;
    }
    h_temp.cap = 120;
    sample();
}

void SysStats::sample() {
    int64_t now = now_ms();
    double dt = prev_ms_ ? (now - prev_ms_) / 1000.0 : 0;
    prev_ms_ = now;

    sample_cpu();
    sample_mem();
    sample_net(dt);
    sample_disk(dt);
    if (now - last_fs_ms_ > 10000) {
        sample_fs();
        last_fs_ms_ = now;
    }

    long long v = 0;
    if (read_long(thermal_path_, v)) temp_c = v / 1000.0;
    if (!fan_path_.empty() && read_long(fan_path_, v)) fan_rpm = (int)v;
    if (read_long("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", v)) freq_mhz = v / 1000.0;
    if (!nvme_temp_path_.empty() && read_long(nvme_temp_path_, v)) nvme_temp_c = v / 1000.0;
    getloadavg(load, 3);

    std::string s;
    if (read_file("/proc/uptime", s)) uptime_s = std::atof(s.c_str());
    if (read_file("/proc/loadavg", s)) {
        auto f = split_ws(s);
        if (f.size() >= 4) {
            size_t slash = f[3].find('/');
            if (slash != std::string::npos) {
                running = std::atoi(f[3].substr(0, slash).c_str());
                procs = std::atoi(f[3].substr(slash + 1).c_str());
            }
        }
    }
    reboot_required = access("/run/reboot-required", F_OK) == 0;

    h_cpu.push(cpu);
    h_temp.push(temp_c);
}

void SysStats::sample_cpu() {
    std::string s;
    if (!read_file("/proc/stat", s)) return;
    std::istringstream in(s);
    std::string line;
    std::vector<CpuTimes> now;
    while (std::getline(in, line)) {
        if (!starts_with(line, "cpu")) break;
        auto f = split_ws(line);
        CpuTimes t;
        for (size_t i = 1; i < f.size() && i <= 8; ++i) {
            uint64_t x = std::strtoull(f[i].c_str(), nullptr, 10);
            t.total += x;
            if (i == 4 || i == 5) t.idle += x;  // idle + iowait
        }
        now.push_back(t);
    }
    if (prev_cpu_.size() == now.size() && !now.empty()) {
        cores.assign(now.size() - 1, 0);
        for (size_t i = 0; i < now.size(); ++i) {
            uint64_t dt = now[i].total - prev_cpu_[i].total;
            uint64_t di = now[i].idle - prev_cpu_[i].idle;
            double pct = dt ? 100.0 * (double)(dt - di) / (double)dt : 0;
            if (i == 0) cpu = pct;
            else cores[i - 1] = pct;
        }
    }
    prev_cpu_ = now;
}

void SysStats::sample_mem() {
    std::string s;
    if (!read_file("/proc/meminfo", s)) return;
    std::istringstream in(s);
    std::string key;
    double kb;
    std::string unit;
    while (in >> key >> kb) {
        std::getline(in, unit);
        double b = kb * 1024.0;
        if (key == "MemTotal:") mem_total = b;
        else if (key == "MemAvailable:") mem_avail = b;
        else if (key == "Cached:") mem_cached = b;
        else if (key == "SwapTotal:") swap_total = b;
        else if (key == "SwapFree:") swap_free = b;
    }
}

void SysStats::sample_net(double dt) {
    // default route interface
    std::string route, def;
    if (read_file("/proc/net/route", route)) {
        std::istringstream in(route);
        std::string line;
        std::getline(in, line);
        while (std::getline(in, line)) {
            auto f = split_ws(line);
            if (f.size() > 2 && f[1] == "00000000") {
                def = f[0];
                break;
            }
        }
    }
    std::map<std::string, std::string> addrs;
    ifaddrs *ifa = nullptr;
    if (getifaddrs(&ifa) == 0) {
        for (ifaddrs *p = ifa; p; p = p->ifa_next) {
            if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
            char buf[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in *>(p->ifa_addr)->sin_addr, buf, sizeof buf);
            if (!addrs.count(p->ifa_name)) addrs[p->ifa_name] = buf;
        }
        freeifaddrs(ifa);
    }
    std::map<std::string, int> wifi;
    std::string w;
    if (read_file("/proc/net/wireless", w)) {
        std::istringstream in(w);
        std::string line;
        while (std::getline(in, line)) {
            size_t colon = line.find(':');
            if (colon == std::string::npos) continue;
            auto f = split_ws(line.substr(colon + 1));
            if (f.size() >= 3) wifi[trim(line.substr(0, colon))] = (int)std::atof(f[2].c_str());
        }
    }

    std::string dev;
    if (!read_file("/proc/net/dev", dev)) return;
    std::istringstream in(dev);
    std::string line;
    std::vector<NetIf> out;
    std::vector<std::pair<std::string, NetPrev>> prev;
    while (std::getline(in, line)) {
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string name = trim(line.substr(0, colon));
        if (name == "lo" || starts_with(name, "veth") || starts_with(name, "docker") ||
            starts_with(name, "br-"))
            continue;
        auto f = split_ws(line.substr(colon + 1));
        if (f.size() < 9) continue;
        NetIf n;
        n.name = name;
        n.rx_total = std::strtoull(f[0].c_str(), nullptr, 10);
        n.tx_total = std::strtoull(f[8].c_str(), nullptr, 10);
        for (auto &[pn, pv] : prev_net_) {
            if (pn == name && dt > 0) {
                n.rx_bps = (double)(n.rx_total - pv.rx) / dt;
                n.tx_bps = (double)(n.tx_total - pv.tx) / dt;
            }
        }
        prev.push_back({name, {n.rx_total, n.tx_total}});
        n.ipv4 = addrs.count(name) ? addrs[name] : "";
        n.up = read_text("/sys/class/net/" + name + "/operstate") == "up" || starts_with(name, "tailscale");
        n.is_default = name == def;
        n.wireless = wifi.count(name) > 0 || access(("/sys/class/net/" + name + "/wireless").c_str(), F_OK) == 0;
        if (wifi.count(name)) n.signal_dbm = wifi[name];
        long long sp = 0;
        if (!n.wireless && read_long("/sys/class/net/" + name + "/speed", sp) && sp > 0) n.speed_mbps = (int)sp;
        out.push_back(n);
    }
    prev_net_ = prev;
    // default route first, then interfaces with an address, then the rest
    std::stable_sort(out.begin(), out.end(), [](const NetIf &a, const NetIf &b) {
        if (a.is_default != b.is_default) return a.is_default;
        return !a.ipv4.empty() && b.ipv4.empty();
    });
    nets = out;
    double rx = 0, tx = 0;
    for (const auto &n : nets)
        if (n.is_default) {
            rx = n.rx_bps;
            tx = n.tx_bps;
        }
    h_rx.push(rx);
    h_tx.push(tx);
}

void SysStats::sample_disk(double dt) {
    if (root_disk.empty()) return;
    std::string s;
    if (!read_file("/proc/diskstats", s)) return;
    std::istringstream in(s);
    std::string line;
    while (std::getline(in, line)) {
        auto f = split_ws(line);
        if (f.size() < 14 || f[2] != root_disk) continue;
        uint64_t rd = std::strtoull(f[5].c_str(), nullptr, 10) * 512;
        uint64_t wr = std::strtoull(f[9].c_str(), nullptr, 10) * 512;
        uint64_t ticks = std::strtoull(f[12].c_str(), nullptr, 10);
        if (dt > 0 && prev_ms_ && prev_rd_) {
            disk_read_bps = (double)(rd - prev_rd_) / dt;
            disk_write_bps = (double)(wr - prev_wr_) / dt;
            disk_util = std::min(100.0, (double)(ticks - prev_ticks_) / (dt * 10.0));
        }
        prev_rd_ = rd;
        prev_wr_ = wr;
        prev_ticks_ = ticks;
        break;
    }
    h_read.push(disk_read_bps);
    h_write.push(disk_write_bps);
}

void SysStats::sample_fs() {
    static const std::set<std::string> real = {"ext2", "ext3", "ext4", "vfat", "btrfs", "xfs",
                                               "f2fs", "exfat", "ntfs3", "zfs"};
    std::string mounts;
    if (!read_file("/proc/mounts", mounts)) return;
    std::istringstream in(mounts);
    std::string dev, mnt, type, rest;
    std::vector<FsInfo> out;
    std::set<std::string> seen_dev;
    while (in >> dev >> mnt >> type && std::getline(in, rest)) {
        if (!real.count(type) || seen_dev.count(dev)) continue;
        // /proc/mounts escapes spaces as \040
        size_t esc;
        while ((esc = mnt.find("\\040")) != std::string::npos) mnt.replace(esc, 4, " ");
        struct statvfs sv{};
        if (statvfs(mnt.c_str(), &sv) != 0 || sv.f_blocks == 0) continue;
        seen_dev.insert(dev);
        FsInfo f;
        f.mount = mnt;
        f.device = dev;
        f.fstype = type;
        f.size = (double)sv.f_blocks * sv.f_frsize;
        f.avail = (double)sv.f_bavail * sv.f_frsize;
        f.used = f.size - (double)sv.f_bfree * sv.f_frsize;
        out.push_back(f);
    }
    std::stable_sort(out.begin(), out.end(), [](const FsInfo &a, const FsInfo &b) {
        if ((a.mount == "/") != (b.mount == "/")) return a.mount == "/";
        return a.size > b.size;
    });
    filesystems = out;
}

}  // namespace lcdhat
