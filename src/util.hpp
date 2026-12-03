// Small helpers shared by every part of lcdhat: file reads, string bits,
// human-readable numbers, clocks and a child-process runner with a timeout.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace lcdhat {

bool read_file(const std::string &path, std::string &out);
std::string read_text(const std::string &path);  // trimmed, "" on failure
bool read_long(const std::string &path, long long &v);

std::string trim(const std::string &s);
std::vector<std::string> split_ws(const std::string &s);
bool starts_with(const std::string &s, const std::string &prefix);
std::string basename_of(const std::string &path);
std::string lower(std::string s);

std::string human_bytes(double n);           // "1.2G", "512M", "980K"
std::string human_rate(double bytes_per_s);  // "1.2M/s"
std::string human_duration(double seconds);  // "3d 4h", "4h 12m", "12m", "45s"

int64_t now_ms();   // CLOCK_MONOTONIC
int64_t wall_ms();  // CLOCK_REALTIME

struct RunResult {
    int status = -1;         // exit status, or -1 if it could not run / was killed
    bool timed_out = false;
    std::string out;         // stdout and stderr, merged
};

// Run argv (PATH lookup) and capture its output. Kills the whole process group
// on timeout. Safe to call from any thread.
RunResult run_capture(const std::vector<std::string> &argv, int timeout_ms,
                      size_t max_out = 1 << 20);

std::string home_dir();

}  // namespace lcdhat
