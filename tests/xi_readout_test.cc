// xdrm_intel's firmware-state readout against fake registers.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <map>
#include <set>

#include "xi_readout.h"

namespace {

struct Regs {
    std::map<uint32_t, uint32_t> v;
    std::set<uint32_t> read;
    static uint32_t rd(void* self, uint32_t reg) {
        auto* r = static_cast<Regs*>(self);
        r->read.insert(reg);
        auto it = r->v.find(reg);
        return it == r->v.end() ? 0 : it->second;
    }
    xi_state readout() {
        xi_state st;
        read.clear();
        xi_readout(rd, this, &st);
        return st;
    }
};

// 1920x1080 eDP panel on pipe A, 2 lanes at 2.7 GHz, 138.5 MHz dot clock.
// Literal offsets on purpose: they check xi_regs.h's arithmetic.
Regs edpPanel() {
    Regs r;
    r.v[0x45404] = 1u << 28;                         // power well 1 only
    r.v[0x6f400] = 0x80000000 | (2 << 24) | (2 << 20) | (1 << 1);
    r.v[0x7f008] = 0xc0000000;
    r.v[0x6f000] = (2079u << 16) | 1919;
    r.v[0x6f008] = (1999u << 16) | 1967;
    r.v[0x6f00c] = (1109u << 16) | 1079;
    r.v[0x6f014] = (1087u << 16) | 1082;
    r.v[0x6f040] = 138500;
    r.v[0x6f044] = 270000;
    r.v[0x6c05c] = 1;                                // DDI A <- DPLL 0
    r.v[0x6c058] = 1 | (1 << 1);                     // 1350 -> 270 MHz symbols
    r.v[0x6001c] = (1919u << 16) | 1079;
    r.v[0x70180] = 0x80000000 | (4u << 24);
    r.v[0x70188] = 1920 * 4 / 64;
    r.v[0x70190] = (1079u << 16) | 1919;
    r.v[0x7019c] = 0x00040000;
    return r;
}

TEST(XiReadout, EdpPanelOnPipeA) {
    Regs r = edpPanel();
    xi_state st = r.readout();
    const xi_pipe& p = st.pipe[0];
    ASSERT_TRUE(p.active);
    EXPECT_EQ(unsigned(XI_TRANS_EDP), p.trans);
    EXPECT_EQ(0u, p.port);
    EXPECT_EQ(2u, p.lanes);
    EXPECT_EQ(6u, p.bpc);
    EXPECT_EQ(1920u, p.hdisplay);
    EXPECT_EQ(1968u, p.hsync_start);
    EXPECT_EQ(2000u, p.hsync_end);
    EXPECT_EQ(2080u, p.htotal);
    EXPECT_EQ(1080u, p.vdisplay);
    EXPECT_EQ(1083u, p.vsync_start);
    EXPECT_EQ(1088u, p.vsync_end);
    EXPECT_EQ(1110u, p.vtotal);
    EXPECT_EQ(1920u, p.src_w);
    EXPECT_EQ(1080u, p.src_h);
    EXPECT_EQ(270000u, p.link_khz);
    EXPECT_EQ(138500u, p.dotclock_khz);
    EXPECT_EQ(59987u, p.refresh_mhz);
    EXPECT_EQ(0x40000u, p.ggtt);
    EXPECT_EQ(7680u, p.stride);
    EXPECT_EQ(nullptr, xi_takeover_blocker(&p));
}

// Touching a pipe without power hangs or faults the register bus.
TEST(XiReadout, UnpoweredPipesAreNotRead) {
    Regs r = edpPanel();
    r.readout();
    for (uint32_t reg : r.read) {
        EXPECT_FALSE(reg >= 0x61000 && reg < 0x63000) << std::hex << reg;
        EXPECT_FALSE(reg >= 0x71000 && reg < 0x73000) << std::hex << reg;
        EXPECT_NE(0x60400u, reg);  // transcoder A: power well 2 as well
    }
    // eDP fed from pipe B, but no power there: not believed.
    r.v[0x6f400] |= 5 << 12;
    xi_state st = r.readout();
    EXPECT_FALSE(st.pipe[0].active);
    EXPECT_FALSE(st.pipe[1].active);
}

TEST(XiReadout, SecondScreenOnPipeB) {
    Regs r = edpPanel();
    r.v[0x45404] = (1u << 28) | (1u << 30);
    r.v[0x61400] = 0x80000000 | (1u << 28);          // HDMI on DDI B
    r.v[0x71008] = 0xc0000000;
    r.v[0x61000] = (2199u << 16) | 1919;
    r.v[0x6100c] = (1124u << 16) | 1079;
    r.v[0x6101c] = (1919u << 16) | 1079;
    xi_state st = r.readout();
    EXPECT_TRUE(st.pipe[0].active);
    ASSERT_TRUE(st.pipe[1].active);
    EXPECT_EQ(1u, st.pipe[1].trans);
    EXPECT_EQ(1u, st.pipe[1].port);
    EXPECT_EQ(2200u, st.pipe[1].htotal);
    EXPECT_FALSE(st.pipe[2].active);
    EXPECT_STREQ("unknown pixel clock", xi_takeover_blocker(&st.pipe[1]));
}

TEST(XiReadout, TakeoverIsRefusedWhenThePictureIsUnusual) {
    auto why = [](uint32_t reg, uint32_t val) -> std::string {
        Regs r = edpPanel();
        r.v[reg] = val;
        xi_state st = r.readout();
        const char* s = xi_takeover_blocker(&st.pipe[0]);
        return s ? s : "";
    };
    EXPECT_EQ("the pipe is off", why(0x7f008, 0));
    EXPECT_EQ("interlaced mode", why(0x7f008, 0xc0000000 | (3 << 21)));
    EXPECT_EQ("the picture is scaled to the panel",
              why(0x6001c, (1023u << 16) | 767));
    EXPECT_EQ("unknown pixel clock", why(0x6f044, 0));
    EXPECT_EQ("the primary plane is off", why(0x70180, 4u << 24));
    EXPECT_EQ("the primary plane does not cover the screen",
              why(0x70190, (767u << 16) | 1023));
    EXPECT_EQ("tiled framebuffer",
              why(0x70180, 0x80000000 | (4u << 24) | (1 << 10)));
    EXPECT_EQ("rotated framebuffer", why(0x70180, 0x80000000 | (4u << 24) | 2));
    EXPECT_EQ("another plane is on", why(0x70280, 0x80000000));
    EXPECT_EQ("a scaler is on", why(0x68280, 0x80000000));
    EXPECT_EQ("panel self-refresh is on", why(0x6f800, 0x80000000));
    EXPECT_EQ("framebuffer compression is on", why(0x43208, 0x80000000));
    EXPECT_EQ("framebuffer is not 32-bit RGB",
              why(0x70180, 0x80000000 | (14u << 24)));
}

// What the firmware of the first laptop sets up (2026-12-10, xi_dump).
TEST(XiReadout, ALaptopWhoseFirmwareScales) {
    Regs r;
    r.v = {
        {0x45404, 0x50000005}, {0x6f400, 0x82000002},
        {0x7f008, 0xc0000000}, {0x6f000, 0x0837077f},
        {0x6f008, 0x079f078f}, {0x6f00c, 0x045b0437},
        {0x6f014, 0x0448043a}, {0x6001c, 0x031f0257},
        {0x6c05c, 0x00a70001}, {0x6c058, 0x00000003},
        {0x6f040, 0x00042d82}, {0x6f044, 0x00080000},
        {0x70180, 0x84000000}, {0x7019c, 0x00000000},
        {0x70190, 0x0257031f}, {0x70188, 0x00000032},
        {0x70080, 0x00000000}, {0x70280, 0x00000000},
        {0x70380, 0x00000000}, {0x68180, 0x90800000},
        {0x68280, 0x00000000}, {0x6f800, 0x00100001},
        {0x6f900, 0x00002811}, {0x43208, 0x00000000},
        {0x61400, 0x00030000}, {0x62400, 0x00030000},
        {0xc7200, 0x80000008}, {0xc7204, 0x00000007},
        {0xc7208, 0x00000000}, {0xc720c, 0x01f40000},
        {0xc7210, 0x0004af06}, {0xc8250, 0x80000000},
        {0xc8254, 0x1d4c1d4c}, {0xc8258, 0x000000fd},
        {0xc2014, 0x00000004}, {0x64000, 0x84000003},
        {0x64010, 0x0410023f}, {0x7027c, 0x01bd0000},
        {0x7017c, 0x00000000}, {0x70240, 0x80004004},
        {0x70244, 0x00004007}, {0x70248, 0x00004007},
        {0x7024c, 0x00004007}, {0x70250, 0x00004007},
        {0x70254, 0x00004007}, {0x70258, 0x00004007},
        {0x7025c, 0x00004007}, {0x70268, 0x00004007},
        {0x70000, 0x000001bf}, {0x70040, 0x000009dc},

    };
    xi_state st = r.readout();
    const xi_pipe& p = st.pipe[0];
    ASSERT_TRUE(p.active);
    EXPECT_EQ(1920u, p.hdisplay);
    EXPECT_EQ(1080u, p.vdisplay);
    EXPECT_EQ(800u, p.src_w);
    EXPECT_EQ(600u, p.src_h);
    EXPECT_EQ(60049u, p.refresh_mhz);
    EXPECT_TRUE(p.fit);
    EXPECT_FALSE(p.psr);
    EXPECT_FALSE(st.pipe[1].active || st.pipe[2].active);
    EXPECT_STREQ("", xi_takeover_blocker(&p) ? xi_takeover_blocker(&p) : "");
}

TEST(XiReadout, AllOffAndAllOnesSurvive) {
    Regs none;
    xi_state st = none.readout();
    for (auto& p : st.pipe) EXPECT_FALSE(p.active);
    // A dead PCI device reads as all ones: nothing to take over.
    xi_readout([](void*, uint32_t) { return 0xffffffffu; }, nullptr, &st);
    for (auto& p : st.pipe) EXPECT_NE(nullptr, xi_takeover_blocker(&p));
}

}  // namespace
