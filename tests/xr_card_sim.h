// A Radeon made up for the tests of xdrm_radeon's tries: its registers, its
// video memory, and a command processor that runs the ring once its two
// programs are loaded and it was told to start. It draws, too: three vertices
// as a rectangle or a triangle, from the texture and into the picture the
// commands named, in the layout they named. And it has a page table: with it
// on, what the processor reads and writes outside video memory goes through
// the table to pages of the machine's memory.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#ifndef XR_CARD_SIM_H
#define XR_CARD_SIM_H

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "xr_cp.h"

namespace xr_card_sim {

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
    std::vector<uint32_t> strangers; // their first words
    unsigned indexed_draws = 0;      // (not drawn)
    unsigned fills = 0;              // of memory, by a program
    // The copy engine: no firmware; a ring of its own.
    unsigned copy_jobs = 0, copy_copies = 0, copy_resets = 0;
    unsigned copy_unknown = 0;       // commands it doesn't know: it hangs there
    bool copies_hang = false;
    bool fault_sticks = false;       // what the page table refused is not forgotten when told to
    unsigned copy_busy_reads = 0;    // it says "busy" so many times more, with all read
    std::vector<std::vector<uint32_t>> tiled;   // its copies between tiles and rows
    unsigned tiled_outside = 0;      // of those, bytes outside the picture they describe
    unsigned tiled_jumbled = 0;      // and those done when it was not told how the 3D engine lays out tiles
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
    bool hangs_on_linear = false;    // a drawing to a picture in rows hangs it, fetching
    bool hangs_on_tiles = false;     // one to a picture in tiles does
    unsigned whole_resets = 0;       // of all the 3D engine
    bool dead = false;               // hung
    // The machine's own memory, by the page's address on the bus; and the
    // card's page table, through which alone it reaches that.
    std::map<uint64_t, std::vector<uint8_t>> sys;
    std::vector<uint8_t> remembered; // the table and its registers, when last told to forget them
    unsigned faults = 0;             // accesses the table refused
    unsigned stale_table = 0;        // the table used while not as the card remembers it
    unsigned wild = 0;               // accesses to memory nobody gave it, or to no memory at all
    unsigned fb_lost = 0;            // register writes after which video memory was not reached as before
    bool table_dead = false;         // the table never takes effect
    bool table_reads_only = false;   // what it writes through the table goes nowhere
    bool copies_by_block = false;    // it copies its read pointer out only every 4 KB of ring
    bool forget_fails = false;       // told to forget the table, it says it could not
    uint64_t valid_bit = 1ull << 0, readable_bit = 1ull << 5, writeable_bit = 1ull << 6;   // of an entry
    std::function<uint64_t(uint64_t)> lowToReal;   // but for some, which go by another
    bool lose_copies = false;        // it doesn't do them
    bool pointers = false;           // a page's address on the bus is the test's own pointer to it
    unsigned copies = 0, hang_copies = 0;   // memory copied; so many of those hang it first
    uint32_t stuck = 0;              // a register that takes one write and no more
    bool stuck_now = false;
    uint32_t deaf = 0;               // a register that takes no write at all
    // Interrupts: what happened goes into a ring in memory, one message says so, and
    // the next comes only once the card was told how far the ring was read.
    std::vector<uint32_t> rlc;       // the program they need
    unsigned rlc_running = 0;        // words of it loaded while it ran
    void (*message)(void*) = nullptr;
    void* message_arg = nullptr;
    bool armed = true, no_message = false;
    unsigned messages = 0, signals = 0;
    bool no_signals = false;         // "done" signals are never written
    bool hangs_on_draw = false;
    bool programs = false;           // drawings may be from and to anywhere it reaches
    unsigned indirect = 0;           // times it ran commands that aren't in the ring
    std::vector<std::vector<uint32_t>> ran;   // those, if asked for
    bool keep_ran = false;
    void deliver() {
        if (!armed || no_message || message == nullptr || reg[0x3e0c] == reg[0x3e08]) return;
        armed = false;
        ++messages;
        message(message_arg);
    }
    void happened(uint32_t source) {
        if (rlc.size() != 768 || !(reg[0x3f00] & 1) || !(reg[0x3e18] & 1) || !(reg[0x3e00] & 1)) return;
        const uint32_t bytes = 4u << ((reg[0x3e00] >> 1) & 0x1f);
        const uint32_t wp = reg[0x3e0c] & (bytes - 1) & ~15u;
        const uint64_t base = static_cast<uint64_t>(reg[0x3e04]) << 8;
        for (uint32_t i = 0; i < 4; ++i) store(base + wp + i * 4, i == 0 ? source : 0);
        const uint32_t next = (wp + 16) & (bytes - 1);
        reg[0x3e0c] = next | (next == reg[0x3e08] || (reg[0x3e0c] & 1) ? 1 : 0);   // full: the oldest is lost
        deliver();
    }

    Card() {
        reg[0x5428] = 512;
        reg[0x2024] = (((512u << 20) - 1) >> 24) << 16;
        reg[0x86d8] = kHalt;         // as the firmware leaves it
        reg[0x8010] = 0x00003828;
        reg[0xd034] = 1;             // the copy engine: idle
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
        // The memory controller as the firmware of the iMac leaves it: the system
        // aperture never set, every L1 TLB off.
        reg[0x2034] = reg[0x2038] = reg[0x203c] = 0;
        reg[0x2654] = reg[0x2658] = reg[0x265c] = 0x01560000;
        reg[0x2234] = reg[0x2238] = reg[0x223c] = reg[0x2240] = 0x01568000;
        reg[0x1400] = 0x0005c002;
    }
    // --- The page table. ---
    static constexpr uint32_t kTlb[7] = {0x2654, 0x2658, 0x265c, 0x2234, 0x2238, 0x223c, 0x2240};
    uint32_t regOr0(uint32_t r) const { const auto i = reg.find(r); return i == reg.end() ? 0 : i->second; }
    bool tableOn() const {
        if (table_dead || !(regOr0(0x1410) & 1)) return false;
        for (uint32_t r : kTlb)
            if ((regOr0(r) & 0x19) != 0x19) return false;        // on, and for all outside the system aperture
        return true;
    }
    // Video memory is reached as the firmware had it: no control says otherwise, or
    // all that are on leave the system aperture alone and that covers the video
    // memory the card has. Looked at after every register write, whichever.
    bool fbReached() const {
        const uint64_t lo = static_cast<uint64_t>(regOr0(0x2034)) << 12, hi = static_cast<uint64_t>(regOr0(0x2038)) << 12 | 0xfff;
        const uint64_t last = first + std::min<uint64_t>(512, regOr0(0x5428)) * (1ull << 20) - 1;
        for (uint32_t r : kTlb) {
            const uint32_t v = regOr0(r);
            if (!(v & 1)) continue;
            if ((v & 0x18) != 0x18 || lo > first || hi < last) return false;
        }
        return true;
    }
    std::vector<uint8_t> tableNow() {
        std::vector<uint8_t> t;
        for (uint32_t r : {0x1410u, 0x153cu, 0x155cu, 0x157cu}) for (int i = 0; i < 4; ++i) t.push_back(static_cast<uint8_t>(reg[r] >> (8 * i)));
        const uint64_t at = (static_cast<uint64_t>(reg[0x153c]) << 12) - first;
        const uint64_t bytes = (static_cast<uint64_t>(reg[0x157c]) - reg[0x155c] + 1) * 8;
        if (reg[0x157c] >= reg[0x155c] && at + bytes <= mem.size()) t.insert(t.end(), mem.begin() + at, mem.begin() + at + bytes);
        return t;
    }
    uint64_t entry(uint64_t n) { uint64_t e; std::memcpy(&e, &mem[(static_cast<uint64_t>(reg[0x153c]) << 12) - first + n * 8], 8); return e; }
    // The table's registers, and the entry of this page, are what the card last looked at.
    bool asRemembered(uint64_t page) {
        size_t i = 0;
        for (uint32_t r : {0x1410u, 0x153cu, 0x155cu, 0x157cu}) for (int k = 0; k < 4; ++k, ++i)
            if (i >= remembered.size() || remembered[i] != static_cast<uint8_t>(reg[r] >> (8 * k))) return false;
        if (page < reg[0x155c] || page > reg[0x157c]) return true;
        const uint64_t n = page - reg[0x155c], e = entry(n);
        return 16 + n * 8 + 8 <= remembered.size() && std::memcmp(&remembered[16 + n * 8], &e, 8) == 0;
    }
    // An access the table refuses is noted, and goes to the page the card was
    // given for that. (Assumed: what the real card does then isn't in Linux's files.)
    uint8_t* refused(uint64_t gpu, uint32_t why) {
        ++faults;
        reg[0x14d8] = why; reg[0x14f8] = static_cast<uint32_t>(gpu >> 12);
        const auto p = sys.find(static_cast<uint64_t>(reg[0x1518]) << 12);
        if (p == sys.end()) { ++wild; return nullptr; }
        return p->second.data() + (gpu & 0xffc);
    }
    // Where a word the card reads or writes is; null if nowhere.
    uint8_t* at(uint64_t gpu, bool write) {
        if (gpu >= first && gpu + 4 <= first + mem.size()) return &mem[gpu - first];
        if (!tableOn()) { ++wild; return nullptr; }
        const uint64_t page = gpu >> 12;
        if (!asRemembered(page)) ++stale_table;
        if (page < reg[0x155c] || page > reg[0x157c]) return refused(gpu, 1u << 0);
        const uint64_t e = entry(page - reg[0x155c]);
        if (!(e & valid_bit) || !(e & 2)) return refused(gpu, 1u << 3);  // valid; and a page of the machine's
        if (!(e & (write ? writeable_bit : readable_bit))) return refused(gpu, write ? 1u << 5 : 1u << 4);
        if (write && table_reads_only) return nullptr;
        if (pointers) {
            const uint64_t page_at = e & ~0xfffull;
            return reinterpret_cast<uint8_t*>(lowToReal ? lowToReal(page_at) : page_at) + (gpu & 0xffc);
        }
        const auto p = sys.find(e & 0xfffffff000ull);
        if ((e >> 40) != 0 || p == sys.end()) { ++wild; return nullptr; }
        return p->second.data() + (gpu & 0xffc);
    }
    uint32_t fetch(uint64_t gpu) { uint32_t v = 0; if (const uint8_t* p = at(gpu, false)) std::memcpy(&v, p, 4); return v; }
    void store(uint64_t gpu, uint32_t v) { if (uint8_t* p = at(gpu, true)) std::memcpy(p, &v, 4); }
    // --- The rest. ---
    uint32_t& word(uint64_t gpu) { return *reinterpret_cast<uint32_t*>(&mem[gpu - first]); }
    bool halted() { return (reg[0x86d8] & kHalt) != 0; }
    bool inScratch(uint64_t gpu, uint64_t bytes) const {
        return gpu >= first + kScratch && gpu + bytes <= first + kScratch + XR_ENGINE_SCRATCH;
    }
    bool reaches(uint64_t gpu, uint64_t bytes, bool write) {
        if (!programs) return inScratch(gpu, bytes);
        for (uint64_t a = gpu & ~4095ull; a < gpu + bytes; a += 4096) {
            const unsigned was = faults + wild;
            if (at(a, write) == nullptr || faults + wild != was) return false;
        }
        return true;
    }
    uint32_t get(uint64_t gpu) { return programs ? fetch(gpu) : word(gpu); }
    void put(uint64_t gpu, uint32_t v) { if (programs) store(gpu, v); else word(gpu) = v; }
    float real(uint64_t gpu) { const uint32_t v = get(gpu); float f; std::memcpy(&f, &v, 4); return f; }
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
                  reaches(vs, 64, false) && reaches(ps, 80, false) && get(vs) == 4 && get(vs + 4) == 0x80800400 && get(ps) == 3 &&
                  ctx[0x28860] == 2 && ctx[0x28844] == 1 && ctx[0x2884c] == 2;
        // The picture drawn to, the texture, the vertices.
        const uint64_t to = static_cast<uint64_t>(ctx[0x28c60]) << 8, from = static_cast<uint64_t>(res[2]) << 8;
        const uint32_t pitch = (ctx[0x28c64] + 1) * 8, info = ctx[0x28c70];
        const uint32_t w = (ctx[0x28c78] & 0xffff) + 1, h = (ctx[0x28c78] >> 16) + 1, mode = (info >> 8) & 0xf;
        const uint32_t tpitch = (((res[0] >> 6) & 0xfff) + 1) * 8, tw = (res[0] >> 18) + 1, th = (res[1] & 0x3fff) + 1;
        const uint32_t tmode = res[1] >> 28;
        const uint64_t vb = res[0x580] | static_cast<uint64_t>(res[0x582] & 0xff) << 32;
        ok = ok && ((info >> 2) & 0x3f) == 0x1a && (mode == 1 || mode == 2) && pitch % 64 == 0 && h % 8 == 0 && w <= pitch &&
             ctx[0x28c68] == pitch * h / 64 - 1 && reaches(to, pitch * h * 4ull, true);
        ok = ok && (res[0] & 7) == 1 && (res[7] & 0x3f) == 0x1a && res[7] >> 30 == 2 && (tmode == 1 || tmode == 2) &&
             res[4] == (0u << 16 | 1u << 19 | 2u << 22 | 3u << 25) && tw <= tpitch && reaches(from, tpitch * th * 4ull, false);
        ok = ok && ((res[0x582] >> 8) & 0xff) == 16 && res[0x581] == 47 && res[0x587] >> 30 == 3 && reaches(vb, 48, false);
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
                put(to + place(mode, pitch, ox, y) * 4ull, get(from + place(tmode, tpitch, tx, ty) * 4ull));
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
            const uint32_t v = deaf_in_vram ? 0 : fetch(base + rp * 4ull);
            rp = (rp + 1) & (words - 1);
            return v;
        };
        if (!runCommands(next, [&] { return rp != wp; }, rp, false)) return;
        reg[0x8700] = rp;
        // Its read pointer is copied out to memory, unless told not to.
        if (!(reg[0xc104] & (1u << 27)))
            store(reg[0xc10c] | static_cast<uint64_t>(reg[0xc110] & 0xff) << 32, copies_by_block ? rp & ~1023u : rp);
    }
    // Tiles of 8 by 8 pixels, one after another; spread over the banks, the tiles of a row the other way round
    // (which is not how the card has them: but they are elsewhere, and come back).
    void copyTiled(const std::vector<uint32_t>& w) {
        const uint64_t base = static_cast<uint64_t>(w[1]) << 8, rows = w[7] | static_cast<uint64_t>(w[8] & 0xff) << 32;
        const uint64_t pixel = 1ull << ((w[2] >> 24) & 7), pitch = ((w[3] & 0x7ff) + 1) * 8, slice = (static_cast<uint64_t>(w[4]) + 1) * 64;
        const uint64_t x = w[5] & 0x3fff, z = (w[5] >> 18) & 0x7ff, y = w[6] & 0x3fff, bytes = (w[0] & 0xfffff) * 4ull;
        const bool detile = w[2] >> 31, spread = ((w[2] >> 27) & 0xf) == 4;
        if (reg[0xd0b8] != reg[0x98f8] || reg[0x98f8] == 0) ++tiled_jumbled;
        for (uint64_t i = 0; i < bytes; ++i) {
            const uint64_t in_row = (x * pixel + i) % (pitch * pixel), row = y + (x * pixel + i) / (pitch * pixel);
            uint64_t col = in_row / pixel, tile = col / 8;
            if (spread) tile = pitch / 8 - 1 - tile;
            const uint64_t in_slice = (((row / 8) * (pitch / 8) + tile) * 64 + row % 8 * 8 + col % 8) * pixel + in_row % pixel;
            if (in_slice >= slice * pixel) { ++tiled_outside; continue; }
            const uint64_t t = base + z * slice * pixel + in_slice, r = rows + i;
            uint8_t* from = at((detile ? t : r) & ~3ull, false);
            uint8_t* to = at((detile ? r : t) & ~3ull, true);
            if (from != nullptr && to != nullptr) to[(detile ? r : t) & 3] = from[(detile ? t : r) & 3];
        }
    }
    void runCopies() {
        if (!(reg[0xd000] & 1)) return;
        const uint32_t words = 1u << ((reg[0xd000] >> 1) & 0x1f), end = (reg[0xd00c] >> 2) & (words - 1);
        const uint64_t base = static_cast<uint64_t>(reg[0xd004]) << 8;
        uint32_t rp = (reg[0xd008] >> 2) & (words - 1);
        if (rp == end) return;
        ++copy_jobs;
        while (rp != end) {
            if (copies_hang) { reg[0xd034] = 0; reg[0xd008] = rp << 2; return; }
            std::vector<uint32_t> w;
            const auto take = [&](uint32_t n) { while (w.size() < n && rp != end) { w.push_back(fetch(base + rp * 4ull)); rp = (rp + 1) & (words - 1); } return w.size() == n; };
            take(1);
            const uint32_t h = w[0], sub = (h >> 20) & 0xff, count = h & 0xfffff;
            if (h == 0xf0000000) continue;
            if (h >> 28 == 3 && (sub == 0x00 || sub == 0x40) && take(5)) {
                uint64_t b = w[1] | static_cast<uint64_t>(w[3] & 0xff) << 32, a = w[2] | static_cast<uint64_t>(w[4] & 0xff) << 32;
                ++copy_copies;
                for (uint64_t left = sub == 0 ? count * 4ull : count, n = 0; left != 0; left -= n, a += n, b += n) {
                    n = std::min({left, 4096 - (a & 4095), 4096 - (b & 4095)});
                    const uint8_t* x = at(a & ~3ull, false);
                    uint8_t* y = at(b & ~3ull, true);
                    if (x != nullptr && y != nullptr) std::memmove(y + (b & 3), x + (a & 3), n);
                }
            } else if (h >> 28 == 3 && sub == 0x08 && take(9)) { tiled.push_back(w); copyTiled(w); }
            else { ++copy_unknown; reg[0xd034] = 0; reg[0xd008] = rp << 2; return; }
        }
        reg[0xd008] = rp << 2;
        reg[0xd034] = 1;
    }
    // False: it hangs there.
    bool runCommands(const std::function<uint32_t()>& next, const std::function<bool()>& more, const uint32_t& rp, bool inner) {
        uint32_t last = 0;
        unsigned known = unknown;
        const auto note = [&] { if (unknown != known) strangers.push_back(last); known = unknown; };
        while (more()) {
            note();
            const uint32_t h = last = next();
            if (h >> 30 == 2 && inner) continue;                       // a filler
            if (h >> 30 != 3) { ++unknown; reg[0x8700] = rp; return false; }   // it hangs there
            const uint32_t op = (h >> 8) & 0xff, n = ((h >> 16) & 0x3fff) + 1;
            std::vector<uint32_t> d;
            for (uint32_t i = 0; i < n && more(); ++i) d.push_back(next());
            if (op == 0x44) inited = d.size() == 6 && d[0] == 1 && d[2] == 7;
            else if (op == 0x10) continue;
            else if (!inited || d.size() != n) ++unknown;
            else if (op == 0x32) {                // commands elsewhere: whole eights of words
                if (inner || d.size() != 3 || (d[0] & 3) || d[1] > 0xff || d[2] == 0 || d[2] % 8 != 0 || (d[2] >> 20)) { ++unknown; continue; }
                ++indirect;
                const uint64_t from = d[0] | static_cast<uint64_t>(d[1]) << 32;
                uint32_t at_word = 0;
                if (keep_ran) { ran.emplace_back(); for (uint32_t i = 0; i < d[2]; ++i) ran.back().push_back(fetch(from + i * 4ull)); }
                if (!runCommands([&] { return fetch(from + at_word++ * 4ull); }, [&] { return at_word < d[2]; }, rp, true)) return false;
                known = unknown;                  // (noted in there)
            } else if (op == 0x68) {
                for (size_t i = 1; i < d.size() && !wont_write; ++i) {
                    const uint32_t r = 0x8000 + (d[0] + i - 1) * 4;
                    reg[r] = d[i];
                    // A scratch register it writes is copied out to memory, if asked for.
                    if (r >= 0x8500 && r < 0x8520 && (reg[0x8540] >> ((r - 0x8500) / 4) & 1))
                        store((static_cast<uint64_t>(reg[0x8544]) << 8) + (r - 0x8500), d[i]);
                }
            } else if (op == 0x4a) {              // what follows is a cleared context's state; or: that was it
                if (hangs_on_state || (hang_without_setup && reg[0x98f8] == 0)) {
                    reg[0x8010] |= 1u << 31; reg[0x8700] = rp; dead = true; return false;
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
                if (d.size() % 8 != 1 || d[0] % 8 != 0) ++unknown;
                for (size_t i = 1; i < d.size(); ++i) res[d[0] + i - 1] = d[i];
            } else if (op == 0x6e) {
                for (size_t i = 1; i < d.size(); ++i) sampler[d[0] + i - 1] = d[i];
            } else if (op == 0x6f) {
                for (size_t i = 1; i < d.size(); ++i) ctl[d[0] + i - 1] = d[i];
            } else if (op == 0x43) {
                if (d.size() == 4 && d[0] != 0) ++syncs; else ++unknown;
            } else if (op == 0x47) {              // once all before is done: a number to memory, and an interrupt
                // A program's: any event; a number of 32 or 64 bits, or the time; or nothing written.
                if (inner && d.size() == 5 && (d[0] >> 8) == 5 && (d[2] >> 29) <= 3) {
                    const uint64_t to = d[1] | static_cast<uint64_t>(d[2] & 0xff) << 32;
                    if ((d[2] >> 29) == 0) continue;
                    store(to, (d[2] >> 29) == 3 ? static_cast<uint32_t>(clock) : d[3]);
                    if ((d[2] >> 29) != 1) store(to + 4, (d[2] >> 29) == 3 ? static_cast<uint32_t>(clock >> 32) : d[4]);
                    continue;
                }
                if (d.size() != 5 || d[0] != (0x14u | 5u << 8) || (d[2] >> 29) != 1) { ++unknown; continue; }
                if (no_signals) continue;
                ++signals;
                store(d[1] | static_cast<uint64_t>(d[2] & 0xff) << 32, d[3]);
                if (((d[2] >> 24) & 3) == 2 && (reg[0xc124] & 1u << 26)) happened(181);
            } else if (op == 0x41) {              // copy memory
                // A program's may fill instead: the first word, over and over.
                if (inner && d.size() == 5 && (d[1] & 0x7fffff00) == 2u << 29 && !(d[3] & ~0xffu) && !(d[4] >> 21)) {
                    for (uint64_t to = d[2] | static_cast<uint64_t>(d[3]) << 32, n = 0; n + 4 <= d[4]; n += 4) store(to + n, d[0]);
                    ++fills;
                    continue;
                }
                if (d.size() != 5 || (d[1] & 0x7fffff00) || (d[3] & ~0xffu) || (d[4] >> 21) || (d[4] % 4 && !inner)) { ++unknown; continue; }
                if (hang_copies != 0) { --hang_copies; reg[0x8010] |= 1u << 31 | 1u << 29; reg[0x8700] = rp; dead = true; return false; }
                ++copies;
                if (lose_copies) continue;
                uint64_t a = d[0] | static_cast<uint64_t>(d[1] & 0xff) << 32, b = d[2] | static_cast<uint64_t>(d[3]) << 32;
                for (uint64_t left = d[4], n = 0; left != 0; left -= n, a += n, b += n) {
                    n = std::min({left, 4096 - (a & 4095), 4096 - (b & 4095)});
                    const uint8_t* x = at(a, false);
                    uint8_t* y = at(b, true);
                    if (x != nullptr && y != nullptr) std::memmove(y, x, n);
                }
            } else if (op == 0x3c) {              // wait for a word in memory
                if (inner && d.size() == 6 && d[0] == 0x03) continue;   // (for a register: it is so at once)
                if (d.size() != 6 || d[0] != 0x13) { ++unknown; continue; }
                if ((fetch(d[1] | static_cast<uint64_t>(d[2] & 0xff) << 32) & d[4]) != d[3]) {
                    reg[0x8010] |= 1u << 31 | 1u << 29; reg[0x8700] = rp; dead = true; return false;
                }
            } else if (op == 0x2a) index_type = d[0];
            else if (op == 0x2f) instances = d[0];
            else if (op == 0x3d && inner) {       // a word (32 bits asked for) to memory
                if (d.size() != 4 || (d[0] & 7) || !(d[1] & 1u << 18)) ++unknown;
                else store(d[0] | static_cast<uint64_t>(d[1] & 0xff) << 32, d[2]);
            } else if (op == 0x46 && inner) { if (d.size() != 1 && d.size() != 3) ++unknown; }   // an event; or one that writes to memory
            else if (op == 0x2b && inner) { if (d.size() == 4) ++indexed_draws; else ++unknown; }         // a draw by a list of corners
            else if (op == 0x34 && inner) { if (d.size() != 5) ++unknown; }                               // where a buffer of results has got to
            else if (op == 0x15 && inner) { if (d.size() != 4) ++unknown; }                               // a computation
            else if (op == 0x6b && inner) { if (d.size() < 2 || d[0] + d.size() - 1 > 32) ++unknown; }         // the yes-or-no constants of shaders
            else if (op == 0x13 && inner) { if (d.size() != 1) ++unknown; }                               // how many corners a list may have
            else if (op == 0x2e && inner) { if (d.size() < 3) ++unknown; else ++indexed_draws; }          // a draw by corners given with it
            else if (op == 0x42 && inner) { if (d.size() != 1) ++unknown; }                               // the two processors of commands in step
            else if (op == 0x6c && inner) { if (d.size() < 2 || d[0] + d.size() - 1 > 192) ++unknown; }        // loop counters of shaders
            else if (op == 0x18) mode_control = d[0] == 1;
            else if (op == 0x28) context_control = d.size() == 2;
            else if (op == 0x2d) {
                const uint32_t mode = (ctx[0x28c70] >> 8) & 0xf;
                if (hangs_on_draw || (hangs_on_linear && mode == 1) || (hangs_on_tiles && mode == 2)) {
                    reg[0x8010] |= 1u << 31 | 1u << 29 | 1u << 14; reg[0x8700] = rp; dead = true; return false;
                }
                if (d.size() == 2) draw(d[0], d[1]); else ++unknown;
            } else ++unknown;
        }
        note();
        return true;
    }
    // Only the first 128 KB of registers is mapped, as on the card: beyond it the CPU would
    // fault. Those above are reached through the index (0) and data (4) pair.
    uint32_t index = 0;
    static void beyond(uint32_t r) {
        std::fprintf(stderr, "register 0x%x read or written beyond the 128 KB that is mapped\n", r);
        std::abort();
    }
    uint32_t rd(uint32_t r) {
        if (r == 4) return rdAny(index);
        if (r >= 0x20000) beyond(r);
        return rdAny(r);
    }
    void wr(uint32_t r, uint32_t v) {
        if (r == 0) { index = v; return; }
        if (r == 4) { wrAny(index, v); return; }
        if (r >= 0x20000) beyond(r);
        wrAny(r, v);
    }
    uint32_t rdAny(uint32_t r) {
        clock += 1000;
        if (r == 0xd034 && copy_busy_reads != 0) { --copy_busy_reads; return 0; }
        return reg.count(r) ? reg[r] : 0;
    }
    void wrAny(uint32_t r, uint32_t v) {
        written.insert(r);
        clock += 1000;
        if (r == stuck) { if (stuck_now) return; stuck_now = true; }
        if (r != 0 && r == deaf) return;
        switch (r) {
        case 0x1470:                 // forget what you remember of the table
            if ((v & 0xf) == 1) { remembered = tableNow(); reg[r] = forget_fails ? 2u << 4 : 1u << 4; }
            return;
        case 0x5480: flushed = true; return;
        case 0x3f2c: if (v == 0 && rlc.size() == 768) return; if (v == 0) rlc.clear(); reg[r] = v; return;
        case 0x3f30: if (reg[0x3f00] & 1) ++rlc_running; if (reg[0x3f2c] == 0) rlc.clear(); rlc.push_back(v); return;
        case 0x3e08: reg[r] = v; armed = true; deliver(); return;
        case 0x3e00: if (v & 1u << 31) reg[0x3e0c] &= ~1u; reg[r] = v & ~(1u << 31); return;
        case 0xc154: if (!halted()) ++loaded_running; pfp.push_back(v); return;
        case 0xc160: if (!halted()) ++loaded_running; me.push_back(v); return;
        case 0xc150: case 0xc15c: case 0xc158: return;
        case 0x8020:
            if (v & 1) {
                reset_seen = true; inited = false; reg[0x8700] = 0; reg[0xc124] = 0;
                const bool whole = (v & 0x7f6b) == 0x7f6b;     // what fetches textures, too
                whole_resets += whole;
                if (!stays_hung && (whole || !(reg[0x8010] & 1u << 14))) {
                    dead = false; reg[0x8010] &= ~(1u << 31 | 1u << 29 | 1u << 14);
                }
            }
            reg[r] = v; return;
        case 0xc108: if (reg[0xc104] & (1u << 31)) reg[0x8700] = v; return;
        case 0x1430: if (v & 1) { if (!fault_sticks) reg[0x14d8] = reg[0x14f8] = 0; } return;   // forget what was refused
        case 0x0e60: if (v & 1u << 20) { ++copy_resets; reg[0xd008] = reg[0xd00c] = 0; reg[0xd034] = 1; } break;
        case 0xd00c: reg[r] = v; runCopies(); return;
        case 0x8540: if (sticky && v != 0) return; break;
        default: break;
        }
        reg[r] = v;
        if (!fbReached()) ++fb_lost;
        if (r == 0xc114 || r == 0x86d8) runRing();
    }
};

inline uint32_t rd(void* a, uint32_t r) { return static_cast<Card*>(a)->rd(r); }
inline void wr(void* a, uint32_t r, uint32_t v) { static_cast<Card*>(a)->wr(r, v); }
inline void delay(void* a, unsigned us) { static_cast<Card*>(a)->clock += us * 1000ull; }
inline uint64_t now(void* a) { return static_cast<Card*>(a)->clock; }
inline void say(void* a, const char* line) { static_cast<Card*>(a)->log.emplace_back(line); }

}  // namespace xr_card_sim

#endif
