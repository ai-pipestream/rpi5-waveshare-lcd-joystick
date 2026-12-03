#include "display.hpp"

#include <drm_fourcc.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>

#include <cerrno>
#include <cstring>

namespace lcdhat {

Display::~Display() {
    if (fd_ < 0) return;
    if (map_) munmap(map_, size_);
    if (fb_) drmModeRmFB(fd_, fb_);
    if (handle_) {
        drm_mode_destroy_dumb d{};
        d.handle = handle_;
        drmIoctl(fd_, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
    }
    close(fd_);
}

bool Display::open(const std::string &driver, std::string &err) {
    std::string seen;
    for (int i = 0; i < 16 && fd_ < 0; ++i) {
        std::string path = "/dev/dri/card" + std::to_string(i);
        int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        drmVersionPtr v = drmGetVersion(fd);
        std::string name = v && v->name ? v->name : "?";
        if (v) drmFreeVersion(v);
        seen += (seen.empty() ? "" : ", ") + path + "=" + name;
        if (name == driver) {
            fd_ = fd;
            card_ = path;
        } else {
            close(fd);
        }
    }
    if (fd_ < 0) {
        err = "no DRM card with driver '" + driver + "' (found: " + (seen.empty() ? "none" : seen) +
              "). Is the mipi-dbi-spi overlay in config.txt and /lib/firmware/<panel>.bin present?";
        return false;
    }

    drmModeResPtr res = drmModeGetResources(fd_);
    if (!res) {
        err = "drmModeGetResources failed on " + card_;
        return false;
    }
    for (int i = 0; i < res->count_connectors && !conn_; ++i) {
        drmModeConnectorPtr c = drmModeGetConnector(fd_, res->connectors[i]);
        if (!c) continue;
        if (c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) {
            conn_ = c->connector_id;
            mode_ = c->modes[0];
            uint32_t enc_id = c->encoder_id ? c->encoder_id : (c->count_encoders ? c->encoders[0] : 0);
            drmModeEncoderPtr e = enc_id ? drmModeGetEncoder(fd_, enc_id) : nullptr;
            if (e && e->crtc_id) {
                crtc_ = e->crtc_id;
            } else if (e) {
                for (int k = 0; k < res->count_crtcs; ++k)
                    if (e->possible_crtcs & (1u << k)) {
                        crtc_ = res->crtcs[k];
                        break;
                    }
            }
            if (!crtc_ && res->count_crtcs) crtc_ = res->crtcs[0];
            if (e) drmModeFreeEncoder(e);
        }
        drmModeFreeConnector(c);
    }
    drmModeFreeResources(res);
    if (!conn_ || !crtc_) {
        err = "no connected connector/CRTC on " + card_;
        return false;
    }
    w_ = mode_.hdisplay;
    h_ = mode_.vdisplay;

    drm_mode_create_dumb cd{};
    cd.width = (uint32_t)w_;
    cd.height = (uint32_t)h_;
    cd.bpp = 16;
    if (drmIoctl(fd_, DRM_IOCTL_MODE_CREATE_DUMB, &cd) != 0) {
        err = std::string("CREATE_DUMB: ") + strerror(errno);
        return false;
    }
    handle_ = cd.handle;
    pitch_ = cd.pitch;
    size_ = cd.size;

    uint32_t handles[4] = {handle_}, pitches[4] = {pitch_}, offsets[4] = {0};
    if (drmModeAddFB2(fd_, (uint32_t)w_, (uint32_t)h_, DRM_FORMAT_RGB565, handles, pitches, offsets,
                      &fb_, 0) != 0) {
        err = std::string("AddFB2(RGB565): ") + strerror(errno);
        return false;
    }
    drm_mode_map_dumb md{};
    md.handle = handle_;
    if (drmIoctl(fd_, DRM_IOCTL_MODE_MAP_DUMB, &md) != 0) {
        err = std::string("MAP_DUMB: ") + strerror(errno);
        return false;
    }
    void *p = mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, (off_t)md.offset);
    if (p == MAP_FAILED) {
        err = std::string("mmap: ") + strerror(errno);
        return false;
    }
    map_ = static_cast<uint8_t *>(p);
    std::memset(map_, 0, size_);
    shadow_.assign((size_t)w_ * h_, 0);
    next_.assign((size_t)w_ * h_, 0);
    return set_power(true, err);
}

bool Display::set_power(bool on, std::string &err) {
    if (fd_ < 0) return false;
    if (on == on_) return true;
    int rc;
    if (on) {
        rc = drmModeSetCrtc(fd_, crtc_, fb_, 0, 0, &conn_, 1, &mode_);
    } else {
        rc = drmModeSetCrtc(fd_, crtc_, 0, 0, 0, nullptr, 0, nullptr);
    }
    if (rc != 0) {
        err = std::string("drmModeSetCrtc(") + (on ? "on" : "off") + "): " + strerror(errno);
        if (errno == EACCES || errno == EPERM || errno == EBUSY)
            err += " - another process (a Wayland compositor?) holds DRM master on " + card_ +
                   "; see extras/99-lcdhat.rules";
        return false;
    }
    on_ = on;
    full_ = true;
    return true;
}

bool Display::flush(int x1, int y1, int x2, int y2, std::string &err) {
    drmModeClip clip{(uint16_t)x1, (uint16_t)y1, (uint16_t)x2, (uint16_t)y2};
    int rc = drmModeDirtyFB(fd_, fb_, &clip, 1);
    if (rc != 0 && rc != -ENOSYS) {
        err = std::string("drmModeDirtyFB: ") + strerror(-rc);
        return false;
    }
    return true;
}

bool Display::present(const uint8_t *xrgb, int stride, int rotation, int brightness, std::string &err) {
    if (fd_ < 0 || !on_) return true;
    const int W = w_, H = h_;
    const unsigned scale = (unsigned)(brightness < 0 ? 0 : brightness > 100 ? 100 : brightness) * 256 / 100;

    // Convert + rotate into next_.
    for (int py = 0; py < H; ++py) {
        uint16_t *dst = &next_[(size_t)py * W];
        for (int px = 0; px < W; ++px) {
            int lx, ly;
            switch (rotation) {
                case 90: lx = py; ly = W - 1 - px; break;
                case 180: lx = W - 1 - px; ly = H - 1 - py; break;
                case 270: lx = H - 1 - py; ly = px; break;
                default: lx = px; ly = py; break;
            }
            uint32_t c;
            std::memcpy(&c, xrgb + (size_t)ly * stride + (size_t)lx * 4, 4);
            unsigned r = (c >> 16) & 0xff, g = (c >> 8) & 0xff, b = c & 0xff;
            if (scale < 256) {
                r = r * scale >> 8;
                g = g * scale >> 8;
                b = b * scale >> 8;
            }
            dst[px] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        }
    }

    // Damage rectangle against what the panel already shows.
    int x1 = W, y1 = H, x2 = -1, y2 = -1;
    if (full_) {
        x1 = 0;
        y1 = 0;
        x2 = W - 1;
        y2 = H - 1;
    } else {
        for (int y = 0; y < H; ++y) {
            const uint16_t *a = &next_[(size_t)y * W], *b = &shadow_[(size_t)y * W];
            if (std::memcmp(a, b, (size_t)W * 2) == 0) continue;
            if (y < y1) y1 = y;
            y2 = y;
            for (int x = 0; x < W; ++x)
                if (a[x] != b[x]) {
                    if (x < x1) x1 = x;
                    break;
                }
            for (int x = W - 1; x >= 0; --x)
                if (a[x] != b[x]) {
                    if (x > x2) x2 = x;
                    break;
                }
        }
        if (y2 < 0) return true;  // nothing changed
    }

    for (int y = y1; y <= y2; ++y) {
        std::memcpy(map_ + (size_t)y * pitch_ + (size_t)x1 * 2, &next_[(size_t)y * W + x1],
                    (size_t)(x2 - x1 + 1) * 2);
    }
    shadow_.swap(next_);
    // shadow_ now holds the frame on the panel; next_ is scratch (stale rows are
    // rewritten completely on the next call).
    full_ = false;
    return flush(x1, y1, x2 + 1, y2 + 1, err);
}

}  // namespace lcdhat
