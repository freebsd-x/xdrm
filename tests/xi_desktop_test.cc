// The compositor's display code (DrmDevice) on xdrm_intel, whose hardware is
// simulated: the same path as a FreeBSD-X desktop on this driver.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <cerrno>
#include <cstring>
#include <set>
#include <vector>

#include "xdrm_test.h"
#include "xi_gpu_sim.h"
#include "xi_sim.h"
#include "drm/i915_drm.h"
#include "xserver/drm_device.h"
#include "xserver/seat_manager.h"

namespace {
int g_fd = -1;
std::set<void*>& mapped() { static std::set<void*> s; return s; }
}

extern "C" void* mmap(void* addr, size_t len, int prot, int flags, int fd, off_t off) {
    if (fd >= 0 && fd == g_fd) {
        void* p = xdrm_test_mmap(fd, static_cast<uint64_t>(off), len);
        if (!p) { errno = EACCES; return MAP_FAILED; }
        mapped().insert(p);
        return p;
    }
    using Fn = void* (*)(void*, size_t, int, int, int, off_t);
    static Fn real = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "mmap"));
    return real(addr, len, prot, flags, fd, off);
}
extern "C" int munmap(void* p, size_t len) {
    if (g_fd >= 0 && mapped().erase(p)) return 0;
    using Fn = int (*)(void*, size_t);
    static Fn real = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "munmap"));
    return real(p, len);
}

namespace fbx::xserver {
namespace {

struct TestSeat : ISeatManager {
    std::expected<SeatDevice, std::error_code> openDevice(const std::string&) noexcept override {
        g_fd = xdrm_test_open();
        return SeatDevice{UniqueFd(g_fd), 1};
    }
    std::expected<void, std::error_code> closeDevice(int) noexcept override {
        xdrm_test_close(g_fd);
        g_fd = -1;
        return {};
    }
    int getFd() const noexcept override { return -1; }
    std::expected<void, std::error_code> dispatch(int) noexcept override { return {}; }
};

class IntelDesktop : public ::testing::Test {
protected:
    static constexpr uint32_t kStride = SIM_W * 4;
    TestSeat seat;
    std::unique_ptr<DrmDevice> drm;
    bool pending = true;

    void SetUp() override {
        if (access("/dev/dri/card0", F_OK) != 0) GTEST_SKIP() << "DrmDevice looks for /dev/dri";
        sim_reset();
        const char* why = nullptr;
        ASSERT_EQ(0, sim_create(&why));
        auto r = DrmDevice::create(seat);
        ASSERT_TRUE(r);
        drm = std::move(*r);
        ASSERT_TRUE(drm->discoverResources());
        ASSERT_EQ(1u, drm->outputs().size());
        EXPECT_EQ(uint32_t(SIM_W), drm->outputs()[0].mode.width_);
        EXPECT_FALSE(drm->canImportBuffers());  // no GPU set up
        drm->setCopyScanout(true);
        ASSERT_TRUE(drm->forceEnableDisplay());
    }
    void TearDown() override {
        drm.reset();
        xdrm_test_destroy_device();
        EXPECT_EQ(0, xdrm_test_allocations());
        EXPECT_TRUE(mapped().empty());
        EXPECT_EQ(0u, sim_bad_writes());
    }
    static std::vector<uint32_t> frame(uint32_t tag) {
        std::vector<uint32_t> f(SIM_W * SIM_H);
        for (uint32_t i = 0; i < f.size(); i++)
            f[i] = tag << 20 | i % SIM_W << 10 | i / SIM_W;
        return f;
    }
    static uint32_t want(uint32_t tag, uint32_t x, uint32_t y) {
        return (tag << 20 | x << 10 | y) & 0xffffff;
    }
    bool present(uint32_t tag) {
        auto f = frame(tag);
        return bool(drm->presentPixels(0, reinterpret_cast<uint8_t*>(f.data()), kStride, &pending));
    }
    // As the event loop: until the flip event.
    int untilFlip() {
        int ms = 0;
        while (pending && ms < 50) { xdrm_test_advance(1'000'000); drm->handleEvent(); ms++; }
        return ms;
    }
};

TEST_F(IntelDesktop, FramesReachTheScreen) {
    for (uint32_t tag = 1; tag < 30; tag++) {
        pending = true;
        ASSERT_TRUE(present(tag % 16)) << tag;
        ASSERT_LT(untilFlip(), 20) << "a frame in time";
        ASSERT_EQ(want(tag % 16, 0, 0), sim_pixel(0, 0)) << tag;
        ASSERT_EQ(want(tag % 16, SIM_W - 1, SIM_H - 1), sim_pixel(SIM_W - 1, SIM_H - 1));
    }
    EXPECT_GE(sim_surface(), 0x20000000u);
}

// With its GPU: frames drawn into the GPU's own buffers, shown as they are.
class IntelGpuDesktop : public ::testing::Test {
protected:
    TestSeat seat;
    std::unique_ptr<DrmDevice> drm;
    int render = -1;
    bool pending = false;

    void SetUp() override {
        if (access("/dev/dri/card0", F_OK) != 0) GTEST_SKIP() << "DrmDevice looks for /dev/dri";
        sim_reset();
        gpu_reset(GPU_OK);
        const char* why = nullptr;
        ASSERT_EQ(0, sim_create(&why));
        ASSERT_EQ(0, gpu_attach());
        auto r = DrmDevice::create(seat);
        ASSERT_TRUE(r);
        drm = std::move(*r);
        ASSERT_TRUE(drm->discoverResources());
        ASSERT_TRUE(drm->canImportBuffers());
        ASSERT_TRUE(drm->forceEnableDisplay());
        render = xdrm_test_open_render();
        ASSERT_GE(render, 0);
    }
    void TearDown() override {
        if (render >= 0) xdrm_test_close(render);
        drm.reset();
        xdrm_test_destroy_device();
        EXPECT_EQ(0, xdrm_test_allocations());
        EXPECT_EQ(0u, sim_bad_writes());
        EXPECT_EQ(0u, gpu_bad()) << gpu_bad_why();
    }
    // As a Vulkan driver would: a buffer of the GPU's, full of a colour, to pass on.
    int picture(uint32_t colour, size_t stride) {
        drm_i915_gem_create c = {};
        c.size = stride * SIM_H;
        EXPECT_EQ(0, drmIoctl(render, DRM_IOCTL_I915_GEM_CREATE, &c));
        drm_i915_gem_mmap_offset m = {};
        m.handle = c.handle;
        m.flags = I915_MMAP_OFFSET_WB;
        EXPECT_EQ(0, drmIoctl(render, DRM_IOCTL_I915_GEM_MMAP_OFFSET, &m));
        auto* p = static_cast<uint32_t*>(xdrm_test_mmap(render, m.offset, c.size));
        EXPECT_NE(nullptr, p);
        for (size_t i = 0; p && i < c.size / 4; i++) p[i] = colour;
        int fd = -1;
        EXPECT_EQ(0, drmPrimeHandleToFD(render, c.handle, DRM_CLOEXEC, &fd));
        EXPECT_EQ(0, drmCloseBufferHandle(render, c.handle));
        return fd;
    }
    uint32_t import(uint32_t colour) {
        const int fd = picture(colour, SIM_W * 4);
        auto fb = drm->importFdAndAddFb(fd, SIM_W, SIM_H, DRM_FORMAT_XRGB8888, SIM_W * 4);
        close(fd);
        EXPECT_TRUE(fb) << fb.error().message();
        return fb.value_or(0);
    }
    bool flip(uint32_t fb) {
        pending = true;
        if (!drm->flipOutput(0, fb, &pending)) return false;
        for (int ms = 0; pending && ms < 50; ms++) { xdrm_test_advance(1'000'000); drm->handleEvent(); }
        return !pending;
    }
};

TEST_F(IntelGpuDesktop, FramesAreShownAsTheyAre) {
    const uint32_t a = import(0x123456), b = import(0xabcdef);
    EXPECT_TRUE(drm->canShow(0, a));
    EXPECT_EQ(0u, sim_pixel(5, 5)) << "black until there is a frame";
    for (int i = 0; i < 5; i++) {
        ASSERT_TRUE(flip(a));
        EXPECT_EQ(0x123456u, sim_pixel(SIM_W - 1, SIM_H - 1));
        ASSERT_TRUE(flip(b));
        EXPECT_EQ(0xabcdefu, sim_pixel(0, 0));
    }
    // Away and back (as another VT): black, and then frames again.
    ASSERT_TRUE(drm->forceEnableDisplay());
    xdrm_test_advance(50'000'000);
    EXPECT_EQ(0u, sim_pixel(5, 5));
    ASSERT_TRUE(flip(a));
    EXPECT_EQ(0x123456u, sim_pixel(5, 5));
    EXPECT_EQ(0, drmModeRmFB(drm->fd(), b));
    EXPECT_EQ(0, drmModeRmFB(drm->fd(), a));
}

TEST_F(IntelGpuDesktop, SaysWhatItCannotShow) {
    EXPECT_FALSE(drm->canShow(0, 12345));
    EXPECT_FALSE(drm->canShow(7, import(1)));
    // Lines not a multiple of 64 bytes.
    const size_t stride = SIM_W * 4 + 16;
    const int fd = picture(2, stride);
    auto fb = drm->importFdAndAddFb(fd, SIM_W, SIM_H, DRM_FORMAT_XRGB8888, stride);
    close(fd);
    EXPECT_FALSE(fb && drm->canShow(0, *fb));
}

TEST_F(IntelDesktop, SleepAndWake) {
    ASSERT_TRUE(present(9));
    untilFlip();
    EXPECT_TRUE(drm->setDpms(false));
    xdrm_test_advance(50'000'000);
    EXPECT_EQ(0u, sim_light());
    EXPECT_TRUE(drm->setDpms(true));
    EXPECT_NE(0u, sim_light());
    xdrm_test_advance(50'000'000);
    drm->handleEvent();
    EXPECT_EQ(want(9, 7, 7), sim_pixel(7, 7));
    pending = true;
    ASSERT_TRUE(present(3));
    untilFlip();
    EXPECT_EQ(want(3, 7, 7), sim_pixel(7, 7));
}

TEST_F(IntelDesktop, Cursor) {
    ASSERT_TRUE(drm->initCursor());
    ASSERT_TRUE(present(2));
    untilFlip();
    auto differs = [&] {
        xdrm_test_advance(20'000'000);
        int n = 0;
        for (uint32_t y = 100; y < 164; ++y)
            for (uint32_t x = 100; x < 164; ++x) n += sim_pixel(x, y) != want(2, x, y);
        return n;
    };
    EXPECT_EQ(0, differs());
    drm->moveCursor(0, 110, 110);
    EXPECT_GT(differs(), 50);
    drm->moveCursor(0, 400, 400);
    EXPECT_EQ(0, differs());
    drm->moveCursor(0, 110, 110);
    drm->hideCursor(0);
    EXPECT_EQ(0, differs());
}

TEST_F(IntelDesktop, TheConsoleGetsTheScreenBack) {
    ASSERT_TRUE(present(1));  // flip still under way
    drm.reset();
    EXPECT_EQ(uint32_t(SIM_FIRMWARE), sim_pixel(0, 0));
    EXPECT_EQ(1u, sim_console_restores());
}

}  // namespace
}  // namespace fbx::xserver
