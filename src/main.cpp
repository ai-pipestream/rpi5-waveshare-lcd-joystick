// lcdhat: status and control panel for a Raspberry Pi agent worker on a
// Waveshare 1.3inch LCD HAT (ST7789VW 240x240, 5-way joystick, KEY1-KEY3).
//
// The kernel does the hardware: panel-mipi-dbi drives the ST7789 over SPI0 as
// a DRM device, and gpio-keys turns the joystick and keys into evdev events.
// This program draws with Cairo/Pango into a dumb buffer and reads evdev.

#include "app.hpp"
#include "config.hpp"
#include "draw.hpp"
#include "input.hpp"

#include <curl/curl.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace lcdhat;

namespace {

void usage() {
    std::printf(
        "usage: lcdhat [--config FILE] [--headless]\n"
        "       lcdhat --shots DIR [--config FILE]     render every screen to PNG files and exit\n"
        "       lcdhat --press KEY... (needs root)    press HAT keys through a virtual input device\n"
        "\n"
        "KEY is up, down, left, right, press, key1, key2, key3; hold:KEY:MS holds a key,\n"
        "wait:MS pauses. Example: sudo lcdhat --press right key2 down hold:key3:1800\n"
        "kill -USR1 the running service to write its current screen to $RUNTIME_DIRECTORY/screen.png.\n");
}

void emit(int fd, int type, int code, int value) {
    input_event ev{};
    ev.type = (unsigned short)type;
    ev.code = (unsigned short)code;
    ev.value = value;
    ssize_t r = write(fd, &ev, sizeof ev);
    (void)r;
}

int press(const std::vector<std::string> &seq) {
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        std::perror("open /dev/uinput (run with sudo)");
        return 1;
    }
    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    for (Key k : {Key::Up, Key::Down, Key::Left, Key::Right, Key::Press, Key::K1, Key::K2, Key::K3})
        ioctl(fd, UI_SET_KEYBIT, default_code(k));
    uinput_setup us{};
    us.id.bustype = BUS_VIRTUAL;
    us.id.vendor = 0x1d6b;
    us.id.product = 0x0104;
    std::snprintf(us.name, sizeof us.name, "lcdhat virtual keys");
    if (ioctl(fd, UI_DEV_SETUP, &us) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        std::perror("uinput create");
        return 1;
    }
    usleep(800 * 1000);  // give lcdhat time to notice and open the new device
    int rc = 0;
    for (const auto &tok : seq) {
        if (tok.rfind("wait:", 0) == 0) {
            usleep(std::atoi(tok.c_str() + 5) * 1000);
            continue;
        }
        std::string name = tok;
        int hold = 80;
        if (tok.rfind("hold:", 0) == 0) {
            size_t c = tok.find(':', 5);
            name = tok.substr(5, c == std::string::npos ? std::string::npos : c - 5);
            hold = c == std::string::npos ? 1000 : std::atoi(tok.c_str() + c + 1);
        }
        Key k;
        if (!key_from_name(name, k)) {
            std::fprintf(stderr, "unknown key '%s'\n", name.c_str());
            rc = 2;
            continue;
        }
        emit(fd, EV_KEY, default_code(k), 1);
        emit(fd, EV_SYN, SYN_REPORT, 0);
        usleep(hold * 1000);
        emit(fd, EV_KEY, default_code(k), 0);
        emit(fd, EV_SYN, SYN_REPORT, 0);
        usleep(300 * 1000);
    }
    usleep(200 * 1000);
    ioctl(fd, UI_DEV_DESTROY);
    close(fd);
    return rc;
}

}  // namespace

int main(int argc, char **argv) {
    std::string config_path = "/etc/lcdhat.conf", shots_dir;
    bool headless = false;
    std::vector<std::string> press_seq;
    bool pressing = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (pressing) {
            press_seq.push_back(a);
        } else if (a == "--config" && i + 1 < argc) {
            config_path = argv[++i];
        } else if (a == "--headless") {
            headless = true;
        } else if (a == "--shots" && i + 1 < argc) {
            shots_dir = argv[++i];
            headless = true;
        } else if (a == "--press") {
            pressing = true;
        } else if (a == "--version") {
            std::printf("lcdhat %s\n", VERSION);
            return 0;
        } else {
            usage();
            return a == "--help" || a == "-h" ? 0 : 2;
        }
    }
    if (pressing) return press(press_seq);

    setvbuf(stderr, nullptr, _IOLBF, 0);
    Config cfg;
    std::string err;
    if (!cfg.load(config_path, err)) std::fprintf(stderr, "lcdhat: %s\n", err.c_str());
    cfg.load_state();
    if (!set_theme(cfg.theme)) {
        std::fprintf(stderr, "lcdhat: unknown theme '%s', using high\n", cfg.theme.c_str());
        cfg.theme = "high";
        set_theme(cfg.theme);
    }
    curl_global_init(CURL_GLOBAL_DEFAULT);

    int rc;
    {
        App app(cfg);
        if (!app.init(headless, err)) {
            std::fprintf(stderr, "lcdhat: %s\n", err.c_str());
            return 1;
        }
        if (!shots_dir.empty()) {
            rc = app.shots(shots_dir) ? 0 : 1;
            std::fprintf(stderr, "lcdhat: wrote screens to %s\n", shots_dir.c_str());
        } else {
            rc = app.run();
        }
    }
    curl_global_cleanup();
    return rc;
}
