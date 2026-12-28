// What xdrm_radeon reads of a card's video BIOS, against made-up ones.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "xr_atom.h"

namespace {

struct Rom {
    std::vector<uint8_t> b = std::vector<uint8_t>(4096, 0);
    void w16(size_t at, unsigned v) { b[at] = v & 0xff; b[at + 1] = v >> 8 & 0xff; }
    void str(size_t at, const char* s) { std::memcpy(&b[at], s, std::strlen(s)); }
    void table(size_t at, unsigned len, int major, int minor) {
        w16(at, len);
        b[at + 2] = static_cast<uint8_t>(major);
        b[at + 3] = static_cast<uint8_t>(minor);
    }
    Rom() {
        w16(0, 0xaa55);
        w16(0x18, 0x100);
        str(0x30, " 761295520");
        w16(0x48, 0x200);
        str(0x100, "PCIR");
        w16(0x104, 0x1002);
        w16(0x106, 0x6740);
        str(0x204, "ATOM");
        w16(0x210, 0x300);
        str(0x300, "\r\nTurks test");
        w16(0x21e, 0x400);                      // commands
        w16(0x220, 0x600);                      // data
        table(0x400, 4 + 2 * 81, 1, 1);
        w16(0x400 + 4 + 2 * 76, 0x800);
        table(0x800, 40, 1, 4);
        table(0x600, 4 + 2 * 34, 1, 1);
        w16(0x600 + 4 + 2 * 4, 0x900);
        table(0x900, 100, 2, 2);
        b[0x900 + 45] = 12;
        w16(0x900 + 80, 0x0021);
    }
    // In memory of exactly its size, so that a read past it is caught.
    bool open(xr_atom* a, const char** why) {
        copy.reset(new uint8_t[b.size()]);
        std::memcpy(copy.get(), b.data(), b.size());
        *why = "";
        return xr_atom_open(a, copy.get(), b.size(), why);
    }
    std::string refused() {
        xr_atom a;
        const char* why;
        return open(&a, &why) ? "" : why;
    }
    std::unique_ptr<uint8_t[]> copy;
};

TEST(XrAtom, SaysWhatItIs) {
    Rom r;
    xr_atom a;
    const char* why;
    ASSERT_TRUE(r.open(&a, &why)) << why;
    EXPECT_EQ(0x1002, a.vendor);
    EXPECT_EQ(0x6740, a.device);
    EXPECT_STREQ("Turks test", a.name);
    EXPECT_TRUE(a.fw_flags & XR_FW_BL_BY_GPU);
    EXPECT_EQ(12, a.min_brightness);
    xr_table t;
    ASSERT_TRUE(xr_atom_command(&a, XR_CMD_DIG1_TRANSMITTER, &t));
    EXPECT_EQ(0x800, t.at);
    EXPECT_EQ(40, t.len);
    EXPECT_EQ(1, t.major);
    EXPECT_EQ(4, t.minor);
    EXPECT_FALSE(xr_atom_command(&a, 0, &t));           // not there
    EXPECT_FALSE(xr_atom_command(&a, 81, &t));          // past the list
    EXPECT_FALSE(xr_atom_command(&a, 0xffffffffu, &t));
}

TEST(XrAtom, BrightnessNotTheCards) {
    Rom r;
    r.w16(0x900 + 80, 0x0001);
    xr_atom a;
    const char* why;
    ASSERT_TRUE(r.open(&a, &why)) << why;
    EXPECT_FALSE(a.fw_flags & XR_FW_BL_BY_GPU);
}

TEST(XrAtom, RefusesWhatIsNone) {
    { Rom r; r.b.assign(128 << 10, 0xff); EXPECT_NE("", r.refused()); }   // a ROM that's off
    { Rom r; r.b.clear(); EXPECT_NE("", r.refused()); }
    { Rom r; r.b[0x100] = 'X'; EXPECT_EQ("no PCI data in it", r.refused()); }
    { Rom r; r.b[0x114] = 3; EXPECT_NE(std::string::npos, r.refused().find("EFI")); }
    { Rom r; r.b[0x204] = 'X'; EXPECT_EQ("not an AtomBIOS", r.refused()); }
    { Rom r; r.w16(0x600 + 4 + 2 * 4, 0); EXPECT_NE("", r.refused()); }
    { Rom r; r.w16(0x900, 60); EXPECT_NE("", r.refused()); }              // too short
    { Rom r; r.w16(0x900, 0xffff); EXPECT_NE("", r.refused()); }          // runs off the end
}

// Damaged or cut short anywhere: never read past its end (ASan watches).
TEST(XrAtom, StaysInside) {
    std::mt19937 rnd(1);
    for (int i = 0; i < 20000; ++i) {
        Rom r;
        for (unsigned n = rnd() % 8; n > 0; --n) {
            static const size_t at[] = {0x18, 0x48, 0x210, 0x21e, 0x220, 0x400, 0x600, 0x60c, 0x900, 0x498, 0x800};
            r.w16(at[rnd() % 11], rnd() % 3 ? rnd() & 0xffff : 4090 + rnd() % 10);
        }
        if (rnd() % 2) r.b.resize(rnd() % r.b.size());
        xr_atom a;
        const char* why;
        if (!r.open(&a, &why)) continue;
        for (unsigned t = 0; t < 100; ++t) {
            xr_table x;
            if (xr_atom_command(&a, t, &x)) EXPECT_LE(size_t(x.at) + x.len, r.b.size());
            if (xr_atom_data(&a, t, &x)) EXPECT_LE(size_t(x.at) + x.len, r.b.size());
        }
    }
}

// A power table as a Turks card has it: four states of three clock entries.
void powerTable(Rom& r, unsigned clock_size = 16) {
    const size_t pp = 0xa00, states = 40, clocks = 60;
    r.w16(0x600 + 4 + 2 * XR_DATA_POWERPLAY, pp);
    r.table(pp, 200, 5, 1);
    r.b[pp + 5] = 4;                 // states
    r.b[pp + 6] = 4;                 // bytes each: what it is, three clock entries
    r.b[pp + 7] = static_cast<uint8_t>(clock_size);
    r.w16(pp + 9, states);
    r.w16(pp + 11, clocks);
    const uint8_t which[4][3] = {{2, 2, 2}, {0, 1, 2}, {2, 2, 2}, {0, 0, 0}};
    for (int i = 0; i < 4; i++)
        for (int k = 0; k < 3; k++) r.b[pp + states + i * 4 + 1 + k] = which[i][k];
    const unsigned entry[3][2] = {{10000, 900}, {39800, 1075}, {72500, 1100}};
    for (int i = 0; i < 3; i++) {
        const size_t c = pp + clocks + i * clock_size;
        r.w16(c, entry[i][0] & 0xffff);
        r.b[c + 2] = static_cast<uint8_t>(entry[i][0] >> 16);
        const unsigned mclk = i == 0 ? 14900 : 90000;   // the memory's, beside it
        r.w16(c + 3, mclk & 0xffff);
        r.b[c + 5] = static_cast<uint8_t>(mclk >> 16);
        r.w16(c + 6, entry[i][1]);
    }
}

TEST(XrAtom, TheSpeedsOfThePowerTable) {
    Rom r;
    powerTable(r);
    xr_atom a;
    const char* why;
    ASSERT_TRUE(r.open(&a, &why)) << why;
    xr_speed sp[XR_SPEEDS];
    ASSERT_EQ(3u, xr_atom_speeds(&a, sp, XR_SPEEDS));   // each once, the slowest first
    EXPECT_EQ(10000u, sp[0].sclk);
    EXPECT_EQ(900, sp[0].vddc);
    EXPECT_EQ(39800u, sp[1].sclk);
    EXPECT_EQ(1075, sp[1].vddc);
    EXPECT_EQ(72500u, sp[2].sclk);
    EXPECT_EQ(1100, sp[2].vddc);
    EXPECT_EQ(14900u, sp[0].mclk);
    EXPECT_EQ(90000u, sp[1].mclk);
    EXPECT_EQ(90000u, sp[2].mclk);
    EXPECT_EQ(2u, xr_atom_speeds(&a, sp, 2));           // no more than there is room for
}

TEST(XrAtom, SpeedsThatMakeNoSenseAreLeftOut) {
    xr_speed sp[XR_SPEEDS];
    xr_atom a;
    const char* why;
    {
        Rom r;   // no power table at all
        ASSERT_TRUE(r.open(&a, &why)) << why;
        EXPECT_EQ(0u, xr_atom_speeds(&a, sp, XR_SPEEDS));
    }
    {
        Rom r;   // a voltage that is a flag (0xff01), one too high, a clock too fast
        powerTable(r);
        r.w16(0xa00 + 60 + 6, 0xff01);
        r.w16(0xa00 + 60 + 16 + 6, 1400);
        r.w16(0xa00 + 60 + 32, 0xffff);
        r.b[0xa00 + 60 + 32 + 2] = 0xff;
        ASSERT_TRUE(r.open(&a, &why)) << why;
        EXPECT_EQ(0u, xr_atom_speeds(&a, sp, XR_SPEEDS));
    }
    {
        Rom r;   // entries said to be elsewhere than the table is
        powerTable(r);
        r.w16(0xa00 + 11, 0xfff0);
        ASSERT_TRUE(r.open(&a, &why)) << why;
        EXPECT_EQ(0u, xr_atom_speeds(&a, sp, XR_SPEEDS));
        r.w16(0xa00 + 11, 60);
        r.w16(0xa00 + 9, 0xfff0);
        ASSERT_TRUE(r.open(&a, &why)) << why;
        EXPECT_EQ(0u, xr_atom_speeds(&a, sp, XR_SPEEDS));
    }
    {
        Rom r;   // entries too short to hold a voltage
        powerTable(r, 6);
        ASSERT_TRUE(r.open(&a, &why)) << why;
        EXPECT_EQ(0u, xr_atom_speeds(&a, sp, XR_SPEEDS));
    }
}

}  // namespace
