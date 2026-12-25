// xdrm_radeon's try of the 3D engine's command processor, on a card made up
// here: its registers, its memory, and a processor that runs the ring once its
// two programs are loaded and it was told to start. It draws, too: three
// vertices as a rectangle or a triangle, from the texture and into the picture
// the commands named, in the layout they named.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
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
    // The 3D engine: a drawing context's registers, what a cleared one has,
    // textures and vertex buffers, and the rest the commands set.
    std::map<uint32_t, uint32_t> ctx, cleared, res, sampler, ctl;
    bool in_preamble = false, have_cleared = false, mode_control = false, context_control = false;
    uint32_t index_type = ~0u, instances = 0;
    unsigned syncs = 0;
    unsigned draws = 0;              // drawings asked for
    unsigned bad_draws = 0;          // of them, those with something missing or out of place
    bool hangs_on_state = false;     // the state's first command stops it, busy
    bool ignores_linear = false;     // it takes every picture as one in tiles
    bool tile_blocks = false;        // within a tile, blocks of 4x2 and not rows
    bool draws_nothing = false;
    bool no_triangles = false;       // rectangles only
    bool off_by_one = false;         // its rectangles are one pixel to the right
    bool needs_setup = false;        // it draws only once its tiling and export buffers are set by hand
    bool hang_without_setup = false; // and until then the state hangs it
    bool stays_hung = false;         // once hung, a reset doesn't help
    bool dead = false;               // hung

    Card() {
        reg[0x5428] = 512;
        reg[0x2024] = (((512u << 20) - 1) >> 24) << 16;
        reg[0x86d8] = kHalt;         // as the firmware leaves it
        reg[0x8010] = 0x00003828;
        reg[0xc104] = 0x00000a0f;
        reg[0x8760] = 0x00000101;
        reg[0x8500] = 0x12345678;
        reg[0x8c00] = 0x00000002;    // (anything: to see them put back)
        reg[0x8c18] = 0x10101060;
        reg[0x8958] = 0x00000001;
        reg[0x802c] = 0xc0000000;
        reg[0x9058] = 0x00000020;
        reg[0x8cf0] = 0x00001234;
        reg[0x28c58] = 0x0000000e;
    }
    uint32_t& word(uint64_t gpu) { return *reinterpret_cast<uint32_t*>(&mem[gpu - first]); }
    bool halted() { return (reg[0x86d8] & kHalt) != 0; }
    bool inScratch(uint64_t gpu, uint64_t bytes) const {
        return gpu >= first + kScratch && gpu + bytes <= first + kScratch + XR_ENGINE_SCRATCH;
    }
    float real(uint64_t gpu) { float f; std::memcpy(&f, &mem[gpu - first], 4); return f; }
    // Which word of a picture a pixel is: array mode 1 is row after row, 2 is
    // tiles of 8x8.
    uint32_t place(uint32_t mode, uint32_t pitch, uint32_t x, uint32_t y) const {
        if (mode == 1 && !ignores_linear) return y * pitch + x;
        const uint32_t in = tile_blocks ? ((x & 3) | (y & 1) << 2 | (x & 4) << 1 | (y & 6) << 3) : (y & 7) * 8 + (x & 7);
        return ((y / 8) * (pitch / 8) + x / 8) * 64 + in;
    }
    void draw(uint32_t count, uint32_t source) {
        ++draws;
        const uint32_t kind = reg[0x8958];
        // What the state before must have left.
        const uint64_t vs = static_cast<uint64_t>(ctx[0x2885c]) << 8, ps = static_cast<uint64_t>(ctx[0x28840]) << 8;
        bool ok = count == 3 && source == 2 && instances == 1 && index_type == 0 && mode_control && context_control &&
                  (kind == 0x11 || kind == 4) && ctx[0x28238] == 0xf && ctx[0x28808] == 0x00cc0010 && sampler[0] == 0x12 &&
                  reg[0x8c00] == 0xe4000003 && reg[0x8c18] == 0x14141480 && reg[0x8c20] == 0x002a002a &&
                  inScratch(vs, 64) && inScratch(ps, 80) && word(vs) == 4 && word(vs + 4) == 0x80800400 && word(ps) == 3 &&
                  ctx[0x28860] == 2 && ctx[0x28844] == 1 && ctx[0x2884c] == 2;
        // The picture drawn to, the texture, the vertices.
        const uint64_t to = static_cast<uint64_t>(ctx[0x28c60]) << 8, from = static_cast<uint64_t>(res[2]) << 8;
        const uint32_t pitch = (ctx[0x28c64] + 1) * 8, info = ctx[0x28c70];
        const uint32_t w = (ctx[0x28c78] & 0xffff) + 1, h = (ctx[0x28c78] >> 16) + 1, mode = (info >> 8) & 0xf;
        const uint32_t tpitch = (((res[0] >> 6) & 0xfff) + 1) * 8, tw = (res[0] >> 18) + 1, th = (res[1] & 0x3fff) + 1;
        const uint32_t tmode = res[1] >> 28;
        const uint64_t vb = res[0x580] | static_cast<uint64_t>(res[0x582] & 0xff) << 32;
        ok = ok && ((info >> 2) & 0x3f) == 0x1a && (mode == 1 || mode == 2) && pitch % 64 == 0 && h % 8 == 0 && w <= pitch &&
             ctx[0x28c68] == pitch * h / 64 - 1 && inScratch(to, pitch * h * 4ull);
        ok = ok && (res[0] & 7) == 1 && (res[7] & 0x3f) == 0x1a && res[7] >> 30 == 2 && (tmode == 1 || tmode == 2) &&
             res[4] == (0u << 16 | 1u << 19 | 2u << 22 | 3u << 25) && tw <= tpitch && inScratch(from, tpitch * th * 4ull);
        ok = ok && ((res[0x582] >> 8) & 0xff) == 16 && res[0x581] == 47 && res[0x587] >> 30 == 3 && inScratch(vb, 48);
        if (!ok) { ++bad_draws; return; }
        if (draws_nothing || (no_triangles && kind == 4)) return;
        if (needs_setup && (reg[0x98f8] == 0 || reg[0x900c] == 0)) return;
        double X[3], Y[3], S[3], T[3];
        for (int i = 0; i < 3; ++i) { X[i] = real(vb + i * 16); Y[i] = real(vb + i * 16 + 4); S[i] = real(vb + i * 16 + 8); T[i] = real(vb + i * 16 + 12); }
        const double area = (X[1] - X[0]) * (Y[2] - Y[0]) - (Y[1] - Y[0]) * (X[2] - X[0]);
        if (area == 0) return;
        const uint32_t sx1 = ctx[0x28030] & 0xffff, sy1 = ctx[0x28030] >> 16, sx2 = ctx[0x28034] & 0xffff, sy2 = ctx[0x28034] >> 16;
        for (uint32_t y = sy1; y < std::min(sy2, h); ++y)
            for (uint32_t x = sx1; x < std::min(sx2, w); ++x) {
                const double px = x + 0.5, py = y + 0.5;
                double b[3];
                bool in = true;
                for (int i = 0; i < 3; ++i) {
                    // The edge opposite vertex i; its side of the pixel's middle, inside being positive.
                    const int a = (i + 1) % 3, c = (i + 2) % 3;
                    double dx = X[c] - X[a], dy = Y[c] - Y[a], e = dx * (py - Y[a]) - dy * (px - X[a]);
                    if (area < 0) { dx = -dx; dy = -dy; e = -e; }
                    b[i] = e / std::fabs(area);
                    // On an edge: the triangle's if it is a left edge or a top one.
                    if (e < 0 || (e == 0 && !(dy < 0 || (dy == 0 && dx > 0)))) in = false;
                }
                if (kind == 0x11)   // the three are corners of a rectangle with level sides
                    in = px >= std::min({X[0], X[1], X[2]}) && px < std::max({X[0], X[1], X[2]}) &&
                         py >= std::min({Y[0], Y[1], Y[2]}) && py < std::max({Y[0], Y[1], Y[2]});
                if (!in) continue;
                const double s = b[0] * S[0] + b[1] * S[1] + b[2] * S[2], t = b[0] * T[0] + b[1] * T[1] + b[2] * T[2];
                const uint32_t tx = static_cast<uint32_t>(std::clamp(std::floor(s), 0.0, tw - 1.0));
                const uint32_t ty = static_cast<uint32_t>(std::clamp(std::floor(t), 0.0, th - 1.0));
                const uint32_t ox = x + (off_by_one && kind == 0x11 ? 1 : 0);
                word(to + place(mode, pitch, ox, y) * 4ull) = word(from + place(tmode, tpitch, tx, ty) * 4ull);
            }
    }
    void runRing() {
        if (dead || halted() || no_start || pfp.size() != 1120 || me.size() != 1376 || !reset_seen) return;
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
            else if (op == 0x10) continue;
            else if (!inited || d.size() != n) ++unknown;
            else if (op == 0x68) {
                for (size_t i = 1; i < d.size() && !wont_write; ++i) reg[0x8000 + (d[0] + i - 1) * 4] = d[i];
            } else if (op == 0x4a) {              // what follows is a cleared context's state; or: that was it
                if (hangs_on_state || (hang_without_setup && reg[0x98f8] == 0)) {
                    reg[0x8010] |= 1u << 31; reg[0x8700] = rp; dead = true; return;
                }
                if (d[0] == 2u << 28) { in_preamble = true; cleared.clear(); }
                else if (d[0] == 3u << 28 && in_preamble) { in_preamble = false; have_cleared = true; }
                else ++unknown;
            } else if (op == 0x69) {
                for (size_t i = 1; i < d.size(); ++i) {
                    const uint32_t r = 0x28000 + (d[0] + i - 1) * 4;
                    if (r >= 0x29000) { ++unknown; break; }
                    ctx[r] = d[i];
                    if (in_preamble) cleared[r] = d[i];
                }
            } else if (op == 0x12) {
                if (have_cleared) ctx = cleared; else ++unknown;
            } else if (op == 0x6d) {
                if (d.size() != 9 || d[0] % 8 != 0) ++unknown;
                for (size_t i = 1; i < d.size(); ++i) res[d[0] + i - 1] = d[i];
            } else if (op == 0x6e) {
                for (size_t i = 1; i < d.size(); ++i) sampler[d[0] + i - 1] = d[i];
            } else if (op == 0x6f) {
                for (size_t i = 1; i < d.size(); ++i) ctl[d[0] + i - 1] = d[i];
            } else if (op == 0x43) {
                if (d.size() == 4 && d[0] != 0) ++syncs; else ++unknown;
            } else if (op == 0x2a) index_type = d[0];
            else if (op == 0x2f) instances = d[0];
            else if (op == 0x18) mode_control = d[0] == 1;
            else if (op == 0x28) context_control = d.size() == 2;
            else if (op == 0x2d) {
                if (d.size() == 2) draw(d[0], d[1]); else ++unknown;
            } else ++unknown;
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
        case 0x8020:
            if (v & 1) {
                reset_seen = true; inited = false; reg[0x8700] = 0;
                if (!stays_hung) { dead = false; reg[0x8010] &= ~(1u << 31); }
            }
            reg[r] = v; return;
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
    std::map<uint32_t, uint32_t> before;
    int run() { before = card.reg; return xr_cp_try(&hw, &fw, &rep); }
    // Every register written reads as it did before (those of no lasting value read 0 both times).
    void expectAllAsBefore() {
        for (uint32_t r : card.written)
            EXPECT_EQ(card.rd(r), before.count(r) ? before[r] : 0u) << std::hex << "register 0x" << r;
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
