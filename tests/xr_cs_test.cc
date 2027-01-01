// xdrm_radeon's look through programs' commands: what Mesa sends passes, with
// the addresses made the card's; what reaches outside its buffers does not.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <functional>
#include <initializer_list>
#include <array>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "xr_cs.h"

namespace {

using Words = std::vector<uint32_t>;
constexpr uint32_t pkt(uint32_t op, uint32_t n) { return 3u << 30 | (n - 1) << 16 | op << 8; }
constexpr xr_cs_card kTurks = {4, 256, 2};

enum Buf : uint32_t { kPicture, kTexture, kVertices, kShaders, kIndices, kSmall, kBufs };
const std::vector<xr_cs_buf> kAt = {
    {0x12'3400'0000, 256 * 256 * 4}, {0x0'2000'0000, 512 * 1024}, {0x1'0000'3000, 8192},
    {0x0'0700'0000, 4096}, {0xff'0000'0000, 4096}, {0x3'ffff'f000, 4096}};

struct Cs {
    Words w;
    std::vector<xr_cs_buf> bufs = kAt;
    xr_cs_why why{};
    Cs& p(uint32_t op, std::initializer_list<uint32_t> body, std::initializer_list<uint32_t> relocs = {}) {
        w.push_back(pkt(op, static_cast<uint32_t>(body.size())));
        w.insert(w.end(), body);
        for (uint32_t b : relocs) { w.push_back(pkt(0x10, 1)); w.push_back(b * 4); }
        return *this;
    }
    Cs& ctx(uint32_t reg, std::initializer_list<uint32_t> v, std::initializer_list<uint32_t> relocs = {}) {
        w.push_back(pkt(0x69, static_cast<uint32_t>(v.size()) + 1)); w.push_back((reg - 0x28000) / 4);
        w.insert(w.end(), v);
        for (uint32_t b : relocs) { w.push_back(pkt(0x10, 1)); w.push_back(b * 4); }
        return *this;
    }
    Cs& cfg(uint32_t reg, uint32_t v, std::initializer_list<uint32_t> relocs = {}) {
        return p(0x68, {(reg - 0x8000) / 4, v}, relocs);
    }
    bool check(const xr_cs_card& c = kTurks) {
        return xr_cs_check(w.data(), static_cast<uint32_t>(w.size()), bufs.data(), static_cast<uint32_t>(bufs.size()), &c, &why);
    }
    // A picture to draw to: mode 1 rows, 2 small tiles, 4 large ones.
    Cs& target(uint32_t w8 = 32, uint32_t h = 256, uint32_t mode = 1, uint32_t view = 0, uint32_t attrib = 0, uint32_t base = 0) {
        return ctx(0x28c60, {base, w8 - 1, w8 * 8 * h / 64 - 1, view, 0x1au << 2 | mode << 8 | 1u << 24, attrib, 0}, {kPicture, kPicture});
    }
    // What a shader writes to by itself, in slot `n`: a buffer of 32-bit numbers (type 0), a picture (3) ...
    Cs& written(uint32_t n, uint32_t dim, uint32_t buf = kPicture, uint32_t base = 0, uint32_t type = 0, uint32_t slice = 1023) {
        return ctx(n < 8 ? 0x28c60 + n * 0x3c : 0x28e40 + (n - 8) * 0x1c,
                   {base, 31, slice, 0, 0x0du << 2 | 1 << 8 | 1u << 26 | type << 27, 0, dim}, {buf, buf});
    }
    Cs& draw() { return p(0x2d, {3, 2}); }
};

#define PASSES(cs) EXPECT_TRUE((cs).check()) << (cs).why.what << " at " << (cs).why.word << std::hex << ": 0x" << (cs).why.value
#define REFUSED(cs, text) do { EXPECT_FALSE((cs).check()); EXPECT_STREQ((cs).why.what, text); } while (0)
constexpr char kPast[] = "past the end of its buffer", kNoBuf[] = "no buffer", kLarge[] = "a picture larger than its buffer";
constexpr char kReg[] = "a register programs may not set", kCmd[] = "a command programs may not give";

// Linux 3.8's copy of a picture, as the driver's own try sends it.
Cs drawing() {
    Cs c;
    c.p(0x28, {0x80000000, 0x80000000});
    c.p(0x46, {0x10 | 4 << 8}).cfg(0x8040, 1 << 15);
    c.ctx(0x2885c, {0, 2, 0}, {kShaders}).ctx(0x28840, {1, 1, 0, 2}, {kShaders});
    c.p(0x43, {1u << 23, 1024, 0, 10}, {kTexture});
    c.p(0x6d, {0, 1u | 31u << 6 | 255u << 18, 255u | 1u << 28, 0, 0, 0u << 16 | 1u << 19 | 2u << 22 | 3u << 25, 0, 0, 0x1a | 2u << 30}, {kTexture, kTexture});
    c.target();
    c.ctx(0x28030, {0, 256 | 256 << 16}).ctx(0x28240, {1u << 31, 256 | 256 << 16});
    c.p(0x6d, {0x580, 256, 47, 16 << 8, 0, 0, 0, 0, 3u << 30}, {kVertices});
    c.cfg(0x8958, 4).p(0x2a, {0}).p(0x2f, {1}).draw();
    c.p(0x43, {0xffffffff, 0xffffffff, 0, 10});
    return c;
}

TEST(XrCs, ADrawingPassesWithTheCardsAddresses) {
    Cs c = drawing();
    const Words before = c.w;
    PASSES(c);
    std::map<uint32_t, uint32_t> changed;
    for (size_t i = 0; i < c.w.size(); ++i) if (c.w[i] != before[i]) changed[static_cast<uint32_t>(i)] = c.w[i];
    std::vector<uint32_t> values;
    for (auto& [i, v] : changed) values.push_back(v);
    EXPECT_EQ(values, (std::vector<uint32_t>{
        0x0700'0000 >> 8, (0x0700'0000 >> 8) + 1,       // the two shaders
        0x2000'0000 >> 8,                               // what to wait for
        0x2000'0000 >> 8, 0x2000'0000 >> 8,             // the texture, its smaller ones
        0x1234'0000,                                    // the picture: 40 bits, 8 gone
        0x0000'3100, 16 << 8 | 1}));                    // the vertices: 32 bits and 8
}

// For the log: what each buffer was named for, the newest first and each once.
TEST(XrCs, WhatBuffersAreNamedForIsKept) {
    Cs c = drawing();
    std::vector<std::array<uint32_t, XR_CS_USES>> uses(kBufs);
    for (uint32_t b = 0; b < kBufs; ++b) { uses[b].fill(0); c.bufs[b].uses = uses[b].data(); }
    PASSES(c);
    using U = std::array<uint32_t, XR_CS_USES>;
    EXPECT_EQ(uses[kPicture], (U{0x28c74, 0x28c60, 0, 0})) << "drawn to: its address, and how it is packed";
    EXPECT_EQ(uses[kTexture], (U{XR_CS_USE_RESOURCE | 2, XR_CS_USE_PACKET | 0x43, 0, 0})) << "a texture, waited for before";
    EXPECT_EQ(uses[kVertices], (U{XR_CS_USE_RESOURCE | 3, 0, 0, 0}));
    EXPECT_EQ(uses[kShaders], (U{0x28840, 0x2885c, 0, 0}));
    EXPECT_EQ(uses[kIndices], (U{0, 0, 0, 0})) << "not named";
    // Again: nothing twice. And more kinds than there is room for: the oldest goes.
    Cs again = drawing();
    for (uint32_t b = 0; b < kBufs; ++b) again.bufs[b].uses = uses[b].data();
    PASSES(again);
    EXPECT_EQ(uses[kTexture], (U{XR_CS_USE_RESOURCE | 2, XR_CS_USE_PACKET | 0x43, 0, 0}));
    Cs more;
    for (uint32_t b = 0; b < kBufs; ++b) more.bufs[b].uses = uses[b].data();
    more.ctx(0x2885c, {0, 2, 0}, {kTexture}).ctx(0x28874, {0, 2, 0}, {kTexture}).ctx(0x2888c, {0, 2, 0}, {kTexture});
    PASSES(more);
    EXPECT_EQ(uses[kTexture], (U{0x2888c, 0x28874, 0x2885c, XR_CS_USE_RESOURCE | 2}));
}

TEST(XrCs, NothingIsFine) {
    Cs c; PASSES(c);
    c.w = {0x80000000, 0x80000000}; PASSES(c);          // fillers
}

TEST(XrCs, WhatIsNoCommand) {
    Cs a; a.w = {0}; REFUSED(a, "a word that is no command");
    Cs b; b.w = {0x40000000}; REFUSED(b, "a word that is no command");
    Cs c; c.w = {pkt(0x10, 1)}; REFUSED(c, "a command that doesn't end");
    Cs d; d.w = {pkt(0x10, 0x4000), 0, 0}; REFUSED(d, "a command that doesn't end");
    // Everything not named: another buffer of commands, the ring's own, ...
    for (uint32_t op = 0; op < 256; ++op) {
        Cs e; e.p(op, {0, 0, 0, 0, 0, 0, 0});
        // (Nothing; indices in the command; and constants without addresses.)
        const bool fine = op == 0x10 || op == 0x2e || op == 0x6b || op == 0x6c || op == 0x6e || op == 0x6f;
        EXPECT_EQ(e.check(), fine) << op;
    }
    Cs f; f.p(0x32, {0, 0, 16}, {kShaders}); REFUSED(f, kCmd);
    Cs g; g.p(0x12, {0}); REFUSED(g, kCmd);
    Cs h; h.p(0x28, {0x80000001, 0x80000000}); REFUSED(h, kCmd);
}

TEST(XrCs, RegistersNotForPrograms) {
    for (uint32_t reg : {0x8c40u + 0x100, 0x8020u, 0x8a00u, 0x8990u - 8 + 0x40 /*89c8*/, 0xabfcu}) {
        Cs c; c.cfg(reg, 0); REFUSED(c, kReg);
    }
    for (uint32_t reg : {0x28d00u - 0x100 + 0x54, 0x28ffcu + 4}) { Cs c; c.ctx(reg, {0}); EXPECT_FALSE(c.check()) << reg; }
    Cs a; a.cfg(0x8df8, 0).cfg(0x9010, 0).cfg(0x9014, 0); PASSES(a);
    for (uint32_t reg : {0x8df8u, 0x9010u, 0x9014u}) { Cs c; c.cfg(reg, 1); REFUSED(c, "memory only the driver may name"); }
    // Runs over the end of the space, or round 32 bits.
    Cs b; b.p(0x69, {0x3ff, 0, 0}); EXPECT_FALSE(b.check());
    Cs d; d.p(0x69, {0xffffffff, 0}); REFUSED(d, "registers outside their space");
    Cs e; e.p(0x6d, {0xc0000000, 0, 0, 0, 0, 0, 0, 0, 0}); REFUSED(e, "registers outside their space");
}

TEST(XrCs, ABufferMustBeNamed) {
    Cs a; a.ctx(0x28840, {0}); REFUSED(a, kNoBuf);
    Cs b; b.ctx(0x28840, {0}, {kBufs}); REFUSED(b, kNoBuf);
    Cs c; c.ctx(0x28840, {0}); c.w.push_back(pkt(0x10, 1)); REFUSED(c, kNoBuf);
    Cs d; d.ctx(0x28840, {16}, {kShaders}); REFUSED(d, kPast);      // begins at the end
    Cs e; e.ctx(0x28840, {15}, {kShaders}); PASSES(e);
}

TEST(XrCs, PicturesMustFit) {
    Cs a; a.target().draw(); PASSES(a);
    Cs b; b.target(32, 264).draw(); REFUSED(b, kLarge);
    Cs c; c.target(32, 256, 1, 1 << 13).draw(); REFUSED(c, kLarge);         // two layers
    Cs d; d.target(32, 128, 1, 1 << 13).draw(); PASSES(d);
    Cs e; e.target(32, 256, 1, 0, 0, 1).draw(); REFUSED(e, kLarge);         // begins later
    Cs f; f.target(31).draw(); REFUSED(f, "drawing to a picture of a wrong size");
    Cs g; g.target(32, 256, 3).draw(); REFUSED(g, "drawing to a picture of a wrong size");
    Cs h; h.target(0x800, 0x800); h.w[4] = 0x3fffff; h.w[6] = 0x22 << 2 | 1 << 8;
    h.draw(); REFUSED(h, kLarge);                                           // 2^32 bytes: not 0
    Cs i; i.target(); i.w[4] = 0x400000; i.draw(); REFUSED(i, "a picture too large for the card");
    // Not looked at if nothing is drawn to it; looked at again when it is.
    Cs j; j.target(32, 512).ctx(0x28238, {0}).draw(); PASSES(j);
    Cs k; k.target(32, 512).ctx(0x28238, {0}).draw().ctx(0x28238, {0xf}).draw(); REFUSED(k, kLarge);
    // Never said how many layers: all there may be.
    Cs l; l.ctx(0x28c60, {0, 31, 1023}, {kPicture}).ctx(0x28c70, {0x1a << 2 | 1 << 8}).draw(); REFUSED(l, kLarge);
    // A format without a place to draw to.
    Cs m; m.ctx(0x28c70, {0x1a << 2 | 1 << 8}).draw(); EXPECT_FALSE(m.check());
    Cs n; n.ctx(0x28c70, {0x31 << 2 | 1 << 8}).draw(); REFUSED(n, "drawing to a format that can't be");
}

// Written to by shaders, at places they work out themselves: no mask of colours holds that back,
// only the size told with it. The card keeps to that one; it is made to be what there is.
TEST(XrCs, WhatShadersWriteToIsCutShort) {
    constexpr uint32_t kDim = 2 + 6;                    // (the word of `written`'s that says it)
    const char kOther[] = "written to with a size of something else";
    for (uint32_t n : {0u, 3u, 7u, 8u, 11u}) for (uint32_t mask : {0u, ~0u}) {
        SCOPED_TRACE(n * 10 + (mask & 1));
        auto dim = [&](uint32_t d, uint32_t buf = kPicture, uint32_t base = 0) {
            Cs c; c.written(n, d, buf, base, 0, buf == kPicture ? 1023 : 0).ctx(0x28238, {mask}).draw();
            // (With a mask that lets colours through, the picture there is looked at as well.)
            if (mask && n < 8 && buf != kPicture) return c.w[kDim];
            PASSES(c); return c.w[kDim];
        };
        EXPECT_EQ(dim(99), 99u);
        EXPECT_EQ(dim(65535), 65535u); EXPECT_EQ(dim(65536), 65535u); EXPECT_EQ(dim(0xffffffff), 65535u);
        if (!mask) { EXPECT_EQ(dim(5000, kVertices), 2047u); EXPECT_EQ(dim(5000, kVertices, 16), 1023u); }
        // A picture: as wide as its rows, as high as there are.
        Cs p; p.written(n, 255 | 255u << 16, kPicture, 0, 3).ctx(0x28238, {mask}).draw(); PASSES(p); EXPECT_EQ(p.w[kDim], 255u | 255u << 16);
        Cs q; q.written(n, 0xffffffff, kPicture, 0, 3).ctx(0x28238, {mask}).draw(); PASSES(q); EXPECT_EQ(q.w[kDim], 255u | 255u << 16);
        Cs l; l.written(n, 255 | 255u << 16, kPicture, 0, 3, 1031).ctx(0x28238, {mask}).draw(); REFUSED(l, kLarge);
        // Its size was for a larger one, which was drawn with: not cut any more.
        const uint32_t reg = n < 8 ? 0x28c60 + n * 0x3c : 0x28e40 + (n - 8) * 0x1c;
        if (!mask) {
            Cs o; o.written(n, 65535).ctx(0x28238, {mask}).draw().ctx(reg, {0}, {kVertices}).draw(); REFUSED(o, kOther);
            Cs t; t.written(n, 2047).ctx(0x28238, {mask}).draw().ctx(reg, {0}, {kVertices}).draw(); PASSES(t);
        }
        // Never said; without a buffer; from memory.
        Cs u; u.written(n, 1); u.w.erase(u.w.begin() + kDim); u.w[0] -= 1u << 16; u.ctx(0x28238, {mask}).draw(); REFUSED(u, kOther);
        Cs v; v.ctx(reg + 0x10, {0x0du << 2 | 1 << 8 | 1u << 26}).ctx(0x28238, {0}).draw(); REFUSED(v, "a picture without a buffer");
        Cs w; w.p(0x3b, {1, 0, 0, (reg + 0x18) / 4, 0}, {kSmall}); REFUSED(w, kReg);
    }
    // Only drawn to: the size isn't used.
    Cs a; a.target().ctx(0x28c78, {0xffffffff}).draw(); PASSES(a); EXPECT_EQ(a.w[a.w.size() - 4], 0xffffffffu);
}

TEST(XrCs, PicturesInTiles) {
    Cs a; a.target(32, 256, 2).draw(); PASSES(a);
    // 8 banks, 1x1, split 1024: 8*4 pixels across (4 pipes), 64 down.
    const uint32_t attrib = 4 << 5 | 2 << 10;
    Cs b; b.target(32, 256, 4, 0, attrib).draw(); PASSES(b);
    Cs c; c.target(32, 256 + 64, 4, 0, attrib).draw(); REFUSED(c, kLarge);
    Cs d; d.target(32, 224, 4, 0, attrib).draw(); REFUSED(d, "drawing to a picture of a wrong size");
    Cs e; e.target(32, 192, 4, 0, attrib, 1).draw(); REFUSED(e, "a picture that isn't aligned");
    Cs f; f.target(32, 192, 4, 0, attrib, 0x20).draw(); PASSES(f);      // 8192 = 4*8*256
    Cs g; g.target(32, 256, 4, 0, 7 << 5 | 2 << 10).draw(); REFUSED(g, "drawing to a picture of a wrong size");
}

Cs& depth(Cs& c, uint32_t z, uint32_t s, uint32_t slice, uint32_t control, uint32_t view = 0) {
    return c.ctx(0x28040, {z, s, 0, 0, 0, 0, 31 | 31 << 11, slice}, {kPicture, kPicture, kPicture, kPicture}).ctx(0x28008, {view}).ctx(0x28800, {control});
}

TEST(XrCs, DepthMustFit) {
    const uint32_t z24 = 2 | 2 << 4;
    Cs a; depth(a, z24, 0, 1023, 2).draw(); PASSES(a);
    Cs b; depth(b, z24, 0, 1023 + 32, 2).draw(); REFUSED(b, kLarge);
    Cs c; depth(c, z24, 0, 1023 + 32, 0).draw(); PASSES(c);              // not used
    Cs d; depth(d, z24, 0, 1023, 2, 1 << 13).draw(); REFUSED(d, kLarge);
    Cs e; depth(e, 1 | 2 << 4, 0, 2047, 2).draw(); PASSES(e);           // 16 bits
    Cs f; depth(f, 2 << 4, 1, 4095, 1).draw(); PASSES(f);               // stencil: 8
    Cs g; depth(g, 2 << 4, 1, 4095 + 32, 1).draw(); REFUSED(g, kLarge);
    // What was said holds for the next drawing too.
    Cs l; depth(l, z24, 0, 1023, 2).draw().ctx(0x2805c, {1023 + 32}).draw(); REFUSED(l, kLarge);
    // Tiles of depth: 4 bytes for 8x8 pixels, 8192 at least (2048 a pipe).
    Cs h; depth(h, z24 | 1u << 29, 0, 1023, 2).draw(); REFUSED(h, "depth tiles without a buffer");
    Cs i; depth(i, z24 | 1u << 29, 0, 1023, 2).ctx(0x28014, {0}, {kPicture}).ctx(0x28abc, {0}).draw(); PASSES(i);
    Cs j; depth(j, z24 | 1u << 29, 0, 1023, 2).ctx(0x28014, {0}, {kSmall}).draw(); REFUSED(j, "depth tiles larger than their buffer");
}

Cs texture(uint32_t w, uint32_t h, uint32_t pitch8, uint32_t mode, uint32_t fmt, uint32_t levels = 0, uint32_t dim = 1,
    uint32_t mips = 0, uint32_t layers = 1, uint32_t base = 0) {
    Cs c;
    c.p(0x6d, {0, dim | (pitch8 - 1) << 6 | (w - 1) << 18, (h - 1) | (dim == 2 ? (layers - 1) << 14 : 0) | mode << 28, base, mips, 0,
        levels | (dim != 2 ? (layers - 1) << 17 : 0), 4u << 29, fmt | 2u << 16 | 2u << 30}, {kTexture, kTexture});
    return c;
}

TEST(XrCs, TexturesMustFit) {
    Cs a = texture(256, 256, 32, 1, 0x1a); PASSES(a);
    Cs b = texture(256, 513, 32, 1, 0x1a); REFUSED(b, kLarge);
    Cs c = texture(256, 512, 32, 2, 0x1a); PASSES(c);
    Cs d = texture(256, 256, 32, 1, 0x1a, 0, 5, 0, 2); PASSES(d);
    Cs e = texture(256, 256, 32, 1, 0x1a, 0, 5, 0, 3); REFUSED(e, kLarge);
    Cs f = texture(256, 256, 32, 1, 0x1a, 0, 2, 0, 3); REFUSED(f, kLarge);      // so deep
    Cs g = texture(256, 256, 32, 1, 0x3f); REFUSED(g, "a texture of no known format");
    // Blocks of 4x4: 8 bytes each.
    Cs h = texture(1024, 1024, 128, 2, 0x31); PASSES(h);
    Cs i = texture(1024, 1028, 128, 2, 0x31); REFUSED(i, kLarge);
    // The smaller ones after it: 128, 64, ... of small tiles.
    Cs j = texture(256, 256, 32, 2, 0x1a, 8, 1, 0x400); PASSES(j);
    Cs k = texture(256, 256, 32, 2, 0x1a, 8, 1, 0x700); REFUSED(k, "a texture larger than its buffer");
    Cs l = texture(256, 256, 32, 2, 0x1a, 8, 1, 0xffffffff); REFUSED(l, kPast);
    // Two layers of each: 2 * (128 * 128 + 64 * 64) * 4 bytes.
    Cs q = texture(256, 128, 32, 2, 0x1a, 2, 5, 0x800 - 0x140, 2); PASSES(q);
    Cs r = texture(256, 128, 32, 2, 0x1a, 2, 5, 0x800 - 0x138, 2); REFUSED(r, "a texture larger than its buffer");
    // Large tiles, whose small levels are of small ones.
    Cs m = texture(256, 256, 32, 4, 0x1a, 8, 1, 0x400); PASSES(m);
    // Several samples: 2^levels of them.
    Cs n = texture(128, 128, 16, 4, 0x1a, 2, 6); PASSES(n);
    Cs o = texture(256, 256, 32, 4, 0x1a, 3, 6); REFUSED(o, kLarge);
    // The largest numbers there are.
    Cs p = texture(0x4000, 0x4000, 0x1000, 1, 0x22, 15, 5, 0, 0x2000); REFUSED(p, kLarge);
}

TEST(XrCs, BuffersOfVerticesAreCutShort) {
    auto words = [](uint32_t off, uint32_t last) {
        Cs c; c.p(0x6d, {0x580, off, last, 16 << 8, 0, 0, 0, 0, 3u << 30}, {kVertices});
        PASSES(c);
        return std::vector<uint32_t>(c.w.begin() + 2, c.w.begin() + 5);
    };
    EXPECT_EQ(words(0, 8191), (std::vector<uint32_t>{0x3000, 8191, 16 << 8 | 1}));
    EXPECT_EQ(words(4096, 8191), (std::vector<uint32_t>{0x4000, 4095, 16 << 8 | 1}));
    EXPECT_EQ(words(0, 0xffffffff), (std::vector<uint32_t>{0x3000, 8191, 16 << 8 | 1}));
    EXPECT_EQ(words(8192, 15), (std::vector<uint32_t>{0x3000, 0, 16 << 8 | 1}));
}

TEST(XrCs, IndicesMustLieInTheirBuffer) {
    auto count = [](uint32_t type, uint32_t off, uint32_t n) {
        Cs c; c.p(0x2a, {type}).p(0x2b, {off, 0, n, 0}, {kIndices});
        PASSES(c);
        EXPECT_EQ(c.w[4], 0xffu);
        return c.w[2] == pkt(0x2b, 4) ? c.w[5] : 0;
    };
    EXPECT_EQ(count(0, 0, 2048), 2048u); EXPECT_EQ(count(0, 0, 2049), 2048u);
    EXPECT_EQ(count(1, 0, 2048), 1024u); EXPECT_EQ(count(1, 4092, 7), 1u);
    EXPECT_EQ(count(1, 4096, 7), 0u);               // no drawing at all, then
    Cs a; a.p(0x2b, {4100, 0, 1, 0}, {kIndices}); REFUSED(a, kPast);
    auto indirect = [](uint32_t type, uint32_t n) {
        Cs c; c.p(0x2a, {type}).p(0x11, {1, 0, 0}, {kSmall}).p(0x26, {0, 0}, {kIndices}).p(0x13, {n}).p(0x25, {0, 0});
        return c;
    };
    Cs b = indirect(0, 2048); PASSES(b);
    Cs c = indirect(1, 2048); REFUSED(c, "indices past the end of their buffer");
    // Told of one buffer, then given a smaller.
    Cs d = indirect(1, 1024); d.p(0x26, {2048, 0}, {kIndices}).p(0x25, {0, 0}); REFUSED(d, "indices past the end of their buffer");
    Cs e; e.p(0x11, {1, 0, 0}, {kSmall}).p(0x24, {4080, 2}); PASSES(e);
    Cs f; f.p(0x11, {1, 0, 0}, {kSmall}).p(0x24, {4084, 2}); REFUSED(f, kPast);
    Cs g; g.p(0x24, {0, 2}); REFUSED(g, kPast);
    Cs h; h.p(0x11, {1, 0, 0}, {kSmall}).p(0x24, {0xfffffff8, 2}); REFUSED(h, kPast);
}

TEST(XrCs, ShadersConstantsAndRings) {
    Cs a; a.ctx(0x28940, {8}, {kShaders}).ctx(0x28140, {8}).draw(); PASSES(a);
    Cs b; b.ctx(0x28940, {8}, {kShaders}).ctx(0x28140, {9}).draw(); REFUSED(b, "constants larger than their buffer");
    Cs c; c.ctx(0x28180, {1}).draw(); REFUSED(c, "constants larger than their buffer");
    Cs d; d.ctx(0x28140, {9}).ctx(0x28140, {0}).draw(); PASSES(d);
    Cs e; e.cfg(0x8c40, 0, {kVertices}).cfg(0x8c44, 32).draw(); PASSES(e);
    Cs f; f.cfg(0x8c40, 1, {kVertices}).cfg(0x8c44, 32).draw(); REFUSED(f, "a ring larger than its buffer");
    Cs g; g.cfg(0x8e1c, 0xffffffff).draw(); REFUSED(g, "a ring larger than its buffer");
    Cs h; h.ctx(0x28ad0, {2048}).ctx(0x28ad8, {0}, {kVertices}).ctx(0x28b94, {1, 1}).draw(); PASSES(h);
    Cs i; i.ctx(0x28ad0, {2049}).ctx(0x28ad8, {0}, {kVertices}).ctx(0x28b94, {1, 1}).draw(); REFUSED(i, "vertices written past their buffer");
    Cs j; j.ctx(0x28b94, {2, 0x40}).draw(); REFUSED(j, "vertices written past their buffer");
}

// What Mesa 24.1 sends for its queries, counters and copies.
TEST(XrCs, WhatMesaWritesToMemory) {
    Cs a; a.p(0x46, {21 | 1 << 8, 4096 - 24, 0}, {kSmall}); PASSES(a);
    EXPECT_EQ(a.w[2], 0xffffffe8u); EXPECT_EQ(a.w[3], 3u);
    Cs b; b.p(0x46, {21 | 1 << 8, 4096 - 16, 0}, {kSmall}); REFUSED(b, kPast);
    Cs c; c.p(0x46, {30 | 2 << 8, 4096 - 88, 0}, {kSmall}); PASSES(c);
    Cs d; d.p(0x46, {30 | 2 << 8, 4096 - 80, 0}, {kSmall}); REFUSED(d, kPast);
    Cs e; e.p(0x46, {32 | 3 << 8, 4096 - 16, 0}, {kSmall}); PASSES(e);
    Cs f; f.p(0x46, {0x2c, 0, 0}, {kSmall}); REFUSED(f, "an event that writes nothing");
    // The time, over a boundary of 32 bits: 0x3fffff000 + ...
    Cs g; g.p(0x47, {0x28 | 5 << 8, 4096 - 8, 3u << 29, 0, 0}, {kSmall}); PASSES(g);
    Cs h; h.p(0x47, {0x28 | 5 << 8, 4096 - 4, 3u << 29, 0, 0}, {kSmall}); REFUSED(h, kPast);
    Cs i; i.p(0x47, {0x28 | 5 << 8, 4096 - 4, 1u << 29, 0, 0}, {kSmall}); PASSES(i);
    Cs j; j.p(0x47, {0x28 | 5 << 8, 0, 1u << 29 | 1, 0, 0}, {kSmall}); REFUSED(j, kPast);
    const uint32_t reg = (0x2872c - 0x28000) / 4;
    Cs k; k.p(0x75, {reg << 16 | 3, 16, 0}, {kSmall}).p(0x48, {0x2f | 6 << 8, 16, 0, 0x2872c / 4}, {kSmall}); PASSES(k);
    Cs l; l.p(0x75, {(reg + 12) << 16 | 3, 16, 0}, {kSmall}); REFUSED(l, kReg);
    Cs m; m.p(0x48, {0x2f | 6 << 8, 4092, 1u << 29, 2 << 16}, {kSmall}); REFUSED(m, kPast);
    Cs n; n.p(0x3d, {8, 1 << 18 | 1 << 17, 5, 0}, {kSmall}); PASSES(n);
    Cs o; o.p(0x3d, {4, 0, 5, 0}, {kSmall}); REFUSED(o, "an address that isn't aligned");
    Cs p; p.p(0x3b, {1, 0, 0, 0x28b2c / 4, 0}, {kSmall}); PASSES(p);
    Cs q; q.p(0x3b, {1, 0, 0, 0x28c60 / 4, 0}, {kSmall}); REFUSED(q, kReg);
    Cs r; r.p(0x34, {0 | 1, 4092, 0, 0, 0}, {kSmall}).p(0x34, {2 << 1, 0, 0, 4092, 0}, {kSmall}); PASSES(r);
    Cs s; s.p(0x34, {2 << 1, 0, 0, 4096, 0}, {kSmall}); REFUSED(s, kPast);
    Cs t; t.p(0x3c, {3 | 1 << 4, 4092, 0, 1, ~0u, 4}, {kSmall}); PASSES(t);
    Cs u; u.p(0x20, {0, 1 << 16}, {kSmall}).p(0x20, {0, 0}); PASSES(u);
    Cs v; v.p(0x20, {4096 - 32, 1 << 16}, {kSmall}); PASSES(v);       // (two backends: 32 bytes are read)
    Cs x; x.p(0x20, {4096 - 16, 1 << 16}, {kSmall}); REFUSED(x, kPast);
}

TEST(XrCs, Copies) {
    auto copy = [](uint32_t from, uint32_t sel, uint32_t to, uint32_t to_high, uint32_t n) {
        Cs c; c.p(0x41, {from, sel, to, to_high, n}, {kVertices, kSmall}); return c;
    };
    Cs a = copy(4096, 1u << 31, 0, 0, 4096); PASSES(a);
    EXPECT_EQ(Words(a.w.begin() + 1, a.w.begin() + 6), (Words{0x4000, 1u << 31 | 1, 0xfffff000, 3, 4096}));
    Cs b = copy(0, 0, 4, 0, 4096); REFUSED(b, kPast);
    Cs c = copy(8000, 0, 0, 0, 200); REFUSED(c, kPast);
    Cs d = copy(0, 3u << 29, 0, 0, 16); EXPECT_FALSE(d.check());
    Cs e = copy(0, 1 << 20, 16, 0, 4); REFUSED(e, "a copy to where it may not");
    Cs f = copy(0, 0, 0x28c60, 0, 4 | 1 << 27); REFUSED(f, "a copy to registers");
    Cs g = copy(0x28c60, 0, 0, 0, 4 | 1 << 26); REFUSED(g, "a copy from registers");
    // Data in the command itself: only a place to write it.
    Cs h; h.p(0x41, {7, 2u << 29, 0, 0, 4096}, {kSmall}); PASSES(h);
}

TEST(XrCs, ComputeOnlyWhereItIsLetThrough) {
    constexpr xr_cs_card kCompute = {4, 256, 2, true};
    // A context cleared, for drawing: never.
    { Cs i; i.p(0x12, {0}); REFUSED(i, "a command programs may not give"); EXPECT_EQ(i.why.op, 0x12u); }
    { Cs i; i.p(0x12, {0}); EXPECT_FALSE(i.check(kCompute)); EXPECT_STREQ(i.why.what, "a command programs may not give"); }
    // For compute (bit 1 of the header): as Terakan begins, where compute is let through.
    { Cs i; i.p(0x12, {0}); i.w[0] |= 2; REFUSED(i, "compute, which is not let through"); }
    { Cs i; i.p(0x12, {0}); i.w[0] |= 2; EXPECT_TRUE(i.check(kCompute)) << i.why.what; }
    { Cs i; i.p(0x12, {1}); i.w[0] |= 2; EXPECT_FALSE(i.check(kCompute)); }
    { Cs i; i.p(0x12, {0, 0}); i.w[0] |= 2; EXPECT_FALSE(i.check(kCompute)); EXPECT_STREQ(i.why.what, "a command of a wrong length"); }
    // Any command for the compute context, and a dispatch however it is marked.
    { Cs i; i.ctx(0x28238, {0}); i.w[0] |= 2; REFUSED(i, "compute, which is not let through"); }
    { Cs i; i.ctx(0x28238, {0}); i.w[0] |= 2; EXPECT_TRUE(i.check(kCompute)) << i.why.what; }
    { Cs i; i.p(0x15, {1, 1, 1, 1}); REFUSED(i, "compute, which is not let through"); }
    { Cs i; i.p(0x15, {1, 1, 1, 1}); i.w[0] |= 2; REFUSED(i, "compute, which is not let through"); }
}

TEST(XrCs, CleansWhatWasBefore) {
    Words w(XR_CS_CLEAN_MAX + 1, 0xdeadbeef);
    for (bool all : {false, true}) {
        std::fill(w.begin(), w.end(), 0xdeadbeef);
        const uint32_t sq[XR_CS_SQ_WORDS] = {0x08080880, 0x0808, 0x2a002a, 0x2b002b, 0x2c002c};
        const uint32_t n = xr_cs_clean(w.data(), all, sq);
        ASSERT_LE(n, XR_CS_CLEAN_MAX); EXPECT_EQ(w[n], 0xdeadbeef);
        std::map<uint32_t, uint32_t> regs; uint32_t resources = 0, i = 0;
        while (i < n) {
            const uint32_t op = w[i] >> 8 & 0xff, k = (w[i] >> 16 & 0x3fff) + 1;
            ASSERT_EQ(w[i] >> 30, 3u); ASSERT_LE(i + 1 + k, n);
            if (op == 0x68 || op == 0x69) for (uint32_t r = 1; r < k; ++r) regs[(op == 0x68 ? 0x8000 : 0x28000) + (w[i + 1] + r - 1) * 4] = w[i + 1 + r];
            if (op == 0x6d) { EXPECT_EQ(w[i + 1], resources); for (uint32_t r = 1; r < k; ++r) EXPECT_EQ(w[i + 1 + r], 0u); resources += k - 1; }
            i += 1 + k;
        }
        EXPECT_EQ(resources, all ? 8192u : 0u);
        for (uint32_t reg : {0x28c70u, 0x28c70u + 7 * 0x3c, 0x28e50u, 0x28e50u + 3 * 0x1c, 0x28040u, 0x28044u, 0x28b94u, 0x28b98u, 0x28350u,
            0x8c44u, 0x8c6cu, 0x8e14u, 0x8e1cu, 0x28140u, 0x281fcu, 0x28fbcu, 0x28ffcu, 0x28840u, 0x288d0u}) {
            ASSERT_TRUE(regs.count(reg)) << std::hex << reg; EXPECT_EQ(regs[reg], 0u) << std::hex << reg;
        }
        EXPECT_EQ(regs[0x802c], 0xc0000000u);
        // After another program's: the driver's numbers of shader threads and stack entries,
        // not what that one left (compute leaves the drawing kinds none, and the next drawing
        // hangs). After one's own: as one left them.
        for (uint32_t k = 0; k < XR_CS_SQ_WORDS; ++k) {
            EXPECT_EQ(regs.count(0x8c18 + k * 4), all ? 1u : 0u) << k;
            if (all) EXPECT_EQ(regs[0x8c18 + k * 4], sq[k]) << k;
        }
        // (Without them, none are set: for a card whose numbers aren't known.)
        std::fill(w.begin(), w.end(), 0xdeadbeef);
        const uint32_t without = xr_cs_clean(w.data(), all, nullptr);
        EXPECT_EQ(without, all ? n - (2 + XR_CS_SQ_WORDS) : n);
    }
}

// Reads the words the card would get, and knows nothing of how they were
// looked at: all that is written to is one of the buffers.
struct Reader {
    const std::vector<xr_cs_buf>& bufs;
    std::map<uint32_t, uint32_t> reg;
    std::string bad;
    void in(uint64_t at, uint64_t n, const char* what) {
        for (auto& b : bufs) if (at >= b.at && at - b.at <= b.size && n <= b.size - (at - b.at)) return;
        bad = what;
    }
    static uint64_t addr(uint32_t lo, uint32_t hi, uint32_t low) { return (lo & ~low) | static_cast<uint64_t>(hi & 0xff) << 32; }
    void drawn() {
        for (uint32_t k = 0; k < 8; ++k) {
            const uint32_t r = 0x28c60 + k * 0x3c, info = reg[r + 0x10], f = info >> 2 & 63;
            if (f == 0 || !reg.count(r + 0xc) || (reg.count(0x28238) && (reg[0x28238] >> k * 4 & 15) == 0)) continue;
            const uint64_t bytes = f < 5 ? 1 : f < 0xd ? 2 : f < 0x1c ? 4 : f < 0x22 ? 8 : 16;
            in(static_cast<uint64_t>(reg[r]) << 8, (static_cast<uint64_t>(reg[r + 8]) + 1) * 64 * bytes * ((reg[r + 0xc] >> 13 & 0x7ff) + 1), "picture");
        }
        for (uint32_t k = 0; k < 12; ++k) {             // (rows: what is damaged below has no tiles here)
            const uint32_t r = k < 8 ? 0x28c60 + k * 0x3c : 0x28e40 + (k - 8) * 0x1c, info = reg[r + 0x10], f = info >> 2 & 63;
            if (f == 0 || (k < 8 && !(info >> 26 & 1))) continue;
            const uint64_t bytes = f < 5 ? 1 : f < 0xd ? 2 : f < 0x1c ? 4 : f < 0x22 ? 8 : 16, d = reg.count(r + 0x18) ? reg[r + 0x18] : 0xffffffffu;
            if ((info >> 27 & 7) == 0) in(static_cast<uint64_t>(reg[r]) << 8, (d + 1) * bytes, "written");
            else if ((info >> 8 & 15) <= 1) in(static_cast<uint64_t>(reg[r]) << 8, ((d >> 16) * (reg[r + 4] + 1ull) * 8 + (d & 0xffff) + 1) * bytes, "written picture");
        }
    }
    void read(const Words& w) {
        for (size_t i = 0; i < w.size() && bad.empty();) {
            if (w[i] >> 30 == 2) { ++i; continue; }
            const uint32_t op = w[i] >> 8 & 0xff, n = (w[i] >> 16 & 0x3fff) + 1; const uint32_t* b = &w[i + 1];
            switch (op) {
            case 0x68: case 0x69: for (uint32_t k = 1; k < n; ++k) reg[(op == 0x68 ? 0x8000 : 0x28000) + (b[0] + k - 1) * 4] = b[k]; break;
            case 0x3d: in(addr(b[0], b[1], 7), 8, "word"); break;
            case 0x46: if (n == 3) in(addr(b[1], b[2], 7), 8, "event"); break;
            case 0x47: in(addr(b[1], b[2], 3), 4, "end"); break;
            case 0x48: in(addr(b[1], b[2], 3), 4, "counter"); break;
            case 0x41: if ((b[1] >> 20 & 3) == 0) in(addr(b[2], b[3], 0), b[4] & 0x1fffff, "copy"); break;
            case 0x2b: in(addr(b[0], b[1], 0), 2ull * b[2], "indices"); drawn(); break;
            case 0x6d: for (uint32_t k = 1; k + 7 < n; k += 8) if (b[k + 7] >> 30 == 3) in(addr(b[k], b[k + 2], 0), b[k + 1] + 1ull, "vertices"); break;
            case 0x2d: drawn(); break;
            default: break;
            }
            i += 1 + n;
        }
    }
};

TEST(XrCs, RandomDamageNeverGetsOut) {
    Cs whole = drawing();
    whole.p(0x2b, {0, 0, 512, 0}, {kIndices}).p(0x46, {21 | 1 << 8, 64, 0}, {kSmall}).p(0x47, {0x28 | 5 << 8, 8, 3u << 29, 0, 0}, {kSmall});
    whole.p(0x3d, {8, 0, 5, 0}, {kSmall}).p(0x41, {0, 0, 0, 0, 4096}, {kVertices, kSmall}).target(32, 256, 2).draw();
    whole.ctx(0x28238, {0}).written(1, 65535).written(8, 2047, kVertices).written(9, 255 | 255u << 16, kPicture, 0, 3).draw();
    { Cs c = whole; PASSES(c); Reader r{c.bufs, {}, {}}; r.read(c.w); EXPECT_EQ(r.bad, ""); }
    std::mt19937 rnd(20261226);
    unsigned passed = 0;
    for (int round = 0; round < 400000; ++round) {
        Cs c = whole;
        for (unsigned n = 1 + rnd() % 3; n; --n) {
            uint32_t& v = c.w[rnd() % c.w.size()];
            switch (rnd() % 5) {
            case 0: v ^= 1u << rnd() % 32; break;
            case 1: v = static_cast<uint32_t>(rnd()); break;
            case 2: v += rnd() % 64; break;
            case 3: v = 0xffffffffu << rnd() % 32; break;
            default: c.w.resize(1 + rnd() % c.w.size()); break;
            }
        }
        // (Exactly as long as it says: a word read past it is seen.)
        c.w.shrink_to_fit();
        if (!c.check()) { ASSERT_NE(c.why.what, nullptr); continue; }
        ++passed;
        Reader r{c.bufs, {}, {}}; r.read(c.w);
        ASSERT_EQ(r.bad, "") << "round " << round;
    }
    EXPECT_GT(passed, 20000u); EXPECT_LT(passed, 380000u);
}

}  // namespace
