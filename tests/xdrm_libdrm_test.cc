// xdrm — the framework and xdrm_fb, driven through real libdrm.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
//
// Every call below is a libdrm call on a file descriptor whose ioctl() and
// read() the harness hands to xdrm, as the kernel glue does. The "screen" is
// a buffer in memory standing in for the firmware framebuffer.

#include <gtest/gtest.h>

#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

#include <cerrno>
#include <cstring>
#include <string>
#include <vector>

#include "../os/user/xdrm_test.h"
extern "C" {
int xdrm_brightness(struct xdrm_device*);
int xdrm_set_brightness(struct xdrm_device*, unsigned percent);
bool xdrm_has_device(void);
void xdrm_device_counted(bool registered);
}

namespace {

constexpr uint32_t W = 320, H = 200;
constexpr uint64_t kFrame = 16666666;  // 60 Hz

struct Dumb {
    uint32_t handle = 0, pitch = 0, fb = 0;
    uint64_t size = 0;
    uint32_t* px = nullptr;
};

class Xdrm : public ::testing::Test {
protected:
    std::vector<uint32_t> screen;
    int fd = -1;
    uint32_t crtc = 0, conn = 0, primary = 0, cursor = 0;
    drmModeModeInfo mode{};

    void SetUp() override { setUpScreen(32, 0xff0000, 0xff00, 0xff); }

    void setUpScreen(uint32_t bpp, uint32_t r, uint32_t g, uint32_t b) {
        screen.assign(W * H, 0xdeadbeef);
        xdrm_test_screen s{};
        s.pixels = screen.data();
        s.width = W;
        s.height = H;
        s.stride = W * bpp / 8;
        s.bpp = bpp;
        s.rmask = r;
        s.gmask = g;
        s.bmask = b;
        xdrm_test_set_privileged(false);
        ASSERT_EQ(0, xdrm_test_fb_device(&s));
        fd = xdrm_test_open();
        ASSERT_GE(fd, 0);
        ASSERT_EQ(0, drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1));
        drmModeRes* res = drmModeGetResources(fd);
        ASSERT_NE(nullptr, res);
        ASSERT_EQ(1, res->count_crtcs);
        ASSERT_EQ(1, res->count_connectors);
        crtc = res->crtcs[0];
        conn = res->connectors[0];
        drmModeFreeResources(res);
        drmModeConnector* c = drmModeGetConnector(fd, conn);
        ASSERT_NE(nullptr, c);
        ASSERT_EQ(1, c->count_modes);
        mode = c->modes[0];
        drmModeFreeConnector(c);
        drmModePlaneRes* pr = drmModeGetPlaneResources(fd);
        ASSERT_NE(nullptr, pr);
        ASSERT_EQ(2u, pr->count_planes);
        for (uint32_t i = 0; i < pr->count_planes; i++) {
            uint64_t type = planeProp(pr->planes[i], "type");
            (type == DRM_PLANE_TYPE_PRIMARY ? primary : cursor) = pr->planes[i];
        }
        drmModeFreePlaneResources(pr);
        ASSERT_NE(0u, primary);
        ASSERT_NE(0u, cursor);
    }

    void TearDown() override {
        if (fd >= 0) xdrm_test_close(fd);
        xdrm_test_destroy_device();
        EXPECT_EQ(0, xdrm_test_allocations()) << "leaked core allocations";
    }

    uint32_t propId(uint32_t obj, uint32_t type, const char* name) {
        drmModeObjectProperties* p = drmModeObjectGetProperties(fd, obj, type);
        uint32_t id = 0;
        for (uint32_t i = 0; p && i < p->count_props; i++) {
            drmModePropertyRes* pr = drmModeGetProperty(fd, p->props[i]);
            if (pr && std::strcmp(pr->name, name) == 0) id = pr->prop_id;
            drmModeFreeProperty(pr);
        }
        drmModeFreeObjectProperties(p);
        return id;
    }
    uint64_t propValue(uint32_t obj, uint32_t type, const char* name) {
        drmModeObjectProperties* p = drmModeObjectGetProperties(fd, obj, type);
        uint64_t v = ~0ull;
        for (uint32_t i = 0; p && i < p->count_props; i++) {
            drmModePropertyRes* pr = drmModeGetProperty(fd, p->props[i]);
            if (pr && std::strcmp(pr->name, name) == 0) v = p->prop_values[i];
            drmModeFreeProperty(pr);
        }
        drmModeFreeObjectProperties(p);
        return v;
    }
    uint64_t planeProp(uint32_t plane, const char* name) {
        return propValue(plane, DRM_MODE_OBJECT_PLANE, name);
    }

    Dumb dumb(int f, uint32_t w, uint32_t h, uint32_t color,
              uint32_t format = DRM_FORMAT_XRGB8888) {
        Dumb d;
        EXPECT_EQ(0, drmModeCreateDumbBuffer(f, w, h, 32, 0, &d.handle, &d.pitch, &d.size));
        uint64_t off = 0;
        EXPECT_EQ(0, drmModeMapDumbBuffer(f, d.handle, &off));
        d.px = static_cast<uint32_t*>(xdrm_test_mmap(f, off, d.size));
        EXPECT_NE(nullptr, d.px);
        for (uint32_t y = 0; d.px && y < h; y++)
            for (uint32_t x = 0; x < w; x++) d.px[y * d.pitch / 4 + x] = color;
        uint32_t handles[4] = {d.handle}, pitches[4] = {d.pitch}, offsets[4] = {};
        EXPECT_EQ(0, drmModeAddFB2(f, w, h, format, handles, pitches, offsets, &d.fb, 0));
        return d;
    }

    uint32_t at(uint32_t x, uint32_t y) const { return screen[y * W + x]; }

    void legacyOn(const Dumb& d) {
        ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, d.fb, 0, 0, &conn, 1, &mode));
    }

    // One page flip through the atomic API with an event.
    int atomicFlip(uint32_t fb, uint32_t flags, uint64_t user = 0,
                   uint32_t damage_blob = 0) {
        drmModeAtomicReq* r = drmModeAtomicAlloc();
        drmModeAtomicAddProperty(r, primary, propId(primary, DRM_MODE_OBJECT_PLANE, "FB_ID"), fb);
        if (damage_blob)
            drmModeAtomicAddProperty(r, primary,
                propId(primary, DRM_MODE_OBJECT_PLANE, "FB_DAMAGE_CLIPS"), damage_blob);
        int ret = drmModeAtomicCommit(fd, r, flags, reinterpret_cast<void*>(user));
        int err = errno;
        drmModeAtomicFree(r);
        return ret == 0 ? 0 : err;
    }

    void atomicModeset(uint32_t fb) {
        ASSERT_EQ(0, drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1));
        uint32_t blob = 0;
        ASSERT_EQ(0, drmModeCreatePropertyBlob(fd, &mode, sizeof(mode), &blob));
        drmModeAtomicReq* r = drmModeAtomicAlloc();
        auto P = [&](uint32_t o, uint32_t t, const char* n, uint64_t v) {
            uint32_t id = propId(o, t, n);
            ASSERT_NE(0u, id) << n;
            drmModeAtomicAddProperty(r, o, id, v);
        };
        P(conn, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", crtc);
        P(crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID", blob);
        P(crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", 1);
        P(primary, DRM_MODE_OBJECT_PLANE, "FB_ID", fb);
        P(primary, DRM_MODE_OBJECT_PLANE, "CRTC_ID", crtc);
        P(primary, DRM_MODE_OBJECT_PLANE, "SRC_X", 0);
        P(primary, DRM_MODE_OBJECT_PLANE, "SRC_Y", 0);
        P(primary, DRM_MODE_OBJECT_PLANE, "SRC_W", uint64_t(W) << 16);
        P(primary, DRM_MODE_OBJECT_PLANE, "SRC_H", uint64_t(H) << 16);
        P(primary, DRM_MODE_OBJECT_PLANE, "CRTC_X", 0);
        P(primary, DRM_MODE_OBJECT_PLANE, "CRTC_Y", 0);
        P(primary, DRM_MODE_OBJECT_PLANE, "CRTC_W", W);
        P(primary, DRM_MODE_OBJECT_PLANE, "CRTC_H", H);
        ASSERT_EQ(0, drmModeAtomicCommit(fd, r, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr))
            << strerror(errno);
        drmModeAtomicFree(r);
        ASSERT_EQ(0, drmModeDestroyPropertyBlob(fd, blob));
    }
};

struct Flips {
    int n = 0;
    unsigned seq = 0, crtc = 0;
    uint64_t user = 0;
    unsigned sec = 0, usec = 0;
};

Flips* g_flips = nullptr;
void onFlip(int, unsigned seq, unsigned sec, unsigned usec, unsigned crtc, void* data) {
    g_flips->n++;
    g_flips->seq = seq;
    g_flips->sec = sec;
    g_flips->usec = usec;
    g_flips->crtc = crtc;
    g_flips->user = reinterpret_cast<uint64_t>(data);
}

int handleEvents(int fd, Flips& f) {
    g_flips = &f;
    drmEventContext ctx{};
    ctx.version = 3;
    ctx.page_flip_handler2 = onFlip;
    ctx.vblank_handler = [](int, unsigned seq, unsigned sec, unsigned usec, void* data) {
        g_flips->n++;
        g_flips->seq = seq;
        g_flips->sec = sec;
        g_flips->usec = usec;
        g_flips->user = reinterpret_cast<uint64_t>(data);
    };
    return drmHandleEvent(fd, &ctx);
}

// "xdrm_intel xdrm_fb" in kld_list: xdrm_fb only where no driver took the screen.
TEST(XdrmFb, StepsAsideForAnotherDriver) {
    std::vector<uint32_t> screen(W * H);
    xdrm_test_screen s{};
    s.pixels = screen.data();
    s.width = W;
    s.height = H;
    s.stride = W * 4;
    s.bpp = 32;
    s.rmask = 0xff0000;
    s.gmask = 0xff00;
    s.bmask = 0xff;
    EXPECT_FALSE(xdrm_has_device());
    xdrm_device_counted(true);
    xdrm_device_counted(true);          // (two cards)
    EXPECT_TRUE(xdrm_has_device());
    EXPECT_EQ(EBUSY, xdrm_test_fb_device(&s));
    xdrm_device_counted(false);
    EXPECT_EQ(EBUSY, xdrm_test_fb_device(&s));
    xdrm_device_counted(false);
    EXPECT_FALSE(xdrm_has_device());
    ASSERT_EQ(0, xdrm_test_fb_device(&s));
    xdrm_test_destroy_device();
    EXPECT_EQ(0, xdrm_test_allocations());
}

}  // namespace

TEST_F(Xdrm, VersionAndCaps) {
    drmVersion* v = drmGetVersion(fd);
    ASSERT_NE(nullptr, v);
    EXPECT_STREQ("xdrm_fb", v->name);
    drmFreeVersion(v);
    uint64_t val = 0;
    EXPECT_EQ(0, drmGetCap(fd, DRM_CAP_DUMB_BUFFER, &val));
    EXPECT_EQ(1u, val);
    EXPECT_EQ(0, drmGetCap(fd, DRM_CAP_TIMESTAMP_MONOTONIC, &val));
    EXPECT_EQ(1u, val);
    EXPECT_EQ(0, drmGetCap(fd, DRM_CAP_CURSOR_WIDTH, &val));
    EXPECT_EQ(64u, val);
    EXPECT_EQ(-1, drmGetCap(fd, 0x7777, &val));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(-1, drmSetClientCap(fd, 0x7777, 1));
}

TEST_F(Xdrm, ResourcesConnectorAndPlanes) {
    drmModeConnector* c = drmModeGetConnector(fd, conn);
    ASSERT_NE(nullptr, c);
    EXPECT_EQ(DRM_MODE_CONNECTED, c->connection);
    EXPECT_EQ(W, c->modes[0].hdisplay);
    EXPECT_EQ(H, c->modes[0].vdisplay);
    EXPECT_EQ(60u, c->modes[0].vrefresh);
    EXPECT_TRUE(c->modes[0].type & DRM_MODE_TYPE_PREFERRED);
    EXPECT_GT(c->mmWidth, 0u);
    ASSERT_EQ(1, c->count_encoders);
    drmModeEncoder* e = drmModeGetEncoder(fd, c->encoders[0]);
    ASSERT_NE(nullptr, e);
    EXPECT_EQ(1u, e->possible_crtcs);
    EXPECT_EQ(0u, e->crtc_id);  // nothing on yet
    drmModeFreeEncoder(e);
    drmModeFreeConnector(c);

    drmModePlane* p = drmModeGetPlane(fd, primary);
    ASSERT_NE(nullptr, p);
    EXPECT_EQ(1u, p->possible_crtcs);
    bool xrgb = false;
    for (uint32_t i = 0; i < p->count_formats; i++)
        xrgb |= p->formats[i] == DRM_FORMAT_XRGB8888;
    EXPECT_TRUE(xrgb);
    drmModeFreePlane(p);

    // IN_FORMATS: every format with the linear modifier.
    uint64_t blob = planeProp(primary, "IN_FORMATS");
    drmModePropertyBlobRes* b = drmModeGetPropertyBlob(fd, static_cast<uint32_t>(blob));
    ASSERT_NE(nullptr, b);
    auto* h = static_cast<const drm_format_modifier_blob*>(b->data);
    EXPECT_EQ(1u, h->count_modifiers);
    auto* mods = reinterpret_cast<const drm_format_modifier*>(
        static_cast<const char*>(b->data) + h->modifiers_offset);
    EXPECT_EQ(DRM_FORMAT_MOD_LINEAR, mods[0].modifier);
    drmModeFreePropertyBlob(b);

    // Without universal planes, primary and cursor are hidden.
    int fd2 = xdrm_test_open();
    drmModePlaneRes* pr = drmModeGetPlaneResources(fd2);
    ASSERT_NE(nullptr, pr);
    EXPECT_EQ(0u, pr->count_planes);
    drmModeFreePlaneResources(pr);
    // ...and atomic properties are hidden from non-atomic clients.
    EXPECT_EQ(0u, propId(crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE"));
    xdrm_test_close(fd2);
}

TEST_F(Xdrm, LegacySetCrtcShowsTheBuffer) {
    Dumb d = dumb(fd, W, H, 0x00336699);
    legacyOn(d);
    EXPECT_EQ(0x00336699u, at(0, 0));
    EXPECT_EQ(0x00336699u, at(W - 1, H - 1));
    drmModeCrtc* c = drmModeGetCrtc(fd, crtc);
    ASSERT_NE(nullptr, c);
    EXPECT_EQ(d.fb, c->buffer_id);
    EXPECT_EQ(1, c->mode_valid);
    EXPECT_EQ(W, c->mode.hdisplay);
    drmModeFreeCrtc(c);
    drmModeConnector* cn = drmModeGetConnector(fd, conn);
    drmModeEncoder* e = drmModeGetEncoder(fd, cn->encoder_id);
    ASSERT_NE(nullptr, e);
    EXPECT_EQ(crtc, e->crtc_id);
    drmModeFreeEncoder(e);
    drmModeFreeConnector(cn);

    // A mode the screen cannot do is refused.
    drmModeModeInfo bad = mode;
    bad.hdisplay = 640;
    bad.hsync_start = bad.hsync_end = bad.htotal = 640;
    Dumb big = dumb(fd, 640, 480, 0);
    EXPECT_EQ(-EINVAL, drmModeSetCrtc(fd, crtc, big.fb, 0, 0, &conn, 1, &bad));

    // Off: blanked once, then left alone (the console may own it).
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, 0, 0, 0, nullptr, 0, nullptr));
    EXPECT_EQ(0u, at(5, 5));
    screen.assign(W * H, 0x11111111);
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, 0, 0, 0, nullptr, 0, nullptr));
    EXPECT_EQ(0x11111111u, at(5, 5));
    c = drmModeGetCrtc(fd, crtc);
    EXPECT_EQ(0, c->mode_valid);
    drmModeFreeCrtc(c);
}

TEST_F(Xdrm, AtomicModesetFlipsAndEvents) {
    Dumb a = dumb(fd, W, H, 0x00ff0000);
    Dumb b = dumb(fd, W, H, 0x0000ff00);
    atomicModeset(a.fb);
    EXPECT_EQ(0x00ff0000u, at(10, 10));
    EXPECT_EQ(1u, propValue(crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE"));

    uint64_t t0 = xdrm_test_now();
    EXPECT_EQ(0, atomicFlip(b.fb, DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK, 42));
    EXPECT_EQ(0x0000ff00u, at(10, 10));  // copied at commit
    // The flip runs until the next vblank: a second nonblocking one is busy.
    EXPECT_EQ(EBUSY, atomicFlip(a.fb, DRM_MODE_ATOMIC_NONBLOCK));
    Flips f;
    ASSERT_EQ(0, handleEvents(fd, f));  // read() sleeps to the vblank
    EXPECT_EQ(1, f.n);
    EXPECT_EQ(42u, f.user);
    EXPECT_EQ(crtc, f.crtc);
    uint64_t ts = uint64_t(f.sec) * 1000000000ull + uint64_t(f.usec) * 1000;
    EXPECT_GT(ts, t0);
    EXPECT_LE(ts, t0 + kFrame + 1000);
    // Done: the next flip goes through, one vblank later.
    unsigned first = f.seq;
    EXPECT_EQ(0, atomicFlip(a.fb, DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK, 7));
    ASSERT_EQ(0, handleEvents(fd, f));
    EXPECT_EQ(first + 1, f.seq);
    EXPECT_EQ(7u, f.user);
    EXPECT_EQ(0x00ff0000u, at(10, 10));

    // Legacy page flip too.
    ASSERT_EQ(0, drmModePageFlip(fd, crtc, b.fb, DRM_MODE_PAGE_FLIP_EVENT,
                                 reinterpret_cast<void*>(99)));
    ASSERT_EQ(0, handleEvents(fd, f));
    EXPECT_EQ(99u, f.user);
    EXPECT_EQ(0x0000ff00u, at(10, 10));

    // A blocking commit returns after its vblank: no flip is left running.
    EXPECT_EQ(0, atomicFlip(a.fb, 0));
    EXPECT_EQ(0, atomicFlip(b.fb, DRM_MODE_ATOMIC_NONBLOCK));
}

TEST_F(Xdrm, AtomicChecks) {
    Dumb a = dumb(fd, W, H, 0x00ff0000);
    atomicModeset(a.fb);
    uint32_t fb_id = propId(primary, DRM_MODE_OBJECT_PLANE, "FB_ID");
    uint32_t src_x = propId(primary, DRM_MODE_OBJECT_PLANE, "SRC_X");
    auto commit = [&](std::initializer_list<std::tuple<uint32_t, uint32_t, uint64_t>> props,
                      uint32_t flags) {
        drmModeAtomicReq* r = drmModeAtomicAlloc();
        for (auto& [o, p, v] : props) drmModeAtomicAddProperty(r, o, p, v);
        int ret = drmModeAtomicCommit(fd, r, flags, nullptr);
        int err = errno;
        drmModeAtomicFree(r);
        return ret == 0 ? 0 : err;
    };
    // Unknown object / property, property of another object.
    EXPECT_EQ(ENOENT, commit({{999, fb_id, a.fb}}, 0));
    EXPECT_EQ(ENOENT, commit({{primary, 999, 1}}, 0));
    EXPECT_EQ(EINVAL, commit({{crtc, fb_id, a.fb}}, 0));
    // Source outside the framebuffer.
    EXPECT_EQ(ENOSPC, commit({{primary, src_x, 1ull << 16}}, 0));
    // fb without CRTC.
    EXPECT_EQ(EINVAL, commit({{primary, propId(primary, DRM_MODE_OBJECT_PLANE, "CRTC_ID"), 0}}, 0));
    // Turning the CRTC off needs ALLOW_MODESET.
    EXPECT_EQ(EINVAL, commit({{crtc, propId(crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE"), 0}}, 0));
    // TEST_ONLY checks without changing anything.
    Dumb b = dumb(fd, W, H, 0x000000ff);
    EXPECT_EQ(0, commit({{primary, fb_id, b.fb}}, DRM_MODE_ATOMIC_TEST_ONLY));
    EXPECT_EQ(a.fb, planeProp(primary, "FB_ID"));
    EXPECT_EQ(0x00ff0000u, at(0, 0));
    // TEST_ONLY with an event is invalid.
    EXPECT_EQ(EINVAL, commit({{primary, fb_id, b.fb}},
                             DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_PAGE_FLIP_EVENT));
    // Immutable properties cannot be set.
    EXPECT_EQ(EINVAL, commit({{primary, propId(primary, DRM_MODE_OBJECT_PLANE, "type"), 1}}, 0));
}

TEST_F(Xdrm, DamageClipsCopyOnlyWhatChanged) {
    Dumb a = dumb(fd, W, H, 0x00101010);
    Dumb b = dumb(fd, W, H, 0x00101010);
    atomicModeset(a.fb);
    // b differs from a only inside the damage rectangle.
    for (uint32_t y = 50; y < 60; y++)
        for (uint32_t x = 100; x < 120; x++) b.px[y * b.pitch / 4 + x] = 0x00ffffff;
    // Mark the screen so we can tell what was copied.
    screen.assign(W * H, 0x12345678);
    drm_mode_rect rect{100, 50, 120, 60};
    uint32_t blob = 0;
    ASSERT_EQ(0, drmModeCreatePropertyBlob(fd, &rect, sizeof(rect), &blob));
    EXPECT_EQ(0, atomicFlip(b.fb, 0, 0, blob));
    EXPECT_EQ(0x00ffffffu, at(100, 50));
    EXPECT_EQ(0x00ffffffu, at(119, 59));
    EXPECT_EQ(0x12345678u, at(99, 50));   // outside: untouched
    EXPECT_EQ(0x12345678u, at(0, 0));
    // Without clips the whole screen is copied.
    EXPECT_EQ(0, atomicFlip(a.fb, 0));
    EXPECT_EQ(0x00101010u, at(0, 0));
    EXPECT_EQ(0x00101010u, at(100, 50));
    drmModeDestroyPropertyBlob(fd, blob);
}

TEST_F(Xdrm, DirtyFbFlushesFrontBufferRendering) {
    Dumb a = dumb(fd, W, H, 0x00000000);
    legacyOn(a);
    a.px[20 * a.pitch / 4 + 30] = 0x00abcdef;
    EXPECT_EQ(0u, at(30, 20));
    drmModeClip clip{30, 20, 31, 21};
    ASSERT_EQ(0, drmModeDirtyFB(fd, a.fb, &clip, 1));
    EXPECT_EQ(0x00abcdefu, at(30, 20));
}

TEST_F(Xdrm, SoftwareCursor) {
    Dumb bg = dumb(fd, W, H, 0x00202020);
    legacyOn(bg);
    // 64x64 cursor: opaque white top-left 8x8, half-transparent black pixel.
    uint32_t h = 0, pitch = 0;
    uint64_t size = 0, off = 0;
    ASSERT_EQ(0, drmModeCreateDumbBuffer(fd, 64, 64, 32, 0, &h, &pitch, &size));
    ASSERT_EQ(0, drmModeMapDumbBuffer(fd, h, &off));
    auto* cur = static_cast<uint32_t*>(xdrm_test_mmap(fd, off, size));
    ASSERT_NE(nullptr, cur);
    std::memset(cur, 0, size);
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++) cur[y * 64 + x] = 0xffffffff;
    cur[10 * 64 + 10] = 0x80000000;  // premultiplied 50% black
    ASSERT_EQ(0, drmModeSetCursor2(fd, crtc, h, 64, 64, 0, 0));
    ASSERT_EQ(0, drmModeMoveCursor(fd, crtc, 40, 30));
    EXPECT_EQ(0x00ffffffu, at(40, 30));
    EXPECT_EQ(0x00ffffffu, at(47, 37));
    EXPECT_EQ(0x00202020u, at(48, 38));
    EXPECT_EQ(0x00101010u, at(50, 40));  // 0x20 * (255 - 128) / 255
    // Moving restores what was under it.
    ASSERT_EQ(0, drmModeMoveCursor(fd, crtc, 200, 100));
    EXPECT_EQ(0x00202020u, at(40, 30));
    EXPECT_EQ(0x00ffffffu, at(200, 100));
    // Partly off screen is fine.
    ASSERT_EQ(0, drmModeMoveCursor(fd, crtc, W - 4, H - 4));
    EXPECT_EQ(0x00ffffffu, at(W - 1, H - 1));
    // Hide.
    ASSERT_EQ(0, drmModeSetCursor(fd, crtc, 0, 0, 0));
    EXPECT_EQ(0x00202020u, at(W - 1, H - 1));
    // Too big for the cursor plane.
    EXPECT_EQ(-EINVAL, drmModeSetCursor(fd, crtc, h, 128, 128));
}

TEST_F(Xdrm, MasterRules) {
    Dumb a = dumb(fd, W, H, 0x00ff00ff);
    int fd2 = xdrm_test_open();
    ASSERT_GE(fd2, 0);
    Dumb b = dumb(fd2, W, H, 0x00000000);
    // Only the master may modeset.
    EXPECT_EQ(-EACCES, drmModeSetCrtc(fd2, crtc, b.fb, 0, 0, &conn, 1, &mode));
    EXPECT_EQ(-1, drmSetMaster(fd2));
    EXPECT_EQ(EBUSY, errno);
    ASSERT_EQ(0, drmDropMaster(fd));
    // A client that never was master needs root to take over.
    EXPECT_EQ(-1, drmSetMaster(fd2));
    EXPECT_EQ(EACCES, errno);
    // The former master may take it back (VT switching).
    ASSERT_EQ(0, drmSetMaster(fd));
    ASSERT_EQ(0, drmDropMaster(fd));
    xdrm_test_set_privileged(true);
    ASSERT_EQ(0, drmSetMaster(fd2));
    xdrm_test_set_privileged(false);
    EXPECT_EQ(0, drmModeSetCrtc(fd2, crtc, b.fb, 0, 0, &conn, 1, &mode));
    EXPECT_EQ(-EACCES, drmModeSetCrtc(fd, crtc, a.fb, 0, 0, &conn, 1, &mode));
    // A client cannot map another client's buffer.
    uint64_t off = 0;
    ASSERT_EQ(0, drmModeMapDumbBuffer(fd, a.handle, &off));
    EXPECT_EQ(nullptr, xdrm_test_mmap(fd2, off, 4096));
    // Closing the master's file frees the role and takes its buffers off
    // the screen.
    xdrm_test_close(fd2);
    EXPECT_EQ(0, drmSetMaster(fd));
    drmModeCrtc* c = drmModeGetCrtc(fd, crtc);
    EXPECT_EQ(0, c->mode_valid);
    drmModeFreeCrtc(c);
}

TEST_F(Xdrm, RmFbTakesItOffTheScreen) {
    Dumb a = dumb(fd, W, H, 0x00445566);
    legacyOn(a);
    ASSERT_EQ(0, drmModeRmFB(fd, a.fb));
    drmModeCrtc* c = drmModeGetCrtc(fd, crtc);
    EXPECT_EQ(0, c->mode_valid);
    EXPECT_EQ(0u, c->buffer_id);
    drmModeFreeCrtc(c);
    EXPECT_EQ(-ENOENT, drmModeRmFB(fd, a.fb));  // gone
    // CLOSEFB keeps it on screen.
    Dumb b = dumb(fd, W, H, 0x00778899);
    legacyOn(b);
    drm_mode_closefb cf{b.fb, 0};
    ASSERT_EQ(0, drmIoctl(fd, DRM_IOCTL_MODE_CLOSEFB, &cf));
    c = drmModeGetCrtc(fd, crtc);
    EXPECT_EQ(1, c->mode_valid);
    EXPECT_EQ(b.fb, c->buffer_id);
    drmModeFreeCrtc(c);
}

TEST_F(Xdrm, WaitVblankAndSequence) {
    Dumb a = dumb(fd, W, H, 0);
    legacyOn(a);
    drmVBlank vb{};
    vb.request.type = DRM_VBLANK_RELATIVE;
    vb.request.sequence = 0;
    ASSERT_EQ(0, drmWaitVBlank(fd, &vb));
    unsigned now = vb.reply.sequence;
    uint64_t t0 = xdrm_test_now();
    vb.request.type = DRM_VBLANK_RELATIVE;
    vb.request.sequence = 3;
    ASSERT_EQ(0, drmWaitVBlank(fd, &vb));
    EXPECT_EQ(now + 3, vb.reply.sequence);
    EXPECT_GE(xdrm_test_now() - t0, 2 * kFrame);
    EXPECT_LE(xdrm_test_now() - t0, 3 * kFrame + 1000);
    // Event form.
    vb.request.type = drmVBlankSeqType(DRM_VBLANK_RELATIVE | DRM_VBLANK_EVENT);
    vb.request.sequence = 2;
    vb.request.signal = 1234;
    ASSERT_EQ(0, drmWaitVBlank(fd, &vb));
    Flips f;
    ASSERT_EQ(0, handleEvents(fd, f));
    EXPECT_EQ(1234u, f.user);
    EXPECT_EQ(now + 5, f.seq);
    uint64_t seq = 0, ns = 0;
    ASSERT_EQ(0, drmCrtcGetSequence(fd, crtc, &seq, &ns));
    EXPECT_EQ(now + 5, seq);
    // Off CRTC: no vblanks.
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, 0, 0, 0, nullptr, 0, nullptr));
    vb.request.type = DRM_VBLANK_RELATIVE;
    vb.request.sequence = 1;
    EXPECT_EQ(-1, drmWaitVBlank(fd, &vb));
}

TEST_F(Xdrm, EventSpaceIsBounded) {
    Dumb a = dumb(fd, W, H, 0);
    legacyOn(a);
    int ok = 0, err = 0;
    for (int i = 0; i < 1000; i++) {
        drmVBlank vb{};
        vb.request.type = drmVBlankSeqType(DRM_VBLANK_RELATIVE | DRM_VBLANK_EVENT);
        vb.request.sequence = 100;
        if (drmWaitVBlank(fd, &vb) == 0) ok++;
        else { err = errno; break; }
    }
    EXPECT_EQ(4096 / 32, ok);
    EXPECT_EQ(ENOMEM, err);
}

// A driver without a backlight: none, and nothing set.
TEST_F(Xdrm, NoBacklightWithoutTheDriversSay) {
    EXPECT_EQ(-1, xdrm_brightness(xdrm_test_device()));
    EXPECT_EQ(ENXIO, xdrm_set_brightness(xdrm_test_device(), 50));
}

TEST_F(Xdrm, DpmsTurnsTheCrtcOffAndOn) {
    Dumb a = dumb(fd, W, H, 0x00010203);
    legacyOn(a);
    ASSERT_EQ(0, drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1));
    uint32_t dpms = propId(conn, DRM_MODE_OBJECT_CONNECTOR, "DPMS");
    ASSERT_NE(0u, dpms);
    ASSERT_EQ(0, drmModeConnectorSetProperty(fd, conn, dpms, DRM_MODE_DPMS_OFF));
    EXPECT_EQ(0u, propValue(crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE"));
    EXPECT_EQ(uint64_t(DRM_MODE_DPMS_OFF), propValue(conn, DRM_MODE_OBJECT_CONNECTOR, "DPMS"));
    screen.assign(W * H, 0);
    ASSERT_EQ(0, drmModeConnectorSetProperty(fd, conn, dpms, DRM_MODE_DPMS_ON));
    EXPECT_EQ(1u, propValue(crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE"));
    EXPECT_EQ(0x00010203u, at(3, 3));  // repainted when it came back
}

// Turning the CRTC off blanks the screen and hands it back to the console
// (Linux's sysfb drivers blank too); while off, the console's drawing is
// left alone. Closing the file takes its framebuffers down with the display
// (as Linux), unless CLOSEFB kept the picture up; going away while on also
// hands the screen back.
TEST_F(Xdrm, TurningOffBlanksAndGivesTheScreenBack) {
    Dumb a = dumb(fd, W, H, 0x00102030);
    legacyOn(a);
    EXPECT_EQ(0x00102030u, at(5, 5));
    EXPECT_EQ(0u, xdrm_test_console_restores());
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, 0, 0, 0, nullptr, 0, nullptr));
    EXPECT_EQ(0u, at(0, 0));
    EXPECT_EQ(0u, at(W - 1, H - 1));
    EXPECT_EQ(1u, xdrm_test_console_restores());

    screen.assign(W * H, 0x00abcdef);  // the console draws
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, 0, 0, 0, nullptr, 0, nullptr));
    EXPECT_EQ(0x00abcdefu, at(5, 5));
    EXPECT_EQ(1u, xdrm_test_console_restores());

    legacyOn(a);
    xdrm_test_close(fd);
    EXPECT_EQ(2u, xdrm_test_console_restores());

    fd = xdrm_test_open();
    ASSERT_GE(fd, 0);
    Dumb b = dumb(fd, W, H, 0x00405060);
    legacyOn(b);
    ASSERT_EQ(0, drmModeCloseFB(fd, b.fb));
    xdrm_test_close(fd);
    fd = -1;
    EXPECT_EQ(0x00405060u, at(5, 5));  // still showing
    EXPECT_EQ(2u, xdrm_test_console_restores());
    xdrm_test_destroy_device();
    EXPECT_EQ(3u, xdrm_test_console_restores());
}

TEST_F(Xdrm, LegacyAddFbAndGetFb) {
    uint32_t h = 0, pitch = 0, id = 0;
    uint64_t size = 0;
    ASSERT_EQ(0, drmModeCreateDumbBuffer(fd, W, H, 32, 0, &h, &pitch, &size));
    ASSERT_EQ(0, drmModeAddFB(fd, W, H, 24, 32, pitch, h, &id));
    drmModeFB* fb = drmModeGetFB(fd, id);
    ASSERT_NE(nullptr, fb);
    EXPECT_EQ(W, fb->width);
    EXPECT_EQ(24u, fb->depth);
    EXPECT_NE(0u, fb->handle);  // master gets a handle
    drmModeFreeFB(fb);
    // A pitch too small for the width, or a buffer too small, is refused.
    EXPECT_EQ(-EINVAL, drmModeAddFB(fd, W, H, 24, 32, pitch / 2, h, &id));
    EXPECT_EQ(-EINVAL, drmModeAddFB(fd, W, H * 4, 24, 32, pitch, h, &id));
    EXPECT_EQ(-ENOENT, drmModeAddFB(fd, W, H, 24, 32, pitch, 12345, &id));
}

// The firmware's screen is not always XRGB8888.
class Xdrm565 : public Xdrm {
protected:
    void SetUp() override { setUpScreen(16, 0xf800, 0x07e0, 0x001f); }
};

TEST_F(Xdrm565, ConvertsToTheScreenFormat) {
    Dumb a = dumb(fd, W, H, 0x00ff8000);  // orange
    legacyOn(a);
    auto* s16 = reinterpret_cast<const uint16_t*>(screen.data());
    EXPECT_EQ(uint16_t(0xfc00), s16[0]);  // r=31 g=32 b=0
    // XBGR sources are swizzled.
    Dumb b = dumb(fd, W, H, 0x000000ff, DRM_FORMAT_XBGR8888);  // red in XBGR
    ASSERT_EQ(0, drmModeSetCrtc(fd, crtc, b.fb, 0, 0, &conn, 1, &mode));
    EXPECT_EQ(uint16_t(0xf800), s16[W + 1]);
}
