// xdrm_radeon's try of the 3D engine's command processor, on a card made up
// here: its registers, its memory, and a processor that runs the ring once its
// two programs are loaded and it was told to start.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "xr_cp.h"

namespace {

constexpr uint64_t kVram = 64ull << 20, kScratch = 16ull << 20;
constexpr uint32_t kHalt = (1u << 28) | (1u << 26);

struct Card {
    std::map<uint32_t, uint32_t> reg;
    std::vector<uint8_t> mem = std::vector<uint8_t>(kVram, 0x5a);
    std::vector<std::string> log;
    std::set<uint32_t> written;
    std::vector<uint32_t> pfp, me;   // what was loaded
    uint64_t first = 0, clock = 0;
    unsigned unknown = 0;            // commands it doesn't know
    unsigned stale = 0;              // run without the CPU's writes flushed
    unsigned loaded_running = 0;     // a program loaded while it ran
    bool flushed = true;
    bool inited = false;             // it took the command that starts it
    bool reset_seen = false;
    bool deaf_in_vram = false;       // it reads its ring as zeros
    bool no_start = false;           // it never reads the ring
    bool wont_write = false;         // it reads commands and does nothing
    bool sticky = false;             // a register that doesn't take its old value back

    Card() {
        reg[0x5428] = 512;
        reg[0x2024] = (((512u << 20) - 1) >> 24) << 16;
        reg[0x86d8] = kHalt;         // as the firmware leaves it
        reg[0x8010] = 0x00003828;
        reg[0xc104] = 0x00000a0f;
        reg[0x8760] = 0x00000101;
        reg[0x8500] = 0x12345678;
    }
    uint32_t& word(uint64_t gpu) { return *reinterpret_cast<uint32_t*>(&mem[gpu - first]); }
    bool halted() { return (reg[0x86d8] & kHalt) != 0; }
    void runRing() {
        if (halted() || no_start || pfp.size() != 1120 || me.size() != 1376 || !reset_seen) return;
        if (!flushed) ++stale;
        const uint32_t words = 2u << (reg[0xc104] & 0x3f);   // (8 bytes << n) / 4
        const uint64_t base = static_cast<uint64_t>(reg[0xc100]) << 8;
        uint32_t rp = reg[0x8700] & (words - 1);
        const uint32_t wp = reg[0xc114] & (words - 1);
        const auto next = [&] {
            const uint32_t v = deaf_in_vram ? 0 : word(base + rp * 4ull);
            rp = (rp + 1) & (words - 1);
            return v;
        };
        while (rp != wp) {
            const uint32_t h = next();
            if (h >> 30 != 3) { ++unknown; reg[0x8700] = rp; return; }   // it hangs there
            const uint32_t op = (h >> 8) & 0xff, n = ((h >> 16) & 0x3fff) + 1;
            std::vector<uint32_t> d;
            for (uint32_t i = 0; i < n && rp != wp; ++i) d.push_back(next());
            if (op == 0x44) inited = d.size() == 6 && d[0] == 1 && d[2] == 7;
            else if (op == 0x68) {
                if (!inited) { ++unknown; continue; }
                for (size_t i = 1; i < d.size() && !wont_write; ++i) reg[0x8000 + (d[0] + i - 1) * 4] = d[i];
            } else if (op != 0x10) ++unknown;
        }
        reg[0x8700] = rp;
    }
    uint32_t rd(uint32_t r) {
        clock += 1000;
        return reg.count(r) ? reg[r] : 0;
    }
    void wr(uint32_t r, uint32_t v) {
        written.insert(r);
        clock += 1000;
        switch (r) {
        case 0x5480: flushed = true; return;
        case 0xc154: if (!halted()) ++loaded_running; pfp.push_back(v); return;
        case 0xc160: if (!halted()) ++loaded_running; me.push_back(v); return;
        case 0xc150: case 0xc15c: case 0xc158: return;
        case 0x8020: if (v & 1) { reset_seen = true; inited = false; reg[0x8700] = 0; } reg[r] = v; return;
        case 0xc108: if (reg[0xc104] & (1u << 31)) reg[0x8700] = v; return;
        case 0x8540: if (sticky && v != 0) return; break;
        default: break;
        }
        reg[r] = v;
        if (r == 0xc114 || r == 0x86d8) runRing();
    }
};

uint32_t rd(void* a, uint32_t r) { return static_cast<Card*>(a)->rd(r); }
void wr(void* a, uint32_t r, uint32_t v) { static_cast<Card*>(a)->wr(r, v); }
void delay(void* a, unsigned us) { static_cast<Card*>(a)->clock += us * 1000ull; }
uint64_t now(void* a) { return static_cast<Card*>(a)->clock; }
void say(void* a, const char* line) { static_cast<Card*>(a)->log.emplace_back(line); }

struct Try {
    Card card;
    xr_engine_hw hw{};
    std::vector<uint8_t> pfp = std::vector<uint8_t>(XR_CP_PFP_BYTES), me = std::vector<uint8_t>(XR_CP_ME_BYTES);
    xr_cp_fw fw{};
    xr_cp_report rep{};
    Try() {
        for (size_t i = 0; i < pfp.size(); ++i) pfp[i] = static_cast<uint8_t>(i * 7 + 1);
        for (size_t i = 0; i < me.size(); ++i) me[i] = static_cast<uint8_t>(i * 5 + 3);
        hw.arg = &card; hw.rd = rd; hw.wr = wr; hw.delay_us = delay; hw.now_ns = now; hw.log = say;
        hw.vram = card.mem.data(); hw.vram_size = kVram; hw.scratch = kScratch; hw.scratch_size = XR_ENGINE_SCRATCH;
        fw = {pfp.data(), me.data(), pfp.size(), me.size()};
    }
    int run() { return xr_cp_try(&hw, &fw, &rep); }
    std::string said() const { std::string s; for (const auto& l : card.log) s += l + "\n"; return s; }
    // Nothing of video memory outside the scratch part was written.
    bool restUntouched() const {
        for (uint64_t i = 0; i < kVram; ++i)
            if ((i < kScratch || i >= kScratch + XR_ENGINE_SCRATCH) && card.mem[i] != 0x5a) return false;
        return true;
    }
};

TEST(XrCp, StartsWritesARegisterAndHalts) {
    Try t;
    ASSERT_EQ(t.run(), 0) << t.said();
    EXPECT_EQ(t.rep.reached, XR_CP_DONE);
    EXPECT_TRUE(t.rep.restored);
    // Its programs, whole, with the files' high byte first, loaded while halted.
    ASSERT_EQ(t.card.pfp.size(), 1120u);
    ASSERT_EQ(t.card.me.size(), 1376u);
    EXPECT_EQ(t.card.pfp[1], uint32_t(t.pfp[4]) << 24 | uint32_t(t.pfp[5]) << 16 | uint32_t(t.pfp[6]) << 8 | t.pfp[7]);
    EXPECT_EQ(t.card.me[1375], uint32_t(t.me[5500]) << 24 | uint32_t(t.me[5501]) << 16 | uint32_t(t.me[5502]) << 8 | t.me[5503]);
    EXPECT_EQ(t.card.loaded_running, 0u);
    EXPECT_TRUE(t.card.inited);
    EXPECT_EQ(t.card.unknown, 0u);
    EXPECT_EQ(t.card.stale, 0u);
    // Left halted, with the registers the firmware had.
    EXPECT_EQ(t.card.reg[0x86d8] & kHalt, kHalt);
    EXPECT_EQ(t.card.reg[0xc104], 0x00000a0fu);
    EXPECT_EQ(t.card.reg[0x8760], 0x00000101u);
    EXPECT_EQ(t.card.reg[0x8500], 0x12345678u);
    EXPECT_EQ(t.card.reg[0x8700], 0u);
    EXPECT_TRUE(t.restUntouched());
    // Nothing of the display, the memory controller or the copy engine.
    for (uint32_t r : t.card.written)
        EXPECT_TRUE(r == 0x5480 || (r >= 0x8000 && r < 0x8800) || (r >= 0xc100 && r < 0xc200)) << std::hex << r;
}

TEST(XrCp, VideoMemoryNotAtZero) {
    Try t;
    t.card.first = 0x40000000;
    t.card.reg[0x2024] = (0x40000000u >> 24) | (((0x40000000ull + (512ull << 20) - 1) >> 24) << 16);
    ASSERT_EQ(t.run(), 0) << t.said();
    EXPECT_EQ(static_cast<uint64_t>(t.card.reg[0xc100]) << 8, 0u + 0);   // (put back)
}

TEST(XrCp, RefusesWithoutWriting) {
    const auto refused = [](Try& t, const char* why) {
        EXPECT_EQ(t.run(), ENODEV) << why;
        EXPECT_EQ(t.rep.reached, XR_CP_CHECKS) << why;
        EXPECT_TRUE(t.card.written.empty()) << why;
        EXPECT_TRUE(t.restUntouched()) << why;
        for (uint64_t i = kScratch; i < kScratch + 4096; ++i) ASSERT_EQ(t.card.mem[i], 0x5a) << why;
    };
    { Try t; t.card.reg[0x5428] = 0; refused(t, "a card never set up"); }
    { Try t; t.card.reg[0x1410] = 1; refused(t, "the page table on"); }
    { Try t; t.fw.pfp_size -= 4; refused(t, "a short program"); }
    { Try t; t.fw.me = nullptr; refused(t, "a program missing"); }
    { Try t; t.hw.scratch = kScratch + 4096; refused(t, "not on a 64 KB boundary"); }
    { Try t; t.hw.scratch_size = 4096; refused(t, "no room"); }
    { Try t; t.hw.vram_size = kScratch; refused(t, "outside what is mapped"); }
}

TEST(XrCp, StopsWhereItFailsAndHalts) {
    const auto failed = [](Try& t, xr_cp_step at, const char* why) {
        EXPECT_EQ(t.run(), EIO) << why;
        EXPECT_EQ(t.rep.reached, at) << why << "\n" << t.said();
        EXPECT_EQ(t.card.reg[0x86d8] & kHalt, kHalt) << why;
        EXPECT_EQ(t.card.reg[0x8500], 0x12345678u) << why;
        EXPECT_EQ(t.card.reg[0xc104], 0x00000a0fu) << why;
        EXPECT_TRUE(t.restUntouched()) << why;
    };
    { Try t; t.card.no_start = true; failed(t, XR_CP_START, "it never reads its ring"); EXPECT_TRUE(t.rep.restored); }
    { Try t; t.card.deaf_in_vram = true; failed(t, XR_CP_START, "it can't read a ring in video memory"); }
    { Try t; t.card.wont_write = true; failed(t, XR_CP_WORD, "it reads the command and does nothing"); EXPECT_TRUE(t.rep.restored); }
    { Try t; t.card.sticky = true; t.card.reg[0x8540] = 0xff; failed(t, XR_CP_DONE, "a register doesn't go back"); EXPECT_FALSE(t.rep.restored); }
}

}  // namespace
