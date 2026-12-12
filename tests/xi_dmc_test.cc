// xi_dmc.c: Intel's DMC program files, made up here to every fault, and the
// real Kaby Lake one if gpu-firmware-intel-kmod is installed.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "../drivers/intel/xi_dmc.h"

namespace {

void put32(std::vector<uint8_t>& f, size_t at, uint32_t v) {
    for (int i = 0; i < 4; i++)
        f[at + i] = static_cast<uint8_t>(v >> (8 * i));
}

struct Entry {
    char step, sub;
};

// A file as Intel lays it out, one program per entry, each `words` long.
std::vector<uint8_t> image(std::vector<Entry> entries = {{'*', '*'}},
                           uint32_t words = 4, uint32_t nmmio = 2) {
    const size_t css = 128, pkg = 16 + 20 * 12, hdr = 128;
    size_t prog = hdr + words * 4;
    std::vector<uint8_t> f(css + pkg + prog * entries.size());
    put32(f, 0, 9);
    put32(f, 4, 32);
    put32(f, 8, 0x10000);
    put32(f, 24, static_cast<uint32_t>(f.size() / 4));
    put32(f, 88, 0x10004);  // 1.4
    f[css] = static_cast<uint8_t>(pkg / 4);
    f[css + 1] = 1;
    put32(f, css + 12, static_cast<uint32_t>(entries.size()));
    for (size_t e = 0; e < entries.size(); e++) {
        size_t c = css + 16 + e * 12, h = css + pkg + e * prog;
        f[c + 2] = static_cast<uint8_t>(entries[e].step);
        f[c + 3] = static_cast<uint8_t>(entries[e].sub);
        put32(f, c + 4, static_cast<uint32_t>(e * prog / 4));
        put32(f, h, 0x40403e3e);
        f[h + 4] = 128;
        f[h + 5] = 1;
        put32(f, h + 12, words);
        put32(f, h + 20, nmmio);
        for (uint32_t i = 0; i < 8; i++) {
            put32(f, h + 24 + i * 4, 0x8f000 + i * 4);
            put32(f, h + 56 + i * 4, 0x100 * static_cast<uint32_t>(e) + i);
        }
        for (uint32_t i = 0; i < words; i++)
            put32(f, h + hdr + i * 4, 0xc0de0000 + 0x100 * static_cast<uint32_t>(e) + i);
    }
    return f;
}

const size_t kProgram = 128 + 256;  // the first program header's place

std::string parse(const std::vector<uint8_t>& f, xi_dmc* d,
                  char step = 0, char sub = 0, size_t len = SIZE_MAX) {
    const char* why = xi_dmc_parse(f.data(), len == SIZE_MAX ? f.size() : len,
                                   step, sub, d);
    return why == nullptr ? "" : why;
}

TEST(XiDmc, ReadsAProgram) {
    auto f = image();
    xi_dmc d{};
    ASSERT_EQ("", parse(f, &d));
    EXPECT_EQ(1u, d.major);
    EXPECT_EQ(4u, d.minor);
    EXPECT_EQ(4u, d.words);
    EXPECT_EQ(0xc0de0000u, xi_dmc_word(&d, 0));
    EXPECT_EQ(0xc0de0003u, xi_dmc_word(&d, 3));
    ASSERT_EQ(2u, d.nmmio);
    EXPECT_EQ(0x8f000u, d.addr[0]);
    EXPECT_EQ(0x8f004u, d.addr[1]);
    EXPECT_EQ(1u, d.val[1]);
}

TEST(XiDmc, TakesTheEntryForItsStepping) {
    // The particular ones first, as Intel orders them.
    auto f = image({{'B', '*'}, {'C', '1'}, {'*', '*'}});
    xi_dmc d{};
    ASSERT_EQ("", parse(f, &d, 'B', '0'));
    EXPECT_EQ(0xc0de0000u, xi_dmc_word(&d, 0));
    ASSERT_EQ("", parse(f, &d, 'C', '1'));
    EXPECT_EQ(0xc0de0100u, xi_dmc_word(&d, 0));
    ASSERT_EQ("", parse(f, &d, 'C', '0'));
    EXPECT_EQ(0xc0de0200u, xi_dmc_word(&d, 0));
    ASSERT_EQ("", parse(f, &d));  // stepping not known
    EXPECT_EQ(0xc0de0200u, xi_dmc_word(&d, 0));
    EXPECT_EQ(0x200u, d.val[0]);

    auto only = image({{'B', '1'}});
    EXPECT_EQ("nothing for this stepping", parse(only, &d));
    EXPECT_EQ("nothing for this stepping", parse(only, &d, 'C', '1'));
    EXPECT_EQ("", parse(only, &d, 'B', '1'));
}

TEST(XiDmc, RefusesAnyShortFile) {
    auto f = image();
    xi_dmc d{};
    // Cut anywhere: the CSS header's length then says more than there is.
    for (size_t len = 0; len < f.size(); len++)
        EXPECT_NE("", parse(f, &d, 0, 0, len)) << len;
    // And if it says less, it is believed, and the program does not fit.
    put32(f, 24, static_cast<uint32_t>(f.size() / 4 - 1));
    EXPECT_EQ("shorter than it says", parse(f, &d));
}

TEST(XiDmc, RefusesWrongHeaders) {
    xi_dmc d{};
    auto f = image();
    put32(f, 0, 8);
    EXPECT_EQ("not a DMC program", parse(f, &d));
    f = image();
    put32(f, 4, 31);
    EXPECT_EQ("not a DMC program", parse(f, &d));
    f = image();
    f[128 + 1] = 2;  // a later chip's package
    EXPECT_EQ("not a gen9 package", parse(f, &d));
    f = image();
    f[128] = 63;
    EXPECT_EQ("a package header of the wrong length", parse(f, &d));
    f = image();
    put32(f, kProgram, 0x40403e3f);
    EXPECT_EQ("no program signature", parse(f, &d));
    f = image();
    f[kProgram + 5] = 3;  // a later chip's program header
    EXPECT_EQ("not a gen9 program", parse(f, &d));
    f = image();
    put32(f, 128 + 16 + 4, 0x40000000);  // its offset, far past the end
    EXPECT_EQ("a program past the end", parse(f, &d));
}

TEST(XiDmc, RefusesWrongProgramsAndWrites) {
    xi_dmc d{};
    auto f = image();
    put32(f, kProgram + 12, 0);
    EXPECT_EQ("a program of the wrong size", parse(f, &d));
    f = image();
    put32(f, kProgram + 12, 0x3000 / 4 + 1);
    EXPECT_EQ("a program of the wrong size", parse(f, &d));
    f = image();
    put32(f, kProgram + 12, 5);  // one word more than the file has
    EXPECT_EQ("shorter than it says", parse(f, &d));
    EXPECT_EQ("the wrong number of register writes",
              parse(image({{'*', '*'}}, 4, 0), &d));
    EXPECT_EQ("the wrong number of register writes",
              parse(image({{'*', '*'}}, 4, 9), &d));
    EXPECT_EQ("", parse(image({{'*', '*'}}, 4, 8), &d));
    // Its writes stay in the DMC's own registers.
    f = image();
    put32(f, kProgram + 28, 0x45504);
    EXPECT_EQ("a register write outside its range", parse(f, &d));
    f = image();
    put32(f, kProgram + 28, 0x90000);
    EXPECT_EQ("a register write outside its range", parse(f, &d));
    f = image();
    put32(f, kProgram + 28, 0x8f002);
    EXPECT_EQ("a register write outside its range", parse(f, &d));
}

// The file as the gpu-firmware-intel-kmod module carries it, if installed:
// found in the module by its CSS header.
TEST(XiDmc, ReadsKabyLakes) {
    std::ifstream in("/boot/modules/i915_kbl_dmc_ver1_04_bin.ko",
                     std::ios::binary);
    if (!in)
        GTEST_SKIP() << "gpu-firmware-intel-kmod-kabylake is not installed";
    std::vector<uint8_t> ko((std::istreambuf_iterator<char>(in)),
                            std::istreambuf_iterator<char>());
    const uint8_t css[12] = {9, 0, 0, 0, 32, 0, 0, 0, 0, 0, 1, 0};
    size_t at = 0;
    while (at + sizeof(css) <= ko.size() &&
           std::memcmp(&ko[at], css, sizeof(css)) != 0)
        at++;
    ASSERT_LT(at + sizeof(css), ko.size());
    std::vector<uint8_t> f(ko.begin() + static_cast<long>(at), ko.end());
    xi_dmc d{};
    ASSERT_EQ("", parse(f, &d));
    EXPECT_EQ(1u, d.major);
    EXPECT_EQ(4u, d.minor);
    EXPECT_EQ(2082u, d.words);
    ASSERT_EQ(3u, d.nmmio);
    EXPECT_EQ(0x8f074u, d.addr[0]);  // where its stack is
    EXPECT_EQ(0x2fc0u, d.val[0]);
}

}  // namespace
