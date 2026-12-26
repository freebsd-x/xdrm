// Programs that draw, through real libdrm and xdrm_radeon's ioctls, on the
// simulated display and the card made up in xr_card_sim.h.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <chrono>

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
#include "../hwtest/radeon_copies.h"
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
        EXPECT_EQ(card.reg[0xd000] & 1, 0u) << "the copy engine reads its ring no more";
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
    EXPECT_EQ(job(RADEON_CHUNK_ID_IB, 32768, {1, 0}), 0);       // Terakan's largest
    EXPECT_EQ(job(RADEON_CHUNK_ID_IB, 5, {1, 1}), 0);
    EXPECT_EQ(job(RADEON_CHUNK_ID_IB, 5, {1}), 0);
    EXPECT_EQ(job(RADEON_CHUNK_ID_IB, 32769, {1, 0}), EINVAL);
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
    EXPECT_EQ(ask(fd, RADEON_INFO_RING_WORKING, RADEON_CS_RING_DMA).v, 1u) << "the copy engine";
    for (uint32_t ring : {RADEON_CS_RING_UVD, RADEON_CS_RING_VCE}) {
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
    EXPECT_EQ(ask(fd, RADEON_INFO_RING_WORKING, RADEON_CS_RING_DMA).v, 0u);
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

// What the page table refused the card. The card keeps saying it until told to forget, also when the
// driver is loaded anew: on the iMac one left from an earlier run failed the next start.
struct RadeonRunOldRefusal : RadeonRun { RadeonRunOldRefusal() { card.reg[0x14d8] = 0x8014; card.reg[0x14f8] = 0x21e50; } };
struct RadeonRunOldRefusalKept : RadeonRunOldRefusal { RadeonRunOldRefusalKept() { card.fault_sticks = true; } };

TEST_F(RadeonRunOldRefusal, IsForgottenAtTheStart) {
    EXPECT_EQ(card.reg[0x14d8], 0u);
    rp* r = program();
    drawsRight(r);
    EXPECT_EQ(gt.refusals, 0u);
    // One while programs run is told of, once.
    card.reg[0x14d8] = 0x10; card.reg[0x14f8] = 0x20123;
    drawsRight(r);
    EXPECT_EQ(gt.refusals, 1u);
    drawsRight(r);
    EXPECT_EQ(gt.refusals, 1u);
    card.reg[0x14d8] = 0x10; card.reg[0x14f8] = 0x20123;      // the same again is another
    drawsRight(r);
    EXPECT_EQ(gt.refusals, 2u);
}

TEST_F(RadeonRunOldRefusalKept, OrKnownForOldWhenTheCardWillNotForget) {
    EXPECT_EQ(card.reg[0x14d8], 0x8014u);
    rp* r = program();
    drawsRight(r);
    EXPECT_EQ(gt.refusals, 0u) << "it is not this time's";
    card.reg[0x14d8] = 0x10; card.reg[0x14f8] = 0x20123;
    drawsRight(r);
    drawsRight(r);
    EXPECT_EQ(gt.refusals, 1u) << "a new one is told of, once";
}

// A job for the card's copy engine: each copy reads the first of its two buffers and writes the second.
int copies(rp* r, std::vector<uint32_t> w, std::vector<uint32_t> bufs, uint32_t ring = RADEON_CS_RING_DMA) {
    std::vector<drm_radeon_cs_reloc> relocs(bufs.size());
    for (size_t i = 0; i < bufs.size(); ++i) { relocs[i].handle = r->handle[bufs[i]]; relocs[i].read_domains = relocs[i].write_domain = RADEON_GEM_DOMAIN_GTT; }
    uint32_t flags[2] = {0, ring};
    drm_radeon_cs_chunk chunk[3] = {};
    chunk[0].chunk_id = RADEON_CHUNK_ID_IB; chunk[0].length_dw = static_cast<uint32_t>(w.size()); chunk[0].chunk_data = reinterpret_cast<uint64_t>(w.data());
    chunk[1].chunk_id = RADEON_CHUNK_ID_RELOCS; chunk[1].length_dw = static_cast<uint32_t>(relocs.size() * 4); chunk[1].chunk_data = reinterpret_cast<uint64_t>(relocs.data());
    chunk[2].chunk_id = RADEON_CHUNK_ID_FLAGS; chunk[2].length_dw = 2; chunk[2].chunk_data = reinterpret_cast<uint64_t>(flags);
    uint64_t chunks[3];
    for (int i = 0; i < 3; ++i) chunks[i] = reinterpret_cast<uint64_t>(&chunk[i]);
    drm_radeon_cs cs{};
    cs.num_chunks = 3; cs.chunks = reinterpret_cast<uint64_t>(chunks);
    return io(r->fd, DRM_IOCTL_RADEON_CS, &cs);
}
std::vector<uint32_t> copy(uint32_t sub, uint32_t count, uint32_t from, uint32_t to) { return {3u << 28 | sub << 20 | count, to, from, 0, 0}; }

// (RP_THINGS is what the program draws with: only read here. RP_BACK is written anew by every drawing.)
TEST_F(RadeonRun, TheCopyEngineCopiesForPrograms) {
    rp* r = program();
    const uint32_t* things = r->p[RP_THINGS];
    uint32_t* back = r->p[RP_BACK];
    std::memset(back, 0, 16384);
    ASSERT_EQ(copies(r, copy(0x00, 64, 16, 0x100), {RP_THINGS, RP_BACK}), 0);
    EXPECT_EQ(card.copy_jobs, 1u); EXPECT_EQ(card.copy_copies, 1u);
    EXPECT_EQ(back[0x3f], 0u);
    EXPECT_EQ(std::memcmp(back + 0x40, things + 4, 256), 0);
    EXPECT_NE(std::memcmp(back + 0x40, back + 0x80, 256), 0) << "(it isn't nothing that was copied)";
    EXPECT_EQ(back[0x80], 0u);
    // By bytes, from and to anywhere; and two in one job, each with its own buffers.
    std::vector<uint32_t> two = copy(0x40, 5, 0x41, 0x1003);
    const std::vector<uint32_t> second = copy(0x00, 1, 0x100, 0x2000);
    two.insert(two.end(), second.begin(), second.end());
    ASSERT_EQ(copies(r, two, {RP_THINGS, RP_BACK, RP_BACK, RP_BACK}), 0);
    EXPECT_EQ(std::memcmp(reinterpret_cast<char*>(back) + 0x1003, reinterpret_cast<const char*>(things) + 0x41, 5), 0);
    EXPECT_EQ(back[0x400] & 0xffffff, 0u); EXPECT_EQ(back[0x402], 0u);
    EXPECT_EQ(back[0x800], back[0x40]);
    EXPECT_EQ(card.copy_jobs, 2u); EXPECT_EQ(card.copy_copies, 3u); EXPECT_EQ(card.copy_resets, 1u) << "started once";
    // Having read all is not being done: it says when it is.
    card.copy_busy_reads = 3;
    ASSERT_EQ(copies(r, copy(0x00, 1, 0, 0), {RP_THINGS, RP_BACK}), 0);
    EXPECT_EQ(card.copy_busy_reads, 0u);
    drawsRight(r);
    // What the 3D engine was given is done before a copy: here a job that never ends, until it is ended.
    xdrm_test_hold_workers(true);
    never(r);
    ASSERT_EQ(rp_run(r), 0);
    EXPECT_EQ(gt.resets, 0u);
    ASSERT_EQ(copies(r, copy(0x00, 1, 0, 0), {RP_THINGS, RP_BACK}), 0);
    EXPECT_EQ(gt.resets, 1u) << "the copy waited for it";
    xdrm_test_hold_workers(false);
    EXPECT_EQ(card.copy_jobs, 4u);
    EXPECT_EQ(card.copy_unknown, 0u);
}

TEST_F(RadeonRun, CopiesThatReachOutsideAreRefused) {
    rp* r = program();
    uint32_t* back = r->p[RP_BACK];
    for (uint32_t i = 0; i < 4096; ++i) back[i] = 0x11110000 + i;
    EXPECT_EQ(copies(r, copy(0x00, 2049, 0, 0), {RP_THINGS, RP_BACK}), EINVAL) << "a word past the end of what is read";
    EXPECT_EQ(copies(r, copy(0x00, 2049, 0, 0), {RP_BACK, RP_THINGS}), EINVAL) << "and of what is written";
    EXPECT_EQ(copies(r, {2u << 28 | 1, 0, 0, 0x12345678}, {RP_THINGS, RP_BACK}), EINVAL) << "a write of words";
    EXPECT_EQ(copies(r, {9u << 28, 0x0e60, 1}, {RP_THINGS, RP_BACK}), EINVAL) << "a register";
    EXPECT_EQ(copies(r, copy(0x00, 1, 0, 0), {RP_THINGS}), EINVAL) << "one buffer";
    EXPECT_EQ(gsim_refused(), 5u);
    EXPECT_EQ(card.copy_jobs, 0u) << "none of it reached the engine";
    EXPECT_EQ(copies(r, copy(0x00, 1, 0, 0), {RP_THINGS, RP_BACK}, RADEON_CS_RING_UVD), EINVAL);
    EXPECT_EQ(copies(r, {}, {RP_THINGS, RP_BACK}), EINVAL);
    for (uint32_t i = 0; i < 4096; ++i) ASSERT_EQ(back[i], 0x11110000 + i);
    // The largest job there is fits its ring, more than once over.
    std::vector<uint32_t> many;
    for (int i = 0; i < 16384 / 5; ++i) { const auto c = copy(0x00, 1, 0, 4); many.insert(many.end(), c.begin(), c.end()); }
    while (many.size() < 16384) many.push_back(0xf0000000);
    std::vector<uint32_t> pairs;
    for (int i = 0; i < 16384 / 5; ++i) { pairs.push_back(RP_BACK); pairs.push_back(RP_BACK); }
    ASSERT_EQ(copies(r, copy(0x00, 1, 0, 4), {RP_BACK, RP_BACK}), 0);      // (so that those go over the ring's end in their middle)
    for (int i = 0; i < 9; ++i) ASSERT_EQ(copies(r, many, pairs), 0) << i;
    EXPECT_EQ(card.copy_copies, 1 + 9u * (16384 / 5));
    EXPECT_EQ(back[1], 0x11110000u);
    many.push_back(0xf0000000);
    EXPECT_EQ(copies(r, many, pairs), EINVAL) << "one word more than a job may have";
}

TEST_F(RadeonRun, ACopyEngineThatHangsIsResetAndGoesOn) {
    rp *r = program(), *other = program();
    const std::vector<uint32_t> one = copy(0x00, 1, 0, 8);
    ASSERT_EQ(copies(r, one, {RP_THINGS, RP_BACK}), 0);
    card.copies_hang = true;
    const uint64_t from = card.clock;
    EXPECT_EQ(copies(r, one, {RP_THINGS, RP_BACK}), EIO);
    EXPECT_GE(card.clock - from, 1000'000'000ull); EXPECT_LT(card.clock - from, 1200'000'000ull) << "after a second";
    EXPECT_EQ(card.copy_resets, 2u);
    EXPECT_EQ(card.reg[0xd000] & 1, 0u) << "off";
    card.copies_hang = false;
    other->p[RP_BACK][2] = 0;
    const unsigned before = card.copy_copies;
    ASSERT_EQ(copies(other, one, {RP_THINGS, RP_BACK}), 0) << "started again";
    EXPECT_EQ(card.copy_copies, before + 1) << "and nothing of what was in its ring before";
    EXPECT_EQ(other->p[RP_BACK][2], other->p[RP_THINGS][0]);
    EXPECT_EQ(card.copy_resets, 3u);
    drawsRight(other);
    // Whose copies hang it three times gets no more of either engine.
    card.copies_hang = true;
    for (int i = 0; i < 2; ++i) EXPECT_EQ(copies(r, one, {RP_THINGS, RP_BACK}), EIO);
    card.copies_hang = false;
    const unsigned jobs = card.copy_jobs;
    EXPECT_EQ(copies(r, one, {RP_THINGS, RP_BACK}), EIO);
    EXPECT_EQ(card.copy_jobs, jobs);
    EXPECT_EQ(rp_draw(r), EIO);
    ASSERT_EQ(copies(other, one, {RP_THINGS, RP_BACK}), 0);
    drawsRight(other);
}

TEST_F(RadeonRun, TheCopyEngineSleepsAndWakes) {
    rp* r = program();
    ASSERT_EQ(copies(r, copy(0x00, 1, 12, 0), {RP_THINGS, RP_BACK}), 0);
    ASSERT_EQ(gsim_sleep(), 0);
    EXPECT_EQ(card.reg[0xd000] & 1, 0u) << "off before the card is";
    card.reg[0xd004] = 0; card.reg[0xd008] = card.reg[0xd00c] = 0; card.reg[0xd0b8] = 0;      // (as a card that was off has it)
    gsim_wake();
    r->p[RP_BACK][1] = ~r->p[RP_THINGS][3];
    ASSERT_EQ(copies(r, copy(0x00, 1, 12, 4), {RP_THINGS, RP_BACK}), 0);
    EXPECT_EQ(r->p[RP_BACK][1], r->p[RP_THINGS][3]);
    EXPECT_EQ(card.copy_resets, 3u) << "started, stopped, started";
    EXPECT_EQ(card.reg[0xd0b8], 0x02010002u) << "and told again how tiles are laid out";
}

// What hwtest/radeon-copy asks of the machine's card, of the made-up one.
double seconds() { return static_cast<double>(std::chrono::steady_clock::now().time_since_epoch().count()) * 1e-9; }
TEST_F(RadeonRun, WhatTheMachineTestCopies) {
    rc c{};
    c.fd = program()->fd; c.io = io; c.map = map; c.now = seconds;
    EXPECT_EQ(rc_all(&c), 0);
    EXPECT_EQ(gsim_refused(), 7u) << "three between buffers, two for each picture in tiles";
    EXPECT_EQ(card.tiled.size(), 6u); EXPECT_EQ(card.tiled_outside, 0u);
    EXPECT_EQ(card.tiled_jumbled, 0u) << "tiles laid out as the 3D engine's";
    EXPECT_EQ(card.copy_unknown, 0u);
}

}  // namespace
