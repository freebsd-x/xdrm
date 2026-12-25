// xdrm_radeon's try of the 3D engine's command processor, on a card made up
// for it (xr_card_sim.h): its registers, its memory, and a processor that runs
// the ring once its two programs are loaded and it was told to start. It
// draws, too: three vertices as a rectangle or a triangle, from the texture
// and into the picture the commands named, in the layout they named.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "xr_card_sim.h"
#include "xr_cp.h"

namespace {

using namespace xr_card_sim;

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
    std::map<uint32_t, uint32_t> before;
    int run() { before = card.reg; return xr_cp_try(&hw, &fw, &rep); }
    // Every register written reads as it did before (those of no lasting value read 0 both times).
    void expectAllAsBefore() {
        for (uint32_t r : card.written)
            EXPECT_EQ(card.rdAny(r), before.count(r) ? before[r] : 0u) << std::hex << "register 0x" << r;
    }
    std::string said() const { std::string s; for (const auto& l : card.log) s += l + "\n"; return s; }
    // A pixel of the picture drawn to, when it lies row after row.
    uint32_t pixel(uint32_t x, uint32_t y) const {
        uint32_t v;
        std::memcpy(&v, &card.mem[kScratch + (768u << 10) + (y * 256 + x) * 4], 4);
        return v;
    }
    static uint32_t texel(uint32_t x, uint32_t y) { return 0xff000000u | y << 16 | x << 8 | ((x * 3 + y * 5) & 0xff); }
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
    // The first attempt passed: nothing of the one-time set-up.
    EXPECT_EQ(t.rep.attempts, 1u);
    EXPECT_EQ(t.rep.plain_reached, XR_CP_DONE);
    EXPECT_FALSE(t.rep.with_setup);
    EXPECT_FALSE(t.rep.recovered);
    EXPECT_NE(t.said().find("passed without the one-time set-up"), std::string::npos);
    t.expectAllAsBefore();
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
    // Nothing of the display, the memory controller or the copy engine: the
    // processor's registers, and the 3D engine's few that the ring wrote.
    for (uint32_t r : t.card.written)
        EXPECT_TRUE(r == 0x5480 || (r >= 0x8000 && r < 0x8800) || (r >= 0xc100 && r < 0xc200) || r == 0x8958 ||
                    r == 0x895c || r == 0x8974 || (r >= 0x8c00 && r <= 0x8c28) || r == 0x8d8c || r == 0x8e2c)
            << std::hex << r;
}

TEST(XrCp, DrawsARectangleAndATriangle) {
    Try t;
    ASSERT_EQ(t.run(), 0) << t.said();
    EXPECT_EQ(t.rep.reached, XR_CP_DONE);
    EXPECT_EQ(t.rep.layout, XR_CP_LINEAR) << t.said();
    EXPECT_GT(t.rep.draw_us, 0u);
    EXPECT_TRUE(t.rep.restored);
    EXPECT_EQ(t.card.unknown, 0u);
    EXPECT_EQ(t.card.draws, 2u);
    EXPECT_EQ(t.card.bad_draws, 0u);
    EXPECT_TRUE(t.card.have_cleared);
    EXPECT_GE(t.card.syncs, 7u);     // the shaders; texture, vertices and picture of each drawing
    // The state Linux's table has, and the pictures as asked: 256 across, row after row.
    EXPECT_EQ(t.card.ctx[0x28c58], 0xeu);
    EXPECT_EQ(t.card.ctx[0x28230], 0xaaaaaaaau);   // PA_SC_EDGERULE
    EXPECT_EQ(t.card.ctx[0x28c64], 31u);
    EXPECT_EQ((t.card.ctx[0x28c70] >> 8) & 0xf, 1u);
    EXPECT_EQ(t.card.res[1] >> 28, 1u);
    // The rectangle: 128x96 at 16,24, from 75,41 of the texture.
    EXPECT_EQ(t.pixel(16, 24), Try::texel(75, 41));
    EXPECT_EQ(t.pixel(143, 119), Try::texel(202, 136));
    EXPECT_EQ(t.pixel(15, 24), 0x00550000u | 24u << 8 | 15u);
    EXPECT_EQ(t.pixel(144, 119), 0x00550000u | 119u << 8 | 144u);
    // The triangle (152,128) (244,160) (176,244): its middle, and beside it.
    EXPECT_EQ(t.pixel(190, 177), Try::texel(190 - 93, 177 - 101));
    EXPECT_EQ(t.pixel(160, 200), 0x00550000u | 200u << 8 | 160u);
    EXPECT_EQ(t.pixel(0, 0), 0x00550000u);
    // Put back: what the ring wrote of the engine outside a context.
    EXPECT_EQ(t.card.reg[0x8c00], 0x00000002u);
    EXPECT_EQ(t.card.reg[0x8c18], 0x10101060u);
    EXPECT_EQ(t.card.reg[0x8958], 0x00000001u);
    EXPECT_EQ(t.card.reg[0x8e2c], 0u);
    EXPECT_EQ(t.card.reg[0x86d8] & kHalt, kHalt);
}

TEST(XrCp, FallsBackToTiles) {
    {   // A card that takes every picture as one in tiles, rows within a tile.
        Try t;
        t.card.ignores_linear = true;
        ASSERT_EQ(t.run(), 0) << t.said();
        EXPECT_EQ(t.rep.reached, XR_CP_DONE);
        EXPECT_EQ(t.rep.layout, XR_CP_TILED_ROWS) << t.said();
        EXPECT_TRUE(t.rep.restored);
        EXPECT_EQ(t.card.draws, 3u);     // a rectangle row after row; then both
        EXPECT_EQ(t.card.bad_draws, 0u);
        EXPECT_EQ(t.card.unknown, 0u);
        EXPECT_EQ((t.card.ctx[0x28c70] >> 8) & 0xf, 2u);
        EXPECT_EQ(t.card.res[1] >> 28, 2u);
        EXPECT_NE(t.said().find("row after row, the rectangle: "), std::string::npos) << t.said();
        EXPECT_NE(t.said().find("tiles of rows: it drew the triangle too"), std::string::npos) << t.said();
        EXPECT_TRUE(t.restUntouched());
    }
    {   // One whose tiles are of blocks.
        Try t;
        t.card.ignores_linear = t.card.tile_blocks = true;
        ASSERT_EQ(t.run(), 0) << t.said();
        EXPECT_EQ(t.rep.layout, XR_CP_TILED_BLOCKS) << t.said();
        EXPECT_EQ(t.card.draws, 4u);
        EXPECT_EQ(t.card.bad_draws, 0u);
        EXPECT_NE(t.said().find("tiles of rows, the rectangle: "), std::string::npos) << t.said();
    }
    {   // One that does lay pictures out row after row never comes to tiles.
        Try t;
        t.card.tile_blocks = true;
        ASSERT_EQ(t.run(), 0) << t.said();
        EXPECT_EQ(t.rep.layout, XR_CP_LINEAR);
    }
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
    { Try t; t.card.reg[0x86d8] = 0; refused(t, "the processor left running"); }
    { Try t; t.card.reg[0x8010] |= 1u << 31; refused(t, "the engine left hung"); }
    { Try t; t.fw.pfp_size -= 4; refused(t, "a short program"); }
    { Try t; t.fw.me = nullptr; refused(t, "a program missing"); }
    { Try t; t.hw.scratch = kScratch + 4096; refused(t, "not on a 64 KB boundary"); }
    { Try t; t.hw.scratch_size = 4096; refused(t, "no room"); }
    { Try t; t.hw.scratch_size = 1u << 20; refused(t, "room for the ring, not for the pictures"); }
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

TEST(XrCp, StopsWhereADrawingFailsAndHalts) {
    const auto failed = [](Try& t, xr_cp_step at, const char* why) {
        EXPECT_EQ(t.run(), EIO) << why;
        EXPECT_EQ(t.rep.reached, at) << why << "\n" << t.said();
        EXPECT_EQ(t.rep.layout, XR_CP_NO_LAYOUT) << why;
        EXPECT_TRUE(t.rep.restored) << why << "\n" << t.said();
        // Both attempts, the processor started again between them; the same end.
        EXPECT_EQ(t.rep.attempts, 2u) << why;
        EXPECT_EQ(t.rep.plain_reached, at) << why;
        EXPECT_TRUE(t.rep.recovered) << why;
        EXPECT_FALSE(t.rep.with_setup) << why;
        EXPECT_NE(t.said().find("failed with the one-time set-up too"), std::string::npos) << why;
        t.expectAllAsBefore();
        EXPECT_EQ(t.card.reg[0x86d8] & kHalt, kHalt) << why;
        EXPECT_EQ(t.card.reg[0x8500], 0x12345678u) << why;
        EXPECT_EQ(t.card.reg[0xc104], 0x00000a0fu) << why;
        EXPECT_EQ(t.card.reg[0x8c00], 0x00000002u) << why;
        EXPECT_EQ(t.card.reg[0x8958], 0x00000001u) << why;
        EXPECT_EQ(t.card.unknown, 0u) << why;
        EXPECT_EQ(t.card.bad_draws, 0u) << why;
        EXPECT_TRUE(t.restUntouched()) << why;
        EXPECT_NE(t.said().find("failed: status 0x"), std::string::npos) << why << "\n" << t.said();
        EXPECT_NE(t.said().find("ring read to word "), std::string::npos) << why;
    };
    const auto has = [](const Try& t, const char* text) { return t.said().find(text) != std::string::npos; };
    {
        Try t;
        t.card.hangs_on_state = true;
        failed(t, XR_CP_STATE, "it hangs on the state");
        EXPECT_EQ(t.card.draws, 0u);
        EXPECT_TRUE(has(t, "it stopped reading: at word ")) << t.said();
        EXPECT_TRUE(has(t, "failed: status 0x80003828")) << t.said();
    }
    {
        Try t;
        t.card.draws_nothing = true;
        failed(t, XR_CP_RECT, "its drawings do nothing");
        EXPECT_EQ(t.card.draws, 6u);     // the rectangle, in each layout, in each attempt
        EXPECT_TRUE(has(t, "row after row, the rectangle: 12288 pixels wrong, the first at 16,24: 0x00551810, not 0xff294bae")) << t.said();
        EXPECT_TRUE(has(t, "tiles of rows, the rectangle: 12288 pixels wrong")) << t.said();
        EXPECT_TRUE(has(t, "tiles of blocks, the rectangle: 12288 pixels wrong")) << t.said();
        EXPECT_TRUE(has(t, "it drew right in no layout")) << t.said();
    }
    {
        Try t;
        t.card.off_by_one = true;
        failed(t, XR_CP_RECT, "its rectangle is one pixel to the right");
        // All of the rectangle but its first column, which is as it was, and the column after it.
        EXPECT_TRUE(has(t, "row after row, the rectangle: 12384 pixels wrong, the first at 16,24: 0x00551810, not 0xff294bae")) << t.said();
        EXPECT_TRUE(has(t, "    00551810 ff294bae ")) << t.said();
    }
    {
        Try t;
        t.card.no_triangles = true;
        failed(t, XR_CP_TRIANGLE, "it draws rectangles only");
        EXPECT_EQ(t.card.draws, 10u);    // both, twice; then a rectangle in tiles it doesn't have; all that again
        EXPECT_TRUE(has(t, "row after row: it drew the rectangle")) << t.said();
        EXPECT_TRUE(has(t, "row after row, the triangle: ")) << t.said();
    }
}

TEST(XrCp, DrawsOnlyAfterTheOneTimeSetup) {
    const auto passedSecond = [](Try& t, xr_cp_step first, const char* why) {
        ASSERT_EQ(t.run(), 0) << why << "\n" << t.said();
        EXPECT_EQ(t.rep.reached, XR_CP_DONE) << why;
        EXPECT_EQ(t.rep.attempts, 2u) << why;
        EXPECT_EQ(t.rep.plain_reached, first) << why;
        EXPECT_TRUE(t.rep.recovered) << why;
        EXPECT_TRUE(t.rep.with_setup) << why;
        EXPECT_EQ(t.rep.layout, XR_CP_LINEAR) << why;
        EXPECT_TRUE(t.rep.restored) << why << "\n" << t.said();
        EXPECT_EQ(t.card.unknown, 0u) << why;
        EXPECT_EQ(t.card.bad_draws, 0u) << why;
        EXPECT_TRUE(t.restUntouched()) << why;
        const std::string said = t.said();
        EXPECT_NE(said.find("starting the processor again"), std::string::npos) << why;
        EXPECT_NE(said.find("passed with the one-time set-up"), std::string::npos) << why;
        // What Linux has for a Turks; the backend map for two backends, both on.
        EXPECT_NE(said.find("register 0x98f8 was 0x00000000, written 0x02010002, reads 0x02010002"), std::string::npos) << said;
        EXPECT_NE(said.find("register 0x98fc was 0x00000000, written 0x00001100"), std::string::npos) << said;
        EXPECT_NE(said.find("register 0x900c was 0x00000000, written 0x002f0f3f"), std::string::npos) << said;
        EXPECT_NE(said.find("register 0x8bcc was 0x00000000, written 0x13030100"), std::string::npos) << said;
        EXPECT_NE(said.find("register 0x8cf0 was 0x00001234, written 0x08e00420"), std::string::npos) << said;
        EXPECT_NE(said.find("register 0x9058 was 0x00000020, written 0x00010020"), std::string::npos) << said;
        EXPECT_NE(said.find("written 0xe4000003"), std::string::npos) << said;
        EXPECT_NE(said.find("written 0x10101080"), std::string::npos) << said;
        EXPECT_NE(said.find("written 0x402e005d"), std::string::npos) << said;
        EXPECT_NE(said.find("register 0x802c was 0x40000000, written 0xc0000000"), std::string::npos) << said;
        // All of it, and all else, as before: the engine's registers are the firmware's again.
        t.expectAllAsBefore();
        EXPECT_EQ(t.card.reg[0x98f8], 0u) << why;
        EXPECT_EQ(t.card.reg[0x900c], 0u) << why;
        EXPECT_EQ(t.card.reg[0x802c], 0xc0000000u) << why;
        EXPECT_EQ(t.card.reg[0x9058], 0x00000020u) << why;
        EXPECT_EQ(t.card.reg[0x8cf0], 0x00001234u) << why;
        EXPECT_EQ(t.card.reg[0x28c58], 0x0000000eu) << why;
        EXPECT_EQ(t.card.reg[0x86d8] & kHalt, kHalt) << why;
        // Only the processor's and the 3D engine's registers: nothing of the display, the
        // memory controller, the copy engine, video decoding or clocks.
        for (uint32_t r : t.card.written)
            EXPECT_TRUE(r == 0x5480 || (r >= 0x8000 && r < 0xa000) || (r >= 0xc100 && r < 0xc200) ||
                        (r >= 0x28000 && r < 0x29000)) << std::hex << r;
        EXPECT_TRUE(t.card.written.count(0x28ffc) && t.card.written.count(0x28e94) && t.card.written.count(0x8a14)) << why;
    };
    { Try t; t.card.needs_setup = true; passedSecond(t, XR_CP_RECT, "it draws nothing before"); EXPECT_EQ(t.card.draws, 5u);
      // (The first attempt's ring had set these as a copy wants them.)
      EXPECT_NE(t.said().find("register 0x8c18 was 0x14141480, written 0x10101080"), std::string::npos) << t.said(); }
    { Try t; t.card.hang_without_setup = true; passedSecond(t, XR_CP_STATE, "it hangs before"); EXPECT_EQ(t.card.draws, 2u); }
    {   // A backend that is off: the other renders for all four pipes.
        Try t;
        t.card.needs_setup = true;
        t.card.reg[0x98f4] = 0x00010000;
        ASSERT_EQ(t.run(), 0) << t.said();
        EXPECT_NE(t.said().find("register 0x98fc was 0x00000000, written 0x00001111"), std::string::npos) << t.said();
        t.expectAllAsBefore();
    }
}

TEST(XrCp, StopsIfItDoesNotStartAgain) {
    Try t;
    t.card.hangs_on_state = t.card.stays_hung = true;
    EXPECT_EQ(t.run(), EIO);
    EXPECT_EQ(t.rep.reached, XR_CP_STATE) << t.said();
    EXPECT_EQ(t.rep.attempts, 1u);
    EXPECT_EQ(t.rep.plain_reached, XR_CP_STATE);
    EXPECT_FALSE(t.rep.recovered);
    EXPECT_FALSE(t.rep.with_setup);
    EXPECT_NE(t.said().find("it did NOT start again after the failure: no second attempt"), std::string::npos) << t.said();
    EXPECT_EQ(t.said().find("set up:"), std::string::npos) << t.said();
    // Halted, and all it wrote put back; none of the one-time set-up was written.
    EXPECT_TRUE(t.rep.restored) << t.said();
    EXPECT_EQ(t.card.reg[0x86d8] & kHalt, kHalt);
    t.expectAllAsBefore();
    EXPECT_FALSE(t.card.written.count(0x98f8));
    EXPECT_EQ(t.card.draws, 0u);
    EXPECT_TRUE(t.restUntouched());
}

}  // namespace
