// The compositor's display code (DrmDevice) on xdrm_intel, whose hardware is
// simulated: the same path as a FreeBSD-X desktop on this driver.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <set>
#include <vector>

#include "xdrm_test.h"
#include "xi_sim.h"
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
        EXPECT_FALSE(drm->canImportBuffers());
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
