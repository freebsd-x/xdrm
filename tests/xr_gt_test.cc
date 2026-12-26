// xdrm_radeon's 3D engine as the driver has it on: started, drawing, telling
// when it is done, hung and brought back, and turned off with nothing left
// changed. On the card made up in xr_card_sim.h.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <cerrno>
#include <set>
#include <string>
#include <vector>

#include "xr_card_sim.h"
#include "xr_gt.h"

namespace {

using namespace xr_card_sim;

struct Engine {
    Card card;
    xr_gt gt{};
    std::vector<uint8_t> pfp = std::vector<uint8_t>(XR_CP_PFP_BYTES, 1), me = std::vector<uint8_t>(XR_CP_ME_BYTES, 2),
                         rlc = std::vector<uint8_t>(XR_GT_RLC_BYTES, 3);
    std::vector<void*> cpu;
    std::vector<uint64_t> bus;
    std::map<uint32_t, uint32_t> before;
    unsigned taken = 0;              // interrupts that were ours
    unsigned waits = 0;              // slept for one
    explicit Engine(bool interrupts = true) {
        for (unsigned k = 0; k < XR_GT_PAGES; ++k) bus.push_back(0x240000000ull + ((k * 37) % 64) * 0x3000ull);
        for (uint64_t b : bus) { card.sys[b] = std::vector<uint8_t>(4096, 0xa5); cpu.push_back(card.sys[b].data()); }
        card.tile_blocks = true;     // as the iMac's
        card.ignores_linear = false;
        card.needs_setup = true;
        card.reg[0x6b40] = 5;        // (the firmware's: to see it off, then put back)
        card.reg[0x6020] = 0x01010100;
        card.reg[0x3e18] = 0x00080000;
        card.message = [](void* a) { auto* e = static_cast<Engine*>(a); if (xr_gt_irq(&e->gt)) ++e->taken; };
        card.message_arg = this;
        gt.hw.arg = this;
        gt.hw.rd = [](void* a, uint32_t r) { return static_cast<Engine*>(a)->card.rd(r); };
        gt.hw.wr = [](void* a, uint32_t r, uint32_t v) { static_cast<Engine*>(a)->card.wr(r, v); };
        gt.hw.delay_us = [](void* a, unsigned us) { static_cast<Engine*>(a)->card.clock += us * 1000ull; };
        gt.hw.now_ns = [](void* a) { return static_cast<Engine*>(a)->card.clock; };
        gt.hw.log = [](void* a, const char* l) { static_cast<Engine*>(a)->card.log.emplace_back(l); };
        gt.hw.vram = card.mem.data(); gt.hw.vram_size = kVram;
        gt.hw.scratch = kScratch; gt.hw.scratch_size = XR_GT_VRAM;
        gt.fw = {pfp.data(), me.data(), pfp.size(), me.size()};
        gt.rlc = rlc.data(); gt.rlc_size = rlc.size();
        gt.pages = {XR_GT_PAGES, cpu.data(), bus.data()};
        if (interrupts) {
            gt.irqs = [](void* a) { return static_cast<Engine*>(a)->taken; };
            gt.irq_wait = [](void* a, unsigned seen, unsigned us) {
                auto* e = static_cast<Engine*>(a);
                ++e->waits;
                if (e->taken == seen) e->card.clock += us * 1000ull;
            };
        }
        before = card.reg;
    }
    bool said(const std::string& what) const {
        for (const auto& l : card.log) if (l.find(what) != std::string::npos) return true;
        return false;
    }
    // Every register as before, but for those that say what is or was, the
    // requests, and the stopped program of the interrupts.
    void expectAsBefore() {
        static const std::set<uint32_t> may = {0x8020, 0x8700, 0xc108, 0xc114, 0x1470, 0x14d8, 0x14f8, 0x3e08, 0x3e0c, 0x3f2c};
        for (const auto& [r, v] : card.reg) {
            if (may.count(r)) continue;
            const auto b = before.find(r);
            EXPECT_EQ(v, b == before.end() ? 0 : b->second) << "register 0x" << std::hex << r;
        }
        EXPECT_FALSE(card.tableOn());
        EXPECT_EQ(card.reg[0x3f00] & 1, 0u);
    }
    void expectClean() {
        EXPECT_EQ(card.unknown, 0u); EXPECT_EQ(card.bad_draws, 0u); EXPECT_EQ(card.faults, 0u); EXPECT_EQ(card.wild, 0u);
        EXPECT_EQ(card.stale_table, 0u); EXPECT_EQ(card.fb_lost, 0u); EXPECT_EQ(card.loaded_running, 0u); EXPECT_EQ(card.rlc_running, 0u);
    }
};

TEST(XrGt, DrawsAndSaysWhenItIsDone) {
    Engine e;
    ASSERT_EQ(xr_gt_start(&e.gt), 0);
    xr_gt_irqs(&e.gt, true);
    EXPECT_EQ(e.card.rlc.size(), 768u);
    EXPECT_EQ(e.card.reg[0x6b40], 0u);           // the display raises none
    EXPECT_EQ(e.card.reg[0x6020], 0x00000100u);
    xr_gt_report rep;
    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(xr_gt_test(&e.gt, false, &rep), 0);
        EXPECT_TRUE(rep.drew); EXPECT_TRUE(rep.interrupts); EXPECT_EQ(rep.refused, 0u);
    }
    EXPECT_EQ(e.card.draws, 6u);
    EXPECT_EQ(e.taken, 3u);
    EXPECT_EQ(e.gt.resets, 0u);
    xr_gt_stop(&e.gt);
    EXPECT_FALSE(e.gt.dirty); EXPECT_FALSE(e.gt.on);
    e.expectAsBefore(); e.expectClean();
}

TEST(XrGt, RecoversFromAHangAndDrawsAgain) {
    Engine e;
    ASSERT_EQ(xr_gt_start(&e.gt), 0);
    xr_gt_irqs(&e.gt, true);
    xr_gt_report rep;
    EXPECT_EQ(xr_gt_test(&e.gt, true, &rep), 0);
    EXPECT_TRUE(rep.drew); EXPECT_TRUE(rep.hung); EXPECT_TRUE(rep.recovered); EXPECT_TRUE(rep.drew_after);
    EXPECT_EQ(e.gt.resets, 1u); EXPECT_EQ(e.card.whole_resets, 1u);
    const unsigned before = e.taken;             // interrupts come after it, too
    EXPECT_EQ(xr_gt_test(&e.gt, false, &rep), 0);
    EXPECT_TRUE(rep.interrupts); EXPECT_GT(e.taken, before);
    xr_gt_stop(&e.gt);
    EXPECT_FALSE(e.gt.dirty);
    e.expectAsBefore(); e.expectClean();
}

TEST(XrGt, WithoutInterruptsItLooks) {
    for (int how = 0; how < 3; ++how) {          // none given; no program for them; none ever comes
        Engine e(how != 0);
        if (how == 1) e.gt.rlc = nullptr;
        if (how == 2) e.card.no_message = true;
        ASSERT_EQ(xr_gt_start(&e.gt), 0) << how;
        xr_gt_irqs(&e.gt, how != 0);
        xr_gt_report rep;
        EXPECT_EQ(xr_gt_test(&e.gt, true, &rep), 0) << how;
        EXPECT_FALSE(rep.interrupts) << how; EXPECT_TRUE(rep.drew_after) << how;
        xr_gt_stop(&e.gt);
        EXPECT_FALSE(e.gt.dirty) << how;
        e.expectAsBefore(); e.expectClean();
    }
}

TEST(XrGt, RunsOnForLong) {                       // the rings of commands and interrupts go round
    Engine e;
    ASSERT_EQ(xr_gt_start(&e.gt), 0);
    xr_gt_irqs(&e.gt, true);
    for (int i = 0; i < 9000; ++i) {
        ASSERT_EQ(xr_gt_room(&e.gt, 40), 0);
        xr_cp_put_nothing(&e.gt.cp, 1 + i % 20);
        ASSERT_EQ(xr_gt_wait(&e.gt, xr_gt_fence(&e.gt), 100), 0) << i;
    }
    EXPECT_EQ(e.gt.done_irqs, 9000u); EXPECT_EQ(e.gt.lost_irqs, 0u);
    e.gt.seq = ~0u - 2;                          // the number goes round as well
    *(static_cast<uint32_t*>(e.cpu[17]) + 768) = ~0u - 2;
    for (int i = 0; i < 6; ++i) ASSERT_EQ(xr_gt_wait(&e.gt, xr_gt_fence(&e.gt), 100), 0) << i;
    EXPECT_EQ(e.gt.seq, 3u);
    xr_gt_stop(&e.gt);
    e.expectAsBefore(); e.expectClean();
}

TEST(XrGt, InterruptsLostAreCaughtUpWith) {
    Engine e;
    ASSERT_EQ(xr_gt_start(&e.gt), 0);
    xr_gt_irqs(&e.gt, true);
    e.card.message = nullptr;                    // nobody comes until the ring is full
    for (int i = 0; i < 4200; ++i) ASSERT_EQ(xr_gt_wait(&e.gt, xr_gt_fence(&e.gt), 100), 0);
    ASSERT_TRUE(xr_gt_irq(&e.gt));
    EXPECT_EQ(e.gt.lost_irqs, 1u);
    EXPECT_FALSE(xr_gt_irq(&e.gt));              // all read
    e.card.message = [](void* a) { auto* x = static_cast<Engine*>(a); if (xr_gt_irq(&x->gt)) ++x->taken; };
    xr_gt_report rep;
    EXPECT_EQ(xr_gt_test(&e.gt, false, &rep), 0);
    EXPECT_TRUE(rep.interrupts);
    xr_gt_stop(&e.gt);
    EXPECT_FALSE(xr_gt_irq(&e.gt));              // off: not ours
    e.expectAsBefore(); e.expectClean();
}

TEST(XrGt, AHangFoundAtTheStartIsReset) {
    Engine e;
    e.card.reg[0x8010] |= 1u << 31 | 1u << 14; e.card.dead = true;
    ASSERT_EQ(xr_gt_start(&e.gt), 0);
    EXPECT_EQ(e.card.whole_resets, 1u);
    xr_gt_report rep;
    EXPECT_EQ(xr_gt_test(&e.gt, false, &rep), 0);
    xr_gt_stop(&e.gt);
    EXPECT_FALSE(e.gt.dirty);
}

TEST(XrGt, WhatItCannotHaveItLeavesAlone) {
    for (int how = 0; how < 5; ++how) {
        Engine e;
        if (how == 0) e.gt.fw.me_size -= 4;
        if (how == 1) e.gt.pages.count = XR_GT_PAGES - 1;
        if (how == 2) e.gt.hw.scratch_size = XR_GT_VRAM - 4;
        if (how == 3) e.card.reg[0x1410] = 1;    // someone's table is on
        if (how == 4) e.bus[7] = 1ull << 40;
        e.card.written.clear();
        EXPECT_EQ(xr_gt_start(&e.gt), ENODEV) << how;
        EXPECT_TRUE(e.card.written.empty()) << how;
        EXPECT_FALSE(e.gt.on) << how; EXPECT_FALSE(e.gt.dirty) << how;
        xr_gt_report rep;
        EXPECT_NE(xr_gt_test(&e.gt, true, &rep), 0) << how;
        xr_gt_stop(&e.gt);
        EXPECT_TRUE(e.card.written.empty()) << how;
    }
}

TEST(XrGt, WhatFailsIsTurnedOffAgain) {
    for (int how = 0; how < 5; ++how) {
        Engine e;
        if (how == 0) e.card.no_start = true;
        if (how == 1) e.card.no_signals = true;
        if (how == 2) e.card.hangs_on_state = true;
        if (how == 3) e.card.table_dead = true;
        if (how == 4) e.card.forget_fails = true;
        EXPECT_EQ(xr_gt_start(&e.gt), EIO) << how;
        EXPECT_FALSE(e.gt.on) << how;
        EXPECT_FALSE(e.gt.dirty) << how;
        e.expectAsBefore();
        EXPECT_EQ(e.card.fb_lost, 0u) << how;
    }
}

TEST(XrGt, AWrongDrawingIsSeenAndAHungOneReset) {
    Engine wrong;
    ASSERT_EQ(xr_gt_start(&wrong.gt), 0);
    wrong.card.off_by_one = true;
    xr_gt_report rep;
    EXPECT_EQ(xr_gt_test(&wrong.gt, true, &rep), EIO);
    EXPECT_FALSE(rep.drew); EXPECT_FALSE(rep.hung);
    xr_gt_stop(&wrong.gt);
    EXPECT_FALSE(wrong.gt.dirty);

    Engine hung;
    ASSERT_EQ(xr_gt_start(&hung.gt), 0);
    hung.card.hangs_on_draw = true;
    EXPECT_EQ(xr_gt_test(&hung.gt, false, &rep), EIO);
    EXPECT_EQ(hung.gt.resets, 1u); EXPECT_TRUE(hung.gt.on);
    hung.card.hangs_on_draw = false;
    EXPECT_EQ(xr_gt_test(&hung.gt, false, &rep), 0);
    xr_gt_stop(&hung.gt);
    hung.expectAsBefore();
}

TEST(XrGt, OneThatStaysHungIsTurnedOffAndItsPagesKept) {
    Engine e;
    ASSERT_EQ(xr_gt_start(&e.gt), 0);
    xr_gt_irqs(&e.gt, true);
    e.card.stays_hung = true;
    xr_gt_report rep;
    EXPECT_EQ(xr_gt_test(&e.gt, true, &rep), EIO);
    EXPECT_TRUE(rep.hung); EXPECT_FALSE(rep.recovered);
    EXPECT_FALSE(e.gt.on); EXPECT_TRUE(e.gt.dirty);
    EXPECT_FALSE(e.card.tableOn());
    EXPECT_EQ(xr_gt_room(&e.gt, 8), EIO);
}

TEST(XrGt, StartsAgainAfterItWasOff) {            // sleep and wake
    Engine e;
    for (int i = 0; i < 3; ++i) {
        ASSERT_EQ(xr_gt_start(&e.gt), 0);
        e.card.pfp.clear(); e.card.me.clear();   // (the made-up card only adds)
        xr_cp_load(&e.gt.cp, &e.gt.fw);
        ASSERT_TRUE(xr_cp_start(&e.gt.cp));
        xr_gt_irqs(&e.gt, true);
        xr_gt_stop(&e.gt);
        e.card.pfp.clear(); e.card.me.clear();
        EXPECT_FALSE(e.gt.dirty);
        e.expectAsBefore();
    }
}

}  // namespace
