// Programs that draw, through real libdrm and xdrm_radeon's ioctls, on the
// simulated display and the card made up in xr_card_sim.h.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <radeon_drm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <fcntl.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "../hwtest/radeon_program.h"
#include "../os/user/xdrm_test.h"
#include "xr_card_sim.h"
#include "xr_gem_sim.h"
#include "xr_mem.h"
#include "xr_sim.h"

namespace {

using namespace xr_card_sim;

constexpr uint64_t kMB = 1 << 20;

int io(int fd, unsigned long req, void* arg) { return drmIoctl(fd, req, arg) == 0 ? 0 : errno; }
void* map(int fd, uint64_t offset, size_t size) { return xdrm_test_mmap(fd, offset, size); }

class RadeonRun : public ::testing::Test {
public:
    Card card;
    xr_gt gt{};
    std::vector<uint8_t> pfp = std::vector<uint8_t>(XR_CP_PFP_BYTES), me = std::vector<uint8_t>(XR_CP_ME_BYTES);
    std::vector<void*> cpu;
    std::vector<uint64_t> real, low;
    std::vector<int> fds;
    std::vector<std::unique_ptr<rp>> programs;

    // 8 banks of memory, and the reference clock divided by four.
    RadeonRun() { card.reg[0x2760] = 1; card.reg[0x660] = 1u << 9; }
    void SetUp() override {
        for (unsigned k = 0; k < XR_GT_PAGES; ++k) {
            cpu.push_back(std::aligned_alloc(4096, 4096));
            real.push_back(reinterpret_cast<uint64_t>(cpu.back())); low.push_back(0x1000ull * (k + 1));
            card.sys[low[k]] = {};
        }
        card.pointers = card.tile_blocks = card.programs = true;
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
    }
    void TearDown() override {
        xdrm_test_hold_workers(false);
        for (int fd : fds) if (fd >= 0) xdrm_test_close(fd);
        xdrm_test_destroy_device();
        // The card knows no pages but the engine's own any more.
        unsigned known = 0;
        for (uint64_t n = XR_GT_PAGES; gt.on && n <= card.reg[0x157c] - card.reg[0x155c]; ++n) known += card.entry(n) & 1;
        EXPECT_EQ(known, 0u);
        EXPECT_EQ(xdrm_test_allocations(), 0);
        EXPECT_EQ(card.unknown, 0u); EXPECT_EQ(card.faults, 0u); EXPECT_EQ(card.wild, 0u); EXPECT_EQ(card.stale_table, 0u);
        EXPECT_EQ(card.bad_draws, 0u);
        for (void* p : cpu) std::free(p);
    }
    rp* program() {
        fds.push_back(xdrm_test_open_render());
        programs.push_back(std::make_unique<rp>());
        rp* r = programs.back().get();
        *r = rp{}; r->fd = fds.back(); r->io = io; r->map = map;
        EXPECT_EQ(rp_start(r), 0);
        return r;
    }
    void drawsRight(rp* r) {
        uint32_t drawn = 0;
        ASSERT_EQ(rp_draw(r), 0);
        EXPECT_EQ(rp_wrong(r, &drawn), 0u); EXPECT_GT(drawn, 15000u);
    }
    static int busy(rp* r, uint32_t which) { drm_radeon_gem_busy b{}; b.handle = r->handle[which]; return io(r->fd, DRM_IOCTL_RADEON_GEM_BUSY, &b); }
    // A job that waits for a word nobody writes.
    static void never(rp* r) {
        r->n = 0; rp_op(r, 0x3c, 6);
        for (uint32_t v : {0x13u, uint32_t(RP_NEVER), 0u, 1u, ~0u, 10u}) rp_put(r, v);
        rp_buf(r, RP_THINGS);
    }
    static size_t words(const std::vector<uint32_t>& ran) { return ran.size(); }
};

TEST_F(RadeonRun, AProgramDraws) {
    rp* r = program();
    drawsRight(r);
    EXPECT_EQ(card.draws, 2u);
    EXPECT_EQ(gsim_mem()->moved_in, uint64_t(RP_PIC_BYTES)) << "the picture is on the card";
    drawsRight(r);
}

TEST_F(RadeonRun, SeveralProgramsAndWhatOthersLeft) {
    rp *a = program(), *b = program();
    drawsRight(a);
    card.keep_ran = true;
    drawsRight(a);
    // For the same program and nothing moved, only the short clean-up.
    ASSERT_EQ(card.ran.size(), 4u); EXPECT_LT(words(card.ran[0]), 512u); EXPECT_LT(words(card.ran[2]), 512u);
    card.ran.clear();
    drawsRight(b);
    ASSERT_EQ(card.ran.size(), 4u); EXPECT_GT(words(card.ran[0]), 8192u);
    card.ran.clear();
    drawsRight(a);
    EXPECT_GT(words(card.ran[0]), 8192u);
    // A buffer that goes may be somebody else's next: a texture left of it, too.
    drawsRight(a);
    drm_gem_close c{}; c.handle = a->handle[RP_TEXTURE];
    ASSERT_EQ(io(a->fd, DRM_IOCTL_GEM_CLOSE, &c), 0);
    a->handle[RP_TEXTURE] = a->handle[RP_BACK];
    card.ran.clear();
    a->n = 0; rp_copy(a, RP_BACK, RP_PICTURE, 4096);
    ASSERT_EQ(rp_run(a), 0);
    ASSERT_EQ(card.ran.size(), 2u); EXPECT_GT(words(card.ran[0]), 8192u);
    EXPECT_EQ(card.res[2], 0u) << "it is gone from the card";
}

TEST_F(RadeonRun, RefusesWhatReachesOutside) {
    rp* r = program();
    r->n = 0; rp_copy(r, RP_BACK, RP_THINGS, RP_PIC_BYTES);
    const unsigned before = card.indirect;
    EXPECT_EQ(rp_run(r), EINVAL);
    EXPECT_EQ(card.indirect, before); EXPECT_EQ(busy(r, RP_BACK), 0);
    r->n = 0; EXPECT_EQ(rp_run(r), EINVAL);                             // nothing to do
    const uint32_t was = r->handle[RP_BACK];
    r->handle[RP_BACK] = 999; r->n = 0; rp_put(r, 0x80000000); EXPECT_EQ(rp_run(r), ENOENT);
    r->handle[RP_BACK] = was;
    // And what isn't even a job.
    drm_radeon_cs cs{};
    EXPECT_EQ(io(r->fd, DRM_IOCTL_RADEON_CS, &cs), EINVAL);
    auto job = [&](uint32_t id, uint32_t words, std::vector<uint32_t> flags, uint32_t relocs = 0) {
        std::vector<uint32_t> w(std::max(words, 1u), 0x80000000);
        std::vector<uint32_t> rel(relocs + 4);
        drm_radeon_cs_chunk c[3]{};
        c[0].chunk_id = id; c[0].length_dw = words; c[0].chunk_data = reinterpret_cast<uint64_t>(w.data());
        c[1].chunk_id = RADEON_CHUNK_ID_FLAGS; c[1].length_dw = uint32_t(flags.size()); c[1].chunk_data = reinterpret_cast<uint64_t>(flags.data());
        c[2].chunk_id = RADEON_CHUNK_ID_RELOCS; c[2].length_dw = relocs; c[2].chunk_data = reinterpret_cast<uint64_t>(rel.data());
        uint64_t at[3] = {reinterpret_cast<uint64_t>(&c[0]), reinterpret_cast<uint64_t>(&c[1]), reinterpret_cast<uint64_t>(&c[2])};
        drm_radeon_cs x{}; x.num_chunks = 3; x.chunks = reinterpret_cast<uint64_t>(at);
        return io(r->fd, DRM_IOCTL_RADEON_CS, &x);
    };
    EXPECT_EQ(job(RADEON_CHUNK_ID_IB, 16384, {1, 0}), 0);
    EXPECT_EQ(job(RADEON_CHUNK_ID_IB, 5, {1, 1}), 0);
    EXPECT_EQ(job(RADEON_CHUNK_ID_IB, 5, {1}), 0);
    EXPECT_EQ(job(RADEON_CHUNK_ID_IB, 16385, {1, 0}), EINVAL);
    EXPECT_EQ(job(RADEON_CHUNK_ID_IB, 5, {0, 0}), EINVAL);              // the buffers' layout
    EXPECT_EQ(job(RADEON_CHUNK_ID_IB, 5, {3, 0}), EINVAL);              // an address space
    EXPECT_EQ(job(RADEON_CHUNK_ID_IB, 5, {1, 2}), EINVAL);              // the copy engine
    EXPECT_EQ(job(RADEON_CHUNK_ID_CONST_IB, 5, {1, 0}), EINVAL);
    EXPECT_EQ(job(RADEON_CHUNK_ID_IB, 5, {1, 0}, 3), EINVAL);
    drawsRight(r);
}

TEST_F(RadeonRun, MoreJobsThanThereArePlaces) {
    rp* r = program();
    drawsRight(r);
    xdrm_test_hold_workers(true);       // nobody looks whether they are done, but who must
    for (int i = 0; i < 50; ++i) {
        r->n = 0; rp_op(r, 0x3d, 4); rp_put(r, RP_NEVER); rp_put(r, 1u << 18); rp_put(r, i + 1); rp_put(r, 0); rp_buf(r, RP_THINGS);
        ASSERT_EQ(rp_run(r), 0) << i;
        ASSERT_EQ(r->p[RP_THINGS][RP_NEVER / 4], uint32_t(i + 1));
    }
    xdrm_test_hold_workers(false);
    drawsRight(r);
}

TEST_F(RadeonRun, OneThatHangsIsEndedAndOthersGoOn) {
    rp *bad = program(), *good = program();
    drawsRight(good);
    for (unsigned i = 1; i <= 3; ++i) {
        xdrm_test_hold_workers(true);
        never(bad);
        ASSERT_EQ(rp_run(bad), 0);
        EXPECT_EQ(busy(bad, RP_THINGS), EBUSY); EXPECT_EQ(busy(good, RP_BACK), 0);
        xdrm_test_hold_workers(false);
        EXPECT_EQ(rp_wait(bad, RP_THINGS), 0);
        EXPECT_EQ(gt.resets, i); EXPECT_EQ(busy(bad, RP_THINGS), 0);
        drawsRight(good);
    }
    never(bad);
    EXPECT_EQ(rp_run(bad), EIO) << "enough of it";
    drawsRight(good);
    EXPECT_EQ(gt.resets, 3u);
}

TEST_F(RadeonRun, WhatAJobUsesStaysUntilItIsDone) {
    rp* r = program();
    drawsRight(r);
    xdrm_test_hold_workers(true);
    never(r);
    ASSERT_EQ(rp_run(r), 0);
    const uint64_t used = gsim_mem()->table.used;
    // The program closes them, and goes.
    xdrm_test_close(r->fd); fds[0] = -1;
    EXPECT_EQ(gsim_mem()->table.used, used); EXPECT_GT(gsim_mem()->vram.used, 0u);
    xdrm_test_hold_workers(false);
    rp* other = program();
    drawsRight(other);
    EXPECT_EQ(gt.resets, 1u);
    EXPECT_EQ(gsim_mem()->vram.used, uint64_t(RP_PIC_BYTES)) << "only the other's";
}

TEST_F(RadeonRun, SleepsWithJobsAndWakes) {
    rp* r = program();
    drawsRight(r);
    xdrm_test_hold_workers(true);
    r->n = 0; rp_copy(r, RP_BACK, RP_PICTURE, RP_PIC_BYTES);
    ASSERT_EQ(rp_run(r), 0);
    ASSERT_EQ(gsim_sleep(), 0);
    xdrm_test_hold_workers(false);
    EXPECT_EQ(gsim_mem()->vram.used, 0u); EXPECT_EQ(gsim_mem()->table.used, 0u);
    xr_gt_stop(&gt);
    card.pfp.clear(); card.me.clear();
    ASSERT_EQ(xr_gt_start(&gt), 0);
    gsim_wake();
    EXPECT_EQ(rp_wait(r, RP_BACK), 0);
    drawsRight(r);
}

TEST_F(RadeonRun, WaitsForAPlaceAmongTheJobs) {
    rp* r = program();
    drawsRight(r);
    xdrm_test_hold_workers(true);
    never(r);                           // (and none after it, then)
    ASSERT_EQ(rp_run(r), 0);
    const auto nothing = [&] { r->n = 0; rp_put(r, 0x80000000); return rp_run(r); };
    for (int i = 0; i < 15; ++i) ASSERT_EQ(nothing(), 0);
    EXPECT_EQ(gt.resets, 0u);
    ASSERT_EQ(nothing(), 0);
    EXPECT_EQ(gt.resets, 1u) << "it waited for the first";
    // To move a buffer it waits for all; and the one that hung is known.
    for (int i = 0; i < 2; ++i) {
        rp* other = program();
        never(r);
        ASSERT_EQ(rp_run(r), 0);
        drawsRight(other);
    }
    EXPECT_EQ(gt.resets, 3u); never(r); EXPECT_EQ(rp_run(r), EIO);
}

RadeonRun* self;

TEST_F(RadeonRun, CommandsWhileItSleepsWait) {
    rp* r = program();
    drawsRight(r);
    ASSERT_EQ(gsim_sleep(), 0);
    xr_gt_stop(&gt);
    card.pfp.clear(); card.me.clear();
    self = this;
    xdrm_test_on_sleep([] { ASSERT_EQ(xr_gt_start(&self->gt), 0); gsim_wake(); });
    r->n = 0; rp_copy(r, RP_BACK, RP_PICTURE, 4096);
    const unsigned before = card.indirect;
    ASSERT_EQ(rp_run(r), 0);
    EXPECT_EQ(card.indirect, before + 2); EXPECT_GT(gsim_mem()->vram.used, 0u);
    drawsRight(r);
}

TEST_F(RadeonRun, AnEngineThatIsLostEndsAll) {
    rp* r = program();
    drawsRight(r);
    card.stays_hung = true;
    never(r);
    ASSERT_EQ(rp_run(r), 0);
    EXPECT_EQ(rp_wait(r, RP_THINGS), 0); EXPECT_FALSE(gt.on);
    never(r);
    EXPECT_EQ(rp_run(r), EIO);
    // (The made-up card stopped in the midst of it all.)
    card.unknown = 0;
}

// What Mesa asks about the card before it draws.
struct Asked { int error; uint64_t v; };
Asked ask(int fd, uint32_t what, uint64_t in = 0xaaaaaaaa00000000ull) {
    drm_radeon_info i{};
    uint64_t v = in;
    i.request = what;
    i.value = reinterpret_cast<uint64_t>(&v);
    const int error = io(fd, DRM_IOCTL_RADEON_INFO, &i);
    return {error, v};
}
constexpr uint64_t kHalf = 0xaaaaaaaa00000000ull;   // (four bytes are written, no more)

TEST_F(RadeonRun, TellsMesaAboutTheCard) {
    rp* r = program();
    const int fd = r->fd;
    EXPECT_EQ(ask(fd, RADEON_INFO_DEVICE_ID).v, kHalf | 0x6740);
    EXPECT_EQ(ask(fd, RADEON_INFO_ACCEL_WORKING2).v, kHalf | 1);
    EXPECT_EQ(ask(fd, RADEON_INFO_TILING_CONFIG).v, kHalf | 0x12) << "4 tile pipes, 8 banks";
    EXPECT_EQ(ask(fd, RADEON_INFO_CLOCK_CRYSTAL_FREQ).v, kHalf | 6750) << "27 MHz by four, in kHz";
    EXPECT_EQ(ask(fd, RADEON_INFO_NUM_BACKENDS).v, kHalf | 2);
    EXPECT_EQ(ask(fd, RADEON_INFO_NUM_TILE_PIPES).v, kHalf | 4);
    EXPECT_EQ(ask(fd, RADEON_INFO_MAX_PIPES).v, kHalf | 4);
    EXPECT_EQ(ask(fd, RADEON_INFO_MAX_SE).v, kHalf | 1);
    EXPECT_EQ(ask(fd, RADEON_INFO_BACKEND_MAP).v, kHalf);
    EXPECT_EQ(ask(fd, RADEON_INFO_GPU_RESET_COUNTER).v, kHalf);
    // The engines: the one for drawing (and computing) works; the others are not there.
    EXPECT_EQ(ask(fd, RADEON_INFO_RING_WORKING, RADEON_CS_RING_GFX).v, 1u);
    EXPECT_EQ(ask(fd, RADEON_INFO_RING_WORKING, RADEON_CS_RING_COMPUTE).v, 1u);
    for (uint32_t ring : {RADEON_CS_RING_DMA, RADEON_CS_RING_UVD, RADEON_CS_RING_VCE}) {
        const Asked a = ask(fd, RADEON_INFO_RING_WORKING, ring);
        EXPECT_EQ(a.error, 0); EXPECT_EQ(a.v, 0u) << ring;
    }
    EXPECT_EQ(ask(fd, RADEON_INFO_RING_WORKING, 9).error, EINVAL);
    // Its counter, of 64 bits, caught at that moment.
    card.reg[0x3f38] = 0x1234; card.reg[0x3f3c] = 5; card.reg[0x3f40] = 0;
    EXPECT_EQ(ask(fd, RADEON_INFO_TIMESTAMP).v, 0x500001234ull);
    EXPECT_EQ(card.reg[0x3f40], 1u);
    // The few registers that say what it is busy with, and no other.
    EXPECT_EQ(ask(fd, RADEON_INFO_READ_REG, 0x8010).v, card.reg[0x8010]);
    card.reg[0xd034] = 0x77;
    EXPECT_EQ(ask(fd, RADEON_INFO_READ_REG, 0xd034).v, 0x77u);
    for (uint32_t reg : {0x8700u, 0x8011u, 0x3f38u, 0x153cu, 0u}) {
        const Asked a = ask(fd, RADEON_INFO_READ_REG, reg);
        EXPECT_EQ(a.error, EINVAL) << reg; EXPECT_EQ(a.v, reg) << "nothing came back";
    }
    // What isn't for this card, or isn't known: no.
    for (uint32_t what : {uint32_t(RADEON_INFO_VA_START), uint32_t(RADEON_INFO_IB_VM_MAX_SIZE), uint32_t(RADEON_INFO_MAX_SH_PER_SE),
                          uint32_t(RADEON_INFO_SI_TILE_MODE_ARRAY), uint32_t(RADEON_INFO_MAX_SCLK), uint32_t(RADEON_INFO_CURRENT_GPU_TEMP),
                          uint32_t(RADEON_INFO_WANT_HYPERZ), uint32_t(RADEON_INFO_CRTC_FROM_ID), 0x27u, ~0u}) {
        const Asked a = ask(fd, what);
        EXPECT_EQ(a.error, EINVAL) << what; EXPECT_EQ(a.v, kHalf) << what;
    }
    drm_radeon_info nowhere{};
    nowhere.request = RADEON_INFO_DEVICE_ID;   // (its address: none)
    EXPECT_EQ(io(fd, DRM_IOCTL_RADEON_INFO, &nowhere), EFAULT);
    nowhere.request = RADEON_INFO_READ_REG;
    EXPECT_EQ(io(fd, DRM_IOCTL_RADEON_INFO, &nowhere), EFAULT);

    // How much is in use, and has gone to the card.
    EXPECT_EQ(ask(fd, RADEON_INFO_NUM_BYTES_MOVED, ~0ull).v, 0u);
    const uint64_t on_card = ask(fd, RADEON_INFO_VRAM_USAGE, ~0ull).v, by_table = ask(fd, RADEON_INFO_GTT_USAGE, ~0ull).v;
    drawsRight(r);
    EXPECT_EQ(ask(fd, RADEON_INFO_NUM_BYTES_MOVED, ~0ull).v, uint64_t(RP_PIC_BYTES));
    EXPECT_EQ(ask(fd, RADEON_INFO_VRAM_USAGE, ~0ull).v, on_card + gsim_mem()->vram.used - on_card);
    EXPECT_GE(ask(fd, RADEON_INFO_VRAM_USAGE, ~0ull).v, on_card + RP_PIC_BYTES);
    EXPECT_EQ(ask(fd, RADEON_INFO_GTT_USAGE, ~0ull).v, gsim_mem()->table.used);
    EXPECT_GT(gsim_mem()->table.used, by_table);

    // Asleep, its registers are left alone; what is known anyway is still said.
    ASSERT_EQ(gsim_sleep(), 0);
    card.reg[0x3f40] = 0;
    EXPECT_EQ(ask(fd, RADEON_INFO_TIMESTAMP).error, EBUSY);
    EXPECT_EQ(card.reg[0x3f40], 0u);
    EXPECT_EQ(ask(fd, RADEON_INFO_READ_REG, 0x8010).error, EBUSY);
    EXPECT_EQ(ask(fd, RADEON_INFO_RING_WORKING, RADEON_CS_RING_GFX).v, 0u);
    EXPECT_EQ(ask(fd, RADEON_INFO_DEVICE_ID).v, kHalf | 0x6740);
    gsim_wake();
    EXPECT_EQ(ask(fd, RADEON_INFO_TIMESTAMP).error, 0);
}

// The clock Mesa divides by: as the firmware and the card's pins say.
struct RadeonRunPlainClock : RadeonRun { RadeonRunPlainClock() { card.reg[0x2760] = 3; card.reg[0x660] = 0; } };
struct RadeonRunBusClock : RadeonRun { RadeonRunBusClock() { card.reg[0x2760] = 0; card.reg[0x660] = 1u << 8 | 1u << 9; } };

TEST_F(RadeonRunPlainClock, TheReferenceClockAsItIs) {
    const int fd = program()->fd;
    EXPECT_EQ(ask(fd, RADEON_INFO_CLOCK_CRYSTAL_FREQ).v, kHalf | 27000);
    EXPECT_EQ(ask(fd, RADEON_INFO_TILING_CONFIG).v, kHalf | 0x22) << "16 banks at most";
    // Without one, Mesa would divide by nothing: it is not offered.
    EXPECT_EQ(gsim_attach_clock(&gt, kScratch + XR_GT_VRAM, kScratch + XR_GT_VRAM + 8 * kMB, 0), EINVAL);
    EXPECT_EQ(ask(fd, RADEON_INFO_CLOCK_CRYSTAL_FREQ).v, kHalf | 27000);
}

TEST_F(RadeonRunBusClock, TheBusClockInstead) {
    const int fd = program()->fd;
    EXPECT_EQ(ask(fd, RADEON_INFO_CLOCK_CRYSTAL_FREQ).v, kHalf | 10000);
    EXPECT_EQ(ask(fd, RADEON_INFO_TILING_CONFIG).v, kHalf | 0x02) << "4 banks";
}

}  // namespace
