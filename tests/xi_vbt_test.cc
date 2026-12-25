// The firmware's list of monitor ports (VBT), and finding it.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "../drivers/intel/xi_vbt.h"

namespace {

using Bytes = std::vector<uint8_t>;

void put(Bytes& b, size_t at, uint64_t v, int n) {
    for (int i = 0; i < n; i++) b[at + i] = uint8_t(v >> (8 * i));
}

struct Entry {
    uint16_t type;
    uint8_t output, ddc = 0, aux = 0, flags = 0, level = 0, usb = 0;
};

constexpr uint16_t kEdp = 0x78c6, kDp = 0x68c6, kHdmi = 0x60d2, kBoth = 0x60d6, kDvi = 0x68d2, kVga = 0x4001;

Bytes vbt(std::vector<Entry> es, unsigned version = 209, uint8_t step = 38) {
    Bytes b(48 + 22, 0);
    memcpy(b.data(), "$VBT KABYLAKE       ", 20);
    put(b, 20, 100, 2);
    put(b, 22, 48, 2);
    put(b, 28, 48, 4);
    const size_t bdb = 48;
    memcpy(b.data() + bdb, "BIOS_DATA_BLOCK ", 16);
    put(b, bdb + 16, version, 2);
    put(b, bdb + 18, 22, 2);
    const Bytes other = {1, 5, 0, 9, 9, 9, 9, 9};  // block 1, to step over
    b.insert(b.end(), other.begin(), other.end());
    const size_t len = 5 + es.size() * step;
    b.insert(b.end(), {2, uint8_t(len), uint8_t(len >> 8), 2, 0, 0, 0, step});
    for (const Entry& e : es) {
        const size_t at = b.size();
        b.resize(at + step);
        put(b, at + 2, e.type, 2);
        b[at + 7] = e.level;
        b[at + 16] = e.output;
        b[at + 19] = e.ddc;
        b[at + 23] = e.flags;
        b[at + 25] = e.aux;
        if (step > 33) b[at + 33] = e.usb;
    }
    put(b, bdb + 20, b.size() - bdb, 2);
    put(b, 24, b.size(), 2);
    return b;
}

// A copy of exactly its size, so that ASan sees a read past it.
const char* parse(const Bytes& b, xi_vbt* v) {
    std::unique_ptr<uint8_t[]> p(new uint8_t[b.size()]);
    if (!b.empty()) memcpy(p.get(), b.data(), b.size());
    return xi_vbt_parse(p.get(), b.size(), v);
}

std::string words(const xi_vbt_port& p) {
    char s[160];
    xi_vbt_describe(&p, s, sizeof(s));
    return s;
}

TEST(Vbt, ALaptopsPorts) {
    xi_vbt v;
    ASSERT_EQ(nullptr, parse(vbt({{kEdp, 10, 0, 0x40}, {}, {kHdmi, 1, 5, 0, 0, 8}, {kBoth, 8, 4, 0x20, 0, 6, 1}, {kVga, 6}}), &v));
    EXPECT_EQ(209u, v.version);
    ASSERT_EQ(3u, v.nports);
    EXPECT_EQ("DDI A: the laptop's panel, AUX A (type 78c6)", words(v.port[0]));
    EXPECT_EQ("DDI B: HDMI, DDC pin 5, HDMI level 8 (type 60d2)", words(v.port[1]));
    EXPECT_EQ("DDI C: DisplayPort and HDMI on USB-C, DDC pin 4, AUX C, HDMI level 6 (type 60d6)", words(v.port[2]));
}

TEST(Vbt, Flags) {
    xi_vbt v;
    ASSERT_EQ(nullptr, parse(vbt({{kDvi, 3, 6, 0, 2}, {kDp, 7, 0, 0x10, 4 | 16}}), &v));
    ASSERT_EQ(2u, v.nports);
    EXPECT_EQ("DDI D: DVI, lanes reversed, DDC pin 6, HDMI level 0 (type 68d2)", words(v.port[0]));
    EXPECT_EQ("DDI B: DisplayPort, by a converter, hot-plug inverted, AUX B (type 68c6)", words(v.port[1]));
}

// An older table has something else, or nothing, in the newer fields.
TEST(Vbt, OlderVersions) {
    xi_vbt v;
    const std::vector<Entry> e = {{kBoth, 7, 5, 0x10, 0xff, 9, 1}};
    ASSERT_EQ(nullptr, parse(vbt(e, 157), &v));
    EXPECT_EQ("DDI B: DisplayPort and HDMI, DDC pin 5, AUX B (type 60d6)", words(v.port[0]));
    ASSERT_EQ(nullptr, parse(vbt(e, 190, 33), &v));
    EXPECT_EQ("DDI B: DisplayPort and HDMI, lanes reversed, DDC pin 5, AUX B, HDMI level 9 (type 60d6)", words(v.port[0]));
    EXPECT_STREQ("its ports are in an older form", parse(vbt({}, 140, 27), &v));
}

TEST(Vbt, ThePortsFirstEntryStands) {
    xi_vbt v;
    ASSERT_EQ(nullptr, parse(vbt({{kHdmi, 1, 5}, {kDp, 7, 0, 0x10}, {kDp, 8, 0, 0x20}}), &v));
    ASSERT_EQ(2u, v.nports);
    EXPECT_TRUE(v.port[0].hdmi);
    EXPECT_FALSE(v.port[0].dp);
    EXPECT_EQ('C', v.port[1].ddi);
}

TEST(Vbt, NonsensePinsAreNone) {
    xi_vbt v;
    ASSERT_EQ(nullptr, parse(vbt({{kBoth, 1, 77, 0x99}}), &v));
    EXPECT_EQ(0, v.port[0].ddc_pin);
    EXPECT_EQ(0, v.port[0].aux);
}

TEST(Vbt, BrokenOnes) {
    const Bytes good = vbt({{kHdmi, 1, 5}, {kDp, 8, 0, 0x20}});
    xi_vbt v;
    ASSERT_EQ(nullptr, parse(good, &v));
    for (size_t n = 0; n < good.size(); n++) {
        EXPECT_NE(nullptr, parse(Bytes(good.begin(), good.begin() + n), &v)) << n;
        EXPECT_EQ(0u, v.nports);
    }
    Bytes b = good;
    b[0] = 'x';
    EXPECT_STREQ("not a VBT", parse(b, &v));
    b = good;
    put(b, 28, 0xfffffff0u, 4);
    EXPECT_STREQ("its blocks are outside it", parse(b, &v));
    b = good;
    b[48] = 'x';
    EXPECT_STREQ("no blocks where it says", parse(b, &v));
    b = good;
    put(b, 48 + 22 + 1, 0xffff, 2);
    EXPECT_STREQ("a block is cut short", parse(b, &v));
    b = good;
    b[48 + 22 + 8] = 3;  // the ports' block is another
    EXPECT_STREQ("it has no ports", parse(b, &v));
    // Any bytes at all: no crash, no read outside, no port that isn't one.
    std::mt19937 rng(7);
    for (int i = 0; i < 200000; i++) {
        b = good;
        for (int n = 1 + rng() % 6; n > 0; n--) b[rng() % b.size()] = uint8_t(rng());
        if (parse(b, &v) != nullptr) continue;
        ASSERT_LE(v.nports, unsigned(XI_VBT_MAX_PORTS));
        for (unsigned p = 0; p < v.nports; p++) {
            ASSERT_GE(v.port[p].ddi, 'A');
            ASSERT_LE(v.port[p].ddi, 'E');
            ASSERT_FALSE(words(v.port[p]).empty());
        }
    }
}

Bytes region(uint8_t major, uint8_t minor, uint32_t boxes) {
    Bytes r(XI_OPREGION_SIZE, 0);
    memcpy(r.data(), "IntelGraphicsMem", 16);
    r[22] = minor;
    r[23] = major;
    put(r, 88, boxes, 4);
    return r;
}

TEST(OpRegion, WhereTheTableIs) {
    size_t off = 1, size = 1;
    uint64_t addr = 1;
    Bytes r = region(2, 0, 4);
    ASSERT_EQ(nullptr, xi_opregion_vbt(r.data(), 0x8000000, &off, &addr, &size));
    EXPECT_EQ(0x400u, off);
    EXPECT_EQ(0u, addr);
    EXPECT_EQ(0x1c00u, size);
    r = region(2, 0, 4 | 16);
    ASSERT_EQ(nullptr, xi_opregion_vbt(r.data(), 0x8000000, &off, &addr, &size));
    EXPECT_EQ(0x1800u, size) << "mailbox 5 is behind it";
    // Elsewhere: 2.0 says where, 2.1 how far from the OpRegion.
    put(r, 0x3ba, 0x7a001000, 8);
    put(r, 0x3c2, 0x1a00, 4);
    ASSERT_EQ(nullptr, xi_opregion_vbt(r.data(), 0x8000000, &off, &addr, &size));
    EXPECT_EQ(0x7a001000u, addr);
    EXPECT_EQ(0u, off);
    EXPECT_EQ(0x1a00u, size);
    r = region(2, 1, 4);
    put(r, 0x3ba, 0x2000, 8);
    put(r, 0x3c2, 0x7fffffff, 4);
    ASSERT_EQ(nullptr, xi_opregion_vbt(r.data(), 0x8000000, &off, &addr, &size));
    EXPECT_EQ(0x8002000u, addr);
    EXPECT_EQ(size_t(XI_VBT_MAX_SIZE), size);
    put(r, 0x3ba, 0x300, 8);
    EXPECT_NE(nullptr, xi_opregion_vbt(r.data(), 0x8000000, &off, &addr, &size));
    // Before 2.0 those bytes mean nothing.
    r[23] = 1;
    ASSERT_EQ(nullptr, xi_opregion_vbt(r.data(), 0x8000000, &off, &addr, &size));
    EXPECT_EQ(0x400u, off);
    r[0] = 'x';
    EXPECT_STREQ("no OpRegion there", xi_opregion_vbt(r.data(), 0x8000000, &off, &addr, &size));
}

}  // namespace
