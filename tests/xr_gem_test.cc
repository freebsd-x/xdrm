// xdrm_radeon's buffers as a program has them: through real libdrm, on the
// simulated display and the card made up in xr_card_sim.h.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <radeon_drm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>
#include <fcntl.h>

#include <cerrno>
#include <cstring>
#include <memory>
#include <vector>

#include "../os/user/xdrm_test.h"
#include "xr_card_sim.h"
#include "xr_gem_sim.h"
#include "xr_mem.h"
#include "xr_sim.h"

namespace {

using namespace xr_card_sim;

constexpr uint64_t kMB = 1 << 20;

class RadeonGem : public ::testing::Test {
protected:
    Card card;
    xr_gt gt{};
    std::vector<uint8_t> pfp = std::vector<uint8_t>(XR_CP_PFP_BYTES), me = std::vector<uint8_t>(XR_CP_ME_BYTES);
    std::vector<void*> cpu;
    std::vector<uint64_t> real, low;
    int fd = -1;

    void SetUp() override {
        for (unsigned k = 0; k < XR_GT_PAGES; ++k) {
            cpu.push_back(std::aligned_alloc(4096, 4096));
            real.push_back(reinterpret_cast<uint64_t>(cpu.back())); low.push_back(0x1000ull * (k + 1));
            card.sys[low[k]] = {};
        }
        card.pointers = true; card.tile_blocks = true;
        card.lowToReal = [this](uint64_t page) { for (size_t i = 0; i < low.size(); ++i) if (low[i] == page) return real[i]; return page; };
        gt.hw.arg = &card; gt.hw.rd = rd; gt.hw.wr = wr; gt.hw.delay_us = delay; gt.hw.now_ns = now; gt.hw.log = say;
        gt.hw.vram = card.mem.data(); gt.hw.vram_size = kVram; gt.hw.scratch = kScratch; gt.hw.scratch_size = XR_GT_VRAM;
        gt.fw = {pfp.data(), me.data(), pfp.size(), me.size()};
        gt.pages = {XR_GT_PAGES, cpu.data(), low.data()};
        ASSERT_EQ(xr_gt_start(&gt), 0);
        xdrm_test_set_privileged(false);
        xsim_reset(0);
        const char* why = nullptr;
        ASSERT_EQ(xsim_create(&why), 0) << (why ? why : "");
        ASSERT_EQ(gsim_attach(&gt, kScratch + XR_GT_VRAM, kScratch + XR_GT_VRAM + 8 * kMB), 0);
        fd = xdrm_test_open();
        ASSERT_GE(fd, 0);
    }
    void TearDown() override {
        if (fd >= 0) xdrm_test_close(fd);
        xdrm_test_destroy_device();
        EXPECT_EQ(xdrm_test_allocations(), 0);
        EXPECT_EQ(card.unknown, 0u); EXPECT_EQ(card.faults, 0u); EXPECT_EQ(card.wild, 0u); EXPECT_EQ(card.stale_table, 0u);
        for (void* p : cpu) std::free(p);
    }
    uint32_t create(uint64_t size, uint32_t domain = RADEON_GEM_DOMAIN_VRAM, uint64_t align = 4096) {
        drm_radeon_gem_create c{};
        c.size = size; c.alignment = align; c.initial_domain = domain;
        return drmCommandWriteRead(fd, DRM_RADEON_GEM_CREATE, &c, sizeof(c)) == 0 ? c.handle : 0;
    }
    uint32_t* map(int f, uint32_t handle, uint64_t size) {
        drm_radeon_gem_mmap m{};
        m.handle = handle; m.size = size;
        if (drmCommandWriteRead(f, DRM_RADEON_GEM_MMAP, &m, sizeof(m)) != 0) return nullptr;
        return static_cast<uint32_t*>(xdrm_test_mmap(f, m.addr_ptr, size));
    }
    int busy(uint32_t handle, uint32_t* domain = nullptr) {
        drm_radeon_gem_busy b{};
        b.handle = handle;
        const int e = drmCommandWriteRead(fd, DRM_RADEON_GEM_BUSY, &b, sizeof(b));
        if (domain) *domain = b.domain;
        return e;
    }
    int waitIdle(uint32_t handle) { drm_radeon_gem_wait_idle w{}; w.handle = handle; return drmCommandWrite(fd, DRM_RADEON_GEM_WAIT_IDLE, &w, sizeof(w)); }
    void close(uint32_t handle) { drm_gem_close c{}; c.handle = handle; EXPECT_EQ(drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &c), 0); }
    uint32_t* onCard(uint64_t at) { return reinterpret_cast<uint32_t*>(&card.mem[at]); }
};

TEST_F(RadeonGem, SaysWhatMesaAsksFor) {
    drmVersionPtr v = drmGetVersion(fd);
    ASSERT_NE(v, nullptr);
    EXPECT_STREQ(v->name, "radeon"); EXPECT_EQ(v->version_major, 2); EXPECT_GE(v->version_minor, 50);
    drmFreeVersion(v);
    drm_radeon_gem_info i{};
    ASSERT_EQ(drmCommandWriteRead(fd, DRM_RADEON_GEM_INFO, &i, sizeof(i)), 0);
    EXPECT_EQ(i.vram_size, 8 * kMB); EXPECT_EQ(i.gart_size, XR_GT_RANGE - XR_GT_PAGES * 4096ull);
    drm_radeon_gem_userptr u{};
    EXPECT_EQ(drmCommandWriteRead(fd, DRM_RADEON_GEM_USERPTR, &u, sizeof(u)), -ENODEV);   // not EACCES: there is none
}

TEST_F(RadeonGem, OneThatIsMappedComesHomeForGood) {
    const uint32_t h = create(kMB, RADEON_GEM_DOMAIN_VRAM, 65536), id = gsim_newest();
    ASSERT_NE(h, 0u);
    uint64_t at = 0;
    uint32_t domain = 0;
    ASSERT_EQ(gsim_place(id, true, &at, 0), 0);
    EXPECT_EQ(at % 65536, 0u); ASSERT_LT(at, kVram);
    EXPECT_EQ(busy(h, &domain), 0); EXPECT_EQ(domain, uint32_t(RADEON_GEM_DOMAIN_VRAM));
    for (unsigned i = 0; i < kMB / 4; ++i) onCard(at)[i] = i ^ 0x5a5a;      // the card draws
    uint32_t* p = map(fd, h, kMB);
    ASSERT_NE(p, nullptr);
    for (unsigned i = 0; i < kMB / 4; ++i) ASSERT_EQ(p[i], i ^ 0x5a5a);
    ASSERT_EQ(gsim_place(id, true, &at, 0), 0);
    EXPECT_GE(at, kVram) << "nothing moves under a mapping";
    EXPECT_EQ(busy(h, &domain), 0); EXPECT_EQ(domain, uint32_t(RADEON_GEM_DOMAIN_GTT));
    EXPECT_EQ(gsim_mem()->vram.used, 0u);
    close(h);
    EXPECT_EQ(gsim_mem()->table.used, 0u) << "the card doesn't know its pages any more";
}

TEST_F(RadeonGem, OnePassedOnOrShownComesHomeToo) {
    const uint32_t h = create(2 * kMB), id = gsim_newest();
    uint64_t at = 0;
    ASSERT_EQ(gsim_place(id, true, &at, 0), 0);
    onCard(at)[7] = 77;
    int buf = -1;
    ASSERT_EQ(drmPrimeHandleToFD(fd, h, DRM_CLOEXEC | DRM_RDWR, &buf), 0);
    ASSERT_EQ(gsim_place(id, true, &at, 0), 0);
    EXPECT_GE(at, kVram) << "home before anyone maps it";
    const int other = xdrm_test_open_render();
    ASSERT_GE(other, 0);
    uint32_t theirs = 0;
    ASSERT_EQ(drmPrimeFDToHandle(other, buf, &theirs), 0);
    uint32_t* p = map(other, theirs, 2 * kMB);
    ASSERT_NE(p, nullptr); EXPECT_EQ(p[7], 77u);
    xdrm_test_close(buf); xdrm_test_close(other);

    const uint32_t s = create(640 * 480 * 4), sid = gsim_newest();
    ASSERT_EQ(gsim_place(sid, true, &at, 0), 0);
    onCard(at)[3] = 33;
    uint32_t fb = 0, handles[4] = {s}, pitches[4] = {640 * 4}, offsets[4] = {};
    ASSERT_EQ(drmModeAddFB2(fd, 640, 480, DRM_FORMAT_XRGB8888, handles, pitches, offsets, &fb, 0), 0);
    ASSERT_EQ(gsim_place(sid, true, &at, 0), 0);
    EXPECT_GE(at, kVram); EXPECT_EQ(map(fd, s, 640 * 480 * 4)[3], 33u);
}

TEST_F(RadeonGem, BusyUntilTheCardIsDone) {
    const uint32_t h = create(4096), id = gsim_newest();
    uint64_t at = 0;
    ASSERT_EQ(gsim_place(id, true, &at, 0), 0);
    card.dead = true;                               // it does nothing now
    ASSERT_EQ(xr_gt_room(&gt, 64), 0);
    ASSERT_EQ(gsim_place(id, true, &at, xr_gt_fence(&gt)), 0);
    EXPECT_EQ(busy(h), -EBUSY);
    EXPECT_EQ(waitIdle(h), 0);                      // reset, after a while
    EXPECT_EQ(gt.resets, 1u); EXPECT_EQ(busy(h), 0);
    drm_radeon_gem_set_domain d{};
    d.handle = h; d.read_domains = RADEON_GEM_DOMAIN_CPU;
    EXPECT_EQ(drmCommandWriteRead(fd, DRM_RADEON_GEM_SET_DOMAIN, &d, sizeof(d)), 0);
}

TEST_F(RadeonGem, NotesOfItsLayoutAndWish) {
    const uint32_t h = create(4096, RADEON_GEM_DOMAIN_GTT);
    drm_radeon_gem_set_tiling s{};
    s.handle = h; s.pitch = 256; s.tiling_flags = RADEON_TILING_MACRO | 2u << RADEON_TILING_EG_BANKW_SHIFT;
    ASSERT_EQ(drmCommandWriteRead(fd, DRM_RADEON_GEM_SET_TILING, &s, sizeof(s)), 0);
    drm_radeon_gem_get_tiling g{};
    g.handle = h;
    ASSERT_EQ(drmCommandWriteRead(fd, DRM_RADEON_GEM_GET_TILING, &g, sizeof(g)), 0);
    EXPECT_EQ(g.tiling_flags, s.tiling_flags); EXPECT_EQ(g.pitch, 256u);
    s.tiling_flags = 3u << RADEON_TILING_EG_BANKW_SHIFT;   // no such width
    EXPECT_EQ(drmCommandWriteRead(fd, DRM_RADEON_GEM_SET_TILING, &s, sizeof(s)), -EINVAL);
    drm_radeon_gem_op o{};
    o.handle = h; o.op = RADEON_GEM_OP_GET_INITIAL_DOMAIN;
    ASSERT_EQ(drmCommandWriteRead(fd, DRM_RADEON_GEM_OP, &o, sizeof(o)), 0);
    EXPECT_EQ(o.value, uint64_t(RADEON_GEM_DOMAIN_GTT));
}

TEST_F(RadeonGem, RefusesNonsense) {
    EXPECT_EQ(create(0), 0u);
    EXPECT_EQ(create(4096, 0x80), 0u);
    EXPECT_EQ(create(4096, RADEON_GEM_DOMAIN_VRAM, 12288), 0u);
    EXPECT_EQ(create(XR_GT_RANGE), 0u);
    EXPECT_EQ(create(~0ull), 0u);
    EXPECT_EQ(busy(99), -ENOENT); EXPECT_EQ(waitIdle(99), -ENOENT); EXPECT_EQ(map(fd, 99, 4096), nullptr);
    drm_radeon_gem_op o{};
    o.handle = create(4096); o.op = 9;
    EXPECT_EQ(drmCommandWriteRead(fd, DRM_RADEON_GEM_OP, &o, sizeof(o)), -EINVAL);
}

TEST_F(RadeonGem, KeepsAllOverASleep) {
    const uint32_t h = create(3 * kMB), id = gsim_newest();
    uint64_t at = 0;
    ASSERT_EQ(gsim_place(id, true, &at, 0), 0);
    for (unsigned i = 0; i < 3 * kMB / 4; ++i) onCard(at)[i] = i * 3;
    ASSERT_EQ(gsim_sleep(), 0);
    xr_gt_stop(&gt);
    std::memset(&card.mem[at], 0xff, 3 * kMB);      // no power
    card.pfp.clear(); card.me.clear();              // (the made-up card only adds)
    ASSERT_EQ(xr_gt_start(&gt), 0);
    gsim_wake();
    ASSERT_EQ(gsim_place(id, true, &at, 0), 0);
    ASSERT_LT(at, kVram);
    for (unsigned i = 0; i < 3 * kMB / 4; ++i) ASSERT_EQ(onCard(at)[i], i * 3);
    close(h);
}

}  // namespace
