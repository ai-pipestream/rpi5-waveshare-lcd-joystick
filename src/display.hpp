// KMS output for the SPI panel. Finds the DRM card driven by panel-mipi-dbi,
// keeps one RGB565 dumb buffer on the CRTC and pushes only the rectangle that
// changed (DIRTYFB), so an unchanged frame costs no SPI traffic at all.
#pragma once

#include <xf86drmMode.h>

#include <cstdint>
#include <string>
#include <vector>

namespace lcdhat {

class Display {
public:
    ~Display();

    // Open the first /dev/dri/card* whose DRM driver name is `driver`.
    bool open(const std::string &driver, std::string &err);
    bool is_open() const { return fd_ >= 0; }
    int width() const { return w_; }
    int height() const { return h_; }
    const std::string &card_path() const { return card_; }

    // Copy a logical XRGB8888 frame (width x height) to the panel, rotated
    // clockwise by `rotation` and scaled to `brightness` percent.
    bool present(const uint8_t *xrgb, int stride, int rotation, int brightness, std::string &err);

    // Off disables the CRTC: panel-mipi-dbi then switches the backlight GPIO off.
    bool set_power(bool on, std::string &err);
    bool powered() const { return on_; }

private:
    bool flush(int x1, int y1, int x2, int y2, std::string &err);

    int fd_ = -1;
    std::string card_;
    uint32_t conn_ = 0, crtc_ = 0, fb_ = 0, handle_ = 0, pitch_ = 0;
    uint64_t size_ = 0;
    uint8_t *map_ = nullptr;
    drmModeModeInfo mode_{};
    int w_ = 0, h_ = 0;
    bool on_ = false;
    bool full_ = true;  // next present pushes the whole frame
    std::vector<uint16_t> shadow_, next_;
};

}  // namespace lcdhat
