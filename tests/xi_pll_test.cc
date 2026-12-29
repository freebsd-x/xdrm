// The clock of an HDMI monitor: its settings, and the DPLLs that make it.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <cstdint>
#include <map>

extern "C" {
#include "../drivers/intel/xi_pll.h"
}

namespace {

// As Linux's i915 works them out (it was asked for every clock once).
TEST(HdmiClock, CommonModesGetTheKnownSettings) {
    struct { unsigned khz; uint32_t c1, c2; } known[] = {
        {27000, 0x80400173, 0xba9},   // 720x576
        {40000, 0x8000015e, 0x7ab},   // 800x600
        {74250, 0x80400173, 0x6a5},   // 1280x720
        {108000, 0x80000168, 0x4a5},  // 1280x1024
        {148500, 0x80400173, 0x3a5},  // 1920x1080
        {154000, 0x80000181, 0x3a4},  // 1920x1200
        {241500, 0x80800192, 0x2a4},  // 2560x1440
        {297000, 0x80400173, 0x145},  // 3840x2160 at 30 Hz
    };
    for (auto& k : known) {
        xi_pll p{};
        ASSERT_TRUE(xi_pll_hdmi(k.khz, &p)) << k.khz;
        EXPECT_EQ(p.cfgcr1, k.c1) << k.khz;
        EXPECT_EQ(p.cfgcr2, k.c2) << k.khz;
        EXPECT_EQ(xi_pll_hz(&p), k.khz * 1000ull);
    }
}

TEST(HdmiClock, EveryClockIsMadeWithinAFewHertz) {
    for (unsigned khz = XI_HDMI_MIN_KHZ; khz <= XI_HDMI_MAX_KHZ; khz += 7) {
        xi_pll p{};
        ASSERT_TRUE(xi_pll_hdmi(khz, &p)) << khz;
        int64_t off = (int64_t)xi_pll_hz(&p) - khz * 1000ll;
        ASSERT_LT(off < 0 ? -off : off, 50) << khz;
    }
}

TEST(HdmiClock, WhatHdmiCannotDoIsRefused) {
    xi_pll p{};
    EXPECT_FALSE(xi_pll_hdmi(0, &p));
    EXPECT_FALSE(xi_pll_hdmi(XI_HDMI_MIN_KHZ - 1, &p));
    EXPECT_FALSE(xi_pll_hdmi(XI_HDMI_MAX_KHZ + 1, &p));
    EXPECT_FALSE(xi_pll_hdmi(~0u, &p));
}

TEST(HdmiClock, NonsenseMakesNoClock) {
    xi_pll p{0, 0x3a5};
    EXPECT_EQ(xi_pll_hz(&p), 0u);  // not switched on
    p = {0x80400173, 3u << 2};
    EXPECT_EQ(xi_pll_hz(&p), 0u);  // no such P
    p = {0x80400173, 0x0a5};
    EXPECT_EQ(xi_pll_hz(&p), 0u);  // Q of nothing
}

// ── The DPLLs ──

struct Dplls : ::testing::Test {
    std::map<uint32_t, uint32_t> regs;
    uint64_t now = 0, on_at[4] = {};
    unsigned bad = 0, lock_us = 200;
    xi_hw hw{};

    static uint32_t ctl(unsigned id) {
        return id == 1 ? 0x46014 : id == 2 ? 0x46040 : 0x46060;
    }
    bool on(unsigned id) { return regs[ctl(id)] >> 31; }
    bool locked(unsigned id) {
        return on(id) && now >= on_at[id] + lock_us;
    }
    uint32_t read(uint32_t reg) {
        if (reg != 0x6c060) return regs[reg];
        uint32_t v = 1;  // DPLL 0
        for (unsigned id = 1; id <= 3; id++)
            if (locked(id)) v |= 1u << (id * 8);
        return v;
    }
    void write(uint32_t reg, uint32_t val) {
        uint32_t was = regs[reg];
        for (unsigned id = 1; id <= 3; id++) {
            if (reg == ctl(id) && !(was >> 31) && val >> 31) on_at[id] = now;
            // Its settings don't change under it.
            if ((reg == 0x6c040 + (id - 1) * 8 ||
                 reg == 0x6c044 + (id - 1) * 8) && on(id))
                bad++;
            if (reg == 0x6c058 && on(id) &&
                (was ^ val) & 0x3fu << (id * 6))
                bad++;
        }
        // The panel's: DPLL 0, and port A's clock.
        if (reg == 0x6c058 && (was ^ val) & 0x3f) bad++;
        if (reg == 0x6c05c && (was ^ val) & (7u | 1u << 15)) bad++;
        regs[reg] = val;
    }
    void SetUp() override {
        regs[0x6c058] = 1 | 1 << 1;
        regs[0x6c05c] = 1 | 0xfu << 16;  // B to E have no clock
        hw.arg = this;
        hw.rd = [](void* a, uint32_t r) { return ((Dplls*)a)->read(r); };
        hw.wr = [](void* a, uint32_t r, uint32_t v) {
            ((Dplls*)a)->write(r, v);
        };
        hw.delay_us = [](void* a, unsigned us) { ((Dplls*)a)->now += us; };
    }
};

TEST_F(Dplls, OneIsSetThenSwitchedOnThenFeedsItsPort) {
    xi_pll p{};
    ASSERT_TRUE(xi_pll_hdmi(148500, &p));
    ASSERT_TRUE(xi_pll_on(&hw, 1, &p));
    EXPECT_TRUE(locked(1));
    EXPECT_EQ(regs[0x6c040], p.cfgcr1);
    EXPECT_EQ(regs[0x6c044], p.cfgcr2);
    EXPECT_EQ(regs[0x6c058], 3u | 0x21u << 6);  // ours, for HDMI
    xi_pll_feed(&hw, 1, 1);
    EXPECT_EQ(regs[0x6c05c] >> 3 & 7, 3u);       // override, DPLL 1
    EXPECT_EQ(regs[0x6c05c] >> 16 & 0xf, 0xeu);  // only B has a clock
    xi_pll_unfeed(&hw, 1);
    EXPECT_EQ(regs[0x6c05c] >> 16 & 0xf, 0xfu);
    xi_pll_off(&hw, 1);
    EXPECT_FALSE(on(1));
    EXPECT_EQ(bad, 0u);
}

TEST_F(Dplls, TwoAndThreeHaveTheirOwn) {
    xi_pll a{}, b{};
    ASSERT_TRUE(xi_pll_hdmi(148500, &a) && xi_pll_hdmi(154000, &b));
    ASSERT_TRUE(xi_pll_on(&hw, 2, &a));
    ASSERT_TRUE(xi_pll_on(&hw, 3, &b));
    EXPECT_EQ(regs[0x6c048], a.cfgcr1);
    EXPECT_EQ(regs[0x6c054], b.cfgcr2);
    xi_pll_feed(&hw, 3, 2);
    EXPECT_EQ(regs[0x6c05c] >> 6 & 7, 7u);
    xi_pll_feed(&hw, 2, 2);  // and another one after it
    EXPECT_EQ(regs[0x6c05c] >> 6 & 7, 5u);
    EXPECT_EQ(bad, 0u);
}

TEST_F(Dplls, OneThatDoesNotLockIsOffAgain) {
    xi_pll p{};
    ASSERT_TRUE(xi_pll_hdmi(148500, &p));
    lock_us = 1000000;
    EXPECT_FALSE(xi_pll_on(&hw, 1, &p));
    EXPECT_FALSE(on(1));
    EXPECT_LT(now, 20000u);
    EXPECT_EQ(bad, 0u);
}

TEST_F(Dplls, OneInUseAndThePanelsAreLeftAlone) {
    xi_pll p{};
    ASSERT_TRUE(xi_pll_hdmi(148500, &p));
    regs[0x46014] = 1u << 31;
    auto before = regs;
    EXPECT_FALSE(xi_pll_on(&hw, 1, &p));
    EXPECT_FALSE(xi_pll_on(&hw, 0, &p));
    EXPECT_FALSE(xi_pll_on(&hw, 4, &p));
    xi_pll_off(&hw, 0);
    for (auto& [reg, val] : before) EXPECT_EQ(regs[reg], val) << reg;
    EXPECT_EQ(bad, 0u);
}

}  // namespace
