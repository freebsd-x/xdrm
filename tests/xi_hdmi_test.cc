// Lighting an HDMI monitor: what it is told, and the order of the steps, on
// a simulated pipe B and port that count what they must not see.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

extern "C" {
#include "../drivers/intel/xi_hdmi.h"
}

namespace {

drm_mode_modeinfo fullHd() {
    drm_mode_modeinfo m{};
    m.clock = 148500;
    m.hdisplay = 1920; m.hsync_start = 2008; m.hsync_end = 2052; m.htotal = 2200;
    m.vdisplay = 1080; m.vsync_start = 1084; m.vsync_end = 1089; m.vtotal = 1125;
    m.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC;
    return m;
}

// ── What it is told, and says ──

TEST(HdmiMessage, FullHdOnATelevision) {
    uint8_t b[XI_AVI_SIZE];
    auto m = fullHd();
    xi_hdmi_avi(&m, false, b);
    const uint8_t want[] = {0x82, 2, 13, 0x25, 0x12, 0x28, 0, 16};
    EXPECT_EQ(memcmp(b, want, sizeof want), 0);
    for (bool range : {false, true}) {
        xi_hdmi_avi(&m, range, b);
        unsigned sum = 0;
        for (uint8_t v : b) sum += v;
        EXPECT_EQ(sum & 0xff, 0u);
        EXPECT_EQ(b[6], range ? 8 : 0);
    }
}

TEST(HdmiMessage, AMonitorsOwnModeHasNoNumber) {
    uint8_t b[XI_AVI_SIZE];
    auto m = fullHd();
    m.clock = 154000; m.vdisplay = 1200; m.htotal = 2080; m.vtotal = 1235;
    xi_hdmi_avi(&m, false, b);
    EXPECT_EQ(b[7], 0);
    EXPECT_EQ(b[5], 0x08);  // 16:10 has no name either
    m.htotal = 0;
    xi_hdmi_avi(&m, false, b);
    EXPECT_EQ(b[7], 0);
}

std::vector<uint8_t> described(std::vector<uint8_t> blocks) {
    std::vector<uint8_t> e(256);
    e[128] = 2; e[129] = 3;
    e[130] = (uint8_t)(4 + blocks.size());
    std::copy(blocks.begin(), blocks.end(), e.begin() + 132);
    return e;
}

TEST(HdmiMonitor, ItsDescriptionSaysHdmiAndRange) {
    struct xi_hdmi_sink s{};
    auto e = described({0x41, 0x10, 0x65, 0x03, 0x0c, 0x00, 0x10, 0x00,
                        0xe2, 0x00, 0x40});
    xi_hdmi_sink(e.data(), e.size(), &s);
    EXPECT_TRUE(s.hdmi);
    EXPECT_TRUE(s.range);
    e = described({0x41, 0x10, 0x65, 0x03, 0x0c, 0x00, 0x10, 0x00});
    xi_hdmi_sink(e.data(), e.size(), &s);
    EXPECT_TRUE(s.hdmi);
    EXPECT_FALSE(s.range);
    xi_hdmi_sink(e.data(), 128, &s);  // the first block alone: DVI
    EXPECT_FALSE(s.hdmi);
}

TEST(HdmiMonitor, ASpoiledDescriptionIsReadNoFurtherThanItGoes) {
    struct xi_hdmi_sink s{};
    for (unsigned end = 0; end < 256; end++)
        for (unsigned head = 0; head < 256; head += 5) {
            auto e = described({});
            e[130] = (uint8_t)end;
            for (unsigned i = 132; i < 256; i++) e[i] = (uint8_t)head;
            xi_hdmi_sink(e.data(), e.size(), &s);
        }
    xi_hdmi_sink(nullptr, 0, &s);
    EXPECT_FALSE(s.hdmi);
}

// ── Its sound ──

// The TV's: its name, PCM and AC-3, front left and right, and HDMI's block.
std::vector<uint8_t> television() {
    auto e = described({0x26, 0x09, 0x7f, 0x07, 0x15, 0x07, 0x50,
                        0x83, 0x01, 0x00, 0x00,
                        0x65, 0x03, 0x0c, 0x00, 0x10, 0x00});
    const uint8_t name[18] = {0, 0, 0, 0xfc, 0, 'L', 'G', ' ', 'T', 'V', ' ',
                              'S', 'S', 'C', 'R', '2', 0x0a, ' '};
    std::copy(name, name + 18, e.begin() + 54 + 18);
    e[8] = 0x1e; e[9] = 0x6d; e[10] = 0x01; e[11] = 0x00;
    return e;
}

TEST(HdmiSound, TheTelevisionsNameSoundsAndSpeakers) {
    auto e = television();
    uint8_t eld[XI_ELD_MAX];
    ASSERT_EQ(xi_hdmi_eld(e.data(), e.size(), eld), 40u);
    EXPECT_EQ(eld[0], 2 << 3);             // version 2
    EXPECT_EQ(eld[2], 9);                  // 36 bytes after the header
    EXPECT_EQ(eld[4], 3 << 5 | 11);        // CTA-861 3, an 11 letter name
    EXPECT_EQ(eld[5], 2 << 4);             // two sounds, HDMI
    EXPECT_EQ(eld[7], 0x01);
    EXPECT_EQ(std::vector<uint8_t>(eld + 16, eld + 20), (std::vector<uint8_t>{0x1e, 0x6d, 0x01, 0x00}));
    EXPECT_EQ(std::string(reinterpret_cast<char*>(eld + 20), 11), "LG TV SSCR2");
    EXPECT_EQ(std::vector<uint8_t>(eld + 31, eld + 37), (std::vector<uint8_t>{0x09, 0x7f, 0x07, 0x15, 0x07, 0x50}));
    for (unsigned i = 37; i < XI_ELD_MAX; i++) EXPECT_EQ(eld[i], 0) << i;
    struct xi_hdmi_sink s{};
    xi_hdmi_sink(e.data(), e.size(), &s);
    EXPECT_TRUE(s.hdmi);
    EXPECT_EQ(s.eld_len, 40);
    EXPECT_EQ(0, std::memcmp(s.eld, eld, XI_ELD_MAX));
}

TEST(HdmiSound, BasicAudioAloneIsTwoChannels) {
    auto e = described({0x65, 0x03, 0x0c, 0x00, 0x10, 0x00});
    uint8_t eld[XI_ELD_MAX];
    EXPECT_EQ(xi_hdmi_eld(e.data(), e.size(), eld), 0u) << "it plays no sound";
    e[131] = 0x40;
    ASSERT_EQ(xi_hdmi_eld(e.data(), e.size(), eld), 24u);  // 4 + 19, in dwords
    EXPECT_EQ(eld[4] & 0x1f, 0);           // no name
    EXPECT_EQ(eld[5], 1 << 4);
    EXPECT_EQ(std::vector<uint8_t>(eld + 20, eld + 23), (std::vector<uint8_t>{0x09, 0x07, 0x07}));
    struct xi_hdmi_sink s{};
    auto dvi = described({0x26, 0x09, 0x7f, 0x07, 0x15, 0x07, 0x50});
    xi_hdmi_sink(dvi.data(), dvi.size(), &s);
    EXPECT_EQ(s.eld_len, 0) << "DVI carries no sound";
}

TEST(HdmiSound, ASpoiledDescriptionStaysInTheBuffer) {
    uint8_t eld[XI_ELD_MAX + 8];
    uint32_t seed = 1;
    for (int round = 0; round < 20000; round++) {
        std::vector<uint8_t> e(256 + (round % 3) * 128);
        for (auto& b : e) b = (uint8_t)((seed = seed * 1103515245 + 12345) >> 16);
        e[128] = 2; e[129] = (uint8_t)(round & 7);
        if (round & 1) e[54] = e[55] = e[56] = 0, e[57] = 0xfc;
        std::memset(eld + XI_ELD_MAX, 0xa5, 8);
        size_t n = xi_hdmi_eld(e.data(), e.size(), eld);
        ASSERT_LE(n, (size_t)XI_ELD_MAX);
        ASSERT_EQ(n % 4, 0u);
        if (n) ASSERT_EQ(n, 4u + eld[2] * 4u);
        for (int i = 0; i < 8; i++) ASSERT_EQ(eld[XI_ELD_MAX + i], 0xa5);
    }
    EXPECT_EQ(xi_hdmi_eld(nullptr, 0, eld), 0u);
}

// ── The port ──

struct HdmiPort : ::testing::Test {
    std::map<uint32_t, uint32_t> regs, start;
    uint64_t now = 0;
    std::string bad;  // the first thing done out of turn
    std::vector<uint32_t> eld;  // what the sound chip was told
    bool locks = true, runs = true, power = true, stops = true;
    xi_hw hw{};
    struct xi_hdmi h{1, 1, 1, 8, {true, false}};
    drm_mode_modeinfo m = fullHd();

    void wrong(const char* what) { if (bad.empty()) bad = what; }
    uint32_t wells() {
        uint32_t r = (regs[0x45400] | regs[0x45404]) & 0xaaaaaaaa;
        return power ? r >> 1 : 0;
    }
    bool pw2() { return wells() >> 30 & 1; }
    bool lanes() { return wells() >> 4 & 1; }
    bool pll() { return regs[0x46014] >> 31 && locks; }
    bool fed() {
        return pll() && (regs[0x6c05c] >> 3 & 7) == 3 &&
               !(regs[0x6c05c] >> 16 & 1);
    }
    bool clocked() { return fed() && regs[0x46144] == 2u << 29; }
    bool func() { return regs[0x61400] >> 31; }
    bool pipe() { return regs[0x71008] >> 31; }
    bool port() { return regs[0x64100] >> 31; }

    uint32_t read(uint32_t r) {
        switch (r) {
        case 0x45404: return (regs[r] & 0xaaaaaaaa) | wells();
        case 0x42000: return 0x8c000000u | (pw2() ? 1u << 25 : 0);
        case 0x6c060: return 1 | (pll() ? 1u << 8 : 0);
        case 0x71000: return runs && pipe() && clocked() ? now / 15 % 1125 : 0;
        case 0x71008: return regs[r] | (pipe() || !stops ? 1u << 30 : 0);
        case 0x64100: return regs[r] | (port() ? 0 : 1u << 7);
        }
        if (r >= 0x61000 && r < 0x62000 && !pw2()) wrong("read without power");
        return regs[r];
    }
    void write(uint32_t r, uint32_t v) {
        uint32_t was = regs[r];
        bool on = v >> 31, off = was >> 31 && !on;
        // What only the hardware sets can't be written.
        if (r == 0x45404) v &= 0xaaaaaaaa;
        if (r == 0x71008) v &= ~(1u << 30);
        if (r == 0x64100) v &= ~(1u << 7);
        regs[r] = v;
        if (r == 0x45404) {
            if (!pw2() && (pipe() || func())) wrong("the pipe lost its power");
            if (!lanes() && port()) wrong("the port lost its power");
        } else if (r == 0x46014) {
            if (off && (port() || pipe())) wrong("the clock went under it");
        } else if (r == 0x6c040 || r == 0x6c044 || r == 0x6c058) {
            if (pll()) wrong("the clock changed under it");
            if (r == 0x6c058 && (was ^ v) & 0x3f) wrong("the panel's clock");
        } else if (r == 0x6c05c) {
            if ((was ^ v) & (7u | 1u << 15)) wrong("the panel's clock");
            if (port()) wrong("the port's clock changed under it");
        } else if (r == 0x46144) {
            if (v && !fed()) wrong("the transcoder's clock before the port's");
            if (pipe()) wrong("the transcoder's clock changed under it");
        } else if (r == 0x61400) {
            if (on && (!clocked() || !regs[0x61000] || !regs[0x6100c]))
                wrong("the transcoder before its clock and timings");
            if (off && pipe()) wrong("the transcoder off before the pipe");
        } else if (r == 0x71008) {
            if (on && !func()) wrong("the pipe before the transcoder");
        } else if (r == 0x64100) {
            if (on && (!lanes() || !pipe() || regs[0x64ea8] == 0))
                wrong("the port before the pipe or its levels");
            if (off && (pipe() || func())) wrong("the port off first");
        } else if (r >= 0x61200 && r < 0x61240) {
            if (func()) wrong("the message with the transcoder on");
            if (r != 0x61200 && regs[0x61200]) wrong("the message as it's sent");
            if (r != 0x61200 && !clocked()) wrong("the message before the clock");
        } else if (r >= 0x61000 && r < 0x61030) {
            if (pipe() || func()) wrong("timings of a lit pipe");
            if (!pw2()) wrong("timings without power");
        } else if (r == 0x64ea8 || r == 0x64eac || r == 0x6c00c) {
            if (port()) wrong("levels of a lit port");
        } else if (r == 0x650c0) {
            if ((v & ~was) >> 6 & 1 && !(pipe() && port())) wrong("sound before the picture");
            if ((was & ~v) >> 6 & 1 && !pipe()) wrong("sound after the picture");
            if ((v & ~was) >> 4 & 1 && eld.empty()) wrong("the ELD good before it's written");
            if (v & ~0x50u) wrong("another transcoder's sound");
        } else if (r == 0x65900) {
            if (!pw2()) wrong("the sound clock's control without power");
            if (regs[0x650c0] >> 6 & 1) wrong("the sound clock's control with sound on");
        } else if (r == 0x651b4) {
            if (!(v & 0x3e0)) eld.clear();
        } else if (r == 0x65150) {
            if (regs[0x650c0] >> 4 & 1) wrong("the ELD written while it's good");
            eld.push_back(v);
        } else if (r != 0x65100 && r != 0x65128 &&
                   r != 0x71030 && r != 0x45274 && r != 0x420c0) {
            wrong("a register that isn't ours");
        }
    }
    void SetUp() override {
        regs[0x45400] = 2u << 0 | 2u << 2 | 2u << 28;  // the firmware's
        regs[0x6c058] = 3;
        regs[0x6c05c] = 1 | 0xfu << 16;
        regs[0x651b4] = 21u << 10;  // room for 84 bytes
        start = regs;
        hw.arg = this;
        hw.rd = [](void* a, uint32_t r) { return ((HdmiPort*)a)->read(r); };
        hw.wr = [](void* a, uint32_t r, uint32_t v) {
            ((HdmiPort*)a)->write(r, v);
        };
        hw.delay_us = [](void* a, unsigned us) { ((HdmiPort*)a)->now += us; };
    }
    // Nothing on, and the panel's as it was.
    void isDark() {
        EXPECT_EQ(bad, "");
        EXPECT_FALSE(pipe() || func() || port() || regs[0x46014] >> 31);
        EXPECT_EQ(regs[0x45404], 0u);
        EXPECT_EQ(regs[0x45400], start[0x45400]);
        EXPECT_EQ(regs[0x6c05c], start[0x6c05c] | (regs[0x6c05c] & 0x38));
        EXPECT_EQ(regs[0x61200], 0u);
        EXPECT_EQ(regs[0x650c0], 0u);
    }
};

TEST_F(HdmiPort, SoundComesOnAfterThePictureAndGoesBefore) {
    auto e = television();
    xi_hdmi_sink(e.data(), e.size(), &h.sink);
    ASSERT_EQ(h.sink.eld_len, 40);
    for (int i = 0; i < 2; i++) {
        ASSERT_EQ(xi_hdmi_on(&hw, &h, &m), nullptr);
        EXPECT_EQ(bad, "");
        EXPECT_EQ(regs[0x650c0], 0x50u);            // transcoder B: on, ELD good
        ASSERT_EQ(eld.size(), 10u);
        for (unsigned j = 0; j < 10; j++) {
            uint32_t want = 0;
            std::memcpy(&want, h.sink.eld + 4 * j, 4);
            EXPECT_EQ(eld[j], want) << j;
        }
        EXPECT_EQ(regs[0x65100] >> 16 & 0xf, i == 0 ? 9u : 7u);  // 148.5, 74.25 MHz's
        EXPECT_FALSE(regs[0x65100] >> 28 & 1);      // N worked out by it
        EXPECT_TRUE(xi_hdmi_off(&hw, &h));
        isDark();
        m.clock = 74250;
    }
    // Above 148.5 MHz: the default.
    m.clock = 297000; m.hdisplay = 3840; m.hsync_start = 4016; m.hsync_end = 4104; m.htotal = 4400;
    m.vdisplay = 2160; m.vsync_start = 2168; m.vsync_end = 2178; m.vtotal = 2250;
    if (xi_hdmi_on(&hw, &h, &m) == nullptr) {
        EXPECT_EQ(regs[0x65100] >> 16 & 0xf, 1u);
        EXPECT_TRUE(xi_hdmi_off(&hw, &h));
    }
    isDark();
}

TEST_F(HdmiPort, TheSoundClocksControlIsPutBack) {
    // Power well 2's: lost while it was off (deep sleep, the panel alone). The firmware's value
    // goes back before the sound is on; unknown (0), it's left as it is.
    auto e = television();
    xi_hdmi_sink(e.data(), e.size(), &h.sink);
    h.aud_freq = 0x0bc8u;
    regs[0x65900] = 0;                                   // (as after power well 2 was off)
    ASSERT_EQ(xi_hdmi_on(&hw, &h, &m), nullptr);
    EXPECT_EQ(bad, "");
    EXPECT_EQ(regs[0x65900], 0x0bc8u);
    EXPECT_EQ(regs[0x650c0], 0x50u);
    EXPECT_TRUE(xi_hdmi_off(&hw, &h));
    isDark();
    h.aud_freq = 0;
    regs[0x65900] = 0x1234u;
    ASSERT_EQ(xi_hdmi_on(&hw, &h, &m), nullptr);
    EXPECT_EQ(regs[0x65900], 0x1234u) << "written though unknown";
    EXPECT_TRUE(xi_hdmi_off(&hw, &h));
}

TEST_F(HdmiPort, NoSoundForAMonitorThatPlaysNone) {
    ASSERT_EQ(xi_hdmi_on(&hw, &h, &m), nullptr);
    EXPECT_EQ(regs[0x650c0], 0u);
    EXPECT_TRUE(eld.empty());
    EXPECT_TRUE(xi_hdmi_off(&hw, &h));
    isDark();
}

TEST_F(HdmiPort, LightsFullHd) {
    ASSERT_EQ(xi_hdmi_on(&hw, &h, &m), nullptr);
    EXPECT_EQ(bad, "");
    EXPECT_TRUE(port() && pipe() && clocked());
    EXPECT_EQ(regs[0x61000], 2199u << 16 | 1919);
    EXPECT_EQ(regs[0x61004], 2199u << 16 | 1919);
    EXPECT_EQ(regs[0x61008], 2051u << 16 | 2007);
    EXPECT_EQ(regs[0x6100c], 1124u << 16 | 1079);
    EXPECT_EQ(regs[0x61010], 1124u << 16 | 1079);
    EXPECT_EQ(regs[0x61014], 1088u << 16 | 1083);
    EXPECT_EQ(regs[0x6101c], 1919u << 16 | 1079);
    EXPECT_EQ(regs[0x45274], 119u);
    // DDI B, HDMI, 8 bits, both syncs high.
    EXPECT_EQ(regs[0x61400], 1u << 31 | 1u << 28 | 3u << 16);
    // The firmware's level 8, with its boost.
    EXPECT_EQ(regs[0x64ea8], 0x80003015u);
    EXPECT_EQ(regs[0x64eac], 0xcdu);
    EXPECT_EQ(regs[0x6c00c], 1u << 11);
    EXPECT_EQ(regs[0x420c0], 0u);
    // The message: header, a byte of the hardware's, checksum on.
    EXPECT_EQ(regs[0x61220], 0x000d0282u);
    EXPECT_EQ(regs[0x61224], 0x00281225u);
    EXPECT_EQ(regs[0x61228], 0x00000010u);
    EXPECT_EQ(regs[0x61200], 1u << 12);
    EXPECT_TRUE(xi_hdmi_off(&hw, &h));
    isDark();
}

TEST_F(HdmiPort, AgainAndInAnotherMode) {
    for (int i = 0; i < 3; i++) {
        ASSERT_EQ(xi_hdmi_on(&hw, &h, &m), nullptr);
        ASSERT_TRUE(xi_hdmi_off(&hw, &h));
        isDark();
        m.clock = 74250;
    }
}

TEST_F(HdmiPort, DviGetsNoMessage) {
    h.sink.hdmi = false;
    h.level = -1;
    ASSERT_EQ(xi_hdmi_on(&hw, &h, &m), nullptr);
    EXPECT_EQ(regs[0x61400] >> 24 & 7, 1u);
    EXPECT_EQ(regs[0x61200], 0u);
    EXPECT_EQ(regs[0x64ea8], 0x80003015u);  // the usual level
    EXPECT_TRUE(xi_hdmi_off(&hw, &h));
    isDark();
}

TEST_F(HdmiPort, WhatFailsLeavesItDark) {
    locks = false;
    EXPECT_NE(xi_hdmi_on(&hw, &h, &m), nullptr);
    isDark();
    locks = true;
    runs = false;
    EXPECT_NE(xi_hdmi_on(&hw, &h, &m), nullptr);
    isDark();
    runs = true;
    power = false;
    EXPECT_NE(xi_hdmi_on(&hw, &h, &m), nullptr);
    isDark();
    power = true;
    EXPECT_EQ(xi_hdmi_on(&hw, &h, &m), nullptr);
}

TEST_F(HdmiPort, OneThatDoesNotStopIsToldAndLeftWithoutWaitingForEver) {
    ASSERT_EQ(xi_hdmi_on(&hw, &h, &m), nullptr);
    stops = false;
    now = 0;
    EXPECT_FALSE(xi_hdmi_off(&hw, &h));
    EXPECT_LT(now, 300000u);
}

TEST_F(HdmiPort, APipeInUseIsLeftAlone) {
    ASSERT_EQ(xi_hdmi_on(&hw, &h, &m), nullptr);
    auto before = regs;
    EXPECT_NE(xi_hdmi_on(&hw, &h, &m), nullptr);
    EXPECT_EQ(regs, before);
}

TEST_F(HdmiPort, ModesThatCannotBeTouchNothing) {
    auto refused = [&](auto change) {
        auto k = fullHd();
        change(k);
        EXPECT_NE(xi_hdmi_on(&hw, &h, &k), nullptr);
        EXPECT_EQ(regs, start);
    };
    refused([](auto& k) { k.flags |= DRM_MODE_FLAG_INTERLACE; });
    refused([](auto& k) { k.clock = 594000; });
    refused([](auto& k) { k.clock = 0; });
    refused([](auto& k) { k.htotal = 0; });
    refused([](auto& k) { k.hsync_end = k.hsync_start; });
    refused([](auto& k) { k.vsync_start = 1000; });
    refused([](auto& k) { k.vtotal = k.vsync_end - 1; });
    refused([](auto& k) { k.hdisplay = 0; });
    h.pipe = 0;  // the panel's
    EXPECT_NE(xi_hdmi_on(&hw, &h, &m), nullptr);
    EXPECT_EQ(regs, start);
}

}  // namespace
