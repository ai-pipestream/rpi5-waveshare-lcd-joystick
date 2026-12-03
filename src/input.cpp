#include "input.hpp"

#include "util.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

namespace lcdhat {
namespace {

constexpr int kBits = KEY_MAX / 8 + 1;

bool test_bit(const unsigned char *bits, int n) { return bits[n / 8] & (1 << (n % 8)); }

struct NamedKey {
    Key key;
    const char *name;
};
constexpr NamedKey kNames[] = {
    {Key::Up, "up"},       {Key::Down, "down"}, {Key::Left, "left"}, {Key::Right, "right"},
    {Key::Press, "press"}, {Key::K1, "key1"},   {Key::K2, "key2"},   {Key::K3, "key3"},
};

}  // namespace

const char *key_name(Key k) {
    for (const auto &n : kNames)
        if (n.key == k) return n.name;
    return "?";
}

bool key_from_name(const std::string &name, Key &out) {
    std::string l = lower(name);
    for (const auto &n : kNames)
        if (l == n.name) {
            out = n.key;
            return true;
        }
    return false;
}

int default_code(Key k) {
    switch (k) {
        case Key::Up: return BTN_DPAD_UP;
        case Key::Down: return BTN_DPAD_DOWN;
        case Key::Left: return BTN_DPAD_LEFT;
        case Key::Right: return BTN_DPAD_RIGHT;
        case Key::Press: return BTN_TRIGGER_HAPPY4;
        case Key::K1: return BTN_TRIGGER_HAPPY1;
        case Key::K2: return BTN_TRIGGER_HAPPY2;
        case Key::K3: return BTN_TRIGGER_HAPPY3;
    }
    return 0;
}

bool Input::map_code(int code, Key &k) const {
    for (const auto &n : kNames)
        if (default_code(n.key) == code) {
            k = n.key;
            return true;
        }
    if (!keyboard_) return false;
    switch (code) {
        case KEY_UP: k = Key::Up; return true;
        case KEY_DOWN: k = Key::Down; return true;
        case KEY_LEFT: k = Key::Left; return true;
        case KEY_RIGHT: k = Key::Right; return true;
        case KEY_ENTER: case KEY_KPENTER: case KEY_SPACE: k = Key::Press; return true;
        case KEY_F1: case KEY_1: k = Key::K1; return true;
        case KEY_F2: case KEY_2: k = Key::K2; return true;
        case KEY_F3: case KEY_3: k = Key::K3; return true;
        default: return false;
    }
}

Input::~Input() {
    for (auto &[fd, d] : devs_) {
        if (d.grabbed) ioctl(fd, EVIOCGRAB, 0);
        close(fd);
    }
    if (inotify_ >= 0) close(inotify_);
}

bool Input::start(std::string &err) {
    inotify_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (inotify_ < 0 || inotify_add_watch(inotify_, "/dev/input", IN_CREATE | IN_ATTRIB) < 0) {
        err = std::string("inotify on /dev/input: ") + strerror(errno);
        return false;
    }
    if (DIR *d = opendir("/dev/input")) {
        while (dirent *e = readdir(d))
            if (starts_with(e->d_name, "event")) try_open(std::string("/dev/input/") + e->d_name);
        closedir(d);
    }
    return true;
}

bool Input::try_open(const std::string &node) {
    for (const auto &[fd, d] : devs_)
        if (d.node == node) return true;
    int fd = open(node.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;  // permissions may not be set yet; IN_ATTRIB retries

    unsigned char keys[kBits] = {};
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys) < 0) {
        close(fd);
        return false;
    }
    bool ours = false, others = false;
    for (int c = 1; c < KEY_MAX; ++c) {
        if (!test_bit(keys, c)) continue;
        Key k;
        bool hat_code = false;
        for (const auto &n : kNames)
            if (default_code(n.key) == c) hat_code = true;
        if (hat_code || (keyboard_ && map_code(c, k)))
            ours = true;
        if (!hat_code) others = true;
    }
    if (!ours) {
        close(fd);
        return false;
    }
    char name[128] = "?";
    ioctl(fd, EVIOCGNAME(sizeof name), name);
    Dev d;
    d.node = node;
    d.name = name;
    // Only grab devices that are purely HAT keys; never steal a real keyboard.
    if (!others && ioctl(fd, EVIOCGRAB, 1) == 0) d.grabbed = true;
    devs_[fd] = d;
    std::fprintf(stderr, "lcdhat: input %s (%s)%s\n", node.c_str(), name, d.grabbed ? " grabbed" : "");
    return true;
}

std::vector<int> Input::fds() const {
    std::vector<int> v;
    if (inotify_ >= 0) v.push_back(inotify_);
    for (const auto &[fd, d] : devs_) v.push_back(fd);
    return v;
}

std::vector<KeyEvent> Input::handle(int fd) {
    std::vector<KeyEvent> out;
    if (fd == inotify_) {
        alignas(inotify_event) char buf[4096];
        ssize_t n;
        while ((n = read(inotify_, buf, sizeof buf)) > 0) {
            for (char *p = buf; p < buf + n;) {
                auto *ev = reinterpret_cast<inotify_event *>(p);
                if (ev->len && starts_with(ev->name, "event")) try_open(std::string("/dev/input/") + ev->name);
                p += sizeof(inotify_event) + ev->len;
            }
        }
        return out;
    }
    input_event ev[32];
    for (;;) {
        ssize_t n = read(fd, ev, sizeof ev);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) break;
        if (n <= 0) {  // device went away (ENODEV) or EOF
            auto it = devs_.find(fd);
            if (it != devs_.end()) {
                std::fprintf(stderr, "lcdhat: input %s removed\n", it->second.node.c_str());
                devs_.erase(it);
            }
            close(fd);
            break;
        }
        for (size_t i = 0; i < (size_t)n / sizeof(input_event); ++i) {
            if (ev[i].type != EV_KEY || ev[i].value == 2) continue;  // ignore autorepeat
            Key k;
            if (map_code(ev[i].code, k)) out.push_back({k, ev[i].value == 1});
        }
    }
    return out;
}

std::string Input::describe() const {
    std::string s;
    for (const auto &[fd, d] : devs_) s += (s.empty() ? "" : " ") + basename_of(d.node) + "(" + d.name + ")";
    return s.empty() ? "none" : s;
}

}  // namespace lcdhat
