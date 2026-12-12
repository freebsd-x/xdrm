// xdrm_intel's watermark formulas, against numbers worked out by hand.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

extern "C" {
#include "../drivers/intel/xi_wm.h"
}

namespace {

// 1920x1080: a line of 2080 pixels at 138.5 MHz, 15.02 us.
xi_wm_plane panel(bool x = false, bool y = false) {
    xi_wm_plane p{};
    p.width = 1920;
    p.cpp = 4;
    p.htotal = 2080;
    p.pixel_khz = 138500;
    p.x_tiled = x;
    p.y_tiled = y;
    return p;
}

TEST(Watermarks, LatenciesMadeFitToUse) {
    uint16_t lat[8] = {0, 5, 3, 0, 9, 9, 9, 9};
    EXPECT_EQ(3u, xi_wm_adjust_latency(lat));
    // Never less than below; nothing after a 0; 2 for the read; 1 for big DIMMs.
    const uint16_t want[8] = {3, 8, 8, 0, 0, 0, 0, 0};
    for (int l = 0; l < 8; l++) EXPECT_EQ(want[l], lat[l]) << l;
    uint16_t known[8] = {2, 19, 19, 19, 19, 30, 40, 50};
    EXPECT_EQ(8u, xi_wm_adjust_latency(known));
    EXPECT_EQ(3u, known[0]) << "level 0 says how long: no read added";
    EXPECT_EQ(51u, known[7]);
}

TEST(Watermarks, Linear) {
    const uint16_t lat[8] = {3, 20, 0};
    xi_wm_level lv[8];
    const xi_wm_plane p = panel();
    ASSERT_EQ(2u, xi_wm_levels(&p, lat, 800, lv));
    // Level 0: 3 us read 3.25 blocks (shorter than a line: method 1); +1.
    EXPECT_TRUE(lv[0].enable);
    EXPECT_EQ(5u, lv[0].blocks);
    EXPECT_EQ(0u, lv[0].lines);
    // Level 1: 20 us: 21.64 blocks by bytes, 2 lines of 16 by lines: the
    // fewer; +1, +1 (wa 1126); 2 lines.
    EXPECT_EQ(24u, lv[1].blocks);
    EXPECT_EQ(2u, lv[1].lines);
    EXPECT_FALSE(lv[2].enable);
}

TEST(Watermarks, YTiles) {
    const uint16_t lat[8] = {3, 20, 0};
    xi_wm_level lv[8];
    const xi_wm_plane p = panel(false, true);
    ASSERT_EQ(2u, xi_wm_levels(&p, lat, 800, lv));
    // 8 rows of 15 blocks at least; past level 0 8 rows more.
    EXPECT_EQ(121u, lv[0].blocks);
    EXPECT_EQ(241u, lv[1].blocks);
    EXPECT_EQ(16u, lv[1].lines);
}

TEST(Watermarks, XTiles) {
    const uint16_t lat[8] = {3, 0};
    xi_wm_level lv[8];
    const xi_wm_plane p = panel(true, false);
    ASSERT_EQ(1u, xi_wm_levels(&p, lat, 800, lv));
    // 3 + 15 us: 19.48 blocks; no spare block per line for X; +1.
    EXPECT_EQ(21u, lv[0].blocks);
}

TEST(Watermarks, IpcAddsLatency) {
    const uint16_t lat[8] = {3, 0};
    xi_wm_level lv[8];
    xi_wm_plane p = panel();
    p.ipc = true;
    ASSERT_EQ(1u, xi_wm_levels(&p, lat, 800, lv));
    EXPECT_EQ(9u, lv[0].blocks) << "7 us: 7.57 blocks";
}

TEST(Watermarks, WhatDoesNotFitIsOff) {
    const uint16_t lat[8] = {3, 20, 30, 40, 0};
    xi_wm_level lv[8];
    const xi_wm_plane p = panel();
    EXPECT_EQ(1u, xi_wm_levels(&p, lat, 24, lv)) << "level 1 needs 24 and one to spare";
    EXPECT_TRUE(lv[0].enable);
    EXPECT_FALSE(lv[1].enable);
    EXPECT_FALSE(lv[2].enable) << "nor any deeper";
    EXPECT_EQ(0u, xi_wm_reg(&lv[1]));
    EXPECT_EQ(0u, xi_wm_levels(&p, lat, 5, lv));
    // More lines than the field holds: 400 us of Y tiles is 27 + 8.
    const uint16_t slow[8] = {3, 200, 400, 0};
    const xi_wm_plane y = panel(false, true);
    EXPECT_EQ(2u, xi_wm_levels(&y, slow, 900, lv));
    EXPECT_EQ(22u, lv[1].lines);
}

TEST(Watermarks, Register) {
    const xi_wm_level l{true, 241, 16};
    EXPECT_EQ(0x80000000u | 16u << 14 | 241u, xi_wm_reg(&l));
}

}  // namespace
