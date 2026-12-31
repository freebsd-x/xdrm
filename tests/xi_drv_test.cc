// xdrm_intel on a simulated display engine, driven through real libdrm.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "../os/user/xdrm_test.h"
#include "../drivers/intel/xi_vbt.h"
#include "xi_sim.h"

extern "C" {  // xi_drv.h, which is not for C++ with libdrm's headers
int xi_brightness(struct xdrm_device*);
int xi_set_brightness(struct xdrm_device*, unsigned percent);
unsigned xi_underruns(struct xdrm_device*);
void xi_psr_status(struct xdrm_device*, char*, size_t);
void xi_dc_status(struct xdrm_device*, char*, size_t);
void xi_ports_status(struct xdrm_device*, char*, size_t);
int xi_display_suspend(struct xdrm_device*);
int xi_display_resume(struct xdrm_device*);
void xi_dc_gpu(struct xdrm_device*, bool);
struct xi_console { void* vaddr; uint32_t width, height, stride; };
int xi_console_make(struct xdrm_device*, struct xi_console*);
void xi_console_use(struct xdrm_device*, bool on);
void xi_console_free(struct xdrm_device*, bool keep);
int xdrm_brightness(struct xdrm_device*);
int xdrm_set_brightness(struct xdrm_device*, unsigned percent);
}

namespace {

// The driver goes back to the console's picture a little after the screen is let
// go of (CONSOLE_WAIT_NS): that long by the test clock, and its worker run.
void consoleWait() {
    xdrm_test_advance(500000000ull);
    (void)xdrm_test_work();
}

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
    int dpms(uint64_t v) { return dpmsOf(conn, v); }
    int dpmsOf(uint32_t conn, uint64_t v) {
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
    consoleWait();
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
    consoleWait();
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
        consoleWait();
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
    // Watermarks for a whole panel (more than the firmware's small picture
    // needs), within the plane's share of the buffer: 3 us is 0.59 blocks, +1.
    EXPECT_EQ(0x80000000u | 2, sim_reg(0x70240));
    for (int l = 1; l < 8; l++) EXPECT_NE(0u, sim_reg(0x70240 + l * 4) & 0x80000000) << l;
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
    // The same through the framework, as the backlight device has it.
    ASSERT_EQ(0, xdrm_set_brightness(dev, 40));
    EXPECT_EQ(40, xdrm_brightness(dev));
    EXPECT_EQ(40, xi_brightness(dev));
    ASSERT_EQ(0, xdrm_set_brightness(dev, 150));
    EXPECT_EQ(100, xdrm_brightness(dev));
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
            // Dark at once: the panel's power going off (half a second) isn't waited
            // for; the desktop would stand still that long. Lit again, it is.
            const uint64_t t = xdrm_test_now();
            ASSERT_EQ(0, dpms(DRM_MODE_DPMS_OFF));
            EXPECT_LT(xdrm_test_now() - t, 150000000u) << round;
            EXPECT_EQ(0u, sim_reg(0xc7204) & 1);
            ASSERT_EQ(0, dpms(DRM_MODE_DPMS_STANDBY));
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
        consoleWait();
        EXPECT_EQ(unsigned(SIM_LIGHT_MAX), sim_light());
        EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0));
        ASSERT_EQ(0, drmSetMaster(fd));
        xdrm_test_close(fd);
        consoleWait();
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
        consoleWait();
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
        consoleWait();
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
        EXPECT_EQ(-1, xdrm_brightness(xdrm_test_device()));
        EXPECT_EQ(ENXIO, xdrm_set_brightness(xdrm_test_device(), 50));
        ASSERT_EQ(0, on(screenful(0x55)));
        ASSERT_EQ(0, dpms(DRM_MODE_DPMS_OFF));
        EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0));
        ASSERT_EQ(0, dpms(DRM_MODE_DPMS_ON));
        frames(1);
        EXPECT_EQ(0x55u, sim_pixel(0, 0));
        EXPECT_EQ(val, sim_reg(reg));
        xdrm_test_close(fd);
        consoleWait();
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
        consoleWait();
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
                     "link 2 of 2 lanes at 2700 of 2700 MHz, no self refresh",
                     sim_log_line());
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
    EXPECT_EQ(std::string::npos, std::string(sim_log_line()).find("panel")) << sim_log_line();
}

// Signing in: the sign-in screen lets go, and the desktop opens the device straight
// after. The last frame stays up meanwhile, with no console in between.
TEST_F(Intel, TheNextOneTakesOverFromTheLastFrame) {
    start();
    Dumb d = screenful(0x55);
    ASSERT_EQ(0, on(d));
    frames(1);
    const unsigned restores = sim_console_restores();
    ASSERT_EQ(0, drmDropMaster(fd));
    frames(2);
    EXPECT_EQ(0x55u, sim_pixel(0, 0)) << "the last frame, still";
    int next = xdrm_test_open();          // master: nobody else is
    consoleWait();
    EXPECT_EQ(0x55u, sim_pixel(0, 0)) << "no console's picture for the next one";
    EXPECT_EQ(restores, sim_console_restores());
    EXPECT_EQ(unsigned(SIM_LIGHT_MAX), sim_light());
    xdrm_test_close(next);
    // That one gone too, with nobody after it: the console's.
    consoleWait();
    EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0));
    EXPECT_EQ(restores + 1, sim_console_restores());
    ASSERT_EQ(0, drmSetMaster(fd));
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
        consoleWait();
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

// Tiles as the GPU lays them out (gen9, no bit-6 swizzling): 4 KB each,
// X 512 bytes by 8 rows, Y 128 bytes by 32 in columns 16 bytes wide.
uint32_t& tiledPixel(uint32_t* px, uint64_t mod, uint32_t pitch, uint32_t x, uint32_t y) {
    const uint32_t bx = x * 4;
    uint32_t at;
    if (mod == I915_FORMAT_MOD_X_TILED) {
        const uint32_t tile = (y / 8) * (pitch / 512) + bx / 512;
        at = tile * 4096 + (y % 8) * 512 + bx % 512;
    } else {
        const uint32_t tile = (y / 32) * (pitch / 128) + bx / 128;
        const uint32_t column = (bx % 128) / 16;
        at = tile * 4096 + column * 32 * 16 + (y % 32) * 16 + bx % 16;
    }
    return px[at / 4];
}

int addTiled(int fd, const Dumb& d, uint32_t w, uint32_t h, uint32_t pitch, uint64_t mod,
             uint32_t* fb, uint32_t offset = 0) {
    uint32_t handles[4] = {d.handle}, pitches[4] = {pitch}, offsets[4] = {offset};
    uint64_t mods[4] = {mod};
    return drmModeAddFB2WithModifiers(fd, w, h, DRM_FORMAT_XRGB8888, handles, pitches,
                                      offsets, mods, fb, DRM_MODE_FB_MODIFIERS);
}

std::set<uint64_t> modifiersOf(int fd, uint32_t plane) {
    std::set<uint64_t> out;
    drmModeObjectProperties* ps = drmModeObjectGetProperties(fd, plane, DRM_MODE_OBJECT_PLANE);
    for (uint32_t i = 0; ps && i < ps->count_props; i++) {
        drmModePropertyRes* p = drmModeGetProperty(fd, ps->props[i]);
        if (std::string(p->name) == "IN_FORMATS") {
            drmModePropertyBlobRes* b = drmModeGetPropertyBlob(fd, uint32_t(ps->prop_values[i]));
            drmModeFormatModifierIterator it{};
            while (b && drmModeFormatModifierBlobIterNext(b, &it))
                if (it.fmt == DRM_FORMAT_XRGB8888) out.insert(it.mod);
            drmModeFreePropertyBlob(b);
        }
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(ps);
    return out;
}

TEST_F(Intel, OffersTiles) {
    start();
    drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
    drmModePlaneRes* pr = drmModeGetPlaneResources(fd);
    ASSERT_NE(nullptr, pr);
    int primaries = 0, cursors = 0;
    for (uint32_t i = 0; i < pr->count_planes; i++) {
        const std::set<uint64_t> mods = modifiersOf(fd, pr->planes[i]);
        if (mods.count(I915_FORMAT_MOD_X_TILED)) {
            primaries++;
            EXPECT_EQ((std::set<uint64_t>{DRM_FORMAT_MOD_LINEAR, I915_FORMAT_MOD_X_TILED,
                                          I915_FORMAT_MOD_Y_TILED}),
                      mods);
        } else {
            cursors++;  // ARGB only: no XRGB at all
        }
    }
    drmModeFreePlaneResources(pr);
    EXPECT_EQ(1, primaries);
    EXPECT_EQ(1, cursors);
}

TEST_F(Intel, ShowsTiledPictures) {
    start();
    const uint32_t pitch = SIM_W * 4;  // 5 X tiles, 20 Y tiles
    const uint64_t mods[] = {I915_FORMAT_MOD_X_TILED, I915_FORMAT_MOD_Y_TILED};
    for (uint64_t mod : mods) {
        SCOPED_TRACE(mod == I915_FORMAT_MOD_X_TILED ? "X" : "Y");
        Dumb d = dumb(SIM_W, SIM_H, 0);
        for (uint32_t y = 0; y < SIM_H; y++)
            for (uint32_t x = 0; x < SIM_W; x++)
                tiledPixel(d.px, mod, pitch, x, y) = x << 10 | y;
        uint32_t fb = 0;
        ASSERT_EQ(0, addTiled(fd, d, SIM_W, SIM_H, pitch, mod, &fb));
        drmModeFB2* f2 = drmModeGetFB2(fd, fb);
        ASSERT_NE(nullptr, f2);
        EXPECT_EQ(mod, f2->modifier);
        drmModeFreeFB2(f2);
        ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, fb, 0, 0, &conn, 1, &mode));
        frames(1);
        const uint32_t xs[] = {0, 1, 3, 4, 31, 32, 127, 128, 300, SIM_W - 1};
        const uint32_t ys[] = {0, 1, 7, 8, 31, 32, 200, SIM_H - 1};
        for (uint32_t y : ys)
            for (uint32_t x : xs) EXPECT_EQ(x << 10 | y, sim_pixel(x, y)) << x << "," << y;
        const uint32_t ctl = sim_reg(0x70180);
        EXPECT_EQ(mod == I915_FORMAT_MOD_X_TILED ? 1u : 4u, ctl >> 10 & 7);
        EXPECT_EQ(pitch / (mod == I915_FORMAT_MOD_X_TILED ? 512 : 128), sim_reg(0x70188));
        // Worked out for the layout: Y tiles hold 8 rows (the bandwidth
        // workaround) at every level, more past level 0; X tiles 15 us more.
        const uint32_t per_line = SIM_W * 4 / 512;
        for (int l = 0; l < 8; l++) {
            const uint32_t wm = sim_reg(0x70240 + l * 4);
            EXPECT_NE(0u, wm & 0x80000000) << l;
            if (mod == I915_FORMAT_MOD_Y_TILED)
                EXPECT_GE(wm & 0x3ff, (l == 0 ? 8 : 16) * per_line + 1) << l;
        }
        EXPECT_EQ(0u, sim_reg(0x70268)) << "no transition watermark on gen9";
        // And back to linear.
        Dumb lin = screenful(0x123456);
        ASSERT_EQ(0, flip(lin));
        ASSERT_TRUE(waitFlip());
        EXPECT_EQ(0x123456u, sim_pixel(300, 200));
        EXPECT_EQ(0u, sim_reg(0x70180) >> 10 & 7);
        EXPECT_EQ(pitch / 64, sim_reg(0x70188));
        // A flip from linear to tiles.
        ASSERT_EQ(0, drmModePageFlip(fd, crtc, fb, DRM_MODE_PAGE_FLIP_EVENT, nullptr));
        ASSERT_TRUE(waitFlip());
        EXPECT_EQ(300u << 10 | 200, sim_pixel(300, 200));
        drmModeRmFB(fd, lin.fb);
    }
}

TEST_F(Intel, RefusesTilesItCannotShow) {
    start();
    uint32_t fb = 0;
    // Tiles need a stride of whole tiles and whole rows of tiles in memory.
    Dumb wide = dumb(SIM_W + 32, SIM_H, 0);  // 2688 bytes: 21 Y tiles, 5.25 X
    EXPECT_NE(0, addTiled(fd, wide, SIM_W, SIM_H, wide.pitch, I915_FORMAT_MOD_X_TILED, &fb));
    EXPECT_EQ(0, addTiled(fd, wide, SIM_W, SIM_H, wide.pitch, I915_FORMAT_MOD_Y_TILED, &fb));
    Dumb shortish = dumb(SIM_W, 470, 0);
    EXPECT_NE(0, addTiled(fd, shortish, SIM_W, 470, SIM_W * 4, I915_FORMAT_MOD_X_TILED, &fb));
    EXPECT_NE(0, addTiled(fd, shortish, SIM_W, 470, SIM_W * 4, I915_FORMAT_MOD_Y_TILED, &fb));
    EXPECT_EQ(0, addTiled(fd, shortish, SIM_W, 470, SIM_W * 4, DRM_FORMAT_MOD_LINEAR, &fb));
    Dumb d = screenful(0);
    EXPECT_NE(0, addTiled(fd, d, SIM_W, SIM_H, SIM_W * 4, I915_FORMAT_MOD_X_TILED, &fb, 4096));
    EXPECT_NE(0, addTiled(fd, d, SIM_W, SIM_H, SIM_W * 4, I915_FORMAT_MOD_Yf_TILED, &fb));
    EXPECT_NE(0, addTiled(fd, d, SIM_W, SIM_H, SIM_W * 4, I915_FORMAT_MOD_Y_TILED_CCS, &fb));
    // The cursor shows linear pictures only.
    Dumb c = dumb(128, 64, 0);  // a stride of one X tile
    uint32_t handles[4] = {c.handle}, pitches[4] = {512}, offsets[4] = {};
    uint64_t mods[4] = {I915_FORMAT_MOD_X_TILED};
    uint32_t cfb = 0;
    ASSERT_EQ(0, drmModeAddFB2WithModifiers(fd, 64, 64, DRM_FORMAT_ARGB8888, handles,
                                            pitches, offsets, mods, &cfb,
                                            DRM_MODE_FB_MODIFIERS));
    drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
    drmModePlaneRes* pr = drmModeGetPlaneResources(fd);
    ASSERT_NE(nullptr, pr);
    ASSERT_EQ(0, on(d));
    int refused = 0;
    for (uint32_t i = 0; i < pr->count_planes; i++) {
        drmModePlane* p = drmModeGetPlane(fd, pr->planes[i]);
        if (!modifiersOf(fd, p->plane_id).count(I915_FORMAT_MOD_X_TILED)) {
            EXPECT_NE(0, drmModeSetPlane(fd, p->plane_id, crtc, cfb, 0, 0, 0, 64, 64, 0, 0,
                                         64 << 16, 64 << 16));
            refused++;
        }
        drmModeFreePlane(p);
    }
    drmModeFreePlaneResources(pr);
    EXPECT_EQ(1, refused);
}

// Y tiles need 8 rows of the display buffer before memory is asked for.
TEST_F(Intel, TilesThatDoNotFitTheDisplayBuffer) {
    sim_set_reg(0x7027c, 40u << 16);  // 41 blocks, no cursor
    start();
    const uint32_t pitch = SIM_W * 4;
    Dumb d = screenful(0);
    uint32_t xfb = 0, yfb = 0;
    ASSERT_EQ(0, addTiled(fd, d, SIM_W, SIM_H, pitch, I915_FORMAT_MOD_X_TILED, &xfb));
    ASSERT_EQ(0, addTiled(fd, d, SIM_W, SIM_H, pitch, I915_FORMAT_MOD_Y_TILED, &yfb));
    EXPECT_NE(0, drmModeSetCrtc(fd, crtc, yfb, 0, 0, &conn, 1, &mode));
    EXPECT_EQ(0, drmModeSetCrtc(fd, crtc, xfb, 0, 0, &conn, 1, &mode));
    EXPECT_NE(0, drmModePageFlip(fd, crtc, yfb, 0, nullptr));
}

// The watermarks: from the firmware's memory latencies, every level.
TEST_F(Intel, WatermarksFromMemoryLatencies) {
    start();
    ASSERT_EQ(0, on(screenful(0)));
    frames(1);
    uint32_t prev = 0;
    for (int l = 0; l < 8; l++) {
        const uint32_t wm = sim_reg(0x70240 + l * 4), cur = sim_reg(0x70140 + l * 4);
        SCOPED_TRACE(l);
        EXPECT_NE(0u, wm & 0x80000000);
        EXPECT_GE(wm & 0x3ff, prev) << "deeper levels hold no less";
        prev = wm & 0x3ff;
        EXPECT_NE(0u, cur & 0x80000000) << "the cursor too, or memory never sleeps";
        // Level 0's lines are ignored on gen9; the others cover their latency.
        if (l > 0) EXPECT_GE(wm >> 14 & 0x1f, 1u);
    }
    // 640x480 at 25.2 MHz: a line is 31.7 us. Level 7 (70 us + 1) holds
    // what is read meanwhile, 13.98 blocks: 14, +1, +1 (wa 1126); 3 lines.
    EXPECT_EQ(16u, sim_reg(0x7025c) & 0x3ff);
    EXPECT_EQ(3u, sim_reg(0x7025c) >> 14 & 0x1f);
}

// Deep levels the display buffer cannot hold stay off, and so do all deeper.
TEST_F(Intel, WatermarksThatDoNotFit) {
    const uint8_t slow[8] = {2, 4, 9, 15, 25, 35, 200, 250};
    sim_set_latency(slow);
    sim_set_reg(0x7027c, 79u << 16);  // 80 blocks; the cursor takes 32 of them
    start();
    const uint32_t pitch = SIM_W * 4;
    Dumb d = screenful(0);
    uint32_t yfb = 0;
    ASSERT_EQ(0, addTiled(fd, d, SIM_W, SIM_H, pitch, I915_FORMAT_MOD_Y_TILED, &yfb));
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, yfb, 0, 0, &conn, 1, &mode));
    frames(1);
    int on = 0;
    bool off = false;
    for (int l = 0; l < 8; l++) {
        const uint32_t wm = sim_reg(0x70240 + l * 4);
        if (wm & 0x80000000) {
            EXPECT_FALSE(off) << "level " << l << " on after one off";
            EXPECT_LT(wm & 0x3ff, 48u) << l;
            on++;
        } else {
            off = true;
        }
    }
    EXPECT_GE(on, 1);
    EXPECT_LT(on, 8);
}

// A firmware that does not answer: its watermarks, patched as before.
TEST_F(Intel, NoMemoryLatencies) {
    sim_set_pcode(false);
    start();
    const uint32_t pitch = SIM_W * 4;
    Dumb d = screenful(0);
    uint32_t yfb = 0;
    ASSERT_EQ(0, addTiled(fd, d, SIM_W, SIM_H, pitch, I915_FORMAT_MOD_Y_TILED, &yfb));
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, yfb, 0, 0, &conn, 1, &mode));
    frames(1);
    EXPECT_NE(0u, sim_reg(0x70240) & 0x80000000);
    for (int l = 1; l < 8; l++) EXPECT_EQ(0u, sim_reg(0x70240 + l * 4) & 0x80000000) << l;
}

std::string psrStatus() {
    char buf[96] = "";
    xi_psr_status(xdrm_test_device(), buf, sizeof(buf));
    return buf;
}

// Panel self refresh: both ends on once the screen shows ours; anything new
// (a flip, the cursor, a dirty framebuffer) wakes it; off for the console.
TEST_F(Intel, PanelSelfRefresh) {
    sim_set_psr(1, 4 << 1);  // PSR1, 110 us to set up
    sim_ask_psr(true);
    start();
    EXPECT_NE(std::string::npos, std::string(sim_log_line()).find(", self refresh"))
        << sim_log_line();
    EXPECT_EQ(0u, sim_reg(0x6f800) & 0x80000000) << "not before it shows ours";
    Dumb a = screenful(1), b = screenful(2);
    ASSERT_EQ(0, on(a));
    frames(1);
    EXPECT_EQ(5u, sim_dpcd(0x170)) << "on, with CRC checks, the link may go off";
    const uint32_t ctl = sim_reg(0x6f800);
    EXPECT_NE(0u, ctl & 0x80000000);
    EXPECT_EQ(6u, ctl & 15) << "idle frames";
    EXPECT_NE(0u, ctl & (1u << 10)) << "CRC";
    // Only CURSURFLIVE wakes it: HPD, memory up, LPSP, max sleep, register writes masked.
    EXPECT_EQ(0x1e010000u, sim_reg(0x6f860));
    EXPECT_EQ(0u, psrStatus().find("on")) << psrStatus();
    unsigned p = sim_pokes();
    ASSERT_EQ(0, flip(b));
    ASSERT_TRUE(waitFlip());
    EXPECT_GT(sim_pokes(), p) << "a flip wakes it";
    Dumb c = dumb(64, 64, 0xff00ff00, DRM_FORMAT_ARGB8888);
    ASSERT_EQ(0, drmModeSetCursor(fd, crtc, c.handle, 64, 64));
    p = sim_pokes();
    ASSERT_EQ(0, drmModeMoveCursor(fd, crtc, 10, 10));
    EXPECT_GT(sim_pokes(), p) << "so does the cursor";
    p = sim_pokes();
    EXPECT_EQ(0, drmModeDirtyFB(fd, b.fb, nullptr, 0));
    EXPECT_GT(sim_pokes(), p) << "and drawing into what is shown";
    // The console draws into its picture with nobody to tell: PSR off.
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, 0, 0, 0, nullptr, 0, nullptr));
    EXPECT_EQ(0u, sim_reg(0x6f800) & 0x80000000);
    EXPECT_EQ(0u, sim_dpcd(0x170));
    ASSERT_EQ(0, on(a));
    EXPECT_NE(0u, sim_reg(0x6f800) & 0x80000000) << "and on again";
    // Dark: off.
    ASSERT_EQ(0, dpms(DRM_MODE_DPMS_OFF));
    EXPECT_EQ(0u, sim_reg(0x6f800) & 0x80000000);
    ASSERT_EQ(0, dpms(DRM_MODE_DPMS_ON));
    frames(2);
    EXPECT_NE(0u, sim_reg(0x6f800) & 0x80000000);
}

TEST_F(Intel, NoSelfRefreshUnlessAskedAndAble) {
    sim_set_psr(1, 0);
    start();  // not asked
    ASSERT_EQ(0, on(screenful(1)));
    EXPECT_EQ(0u, sim_reg(0x6f800));
    EXPECT_EQ(0u, sim_dpcd(0x170));
    EXPECT_NE(std::string::npos, psrStatus().find("turned off")) << psrStatus();
    xdrm_test_close(fd);
    consoleWait();
    fd = -1;
    xdrm_test_destroy_device();
    created = false;
    sim_reset();
    sim_ask_psr(true);  // asked, but the panel cannot
    start();
    EXPECT_NE(std::string::npos, std::string(sim_log_line()).find("no self refresh"));
    ASSERT_EQ(0, on(screenful(1)));
    EXPECT_EQ(0u, sim_reg(0x6f800));
    EXPECT_NE(std::string::npos, psrStatus().find("cannot")) << psrStatus();
}

std::string dcStatus() {
    char buf[128] = "";
    xi_dc_status(xdrm_test_device(), buf, sizeof(buf));
    return buf;
}

void put32(std::vector<uint8_t>& f, size_t at, uint32_t v) {
    for (int i = 0; i < 4; i++) f[at + i] = static_cast<uint8_t>(v >> (8 * i));
}

// A DMC program file as Intel lays it out (tests/xi_dmc_test.cc tries the
// faults): 4 words of program, then two writes to the DMC's registers.
std::vector<uint8_t> dmcFile() {
    const size_t prog = 128 + 256;
    std::vector<uint8_t> f(prog + 128 + 16);
    put32(f, 0, 9);
    put32(f, 4, 32);
    put32(f, 24, static_cast<uint32_t>(f.size() / 4));
    put32(f, 88, 0x10004);
    f[128] = 256 / 4;
    f[129] = 1;
    put32(f, 128 + 12, 1);
    f[128 + 16 + 2] = '*';
    f[128 + 16 + 3] = '*';
    put32(f, prog, 0x40403e3e);
    f[prog + 4] = 128;
    f[prog + 5] = 1;
    put32(f, prog + 12, 4);
    put32(f, prog + 20, 2);
    put32(f, prog + 24, 0x8f074);
    put32(f, prog + 28, 0x8f004);
    put32(f, prog + 56, 0x2fc0);
    put32(f, prog + 60, 0xb40068);
    for (uint32_t i = 0; i < 4; i++) put32(f, prog + 128 + i * 4, 0xc0de0000 + i);
    return f;
}

constexpr uint32_t kPw2Req = 1u << 31, kDdiReq = 1u << 3;

// Deep sleep: with PSR on and the program given, the DMC may take the
// display down to DC6; power well 2, which the firmware left on, goes off.
// The sim refuses DC5/DC6 with power well 2 on, without a program or PSR,
// AUX while it may sleep, and DDI A losing its power.
TEST_F(Intel, DeepSleepInSelfRefresh) {
    std::vector<uint8_t> file = dmcFile();
    sim_set_psr(1, 4 << 1);
    sim_ask_psr(true);
    sim_set_reg(0x45400, 0xa | kPw2Req);
    sim_set_dmc(file.data(), file.size(), 6);
    start();
    EXPECT_EQ(0u, sim_reg(0x80000)) << "nothing until a client shows something";
    Dumb a = screenful(1), b = screenful(2);
    ASSERT_EQ(0, on(a));
    frames(1);
    ASSERT_NE(0u, sim_reg(0x6f800) & 0x80000000) << psrStatus();
    EXPECT_EQ(2u, sim_reg(0x45504) & 3) << dcStatus();
    EXPECT_EQ("DMC program 1.4: deep sleep up to DC6", std::string(sim_log_line()));
    for (uint32_t i = 0; i < 4; i++) EXPECT_EQ(0xc0de0000 + i, sim_reg(0x80000 + i * 4)) << i;
    EXPECT_EQ(0x2fc0u, sim_reg(0x8f074));
    EXPECT_EQ(0xb40068u, sim_reg(0x8f004));
    EXPECT_EQ(3u, sim_reg(0x45520) & 3) << "cores and memory-up masked";
    EXPECT_NE(0u, sim_reg(0x46430) & (1u << 30)) << "workaround 1183";
    EXPECT_EQ(0u, sim_reg(0x45400) & kPw2Req);
    EXPECT_EQ(0u, sim_reg(0x45404) & kPw2Req);
    EXPECT_FALSE(sim_pw2_on());
    EXPECT_NE(0u, sim_reg(0x45404) & kDdiReq) << "DDI A's request is ours now";
    sim_set_reg(0x80030, 7);
    sim_set_reg(0x8002c, 3);
    EXPECT_EQ("up to DC6; DC5 7 times, DC6 3 times", dcStatus());
    // Flips leave it be: the DMC wakes the display for them.
    ASSERT_EQ(0, flip(b));
    ASSERT_TRUE(waitFlip());
    EXPECT_EQ(2u, sim_reg(0x45504) & 3);
    // The console, and the dark, end it (and PSR, and its AUX writes).
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, 0, 0, 0, nullptr, 0, nullptr));
    EXPECT_EQ(0u, sim_reg(0x45504) & 3);
    EXPECT_NE(std::string::npos, dcStatus().find("console")) << dcStatus();
    ASSERT_EQ(0, on(a));
    EXPECT_EQ(2u, sim_reg(0x45504) & 3) << dcStatus();
    ASSERT_EQ(0, dpms(DRM_MODE_DPMS_OFF));
    EXPECT_EQ(0u, sim_reg(0x45504) & 3);
    ASSERT_EQ(0, dpms(DRM_MODE_DPMS_ON));
    frames(2);
    EXPECT_EQ(2u, sim_reg(0x45504) & 3) << dcStatus();
    // Gone: everything as the firmware left it.
    xdrm_test_close(fd);
    consoleWait();
    fd = -1;
    xdrm_test_destroy_device();
    created = false;
    EXPECT_EQ(0u, sim_reg(0x45504) & 3);
    EXPECT_EQ(0xa | kPw2Req, sim_reg(0x45400));
    EXPECT_EQ(0u, sim_reg(0x45404) & kPw2Req);
    EXPECT_TRUE(sim_pw2_on()) << "power well 2 on again";
}

// The GPU awake keeps the display from deep sleep, and for 100 ms after
// (as Linux, for the GPU's interrupts' sake); the GPU calls from its own
// locks, so the display looks again on a worker of its own.
TEST_F(Intel, NoDeepSleepWhileTheGpuIsAwake) {
    std::vector<uint8_t> file = dmcFile();
    sim_set_psr(1, 0);
    sim_ask_psr(true);
    sim_set_dmc(file.data(), file.size(), 6);
    start();
    ASSERT_EQ(0, on(screenful(1)));
    ASSERT_EQ(2u, sim_reg(0x45504) & 3) << dcStatus();
    xi_dc_gpu(xdrm_test_device(), true);
    EXPECT_EQ(2u, sim_reg(0x45504) & 3) << "not from the GPU's call itself";
    EXPECT_TRUE(xdrm_test_work());
    EXPECT_EQ(0u, sim_reg(0x45504) & 3) << dcStatus();
    EXPECT_EQ("off: the GPU is busy", dcStatus().substr(0, 20)) << dcStatus();
    xi_dc_gpu(xdrm_test_device(), true);  // still: nothing new to do
    EXPECT_FALSE(xdrm_test_work());
    // Asleep: a little later, not at once.
    xi_dc_gpu(xdrm_test_device(), false);
    xdrm_test_advance(90000000);
    xdrm_test_work();
    EXPECT_EQ(0u, sim_reg(0x45504) & 3) << dcStatus();
    // Awake again meanwhile: the hold starts over when it sleeps.
    xi_dc_gpu(xdrm_test_device(), true);
    xi_dc_gpu(xdrm_test_device(), false);
    xdrm_test_advance(90000000);
    xdrm_test_work();
    EXPECT_EQ(0u, sim_reg(0x45504) & 3) << dcStatus();
    xdrm_test_advance(20000000);
    EXPECT_TRUE(xdrm_test_work());
    EXPECT_EQ(2u, sim_reg(0x45504) & 3) << dcStatus();
    // Awake within the hold, and staying so: the hold's end does nothing.
    xi_dc_gpu(xdrm_test_device(), true);
    xdrm_test_work();
    xi_dc_gpu(xdrm_test_device(), false);
    xdrm_test_advance(50000000);
    xi_dc_gpu(xdrm_test_device(), true);
    xdrm_test_advance(200000000);
    xdrm_test_work();
    EXPECT_EQ(0u, sim_reg(0x45504) & 3) << dcStatus();
    // A flip meanwhile, with the GPU awake, does not turn it on either.
    xi_dc_gpu(xdrm_test_device(), true);
    xdrm_test_work();
    ASSERT_EQ(0, on(screenful(2)));
    EXPECT_EQ(0u, sim_reg(0x45504) & 3) << dcStatus();
    xi_dc_gpu(xdrm_test_device(), false);  // and the end, held
}

// For suspend tests: the simulated power loss leaves nothing on the screen
// and the display's registers at zero; resume has to bring it all back.
TEST_F(Intel, PowerLossLeavesTheScreenDark) {
    start();
    ASSERT_EQ(0, on(screenful(3)));
    frames(1);
    ASSERT_NE(0u, sim_surface());
    sim_power_loss();
    frames(1);
    EXPECT_EQ(0u, sim_surface());
    EXPECT_EQ(0u, sim_pixel(10, 10));
    EXPECT_EQ(0u, sim_reg(0x6f400)) << "transcoder off";
    EXPECT_EQ(0u, sim_reg(0x46010)) << "no display clock";
    sim_reset();  // (no resume yet: the firmware's state back, for the driver to go)
}

// Suspend and resume (docs/suspend.md): the panel taken down as the dark does,
// the display core with it; then, after the power is lost, everything back as
// the firmware set it and the client's picture on it. The sim counts a bad write
// for anything out of order: a clock without pcode or WA 1183, power well 1
// before its fuses, timings with the transcoder on, the panel's power too soon.
struct Resume : Intel {
    void SetUp() override {
        Intel::SetUp();
        sim_set_panel_off(true);
    }
    void suspendAndResume(bool lose = true, bool ggtt = false) {
        ASSERT_EQ(0, xi_display_suspend(xdrm_test_device())) << sim_log_line();
        EXPECT_FALSE(sim_panel_has_power());
        EXPECT_FALSE(sim_core_on());
        EXPECT_EQ(0u, sim_bad_writes());
        if (lose) sim_power_loss();
        if (ggtt) sim_lose_ggtt();
        frames(30);
        ASSERT_EQ(0, xi_display_resume(xdrm_test_device())) << sim_log_line();
    }
};

TEST_F(Resume, TheClientsPictureComesBack) {
    start();
    Dumb d = screenful(0x55), e = screenful(0x66), cur = dumb(64, 64, 0xff00ff00, DRM_FORMAT_ARGB8888);
    ASSERT_EQ(0, on(d));
    ASSERT_EQ(0, drmModeSetCursor(fd, crtc, cur.handle, 64, 64));
    ASSERT_EQ(0, xi_set_brightness(xdrm_test_device(), 50));
    frames(1);
    const unsigned light = sim_light();
    const uint32_t regs[] = {0x46000, 0x6c058, 0x6c05c, 0x6f000, 0x6f008, 0x6f00c, 0x6f014,
                             0x6f040, 0x6f044, 0x6f400, 0x7f008, 0x6001c, 0xc7208, 0xc720c,
                             0x7027c, 0x70240, 0x44404};
    uint32_t before[sizeof(regs) / 4];
    for (size_t i = 0; i < sizeof(regs) / 4; i++) before[i] = sim_reg(regs[i]);
    suspendAndResume();
    EXPECT_TRUE(sim_core_on());
    EXPECT_TRUE(sim_panel_has_power());
    EXPECT_EQ(1, sim_cdclk_level()) << "450 MHz needs level 1";
    frames(1);
    EXPECT_EQ(0x55u, sim_pixel(300, 300));
    EXPECT_EQ(0x00ff00u, sim_pixel(0, 0)) << "the cursor";
    EXPECT_EQ(light, sim_light()) << "at the brightness it had";
    for (size_t i = 0; i < sizeof(regs) / 4; i++)
        EXPECT_EQ(before[i] & ~0x40000000u, sim_reg(regs[i]) & ~0x40000000u) << std::hex << regs[i];
    EXPECT_EQ(0u, sim_reg(0x46000) & (1u << 19)) << "WA 1183's override off again";
    EXPECT_STREQ("link: trained, swing 1 pre-emphasis 1 (the firmware's level 0)", sim_log_line());
    ASSERT_EQ(0, flip(e));
    ASSERT_TRUE(waitFlip());
    EXPECT_EQ(0x66u, sim_pixel(300, 300));
    // And again, the GGTT lost too: nothing left over from the first time.
    suspendAndResume(true, true);
    frames(1);
    EXPECT_EQ(0x66u, sim_pixel(300, 300));
    EXPECT_EQ(0u, sim_bad_writes());
}

// Asleep in the dark (DPMS off) when it suspended: the screen comes back the way
// the client asks next, and the console's picture when the client goes.
TEST_F(Resume, OnTheConsoleItsPictureComesBack) {
    start();
    ASSERT_EQ(0, on(screenful(0x55)));
    ASSERT_EQ(0, drmDropMaster(fd));
    consoleWait();
    EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0));
    const unsigned restores = sim_console_restores();
    suspendAndResume();
    frames(1);
    EXPECT_TRUE(sim_panel_has_power());
    EXPECT_EQ(unsigned(SIM_LIGHT_MAX), sim_light());
    EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0));
    EXPECT_EQ(restores + 1, sim_console_restores()) << "the console draws itself again";
    // The GGTT lost as well: the firmware's entries back too, across all
    // of its picture.
    suspendAndResume(true, true);
    frames(1);
    EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0));
    EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(SIM_W - 1, SIM_H - 1));
    ASSERT_EQ(0, drmSetMaster(fd));
    ASSERT_EQ(0, on(screenful(0x66)));
    frames(1);
    EXPECT_EQ(0x66u, sim_pixel(300, 300));
    EXPECT_EQ(0u, sim_bad_writes());
}

// The console in a picture of the driver's (hw.xdrm.fbcon): shown in place of
// the firmware's whenever no program has the screen.
struct Console : Resume {
    xi_console con{};
    void make() {
        start();
        ASSERT_EQ(0, xi_console_make(xdrm_test_device(), &con));
        EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0)) << "not until it is used";
        paint(0xc0c0c0);
        xi_console_use(xdrm_test_device(), true);
        frames(1);
    }
    void paint(uint32_t color) {
        for (uint32_t y = 0; y < con.height; y++)
            for (uint32_t x = 0; x < con.width; x++)
                static_cast<uint32_t*>(con.vaddr)[y * con.stride / 4 + x] = color + (x == con.width - 1);
    }
    void TearDown() override {
        if (con.vaddr) {
            xi_console_free(xdrm_test_device(), false);
            frames(1);
            if (fd < 0) {
                EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0)) << "the firmware's again";
            }
        }
        Resume::TearDown();
    }
    void expectConsole(uint32_t color) {
        EXPECT_EQ(color, sim_pixel(0, 0));
        EXPECT_EQ(color + 1, sim_pixel(SIM_W - 1, SIM_H - 1));
        EXPECT_EQ(unsigned(SIM_LIGHT_MAX), sim_light());
        EXPECT_EQ(0u, sim_bad_writes());
    }
};

TEST_F(Console, ShownAtOnceAndWhenTheProgramGoes) {
    make();
    EXPECT_EQ(SIM_W, con.width);
    EXPECT_EQ(SIM_H, con.height);
    expectConsole(0xc0c0c0);
    EXPECT_EQ(1u, sim_console_restores()) << "vt draws all of it";
    paint(0xd0d0d0);
    expectConsole(0xd0d0d0);  // (writes show without being asked)
    for (int round = 0; round < 50; round++) {
        Dumb d = screenful(0x55);
        ASSERT_EQ(0, on(d));
        frames(1);
        ASSERT_EQ(0x55u, sim_pixel(0, 0));
        if (round % 3 == 1) {
            ASSERT_EQ(0, dpms(DRM_MODE_DPMS_OFF));
        }
        ASSERT_EQ(0, drmDropMaster(fd));
        consoleWait();
        frames(1);
        expectConsole(0xd0d0d0);
        ASSERT_EQ(0, drmSetMaster(fd));
        if (round % 3 == 1) {
            ASSERT_EQ(0, dpms(DRM_MODE_DPMS_ON));
        }
        frames(1);
        ASSERT_EQ(0x55u, sim_pixel(0, 0));
        ASSERT_EQ(0, drmModeRmFB(fd, d.fb));
        ASSERT_EQ(0, drmModeDestroyDumbBuffer(fd, d.handle));
    }
    xdrm_test_close(fd);
    consoleWait();
    fd = -1;
    frames(1);
    expectConsole(0xd0d0d0);
}

TEST_F(Console, AProgramKeepsTheScreen) {
    start();
    ASSERT_EQ(0, on(screenful(0x55)));
    frames(1);
    ASSERT_EQ(0, xi_console_make(xdrm_test_device(), &con));
    paint(0xc0c0c0);
    xi_console_use(xdrm_test_device(), true);
    frames(1);
    EXPECT_EQ(0x55u, sim_pixel(0, 0));
    ASSERT_EQ(0, drmDropMaster(fd));
    consoleWait();
    frames(1);
    expectConsole(0xc0c0c0);
    // And it stays when the console's picture is taken away.
    ASSERT_EQ(0, drmSetMaster(fd));
    frames(1);
    xi_console_free(xdrm_test_device(), false);
    con = {};
    frames(1);
    EXPECT_EQ(0x55u, sim_pixel(0, 0));
    ASSERT_EQ(0, drmDropMaster(fd));
    consoleWait();
    frames(1);
    EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0));
}

// Its memory is the system's again: the display must have no way to it.
TEST_F(Console, NothingLeftPointingAtItsMemory) {
    auto mapped = [] {
        unsigned n = 0;
        for (uint32_t at = 0x2c0c0000; at < 0x2c0c0000 + 0x03000000; at += 4096)
            n += sim_pte(at) & 1;
        return n;
    };
    make();
    EXPECT_EQ((con.stride * con.height + 4095) / 4096, mapped());
    xi_console_free(xdrm_test_device(), false);
    con = {};
    frames(1);
    EXPECT_EQ(0u, mapped());
    EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0));
    suspendAndResume();
    EXPECT_EQ(0u, mapped()) << "nor after a resume";
}

// The desktop's start and end: it keeps what GETCRTC says and sets that again
// before it goes. The console's picture is no framebuffer: none is said, and
// putting that back is no error.
TEST_F(Console, WhatADesktopFoundCanBePutBack) {
    make();
    auto putBack = [&](drmModeCrtc* was) {
        return drmModeSetCrtc(fd, crtc, was->buffer_id, was->x, was->y, was->mode_valid ? &conn : nullptr,
                              was->mode_valid ? 1 : 0, was->mode_valid ? &was->mode : nullptr);
    };
    for (int round = 0; round < 3; round++) {
        drmModeCrtc* was = drmModeGetCrtc(fd, crtc);
        ASSERT_NE(nullptr, was);
        EXPECT_EQ(0u, was->buffer_id) << round;
        Dumb d = screenful(0x55);
        ASSERT_EQ(0, on(d));
        frames(1);
        ASSERT_EQ(0x55u, sim_pixel(0, 0));
        EXPECT_EQ(0, putBack(was)) << round << ": " << strerror(errno) << ", mode " << was->mode_valid;
        frames(1);
        expectConsole(0xc0c0c0);
        drmModeFreeCrtc(was);
        ASSERT_EQ(0, drmModeRmFB(fd, d.fb));
        // Another way round: the picture goes first, as when a desktop crashes.
        if (round == 1) {
            Dumb e = screenful(0x66);
            ASSERT_EQ(0, on(e));
            ASSERT_EQ(0, drmModeRmFB(fd, e.fb));
            frames(1);
            expectConsole(0xc0c0c0);
        }
    }
}

// The firmware's half-size picture was scaled up: ours is the panel's size, and
// the scaling is as it was once the console's picture is gone.
TEST_F(Console, FullSizeWhereTheFirmwaresWasScaled) {
    sim_reset_scaled();
    sim_set_panel_off(true);
    const uint32_t regs[] = {0x6001c, 0x68180, 0x68170, 0x68174,
                             0x70180, 0x70188, 0x7018c, 0x70190, 0x7019c, 0x701a4};
    uint32_t before[10];
    for (int i = 0; i < 10; i++) before[i] = sim_reg(regs[i]);
    make();
    expectConsole(0xc0c0c0);
    EXPECT_EQ(0u, sim_reg(0x68180)) << "no scaling";
    static_cast<uint32_t*>(con.vaddr)[101 * con.stride / 4 + 201] = 0xabcdef;
    EXPECT_EQ(0xabcdefu, sim_pixel(201, 101)) << "each pixel in its place";
    EXPECT_NE(0xabcdefu, sim_pixel(202, 101));
    xi_console_use(xdrm_test_device(), false);
    frames(1);
    EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(639, 479));
    for (int i = 0; i < 10; i++) EXPECT_EQ(before[i], sim_reg(regs[i])) << i;
}

TEST_F(Console, NoSelfRefreshOnIt) {
    sim_set_psr(1, 0);
    sim_ask_psr(true);
    make();
    char s[128];
    xi_psr_status(xdrm_test_device(), s, sizeof(s));
    EXPECT_EQ(0, strncmp(s, "off", 3)) << s;
    ASSERT_EQ(0, on(screenful(0x55)));
    frames(1);
    xi_psr_status(xdrm_test_device(), s, sizeof(s));
    EXPECT_EQ(0, strncmp(s, "on", 2)) << s;
    ASSERT_EQ(0, drmDropMaster(fd));
    consoleWait();
    xi_psr_status(xdrm_test_device(), s, sizeof(s));
    EXPECT_EQ(0, strncmp(s, "off", 3)) << s;
    frames(1);
    expectConsole(0xc0c0c0);
}

// A crash with the desktop on the screen, tiled, with a cursor, in self refresh
// and deep sleep: the message must show, with no lock and without waiting.
TEST_F(Console, ACrashShowsIt) {
    std::vector<uint8_t> file = dmcFile();
    sim_set_psr(1, 4 << 1);
    sim_ask_psr(true);
    sim_set_reg(0x45400, 0xa | kPw2Req);
    sim_set_dmc(file.data(), file.size(), 6);
    make();
    ASSERT_EQ(0, on(screenful(0x55)));
    Dumb cur = dumb(64, 64, 0xff00ff00, DRM_FORMAT_ARGB8888);
    ASSERT_EQ(0, drmModeSetCursor(fd, crtc, cur.handle, 64, 64));
    frames(1);
    ASSERT_EQ(2u, sim_reg(0x45504) & 3) << dcStatus();
    ASSERT_NE(0u, sim_reg(0x6f800) & 0x80000000);
    ASSERT_EQ(0x00ff00u, sim_pixel(0, 0));
    const unsigned pokes = sim_pokes();
    EXPECT_EQ(0u, sim_crash()) << "it waited";
    frames(1);
    expectConsole(0xc0c0c0);
    EXPECT_EQ(0u, sim_reg(0x45504) & 3) << "deep sleep off";
    EXPECT_EQ(0u, sim_reg(0x6f800) & 0x80000000) << "self refresh off";
    EXPECT_GT(sim_pokes(), pokes) << "and the panel told of the new picture";
    paint(0xd0d0d0);  // the message, a line at a time
    expectConsole(0xd0d0d0);
}

TEST_F(Console, ACrashInTheDarkOrOnTheConsoleChangesNothing) {
    make();
    unsigned before = sim_writes();
    EXPECT_EQ(0u, sim_crash());
    EXPECT_EQ(before, sim_writes()) << "it is there already";
    ASSERT_EQ(0, on(screenful(0x55)));
    ASSERT_EQ(0, dpms(DRM_MODE_DPMS_OFF));
    before = sim_writes();
    EXPECT_EQ(0u, sim_crash());
    EXPECT_EQ(before, sim_writes()) << "the panel has no power";
    ASSERT_EQ(0, dpms(DRM_MODE_DPMS_ON));
    xi_console_use(xdrm_test_device(), false);
    frames(1);
    before = sim_writes();
    EXPECT_EQ(0u, sim_crash());
    EXPECT_EQ(before, sim_writes()) << "switched off: as without it";
    EXPECT_EQ(0x55u, sim_pixel(0, 0));
}

TEST_F(Console, ComesBackAfterSleep) {
    make();
    suspendAndResume();
    frames(1);
    expectConsole(0xc0c0c0);
    suspendAndResume(true, true);  // the GGTT lost too
    frames(1);
    expectConsole(0xc0c0c0);
    // From the desktop: that first, the console when it goes.
    ASSERT_EQ(0, on(screenful(0x55)));
    suspendAndResume(true, true);
    frames(1);
    EXPECT_EQ(0x55u, sim_pixel(300, 300));
    ASSERT_EQ(0, drmDropMaster(fd));
    consoleWait();
    frames(1);
    expectConsole(0xc0c0c0);
}

// Panel self refresh and deep sleep come back too: the DMC is given its
// program again (it lost it) and the panel PSR (so did it).
TEST_F(Resume, SelfRefreshAndDeepSleepComeBack) {
    std::vector<uint8_t> file = dmcFile();
    sim_set_psr(1, 0);
    sim_ask_psr(true);
    sim_set_dmc(file.data(), file.size(), 6);
    start();
    ASSERT_EQ(0, on(screenful(1)));
    ASSERT_NE(0u, sim_reg(0x45504) & 3) << dcStatus();
    const uint32_t first = sim_reg(0x80000);
    suspendAndResume();
    EXPECT_NE(0u, sim_reg(0x6f800) & 0x80000000) << "PSR";
    EXPECT_EQ(1u, sim_dpcd(0x170) & 1) << "the panel's PSR";
    EXPECT_EQ(first, sim_reg(0x80000)) << "the DMC's program";
    EXPECT_NE(0u, sim_reg(0x45504) & 3) << dcStatus();
    EXPECT_EQ(0u, sim_bad_writes());
}

// A link or light the driver may not switch: suspend is refused, as before,
// and nothing is touched.
TEST_F(Intel, SuspendRefusedWithoutThePanelsSwitches) {
    start();
    ASSERT_EQ(0, on(screenful(3)));
    frames(1);
    const unsigned before = sim_writes();
    EXPECT_EQ(EOPNOTSUPP, xi_display_suspend(xdrm_test_device()));
    EXPECT_NE(nullptr, strstr(sim_log_line(), "suspend: the link")) << sim_log_line();
    EXPECT_EQ(before, sim_writes());
    EXPECT_EQ(3u, sim_pixel(300, 300));
}

// pcode never ready: resume says so, and starts no clock.
TEST_F(Resume, WithoutPcodeItSaysWhy) {
    start();
    ASSERT_EQ(0, on(screenful(3)));
    ASSERT_EQ(0, xi_display_suspend(xdrm_test_device()));
    sim_power_loss();
    sim_set_pcode(false);
    EXPECT_EQ(EIO, xi_display_resume(xdrm_test_device()));
    EXPECT_NE(nullptr, strstr(sim_log_line(), "display clock")) << sim_log_line();
    EXPECT_EQ(0u, sim_reg(0x46010));
    // Once it answers, resume again brings it all back.
    sim_set_pcode(true);
    ASSERT_EQ(0, xi_display_resume(xdrm_test_device())) << sim_log_line();
    frames(1);
    EXPECT_EQ(3u, sim_pixel(300, 300));
}

TEST_F(Intel, DeepSleepOnlyToDc5IfSoAsked) {
    std::vector<uint8_t> file = dmcFile();
    sim_set_psr(1, 0);
    sim_ask_psr(true);
    sim_set_dmc(file.data(), file.size(), 5);
    start();
    ASSERT_EQ(0, on(screenful(1)));
    EXPECT_EQ(1u, sim_reg(0x45504) & 3) << dcStatus();
    EXPECT_EQ(0u, dcStatus().find("up to DC5")) << dcStatus();
}

TEST_F(Intel, NoDeepSleepWithoutWhatItNeeds) {
    std::vector<uint8_t> file = dmcFile();
    auto again = [&] {
        xdrm_test_close(fd);
        consoleWait();
        fd = -1;
        xdrm_test_destroy_device();
        created = false;
        sim_reset();
        sim_set_psr(1, 0);
        sim_ask_psr(true);
        sim_set_reg(0x45400, 0xa | kPw2Req);
    };
    auto expectNone = [&](const char* why) {
        EXPECT_EQ(0u, sim_reg(0x45504) & 3);
        EXPECT_NE(std::string::npos, dcStatus().find(why)) << dcStatus();
        EXPECT_NE(0u, sim_reg(0x45400) & kPw2Req) << "power well 2 left alone";
    };
    sim_set_psr(1, 0);
    sim_ask_psr(true);
    sim_set_reg(0x45400, 0xa | kPw2Req);
    start();  // not asked
    ASSERT_EQ(0, on(screenful(1)));
    expectNone("not asked for");
    EXPECT_EQ(0u, sim_reg(0x80000));

    again();
    sim_set_dmc(nullptr, 0, 6);  // asked, but no program installed
    start();
    ASSERT_EQ(0, on(screenful(1)));
    expectNone("no DMC program");

    again();
    file[128 + 256] ^= 1;  // a spoilt signature
    sim_set_dmc(file.data(), file.size(), 6);
    start();
    ASSERT_EQ(0, on(screenful(1)));
    expectNone("no program signature");
    EXPECT_EQ("DMC program: no program signature", std::string(sim_log_line()));
    EXPECT_EQ(0u, sim_reg(0x80000));
    file[128 + 256] ^= 1;

    again();
    sim_ask_psr(false);  // no PSR: the display is never idle
    sim_set_dmc(file.data(), file.size(), 6);
    start();
    ASSERT_EQ(0, on(screenful(1)));
    expectNone("no panel self refresh");
    EXPECT_EQ(0u, sim_reg(0x80000)) << "no program given either";

    again();
    sim_set_reg(0x45408, kPw2Req);  // someone else keeps power well 2 on
    sim_set_dmc(file.data(), file.size(), 6);
    start();
    ASSERT_EQ(0, on(screenful(1)));
    EXPECT_EQ(0u, sim_reg(0x45504) & 3);
    EXPECT_NE(std::string::npos, dcStatus().find("power well 2")) << dcStatus();
}

// Workaround 1136: not with watermark levels off.
TEST_F(Intel, NoSelfRefreshWithWatermarksOff) {
    sim_set_psr(1, 0);
    sim_ask_psr(true);
    sim_set_reg(0x7027c, 79u << 16);  // too small for deep levels of Y tiles
    start();
    Dumb d = screenful(0);
    ASSERT_EQ(0, on(d));
    EXPECT_NE(0u, sim_reg(0x6f800) & 0x80000000) << "linear fits: on";
    uint32_t yfb = 0;
    ASSERT_EQ(0, addTiled(fd, d, SIM_W, SIM_H, SIM_W * 4, I915_FORMAT_MOD_Y_TILED, &yfb));
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, yfb, 0, 0, &conn, 1, &mode));
    EXPECT_EQ(0u, sim_reg(0x6f800) & 0x80000000) << psrStatus();
    EXPECT_NE(std::string::npos, psrStatus().find("watermark")) << psrStatus();
}

TEST_F(Intel, CountsUnderruns) {
    start();
    sim_underrun();  // before it shows anything: not its business
    ASSERT_EQ(0, on(screenful(0)));
    EXPECT_EQ(0u, xi_underruns(xdrm_test_device()));
    EXPECT_EQ(0u, sim_reg(0x44404) & 0x80000000) << "unmasked, to stay in IIR";
    sim_underrun();
    EXPECT_EQ(1u, xi_underruns(xdrm_test_device()));
    EXPECT_EQ(1u, xi_underruns(xdrm_test_device())) << "seen once";
    sim_underrun();
    frames(1);
    ASSERT_EQ(0, on(screenful(1)));  // a commit looks too
    sim_underrun();
    EXPECT_EQ(3u, xi_underruns(xdrm_test_device()));
    xdrm_test_close(fd);
    consoleWait();
    fd = -1;
    xdrm_test_destroy_device();
    created = false;
    EXPECT_EQ(0xffffffffu, sim_reg(0x44404)) << "as the firmware left it";
}

TEST_F(Intel, LeavesUnderrunsAloneIfTheyWouldInterrupt) {
    sim_set_reg(0x4440c, 0x80000000);
    start();
    ASSERT_EQ(0, on(screenful(0)));
    EXPECT_EQ(0xffffffffu, sim_reg(0x44404));
    sim_underrun();
    EXPECT_EQ(0u, xi_underruns(xdrm_test_device()));
}

// ── Monitors ──

// The laptop's: a panel, two HDMI sockets, one for both.
xi_vbt laptop() {
    xi_vbt v{};
    v.version = 212;
    v.nports = 4;
    v.port[0].ddi = 'A', v.port[0].panel = true;
    v.port[1].ddi = 'B', v.port[1].hdmi = true, v.port[1].ddc_pin = 5;
    v.port[2].ddi = 'C', v.port[2].hdmi = true, v.port[2].ddc_pin = 4;
    v.port[3].ddi = 'D', v.port[3].hdmi = v.port[3].dp = true, v.port[3].ddc_pin = 6;
    return v;
}

void sum(uint8_t* block) {
    uint8_t s = 0;
    for (int i = 0; i < 127; i++) s = uint8_t(s + block[i]);
    block[127] = uint8_t(-s);
}

// A monitor of 1920x1080 at 60 Hz, with a second block.
std::vector<uint8_t> monitor(const char* name = "TV") {
    std::vector<uint8_t> e(256);
    const uint8_t head[] = {0, 255, 255, 255, 255, 255, 255, 0, 0x04, 0x72};  // ACR
    memcpy(e.data(), head, sizeof(head));
    const uint8_t full_hd[18] = {0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c, 0x45, 0, 0x0f, 0x28, 0x21, 0, 0, 0x1e};
    memcpy(&e[54], full_hd, 18);
    e[75] = 0xfc;
    snprintf(reinterpret_cast<char*>(&e[77]), 13, "%s\n", name);
    e[126] = 1;
    e[128] = 2;
    sum(&e[0]);
    sum(&e[128]);
    return e;
}

std::string ports() {
    char b[512];
    xi_ports_status(xdrm_test_device(), b, sizeof(b));
    return b;
}

struct Monitors : Intel {
    xi_vbt vbt = laptop();
    std::vector<uint8_t> tv = monitor();
    void SetUp() override {
        Intel::SetUp();
        sim_set_ports(&vbt);
    }
};

TEST_F(Intel, WithoutATableThereAreNoSockets) {
    start();
    EXPECT_EQ("none known", ports());
}

TEST_F(Monitors, SaysWhatIsPluggedInAtTheStart) {
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    start();
    EXPECT_STREQ("DDI B: ACR TV, 1920x1080 at 60 Hz, 148500 kHz", sim_log_line());
    EXPECT_EQ("DDI B: ACR TV, 1920x1080 at 60 Hz, 148500 kHz\nDDI C: nothing\nDDI D: nothing", ports());
    EXPECT_EQ(2u, sim_i2c_reads()) << "asked once: two blocks";
}

TEST_F(Monitors, SeesItComeAndGo) {
    start();
    EXPECT_EQ("DDI B: nothing\nDDI C: nothing\nDDI D: nothing", ports());
    sim_plug('C', tv.data(), tv.size(), SIM_MON_OK);
    EXPECT_NE(std::string::npos, ports().find("DDI C: ACR TV, 1920x1080"));
    sim_plug('C', nullptr, 0, SIM_MON_OK);
    EXPECT_NE(std::string::npos, ports().find("DDI C: ACR TV")) << "gone on one look only: still there";
    EXPECT_NE(std::string::npos, ports().find("DDI C: nothing"));
    EXPECT_EQ(0u, sim_reg(0xc4030) & 0x03030303) << "seen, and said so";
}

TEST_F(Monitors, AnotherOneBetweenTwoLooksIsNoticed) {
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    start();
    const auto desk = monitor("Desk");
    sim_plug('B', nullptr, 0, SIM_MON_OK);
    sim_plug('B', desk.data(), desk.size(), SIM_MON_OK);
    EXPECT_NE(std::string::npos, ports().find("DDI B: ACR Desk"));
}

TEST_F(Monitors, OneThatRefusesOnceIsAskedAgain) {
    sim_plug('B', tv.data(), tv.size(), SIM_MON_REFUSES_ONCE);
    start();
    EXPECT_NE(std::string::npos, ports().find("DDI B: ACR TV"));
}

TEST_F(Monitors, OneThatDoesNotAnswerIsNotAskedForEver) {
    for (const int how : {SIM_MON_DEAF, SIM_MON_HANGS}) {
        sim_reset();
        sim_set_ports(&vbt);
        sim_plug('B', tv.data(), tv.size(), how);
        const char* why = nullptr;
        ASSERT_EQ(0, sim_create(&why));
        for (int i = 0; i < 5; i++) EXPECT_NE(std::string::npos, ports().find("DDI B: something that does not say what it is"));
        const unsigned asked = sim_i2c_reads();
        (void)ports();
        EXPECT_EQ(asked, sim_i2c_reads());
        xdrm_test_destroy_device();
    }
}

TEST_F(Monitors, ASpoiledDescriptionIsNotBelieved) {
    tv[60] ^= 1;
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    start();
    EXPECT_NE(std::string::npos, ports().find("DDI B: something that does not say what it is"));
}

TEST_F(Monitors, AreWatchedAgainAfterSleep) {
    sim_set_panel_off(true);
    start();
    ASSERT_EQ(0, on(screenful(1)));
    ASSERT_EQ(0, xi_display_suspend(xdrm_test_device()));
    sim_power_loss();
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    frames(30);  // (the panel's rest without power)
    ASSERT_EQ(0, xi_display_resume(xdrm_test_device()));
    EXPECT_NE(std::string::npos, ports().find("DDI B: ACR TV"));
}

// The south display is not to be asked in deep sleep: it ends for that, and goes on after.
TEST_F(Monitors, LookingEndsDeepSleepForAMoment) {
    std::vector<uint8_t> file = dmcFile();
    sim_set_psr(1, 4 << 1);
    sim_ask_psr(true);
    sim_set_reg(0x45400, 0xa | kPw2Req);
    sim_set_dmc(file.data(), file.size(), 6);
    start();
    ASSERT_EQ(0, on(screenful(1)));
    frames(1);
    ASSERT_EQ(2u, sim_reg(0x45504) & 3) << dcStatus();
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    EXPECT_NE(std::string::npos, ports().find("DDI B: ACR TV"));
    EXPECT_EQ(2u, sim_reg(0x45504) & 3) << dcStatus();
}

// ── A monitor next to the panel ──

struct Second : Monitors {
    uint32_t crtc2 = 0, hdmi = 0;
    drmModeModeInfo full{};
    void SetUp() override {
        Monitors::SetUp();
        sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    }
    void begin() {
        start();
        look();
    }
    // What a program finds: the first HDMI connector's state.
    int look(int which = 0) {
        drmModeRes* r = drmModeGetResources(fd);
        EXPECT_EQ(2, r->count_crtcs);
        EXPECT_EQ(4, r->count_connectors);
        crtc2 = r->crtcs[1];
        hdmi = r->connectors[1 + which];
        drmModeFreeResources(r);
        drmModeConnector* c = drmModeGetConnector(fd, hdmi);
        EXPECT_EQ(uint32_t(DRM_MODE_CONNECTOR_HDMIA), c->connector_type);
        const int state = c->connection == DRM_MODE_CONNECTED ? c->count_modes : -1;
        if (c->count_modes > 0) full = c->modes[0];
        drmModeFreeConnector(c);
        return state;
    }
    int light(const Dumb& d) {
        return drmModeSetCrtc(fd, crtc2, d.fb, 0, 0, &hdmi, 1, &full);
    }
    int dark() { return drmModeSetCrtc(fd, crtc2, 0, 0, 0, nullptr, 0, nullptr); }
};

TEST_F(Intel, WithoutSocketsThereIsOneScreen) {
    start();
    drmModeRes* r = drmModeGetResources(fd);
    EXPECT_EQ(1, r->count_crtcs);
    EXPECT_EQ(1, r->count_connectors);
    drmModeFreeResources(r);
}

TEST_F(Second, IsOfferedWithItsModes) {
    start();
    EXPECT_EQ(1, look());
    EXPECT_STREQ("1920x1080", full.name);
    EXPECT_EQ(148500u, full.clock);
    EXPECT_EQ(60u, full.vrefresh);
    EXPECT_EQ(uint32_t(DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC), full.flags);
    EXPECT_TRUE(full.type & DRM_MODE_TYPE_PREFERRED);
    EXPECT_EQ(-1, look(1)) << "nothing in the next socket";
    sim_plug('B', nullptr, 0, SIM_MON_OK);
    EXPECT_EQ(1, look()) << "gone on one look only";
    EXPECT_EQ(-1, look()) << "pulled out";
}

// The laptop started with the monitor plugged in, and the firmware lit both: the panel is ours
// as ever, the monitor goes dark as ours first shows, and it lights as any monitor does.
TEST_F(Second, LitByTheFirmwareToo) {
    begin();
    ASSERT_EQ(0, on(screenful(0x111111)));
    Dumb d = dumb(1920, 1080, 0x222222);
    ASSERT_EQ(0, light(d)) << strerror(errno);
    frames(2);
    ASSERT_TRUE(sim_two_lit());
    // What the firmware would have left: the monitor's power, clock, port and pipe as they are
    // now, kept over our going away (which darkens it).
    static const std::pair<uint32_t, uint32_t> kept[] = {
        {0x45400, 0x45410}, {0x46014, 0x46018}, {0x46140, 0x46150}, {0x6c040, 0x6c064}, {0x64000, 0x64400},
        {0x61000, 0x62000}, {0x71000, 0x72000}};
    std::vector<std::pair<uint32_t, uint32_t>> was;
    for (auto [from, to] : kept)
        for (uint32_t r = from; r < to; r += 4) was.push_back({r, sim_reg(r)});
    xdrm_test_close(fd);
    consoleWait();
    fd = -1;
    xdrm_test_destroy_device();
    created = false;
    for (auto [r, v] : was) sim_set_reg(r, v);
    // The firmware asks for power in its own register, not the driver's.
    sim_set_reg(0x45400, sim_reg(0x45400) | sim_reg(0x45404));
    sim_set_reg(0x45404, 0);
    ASSERT_TRUE(sim_two_lit()) << "(not a start with two lit)";
    // Over DisplayPort, it isn't taken: refused as before.
    const uint32_t port = sim_reg(0x61400);
    sim_set_reg(0x61400, (port & ~(7u << 24)) | 2u << 24);
    const char* dp = nullptr;
    EXPECT_NE(0, sim_create(&dp));
    EXPECT_STREQ("more than one screen is on", dp ? dp : "");
    sim_set_reg(0x61400, port);
    const char* why = nullptr;
    ASSERT_EQ(0, sim_create(&why)) << (why ? why : "");
    created = true;
    EXPECT_TRUE(sim_two_lit()) << "nothing changes until a client asks";
    fd = xdrm_test_open();
    ASSERT_GE(fd, 0);
    drmModeRes* r = drmModeGetResources(fd);
    crtc = r->crtcs[0];
    conn = r->connectors[0];
    drmModeFreeResources(r);
    look();
    ASSERT_EQ(0, on(screenful(0x333333)));
    frames(2);
    EXPECT_FALSE(sim_two_lit());
    EXPECT_EQ(0x333333u, sim_pixel(0, 0));
    EXPECT_STREQ("the firmware's picture on DDI B: dark, for the desktop to light", sim_log_line());
    Dumb e = dumb(1920, 1080, 0x444444);
    ASSERT_EQ(0, light(e)) << strerror(errno);
    frames(2);
    EXPECT_TRUE(sim_two_lit());
    EXPECT_EQ(0x444444u, sim_two_pixel(0, 0));
    EXPECT_EQ(0u, sim_bad_writes());
}

TEST_F(Second, ShowsItsOwnPictureNextToThePanels) {
    begin();
    ASSERT_EQ(0, on(screenful(0x111111)));
    Dumb d = dumb(1920, 1080, 0x222222);
    d.px[1079 * d.pitch / 4 + 1919] = 0x333333;
    ASSERT_EQ(0, light(d)) << strerror(errno);
    frames(2);
    EXPECT_EQ(1u, sim_two_port()) << sim_log_line();
    EXPECT_EQ(148500u, sim_two_khz());
    EXPECT_EQ(0x222222u, sim_two_pixel(0, 0));
    EXPECT_EQ(0x333333u, sim_two_pixel(1919, 1079));
    EXPECT_EQ(0x111111u, sim_pixel(0, 0));
    EXPECT_STREQ("monitor on DDI B: 1920x1080 at 60 Hz", sim_log_line());
    // Off: the panel has the whole display buffer again.
    const uint32_t half = sim_reg(0x7027c);
    ASSERT_EQ(0, dark());
    frames(2);
    EXPECT_FALSE(sim_two_lit());
    EXPECT_FALSE(sim_pw2_on());
    EXPECT_EQ(859u << 16, sim_reg(0x7027c));
    EXPECT_LT(half >> 16, 859u);
    EXPECT_EQ(0x111111u, sim_pixel(0, 0));
}

TEST_F(Second, EitherFirstAndEachAlone) {
    begin();
    Dumb d = dumb(1920, 1080, 2), p = screenful(1);
    ASSERT_EQ(0, light(d));
    frames(2);
    EXPECT_EQ(2u, sim_two_pixel(5, 5));
    ASSERT_EQ(0, on(p));
    frames(2);
    EXPECT_EQ(2u, sim_two_pixel(5, 5));
    EXPECT_EQ(1u, sim_pixel(5, 5));
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, 0, 0, 0, nullptr, 0, nullptr));
    frames(2);
    EXPECT_EQ(2u, sim_two_pixel(5, 5));
    ASSERT_EQ(0, on(p));
    frames(2);
    EXPECT_EQ(1u, sim_pixel(5, 5));
    EXPECT_EQ(1u, sim_two_times()) << "it stayed lit all the time";
}

TEST_F(Second, FlipsAtItsOwnPace) {
    begin();
    ASSERT_EQ(0, on(screenful(9)));
    Dumb b[4];
    for (uint32_t i = 0; i < 4; i++) b[i] = dumb(1920, 1080, i + 1);
    ASSERT_EQ(0, light(b[0]));
    frames(2);
    for (uint32_t i = 1; i < 60; i++) {
        xdrm_test_advance((i * 1234567) % kFrame);
        ASSERT_EQ(0, drmModePageFlip(fd, crtc2, b[i % 4].fb, DRM_MODE_PAGE_FLIP_EVENT, nullptr)) << strerror(errno);
        ASSERT_TRUE(waitFlip()) << i;
        ASSERT_EQ(i % 4 + 1, sim_two_pixel(100, 100)) << i;
    }
    EXPECT_EQ(9u, sim_pixel(1, 1));
}

TEST_F(Second, HasItsOwnPointer) {
    begin();
    ASSERT_EQ(0, on(screenful(9)));
    ASSERT_EQ(0, light(dumb(1920, 1080, 5)));
    Dumb c = dumb(64, 64, 0xff00ff00, DRM_FORMAT_ARGB8888);
    ASSERT_EQ(0, drmModeSetCursor(fd, crtc2, c.handle, 64, 64));
    ASSERT_EQ(0, drmModeMoveCursor(fd, crtc2, 1000, 900));
    frames(2);
    EXPECT_EQ(0x00ff00u, sim_two_pixel(1000, 900));
    EXPECT_EQ(5u, sim_two_pixel(999, 900));
    EXPECT_EQ(9u, sim_pixel(100, 100));
    ASSERT_EQ(0, drmModeSetCursor(fd, crtc2, 0, 0, 0));
    ASSERT_EQ(0, drmModeSetCursor(fd, crtc, c.handle, 64, 64));
    frames(2);
    EXPECT_EQ(5u, sim_two_pixel(1000, 900));
    EXPECT_EQ(0x00ff00u, sim_pixel(1, 1));
}

TEST_F(Second, InAnotherSocketAndAnotherMode) {
    sim_plug('B', nullptr, 0, SIM_MON_OK);
    // A second mode, 1280x720 at 60 Hz, by its number.
    tv[130] = 6, tv[129] = 3, tv[132] = 0x41, tv[133] = 4;
    sum(&tv[128]);
    sim_plug('C', tv.data(), tv.size(), SIM_MON_OK);
    start();
    ASSERT_EQ(2, look(1));
    ASSERT_EQ(0, light(dumb(1920, 1080, 1)));
    frames(2);
    EXPECT_EQ(2u, sim_two_port());
    drmModeConnector* c = drmModeGetConnector(fd, hdmi);
    full = c->modes[1];
    drmModeFreeConnector(c);
    EXPECT_STREQ("1280x720", full.name);
    ASSERT_EQ(0, light(dumb(1280, 720, 7)));
    frames(2);
    EXPECT_EQ(74250u, sim_two_khz());
    EXPECT_EQ(7u, sim_two_pixel(1279, 719));
    EXPECT_EQ(2u, sim_two_times());
}

TEST_F(Second, ATelevisionGetsItsColours) {
    // HDMI, and nothing said about ranges: 16 to 235 for its own modes.
    const uint8_t hdmiBlock[] = {0x65, 0x03, 0x0c, 0, 0x10, 0};
    tv[129] = 3, tv[130] = 10;
    memcpy(&tv[132], hdmiBlock, 6);
    sum(&tv[128]);
    begin();
    ASSERT_EQ(0, light(dumb(1920, 1080, 1)));
    frames(2);
    EXPECT_TRUE(sim_two_squeezed());
}

TEST_F(Second, ADviMonitorGetsAllColours) {
    begin();
    ASSERT_EQ(0, light(dumb(1920, 1080, 1)));
    frames(2);
    EXPECT_TRUE(sim_two_lit());
    EXPECT_FALSE(sim_two_squeezed());
}

TEST_F(Second, RefusesWhatItCannotShow) {
    begin();
    Dumb d = dumb(1920, 1080, 1);
    const drmModeModeInfo good = full;
    full.clock = 594000;
    EXPECT_NE(0, light(d));
    full = good, full.flags |= DRM_MODE_FLAG_INTERLACE;
    EXPECT_NE(0, light(d));
    full = good, full.htotal = full.hdisplay;
    EXPECT_NE(0, light(d));
    full = good;
    EXPECT_NE(0, light(dumb(1280, 720, 1)));
    // The panel's connector is not for this pipe, nor the other way round.
    EXPECT_NE(0, drmModeSetCrtc(fd, crtc2, d.fb, 0, 0, &conn, 1, &full));
    EXPECT_NE(0, drmModeSetCrtc(fd, crtc, d.fb, 0, 0, &hdmi, 1, &full));
    EXPECT_EQ(0u, sim_two_times());
    // One picture on two monitors at once.
    sim_plug('C', tv.data(), tv.size(), SIM_MON_OK);
    look(1);
    uint32_t both[2] = {hdmi, 0};
    look();
    both[1] = hdmi;
    EXPECT_NE(0, drmModeSetCrtc(fd, crtc2, d.fb, 0, 0, both, 2, &full));
    EXPECT_EQ(0, light(d));
}

TEST_F(Second, OneThatCannotBeLitLeavesThePanelAsItWas) {
    begin();
    ASSERT_EQ(0, on(screenful(3)));
    frames(1);
    const uint32_t buf = sim_reg(0x7027c);
    sim_two_dead_pll(true);
    Dumb d = dumb(1920, 1080, 1);
    ASSERT_EQ(0, light(d));
    frames(2);
    EXPECT_FALSE(sim_two_lit());
    EXPECT_STREQ("monitor on DDI B: not lit, 1920x1080 at 60 Hz: its clock doesn't lock", sim_log_line());
    EXPECT_EQ(buf, sim_reg(0x7027c));
    EXPECT_FALSE(sim_pw2_on());
    EXPECT_EQ(3u, sim_pixel(0, 0));
    // Asked for again, it gets another try.
    sim_two_dead_pll(false);
    ASSERT_EQ(0, dark());
    ASSERT_EQ(0, light(d));
    frames(2);
    EXPECT_EQ(1u, sim_two_pixel(0, 0));
}

TEST_F(Second, GoesDarkWithTheProgramAndComesBackWithIt) {
    begin();
    ASSERT_EQ(0, on(screenful(1)));
    ASSERT_EQ(0, light(dumb(1920, 1080, 2)));
    frames(2);
    ASSERT_EQ(0, drmDropMaster(fd));  // a VT switch
    consoleWait();
    frames(2);
    EXPECT_FALSE(sim_two_lit());
    EXPECT_FALSE(sim_pw2_on());
    EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0));
    ASSERT_EQ(0, drmSetMaster(fd));
    frames(2);
    EXPECT_EQ(2u, sim_two_pixel(0, 0));
    EXPECT_EQ(1u, sim_pixel(0, 0));
    xdrm_test_close(fd);
    consoleWait();
    fd = -1;
    frames(2);
    EXPECT_FALSE(sim_two_lit());
    EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0));
}

TEST_F(Second, StaysLitWhileThePanelIsDark) {
    sim_set_panel_off(true);
    begin();
    ASSERT_EQ(0, on(screenful(1)));
    ASSERT_EQ(0, light(dumb(1920, 1080, 2)));
    frames(2);
    ASSERT_EQ(0, dpms(DRM_MODE_DPMS_OFF));
    frames(30);
    EXPECT_EQ(0u, sim_light());
    EXPECT_EQ(2u, sim_two_pixel(0, 0));
    // Off and on again in the panel's dark.
    ASSERT_EQ(0, dark());
    frames(2);
    ASSERT_EQ(0, light(dumb(1920, 1080, 4)));
    frames(2);
    EXPECT_EQ(4u, sim_two_pixel(0, 0));
    ASSERT_EQ(0, dpms(DRM_MODE_DPMS_ON));
    frames(30);
    EXPECT_GT(sim_light(), 0u);
    EXPECT_EQ(1u, sim_pixel(0, 0));
    EXPECT_EQ(4u, sim_two_pixel(0, 0));
}

TEST_F(Second, ComesBackAfterSleep) {
    sim_set_panel_off(true);
    begin();
    ASSERT_EQ(0, on(screenful(1)));
    ASSERT_EQ(0, light(dumb(1920, 1080, 2)));
    frames(2);
    ASSERT_EQ(0, xi_display_suspend(xdrm_test_device()));
    EXPECT_FALSE(sim_two_lit());
    sim_power_loss();
    frames(30);
    ASSERT_EQ(0, xi_display_resume(xdrm_test_device()));
    frames(2);
    EXPECT_EQ(1u, sim_pixel(0, 0));
    EXPECT_EQ(2u, sim_two_pixel(0, 0)) << sim_log_line();
}

TEST_F(Second, AnotherMonitorAfterSleep) {
    sim_set_panel_off(true);
    begin();
    ASSERT_EQ(0, on(screenful(1)));
    ASSERT_EQ(0, xi_display_suspend(xdrm_test_device()));
    sim_power_loss();
    const auto desk = monitor("Desk");
    sim_plug('B', nullptr, 0, SIM_MON_OK);
    sim_plug('C', desk.data(), desk.size(), SIM_MON_OK);
    frames(30);
    ASSERT_EQ(0, xi_display_resume(xdrm_test_device()));
    EXPECT_EQ(-1, look());
    EXPECT_EQ(1, look(1));
    ASSERT_EQ(0, light(dumb(1920, 1080, 2)));
    frames(2);
    EXPECT_EQ(2u, sim_two_port());
}

TEST_F(Second, ProgramsAreToldWhenOneComesOrGoes) {
    sim_plug('B', nullptr, 0, SIM_MON_OK);
    begin();
    ASSERT_EQ(0, on(screenful(1)));
    const unsigned told = xdrm_test_hotplugs();
    const auto wait = [&] {
        xdrm_test_advance(2100000000);
        xdrm_test_work();
        return xdrm_test_hotplugs() - told;
    };
    EXPECT_EQ(0u, wait());
    EXPECT_EQ(0u, wait());
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    EXPECT_EQ(1u, wait());
    EXPECT_EQ(1u, wait()) << "once";
    EXPECT_EQ(1, look());
    ASSERT_EQ(0, light(dumb(1920, 1080, 2)));
    frames(2);
    EXPECT_EQ(2u, sim_two_pixel(0, 0));
    sim_plug('B', nullptr, 0, SIM_MON_OK);
    EXPECT_EQ(1u, wait()) << "gone on one look only";
    EXPECT_EQ(2u, wait());
    EXPECT_EQ(-1, look());
    ASSERT_EQ(0, dark());
    // Somebody else saw it first (the sysctl): the programs are told all the same.
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    char line[256];
    xi_ports_status(xdrm_test_device(), line, sizeof(line));
    EXPECT_EQ(3u, wait());
    // Nobody asks the hardware on the text console or asleep.
    ASSERT_EQ(0, drmDropMaster(fd));
    consoleWait();
    wait();
    sim_plug('B', nullptr, 0, SIM_MON_OK);
    EXPECT_EQ(3u, wait());
    ASSERT_EQ(0, drmSetMaster(fd));
    wait();                               // (gone on two looks)
    EXPECT_EQ(4u, wait());
}

// A monitor switched off when the screen goes dark often lets go of the line, and
// wakes only when it's sent a picture: kept, it's lit again when the screen is,
// and wakes.
TEST_F(Second, AMonitorAsleepIsLitAgainThoughItLetGo) {
    begin();
    ASSERT_EQ(0, on(screenful(1)));
    ASSERT_EQ(0, light(dumb(1920, 1080, 2)));
    frames(2);
    const unsigned told = xdrm_test_hotplugs();
    const auto wait = [&] {
        xdrm_test_advance(2100000000);
        xdrm_test_work();
        return xdrm_test_hotplugs() - told;
    };
    ASSERT_EQ(0, dpmsOf(hdmi, DRM_MODE_DPMS_OFF));
    frames(2);
    EXPECT_FALSE(sim_two_lit());
    sim_plug('B', nullptr, 0, SIM_MON_OK);     // asleep, it lets go
    for (int i = 0; i < 4; i++) EXPECT_EQ(0u, wait()) << "kept while switched off";
    EXPECT_EQ(1, look());
    ASSERT_EQ(0, dpmsOf(hdmi, DRM_MODE_DPMS_ON));
    frames(2);
    EXPECT_TRUE(sim_two_lit()) << "lit again, so it wakes";
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);   // awake: there again
    EXPECT_EQ(0u, wait());
    EXPECT_EQ(0u, wait());
    EXPECT_TRUE(sim_two_lit());
    EXPECT_EQ(2u, sim_two_pixel(0, 0));
    // Pulled out while asleep: noticed once it's lit and still not there.
    ASSERT_EQ(0, dpmsOf(hdmi, DRM_MODE_DPMS_OFF));
    sim_plug('B', nullptr, 0, SIM_MON_OK);
    EXPECT_EQ(0u, wait());
    EXPECT_EQ(0u, wait());
    ASSERT_EQ(0, dpmsOf(hdmi, DRM_MODE_DPMS_ON));
    wait();
    EXPECT_EQ(1u, wait());
    EXPECT_EQ(-1, look());
}

// A TV switching on lets go of the line for a moment, and is back on the next look
// (with the same description, perhaps after saying it went): nobody's told, and
// its picture isn't stopped and started again for it.
TEST_F(Second, ATvLettingGoForAMomentIsKeptOn) {
    begin();
    ASSERT_EQ(0, on(screenful(1)));
    ASSERT_EQ(0, light(dumb(1920, 1080, 2)));
    frames(2);
    const unsigned told = xdrm_test_hotplugs(), lit = sim_two_times();
    const auto wait = [&] {
        xdrm_test_advance(2100000000);
        xdrm_test_work();
        return xdrm_test_hotplugs() - told;
    };
    sim_plug('B', nullptr, 0, SIM_MON_OK);
    EXPECT_EQ(0u, wait());
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    EXPECT_EQ(0u, wait()) << "back, the same one";
    EXPECT_EQ(0u, wait());
    EXPECT_EQ(1, look());
    frames(2);
    EXPECT_TRUE(sim_two_lit());
    EXPECT_EQ(lit, sim_two_times()) << "not lit again";
    EXPECT_EQ(2u, sim_two_pixel(0, 0));
    // Another one in its place, though, is told.
    const auto desk = monitor("Desk");
    sim_plug('B', nullptr, 0, SIM_MON_OK);
    sim_plug('B', desk.data(), desk.size(), SIM_MON_OK);
    EXPECT_EQ(1u, wait());
}

TEST_F(Second, OneThatComesWhileItSleepsIsTold) {
    sim_set_panel_off(true);
    sim_plug('B', nullptr, 0, SIM_MON_OK);
    begin();
    ASSERT_EQ(0, on(screenful(1)));
    const unsigned told = xdrm_test_hotplugs();
    ASSERT_EQ(0, xi_display_suspend(xdrm_test_device()));
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    const unsigned reads = sim_i2c_reads();
    xdrm_test_advance(2100000000);
    xdrm_test_work();
    EXPECT_EQ(reads, sim_i2c_reads()) << "nothing is asked while it sleeps";
    sim_power_loss();
    frames(30);
    ASSERT_EQ(0, xi_display_resume(xdrm_test_device()));
    xdrm_test_advance(2100000000);
    xdrm_test_work();
    EXPECT_EQ(told + 1, xdrm_test_hotplugs());
}

TEST_F(Second, NoDeepSleepWhileItIsLit) {
    std::vector<uint8_t> file = dmcFile();
    sim_set_psr(1, 4 << 1);
    sim_ask_psr(true);
    sim_set_reg(0x45400, 0xa | kPw2Req);
    sim_set_dmc(file.data(), file.size(), 6);
    begin();
    Dumb a = screenful(1), b = screenful(2);
    ASSERT_EQ(0, on(a));
    frames(1);
    ASSERT_EQ(2u, sim_reg(0x45504) & 3) << dcStatus();
    ASSERT_EQ(0, light(dumb(1920, 1080, 3)));
    frames(2);
    EXPECT_EQ(0u, sim_reg(0x45504) & 3);
    EXPECT_NE(std::string::npos, dcStatus().find("a monitor is lit")) << dcStatus();
    ASSERT_EQ(0, flip(b));
    ASSERT_TRUE(waitFlip());
    EXPECT_EQ(3u, sim_two_pixel(0, 0));
    ASSERT_EQ(0, dark());
    ASSERT_EQ(0, flip(a));
    ASSERT_TRUE(waitFlip());
    EXPECT_EQ(2u, sim_reg(0x45504) & 3) << dcStatus();
}

// The laptop's firmware leaves half of the display buffer over.
TEST_F(Second, TakesTheHalfNobodyUses) {
    sim_reset_scaled();
    sim_set_ports(&vbt);
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    begin();
    ASSERT_EQ(0, on(screenful(1)));
    frames(1);
    const uint32_t buf = sim_reg(0x7027c);
    ASSERT_EQ(0, light(dumb(1920, 1080, 2)));
    frames(2);
    EXPECT_EQ(2u, sim_two_pixel(0, 0));
    EXPECT_EQ(buf, sim_reg(0x7027c));
    EXPECT_EQ(446u, sim_reg(0x7127c) & 0x1fff);
    EXPECT_EQ(891u, sim_reg(0x7117c) >> 16);
}

// A 4K television, at 60 Hz first: too fast for this socket.
std::vector<uint8_t> uhdTv() {
    std::vector<uint8_t> e = monitor("4K TV");
    const uint8_t uhd60[18] = {0x08, 0xe8, 0x00, 0x30, 0xf2, 0x70, 0x5a, 0x80, 0xb0, 0x58, 0x8a, 0, 0x40, 0x84, 0x63, 0, 0, 0x1e};
    memcpy(&e[54], uhd60, 18);
    // Also by number: 4K at 30 Hz, 1080p at 60 and 120, 2560x1440 is none of them.
    const uint8_t cta[] = {2, 3, 9, 0, 0x44, 95, 16, 63, 4};
    memcpy(&e[128], cta, sizeof(cta));
    sum(&e[0]);
    sum(&e[128]);
    return e;
}

TEST_F(Second, ATelevisionTooFastForItGetsASharpModeFirst) {
    std::vector<uint8_t> uhd = uhdTv();
    sim_plug('B', uhd.data(), uhd.size(), SIM_MON_OK);
    begin();
    const int n = look();
    ASSERT_GE(n, 3);
    EXPECT_STREQ("1920x1080", full.name) << "whole pixels on its screen";
    EXPECT_EQ(60u, full.vrefresh);
    EXPECT_EQ(148500u, full.clock);
    EXPECT_TRUE(full.type & DRM_MODE_TYPE_PREFERRED);
    drmModeConnector* c = drmModeGetConnector(fd, hdmi);
    bool uhd30 = false, preferred = false;
    for (int i = 0; i < c->count_modes; i++) {
        uhd30 |= c->modes[i].hdisplay == 3840 && c->modes[i].vrefresh == 30;
        EXPECT_FALSE(c->modes[i].clock > 300000) << c->modes[i].name << " can't be sent";
        if (i > 0) preferred |= (c->modes[i].type & DRM_MODE_TYPE_PREFERRED) != 0;
    }
    drmModeFreeConnector(c);
    EXPECT_TRUE(uhd30) << "its own size, slower, still to be chosen";
    EXPECT_FALSE(preferred) << "one preferred";
    ASSERT_EQ(0, light(dumb(1920, 1080, 4)));
    frames(2);
    EXPECT_EQ(4u, sim_two_pixel(1919, 1079));
}

TEST_F(Second, OneThatFitsKeepsItsOwnModeFirst) {
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    begin();
    EXPECT_EQ(1, look());
    EXPECT_STREQ("1920x1080", full.name);
}

TEST_F(Second, ItsUnderrunsCountToo) {
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    begin();
    ASSERT_EQ(0, on(screenful(1)));
    ASSERT_EQ(0, light(dumb(1920, 1080, 2)));
    frames(2);
    EXPECT_EQ(0u, xi_underruns(xdrm_test_device()));
    sim_two_underrun();
    EXPECT_EQ(1u, xi_underruns(xdrm_test_device()));
    EXPECT_EQ(1u, xi_underruns(xdrm_test_device())) << "seen once";
}

// The screens off when idle, and on again: the monitor too (it stayed dark).
TEST_F(Second, ItWakesWithTheLaptopsScreen) {
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    begin();
    ASSERT_EQ(0, on(screenful(1)));
    Dumb two = dumb(1920, 1080, 3);
    ASSERT_EQ(0, light(two));
    frames(2);
    ASSERT_TRUE(sim_two_lit());
    const unsigned times = sim_two_times();
    // As the desktop does it: each connector, the laptop's first.
    ASSERT_EQ(0, dpmsOf(conn, DRM_MODE_DPMS_OFF));
    ASSERT_EQ(0, dpmsOf(hdmi, DRM_MODE_DPMS_OFF));
    frames(2);
    EXPECT_FALSE(sim_two_lit()) << "dark with the other";
    ASSERT_EQ(0, dpmsOf(conn, DRM_MODE_DPMS_ON));
    ASSERT_EQ(0, dpmsOf(hdmi, DRM_MODE_DPMS_ON));
    frames(2);
    EXPECT_TRUE(sim_two_lit()) << "it woke: " << sim_log_line();
    EXPECT_EQ(times + 1, sim_two_times());
    EXPECT_EQ(3u, sim_two_pixel(1919, 1079)) << "with its picture";
    // And it goes on: the next picture is shown.
    Dumb next = dumb(1920, 1080, 4);
    ASSERT_EQ(0, drmModePageFlip(fd, crtc2, next.fb, DRM_MODE_PAGE_FLIP_EVENT, nullptr));
    frames(2);
    EXPECT_EQ(4u, sim_two_pixel(1919, 1079));
}

// No self refresh on the laptop's screen while a monitor is lit (its panel went
// noisy); again once the monitor's gone.
TEST_F(Second, NoSelfRefreshBesideAMonitor) {
    sim_set_psr(1, 4 << 1);
    sim_ask_psr(true);
    sim_plug('B', nullptr, 0, SIM_MON_OK);
    begin();
    ASSERT_EQ(0, on(screenful(1)));
    frames(2);
    ASSERT_EQ(0u, psrStatus().find("on")) << psrStatus();
    sim_plug('B', tv.data(), tv.size(), SIM_MON_OK);
    ASSERT_EQ(1, look());
    ASSERT_EQ(0, light(dumb(1920, 1080, 2)));
    ASSERT_EQ(0, on(screenful(3)));            // (the panel shown again)
    frames(2);
    EXPECT_NE(std::string::npos, psrStatus().find("a monitor is lit")) << psrStatus();
    EXPECT_EQ(0u, sim_reg(0x6f800) & 0x80000000) << "off in the chip";
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc2, 0, 0, 0, nullptr, 0, nullptr));
    ASSERT_EQ(0, on(screenful(4)));
    frames(2);
    EXPECT_EQ(0u, psrStatus().find("on")) << "back once it's dark: " << psrStatus();
}

TEST_F(Second, OneThatSaysNothingStillGetsAPicture) {
    sim_plug('B', tv.data(), tv.size(), SIM_MON_DEAF);
    begin();
    EXPECT_EQ(1, look());
    EXPECT_STREQ("640x480", full.name);
    ASSERT_EQ(0, light(dumb(640, 480, 6)));
    frames(2);
    EXPECT_EQ(6u, sim_two_pixel(639, 479));
}

}  // namespace
