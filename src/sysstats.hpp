// Host health straight from /proc and sysfs, sampled once a second.
#pragma once

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace lcdhat {

struct NetIf {
    std::string name, ipv4;
    bool up = false, is_default = false, wireless = false;
    int speed_mbps = 0;      // wired link speed, 0 if unknown
    int signal_dbm = 0;      // wireless, 0 if unknown
    double rx_bps = 0, tx_bps = 0;
    uint64_t rx_total = 0, tx_total = 0;
};

struct FsInfo {
    std::string mount, device, fstype;
    double size = 0, used = 0, avail = 0;
    double frac() const { return size > 0 ? used / size : 0; }
};

struct History {
    std::deque<double> v;
    size_t cap = 90;
    void push(double x) {
        v.push_back(x);
        while (v.size() > cap) v.pop_front();
    }
};

struct SysStats {
    // CPU / thermal
    double cpu = 0;                 // percent, all cores
    std::vector<double> cores;      // percent per core
    double freq_mhz = 0, max_mhz = 0;
    double temp_c = 0;
    int fan_rpm = -1;               // -1: no fan hwmon
    double load[3] = {0, 0, 0};
    int ncpu = 1;
    // memory
    double mem_total = 0, mem_avail = 0, mem_cached = 0, swap_total = 0, swap_free = 0;
    // misc
    double uptime_s = 0;
    int procs = 0, running = 0;
    bool reboot_required = false;
    std::string hostname, kernel, os_name, model, arch;
    // network
    std::vector<NetIf> nets;
    // storage
    std::vector<FsInfo> filesystems;  // real filesystems, "/" first
    std::string root_disk, disk_model;
    double disk_size = 0;
    double disk_read_bps = 0, disk_write_bps = 0, disk_util = 0;  // util percent
    double nvme_temp_c = -1;
    // histories (one sample per second)
    History h_cpu, h_temp, h_rx, h_tx, h_read, h_write;

    void init();
    void sample();

private:
    struct CpuTimes {
        uint64_t idle = 0, total = 0;
    };
    std::vector<CpuTimes> prev_cpu_;
    struct NetPrev {
        uint64_t rx = 0, tx = 0;
    };
    std::vector<std::pair<std::string, NetPrev>> prev_net_;
    uint64_t prev_rd_ = 0, prev_wr_ = 0, prev_ticks_ = 0;
    int64_t prev_ms_ = 0;
    int64_t last_fs_ms_ = -100000;
    std::string thermal_path_, fan_path_, nvme_temp_path_;

    void sample_cpu();
    void sample_mem();
    void sample_net(double dt);
    void sample_disk(double dt);
    void sample_fs();
};

}  // namespace lcdhat
