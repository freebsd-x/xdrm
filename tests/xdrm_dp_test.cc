// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
//
// xdrm_dp on its own, against a made-up panel: the AUX messages, the
// panel's registers and EDID, and link training, as any driver gets them.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

extern "C" {
#include "xdrm/xdrm_dp.h"
}

namespace {

// A panel at the other end of the AUX channel.
struct Panel {
    uint8_t dpcd[0x3000] = {};
    uint8_t edid[256] = {};
    unsigned edid_at = 0;
    unsigned defers = 0;      // so many asks answered "again" first
    bool nack = false;        // answers "no"
    bool silent = false;      // answers nothing
    unsigned messages = 0;
    // Writes to this register taken so many times, then refused.
    unsigned refuse_reg = ~0u, refuse_after = 0;
    std::vector<std::pair<unsigned, uint8_t>> writes;  // register, first byte
    // What it takes to read every lane: the swing for the clock, the
    // pre-emphasis for the symbols. (A swing above 3 is never enough.)
    unsigned need_v = 0, need_p = 0;
    bool no_symbols = false;  // the clock, but never the symbols
    int wish_v = -1, wish_p = -1;  // asks for these, not what it needs
    std::vector<uint8_t> pattern_regs;  // what 0x102 was set to, in turn
    unsigned most_v = 0, most_p = 0;    // the most it was ever sent
    // The source's side, as it was told.
    std::vector<unsigned> patterns;
    unsigned v = 99, p = 99;
    std::string log;
    // Each step in order: "P1" a source pattern, "L2/1" a level, "D102" a
    // write to the panel's register.
    std::vector<std::string> steps;

    unsigned lanes() const { return dpcd[0x101] & 0x1f; }
    // What the panel's lanes see, for 0x202-0x207.
    void status() {
        const unsigned pat = dpcd[0x102] & 3;
        const uint8_t set = dpcd[0x103];
        const bool cr = (set & 3) >= need_v && need_v <= 3 && pat != 0;
        const bool eq = cr && (pat == 2 || pat == 3) && (set >> 3 & 3) >= need_p && !no_symbols;
        uint8_t lane = (cr ? 1 : 0) | (eq ? 6 : 0);
        memset(dpcd + 0x202, 0, 6);
        for (unsigned i = 0; i < lanes(); i++) dpcd[0x202 + i / 2] |= lane << (i % 2 * 4);
        dpcd[0x204] = eq ? 1 : 0;
        const unsigned wv = wish_v >= 0 ? unsigned(wish_v) : need_v > 3 ? 3 : need_v;
        const unsigned wp = wish_p >= 0 ? unsigned(wish_p) : need_p;
        const uint8_t wish = uint8_t(wv | wp << 2);
        dpcd[0x206] = dpcd[0x207] = wish | wish << 4;
    }

    unsigned exchange(const uint8_t* msg, unsigned len, uint8_t* answer) {
        messages++;
        if (silent) return 0;
        if (defers > 0) {
            defers--;
            answer[0] = 0x20;
            return 1;
        }
        if (nack) {
            answer[0] = 0x10;
            return 1;
        }
        const unsigned cmd = msg[0] >> 4;
        const unsigned addr = (msg[0] & 0xfu) << 16 | msg[1] << 8 | msg[2];
        const unsigned n = len > 3 ? msg[3] + 1u : 0;
        answer[0] = 0;
        if (cmd == 0x9) {  // DPCD read
            status();
            memcpy(answer + 1, dpcd + addr, n);
            return 1 + n;
        }
        if (cmd == 0x8) {  // DPCD write
            if (addr == refuse_reg && refuse_after-- == 0) {
                answer[0] = 0x10;
                return 1;
            }
            memcpy(dpcd + addr, msg + 4, n);
            writes.push_back({addr, msg[4]});
            if (addr == 0x102) pattern_regs.push_back(dpcd[0x102]);
            char s[16];
            snprintf(s, sizeof(s), "D%x", addr);
            steps.push_back(s);
            return 1;
        }
        if (addr == 0x50 && (cmd & 3) == 0 && n == 1) edid_at = msg[4];  // I2C write
        if (addr == 0x50 && (cmd & 3) == 1 && n > 0) {                    // I2C read
            memcpy(answer + 1, edid + edid_at, n);
            edid_at += n;
            return 1 + n;
        }
        return 1;
    }
};

Panel* g;

unsigned exchange(void*, const uint8_t* msg, unsigned len, uint8_t* answer) {
    return g->exchange(msg, len, answer);
}
void delayUs(void*, unsigned) {}
void pattern(void*, unsigned p) {
    g->patterns.push_back(p);
    g->steps.push_back("P" + std::to_string(p));
}
void level(void*, unsigned v, unsigned p) {
    g->v = v;
    g->p = p;
    g->most_v = std::max(g->most_v, v);
    g->most_p = std::max(g->most_p, p);
    g->steps.push_back("L" + std::to_string(v) + "/" + std::to_string(p));
}
void say(void*, const char* line) { g->log = line; }

class Dp : public ::testing::Test {
protected:
    Panel panel;
    xdrm_dp_aux aux{};
    xdrm_dp_link link{};

    void SetUp() override {
        g = &panel;
        xdrm_dp_aux_init(&aux, exchange, delayUs, nullptr);
        // An eDP 1.2 panel, 4 lanes at 2.7 GHz, pattern 3 to be had.
        panel.dpcd[0x000] = 0x12;
        panel.dpcd[0x002] = 0x40 | 4;
        panel.dpcd[0x100] = 0x0a;
        panel.dpcd[0x101] = 0x84;
        panel.dpcd[0x107] = 0x10;
        panel.dpcd[0x108] = 0x01;
    }
    void readyToTrain(unsigned vmax = 2) {
        ASSERT_EQ(0, xdrm_dp_link_read(&aux, &link));
        link.vmax = vmax;
        link.pattern = pattern;
        link.level = level;
        link.log = say;
    }
    static void block(uint8_t* b, uint8_t next) {
        static const uint8_t magic[8] = {0, 255, 255, 255, 255, 255, 255, 0};
        memcpy(b, magic, 8);
        for (int i = 8; i < 126; i++) b[i] = uint8_t(i);
        b[126] = next;
        uint8_t sum = 0;
        for (int i = 0; i < 127; i++) sum += b[i];
        b[127] = uint8_t(-sum);
    }
};

TEST_F(Dp, ReadsTheRegistersSixteenAtATime) {
    for (int i = 0; i < 40; i++) panel.dpcd[0x300 + i] = uint8_t(i * 3);
    uint8_t buf[40];
    ASSERT_EQ(0, xdrm_dpcd_read(&aux, 0x300, buf, sizeof(buf)));
    EXPECT_EQ(0, memcmp(buf, panel.dpcd + 0x300, sizeof(buf)));
    EXPECT_EQ(3u, panel.messages);
}

TEST_F(Dp, Writes) {
    const uint8_t b[3] = {7, 8, 9};
    ASSERT_EQ(0, xdrm_dpcd_write(&aux, 0x103, b, 3));
    EXPECT_EQ(0, memcmp(panel.dpcd + 0x103, b, 3));
    uint8_t big[17] = {};
    EXPECT_EQ(EIO, xdrm_dpcd_write(&aux, 0x103, big, sizeof(big)));  // one message only
}

// Asked again when it says so; not for ever.
TEST_F(Dp, AsksAgainWhenTold) {
    panel.defers = 5;
    uint8_t b;
    ASSERT_EQ(0, xdrm_dpcd_read(&aux, 0, &b, 1));
    EXPECT_EQ(0x12, b);
    panel.defers = 1000;
    EXPECT_EQ(EIO, xdrm_dpcd_read(&aux, 0, &b, 1));
    EXPECT_LT(panel.messages, 60u);
}

TEST_F(Dp, NoIsNo) {
    panel.nack = true;
    uint8_t b;
    EXPECT_EQ(EIO, xdrm_dpcd_read(&aux, 0, &b, 1));
    EXPECT_EQ(1u, panel.messages);
}

TEST_F(Dp, NobodyThere) {
    panel.silent = true;
    uint8_t b;
    EXPECT_EQ(EIO, xdrm_dpcd_read(&aux, 0, &b, 1));
}

// Over I2C: one block, and the next if the first says there is one.
TEST_F(Dp, ReadsTheEdid) {
    block(panel.edid, 1);
    block(panel.edid + 128, 0);
    uint8_t buf[512];
    EXPECT_EQ(256u, xdrm_dp_edid_read(&aux, buf, sizeof(buf)));
    EXPECT_EQ(0, memcmp(buf, panel.edid, 256));
    block(panel.edid, 0);
    EXPECT_EQ(128u, xdrm_dp_edid_read(&aux, buf, sizeof(buf)));
    panel.edid[5] ^= 1;  // spoilt: none
    EXPECT_EQ(0u, xdrm_dp_edid_read(&aux, buf, sizeof(buf)));
}

TEST_F(Dp, ReadsTheLink) {
    panel.dpcd[0x00e] = 0x84;  // a long wait between reads
    ASSERT_EQ(0, xdrm_dp_link_read(&aux, &link));
    EXPECT_EQ(4u, link.lanes);
    EXPECT_EQ(0x0a, link.bw);
    EXPECT_EQ(0x84, link.lane_set);
    EXPECT_TRUE(link.tps3);
    EXPECT_EQ(0x12, link.rev);
    EXPECT_EQ(4, link.rd_interval);  // at most 16 ms
    EXPECT_EQ(0x10, link.spread[0]);
    panel.silent = true;
    EXPECT_EQ(EIO, xdrm_dp_link_read(&aux, &link));
}

// The levels it asks for, one step after the other; then symbols (with
// pattern 3, as it has it), then normal. The source is told first each
// time, then the panel.
TEST_F(Dp, TrainsAtTheLevelsAsked) {
    panel.need_v = 2;
    panel.need_p = 1;
    readyToTrain();
    ASSERT_TRUE(xdrm_dp_train(&aux, &link)) << panel.log;
    EXPECT_EQ(2u, link.swing);
    EXPECT_EQ(1u, link.preemph);
    EXPECT_EQ(2u, panel.v);
    EXPECT_EQ(1u, panel.p);
    EXPECT_EQ((std::vector<unsigned>{1, 3, XDRM_DP_PAT_IDLE, XDRM_DP_PAT_NORMAL}), panel.patterns);
    EXPECT_EQ(0, panel.dpcd[0x102]);                  // normal, scrambled
    EXPECT_EQ(0x0a, panel.dpcd[0x100]);
    EXPECT_EQ(0x84, panel.dpcd[0x101]);
    EXPECT_EQ(0x10, panel.dpcd[0x107]);
    for (int i = 0; i < 4; i++) EXPECT_EQ(2 | 4 | 1 << 3, panel.dpcd[0x103 + i]) << i;  // 2 is the most
    // Source, then panel, every time.
    for (size_t i = 0; i + 1 < panel.steps.size(); i++) {
        if (panel.steps[i][0] == 'L') EXPECT_EQ("D103", panel.steps[i + 1]) << i;
        if (panel.steps[i][0] == 'P' && panel.steps[i] != "P4") EXPECT_EQ("D102", panel.steps[i + 1]) << i;
    }
}

// Training patterns unscrambled; the picture's scrambled again after.
TEST_F(Dp, ScramblingOffWhileTraining) {
    readyToTrain();
    ASSERT_TRUE(xdrm_dp_train(&aux, &link));
    EXPECT_EQ((std::vector<uint8_t>{0x21, 0x23, 0x00}), panel.pattern_regs);
}

// Never more swing than the source has, nor swing and pre-emphasis
// together beyond 3, whatever the panel asks.
TEST_F(Dp, NoMoreThanTheSourceHas) {
    panel.need_v = 2;
    panel.wish_v = 3;
    readyToTrain(2);
    ASSERT_TRUE(xdrm_dp_train(&aux, &link)) << panel.log;
    EXPECT_EQ(2u, panel.most_v);
    EXPECT_EQ(2u, link.swing);
}

TEST_F(Dp, SwingAndPreEmphasisTogetherAtMostThree) {
    panel.need_v = 1;
    panel.need_p = 2;
    panel.wish_v = 3;
    readyToTrain(3);
    ASSERT_TRUE(xdrm_dp_train(&aux, &link)) << panel.log;
    EXPECT_EQ(1u, link.swing);
    EXPECT_EQ(2u, link.preemph);
    EXPECT_LE(panel.most_v + panel.most_p, 3u);
}

TEST_F(Dp, PatternTwoWithoutThree) {
    panel.dpcd[0x002] = 4;
    readyToTrain();
    ASSERT_TRUE(xdrm_dp_train(&aux, &link));
    EXPECT_EQ(2u, panel.patterns[1]);
}

// Rates as eDP 1.4 has them: from its table, not a bandwidth code.
TEST_F(Dp, RateFromTheTable) {
    panel.dpcd[0x000] = 0x14;
    panel.dpcd[0x100] = 0;
    panel.dpcd[0x115] = 2;
    readyToTrain();
    panel.dpcd[0x115] = 0;  // to be written again
    ASSERT_TRUE(xdrm_dp_train(&aux, &link));
    EXPECT_EQ(2, panel.dpcd[0x115]);
    EXPECT_EQ(0, panel.dpcd[0x100]);
}

TEST_F(Dp, NoClock) {
    panel.need_v = 4;  // never enough
    readyToTrain(3);
    EXPECT_FALSE(xdrm_dp_train(&aux, &link));
    EXPECT_EQ("link: no clock", panel.log);
}

TEST_F(Dp, NoSymbols) {
    panel.need_v = 1;
    panel.no_symbols = true;
    readyToTrain();
    EXPECT_FALSE(xdrm_dp_train(&aux, &link));
    EXPECT_EQ("link: no symbols", panel.log);
}

TEST_F(Dp, NoLanesNoTraining) {
    panel.dpcd[0x101] = 0x80;
    readyToTrain();
    EXPECT_FALSE(xdrm_dp_train(&aux, &link));
    EXPECT_TRUE(panel.patterns.empty());
}

// Panel self refresh: what it says of it.
TEST_F(Dp, ReadsWhatThePanelHasOfSelfRefresh) {
    xdrm_dp_psr psr{};
    ASSERT_EQ(0, xdrm_dp_psr_read(&aux, &psr));
    EXPECT_FALSE(psr.can);
    panel.dpcd[0x070] = 1;
    panel.dpcd[0x071] = 2 << 1;  // 220 us
    panel.dpcd[0x2009] = 0x23;   // 3 frames (the high half is something else)
    ASSERT_EQ(0, xdrm_dp_psr_read(&aux, &psr));
    EXPECT_TRUE(psr.can);
    EXPECT_EQ(220u, psr.setup_us);
    EXPECT_EQ(3u, psr.sync_frames);
    panel.dpcd[0x071] = 6 << 1;
    ASSERT_EQ(0, xdrm_dp_psr_read(&aux, &psr));
    EXPECT_EQ(0u, psr.setup_us);
    panel.silent = true;
    EXPECT_EQ(EIO, xdrm_dp_psr_read(&aux, &psr));
    EXPECT_FALSE(psr.can);
}

// Set up, then on, then awake; off again.
TEST_F(Dp, SelfRefreshOnAndOff) {
    ASSERT_EQ(0, xdrm_dp_psr_enable(&aux));
    EXPECT_EQ((std::vector<std::pair<unsigned, uint8_t>>{{0x170, 0x04}, {0x170, 0x05}, {0x600, 1}}),
              panel.writes);
    xdrm_dp_psr_disable(&aux);
    EXPECT_EQ(0, panel.dpcd[0x170]);
}

// It refuses the second step: left off, and said so.
TEST_F(Dp, SelfRefreshRefused) {
    panel.refuse_reg = 0x170;
    panel.refuse_after = 1;
    EXPECT_EQ(EIO, xdrm_dp_psr_enable(&aux));
    EXPECT_EQ(0, panel.dpcd[0x170]);  // the first step undone
    // Refused at the first: not woken for it.
    panel.writes.clear();
    panel.dpcd[0x170] = 0x55;
    panel.refuse_reg = 0x170;
    panel.refuse_after = 0;
    EXPECT_EQ(EIO, xdrm_dp_psr_enable(&aux));
    EXPECT_EQ(panel.writes.end(), std::find(panel.writes.begin(), panel.writes.end(),
                                            std::make_pair(0x600u, uint8_t(1))));
}

// (Not DisplayPort, but here for want of a core-only suite.) The panel's
// backlight through the framework: what the driver says, and never more
// than 100 asked of it.
unsigned g_asked;
int brightness(xdrm_device*) { return 42; }
int setBrightness(xdrm_device*, unsigned p) {
    g_asked = p;
    return 0;
}

TEST(Backlight, ThroughTheDriver) {
    xdrm_driver drv{};
    drv.name = "test";
    drv.brightness = brightness;
    drv.set_brightness = setBrightness;
    xdrm_device* dev = xdrm_device_alloc(&drv, nullptr);
    ASSERT_NE(nullptr, dev);
    EXPECT_EQ(42, xdrm_brightness(dev));
    EXPECT_EQ(0, xdrm_set_brightness(dev, 70));
    EXPECT_EQ(70u, g_asked);
    EXPECT_EQ(0, xdrm_set_brightness(dev, 250));
    EXPECT_EQ(100u, g_asked);
    xdrm_device_free(dev);
}

}  // namespace
