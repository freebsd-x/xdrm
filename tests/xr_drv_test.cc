// xdrm_radeon on a simulated display, driven through real libdrm.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <cstdlib>
#include <string>

#include "../os/user/xdrm_test.h"
#include "xr_sim.h"

extern "C" {
int xdrm_brightness(struct xdrm_device*);
int xdrm_set_brightness(struct xdrm_device*, unsigned percent);
int xr_display_suspend(struct xdrm_device*);
int xr_display_resume(struct xdrm_device*);
}

namespace {

constexpr uint64_t kFrame = 16683217;  // 800 * 525 / 25.175 MHz

struct Dumb {
    uint32_t handle = 0, pitch = 0, fb = 0;
    uint64_t size = 0;
    uint32_t* px = nullptr;
};

struct Event {
    int n = 0;
    uint64_t us = 0;
} g_event;

class Radeon : public ::testing::TestWithParam<unsigned> {
protected:
    int fd = -1;
    uint32_t crtc = 0, conn = 0;
    drmModeModeInfo mode{};
    bool created = false;

    void SetUp() override {
        xdrm_test_set_privileged(false);
        xsim_reset(0);
    }
    void start() {
        const char* why = nullptr;
        ASSERT_EQ(0, xsim_create(&why)) << (why ? why : "");
        created = true;
        EXPECT_EQ(0u, xsim_writes()) << "nothing changes until a client asks";
        fd = xdrm_test_open();
        ASSERT_GE(fd, 0);
        drmModeRes* r = drmModeGetResources(fd);
        ASSERT_NE(nullptr, r);
        crtc = r->crtcs[0];
        conn = r->connectors[0];
        drmModeFreeResources(r);
        drmModeConnector* c = drmModeGetConnector(fd, conn);
        ASSERT_NE(nullptr, c);
        EXPECT_EQ(uint32_t(DRM_MODE_CONNECTOR_DisplayPort), c->connector_type);
        mode = c->modes[0];
        drmModeFreeConnector(c);
    }
    void TearDown() override {
        if (fd >= 0) xdrm_test_close(fd);
        if (created) xdrm_test_destroy_device();
        EXPECT_EQ(0, xdrm_test_allocations());
        EXPECT_EQ(0u, xsim_bad_writes());
        EXPECT_EQ(0u, xsim_tears());
    }
    std::string refused() {
        const char* why = nullptr;
        EXPECT_EQ(ENODEV, xsim_create(&why));
        EXPECT_EQ(0u, xsim_writes());
        return why ? why : "";
    }

    Dumb dumb(uint32_t w, uint32_t h, uint32_t color,
              uint32_t format = DRM_FORMAT_XRGB8888) {
        Dumb d;
        EXPECT_EQ(0, drmModeCreateDumbBuffer(fd, w, h, 32, 0, &d.handle, &d.pitch, &d.size));
        uint64_t off = 0;
        EXPECT_EQ(0, drmModeMapDumbBuffer(fd, d.handle, &off));
        d.px = static_cast<uint32_t*>(xdrm_test_mmap(fd, off, d.size));
        EXPECT_NE(nullptr, d.px);
        for (uint64_t i = 0; d.px && i < d.size / 4; i++) d.px[i] = color;
        uint32_t handles[4] = {d.handle}, pitches[4] = {d.pitch}, offsets[4] = {};
        EXPECT_EQ(0, drmModeAddFB2(fd, w, h, format, handles, pitches, offsets, &d.fb, 0));
        return d;
    }
    Dumb screenful(uint32_t color) { return dumb(XSIM_W, XSIM_H, color); }
    int on(const Dumb& d) {
        return drmModeSetCrtc(fd, crtc, d.fb, 0, 0, &conn, 1, &mode);
    }
    int flip(const Dumb& d) {
        return drmModePageFlip(fd, crtc, d.fb, DRM_MODE_PAGE_FLIP_EVENT, nullptr);
    }
    bool waitFlip(uint64_t step = 100000) {
        g_event = {};
        for (uint64_t i = 0; i * step < 40000000 && g_event.n == 0; i++) {
            xdrm_test_advance(step);
            drmEventContext ctx{};
            ctx.version = 2;
            ctx.page_flip_handler = [](int, unsigned, unsigned s, unsigned us, void*) {
                g_event.n++;
                g_event.us = uint64_t(s) * 1000000 + us;
            };
            drmHandleEvent(fd, &ctx);
        }
        return g_event.n == 1;
    }
    void frames(int n) { xdrm_test_advance(uint64_t(n) * kFrame); }
    void expectAll(uint32_t color) {
        for (uint32_t y = 0; y < XSIM_H; y += 7)
            for (uint32_t x = 0; x < XSIM_W; x += 5)
                ASSERT_EQ(color, xsim_pixel(x, y)) << x << "," << y;
        EXPECT_EQ(color, xsim_pixel(XSIM_W - 1, XSIM_H - 1));
    }
};

TEST_F(Radeon, TheFirmwaresMode) {
    start();
    EXPECT_EQ(640, mode.hdisplay);
    EXPECT_EQ(656, mode.hsync_start);
    EXPECT_EQ(752, mode.hsync_end);
    EXPECT_EQ(800, mode.htotal);
    EXPECT_EQ(480, mode.vdisplay);
    EXPECT_EQ(490, mode.vsync_start);
    EXPECT_EQ(492, mode.vsync_end);
    EXPECT_EQ(525, mode.vtotal);
    EXPECT_EQ(60u, mode.vrefresh);
    EXPECT_NEAR(25175, int(mode.clock), 5);  // measured
    expectAll(XSIM_FIRMWARE);
}

TEST_F(Radeon, MeasuresAClockThatIsOff) {
    xsim_set_drift_ppm(-2000);               // as on the iMac
    start();
    EXPECT_NEAR(25125, int(mode.clock), 5);
}

// Every CRTC block has its own registers; the rest must stay untouched.
TEST_P(Radeon, ShowsAPictureAndGivesTheScreenBack) {
    xsim_reset(GetParam());
    start();
    Dumb a = screenful(0x112233);
    ASSERT_EQ(0, on(a));
    frames(1);
    expectAll(0x112233);
    EXPECT_EQ(0u, xsim_console_restores());
    xdrm_test_close(fd);
    fd = -1;
    frames(1);
    EXPECT_EQ(0x300010000ull, xsim_surface());
    expectAll(0);                            // cleared, for the console
    EXPECT_EQ(1u, xsim_console_restores());
    const uint32_t off[] = {0, 0xc00, 0x9800, 0xa400, 0xb000, 0xbc00};
    EXPECT_EQ(1u, xsim_reg(0x6848 + off[GetParam()]));
    EXPECT_EQ(3u, xsim_reg(0x6ef8 + off[GetParam()]));
}
INSTANTIATE_TEST_SUITE_P(Crtcs, Radeon, ::testing::Range(0u, 6u));

TEST_F(Radeon, FlipsWithoutTearing) {
    start();
    Dumb a = screenful(0x0000ff), b = screenful(0x00ff00);
    ASSERT_EQ(0, on(a));
    unsigned before = xsim_flips();
    for (int i = 0; i < 20; i++) {
        const Dumb& d = i % 2 ? a : b;
        ASSERT_EQ(0, flip(d));
        ASSERT_TRUE(waitFlip());
        expectAll(i % 2 ? 0x0000ff : 0x00ff00);
        // The event says when the vblank was.
        EXPECT_NEAR(double(xsim_last_vblank()) / 1000, double(g_event.us), 150);
        xdrm_test_advance(uint64_t(i) * 700000);   // all over the frame
    }
    EXPECT_EQ(20u, xsim_flips() - before);
}

// The new picture must be on screen by the time its event comes.
TEST_F(Radeon, EventsAreNeverEarly) {
    for (int ppm : {-3000, 0, 3000}) {
        if (fd >= 0) {
            xdrm_test_close(fd);
            xdrm_test_destroy_device();
        }
        xsim_reset(0);
        start();
        xsim_set_drift_ppm(ppm);             // after it was measured
        Dumb a = screenful(1), b = screenful(2);
        ASSERT_EQ(0, on(a));
        for (int i = 0; i < 60; i++) {
            ASSERT_EQ(0, flip(i % 2 ? a : b));
            ASSERT_TRUE(waitFlip(20000));
            ASSERT_EQ(i % 2 ? 1u : 2u, xsim_pixel(5, 5)) << ppm << " ppm, flip " << i;
            xdrm_test_advance(uint64_t(i) * 300000);
        }
    }
}

// Only what changed is copied, and both pictures end up right.
TEST_F(Radeon, DirtyRectangles) {
    start();
    Dumb a = screenful(0x101010);
    ASSERT_EQ(0, on(a));
    drmModeClip all{0, 0, XSIM_W, XSIM_H};
    ASSERT_EQ(0, drmModeDirtyFB(fd, a.fb, &all, 1));   // both pictures now
    frames(1);
    uint64_t before = xsim_copied();
    for (uint32_t i = 0; i < 12; i++) {
        uint16_t x = uint16_t(40 * i), y = uint16_t(30 * i);
        for (uint32_t dy = 0; dy < 10; dy++)
            for (uint32_t dx = 0; dx < 10; dx++)
                a.px[(y + dy) * a.pitch / 4 + x + dx] = 0xff0000 + i;
        drmModeClip c{x, y, uint16_t(x + 10), uint16_t(y + 10)};
        ASSERT_EQ(0, drmModeDirtyFB(fd, a.fb, &c, 1));
        frames(1);
        for (uint32_t k = 0; k <= i; k++)
            ASSERT_EQ(0xff0000 + k, xsim_pixel(40 * k + 5, 30 * k + 5)) << i;
        EXPECT_EQ(0x101010u, xsim_pixel(639, 0));
    }
    // 12 squares of 400 bytes, into two pictures (the last into one).
    EXPECT_EQ(400u * (12 * 2 - 1), xsim_copied() - before);
}

TEST_F(Radeon, DirtyFasterThanTheScreen) {
    start();
    Dumb a = screenful(0);
    ASSERT_EQ(0, on(a));
    for (uint32_t i = 1; i <= 10; i++) {
        for (uint64_t k = 0; k < a.size / 4; k++) a.px[k] = i;
        ASSERT_EQ(0, drmModeDirtyFB(fd, a.fb, nullptr, 0));
    }
    frames(1);
    expectAll(10);
}

TEST_F(Radeon, PartOfABiggerBuffer) {
    start();
    Dumb d = dumb(XSIM_W + 100, XSIM_H + 50, 0x333333);
    d.px[20 * d.pitch / 4 + 30] = 0xabcdef;
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, d.fb, 30, 20, &conn, 1, &mode));
    frames(1);
    EXPECT_EQ(0xabcdefu, xsim_pixel(0, 0));
    EXPECT_EQ(0x333333u, xsim_pixel(1, 0));
    d.px[25 * d.pitch / 4 + 37] = 0x123456;
    drmModeClip c{37, 25, 38, 26};
    ASSERT_EQ(0, drmModeDirtyFB(fd, d.fb, &c, 1));
    frames(1);
    EXPECT_EQ(0x123456u, xsim_pixel(7, 5));
}

TEST_F(Radeon, Cursor) {
    start();
    Dumb a = screenful(0x000080);
    ASSERT_EQ(0, on(a));
    Dumb c = dumb(64, 64, 0, DRM_FORMAT_ARGB8888);
    c.px[0] = 0xffff0000;
    c.px[63 * 64 + 63] = 0xff00ff00;
    c.px[1] = 0x80800000;                    // half, premultiplied
    ASSERT_EQ(0, drmModeSetCursor(fd, crtc, c.handle, 64, 64));
    ASSERT_EQ(0, drmModeMoveCursor(fd, crtc, 100, 50));
    frames(1);
    EXPECT_EQ(0xff0000u, xsim_pixel(100, 50));
    EXPECT_EQ(0x80003fu, xsim_pixel(101, 50));
    EXPECT_EQ(0x00ff00u, xsim_pixel(163, 113));
    EXPECT_EQ(0x000080u, xsim_pixel(99, 50));
    // Moving does not copy the picture or the image.
    uint64_t before = xsim_copied();
    ASSERT_EQ(0, drmModeMoveCursor(fd, crtc, -63, -63));
    frames(1);
    EXPECT_EQ(0x00ff00u, xsim_pixel(0, 0));
    EXPECT_EQ(0x000080u, xsim_pixel(1, 0));
    ASSERT_EQ(0, drmModeMoveCursor(fd, crtc, XSIM_W - 1, XSIM_H - 1));
    frames(1);
    EXPECT_EQ(0xff0000u, xsim_pixel(XSIM_W - 1, XSIM_H - 1));
    // Quite gone, and back.
    ASSERT_EQ(0, drmModeMoveCursor(fd, crtc, -64, 10));
    frames(1);
    EXPECT_EQ(0x000080u, xsim_pixel(0, 10));
    ASSERT_EQ(0, drmModeMoveCursor(fd, crtc, 5, 5));
    frames(1);
    EXPECT_EQ(0xff0000u, xsim_pixel(5, 5));
    EXPECT_EQ(before, xsim_copied());
    ASSERT_EQ(0, drmModeSetCursor(fd, crtc, 0, 0, 0));
    frames(1);
    EXPECT_EQ(0x000080u, xsim_pixel(5, 5));
}

// The core brings the primary plane along; the picture must stay alone.
TEST_F(Radeon, CursorLeavesThePictureAlone) {
    start();
    Dumb a = screenful(0x101010);
    ASSERT_EQ(0, on(a));
    frames(2);
    Dumb c = dumb(64, 64, 0, DRM_FORMAT_ARGB8888);
    unsigned flips = xsim_flips();
    a.px[0] = 0xffffff;     // not said to have changed: a copy would show it
    ASSERT_EQ(0, drmModeSetCursor(fd, crtc, c.handle, 64, 64));
    for (int i = 0; i < 10; i++) {
        ASSERT_EQ(0, drmModeMoveCursor(fd, crtc, 100 + i, 50));
        frames(1);
    }
    ASSERT_EQ(0, drmModeSetCursor(fd, crtc, 0, 0, 0));
    frames(2);
    EXPECT_EQ(flips, xsim_flips());
    EXPECT_EQ(0x101010u, xsim_pixel(0, 0) & 0xffffff);
    // and what changes after is still seen
    ASSERT_EQ(0, drmModeDirtyFB(fd, a.fb, nullptr, 0));
    frames(2);
    EXPECT_EQ(0xffffffu, xsim_pixel(0, 0) & 0xffffff);
}

TEST_F(Radeon, CursorImageChanges) {
    start();
    Dumb a = screenful(0);
    ASSERT_EQ(0, on(a));
    for (uint32_t i = 1; i < 10; i++) {
        Dumb c = dumb(64, 64, 0xff000000 | i, DRM_FORMAT_ARGB8888);
        ASSERT_EQ(0, drmModeSetCursor(fd, crtc, c.handle, 64, 64));
        frames(1);
        ASSERT_EQ(i, xsim_pixel(0, 0));
    }
}

TEST_F(Radeon, ConsoleSwitchAndBack) {
    start();
    Dumb a = screenful(0x445566);
    ASSERT_EQ(0, on(a));
    Dumb c = dumb(64, 64, 0xffffffff, DRM_FORMAT_ARGB8888);
    ASSERT_EQ(0, drmModeSetCursor(fd, crtc, c.handle, 64, 64));
    frames(1);
    ASSERT_EQ(0, drmDropMaster(fd));
    frames(1);
    EXPECT_EQ(0x300010000ull, xsim_surface());
    expectAll(0);                            // no cursor either
    EXPECT_EQ(1u, xsim_console_restores());
    ASSERT_EQ(0, drmSetMaster(fd));
    frames(1);
    EXPECT_EQ(0xffffffu, xsim_pixel(10, 10));
    EXPECT_EQ(0x445566u, xsim_pixel(300, 300));
    EXPECT_EQ(1u, xsim_console_restores());
}

TEST_F(Radeon, TurnedOff) {
    start();
    Dumb a = screenful(0x445566);
    ASSERT_EQ(0, on(a));
    frames(1);
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, 0, 0, 0, nullptr, 0, nullptr));
    EXPECT_EQ(0x300010000ull, xsim_surface());
    ASSERT_EQ(0, on(a));
    frames(1);
    expectAll(0x445566);
}

// The video BIOS has (level + 1) / 256 of 0x40e0; ours 2 % to all of that.
TEST_F(Radeon, Brightness) {
    start();
    xdrm_device* dev = xdrm_test_device();
    EXPECT_EQ(29, xdrm_brightness(dev)) << "0x1405 of 0x40e0";
    for (unsigned p = 0; p <= 100; ++p) {
        ASSERT_EQ(0, xdrm_set_brightness(dev, p));
        ASSERT_EQ(int(p), xdrm_brightness(dev));
        xdrm_test_advance(5000000);
        ASSERT_GE(xsim_light(), 0x40e0u / 50);
    }
    EXPECT_EQ(0x40e0u, xsim_light());
    EXPECT_EQ(0x800040e0u, xsim_reg(0x659c)) << "what the video BIOS writes for 255";
    // Faster than it takes them: each waits for the one before.
    for (unsigned p : {10, 90, 0}) ASSERT_EQ(0, xdrm_set_brightness(dev, p));
    xdrm_test_advance(5000000);
    EXPECT_EQ(0x40e0u / 50, xsim_light()) << "still to be seen by";
    xdrm_test_close(fd);
    fd = -1;
    xdrm_test_destroy_device();
    created = false;
    xdrm_test_advance(5000000);
    EXPECT_EQ(0x1405u, xsim_light()) << "the firmware's again";
    EXPECT_EQ(0x80001405u, xsim_reg(0x659c));
}

TEST_F(Radeon, LightOffWithTheScreen) {
    // By hand, as the video BIOS's own "on" leaves it, or by the sequencer.
    for (uint32_t sw : {0x03000000u, 0x00000000u, 0x01000011u}) {
        xsim_reset(0);
        xsim_set_reg(0x6588, sw);
        start();
        Dumb a = screenful(0x445566);
        EXPECT_NE(0u, xsim_light()) << "a client that has shown nothing yet";
        ASSERT_EQ(0, on(a));
        frames(1);
        EXPECT_EQ(sw, xsim_reg(0x6588));
        ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, 0, 0, 0, nullptr, 0, nullptr));
        EXPECT_EQ(0u, xsim_light());
        EXPECT_EQ(0x02000000u | (sw & 0xffffff), xsim_reg(0x6588));
        // Dimmed in the dark: still dark, and so when it's back.
        ASSERT_EQ(0, xdrm_set_brightness(xdrm_test_device(), 100));
        frames(1);
        EXPECT_EQ(0u, xsim_light());
        xdrm_test_advance(kFrame / 2);  // halfway down: not at once
        ASSERT_EQ(0, on(a));
        expectAll(0x445566);  // lit only once it shows ours
        EXPECT_EQ(0x40e0u, xsim_light());
        EXPECT_EQ(sw, xsim_reg(0x6588));
        // Gone while dark, as if killed: the console is lit.
        ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, 0, 0, 0, nullptr, 0, nullptr));
        EXPECT_EQ(0u, xsim_light());
        xdrm_test_close(fd);
        fd = -1;
        EXPECT_EQ(0x40e0u, xsim_light());
        EXPECT_EQ(sw, xsim_reg(0x6588));
        xdrm_test_destroy_device();
        created = false;
        EXPECT_EQ(0u, xsim_bad_writes());
    }
}

// What the desktop does when nobody is there: dimmer, no brightness, then DPMS
// off; and at a key DPMS on, a picture, and the brightness back.
TEST_F(Radeon, LightOffWhenIdle) {
    start();
    Dumb a = screenful(0x445566);
    ASSERT_EQ(0, on(a));
    drmModeRes* res = drmModeGetResources(fd);
    ASSERT_TRUE(res);
    uint32_t conn = res->connectors[0], dpms = 0;
    drmModeFreeResources(res);
    drmModeObjectProperties* props = drmModeObjectGetProperties(fd, conn, DRM_MODE_OBJECT_CONNECTOR);
    ASSERT_TRUE(props);
    for (uint32_t i = 0; i < props->count_props; ++i) {
        drmModePropertyRes* pr = drmModeGetProperty(fd, props->props[i]);
        if (pr && !strcmp(pr->name, "DPMS")) dpms = pr->prop_id;
        drmModeFreeProperty(pr);
    }
    drmModeFreeObjectProperties(props);
    ASSERT_NE(0u, dpms);
    ASSERT_EQ(0, xdrm_set_brightness(xdrm_test_device(), 80));
    frames(2);
    uint32_t level = xsim_light();
    for (int i = 0; i < 3; ++i) {
        for (unsigned percent : {24u, 0u}) {
            ASSERT_EQ(0, xdrm_set_brightness(xdrm_test_device(), percent));
            frames(1);
            EXPECT_LT(xsim_light(), level);
            EXPECT_NE(0u, xsim_light()) << "0 % is dim, not dark";
        }
        ASSERT_EQ(0, drmModeConnectorSetProperty(fd, conn, dpms, DRM_MODE_DPMS_OFF));
        EXPECT_EQ(0u, xsim_light());
        frames(5);
        EXPECT_EQ(0u, xsim_light());
        ASSERT_EQ(0, drmModeConnectorSetProperty(fd, conn, dpms, DRM_MODE_DPMS_ON));
        EXPECT_NE(0u, xsim_light());
        ASSERT_EQ(0, xdrm_set_brightness(xdrm_test_device(), 80));
        frames(2);
        EXPECT_EQ(level, xsim_light());
        expectAll(0x445566);
    }
}

TEST_F(Radeon, LightOnForAConsoleSwitch) {
    start();
    Dumb a = screenful(0x445566);
    ASSERT_EQ(0, on(a));
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, 0, 0, 0, nullptr, 0, nullptr));
    ASSERT_EQ(0u, xsim_light());
    ASSERT_EQ(0, drmDropMaster(fd));
    EXPECT_NE(0u, xsim_light());
    ASSERT_EQ(0, drmSetMaster(fd));
    EXPECT_NE(0u, xsim_light());
}

TEST_F(Radeon, LightWithoutTheLock) {
    xsim_set_reg(0x63c, 0x10000);
    start();
    ASSERT_EQ(0, xdrm_set_brightness(xdrm_test_device(), 100));
    xdrm_test_advance(5000000);
    EXPECT_EQ(0x40e0u, xsim_light());
}

class RadeonSleep : public Radeon {
protected:
    xdrm_device* dev() { return xdrm_test_device(); }
    void sleep() {
        ASSERT_EQ(0, xr_display_suspend(dev())) << xsim_last_log();
        EXPECT_FALSE(xsim_lit());
        EXPECT_EQ(0u, xsim_light());
        EXPECT_EQ(0u, xsim_bad_writes());
    }
    void wake() {
        ASSERT_EQ(0, xr_display_resume(dev())) << xsim_last_log();
        EXPECT_TRUE(xsim_lit());
        EXPECT_EQ(0u, xsim_bad_writes());
    }
    void close() {
        xdrm_test_close(fd);
        fd = -1;
        xdrm_test_destroy_device();
        created = false;
    }
};

TEST_F(RadeonSleep, ThePictureComesBack) {
    start();
    Dumb a = screenful(0x445566), b = screenful(0x112233);
    ASSERT_EQ(0, on(a));
    ASSERT_EQ(0, xdrm_set_brightness(dev(), 70));
    frames(2);
    uint32_t light = xsim_light();
    for (int i = 0; i < 3; ++i) {
        sleep();
        xsim_power_loss();
        wake();
        frames(1);
        expectAll(0x445566);
        EXPECT_EQ(light, xsim_light());
        EXPECT_EQ(2520u, xsim_clock()) << "the panel's, not the one measured";
        for (unsigned c = 0; c < 256; ++c)
            ASSERT_EQ((c << 2 | c >> 6) * 0x100401u, xsim_lut(c));
    }
    ASSERT_EQ(0, on(b));
    frames(1);
    expectAll(0x112233);
    close();
    frames(1);
    EXPECT_EQ(0x300010000ull, xsim_surface());
    EXPECT_EQ(0u, xsim_changed()) << "all as the firmware had it";
}

// Something else in the machine would not sleep: woken with its power kept.
TEST_F(RadeonSleep, CalledOff) {
    start();
    Dumb a = screenful(0x445566);
    ASSERT_EQ(0, on(a));
    sleep();
    wake();
    frames(1);
    expectAll(0x445566);
    EXPECT_NE(0u, xsim_light());
    close();
    EXPECT_EQ(0u, xsim_changed());
}

TEST_F(RadeonSleep, OnTheConsole) {
    start();
    unsigned restores = xsim_console_restores();
    sleep();
    xsim_power_loss();
    wake();
    EXPECT_NE(0u, xsim_light());
    EXPECT_EQ(restores + 1, xsim_console_restores()) << "drawn again: its memory is gone";
    frames(1);
    expectAll(0);
    close();
    EXPECT_EQ(0u, xsim_changed());
}

// In the dark when it went: dark again, until asked.
TEST_F(RadeonSleep, InTheDark) {
    start();
    Dumb a = screenful(0x445566);
    ASSERT_EQ(0, on(a));
    frames(1);
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, 0, 0, 0, nullptr, 0, nullptr));
    sleep();
    xsim_power_loss();
    wake();
    EXPECT_EQ(0u, xsim_light());
    ASSERT_EQ(0, on(a));
    frames(1);
    expectAll(0x445566);
    EXPECT_NE(0u, xsim_light());
}

TEST_F(RadeonSleep, TheCursorToo) {
    start();
    Dumb a = screenful(0x445566);
    ASSERT_EQ(0, on(a));
    Dumb c = dumb(64, 64, 0xffabcdef, DRM_FORMAT_ARGB8888);
    ASSERT_EQ(0, drmModeSetCursor(fd, crtc, c.handle, 64, 64));
    ASSERT_EQ(0, drmModeMoveCursor(fd, crtc, 100, 100));
    frames(1);
    ASSERT_EQ(0xabcdefu, xsim_pixel(110, 110));
    sleep();
    xsim_power_loss();
    wake();
    frames(1);
    EXPECT_EQ(0xabcdefu, xsim_pixel(110, 110));
    EXPECT_EQ(0x445566u, xsim_pixel(10, 10));
}

TEST_F(RadeonSleep, LightOfUnknownRegisters) {
    xsim_set_light(false);
    start();
    Dumb a = screenful(0x445566);
    ASSERT_EQ(0, on(a));
    sleep();
    xsim_power_loss();
    wake();
    EXPECT_EQ(0x1405u, xsim_light()) << "by the video BIOS, at its own level";
}

// Every level a panel could need, and one that takes its time.
TEST_F(RadeonSleep, PanelsThatAreHardToPlease) {
    start();
    Dumb a = screenful(0x445566);
    ASSERT_EQ(0, on(a));
    for (unsigned v = 0; v < 4; ++v)
        for (unsigned p = 0; p + v < 4; ++p) {
            SCOPED_TRACE(v * 10 + p);
            sleep();
            xsim_power_loss();
            xsim_panel.swing = v;
            xsim_panel.preemph = p;
            xsim_panel.deaf_ms = 150;
            wake();
            xsim_panel.deaf_ms = 0;
        }
}

// Some show a picture all the same; the rest must be as if it had.
TEST_F(RadeonSleep, PanelThatDoesNotFollow) {
    for (int how = 0; how < 2; ++how) {
        xsim_reset(0);
        start();
        Dumb a = screenful(0x445566);
        ASSERT_EQ(0, on(a));
        sleep();
        xsim_power_loss();
        (how == 0 ? xsim_panel.dead : xsim_panel.no_symbols) = true;
        unsigned lines = xsim_log_lines();
        EXPECT_EQ(0, xr_display_resume(dev()));
        EXPECT_GT(xsim_log_lines(), lines);
        EXPECT_FALSE(xsim_lit());
        frames(1);
        expectAll(0x445566);
        EXPECT_NE(0u, xsim_light());
        EXPECT_EQ(0u, xsim_bad_writes());
        close();
    }
}

TEST_F(RadeonSleep, PanelWithAnotherScrambler) {
    xsim_panel.other_mode = true;
    start();
    sleep();
    xsim_power_loss();
    wake();
}

TEST_F(RadeonSleep, NoEdid) {
    xsim_panel.no_edid = true;
    start();
    sleep();
    xsim_power_loss();
    wake();
    EXPECT_NEAR(2517.5, xsim_clock(), 2) << "as measured";
}

// What cannot be woken is not put to sleep, and nothing is switched off.
TEST_F(RadeonSleep, Refused) {
    for (int how = 0; how < 8; ++how) {
        SCOPED_TRACE(how);
        xsim_reset(0);
        size_t n;
        uint8_t* b = xsim_bios(&n);
        auto table = [&](unsigned i) { return size_t(b[0x304 + 2 * i] | b[0x305 + 2 * i] << 8); };
        switch (how) {
        case 0: xsim_set_bios(false); break;
        case 1: b[0] = 0; break;
        case 2: b[table(76) + 3] = 5; break;          // another version
        case 3: b[0x600 + 16 + 4 + 10] = 8; break;    // no built-in panel
        case 4: b[0x600 + 16 + 4 + 18] = 0x20; break; // on another link
        case 5: b[0x500 + 86] = 1; break;             // an outside clock
        case 6: xsim_panel.dead = true; break;
        case 7: xsim_set_reg(0x12308, 3); break;      // four lanes, it says two
        }
        start();
        Dumb a = screenful(0x445566);
        ASSERT_EQ(0, on(a));
        frames(1);
        uint32_t light = xsim_light();
        EXPECT_EQ(EOPNOTSUPP, xr_display_suspend(dev()));
        EXPECT_EQ(0u, std::string(xsim_last_log()).find("sleep refused: ")) << xsim_last_log();
        EXPECT_TRUE(xsim_lit());
        EXPECT_EQ(light, xsim_light());
        expectAll(0x445566);
        if (how != 7) EXPECT_EQ(0u, xsim_bad_writes());
        close();
    }
}

// The card does not come back: said so, nothing hangs, and it can be unloaded.
TEST_F(RadeonSleep, TheCardDoesNotWake) {
    for (int how = 0; how < 3; ++how) {
        SCOPED_TRACE(how);
        xsim_reset(0);
        start();
        Dumb a = screenful(0x445566);
        ASSERT_EQ(0, on(a));
        sleep();
        xsim_power_loss();
        if (how == 0) xsim_set_reg(0x5428, 0xffffffff);
        if (how == 1) xsim_break_program(0);
        if (how == 2) xsim_bad_memory(true);
        EXPECT_EQ(EIO, xr_display_resume(dev()));
        EXPECT_EQ(0u, std::string(xsim_last_log()).find("wake: ")) << xsim_last_log();
        (void)on(a);
        close();
        xsim_reset(0);
    }
}

// Anything but what the video BIOS leaves: no brightness, nothing written,
// and the screen as without it.
TEST_F(Radeon, LightLeftAlone) {
    struct { uint32_t reg, val; } odd[] = {
        {0x659c, 0}, {0x659c, 0x00001405}, {0x659c, 0x8000ffff}, {0x65a4, 0},
        {0x65a4, 0x0000040e}, {0x65a4, 0x000c0001}, {0x65a4, 0xffffffff},
        {0x6588, 0x02000000}, {0, 0}};
    for (auto& o : odd) {
        SCOPED_TRACE(o.reg + (uint64_t(o.val) << 32));
        xsim_reset(0);
        if (o.reg != 0) xsim_set_reg(o.reg, o.val);
        else xsim_set_light(false);
        uint32_t was[4] = {xsim_reg(0x6588), xsim_reg(0x659c), xsim_reg(0x65a4), xsim_reg(0x65a8)};
        start();
        EXPECT_EQ(o.reg != 0 ? 1u : 0u, xsim_log_lines()) << "says why, once";
        EXPECT_EQ(-1, xdrm_brightness(xdrm_test_device()));
        EXPECT_EQ(ENXIO, xdrm_set_brightness(xdrm_test_device(), 50));
        Dumb a = screenful(0x445566);
        ASSERT_EQ(0, on(a));
        frames(1);
        expectAll(0x445566);
        ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, 0, 0, 0, nullptr, 0, nullptr));
        xdrm_test_close(fd);
        fd = -1;
        xdrm_test_destroy_device();
        created = false;
        EXPECT_EQ(was[0], xsim_reg(0x6588));
        EXPECT_EQ(was[1], xsim_reg(0x659c));
        EXPECT_EQ(was[2], xsim_reg(0x65a4));
        EXPECT_EQ(was[3], xsim_reg(0x65a8));
        EXPECT_EQ(0u, xsim_bad_writes());
    }
}

TEST_F(Radeon, OnlyTheFirmwaresMode) {
    start();
    Dumb a = dumb(800, 600, 0);
    drmModeModeInfo m = mode;
    m.hdisplay = 800;
    m.vdisplay = 600;
    EXPECT_NE(0, drmModeSetCrtc(fd, crtc, a.fb, 0, 0, &conn, 1, &m));
    EXPECT_EQ(0u, xsim_writes());
}

// Off: it says once where the time went, and only if it showed something.
TEST_F(Radeon, SaysWhatPicturesTook) {
    start();
    Dumb a = screenful(1);
    ASSERT_EQ(0, on(a));
    frames(3);
    unsigned before = xsim_log_lines();
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, 0, 0, 0, nullptr, 0, nullptr));
    EXPECT_EQ(before + 1, xsim_log_lines());
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, 0, 0, 0, nullptr, 0, nullptr));
    EXPECT_EQ(before + 1, xsim_log_lines());
}

// A screen that stops must not hang the machine.
TEST_F(Radeon, TheScreenStops) {
    start();
    Dumb a = screenful(1);
    ASSERT_EQ(0, on(a));
    frames(1);
    xsim_stop(true);
    ASSERT_EQ(0, drmModeDirtyFB(fd, a.fb, nullptr, 0));
    uint64_t t = xdrm_test_now();
    a.px[0] = 2;
    ASSERT_EQ(0, drmModeDirtyFB(fd, a.fb, nullptr, 0));
    EXPECT_LT(xdrm_test_now() - t, 100000000u);
    EXPECT_GE(xsim_log_lines(), 1u);
    xsim_stop(false);
    frames(2);
}

TEST_F(Radeon, WhatItRefuses) {
    xsim_set_reg(0x5428, 0);
    EXPECT_EQ("the card was never set up", refused());
    xsim_reset(0);
    xsim_set_reg(0x6e70, 0);
    EXPECT_EQ("no screen is on", refused());
    xsim_reset(0);
    xsim_set_reg(0x7a70, 1);
    EXPECT_EQ("more than one screen is on", refused());
    xsim_reset(0);
    xsim_set_reg(0x6804, 4u << 20 | 2);
    EXPECT_EQ("tiled framebuffer", refused());
    xsim_reset(0);
    xsim_set_aperture(64ull << 20);
    EXPECT_EQ("too little video memory", refused());
    xsim_reset(0);
    xsim_set_reg(0x6810, 0x2000000);
    EXPECT_EQ("the firmware's framebuffer is in our way", refused());
    xsim_reset(0);
    xsim_set_reg(0x6844, 1u << 16);
    EXPECT_EQ("the firmware left the picture locked", refused());
    xsim_reset(0);
    xsim_stop(true);
    EXPECT_EQ("the screen does not scan", refused());
}

}  // namespace
