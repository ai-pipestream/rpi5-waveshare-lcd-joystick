# rpi5-waveshare-lcd-joystick

Status and control panel for a Raspberry Pi 5 agent worker on a Waveshare
**1.3inch LCD HAT** (240x240 IPS, ST7789VW, 5-way joystick, KEY1/KEY2/KEY3).
A 3x3 grid of tiles you move through in every direction with the joystick:
host health, NVMe, network and Tailscale, weather, which agents are running
and what they are working on. The three keys are soft keys whose current
meaning is always drawn on screen right next to them.

Native C++17: Cairo and Pango (the GNOME drawing stack) render into a KMS dumb
buffer through libdrm, and the keys are read from evdev. One small binary
(about 600 KB), no browser, no interpreter, no X or Wayland session needed.
The kernel does the hardware work: the `panel-mipi-dbi` DRM driver runs the
ST7789 over SPI, and `gpio-keys` turns the joystick and keys into input events.
It is a sibling of [ai-rpi-touch-kiosk](https://github.com/ai-pipestream/ai-rpi-touch-kiosk),
which does the same job for an 800x480 touch panel.

## Is there anything native for this these days?

Yes, and the kernel is where it starts. Old Waveshare demos use Python with
RPi.GPIO and spidev; RPi.GPIO does not work on the Pi 5, whose GPIO sits on the
RP1 chip. What exists now:

**Kernel side (makes any native toolkit possible)**

- `panel-mipi-dbi` + the `mipi-dbi-spi` overlay (in Raspberry Pi kernels): a
  generic DRM driver for SPI panels such as the ST7789, ILI9341 and friends. The
  controller's init sequence is a small firmware file, so no panel-specific
  kernel code is needed. The LCD becomes an ordinary `/dev/dri/cardN`.
  This project uses it.
- `fbtft` (`fb_st7789v`, e.g. the `minipitft13` overlay for Adafruit's 240x240):
  still shipped, but it lives in staging and is fbdev-only.
- `gpio-key` overlay: each key becomes a `gpio-keys` evdev device with the pull-up
  done in the device tree. libgpiod v2 is the userspace alternative on the Pi 5.

**Drawing on a 240x240 panel without a desktop**

| Option | Language | Notes |
|---|---|---|
| Cairo + Pango on a DRM dumb buffer | C / C++ | What this project does. All in Debian. Excellent anti-aliased text, which is what decides legibility at 1.3 inches. You write the UI logic yourself. |
| [Slint](https://slint.dev) | Rust, C++ | Declarative UI toolkit built for small embedded screens, with a software renderer and a LinuxKMS backend. The best "real toolkit" choice today if you want widgets and a .slint UI file; needs cargo/crates or a prebuilt SDK. |
| [LVGL](https://lvgl.io) | C (usable from C++) | The most common embedded GUI library; v9 has Linux DRM/fbdev and evdev drivers built in. Not packaged in Debian, you vendor it. |
| `embedded-graphics` + `mipidsi` | Rust | Drives the ST7789 directly from userspace over spidev and GPIO, bypassing the kernel display driver. Fine for microcontroller-style code. |
| Qt 6 (`linuxfb` / `eglfs`, Qt Quick software renderer) | C++ | Works on KMS without a desktop; heavy for a 240x240 status screen. |
| GTK4 / libadwaita | C / C++ | Needs a Wayland compositor (e.g. `cage`) on the SPI card; GTK's widget sizes and pointer/touch model do not suit a 240x240 joystick UI, and GTK4 has no framebuffer backend. |

**Why this one:** it matches the kiosk (C++ and CMake), uses the GNOME stack the
way GTK itself draws (Cairo/Pango), installs entirely from Debian trixie with
`apt` (no toolchain download on every worker), and leaves SPI and GPIO to the
kernel, so the program has no pin-twiddling code and the RP1 differences of the
Pi 5 do not matter. Slint would be the pick for a richer widget UI or if the
rest of the fleet tooling moves to Rust.

## Hardware

Waveshare 1.3inch LCD HAT: ST7789VW controller, 240x240 IPS, 4-wire SPI
(write-only, MISO not connected), RGB565. Joystick on the left of the screen,
KEY1/KEY2/KEY3 stacked top to bottom on the right. Keys are active low and use
the Pi's internal pull-ups. Waveshare's wiki is behind a bot check; these
numbers come from Waveshare's product page and manual and match their demo code.

| Function | BCM GPIO | Header pin | Kernel side |
|---|---|---|---|
| LCD SCLK | 11 (SPI0 SCLK) | 23 | spi0 |
| LCD MOSI | 10 (SPI0 MOSI) | 19 | spi0 |
| LCD CS | 8 (SPI0 CE0) | 24 | spi0.0 |
| LCD DC | 25 | 22 | `dc-gpio=25` |
| LCD RST | 27 | 13 | `reset-gpio=27` |
| LCD BL (backlight) | 24 | 18 | `backlight-gpio=24` (gpio-backlight, on/off) |
| Joystick up | 6 | 31 | gpio-key, BTN_DPAD_UP (544) |
| Joystick down | 19 | 35 | gpio-key, BTN_DPAD_DOWN (545) |
| Joystick left | 5 | 29 | gpio-key, BTN_DPAD_LEFT (546) |
| Joystick right | 26 | 37 | gpio-key, BTN_DPAD_RIGHT (547) |
| Joystick press | 13 | 33 | gpio-key, BTN_TRIGGER_HAPPY4 (707) |
| KEY1 | 21 | 40 | gpio-key, BTN_TRIGGER_HAPPY1 (704) |
| KEY2 | 20 | 38 | gpio-key, BTN_TRIGGER_HAPPY2 (705) |
| KEY3 | 16 | 36 | gpio-key, BTN_TRIGGER_HAPPY3 (706) |

The key codes are deliberately gamepad-style `BTN_*` codes, not keyboard keys,
so a desktop session on the same Pi does not react to them; lcdhat also grabs
those devices.

## Install

```sh
git clone https://github.com/ai-pipestream/rpi5-waveshare-lcd-joystick.git
cd rpi5-waveshare-lcd-joystick
./install.sh          # as your normal user; it uses sudo where needed
sudo reboot           # first time only, to load the overlays
```

`install.sh` installs the build dependencies (`build-essential cmake pkg-config
libcairo2-dev libpango1.0-dev libdrm-dev libcurl4-openssl-dev
nlohmann-json3-dev`), builds with CMake, and installs:

| What | Where |
|---|---|
| the program | `/usr/local/bin/lcdhat` |
| panel init sequence, compiled from `extras/waveshare-1in3-lcd-hat.txt` | `/lib/firmware/waveshare-1in3-lcd-hat.bin` |
| overlay block from `extras/config.txt.snippet`, between marker lines, after a dated backup | `/boot/firmware/config.txt` (backup `config.txt.bak-YYYY-MM-DD`) |
| udev rule that keeps the desktop off the panel | `/etc/udev/rules.d/99-lcdhat.rules` |
| settings (only if missing) | `/etc/lcdhat.conf` |
| sudo rule for exactly `systemctl reboot`, `poweroff` and `restart <services>` | `/etc/sudoers.d/lcdhat` |
| service, running as the user who ran the installer | `/etc/systemd/system/lcdhat.service` |

`./install.sh --no-boot-config` leaves config.txt alone. `./install.sh --remove`
undoes everything (config.txt is backed up first), keeping `/etc/lcdhat.conf`.

Build by hand:

```sh
sudo apt install build-essential cmake pkg-config libcairo2-dev libpango1.0-dev \
    libdrm-dev libcurl4-openssl-dev nlohmann-json3-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
```

### config.txt

This is what the installer adds (`extras/config.txt.snippet`):

```ini
[all]
dtoverlay=mipi-dbi-spi,spi0-0,speed=40000000,write-only
dtparam=compatible=waveshare-1in3-lcd-hat\0panel-mipi-dbi-spi
dtparam=width=240,height=240,width-mm=23,height-mm=23
dtparam=reset-gpio=27,dc-gpio=25,backlight-gpio=24
dtoverlay=gpio-key,gpio=6,keycode=544,label=JOY_UP
dtoverlay=gpio-key,gpio=19,keycode=545,label=JOY_DOWN
dtoverlay=gpio-key,gpio=5,keycode=546,label=JOY_LEFT
dtoverlay=gpio-key,gpio=26,keycode=547,label=JOY_RIGHT
dtoverlay=gpio-key,gpio=13,keycode=707,label=JOY_PRESS
dtoverlay=gpio-key,gpio=21,keycode=704,label=KEY1
dtoverlay=gpio-key,gpio=20,keycode=705,label=KEY2
dtoverlay=gpio-key,gpio=16,keycode=706,label=KEY3
```

The `compatible` value makes `panel-mipi-dbi` load
`/lib/firmware/waveshare-1in3-lcd-hat.bin`. That file is Waveshare's own ST7789
register setup (MADCTL 0x70, RGB565, inversion on for IPS, sleep out, display
on) in the driver's format: the 15-byte magic `MIPI DBI`, a version byte, then
`command, parameter count, parameters...`, with command 0x00 meaning "sleep N ms".
`dtparam=spi=on` is not needed; the overlay enables SPI0 itself.

## Using it

```
 +-----------+-----------+-----------+
 |  WEATHER  |   TASKS   |  NETWORK  |      joystick moves between tiles,
 +-----------+-----------+-----------+      wrapping around at every edge;
 |  AGENTS   | OVERVIEW  |  CPU/TEMP |      the 3x3 map on the right shows
 +-----------+-----------+-----------+      where you are. Overview (centre)
 |  STORAGE  |  MEMORY   |  SYSTEM   |      is the home tile.
 +-----------+-----------+-----------+
```

The right edge of the screen has three tabs labelled **1**, **2**, **3**,
level with KEY1, KEY2 and KEY3. The label on a tab is what that key does now.

| Where | KEY1 | KEY2 | KEY3 | Joystick |
|---|---|---|---|---|
| Tiles | MENU | the tile's action (below) | SLEEP: backlight off now | move; press = KEY2 |
| Lists | BACK | OK / INFO for the selected row | STOP the selected process (agents, top lists) or CLOSE | up/down select, right/press = KEY2, left = back |
| Details | BACK | | STOP (if it is your process) or CLOSE | up/down scroll, left = back |
| Confirm | NO | | **hold 1.5 s** to confirm | left = cancel |

Tile actions on KEY2: Overview **TASKS**, Agents **LIST**, Tasks **LIST**,
CPU/Temp **TOP** (processes by CPU), Memory **TOP** (by memory), Storage
**DISKS**, Network **PEERS** (Tailscale peers), Weather **RELOAD**, System
**POWER**.

Every destructive action asks first and needs KEY3 held for 1.5 seconds while
a bar fills: reboot, shut down, restarting a service, and stopping an agent or
process (SIGTERM, only for processes owned by the panel's user). A confirm
screen nobody touches cancels itself after 20 seconds.

**MENU** (KEY1): keep screen on, screen-off timeout (1, 5, 15, 60 min, never),
contrast (High or Soft), rotate the picture in 90-degree steps, Power &
services, About.

**Backlight**: after 90 s without a key press the picture dims to half (the
HAT's backlight pin is on/off only, so dimming darkens the image), after 5 min
the backlight goes off. KEY3 on a tile switches it off at once. Any key wakes the
screen, and that wake-up press does nothing else. When a Claude Code session
goes idle the screen wakes and shows a notice for 15 s.

### Tiles

- **Overview**: uptime and load, CPU, temperature, memory, NVMe free space,
  agents busy/idle, LAN address and Tailscale state, and the most important
  alert (under-voltage, throttling, hot CPU, full disk, reboot required).
- **Agents**: every running agent CLI, busy (green) or idle (grey), CPU of its
  whole process tree, and what it is on: Claude session name, tmux pane title,
  or project directory, plus the command it is running right now.
- **Tasks**: what is being worked on: one row per agent with its state and how
  long it has been in it, then tmux panes that are not running an agent.
- **CPU & Temp**: total and per-core load, clock, 90 s history, SoC
  temperature with history, fan speed, load averages, throttling state.
- **Memory**: RAM and swap with the largest processes.
- **Storage**: NVMe model and temperature, root filesystem, read/write rates and
  utilisation with history, other mounted filesystems.
- **Network**: default interface, address, link speed, traffic with history,
  Tailscale address and peers online, other interfaces.
- **Weather**: now and three days from wttr.in, located by IP address unless
  `weather_location` is set; Fahrenheit in the US, Celsius elsewhere.
- **System**: model, OS, kernel, uptime and process count, power state,
  whether a reboot is pending, and the state of the services listed in
  `lcdhat.conf` (system units, and user units such as an agent supervisor).
  KEY2 **POWER** restarts any of them, reboots or shuts down.

## Configuration

`/etc/lcdhat.conf` (copied from `extras/lcdhat.conf`, commented there):
`theme`, rotation, dim/off timeouts, dim level, which agents to look for (default
`claude codex cursor-agent kimi muse junie`), weather location and units, and
`services`: units shown on the System tile and restartable from POWER
(default `tailscaled`). Prefix a user unit with `user:`, for example
`services = tailscaled user:lanthorn-junie`; those run as the service user
without sudo. Rerun `install.sh` after changing `services` so the sudoers rule
matches. Rotation, timeout,
keep-awake and contrast changed from the on-screen menu are saved in
`/var/lib/lcdhat/state`.

### Colours

All colours come from one table per theme in `src/draw.cpp` (`kThemes`), and
`theme =` in `lcdhat.conf` or MENU > Contrast switches between them:

| | high (default) | soft |
|---|---|---|
| background | `#000000` | `#101418` |
| primary text | `#ffffff` | `#e6edf3` |
| values, second tier | `#f2f2f2` | `#c9d1d9` |
| secondary text | `#d4d8de` | `#8b949e` |
| tertiary text | `#a8aeb6` | `#5a6370` |
| accent / good / warn / bad | `#2a8cff` `#22e05c` `#ffc400` `#ff3838` | `#4493f8` `#3fb950` `#f0b429` `#ff5c5c` |
| type | regular text drawn bold condensed, full hinting | regular weight, slight hinting |

The high theme exists because the soft one looked grey on the real panel.

## How it finds things

- **Agents**: one scan of `/proc` every 2 s. A process is an agent if its name or
  `argv[0]` is one of the configured names (`muse-bin-1.4` counts as `muse`), or,
  for node/python/bun launchers, an argument path contains it
  (cursor-agent runs as `node .../cursor-agent/.../index.js`). Helpers whose
  parent is the same agent are folded into it. Busy means more than 2 % CPU for
  the process tree, except for Claude Code, which publishes its own state in
  `~/.claude/sessions/<pid>.json` (`busy`/`idle`, session name, directory).
  lcdhat reads only those `.json` files and never the `.key` files next to them.
- **tmux**: `tmux list-panes -a` every 3 s, as the service user, to map agents to
  panes and show pane titles.
- **Host**: `/proc/stat`, `/proc/meminfo`, `/proc/diskstats`, `/proc/net/*`,
  `statvfs`, thermal and hwmon sysfs (`pwmfan`, `nvme`), `vcgencmd get_throttled`
  every 10 s.
- **Tailscale**: `tailscale status --json` every 10 s.
- Every external command runs on a worker thread with a timeout, so a hung
  `tailscale` or a slow weather server never freezes the panel.

## Testing without the HAT, or without touching it

```sh
lcdhat --shots /tmp/shots          # render every tile and screen to PNG with live data
sudo lcdhat --press right key2     # press keys through a virtual input device
sudo lcdhat --press hold:key3:1800 # hold a key
sudo systemctl kill -s USR1 lcdhat # running service writes /run/lcdhat/screen.png
journalctl -u lcdhat -f
```

The PNGs show what lcdhat draws, not what the glass shows: only looking at the
panel tells you whether the panel works.

## Troubleshooting

- **Panel stays dark**: `journalctl -u lcdhat` and `dmesg | grep -i mipi`. "No
  config file found for compatible" means the firmware file is missing; no
  `panel-mipi-dbi` card at all means the overlay block is not in config.txt or
  the Pi has not been rebooted since. A connected DRM connector proves nothing
  here: the driver always reports the panel as connected.
- **Picture sideways or upside down, or the key labels are on the wrong side**:
  MENU > Rotate screen, or `rotation =` in `/etc/lcdhat.conf`.
- **Still looks washed out**: the init sequence is Waveshare's, and its gamma
  tables (E0/E1) match the ones in Pimoroni's driver for the same class of
  240x240 ST7789 IPS panel; the two differ only in VCOM (0xBB: Waveshare 0x19,
  Pimoroni 0x37) and gate voltages (0xB7). You can try a value live, without a
  reboot: `echo "bb 37" | sudo tee /sys/kernel/debug/dri/N/command`, where
  `/dev/dri/lcdhat` points at `cardN`. It is undone the next time the screen
  wakes or the Pi boots, because the driver resets the panel and replays the
  firmware file. To keep a value, edit the `0xbb` line in
  `extras/waveshare-1in3-lcd-hat.txt`, rerun `install.sh` and reboot.
- **Colours look inverted**: remove the `0x21` line (INVON) from
  `extras/waveshare-1in3-lcd-hat.txt` and rerun `install.sh`.
- **"another process holds DRM master"**: a compositor or the boot splash has
  the panel. The unit starts after plymouth, and systemd restarts lcdhat every
  3 s until it can draw. If it persists, check that
  `/etc/udev/rules.d/99-lcdhat.rules` is installed and reboot.
- **Keys do nothing**: `grep -A4 button@ /proc/bus/input/devices` should list
  eight gpio-keys devices; `journalctl -u lcdhat | grep input` shows which
  devices lcdhat opened.

## Layout

```
src/main.cpp        arguments, --press (uinput) and --shots
src/app.cpp         tiles, lists, confirm, soft keys, backlight, main loop
src/display.cpp     KMS: dumb RGB565 buffer, damage-only flushes, blanking
src/input.cpp       evdev discovery (inotify), grabbing, key mapping
src/sysstats.cpp    /proc and sysfs sampling
src/agents.cpp      process scan, agent detection, Claude session state
src/background.cpp  worker threads: tmux, tailscale, vcgencmd, weather, actions
src/draw.cpp        Cairo/Pango helpers, bars, sparklines, weather icons
extras/             panel init sequence, config.txt block, udev rule, lcdhat.conf
systemd/            lcdhat.service
```

The data side (`sysstats`, `agents`, `background`) knows nothing about the
panel, and the UI draws into an ordinary Cairo image surface; only
`display.cpp` touches KMS. `--shots` runs everything with no panel at all, and
another output (a different panel, or an e-paper display with its own layout)
would replace `display.cpp` and the drawing code without touching the data
side.

License: Apache 2.0.
