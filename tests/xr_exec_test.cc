// Running command tables of made-up video BIOSes, on made-up registers.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "xr_exec.h"

namespace {

using Bytes = std::vector<uint8_t>;

// Operands: where (the low bits of the instruction), which part of the word.
enum { REG, PS, WS, FB };
constexpr uint8_t IMM = 5, DWORD = 0 << 3, WORD0 = 1 << 3, BYTE0 = 4 << 3;
constexpr uint8_t D1 = 1 << 6, D2 = 2 << 6, D3 = 3 << 6;  // the first's part
constexpr uint8_t MOVE = 1, AND = 7, OR = 13, SHL_I = 19, SHR_I = 25, MUL = 31,
                  DIV = 37, ADD = 43, SUB = 49, PORT = 55, REGBASE = 58, FBBASE = 59,
                  COMPARE = 60, SWITCH = 66, JUMP = 67, JEQ = 68, JBELOW = 69, JABOVE = 70,
                  JNE = 73, TEST = 74, MS = 80, US = 81, CALL = 82, CLEAR = 84, END = 91,
                  MASK = 92, DATA = 102, XOR = 103, SHL = 109, SHR = 115;

struct Card {
    Bytes rom = Bytes(8192, 0);
    size_t at = 0x1000;
    std::map<uint32_t, uint32_t> reg;
    std::string log;
    uint64_t us = 0;
    std::vector<uint32_t> scratch = std::vector<uint32_t>(XR_SCRATCH);
    std::unique_ptr<uint8_t[]> copy;
    xr_atom atom{};
    struct xr_exec x{};

    void w16(size_t a, unsigned v) { rom[a] = v & 0xff; rom[a + 1] = v >> 8 & 0xff; }
    void str(size_t a, const char* s) { std::memcpy(&rom[a], s, std::strlen(s)); }
    Card() {
        w16(0, 0xaa55);
        w16(0x18, 0x100);
        str(0x30, " 761295520");
        w16(0x48, 0x200);
        str(0x100, "PCIR");
        str(0x204, "ATOM");
        w16(0x21e, 0x400);
        w16(0x220, 0x600);
        w16(0x400, 4 + 2 * 81);
        w16(0x600, 4 + 2 * 34);
        data(4, Bytes(100, 0));
    }
    size_t add(const Bytes& head, const Bytes& body) {
        size_t a = at;
        w16(a, unsigned(2 + head.size() + body.size()));
        std::copy(head.begin(), head.end(), rom.begin() + long(a) + 2);
        std::copy(body.begin(), body.end(), rom.begin() + long(a + 2 + head.size()));
        at += 2 + head.size() + body.size();
        return a;
    }
    // Where its code starts is 6; jumps count from the table's start.
    void code(unsigned i, const Bytes& c, uint8_t ws = 4, uint8_t ps = 0) {
        w16(0x404 + 2 * i, unsigned(add({1, 1, ws, ps}, c)));
    }
    void data(unsigned i, const Bytes& d) { w16(0x604 + 2 * i, unsigned(add({2, 2}, d))); }
    static uint32_t rd(void* self, uint32_t r) {
        EXPECT_LT(r, 0x20000u);
        return static_cast<Card*>(self)->reg[r];
    }
    static void wr(void* self, uint32_t r, uint32_t v) {
        auto* c = static_cast<Card*>(self);
        EXPECT_LT(r, 0x20000u);
        char line[40];
        std::snprintf(line, sizeof line, "%x=%x ", r, v);
        c->log += line;
        c->reg[r] = v;
    }
    static void delay(void* self, unsigned us) { static_cast<Card*>(self)->us += us; }
    // From memory of exactly its size, so that a read past it is caught.
    std::string run(unsigned i, uint32_t* ps = nullptr, unsigned n = 0) {
        const char* why = "";
        copy.reset(new uint8_t[rom.size()]);
        std::memcpy(copy.get(), rom.data(), rom.size());
        if (!xr_atom_open(&atom, copy.get(), rom.size(), &why)) return why;
        x = {};
        x.atom = &atom;
        x.arg = this;
        x.rd = rd;
        x.wr = wr;
        x.delay_us = delay;
        x.scratch = scratch.data();
        log.clear();
        return xr_exec(&x, i, ps, n) ? "" : x.why;
    }
};

TEST(XrExec, PartsOfARegister) {
    Card c;
    c.reg[0x40] = 0x11223344;
    c.code(1, {MOVE + REG, IMM | BYTE0, 0x10, 0, 0xaa,
               MOVE + REG, IMM | BYTE0 | D2, 0x10, 0, 0xbb,
               MOVE + REG, IMM | WORD0 | D2, 0x10, 0, 0xcd, 0xab,
               MOVE + REG, IMM | DWORD, 0x10, 0, 4, 3, 2, 1, END});
    EXPECT_EQ("", c.run(1));
    EXPECT_EQ("40=112233aa 40=11bb33aa 40=abcd33aa 40=1020304 ", c.log);
}

TEST(XrExec, Sums) {
    Card c;
    uint32_t ps[3] = {100, 7, 0xf0f0};
    c.code(1, {MUL + PS, PS | DWORD, 0, 1,                 // 700
               MOVE + WS, WS | DWORD, 0, 0x40,
               DIV + WS, IMM | DWORD, 0, 11, 0, 0, 0,      // 63, 7 left
               MOVE + PS, WS | DWORD, 0, 0x40, MOVE + PS, WS | DWORD, 1, 0x41,
               ADD + PS, IMM | DWORD, 0, 2, 0, 0, 0, SUB + PS, IMM | DWORD, 1, 8, 0, 0, 0,
               AND + PS, IMM | WORD0, 2, 0xff, 0, OR + PS, IMM | BYTE0 | D3, 2, 0x80,
               XOR + PS, IMM | BYTE0, 2, 0xff, END});
    EXPECT_EQ("", c.run(1, ps, 3));
    EXPECT_EQ(65u, ps[0]);
    EXPECT_EQ(0xffffffffu, ps[1]);
    EXPECT_EQ(0x8000000fu, ps[2]);
    uint32_t zero[1] = {5};
    c.code(2, {DIV + PS, IMM | DWORD, 0, 0, 0, 0, 0, MOVE + PS, WS | DWORD, 0, 0x40, END});
    EXPECT_EQ("", c.run(2, zero, 1)) << "by nothing: nothing";
    EXPECT_EQ(0u, zero[0]);
}

TEST(XrExec, Shifts) {
    Card c;
    uint32_t ps[3] = {0x12345678, 0x12345678, 0x80000001};
    c.code(1, {SHL_I + PS, BYTE0, 0, 4,             // in its part only
               SHR + PS, IMM | WORD0, 1, 8, 0,      // of the whole word
               SHL + PS, IMM | DWORD, 2, 40, 0, 0, 0, END});
    EXPECT_EQ("", c.run(1, ps, 3));
    EXPECT_EQ(0x12345680u, ps[0]);
    EXPECT_EQ(0x12343456u, ps[1]);
    EXPECT_EQ(0u, ps[2]);
}

TEST(XrExec, MaskAndClear) {
    Card c;
    c.reg[0x80] = 0xffffffff;
    c.code(1, {MASK + REG, IMM | BYTE0 | D3, 0x20, 0, 0xfe, 0x02, CLEAR + REG, BYTE0, 0x20, 0, END});
    EXPECT_EQ("", c.run(1));
    EXPECT_EQ("80=feffffff 80=feffff00 ", c.log);
}

TEST(XrExec, ChoicesAndJumps) {
    Card c;
    // 1 -> 7, 2 -> 8, others 9
    c.code(1, {SWITCH, PS | BYTE0, 0, 0x63, 1, 24, 0, 0x63, 2, 29, 0, 0x5a, 0x5a,
               MOVE + PS, IMM | BYTE0, 1, 9, END,            // from 19
               MOVE + PS, IMM | BYTE0, 1, 7, END,            // from 24
               MOVE + PS, IMM | BYTE0, 1, 8, END});          // from 29
    for (unsigned v : {1u, 2u, 3u}) {
        uint32_t ps[2] = {v, 0};
        EXPECT_EQ("", c.run(1, ps, 2));
        EXPECT_EQ(v + 6, ps[1]);
    }
    // Count down from 5: a loop.
    uint32_t n[2] = {5, 0};
    c.code(2, {ADD + PS, IMM | BYTE0, 1, 3, SUB + PS, IMM | BYTE0, 0, 1,
               COMPARE + PS, IMM | BYTE0, 0, 0, JABOVE, 6, 0, END});
    EXPECT_EQ("", c.run(2, n, 2));
    EXPECT_EQ(15u, n[1]);
}

TEST(XrExec, WaitsAndPolls) {
    Card c;
    c.code(1, {MS, 5, US, 20, END});
    EXPECT_EQ("", c.run(1));
    EXPECT_EQ(5020u, c.us);
    // For a bit that never comes.
    c.code(2, {TEST + REG, IMM | BYTE0, 0x10, 0, 1, JEQ, 6, 0, END});
    EXPECT_EQ("it does not end", c.run(2));
    c.reg[0x40] = 1;
    EXPECT_EQ("", c.run(2));
}

// What it calls works on the same parameters, from where this one's end.
TEST(XrExec, Calls) {
    Card c;
    uint32_t ps[3] = {1, 2, 3};
    c.code(1, {CALL, 2, CALL, 60, ADD + PS, IMM | BYTE0, 0, 1, END}, 4, 8);
    c.code(2, {MOVE + PS, IMM | BYTE0, 0, 9, END});
    EXPECT_EQ("", c.run(1, ps, 3)) << "60 isn't there, which is fine";
    EXPECT_EQ(2u, ps[0]);
    EXPECT_EQ(2u, ps[1]);
    EXPECT_EQ(9u, ps[2]);
    c.code(3, {CALL, 3, END});
    EXPECT_EQ("calls too deep", c.run(3));
}

TEST(XrExec, DataScratchAndBases) {
    Card c;
    uint32_t ps[2] = {};
    c.data(6, {0x78, 0x56, 0x34, 0x12});
    c.code(1, {DATA, 6, MOVE + PS, 4 | DWORD, 0, 4, 0,      // past its header
               FBBASE, IMM | DWORD, 8, 0, 0, 0, MOVE + FB, PS | DWORD, 1, 0,
               REGBASE, 0x00, 0x10, MOVE + REG, FB | DWORD, 0x10, 0, 1, END});
    EXPECT_EQ("", c.run(1, ps, 2));
    EXPECT_EQ(0x12345678u, ps[0]);
    EXPECT_EQ(0x12345678u, c.scratch[3]);
    EXPECT_EQ("4040=12345678 ", c.log);
}

TEST(XrExec, RegistersFarAway) {
    Card c;
    c.code(1, {MOVE + REG, IMM | DWORD, 0x00, 0x80, 1, 0, 0, 0, END});
    EXPECT_EQ("", c.run(1));
    EXPECT_EQ("0=20000 4=1 ", c.log) << "through the index";
}

TEST(XrExec, ThroughAPort) {
    Card c;
    uint32_t ps[1] = {};
    c.data(23, {1, 0x01, 8, 16, 0, 0 /* unused */, 0, 0});
    size_t t = size_t(c.rom[0x604 + 46] | c.rom[0x605 + 46] << 8) + 4;
    Bytes iio = {1, 0x01, 4, 32, 0, 6, 16, 0, 0, 3, 0x0c, 0, 2, 0x0d, 0, 9, 0x10, 0,   // read
                 1, 0x81, 4, 32, 0, 6, 16, 0, 0, 3, 0x0c, 0, 8, 32, 0, 0, 3, 0x0d, 0, 9, 0x20, 0, 0};
    std::copy(iio.begin(), iio.end(), c.rom.begin() + long(t));
    c.at += iio.size();
    c.reg[0x34] = 0x55;
    c.code(1, {PORT, 1, 0, ADD + REG, IMM | DWORD, 0x21, 0, 1, 0, 0, 0,
               PORT, 0, 0, MOVE + PS, REG | DWORD, 0, 0x0d, 0, END});
    EXPECT_EQ("", c.run(1, ps, 1));
    EXPECT_EQ("30=21 30=21 34=56 ", c.log);
    EXPECT_EQ(0x56u, ps[0]);
    c.code(2, {PORT, 9, 0, CLEAR + REG, DWORD, 1, 0, END});
    EXPECT_EQ("unknown port", c.run(2));
}

TEST(XrExec, StopsAtWhatMakesNoSense) {
    Card c;
    EXPECT_EQ("no such table", c.run(1));
    c.code(1, {200});
    EXPECT_EQ("unknown instruction", c.run(1));
    c.code(1, {0});
    EXPECT_EQ("unknown instruction", c.run(1));
    c.code(1, {MOVE + PS, IMM | BYTE0, XR_PARAMS, 1, END});
    EXPECT_EQ("no such parameter", c.run(1));
    c.code(1, {MOVE + WS, IMM | BYTE0, 4, 1, END}, 4);
    EXPECT_EQ("no such work space", c.run(1));
    c.code(1, {JUMP, 0xff, 0xff});
    EXPECT_EQ("past the end of the image", c.run(1));
    c.code(1, {FBBASE, IMM | DWORD, 0, 0x50, 0, 0, CLEAR + FB, DWORD, 0, END});
    EXPECT_EQ("outside the scratch memory", c.run(1));
    c.code(1, {CLEAR + 4, DWORD, 0, END});      // the old cards' PLL registers
    EXPECT_EQ("a kind of register this card has not", c.run(1));
    c.code(1, {DATA, 9, END});
    EXPECT_EQ("a data table that isn't there", c.run(1));
    EXPECT_EQ("", c.log) << "nothing was written on the way";
}

// Any bytes at all: ends, and stays inside (ASan and the checks above watch).
TEST(XrExec, AnyProgram) {
    std::mt19937 rnd(1);
    for (int i = 0; i < 4000; ++i) {
        Card c;
        c.data(23, {1, 0, 2, 1, 0, 9, 0, 0, 1, 0x80, 3, 1, 0, 9, 0, 0, 0});
        for (unsigned t = 1; t < 4; ++t) {
            Bytes p(200);
            for (auto& v : p) v = uint8_t(rnd() % 3 ? rnd() % 122 : rnd());
            c.code(t, p, uint8_t(rnd()), uint8_t(rnd()));
        }
        uint32_t ps[4] = {uint32_t(rnd()), uint32_t(rnd()), 1, 0};
        if (rnd() % 4 == 0) c.rom.resize(c.at - rnd() % 300);
        c.scratch.shrink_to_fit();
        (void)c.run(1, ps, 4);
        EXPECT_EQ(0u, c.x.depth);
    }
}

}  // namespace
