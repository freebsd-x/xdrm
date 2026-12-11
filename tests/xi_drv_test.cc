// xdrm_intel on a simulated display engine, driven through real libdrm.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <cerrno>
#include <cstdlib>
#include <string>

#include "../os/user/xdrm_test.h"
#include "xi_sim.h"

extern "C" {  // xi_drv.h, which is not for C++ with libdrm's headers
int xi_brightness(struct xdrm_device*);
int xi_set_brightness(struct xdrm_device*, unsigned percent);
}

namespace {

constexpr uint64_t kFrame = 16666667;

struct Dumb {
    uint32_t handle = 0, pitch = 0, fb = 0;
    uint64_t size = 0;
    uint32_t* px = nullptr;
};

struct Event {
    int n = 0;
    uint64_t us = 0;
} g_event;

class Intel : public ::testing::Test {
protected:
    int fd = -1;
    uint32_t crtc = 0, conn = 0;
    drmModeModeInfo mode{};
    bool created = false;

    void SetUp() override {
        xdrm_test_set_privileged(false);
        sim_reset();
    }
    void start() {
        const char* why = nullptr;
        ASSERT_EQ(0, sim_create(&why)) << (why ? why : "");
        created = true;
        EXPECT_EQ(0u, sim_writes()) << "nothing changes until a client asks";
        fd = xdrm_test_open();
        ASSERT_GE(fd, 0);
        drmModeRes* r = drmModeGetResources(fd);
        ASSERT_NE(nullptr, r);
        crtc = r->crtcs[0];
        conn = r->connectors[0];
        drmModeFreeResources(r);
        drmModeConnector* c = drmModeGetConnector(fd, conn);
        ASSERT_NE(nullptr, c);
        EXPECT_EQ(uint32_t(DRM_MODE_CONNECTOR_eDP), c->connector_type);
        mode = c->modes[0];
        drmModeFreeConnector(c);
    }
    void TearDown() override {
        if (fd >= 0) xdrm_test_close(fd);
        if (created) xdrm_test_destroy_device();
        EXPECT_EQ(0, xdrm_test_allocations());
        EXPECT_EQ(0u, sim_bad_writes());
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
    Dumb screenful(uint32_t color) { return dumb(SIM_W, SIM_H, color); }
    int on(const Dumb& d) {
        return drmModeSetCrtc(fd, crtc, d.fb, 0, 0, &conn, 1, &mode);
    }
    int flip(const Dumb& d) {
        return drmModePageFlip(fd, crtc, d.fb, DRM_MODE_PAGE_FLIP_EVENT, nullptr);
    }
    // Run until the flip event comes.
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
    int dpms(uint64_t v) {
        drmModeObjectProperties* ps = drmModeObjectGetProperties(fd, conn, DRM_MODE_OBJECT_CONNECTOR);
        uint32_t id = 0;
        for (uint32_t i = 0; i < ps->count_props; i++) {
            drmModePropertyRes* p = drmModeGetProperty(fd, ps->props[i]);
            if (std::string(p->name) == "DPMS") id = p->prop_id;
            drmModeFreeProperty(p);
        }
        drmModeFreeObjectProperties(ps);
        return drmModeConnectorSetProperty(fd, conn, id, v);
    }
    void frames(int n) { xdrm_test_advance(n * kFrame); }
};

TEST_F(Intel, OffersTheFirmwaresMode) {
    start();
    EXPECT_EQ(SIM_W, mode.hdisplay);
    EXPECT_EQ(SIM_H, mode.vdisplay);
    EXPECT_EQ(25200u, mode.clock);
    EXPECT_EQ(800u, mode.htotal);
    EXPECT_EQ(525u, mode.vtotal);
    EXPECT_EQ(60u, mode.vrefresh);
    EXPECT_STREQ("640x480", mode.name);
    EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0));
}

TEST_F(Intel, ShowsABufferAndGivesTheScreenBack) {
    start();
    Dumb d = screenful(0x112233);
    d.px[479 * d.pitch / 4 + 639] = 0xabcdef;
    ASSERT_EQ(0, on(d)) << strerror(errno);
    frames(1);
    EXPECT_EQ(0x112233u, sim_pixel(0, 0));
    EXPECT_EQ(0xabcdefu, sim_pixel(639, 479));
    EXPECT_GE(sim_surface(), 0x20000000u);
    EXPECT_EQ(0u, sim_console_restores());
    xdrm_test_close(fd);
    fd = -1;
    frames(1);
    EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0));
    EXPECT_EQ(0x40000u, sim_surface());
    EXPECT_EQ(1u, sim_console_restores());
}

TEST_F(Intel, DeviceGoesAwayWithTheFirmwaresPicture) {
    start();
    Dumb d = screenful(1);
    ASSERT_EQ(0, on(d));
    frames(1);
    EXPECT_EQ(1u, sim_pixel(5, 5));
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, 0, 0, 0, nullptr, 0, nullptr));
    EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(5, 5));
    ASSERT_EQ(0, on(d)) << "and on again";
    frames(1);
    EXPECT_EQ(1u, sim_pixel(5, 5));
}

TEST_F(Intel, RegistersAreAsTheFirmwareLeftThemAfterwards) {
    start();
    const uint32_t regs[] = {0x70180, 0x70188, 0x7018c, 0x70190, 0x7019c, 0x701a4};
    uint32_t before[6];
    for (int i = 0; i < 6; i++) before[i] = sim_reg(regs[i]);
    ASSERT_EQ(0, on(dumb(SIM_W + 64, SIM_H, 0, DRM_FORMAT_XBGR8888)));
    frames(2);
    xdrm_test_close(fd);
    fd = -1;
    for (int i = 0; i < 6; i++) EXPECT_EQ(before[i], sim_reg(regs[i])) << i;
}

// The event must mean it: the new buffer is on the screen, the old is not.
TEST_F(Intel, FlipEventsComeWhenTheScreenHasFlipped) {
    start();
    Dumb b[5];
    for (uint32_t i = 0; i < 5; i++) b[i] = screenful(i + 1);
    ASSERT_EQ(0, on(b[0]));
    frames(2);
    for (uint32_t i = 1; i < 40; i++) {
        xdrm_test_advance((i * 1234567) % kFrame);  // any point of the frame
        ASSERT_EQ(0, flip(b[i % 5])) << strerror(errno);
        ASSERT_TRUE(waitFlip());
        ASSERT_EQ(i % 5 + 1, sim_pixel(100, 100)) << i;
        // The time is that of the vblank, to the line.
        EXPECT_NEAR(double(sim_last_vblank()) / 1000, double(g_event.us), 150) << i;
    }
}

// The panel's clock is never exactly what it says.
TEST_F(Intel, StaysInStepWithAPanelThatDrifts) {
    for (int ppm : {-3000, 3000}) {
        sim_reset();
        sim_set_drift_ppm(ppm);
        start();
        Dumb b[2] = {screenful(1), screenful(2)};
        ASSERT_EQ(0, on(b[0]));
        frames(2);
        for (uint32_t i = 1; i < 200; i++) {
            ASSERT_EQ(0, flip(b[i % 2]));
            ASSERT_TRUE(waitFlip(1000));
            ASSERT_EQ(i % 2 + 1, sim_pixel(9, 9)) << ppm << " " << i;
        }
        // Idle for a minute, then again.
        frames(3600);
        ASSERT_EQ(0, flip(b[0]));
        ASSERT_TRUE(waitFlip());
        EXPECT_EQ(1u, sim_pixel(9, 9)) << ppm;
        xdrm_test_close(fd);
        fd = -1;
        xdrm_test_destroy_device();
        created = false;
        EXPECT_EQ(0u, sim_bad_writes());
    }
}

TEST_F(Intel, BuffersCanGoAwayWhileShown) {
    start();
    for (uint32_t i = 1; i < 12; i++) {
        Dumb d = screenful(i);
        ASSERT_EQ(0, i == 1 ? on(d) : flip(d));
        if (i > 1) { ASSERT_TRUE(waitFlip()); }
        else frames(1);
        EXPECT_EQ(i, sim_pixel(3, 3));
        ASSERT_EQ(0, drmModeDestroyDumbBuffer(fd, d.handle));
        EXPECT_EQ(i, sim_pixel(3, 3));
    }
}

TEST_F(Intel, XbgrAndPanning) {
    start();
    Dumb d = dumb(SIM_W * 2, SIM_H * 2, 0x0000ff, DRM_FORMAT_XBGR8888);
    d.px[10 * d.pitch / 4 + 20] = 0xff0000;
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, d.fb, 20, 10, &conn, 1, &mode));
    frames(1);
    EXPECT_EQ(0x0000ffu, sim_pixel(0, 0));
    EXPECT_EQ(0xff0000u, sim_pixel(1, 1));
}

TEST_F(Intel, Cursor) {
    start();
    Dumb d = screenful(0x000040);
    ASSERT_EQ(0, on(d));
    Dumb c = dumb(64, 64, 0xff00ff00, DRM_FORMAT_ARGB8888);
    ASSERT_EQ(0, drmModeSetCursor(fd, crtc, c.handle, 64, 64)) << strerror(errno);
    ASSERT_EQ(0, drmModeMoveCursor(fd, crtc, 100, 200));
    frames(1);
    EXPECT_EQ(0x00ff00u, sim_pixel(100, 200));
    EXPECT_EQ(0x00ff00u, sim_pixel(163, 263));
    EXPECT_EQ(0x000040u, sim_pixel(99, 200));
    EXPECT_EQ(0x000040u, sim_pixel(164, 200));
    // Half off the top left corner.
    ASSERT_EQ(0, drmModeMoveCursor(fd, crtc, -32, -16));
    frames(1);
    EXPECT_EQ(0x00ff00u, sim_pixel(31, 47));
    EXPECT_EQ(0x000040u, sim_pixel(32, 0));
    EXPECT_EQ(0x000040u, sim_pixel(0, 48));
    // Off the screen altogether, and back.
    ASSERT_EQ(0, drmModeMoveCursor(fd, crtc, 2000, 10));
    frames(1);
    EXPECT_EQ(0x000040u, sim_pixel(31, 10));
    ASSERT_EQ(0, drmModeMoveCursor(fd, crtc, 0, 0));
    frames(1);
    EXPECT_EQ(0x00ff00u, sim_pixel(0, 0));
    // A flip leaves it alone.
    Dumb e = screenful(0x000041);
    ASSERT_EQ(0, flip(e));
    ASSERT_TRUE(waitFlip());
    EXPECT_EQ(0x00ff00u, sim_pixel(0, 0));
    EXPECT_EQ(0x000041u, sim_pixel(600, 400));
    // Sizes the hardware has not.
    Dumb odd = dumb(48, 48, 0, DRM_FORMAT_ARGB8888);
    EXPECT_NE(0, drmModeSetCursor(fd, crtc, odd.handle, 48, 48));
    ASSERT_EQ(0, drmModeSetCursor(fd, crtc, 0, 0, 0));
    frames(1);
    EXPECT_EQ(0x000041u, sim_pixel(0, 0));
}

TEST_F(Intel, CursorTakesItsShareOfTheDisplayBuffer) {
    start();
    ASSERT_EQ(0, on(screenful(0)));
    EXPECT_EQ((859u << 16), sim_reg(0x7027c));
    EXPECT_EQ((891u << 16) | 860, sim_reg(0x7017c));
    // Watermarks that no longer fit are off; the others stay.
    for (int l = 0; l < 8; l++)
        EXPECT_EQ(100u + l * 100 < 860, (sim_reg(0x70240 + l * 4) & 0x80000000) != 0) << l;
}

TEST_F(Intel, NoCursorPlaneWhenThereIsNoRoom) {
    sim_set_reg(0x7027c, 150u << 16);
    start();
    ASSERT_EQ(0, on(screenful(7)));
    frames(1);
    EXPECT_EQ(7u, sim_pixel(0, 0));
    Dumb c = dumb(64, 64, 0xff00ff00, DRM_FORMAT_ARGB8888);
    EXPECT_NE(0, drmModeSetCursor(fd, crtc, c.handle, 64, 64));
    EXPECT_EQ(150u << 16, sim_reg(0x7027c));
}

TEST_F(Intel, RefusesWhatItCannotShow) {
    start();
    Dumb d = screenful(0);
    drmModeModeInfo m = mode;
    m.hdisplay = 320;
    m.vdisplay = 200;
    EXPECT_NE(0, drmModeSetCrtc(fd, crtc, d.fb, 0, 0, &conn, 1, &m));
    Dumb small = dumb(320, 200, 0);
    EXPECT_NE(0, on(small));
    EXPECT_EQ(0u, sim_writes());
}

// The laptop this was written for: 800x600 scaled up to 1920x1080.
TEST_F(Intel, TurnsTheFirmwaresScalingOff) {
    sim_reset_scaled();
    EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(639, 479));
    const uint32_t regs[] = {0x6001c, 0x68180, 0x68170, 0x68174,
                             0x70180, 0x70188, 0x7018c, 0x70190, 0x7019c, 0x701a4};
    uint32_t before[10];
    for (int i = 0; i < 10; i++) before[i] = sim_reg(regs[i]);
    start();
    EXPECT_EQ(SIM_W, mode.hdisplay);
    EXPECT_EQ(SIM_H, mode.vdisplay);
    for (int round = 0; round < 8; round++) {
        Dumb d = screenful(0x112233);
        d.px[479 * d.pitch / 4 + 639] = 0xabcdef;
        xdrm_test_advance(round * 2111111);  // any point of a frame
        ASSERT_EQ(0, on(d)) << strerror(errno);
        // One picture or the other: never a frame of both.
        for (int ms = 0; ms < 40; ms++) {
            uint32_t a = sim_pixel(2, 1), b = sim_pixel(639, 479);
            EXPECT_TRUE((a == SIM_FIRMWARE && b == SIM_FIRMWARE) ||
                        (a == 0x112233 && b == 0xabcdef)) << std::hex << a << " " << b;
            xdrm_test_advance(1000000);
        }
        EXPECT_EQ(0xabcdefu, sim_pixel(639, 479));
        ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, 0, 0, 0, nullptr, 0, nullptr));
        EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0));
        EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(639, 479));
        for (int i = 0; i < 10; i++) EXPECT_EQ(before[i], sim_reg(regs[i])) << i;
    }
    // Enough watermark, within the plane's share of the buffer.
    EXPECT_EQ(0x80000000u | 26u << 14 | 128, sim_reg(0x70240));
    EXPECT_EQ(413u << 16, sim_reg(0x7027c));
    EXPECT_EQ((445u << 16) | 414, sim_reg(0x7017c));
}

TEST_F(Intel, DpmsOffAndOn) {
    start();
    Dumb d = screenful(0x55), other = screenful(0x66);
    ASSERT_EQ(0, on(d));
    EXPECT_EQ(0, dpms(DRM_MODE_DPMS_OFF));
    EXPECT_EQ(0u, sim_light());
    frames(5);
    EXPECT_EQ(0u, sim_light());
    EXPECT_EQ(0u, sim_console_restores()) << "dark, not the console";
    ASSERT_EQ(0, dpms(DRM_MODE_DPMS_ON));
    EXPECT_EQ(unsigned(SIM_LIGHT_MAX), sim_light());
    frames(1);
    EXPECT_EQ(0x55u, sim_pixel(0, 0));
    // Lit by a mode set too, and not before the new picture is there.
    ASSERT_EQ(0, dpms(DRM_MODE_DPMS_OFF));
    ASSERT_EQ(0, on(other));
    frames(1);
    EXPECT_EQ(0x66u, sim_pixel(0, 0));
    EXPECT_EQ(unsigned(SIM_LIGHT_MAX), sim_light());
}

TEST_F(Intel, NobodyIsLeftInTheDark) {
    start();
    ASSERT_EQ(0, on(screenful(0x55)));
    ASSERT_EQ(0, dpms(DRM_MODE_DPMS_OFF));
    EXPECT_EQ(0u, sim_light());
    xdrm_test_close(fd);  // the client died
    fd = -1;
    EXPECT_EQ(unsigned(SIM_LIGHT_MAX), sim_light());
    EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0));
}

TEST_F(Intel, Brightness) {
    start();
    xdrm_device* dev = xdrm_test_device();
    EXPECT_EQ(100, xi_brightness(dev));
    for (int p = 0; p <= 100; p++) {
        ASSERT_EQ(0, xi_set_brightness(dev, p));
        ASSERT_EQ(p, xi_brightness(dev));
    }
    EXPECT_EQ(unsigned(SIM_LIGHT_MAX), sim_light());
    xi_set_brightness(dev, 0);
    EXPECT_EQ(SIM_LIGHT_MAX / 50u, sim_light()) << "never quite dark";
    // Set in the dark, it counts once there is light.
    ASSERT_EQ(0, on(screenful(1)));
    ASSERT_EQ(0, dpms(DRM_MODE_DPMS_OFF));
    EXPECT_EQ(0, xi_set_brightness(dev, 50));
    EXPECT_EQ(0u, sim_light());
    EXPECT_EQ(50, xi_brightness(dev));
    ASSERT_EQ(0, dpms(DRM_MODE_DPMS_ON));
    EXPECT_EQ(3825u, sim_light());
}

// The same with the panel's power, its link and the pipe going off too.
TEST_F(Intel, PanelPowerOffAndOn) {
    const uint32_t regs[] = {0x7f008, 0x6f400, 0x64000, 0x64040, 0xc7204};
    for (int aux : {SIM_AUX_OK, SIM_AUX_DEFERS, SIM_AUX_DEAF_EVERY_3RD}) {
        sim_reset();
        sim_set_panel_off(true);
        sim_set_aux(aux);
        start();
        Dumb d = screenful(0x55), e = screenful(0x66), cur = dumb(64, 64, 0xff00ff00, DRM_FORMAT_ARGB8888);
        ASSERT_EQ(0, on(d));
        ASSERT_EQ(0, drmModeSetCursor(fd, crtc, cur.handle, 64, 64));
        frames(1);
        uint32_t before[5];
        for (int i = 0; i < 5; i++) before[i] = sim_reg(regs[i]);
        for (int round = 0; round < 4; round++) {
            ASSERT_EQ(0, dpms(DRM_MODE_DPMS_OFF));
            ASSERT_EQ(0, dpms(DRM_MODE_DPMS_STANDBY));
            EXPECT_FALSE(sim_panel_has_power());
            EXPECT_EQ(0u, sim_light());
            if (round & 1) frames(600);
            EXPECT_EQ(0u, sim_console_restores());
            if (round & 2) ASSERT_EQ(0, on(e));
            else ASSERT_EQ(0, dpms(DRM_MODE_DPMS_ON));
            EXPECT_TRUE(sim_panel_has_power());
            EXPECT_EQ(unsigned(SIM_LIGHT_MAX), sim_light()) << aux << " " << round;
            frames(1);
            EXPECT_EQ(round & 2 ? 0x66u : 0x55u, sim_pixel(300, 300));
            EXPECT_EQ(0x00ff00u, sim_pixel(0, 0));
            for (int i = 0; i < 5; i++) {
                uint32_t level = i == 2 ? 5u << 24 : 0;  // as the panel asked
                EXPECT_EQ(before[i] & ~level & ~0x40000000u,
                          sim_reg(regs[i]) & ~level & ~0x40000080u) << i;
            }
            ASSERT_EQ(0, flip(round & 2 ? d : e));
            ASSERT_TRUE(waitFlip());
            EXPECT_EQ(round & 2 ? 0x55u : 0x66u, sim_pixel(300, 300));
            ASSERT_EQ(0, flip(round & 2 ? e : d));
            ASSERT_TRUE(waitFlip());
            if (round & 2) { ASSERT_EQ(0, flip(d)); ASSERT_TRUE(waitFlip()); }
        }
        EXPECT_STREQ("link: trained, swing 1 pre-emphasis 1 (the firmware's level 0)", sim_log_line());
        // The console gets it back from the dark as well.
        ASSERT_EQ(0, dpms(DRM_MODE_DPMS_OFF));
        ASSERT_EQ(0, drmDropMaster(fd));
        EXPECT_EQ(unsigned(SIM_LIGHT_MAX), sim_light());
        EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0));
        ASSERT_EQ(0, drmSetMaster(fd));
        xdrm_test_close(fd);
        fd = -1;
        EXPECT_EQ(unsigned(SIM_LIGHT_MAX), sim_light());
        EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0));
        xdrm_test_destroy_device();
        created = false;
        EXPECT_EQ(0u, sim_bad_writes());
    }
}

// A panel that will not train: said so, and lit anyway, in good time.
TEST_F(Intel, PanelThatDoesNotComeBack) {
    for (int link : {SIM_LINK_DEAD, SIM_LINK_NO_SYMBOLS}) {
        sim_reset();
        sim_set_panel_off(true);
        start();
        ASSERT_EQ(0, on(screenful(0x55)));
        ASSERT_EQ(0, dpms(DRM_MODE_DPMS_OFF));
        sim_set_link(link);
        uint64_t t = xdrm_test_now();
        ASSERT_EQ(0, dpms(DRM_MODE_DPMS_ON));
        EXPECT_LT(xdrm_test_now() - t, 2500000000u);
        EXPECT_STREQ("link: not trained", sim_log_line());
        EXPECT_EQ(unsigned(SIM_LIGHT_MAX), sim_light());
        frames(1);
        EXPECT_EQ(0x55u, sim_pixel(0, 0));
        sim_set_link(SIM_LINK_OK);
        ASSERT_EQ(0, dpms(DRM_MODE_DPMS_OFF));
        ASSERT_EQ(0, dpms(DRM_MODE_DPMS_ON));
        EXPECT_STRNE("link: not trained", sim_log_line());
        xdrm_test_close(fd);
        fd = -1;
        xdrm_test_destroy_device();
        created = false;
        EXPECT_EQ(0u, sim_bad_writes());
    }
}

// Links it would not know how to bring up stay up.
TEST_F(Intel, KeepsALinkItDoesNotKnow) {
    for (auto [reg, val] : {std::pair{0x64000u, 0x80000010u}, {0x64040u, 0x40300u}}) {
        sim_reset();
        sim_set_panel_off(true);
        sim_set_reg(reg, val);
        start();
        ASSERT_EQ(0, on(screenful(0x55)));
        ASSERT_EQ(0, dpms(DRM_MODE_DPMS_OFF));
        EXPECT_TRUE(sim_panel_has_power());
        EXPECT_EQ(0u, sim_light());
        EXPECT_EQ(val, sim_reg(reg));
        xdrm_test_close(fd);
        fd = -1;
        xdrm_test_destroy_device();
        created = false;
    }
}

// A light that is off, or done some other way: not ours.
TEST_F(Intel, LeavesAStrangeLightAlone) {
    for (auto [reg, val] : {std::pair{0xc8250u, 0u}, {0xc7204u, 3u}, {0xc7200u, 0u}, {0xc8254u, 0u}}) {
        sim_reset();
        sim_set_reg(reg, val);
        start();
        EXPECT_EQ(-1, xi_brightness(xdrm_test_device()));
        EXPECT_NE(0, xi_set_brightness(xdrm_test_device(), 50));
        ASSERT_EQ(0, on(screenful(0x55)));
        ASSERT_EQ(0, dpms(DRM_MODE_DPMS_OFF));
        EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0));
        ASSERT_EQ(0, dpms(DRM_MODE_DPMS_ON));
        frames(1);
        EXPECT_EQ(0x55u, sim_pixel(0, 0));
        EXPECT_EQ(val, sim_reg(reg));
        xdrm_test_close(fd);
        fd = -1;
        xdrm_test_destroy_device();
        created = false;
    }
}

// The panel's EDID: the property's bytes.
TEST_F(Intel, AsksThePanelWhatItIs) {
    auto read = [&] {
        std::string out;
        drmModeObjectProperties* ps = drmModeObjectGetProperties(fd, conn, DRM_MODE_OBJECT_CONNECTOR);
        for (uint32_t i = 0; i < ps->count_props; i++) {
            drmModePropertyRes* p = drmModeGetProperty(fd, ps->props[i]);
            if (std::string(p->name) == "EDID" && ps->prop_values[i]) {
                drmModePropertyBlobRes* b = drmModeGetPropertyBlob(fd, uint32_t(ps->prop_values[i]));
                if (b) out.assign(static_cast<char*>(b->data), b->length);
                drmModeFreePropertyBlob(b);
            }
            drmModeFreeProperty(p);
        }
        drmModeFreeObjectProperties(ps);
        return out;
    };
    auto size = [&] {
        drmModeConnector* c = drmModeGetConnector(fd, conn);
        std::pair<int, int> s(c->mmWidth, c->mmHeight);
        drmModeFreeConnector(c);
        return s;
    };
    auto again = [&] {
        xdrm_test_close(fd);
        fd = -1;
        xdrm_test_destroy_device();
        created = false;
        EXPECT_EQ(0u, sim_bad_writes());
        sim_reset();
    };
    for (int mode : {SIM_AUX_OK, SIM_AUX_DEFERS, SIM_AUX_DEAF_EVERY_3RD, SIM_AUX_SHORT}) {
        sim_set_aux(mode);
        start();
        EXPECT_EQ(std::string(reinterpret_cast<char*>(sim_edid()), 256), read()) << mode;
        EXPECT_EQ(std::pair(309, 174), size());
        EXPECT_STREQ("panel AUO B140HAN04.0, 309x174 mm, DP 1.2, "
                     "link 2 of 2 lanes at 2700 of 2700 MHz", sim_log_line());
        again();
    }
    // Nothing to be had: the display works all the same, and soon.
    for (int mode : {SIM_AUX_DEAD, SIM_AUX_STUCK, SIM_AUX_NO_EDID}) {
        sim_set_aux(mode);
        uint64_t t = xdrm_test_now();
        start();
        EXPECT_LT(xdrm_test_now() - t, 1000000000u) << mode;
        EXPECT_EQ("", read()) << mode;
        EXPECT_EQ(std::pair(169, 127), size());
        ASSERT_EQ(0, on(screenful(0x55)));
        frames(1);
        EXPECT_EQ(0x55u, sim_pixel(0, 0));
        again();
    }
    // Spoilt: none of it, or the part that is not.
    sim_edid()[20]++;
    start();
    EXPECT_EQ("", read());
    again();
    sim_edid()[200]++;
    start();
    std::string e = read();
    ASSERT_EQ(128u, e.size());
    EXPECT_EQ(0, e[126]);
    uint8_t sum = 0;
    for (char ch : e) sum += uint8_t(ch);
    EXPECT_EQ(0, sum);
    again();
    // With the panel's power off there is nobody to ask.
    sim_set_reg(0xc7200, 0);
    start();
    EXPECT_STREQ("", sim_log_line());
}

// What a VT switch does: the console's picture while nobody is master.
TEST_F(Intel, AVtSwitchShowsTheConsole) {
    start();
    Dumb d = screenful(0x55);
    ASSERT_EQ(0, on(d));
    frames(1);
    for (int dark = 0; dark < 2; dark++) {
        if (dark) ASSERT_EQ(0, dpms(DRM_MODE_DPMS_OFF));
        ASSERT_EQ(0, drmDropMaster(fd));
        frames(1);
        EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0));
        EXPECT_EQ(unsigned(SIM_LIGHT_MAX), sim_light());
        EXPECT_EQ(unsigned(dark + 1), sim_console_restores());
        // Somebody has a look at the device meanwhile.
        int other = xdrm_test_open();
        EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0));
        xdrm_test_close(other);
        ASSERT_EQ(0, drmSetMaster(fd));
        if (dark) ASSERT_EQ(0, dpms(DRM_MODE_DPMS_ON));
        frames(1);
        EXPECT_EQ(0x55u, sim_pixel(0, 0));
    }
    Dumb e = screenful(0x77);
    ASSERT_EQ(0, flip(e));
    ASSERT_TRUE(waitFlip());
    EXPECT_EQ(0x77u, sim_pixel(0, 0));
}

TEST_F(Intel, DoesNotTakeWhatItCannotKeep) {
    auto why = [](uint32_t reg, uint32_t val) -> std::string {
        sim_reset();
        sim_set_reg(reg, val);
        const char* s = nullptr;
        EXPECT_NE(0, sim_create(&s));
        return s ? s : "";
    };
    EXPECT_EQ("no screen is on", why(0x6f400, 0));
    EXPECT_EQ("the primary plane is off", why(0x70180, 0));
    EXPECT_EQ("the firmware's framebuffer is in our way", why(0x7019c, 0x20000000));
    sim_reset();
    sim_set_ggtt_size(512u << 20);
    const char* s = nullptr;
    EXPECT_NE(0, sim_create(&s));
    EXPECT_STREQ("the GGTT is too small", s);
    EXPECT_EQ(0u, sim_writes());
}

}  // namespace
