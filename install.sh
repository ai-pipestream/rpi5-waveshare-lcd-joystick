#!/usr/bin/env bash
# Build and install lcdhat, the status/control panel for the Waveshare 1.3inch
# LCD HAT, on Raspberry Pi OS (Debian 13 trixie) on a Raspberry Pi 5.
#
#   ./install.sh                  everything below, then tells you whether to reboot
#   ./install.sh --no-boot-config same, but leave /boot/firmware/config.txt alone
#   ./install.sh --remove         undo it all (config.txt block removed with a backup)
#
# What it does:
#   1. apt: build-essential cmake pkg-config libcairo2-dev libpango1.0-dev
#      libdrm-dev libcurl4-openssl-dev nlohmann-json3-dev
#   2. builds with CMake and installs /usr/local/bin/lcdhat
#   3. compiles extras/waveshare-1in3-lcd-hat.txt into
#      /lib/firmware/waveshare-1in3-lcd-hat.bin (the panel's init sequence)
#   4. installs extras/99-lcdhat.rules so the desktop does not claim the panel
#   5. writes /etc/lcdhat.conf (only if missing)
#   6. /etc/sudoers.d/lcdhat: lets the service user run exactly
#      "systemctl reboot|poweroff|restart <services from lcdhat.conf>"
#   7. adds the overlay block from extras/config.txt.snippet to config.txt
#      between marker lines, after a dated backup
#   8. installs and enables lcdhat.service running as the invoking user
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RUN_USER="${SUDO_USER:-$USER}"
BOOTCFG=/boot/firmware/config.txt
[[ -f $BOOTCFG ]] || BOOTCFG=/boot/config.txt
BEGIN="# >>> rpi5-waveshare-lcd-joystick (managed by install.sh)"
END="# <<< rpi5-waveshare-lcd-joystick"
FW=/lib/firmware/waveshare-1in3-lcd-hat.bin
APT=(sudo apt-get -o DPkg::Lock::Timeout=900)

say() { printf '\033[1m==>\033[0m %s\n' "$*"; }

backup_bootcfg() {
    local b="$BOOTCFG.bak-$(date +%F)"
    [[ -e $b ]] && b="$BOOTCFG.bak-$(date +%F-%H%M%S)"
    sudo cp -p "$BOOTCFG" "$b"
    say "backed up $BOOTCFG to $b"
}

# Print config.txt without our managed block.
strip_block() {
    awk -v b="$BEGIN" -v e="$END" '$0==b{skip=1;next} $0==e{skip=0;next} !skip' "$BOOTCFG"
}

# Text "CMD PARAM..." / "delay MS" lines -> panel-mipi-dbi firmware file.
build_panel_fw() {
    local src=$1 out=$2 line cmd
    {
        printf 'MIPI DBI\0\0\0\0\0\0\0\001'
        while IFS= read -r line; do
            line=${line%%#*}
            read -r -a w <<<"$line" || true
            ((${#w[@]})) || continue
            if [[ ${w[0]} == delay ]]; then
                printf "\\x00\\x01\\x$(printf %02x "${w[1]}")"
                continue
            fi
            cmd=${w[0]}
            printf "\\x$(printf %02x $((cmd)))\\x$(printf %02x $((${#w[@]} - 1)))"
            for p in "${w[@]:1}"; do printf "\\x$(printf %02x $((p)))"; done
        done <"$src"
    } >"$out"
}

if [[ ${1:-} == --remove ]]; then
    say "stopping and removing lcdhat"
    sudo systemctl disable --now lcdhat.service 2>/dev/null || true
    sudo rm -f /etc/systemd/system/lcdhat.service /usr/local/bin/lcdhat /etc/udev/rules.d/99-lcdhat.rules \
        /etc/sudoers.d/lcdhat "$FW"
    sudo systemctl daemon-reload
    sudo udevadm control --reload || true
    if grep -qxF "$BEGIN" "$BOOTCFG"; then
        backup_bootcfg
        strip_block | sudo tee "$BOOTCFG.new" >/dev/null
        sudo mv "$BOOTCFG.new" "$BOOTCFG"
        say "removed the overlay block from $BOOTCFG (reboot to release the pins)"
    fi
    say "kept /etc/lcdhat.conf and /var/lib/lcdhat; delete them by hand if you like"
    exit 0
fi

say "installing build dependencies"
"${APT[@]}" install -y --no-install-recommends build-essential cmake pkg-config libcairo2-dev \
    libpango1.0-dev libdrm-dev libcurl4-openssl-dev nlohmann-json3-dev fonts-dejavu-core

say "building"
cmake -S "$HERE" -B "$HERE/build" -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build "$HERE/build" -j"$(nproc)"
sudo install -m 755 "$HERE/build/lcdhat" /usr/local/bin/lcdhat

say "panel init sequence -> $FW"
tmp=$(mktemp)
build_panel_fw "$HERE/extras/waveshare-1in3-lcd-hat.txt" "$tmp"
sudo install -m 644 "$tmp" "$FW"
rm -f "$tmp"

say "udev rule (keeps the desktop off the panel)"
sudo install -m 644 "$HERE/extras/99-lcdhat.rules" /etc/udev/rules.d/99-lcdhat.rules
sudo udevadm control --reload
sudo udevadm trigger --subsystem-match=drm || true

if [[ ! -f /etc/lcdhat.conf ]]; then
    sudo install -m 644 "$HERE/extras/lcdhat.conf" /etc/lcdhat.conf
    say "wrote /etc/lcdhat.conf"
fi

say "sudoers rule for reboot / poweroff / service restarts"
services=$(sed -n 's/^[[:space:]]*services[[:space:]]*=\(.*\)$/\1/p' /etc/lcdhat.conf | sed 's/#.*//' | tail -1)
[[ -n ${services// /} ]] || services=tailscaled
cmds="/usr/bin/systemctl reboot, /usr/bin/systemctl poweroff"
for s in $services; do
    [[ $s == user:* ]] && continue  # user units restart without sudo
    [[ $s =~ ^[A-Za-z0-9@._-]+$ ]] || { echo "skipping odd service name '$s'"; continue; }
    cmds+=", /usr/bin/systemctl restart $s"
done
tmp=$(mktemp)
printf '# lcdhat (rpi5-waveshare-lcd-joystick): power and service actions from the LCD HAT.\n%s ALL=(root) NOPASSWD: %s\n' \
    "$RUN_USER" "$cmds" >"$tmp"
sudo visudo -cf "$tmp" >/dev/null
sudo install -m 440 -o root -g root "$tmp" /etc/sudoers.d/lcdhat
rm -f "$tmp"

need_reboot=0
if [[ ${1:-} != --no-boot-config ]]; then
    block=$(printf '%s\n%s\n%s\n' "$BEGIN" "$(cat "$HERE/extras/config.txt.snippet")" "$END")
    current=$(awk -v b="$BEGIN" -v e="$END" '$0==b{p=1} p{print} $0==e{p=0}' "$BOOTCFG")
    if [[ $current != "$block" ]]; then
        backup_bootcfg
        { strip_block; printf '\n%s\n' "$block"; } | sudo tee "$BOOTCFG.new" >/dev/null
        sudo mv "$BOOTCFG.new" "$BOOTCFG"
        say "added the overlay block to $BOOTCFG"
        need_reboot=1
    else
        say "$BOOTCFG already has the overlay block"
    fi
fi

say "systemd service (runs as $RUN_USER)"
sed "s|@USER@|$RUN_USER|g" "$HERE/systemd/lcdhat.service" | sudo tee /etc/systemd/system/lcdhat.service >/dev/null
sudo systemctl daemon-reload
sudo systemctl enable lcdhat.service >/dev/null

drm_ready=0
for c in /sys/class/drm/card*/device/driver; do
    [[ -e $c && $(basename "$(readlink -f "$c")") == panel-mipi-dbi-spi ]] && drm_ready=1
done
if ((need_reboot)) || ((!drm_ready)); then
    say "done. Reboot to load the overlays; lcdhat starts by itself afterwards."
else
    sudo systemctl restart lcdhat.service
    say "done. lcdhat restarted: $(systemctl is-active lcdhat.service)"
fi
