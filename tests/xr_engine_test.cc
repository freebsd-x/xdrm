// xdrm_radeon's try of the copy engine, on a card made up here: its registers,
// its memory, and an engine that runs the ring as the real one is said to.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "xr_engine.h"

namespace {

constexpr uint64_t kVram = 64ull << 20, kScratch = 16ull << 20;

struct Card {
    std::map<uint32_t, uint32_t> reg;
    std::vector<uint8_t> mem = std::vector<uint8_t>(kVram, 0x5a);
    std::vector<std::string> log;
    std::set<uint32_t> written;
    uint64_t first = 0;          // video memory's address, as the card counts
    uint64_t clock = 0;
    unsigned outside = 0;        // the engine told to touch what isn't the scratch part
    unsigned unknown = 0;        // commands it doesn't know
    unsigned stale = 0;          // run without the CPU's writes flushed
    bool flushed = true;
    bool dead = false;           // it never runs anything
    bool stuck = false;          // nor stops when told
    bool deaf_in_vram = false;   // it runs, but reads its ring as zeros
    bool spills = false;         // a fill goes a word too far
    bool smears = false;         // a copy repeats its first word
    bool busy = false;

    Card() {
        reg[0x5428] = 512;
        setFirst(0);
        reg[0xd034] = 1;         // idle
        reg[0xd000] = 0x00001000 | (9 << 1);   // whatever the firmware left
        reg[0xd02c] = 1u << 28;
        reg[0xd0bc] = 0;
    }
    void setFirst(uint64_t at) {
        first = at;
        reg[0x2024] = static_cast<uint32_t>(at >> 24) | static_cast<uint32_t>(((at + (512ull << 20) - 1) >> 24) << 16);
    }
    uint32_t& word(uint64_t gpu) { return *reinterpret_cast<uint32_t*>(&mem[gpu - first]); }
    bool inScratch(uint64_t gpu, uint64_t bytes) const {
        return gpu >= first + kScratch && gpu + bytes <= first + kScratch + XR_ENGINE_SCRATCH;
    }
    void runRing() {
        if (!(reg[0xd000] & 1) || dead) return;
        if (!flushed) ++stale;
        const uint32_t size = 4u << ((reg[0xd000] >> 1) & 0x1f);
        const uint64_t base = static_cast<uint64_t>(reg[0xd004]) << 8;
        uint32_t rp = reg[0xd008] & (size - 1);
        const uint32_t wp = reg[0xd00c] & (size - 1);
        const auto next = [&] {
            const uint32_t v = deaf_in_vram ? 0 : word(base + rp);
            rp = (rp + 4) & (size - 1);
            return v;
        };
        while (rp != wp) {
            const uint32_t h = next(), n = h & 0xfffff;
            switch (h >> 28) {
            case 0xf: break;
            case 0x2: {
                uint64_t at = next();
                at |= static_cast<uint64_t>(next() & 0xff) << 32;
                for (uint32_t i = 0; i < n; ++i) {
                    const uint32_t v = next();
                    if (inScratch(at + i * 4ull, 4)) word(at + i * 4ull) = v; else ++outside;
                }
                break;
            }
            case 0xd: {
                uint64_t at = next();
                const uint32_t v = next();
                at |= static_cast<uint64_t>((next() >> 16) & 0xff) << 32;
                if (!inScratch(at, n * 4ull)) { ++outside; break; }
                for (uint32_t i = 0; i < n + (spills ? 1 : 0); ++i) word(at + i * 4ull) = v;
                break;
            }
            case 0x3: {
                if ((h >> 20) & 0xff) { ++unknown; break; }   // only whole words, linear
                uint64_t to = next(), from = next();
                to |= static_cast<uint64_t>(next() & 0xff) << 32;
                from |= static_cast<uint64_t>(next() & 0xff) << 32;
                if (!inScratch(to, n * 4ull) || !inScratch(from, n * 4ull)) { ++outside; break; }
                for (uint32_t i = 0; i < n; ++i) word(to + i * 4ull) = word(from + (smears ? 0 : i * 4ull));
                break;
            }
            default: ++unknown; rp = wp; break;
            }
        }
        reg[0xd008] = rp;
        clock += 700000;
    }
    static uint32_t rd(void* self, uint32_t r) {
        auto* c = static_cast<Card*>(self);
        if (r == 0xd034) return c->busy || (c->stuck && (c->reg[0xd000] & 1)) ? 0 : 1;
        return c->reg[r];
    }
    static void wr(void* self, uint32_t r, uint32_t v) {
        auto* c = static_cast<Card*>(self);
        c->written.insert(r);
        if (r == 0x5480) { c->flushed = true; return; }
        if (r == 0xd000 && c->stuck) v |= c->reg[r] & 1;
        if (r == 0x0e60 && (v & (1u << 20))) { c->stuck = false; c->reg[0xd000] &= ~1u; }
        c->reg[r] = v;
        if (r == 0xd00c) { c->runRing(); c->flushed = false; }
    }
    static void delay(void* self, unsigned us) { static_cast<Card*>(self)->clock += us * 1000ull; }
    static uint64_t now(void* self) { return static_cast<Card*>(self)->clock += 1000; }
    static void say(void* self, const char* line) { static_cast<Card*>(self)->log.emplace_back(line); }

    xr_engine_hw hw(uint32_t w = 640, uint32_t h = 480) {
        xr_engine_hw x{};
        x.arg = this; x.rd = rd; x.wr = wr; x.delay_us = delay; x.now_ns = now; x.log = say;
        x.vram = mem.data(); x.vram_size = kVram;
        x.scratch = kScratch; x.scratch_size = XR_ENGINE_SCRATCH;
        x.width = w; x.height = h;
        return x;
    }
    // Nothing of video memory outside the scratch part was touched.
    bool restUntouched() const {
        for (uint64_t i = 0; i < kVram; ++i)
            if ((i < kScratch || i >= kScratch + XR_ENGINE_SCRATCH) && mem[i] != 0x5a) return false;
        return true;
    }
    std::string said() const { std::string s; for (const auto& l : log) s += l + "\n"; return s; }
};

const std::set<uint32_t> kMayWrite = {0x5480, 0xd000, 0xd004, 0xd008, 0xd00c, 0xd01c, 0xd020, 0xd024, 0xd02c, 0xd044, 0xd048, 0xd0bc};

TEST(Engine, RunsEveryStepAndLeavesTheCardAsItWas) {
    Card c;
    const auto before = c.reg;
    const xr_engine_hw hw = c.hw(1920, 1080);
    xr_engine_report rep;
    ASSERT_EQ(0, xr_engine_try(&hw, &rep)) << c.said();
    EXPECT_EQ(XR_ENGINE_DONE, rep.reached);
    EXPECT_TRUE(rep.restored);
    EXPECT_GT(rep.copy_us, 0u);
    EXPECT_GT(rep.rows_us, 0u);
    EXPECT_GT(rep.fill_us, 0u);
    EXPECT_EQ(0u, c.outside);
    EXPECT_EQ(0u, c.unknown);
    EXPECT_EQ(0u, c.stale);
    EXPECT_TRUE(c.restUntouched());
    for (uint32_t r : c.written) EXPECT_TRUE(kMayWrite.count(r)) << std::hex << r;
    for (const auto& [r, v] : before) {
        if (r == 0xd008 || r == 0xd00c) continue;
        EXPECT_EQ(v, c.reg[r]) << std::hex << r;
    }
    EXPECT_EQ(0u, c.reg[0xd000] & 1);
}

TEST(Engine, VideoMemoryNeedNotStartAtZero) {
    Card c;
    c.setFirst(0xf0000000ull);
    const xr_engine_hw hw = c.hw();
    xr_engine_report rep;
    ASSERT_EQ(0, xr_engine_try(&hw, &rep)) << c.said();
    EXPECT_EQ(0u, c.outside);
    EXPECT_TRUE(c.restUntouched());
}

TEST(Engine, RefusesWithoutWritingAnything) {
    for (int why = 0; why < 6; ++why) {
        Card c;
        xr_engine_hw hw = c.hw();
        switch (why) {
        case 0: c.reg[0x1410] = 1; break;            // the page table is on
        case 1: c.reg[0x1414] = 1; break;
        case 2: c.reg[0xd000] |= 1; break;           // someone runs the engine
        case 3: c.busy = true; break;
        case 4: c.reg[0x5428] = 0; break;            // the card is off
        case 5: hw.scratch_size = XR_ENGINE_SCRATCH / 2; break;
        }
        xr_engine_report rep;
        EXPECT_EQ(ENODEV, xr_engine_try(&hw, &rep)) << why;
        EXPECT_EQ(XR_ENGINE_CHECKS, rep.reached) << why;
        EXPECT_TRUE(c.written.empty()) << why;
        for (uint64_t i = 0; i < kVram; i += 4093) ASSERT_EQ(0x5a, c.mem[i]) << why;
        EXPECT_FALSE(c.log.empty());
    }
}

TEST(Engine, ScratchMustFitWhatTheCpuSees) {
    Card c;
    xr_engine_hw hw = c.hw();
    hw.vram_size = kScratch + XR_ENGINE_SCRATCH - 4096;
    xr_engine_report rep;
    EXPECT_EQ(ENODEV, xr_engine_try(&hw, &rep));
    EXPECT_TRUE(c.written.empty());
    hw = c.hw(4096, 2160);   // a picture larger than there is room for
    EXPECT_EQ(ENODEV, xr_engine_try(&hw, &rep));
    EXPECT_TRUE(c.written.empty());
}

struct Fault { bool Card::*what; xr_engine_step at; };

class Faulty : public ::testing::TestWithParam<Fault> {};

TEST_P(Faulty, StopsAtTheStepAndPutsTheCardBack) {
    Card c;
    c.*GetParam().what = true;
    const auto before = c.reg;
    const xr_engine_hw hw = c.hw();
    xr_engine_report rep;
    EXPECT_EQ(EIO, xr_engine_try(&hw, &rep)) << c.said();
    EXPECT_EQ(GetParam().at, rep.reached) << c.said();
    EXPECT_TRUE(rep.restored) << c.said();
    EXPECT_EQ(0u, c.reg[0xd000] & 1);
    EXPECT_EQ(0u, c.outside);
    EXPECT_TRUE(c.restUntouched());
    for (const auto& [r, v] : before) {
        if (r == 0xd008 || r == 0xd00c || r == 0x0e60) continue;
        EXPECT_EQ(v, c.reg[r]) << std::hex << r;
    }
}

INSTANTIATE_TEST_SUITE_P(All, Faulty, ::testing::Values(
    Fault{&Card::dead, XR_ENGINE_WORD},           // it takes no ring in video memory
    Fault{&Card::deaf_in_vram, XR_ENGINE_WORD},   // it runs, but reads nothing there
    Fault{&Card::spills, XR_ENGINE_FILL},
    Fault{&Card::smears, XR_ENGINE_COPY}));

TEST(Engine, OneThatWillNotStopIsReset) {
    Card c;
    c.stuck = true;
    c.dead = true;
    const xr_engine_hw hw = c.hw();
    xr_engine_report rep;
    EXPECT_EQ(EIO, xr_engine_try(&hw, &rep));
    EXPECT_EQ(XR_ENGINE_WORD, rep.reached);
    EXPECT_TRUE(c.written.count(0x0e60));
    EXPECT_EQ(0u, c.reg[0x0e60] & (1u << 20));   // let go of again
    EXPECT_EQ(0u, c.reg[0xd000] & 1);
    EXPECT_TRUE(rep.restored) << c.said();
}

}  // namespace
