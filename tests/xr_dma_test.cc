// xdrm_radeon's look through programs' copies for the card's copy engine:
// what Mesa sends passes, with the addresses made the card's; what reaches
// outside its buffers, and what Mesa never sends, does not.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <random>
#include <string>
#include <vector>

#include "xr_dma.h"

namespace {

using Words = std::vector<uint32_t>;
constexpr xr_cs_card kTurks = {4, 256, 2};
constexpr uint32_t head(uint32_t cmd, uint32_t sub, uint32_t count) { return cmd << 28 | sub << 20 | count; }
// Two plain buffers, one high up; and one for a picture in tiles.
const xr_cs_buf kLow = {0x0'2000'0000, 64 * 1024}, kHigh = {0xfe'ffff'f000, 1 << 20}, kTiles = {0x12'3456'7000, 16384};

struct Copies {
    Words w;
    std::vector<xr_cs_buf> bufs;
    xr_cs_why why{};
    bool ok() { why = {}; return xr_dma_check(w.data(), static_cast<uint32_t>(w.size()), bufs.data(), static_cast<uint32_t>(bufs.size()), &kTurks, &why); }
    std::string said() const { return why.what ? why.what : ""; }
};

// A copy between buffers: so many words (or bytes) from `from` in the first to `to` in the second.
Words plain(uint32_t sub, uint32_t count, uint64_t from, uint64_t to) {
    return {head(3, sub, count), uint32_t(to), uint32_t(from), uint32_t(to >> 32), uint32_t(from >> 32)};
}

TEST(RadeonCopies, BetweenBuffersByWords) {
    Copies c{plain(0x00, 16, 0x200, 0x100), {kLow, kHigh}};
    ASSERT_TRUE(c.ok()) << c.said();
    EXPECT_EQ(c.w, (Words{head(3, 0, 16), 0xfffff100, 0x20000200, 0xfe, 0x00})) << "the card's addresses, written to and read from";
    // To the last word of each; and one more.
    c.w = plain(0x00, 16, 64 * 1024 - 64, (1 << 20) - 64);
    EXPECT_TRUE(c.ok()) << c.said();
    c.w = plain(0x00, 17, 64 * 1024 - 64, 0);
    EXPECT_FALSE(c.ok()); EXPECT_EQ(c.said(), "a copy from past the end of its buffer");
    c.w = plain(0x00, 17, 0, (1 << 20) - 64);
    EXPECT_FALSE(c.ok()); EXPECT_EQ(c.said(), "a copy to past the end of its buffer");
    c.w = plain(0x00, 16, 0x1'0000'0000, 0);
    EXPECT_FALSE(c.ok()) << "far outside";
    c.w = plain(0x00, 16, 0, 0xff'0000'0000);
    EXPECT_FALSE(c.ok());
    for (int word : {1, 2}) {                     // not on a word
        c.w = plain(0x00, 16, 0, 0); c.w[word] = 2;
        EXPECT_FALSE(c.ok()) << word;
    }
    for (int word : {3, 4}) {                     // bits the card would not see: the check must not either
        c.w = plain(0x00, 16, 0, 0); c.w[word] = 0x100;
        EXPECT_FALSE(c.ok()) << word;
    }
    // (In a buffer so large that the address without them would be inside it, too.)
    const xr_cs_buf huge = {0, 1ull << 42};
    for (int word : {3, 4}) {
        c = {plain(0x00, 16, 0, 0), {huge, huge}}; c.w[word] = 0x100;
        EXPECT_FALSE(c.ok()) << word; EXPECT_EQ(c.said(), "a copy: an address that isn't one");
    }
    c = {plain(0x00, 0, 0, 0), {kLow, kHigh}};
    EXPECT_FALSE(c.ok()) << "nothing to copy";
    c.w = plain(0x00, 16, 0, 0); c.w.pop_back();
    EXPECT_FALSE(c.ok()); EXPECT_EQ(c.said(), "a copy cut short");
}

TEST(RadeonCopies, BetweenBuffersByBytes) {
    Copies c{plain(0x40, 7, 0x201, 0x103), {kLow, kHigh}};
    ASSERT_TRUE(c.ok()) << c.said();
    EXPECT_EQ(c.w, (Words{head(3, 0x40, 7), 0xfffff103, 0x20000201, 0xfe, 0x00}));
    c.w = plain(0x40, 7, 64 * 1024 - 7, (1 << 20) - 7);
    EXPECT_TRUE(c.ok()) << c.said();
    c.w = plain(0x40, 8, 64 * 1024 - 7, 0);
    EXPECT_FALSE(c.ok());
    c.w = plain(0x40, 8, 0, (1 << 20) - 7);
    EXPECT_FALSE(c.ok());
    // The most one command copies.
    c.w = plain(0x40, 0xfffff, 0, 0); c.bufs = {kHigh, kHigh};
    EXPECT_TRUE(c.ok()) << c.said();
    c.bufs = {kHigh, kLow};
    EXPECT_FALSE(c.ok());
}

TEST(RadeonCopies, EachCopyTakesTheNextTwoBuffers) {
    Copies c{{}, {kLow, kHigh, kHigh, kLow}};
    for (const Words& w : {plain(0x00, 4, 0, 0x80000), Words{XR_DMA_NOP, XR_DMA_NOP}, plain(0x00, 4, 0x80000, 0)}) c.w.insert(c.w.end(), w.begin(), w.end());
    ASSERT_TRUE(c.ok()) << c.said();
    EXPECT_EQ(c.w[1], 0x0007f000u); EXPECT_EQ(c.w[2], 0x20000000u); EXPECT_EQ(c.w[3], 0xffu) << "(with the carry)";
    EXPECT_EQ(c.w[8], 0x20000000u); EXPECT_EQ(c.w[9], 0x0007f000u); EXPECT_EQ(c.w[10], 0u); EXPECT_EQ(c.w[11], 0xffu);
    // The second pair is the other way round: its first copy again does not fit.
    c.w = plain(0x00, 4, 0, 0x80000); c.w.insert(c.w.end(), c.w.begin(), c.w.begin() + 5);
    EXPECT_FALSE(c.ok()); EXPECT_EQ(c.why.word, 5u);
    // And with one buffer short, or none.
    c.w = plain(0x00, 4, 0, 0);
    for (size_t n : {size_t(1), size_t(0)}) { c.bufs.resize(n); EXPECT_FALSE(c.ok()); EXPECT_EQ(c.said(), "a copy without its two buffers"); }
    c.bufs = {kLow, kHigh, kLow};
    c.w = plain(0x00, 4, 0, 0); c.w.insert(c.w.end(), c.w.begin(), c.w.begin() + 5);
    EXPECT_FALSE(c.ok()) << "three for two copies";
}

TEST(RadeonCopies, OnlyWhatMesaSends) {
    Copies c{{}, {kLow, kHigh, kLow, kHigh}};
    const std::vector<Words> others = {
        {head(2, 0, 1), 0, 0, 0x12345678},                      // write a word
        {head(2, 0, 1), 0, 0, 0, 0}, {head(2, 0x40, 1), 0, 0, 0, 0}, {head(2, 0x08, 1), 0, 0, 0, 0, 0, 0, 0, 0},   // (were it read as a copy)
        {head(0xd, 0, 1), 0, 0, 0, 0}, {head(0, 0, 1), 0, 0, 0, 0}, {head(1, 0, 1), 0, 0, 0, 0}, {head(0xb, 0, 1), 0, 0, 0, 0},
        {head(0xd, 0, 4), 0, 0x12345678, 0},                    // fill
        {head(4, 0, 0), 0x20000000, 16},                        // commands elsewhere
        {head(5, 0, 0), 0}, {head(6, 0, 0), 0, 0, 1}, {head(7, 0, 0)},   // a semaphore, a "done" signal, an interrupt
        {head(9, 0, 0), 0x0e60, 1u << 20},                      // a register
        {head(3, 0x41, 0), 0, 0, 0, 0, 0, 0, 0, 0},             // the next generation's copies
        {head(3, 0x44, 0), 0, 0, 0, 0}, {head(3, 0x4c, 0), 0, 0, 0, 0}, {head(3, 0x01, 4), 0, 0, 0, 0},
        {0xf0000001}, {0xf0100000}, {0}, {0xffffffff},          // (nothing but the plain filler)
    };
    for (const Words& w : others) {
        c.w = w;
        EXPECT_FALSE(c.ok()) << std::hex << w[0];
        c.w = plain(0x00, 4, 0, 0); c.w.insert(c.w.end(), w.begin(), w.end());
        EXPECT_FALSE(c.ok()) << "after a good one: " << std::hex << w[0];
        EXPECT_EQ(c.why.word, 5u);
    }
    c.w = {};
    EXPECT_TRUE(c.ok()) << "(nothing is nothing wrong)";
}

// A picture in tiles of `pitch` by `high` pixels of 4 bytes, `layers` of them, and a copy of `rows` of its rows from row y on.
struct Tiles {
    uint32_t pitch = 64, high = 64, slice_high = 64, x = 0, y = 0, z = 0, rows = 64, log2_bytes = 2;
    uint32_t mode = 2, bank_w = 0, bank_h = 0, aspect = 0, banks = 2, base = 0;
    uint64_t rows_at = 0;
    bool detile = true;
    uint32_t count() const { return rows * pitch * (1u << log2_bytes) / 4; }
    Words words() const {
        return {head(3, 0x08, count()), base, (detile ? 1u << 31 : 0) | mode << 27 | log2_bytes << 24 | bank_h << 21 | bank_w << 18 | aspect << 16,
                (pitch / 8 - 1) | (high - 1) << 16, pitch * slice_high / 64 - 1, x | z << 18, y | 3u << 21 | banks << 25 | 1u << 28,
                uint32_t(rows_at), uint32_t(rows_at >> 32)};
    }
};

TEST(RadeonCopies, BetweenTilesAndRows) {
    Tiles t;
    Copies c{t.words(), {kTiles, kHigh}};        // out of the tiles, into rows
    ASSERT_TRUE(c.ok()) << c.said();
    EXPECT_EQ(c.w[1], 0x12345670u) << "the picture's address / 256";
    EXPECT_EQ(c.w[7], 0xfffff000u); EXPECT_EQ(c.w[8], 0xfeu);
    for (int i : {0, 2, 3, 4, 5, 6}) EXPECT_EQ(c.w[i], t.words()[i]) << i;
    // The other way: the rows are read, the tiles written.
    t.detile = false; t.rows_at = 0x1000;
    c = {t.words(), {kHigh, kTiles}};
    ASSERT_TRUE(c.ok()) << c.said();
    EXPECT_EQ(c.w[1], 0x12345670u); EXPECT_EQ(c.w[7], 0x00000000u); EXPECT_EQ(c.w[8], 0xffu) << "(a carry into the high byte)";
    c = {t.words(), {kTiles, kHigh}};
    EXPECT_FALSE(c.ok()) << "the buffers the wrong way round: the rows don't fit";
    // A part of it: some rows, from the middle of one.
    t = {}; t.y = 10; t.rows = 54; t.rows_at = (1 << 20) - 54 * 256;
    c = {t.words(), {kTiles, kHigh}};
    EXPECT_TRUE(c.ok()) << c.said();
    t.x = 8;
    c.w = t.words();
    EXPECT_FALSE(c.ok()) << "8 pixels further on, the last row is one too many"; EXPECT_EQ(c.said(), "a copy with tiles: rows outside the picture");
    t.rows = 53; t.x = 63;
    c.w = t.words(); c.w[0] += 1;                // (53 rows and a word: to the very end)
    EXPECT_TRUE(c.ok()) << c.said();
    c.w = t.words(); c.w[0] += 2;
    EXPECT_FALSE(c.ok());
}

TEST(RadeonCopies, ThePictureInTilesMustBeInItsBuffer) {
    const auto refused = [](const Tiles& t, xr_cs_buf tiles = kTiles) { Copies c{t.words(), {tiles, kHigh}}; return c.ok() ? std::string("let through") : c.said(); };
    Tiles t;
    EXPECT_EQ(refused(t), "let through");
    // Rows the picture doesn't have: Linux lets these through, and the engine goes outside the buffer.
    t = {}; t.y = 1;
    EXPECT_EQ(refused(t), "a copy with tiles: rows outside the picture");
    t = {}; t.y = 64; t.rows = 1;
    EXPECT_EQ(refused(t), "a copy with tiles: rows outside the picture");
    t = {}; t.y = 16383; t.rows = 1;
    EXPECT_EQ(refused(t), "a copy with tiles: rows outside the picture");
    t = {}; t.x = 64; t.rows = 1;
    EXPECT_EQ(refused(t), "a copy with tiles: rows outside the picture");
    t = {}; t.rows = 0;
    EXPECT_NE(refused(t), "let through");
    // A picture taller, wider, deeper or further on than the buffer holds.
    t = {}; t.high = 72;
    EXPECT_EQ(refused(t), "a copy with tiles: the picture is not whole tiles") << "taller than its layer";
    t = {}; t.high = t.slice_high = 72; t.rows = 1;
    EXPECT_EQ(refused(t), "a copy with tiles: the picture is not in its buffer");
    t = {}; t.pitch = 72; t.rows = 1;
    EXPECT_EQ(refused(t), "a copy with tiles: the picture is not in its buffer");
    t = {}; t.z = 1;
    EXPECT_EQ(refused(t), "a copy with tiles: the picture is not in its buffer");
    EXPECT_EQ(refused(t, {kTiles.at, 32768}), "let through");
    t.z = 2047;
    EXPECT_EQ(refused(t, {kTiles.at, 32768}), "a copy with tiles: the picture is not in its buffer");
    t = {}; t.base = 1;
    EXPECT_EQ(refused(t), "a copy with tiles: the picture is not in its buffer") << "256 bytes in";
    EXPECT_EQ(refused(t, {kTiles.at, 16384 + 4096}), "let through");
    t.base = 0xffffffff;
    EXPECT_EQ(refused(t, {kTiles.at, 1ull << 40}), "a copy with tiles: the picture is not in its buffer");
    t = {}; t.log2_bytes = 3; t.rows = 32;
    EXPECT_EQ(refused(t), "a copy with tiles: the picture is not in its buffer") << "pixels of 8 bytes";
    EXPECT_EQ(refused(t, {kTiles.at, 32768}), "let through");
    t.log2_bytes = 5;
    EXPECT_EQ(refused(t, {kTiles.at, 1 << 20}), "a copy with tiles: bits that mean nothing");
    // A layer that is not whole tiles: where its last rows are is not sure.
    t = {}; t.high = t.slice_high = 60; t.rows = 60;
    EXPECT_EQ(refused(t), "a copy with tiles: the picture is not whole tiles");
    t = {}; t.pitch = 48; t.slice_high = 64; t.rows = 1; t.high = 64;      // (48 * 64 pixels are whole tiles of 64)
    EXPECT_EQ(refused(t), "let through");
    t.slice_high = 32; t.high = 32; Words w = t.words(); w[4] += 1;        // 25 tiles of 64 pixels are no rows of 48
    { Copies c{w, {kTiles, kHigh}}; EXPECT_FALSE(c.ok()); EXPECT_EQ(c.said(), "a copy with tiles: the picture is not whole tiles"); }
    t = {}; t.pitch = 72; t.high = t.slice_high = 8; t.rows = 1; w = t.words(); w[4] = 9;   // 640 pixels: 8 rows of 72, and 64 more
    { Copies c{w, {{kTiles.at, 1 << 20}, kHigh}}; EXPECT_FALSE(c.ok()); EXPECT_EQ(c.said(), "a copy with tiles: the picture is not whole tiles"); }
    { Copies c{Tiles{}.words(), {kTiles, {0, 1ull << 42}}}; c.w[8] = 0x100; EXPECT_FALSE(c.ok()); EXPECT_EQ(c.said(), "a copy: an address that isn't one"); }
    // Layouts: tiles one after another, or spread over the banks; no other.
    for (uint32_t mode : {0u, 1u, 3u, 5u, 6u, 7u, 15u}) { t = {}; t.mode = mode; EXPECT_EQ(refused(t), "a copy with tiles: a layout that isn't known") << mode; }
    // Bits no field has.
    for (auto [word, bit] : {std::pair<int, uint32_t>{2, 1u << 0}, {2, 1u << 15}, {3, 1u << 11}, {3, 1u << 15}, {3, 1u << 30}, {4, 1u << 22}, {4, 1u << 31},
                             {5, 1u << 14}, {5, 1u << 17}, {5, 1u << 29}, {6, 1u << 14}, {6, 1u << 20}, {6, 1u << 24}, {6, 1u << 27}, {6, 1u << 29}, {8, 1u << 8}, {7, 1u << 1}}) {
        Copies c{Tiles{}.words(), {kTiles, kHigh}};
        c.w[word] |= bit;
        EXPECT_FALSE(c.ok()) << word << " " << std::hex << bit;
    }
}

// Spread over the banks, tiles come in blocks: on this card of 4 pipes, with 8 banks, 32 pixels wide and 64 high.
TEST(RadeonCopies, TilesSpreadOverTheBanks) {
    const auto refused = [](const Tiles& t, uint64_t size) { Copies c{t.words(), {{kTiles.at, size}, kHigh}}; return c.ok() ? std::string("let through") : c.said(); };
    Tiles t; t.mode = 4;
    EXPECT_EQ(refused(t, 16384), "let through");
    t.pitch = 48; t.rows = 1;
    EXPECT_EQ(refused(t, 1 << 20), "a copy with tiles: the picture is not whole tiles");
    t = {}; t.mode = 4; t.high = t.slice_high = t.rows = 32;
    EXPECT_EQ(refused(t, 1 << 20), "a copy with tiles: the picture is not whole tiles");
    // Twice as wide for their height: 64 by 32.
    t.aspect = 1;
    EXPECT_EQ(refused(t, 1 << 20), "let through");
    t.pitch = 96; t.rows = 1;
    EXPECT_EQ(refused(t, 1 << 20), "a copy with tiles: the picture is not whole tiles");
    // 16 banks of twice the height: 32 by 256.
    t = {}; t.mode = 4; t.banks = 3; t.bank_h = 1; t.high = t.slice_high = 256; t.rows = 1;
    EXPECT_EQ(refused(t, 1 << 20), "let through");
    t.high = t.slice_high = 128;
    EXPECT_EQ(refused(t, 1 << 20), "a copy with tiles: the picture is not whole tiles");
    // Banks eight times as wide: 256 by 64.
    t = {}; t.mode = 4; t.bank_w = 3; t.pitch = 256; t.rows = 1;
    EXPECT_EQ(refused(t, 1 << 20), "let through");
    t.pitch = 128;
    EXPECT_EQ(refused(t, 1 << 20), "a copy with tiles: the picture is not whole tiles");
    // Sizes of banks there are none of; a block that is no whole tiles high.
    for (int which : {0, 1}) { t = {}; t.mode = 4; (which ? t.bank_w : t.bank_h) = 4; EXPECT_EQ(refused(t, 1ull << 30), "a copy with tiles: a layout that isn't known"); }
    t = {}; t.mode = 4; t.banks = 0; t.aspect = 3; t.pitch = 256;          // 2 banks, 8 to 1: 8 * 1 * 2 / 8 rows
    EXPECT_EQ(refused(t, 1ull << 30), "a copy with tiles: a layout that isn't known");
}

// Whatever the words: when it is let through, every address in it lies in the buffer it was for.
TEST(RadeonCopies, WhatPassesStaysInside) {
    std::mt19937 rng(20261226);
    const auto any = [&](uint32_t n) { return static_cast<uint32_t>(rng() % n); };
    const std::vector<xr_cs_buf> bufs = {kLow, kHigh, kTiles, {0x40'0000'0000, 4096}};
    const auto in = [](const xr_cs_buf& b, uint64_t at, uint64_t bytes) { return at >= b.at && bytes <= b.size && at - b.at <= b.size - bytes; };
    unsigned passed = 0, plain_passed = 0, tiles_passed = 0;
    for (int round = 0; round < 300000; ++round) {
        Copies c;
        c.bufs = {bufs[any(4)], bufs[any(4)]};
        const bool tiles = any(2);
        if (tiles) {
            Tiles t;
            t.pitch = 8 * (1 + any(any(4) ? 16 : 2048)); t.slice_high = 8 * (1 + any(16)); t.high = 1 + any(any(4) ? t.slice_high : 16384);
            t.x = any(8) ? 0 : any(16384); t.y = any(any(2) ? t.high : 16384); t.z = any(4) ? 0 : any(2048);
            t.rows = 1 + any(t.high); t.log2_bytes = any(any(8) ? 3 : 8); t.mode = any(4) ? 2 : any(16);
            t.base = any(4) ? 0 : any(any(2) ? 64 : 1u << 31) ; t.detile = any(2); t.rows_at = 4ull * any(any(2) ? 4096 : 1u << 30);
            c.w = t.words();
            if (!any(6)) c.w[0] = (c.w[0] & 0xfff00000) | any(1u << 20);
        } else {
            const uint32_t sub = any(2) ? 0x00 : 0x40;
            c.w = plain(sub, any(any(2) ? 64 : 1u << 20), any(4) * 4ull + (sub ? any(4) : 0) + (any(2) ? any(1u << 20) & ~3u : 0), any(any(2) ? 4096 : 1u << 21) & (sub ? ~0u : ~3u));
        }
        if (!any(10)) c.w[1 + any(static_cast<uint32_t>(c.w.size()) - 1)] ^= 1u << any(32);
        const Words was = c.w;
        if (!c.ok()) continue;
        ++passed;
        const uint32_t count = c.w[0] & 0xfffff;
        if (((c.w[0] >> 20) & 0xff) != 0x08) {
            const uint64_t bytes = ((c.w[0] >> 20) & 0xff) == 0 ? count * 4ull : count;
            ASSERT_TRUE(in(c.bufs[1], c.w[1] | uint64_t(c.w[3]) << 32, bytes)) << round;
            ASSERT_TRUE(in(c.bufs[0], c.w[2] | uint64_t(c.w[4]) << 32, bytes)) << round;
            ++plain_passed;
        } else {
            const bool detile = c.w[2] >> 31;
            const xr_cs_buf& tb = c.bufs[detile ? 0 : 1];
            const xr_cs_buf& rb = c.bufs[detile ? 1 : 0];
            ASSERT_TRUE(in(rb, c.w[7] | uint64_t(c.w[8]) << 32, count * 4ull)) << round;
            // The whole picture, as another reading of the words has it: layers up to z of slice pixels.
            const uint64_t pixel = 1ull << ((c.w[2] >> 24) & 7), slice = (uint64_t(c.w[4]) + 1) * 64 * pixel, z = (c.w[5] >> 18) & 0x7ff;
            ASSERT_TRUE(in(tb, uint64_t(c.w[1]) << 8, (z + 1) * slice)) << round;
            const uint64_t pitch = ((c.w[3] & 0x7ff) + 1) * 8, y = c.w[6] & 0x3fff, x = c.w[5] & 0x3fff;
            ASSERT_LE((y * pitch + x) * pixel + count * 4ull, slice) << round << ": the rows copied are in the layer";
            ++tiles_passed;
        }
        (void)was;
    }
    EXPECT_GT(plain_passed, 5000u); EXPECT_GT(tiles_passed, 1500u);
    std::printf("  %u of 300000 let through\n", passed);
}

}  // namespace
