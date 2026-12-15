// xdrm_radeon's firmware-state readout against fake registers.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <map>
#include <set>
#include <string>

#include "xr_readout.h"

namespace {

struct Regs {
    std::map<uint32_t, uint32_t> v;
    std::set<uint32_t> read;
    uint32_t missing = 0;
    static uint32_t rd(void* self, uint32_t reg) {
        auto* r = static_cast<Regs*>(self);
        r->read.insert(reg);
        auto it = r->v.find(reg);
        return it == r->v.end() ? r->missing : it->second;
    }
    xr_state readout() {
        xr_state st;
        read.clear();
        xr_readout(rd, this, &st);
        return st;
    }
    std::string blocker(unsigned c = 0) {
        xr_state st = readout();
        const char* why = xr_takeover_blocker(&st.crtc[c]);
        return why ? why : "";
    }
};

// 1920x1080 on CRTC 0 through a 4-lane DisplayPort panel. Made up, not read
// from a machine. Literal offsets on purpose: they check xr_regs.h.
Regs panel() {
    Regs r;
    r.v[0x5428] = 512;                          // MB
    r.v[0x2024] = 0x001f0000;                   // 0 - 0x1fffffff
    r.v[0x6e70] = 0x00010001;
    r.v[0x6e00] = 2199;
    r.v[0x6e04] = (192u << 16) | 2112;          // sync 44, back porch 148
    r.v[0x6e08] = 44u << 16;
    r.v[0x6e1c] = 1124;
    r.v[0x6e34] = (41u << 16) | 1121;           // sync 5, back porch 36
    r.v[0x6e38] = 5u << 16;
    r.v[0x6e3c] = 1;
    r.v[0x6d74] = (1920u << 16) | 1080;
    r.v[0x6800] = 1;
    r.v[0x6804] = (1u << 20) | 2;               // linear, 8888
    r.v[0x6810] = 0x00100000;
    r.v[0x6818] = 1920;
    r.v[0x6834] = 1920;
    r.v[0x6838] = 1080;
    r.v[0x7c00] = 1u << 24;                     // DIG 1 <- CRTC 0
    r.v[0x10940] = 2u << 8;                     // link 2 <- DIG 1, DP
    r.v[0x10944] = 0x101;
    r.v[0x7f08] = 3;
    r.v[0x7f04] = 1u << 24;
    return r;
}

TEST(XrReadout, PanelOnCrtc0) {
    Regs r = panel();
    xr_state st = r.readout();
    EXPECT_TRUE(st.posted);
    EXPECT_EQ(512u, st.vram_mb);
    EXPECT_EQ(0x1fffffffu, st.vram_end);
    const xr_crtc& c = st.crtc[0];
    ASSERT_TRUE(c.active);
    EXPECT_EQ(1920u, c.hdisplay);
    EXPECT_EQ(2008u, c.hsync_start);
    EXPECT_EQ(2052u, c.hsync_end);
    EXPECT_EQ(2200u, c.htotal);
    EXPECT_EQ(1080u, c.vdisplay);
    EXPECT_EQ(1084u, c.vsync_start);
    EXPECT_EQ(1089u, c.vsync_end);
    EXPECT_EQ(1125u, c.vtotal);
    EXPECT_FALSE(c.hsync_neg);
    EXPECT_TRUE(c.vsync_neg);
    EXPECT_EQ(0x100000u, c.vram_off);
    EXPECT_EQ(1920u, c.pitch);
    EXPECT_EQ(1, c.fe);
    EXPECT_EQ(2, c.be);
    EXPECT_EQ(unsigned(XR_MODE_DP), c.mode);
    EXPECT_EQ(4u, c.lanes);
    EXPECT_EQ(8u, c.bpc);
    EXPECT_EQ(nullptr, xr_takeover_blocker(&c));
    for (unsigned i = 1; i < XR_CRTCS; i++) EXPECT_FALSE(st.crtc[i].active);
}

// What Apple's firmware left on an iMac12,1 (HD 6770M, 1002:6740), from
// tools/xr_dump. The mode is VESA's reduced-blanking 1920x1080 at 138.5 MHz.
TEST(XrReadout, ImacFirmware) {
    Regs r;
    r.v = {
        {0x05428, 0x00000200},
        {0x02024, 0x001f0000},
        {0x06e70, 0x10213101},
        {0x06e00, 0x0000081f},
        {0x06e04, 0x007007f0},
        {0x06e08, 0x00200000},
        {0x06e1c, 0x00000456},
        {0x06e34, 0x001c0454},
        {0x06e38, 0x00050000},
        {0x06e3c, 0x00000001},
        {0x06d74, 0x07800438},
        {0x06998, 0x04000010},
        {0x06800, 0x00000001},
        {0x06804, 0x0010800a},
        {0x06810, 0x00010000},
        {0x06818, 0x00000780},
        {0x06834, 0x00000780},
        {0x06838, 0x00000438},
        {0x12000, 0x01000000},
        {0x07140, 0x00010000},
        {0x07d40, 0x00010000},
        {0x10940, 0x00010000},
        {0x11540, 0x00010000},
        {0x12140, 0x20001000},
        {0x12144, 0x00000101},
        {0x12308, 0x00000001},
        {0x12304, 0x02000000},
        {0x07a70, 0x00400310},
        {0x10670, 0x00400310},
        {0x11270, 0x00400310},
        {0x11e70, 0x00400310},
        {0x12a70, 0x00400310},
        {0x0647c, 0x00000101},
        {0x06480, 0x0f400000},
        {0x01724, 0x00040000},
        {0x0172c, 0x00004e00},
        {0x01734, 0x00030000},
    };
    xr_state st = r.readout();
    EXPECT_EQ(512u, st.vram_mb);
    const xr_crtc& c = st.crtc[0];
    ASSERT_TRUE(c.active);
    EXPECT_EQ(1920u, c.hdisplay);
    EXPECT_EQ(1968u, c.hsync_start);
    EXPECT_EQ(2000u, c.hsync_end);
    EXPECT_EQ(2080u, c.htotal);
    EXPECT_EQ(1080u, c.vdisplay);
    EXPECT_EQ(1083u, c.vsync_start);
    EXPECT_EQ(1088u, c.vsync_end);
    EXPECT_EQ(1111u, c.vtotal);
    EXPECT_FALSE(c.hsync_neg);
    EXPECT_TRUE(c.vsync_neg);
    EXPECT_EQ(0x10000u, c.vram_off);
    EXPECT_EQ(1920u, c.pitch);
    EXPECT_EQ(4, c.fe);
    EXPECT_EQ(4, c.be);
    EXPECT_EQ(unsigned(XR_MODE_DP), c.mode);
    EXPECT_EQ(2u, c.lanes);
    EXPECT_EQ(10u, c.bpc);
    EXPECT_EQ(nullptr, xr_takeover_blocker(&c));
    for (unsigned i = 1; i < XR_CRTCS; i++) EXPECT_FALSE(st.crtc[i].active);
}

// Offsets of every block, against the list in Linux's evergreen_reg.h.
TEST(XrReadout, BlockOffsets) {
    const uint32_t grph[] = {0x6800, 0x7400, 0x10000, 0x10c00, 0x11800, 0x12400};
    const uint32_t crtc[] = {0x6e70, 0x7a70, 0x10670, 0x11270, 0x11e70, 0x12a70};
    const uint32_t dig[] = {0x7000, 0x7c00, 0x10800, 0x11400, 0x12000, 0x12c00};
    for (unsigned i = 0; i < 6; i++) {
        EXPECT_EQ(grph[i], XR_GRPH_ENABLE(i));
        EXPECT_EQ(crtc[i], XR_CRTC_CONTROL(i));
        EXPECT_EQ(dig[i], XR_DIG_FE_CNTL(i));
    }
}

TEST(XrReadout, StaysInsideTheBar) {
    Regs r = panel();
    for (uint32_t c : {0x7a70, 0x10670, 0x11270, 0x11e70, 0x12a70}) r.v[c] = 1;
    r.readout();
    for (uint32_t reg : r.read) {
        EXPECT_LT(reg, XR_MMIO_SIZE);
        EXPECT_EQ(0u, reg % 4);
    }
}

// A card that is off reads as all ones, one never set up as no memory:
// nothing else is read, and nothing is believed.
TEST(XrReadout, CardOffOrNotSetUp) {
    for (uint32_t v : {0xffffffffu, 0u}) {
        Regs r;
        r.missing = v;
        xr_state st = r.readout();
        EXPECT_FALSE(st.posted);
        EXPECT_EQ(1u, r.read.size());
        for (const xr_crtc& c : st.crtc) EXPECT_FALSE(c.active);
    }
}

TEST(XrReadout, LastCrtcWithLvds) {
    Regs r = panel();
    r.v[0x6e70] = 0;
    r.v[0x12a70] = 1;                           // CRTC 5
    r.v[0x3ec] = 1;                             // D6VGA
    r.v[0x7000] = (1u << 24) | 5;
    r.v[0x7140] = (1u << 16) | (1u << 8);
    r.v[0x7144] = 1;
    xr_state st = r.readout();
    EXPECT_FALSE(st.crtc[0].active);
    ASSERT_TRUE(st.crtc[5].active);
    EXPECT_TRUE(st.crtc[5].vga);
    EXPECT_EQ(0, st.crtc[5].fe);
    EXPECT_EQ(0, st.crtc[5].be);
    EXPECT_EQ(unsigned(XR_MODE_LVDS), st.crtc[5].mode);
    EXPECT_EQ(0u, st.crtc[5].lanes);
}

TEST(XrReadout, VramNotAtZero) {
    Regs r = panel();
    r.v[0x2024] = 0x011f0100;                   // from 0x1_0000_0000
    EXPECT_EQ("framebuffer is not in video memory", r.blocker());
    r.v[0x681c] = 1;
    xr_state st = r.readout();
    EXPECT_EQ(0x100100000u, st.crtc[0].surface);
    EXPECT_EQ(0x100000u, st.crtc[0].vram_off);
    EXPECT_EQ("", r.blocker());
}

TEST(XrReadout, WhatStopsATakeover) {
    const struct { uint32_t reg, val; const char* why; } t[] = {
        {0x6e70, 0, "the CRTC is off"},
        {0x6e74, 0x100, "the CRTC shows black"},
        {0x330, 1, "the VGA core drives the screen"},
        {0x6e78, 1, "interlaced mode"},
        {0x6e04, 0, "the timings make no sense"},
        {0x6800, 0, "the picture is off"},
        {0x6d74, (1280u << 16) | 720, "the picture is scaled or moved"},
        {0x6818, 1280, "the picture does not cover the screen"},
        {0x6804, (4u << 20) | 2, "tiled framebuffer"},
        {0x6804, (1u << 20) | 1, "framebuffer is not 32-bit RGB"},
        {0x680c, 2, "framebuffer bytes are swapped"},
        {0x6870, 1, "the overlay is on"},
    };
    for (const auto& e : t) {
        Regs r = panel();
        r.v[e.reg] = e.val;
        EXPECT_EQ(e.why, r.blocker()) << std::hex << e.reg;
    }
}

TEST(XrReadout, SupportedDevices) {
    EXPECT_TRUE(xr_supported(0x1002, 0x6740));   // HD 6730M/6770M
    EXPECT_FALSE(xr_supported(0x1002, 0x6760));  // Caicos: four CRTCs
    EXPECT_FALSE(xr_supported(0x1002, 0x7310));
    EXPECT_FALSE(xr_supported(0x8086, 0x6740));
}

}  // namespace
