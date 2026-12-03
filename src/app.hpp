// The panel application: a 3x3 grid of tiles moved through with the joystick,
// list / detail / confirm screens on top of it, three soft keys whose labels
// are drawn beside the physical KEY1-KEY3, and backlight handling.
#pragma once

#include "agents.hpp"
#include "background.hpp"
#include "config.hpp"
#include "display.hpp"
#include "draw.hpp"
#include "input.hpp"
#include "sysstats.hpp"

#include <cairo.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace lcdhat {

constexpr const char *VERSION = "1.0.0";

class App {
public:
    explicit App(Config &cfg) : cfg_(cfg), input_(cfg.keyboard) {}
    ~App();
    // headless: no panel, render only (for --shots and development).
    bool init(bool headless, std::string &err);
    int run();
    bool shots(const std::string &dir);

private:
    enum class Tile { Overview, Agents, Tasks, Health, Memory, Storage, Network, Weather, System };
    enum class View { List, Info, Confirm, Message };
    enum class ListId { Menu, Power, Agents, Tasks, TopCpu, TopMem, Disks, Peers };
    enum class Power { On, Dim, Off };

    struct Item {
        std::string id, title, sub, right;
        uint32_t dot = 0;            // 0 = no status dot
        uint32_t title_color = col::text;
        uint32_t right_color = col::soft;
        int pid = 0;                 // > 0: a process that may be stopped
    };
    struct Layer {
        View view = View::List;
        ListId list = ListId::Menu;
        std::string sel_id;
        int sel = 0, scroll = 0;
        // Info
        std::string title;
        std::vector<std::pair<std::string, std::string>> lines;
        int stop_pid = 0;
        std::string stop_name;
        // Confirm
        std::string body, yes;
        std::function<void()> action;
        int64_t hold_start = 0, opened = 0;
        // Message
        std::string msg;
    };
    struct SoftKeys {
        std::string k[3];
        uint32_t color[3] = {col::text, col::text, col::text};
    };

    // loop pieces
    void tick(int64_t now);
    void on_key(Key k, bool down, int64_t now);
    void nav(Key k);
    void update_power(int64_t now);
    void render();
    void snapshot(const std::string &path);
    void toast(const std::string &text, uint32_t color, int ms = 4000);

    // actions
    void tile_action();
    void open_list(ListId id);
    void open_info(const Item &it, ListId from);
    void activate(const Item &it, ListId from);
    void confirm(const std::string &title, const std::string &body, const std::string &yes,
                 std::function<void()> action);
    void stop_process(int pid, const std::string &name);
    void privileged(const std::vector<std::string> &cmd, const std::string &ok, const std::string &fail);

    // content
    std::vector<Item> items(ListId id);
    std::string list_title(ListId id) const;
    SoftKeys softkeys();
    std::vector<std::pair<std::string, uint32_t>> alerts() const;
    std::string throttle_text(uint32_t &color) const;

    // drawing
    void draw_header(Painter &p, const std::string &title, bool back);
    void draw_softkeys(Painter &p);
    void draw_tile(Painter &p, Tile t);
    void draw_overview(Painter &p);
    void draw_agents(Painter &p);
    void draw_tasks(Painter &p);
    void draw_health(Painter &p);
    void draw_memory(Painter &p);
    void draw_storage(Painter &p);
    void draw_network(Painter &p);
    void draw_weather(Painter &p);
    void draw_system(Painter &p);
    void draw_list(Painter &p, Layer &l);
    void draw_info(Painter &p, Layer &l);
    void draw_confirm(Painter &p, Layer &l);
    void draw_message(Painter &p, Layer &l);
    void draw_toast(Painter &p);
    void draw_row(Painter &p, int y, const std::string &label, const std::string &value, double frac,
                  uint32_t color);

    Tile tile() const;
    std::string tile_name(Tile t) const;

    Config &cfg_;
    Display display_;
    Input input_;
    SysStats sys_;
    Agents agents_;
    Background bg_;
    BgSnapshot bgs_;
    bool headless_ = true;
    int wake_fd_ = -1, sig_fd_ = -1;

    cairo_surface_t *surface_ = nullptr;
    int W = 240, H = 240;

    int tr_ = 1, tc_ = 1;  // grid position, centre = overview
    std::vector<Layer> stack_;

    Power power_ = Power::On;
    bool manual_off_ = false;
    int64_t last_input_ = 0;
    bool pressed_[8] = {};
    bool swallow_[8] = {};
    int64_t held_since_[8] = {}, last_repeat_ = 0;
    bool dirty_ = true;
    std::string last_error_;

    struct Toast {
        std::string text;
        uint32_t color = col::accent;
        int64_t until = 0;
    } toast_;
};

}  // namespace lcdhat
