// evdev input. The HAT's joystick and keys are gpio-keys devices created by
// the gpio-key overlay (one input device per key). Any /dev/input/event* that
// reports one of our key codes is opened; devices that report nothing else are
// grabbed so the desktop never sees them. New devices are picked up through
// inotify, so the order in which the overlay and the service start is irrelevant.
#pragma once

#include <map>
#include <string>
#include <vector>

namespace lcdhat {

enum class Key { Up, Down, Left, Right, Press, K1, K2, K3 };
const char *key_name(Key k);
bool key_from_name(const std::string &name, Key &out);

// Codes the config.txt lines in the README assign (linux/input-event-codes.h).
// BTN_* codes are used on purpose: they are not keyboard keys, so a desktop
// session that happens to see the device does not react to them.
int default_code(Key k);

struct KeyEvent {
    Key key;
    bool down;
};

class Input {
public:
    explicit Input(bool accept_keyboard) : keyboard_(accept_keyboard) {}
    ~Input();
    bool start(std::string &err);
    // Fds to poll for POLLIN: the inotify fd first, then devices.
    std::vector<int> fds() const;
    // Read whatever is pending on `fd`; returns key events.
    std::vector<KeyEvent> handle(int fd);
    std::string describe() const;  // "event3(button@15) ..." for logs

private:
    bool try_open(const std::string &node);
    bool map_code(int code, Key &k) const;

    bool keyboard_;
    int inotify_ = -1;
    struct Dev {
        std::string node, name;
        bool grabbed = false;
    };
    std::map<int, Dev> devs_;  // fd -> device
};

}  // namespace lcdhat
