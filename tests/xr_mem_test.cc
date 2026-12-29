// xdrm_radeon's buffers: placed on the card and in the machine's memory,
// moved when there is no room, and never mixed up. On the card made up in
// xr_card_sim.h: what is copied is copied by it.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <cerrno>
#include <cstdlib>
#include <memory>
#include <random>
#include <vector>

#include "xr_card_sim.h"
#include "xr_mem.h"

namespace {

using namespace xr_card_sim;

constexpr uint64_t kMB = 1 << 20;

struct Buffer {
    xr_buf b{};
    uint32_t* p;
    uint32_t mark = 0;
    std::vector<uint32_t> want;      // when marks aren't enough
    explicit Buffer(uint64_t size, uint64_t align = 4096) {
        p = static_cast<uint32_t*>(std::aligned_alloc(4096, size));
        std::memset(p, 0, size);
        b.size = size; b.align = align; b.pages = p;
    }
    ~Buffer() { std::free(p); }
    void fill(uint32_t m) { mark = m; for (uint64_t i = 0; i < b.size / 4; ++i) p[i] = m * 0x01000193u ^ static_cast<uint32_t>(i); }
    static bool is(const uint32_t* q, uint64_t bytes, uint32_t m) {
        for (uint64_t i = 0; i < bytes / 4; ++i) if (q[i] != (m * 0x01000193u ^ static_cast<uint32_t>(i))) return false;
        return true;
    }
};

struct Memory {
    Card card;
    xr_gt gt{};
    xr_mem m{};
    std::vector<uint8_t> pfp = std::vector<uint8_t>(XR_CP_PFP_BYTES), me = std::vector<uint8_t>(XR_CP_ME_BYTES);
    std::vector<void*> cpu;
    std::vector<uint64_t> bus;
    uint64_t first, end;
    explicit Memory(uint64_t vram = 16 * kMB) {
        for (unsigned k = 0; k < XR_GT_PAGES; ++k) { cpu.push_back(std::aligned_alloc(4096, 4096)); bus.push_back(reinterpret_cast<uint64_t>(cpu.back())); }
        // (Pointers of a program are above the card's 40 bits: only the made-up card minds not.)
        card.pointers = true; card.tile_blocks = true;
        gt.hw.arg = &card; gt.hw.rd = rd; gt.hw.wr = wr; gt.hw.delay_us = delay; gt.hw.now_ns = now; gt.hw.log = say;
        gt.hw.vram = card.mem.data(); gt.hw.vram_size = kVram; gt.hw.scratch = kScratch; gt.hw.scratch_size = XR_GT_VRAM;
        gt.fw = {pfp.data(), me.data(), pfp.size(), me.size()};
        first = kScratch + XR_GT_VRAM; end = first + vram;
    }
    ~Memory() { for (void* p : cpu) std::free(p); }
    void start() {
        // xr_gt_start() minds the 40 bits: it is shown others, and given these after.
        std::vector<uint64_t> low;
        for (unsigned k = 0; k < XR_GT_PAGES; ++k) low.push_back(0x1000ull * (k + 1));
        const std::vector<uint64_t> real = bus;
        for (unsigned k = 0; k < XR_GT_PAGES; ++k) card.sys[low[k]] = {};
        gt.pages = {XR_GT_PAGES, cpu.data(), low.data()};
        card.lowToReal = [low, real](uint64_t page) { for (size_t i = 0; i < low.size(); ++i) if (low[i] == page) return real[i]; return page; };
        ASSERT_EQ(xr_gt_start(&gt), 0);
        kept_low = low; gt.pages.bus = kept_low.data();
        xr_mem_init(&m, &gt, first, end, [](void* p, size_t i) { return reinterpret_cast<uint64_t>(p) + i * 4096; });
        m.bus_bits = 48;
    }
    std::vector<uint64_t> kept_low;
    const uint32_t* onCard(const Buffer& b) const { return reinterpret_cast<const uint32_t*>(&card.mem[b.b.card.at]); }
    int place(Buffer& b, bool want, uint64_t* at) { xr_mem_begin(&m); return xr_mem_place(&m, &b.b, want, at); }
    void clean() {
        EXPECT_EQ(card.unknown, 0u); EXPECT_EQ(card.faults, 0u); EXPECT_EQ(card.wild, 0u); EXPECT_EQ(card.stale_table, 0u);
        EXPECT_EQ(m.table.used, 0u); EXPECT_EQ(m.vram.used, 0u); EXPECT_TRUE(TAILQ_EMPTY(&m.bufs));
    }
    // No two runs share an address, and all are inside.
    void sound(const xr_space& s) {
        uint64_t at = s.start, used = 0;
        const xr_run* r;
        TAILQ_FOREACH(r, &s.runs, link) { ASSERT_GE(r->at, at); at = r->at + r->size; used += r->size; }
        ASSERT_LE(at, s.end); ASSERT_EQ(used, s.used);
    }
};

TEST(XrMem, GoesToTheCardAndComesBack) {
    Memory t; t.start();
    Buffer b(3 * kMB + 4096, 65536);
    b.fill(7);
    uint64_t at = 0;
    ASSERT_EQ(t.place(b, true, &at), 0);
    EXPECT_TRUE(b.b.on_card); EXPECT_EQ(at, b.b.card.at); EXPECT_EQ(at % 65536, 0u);
    EXPECT_TRUE(Buffer::is(t.onCard(b), b.b.size, 7));
    std::memset(b.p, 0xee, b.b.size);            // out of date from now on
    for (uint64_t i = 0; i < b.b.size / 4; ++i) const_cast<uint32_t*>(t.onCard(b))[i] = 9 * 0x01000193u ^ static_cast<uint32_t>(i);   // the card draws
    ASSERT_EQ(xr_mem_bring_home(&t.m, &b.b), 0);
    EXPECT_FALSE(b.b.on_card); EXPECT_TRUE(Buffer::is(b.p, b.b.size, 9));
    b.b.at_home = true;                          // a program looks at it: it stays
    ASSERT_EQ(t.place(b, true, &at), 0);
    EXPECT_FALSE(b.b.on_card); EXPECT_EQ(at, b.b.home.at);
    xr_mem_forget(&t.m, &b.b);
    for (uint64_t k = 0; k < b.b.size; k += 4096) ASSERT_TRUE(t.card.asRemembered((at + k) >> 12)) << "it still knows the pages";
    t.clean();
}

// For the log, when the card reads where a buffer was: what it had been for.
TEST(XrMem, WhatABufferWasForIsKeptWhenItGoes) {
    Memory t; t.start();
    Buffer b(8192, 4096), plain(4096, 4096);
    uint32_t uses[XR_MEM_USES] = {0x28c60, 0x80000043, 0, 0};
    b.b.uses = uses;
    uint64_t at = 0, other = 0, was = 0, size = 0;
    uint32_t seq = 0;
    ASSERT_EQ(t.place(b, false, &at), 0);
    ASSERT_EQ(t.place(plain, false, &other), 0);
    EXPECT_EQ(xr_mem_was_uses(&t.m, at), nullptr) << "it is still there";
    xr_mem_forget(&t.m, &b.b);
    uses[0] = 0xdead;                            // (a copy was taken)
    ASSERT_TRUE(xr_mem_was(&t.m, at + 4096, &was, &size, &seq));
    EXPECT_EQ(was, at); EXPECT_EQ(size, 8192u);
    const uint32_t* kept = xr_mem_was_uses(&t.m, at + 4096);
    ASSERT_NE(kept, nullptr);
    EXPECT_EQ(std::vector<uint32_t>(kept, kept + XR_MEM_USES), (std::vector<uint32_t>{0x28c60, 0x80000043, 0, 0}));
    xr_mem_forget(&t.m, &plain.b);
    kept = xr_mem_was_uses(&t.m, other);
    ASSERT_NE(kept, nullptr);
    EXPECT_EQ(std::vector<uint32_t>(kept, kept + XR_MEM_USES), (std::vector<uint32_t>{0, 0, 0, 0})) << "one that says nothing";
    t.clean();
}

TEST(XrMem, WhatAnotherLeftOnTheCardIsNotSeen) {
    Memory t; t.start();
    uint64_t at, other;
    { Buffer secret(kMB); secret.fill(5); ASSERT_EQ(t.place(secret, true, &at), 0); xr_mem_forget(&t.m, &secret.b); }
    Buffer fresh(kMB);
    ASSERT_EQ(t.place(fresh, true, &other), 0);
    ASSERT_EQ(at, other);                        // the very same place
    for (uint64_t i = 0; i < kMB / 4; ++i) ASSERT_EQ(t.onCard(fresh)[i], 0u);
    xr_mem_forget(&t.m, &fresh.b);
    t.clean();
}

TEST(XrMem, TheLongestUnwantedMakesRoom) {
    Memory t(4 * kMB); t.start();
    std::vector<std::unique_ptr<Buffer>> v;
    uint64_t at;
    for (int i = 0; i < 4; ++i) { v.push_back(std::make_unique<Buffer>(kMB)); v[i]->fill(100 + i); ASSERT_EQ(t.place(*v[i], true, &at), 0); }
    ASSERT_EQ(t.place(*v[0], true, &at), 0);     // wanted again
    v.push_back(std::make_unique<Buffer>(kMB)); v[4]->fill(104);
    ASSERT_EQ(t.place(*v[4], true, &at), 0);
    EXPECT_TRUE(v[0]->b.on_card); EXPECT_FALSE(v[1]->b.on_card); EXPECT_TRUE(v[2]->b.on_card); EXPECT_TRUE(v[4]->b.on_card);
    EXPECT_TRUE(Buffer::is(v[1]->p, kMB, 101));
    EXPECT_EQ(t.m.evicted, 1u);
    // More wanted at once than there is room: the rest is used where it is.
    xr_mem_begin(&t.m);
    int on = 0;
    for (auto& b : v) { ASSERT_EQ(xr_mem_place(&t.m, &b->b, true, &at), 0); on += b->b.on_card; }
    EXPECT_EQ(on, 4);
    Buffer big(5 * kMB);                         // larger than all of it
    ASSERT_EQ(t.place(big, true, &at), 0);
    EXPECT_FALSE(big.b.on_card);
    for (auto& b : v) xr_mem_forget(&t.m, &b->b);
    xr_mem_forget(&t.m, &big.b);
    t.clean();
}

TEST(XrMem, ThePageTableIsSharedToo) {
    Memory t; t.start();
    t.m.table.end = t.m.table.start + 3 * kMB;   // (a small one)
    std::vector<std::unique_ptr<Buffer>> v;
    uint64_t at;
    for (int i = 0; i < 6; ++i) { v.push_back(std::make_unique<Buffer>(kMB)); v[i]->fill(i); ASSERT_EQ(t.place(*v[i], i % 2, &at), 0) << i; t.sound(t.m.table); }
    for (auto& b : v) ASSERT_EQ(xr_mem_bring_home(&t.m, &b->b), 0);
    xr_mem_begin(&t.m);
    int got = 0, error = 0;
    for (auto& b : v) { if ((error = xr_mem_place(&t.m, &b->b, false, &at)) == 0) ++got; else break; }
    EXPECT_EQ(got, 3); EXPECT_EQ(error, ENOMEM);
    ASSERT_EQ(xr_mem_empty(&t.m), 0);
    for (int i = 0; i < 6; ++i) EXPECT_TRUE(Buffer::is(v[i]->p, kMB, i)) << i;
    t.clean();
}

// A buffer is where it asked to be behind the page table as well: a tiled picture that isn't has
// the card read below its start.
TEST(XrMem, BehindThePageTableABufferIsAlignedAsAsked) {
    Memory t; t.start();
    std::vector<std::unique_ptr<Buffer>> v;
    uint64_t at;
    for (int i = 0; i < 12; ++i) {
        const uint64_t align = i % 3 == 0 ? 4096 : i % 3 == 1 ? 32768 : 65536;
        v.push_back(std::make_unique<Buffer>(i % 2 ? 4096 : 3 * 4096, align)); v[i]->fill(i);
        ASSERT_EQ(t.place(*v[i], false, &at), 0) << i;
        EXPECT_EQ(at % align, 0u) << i << " at " << std::hex << at;
        EXPECT_EQ(v[i]->b.home.at, at);
        t.sound(t.m.table);
    }
    // One let go in the middle, and its place taken by one that asks for less: still sound.
    xr_mem_forget(&t.m, &v[4]->b);
    Buffer small(4096); small.fill(99);
    ASSERT_EQ(t.place(small, false, &at), 0);
    t.sound(t.m.table);
    ASSERT_EQ(xr_mem_empty(&t.m), 0);
    for (int i = 0; i < 12; ++i) EXPECT_TRUE(Buffer::is(v[i]->p, i % 2 ? 4096 : 3 * 4096, i)) << i;
    t.clean();
}

TEST(XrMem, ManyMovesKeepAllContents) {
    Memory t(8 * kMB); t.start();
    t.m.table.end = t.m.table.start + 12 * kMB;
    std::mt19937 r(26);
    std::vector<std::unique_ptr<Buffer>> v;
    uint64_t at;
    for (int step = 0; step < 1500; ++step) {
        const unsigned what = r() % 10;
        if (v.size() < 30 && (what < 2 || v.empty())) {
            v.push_back(std::make_unique<Buffer>(4096ull * (1 + r() % 300), 4096ull << r() % 6)); v.back()->fill(r());
        } else if (what < 8) {
            xr_mem_begin(&t.m);
            for (unsigned n = 1 + r() % 4; n != 0; --n) {
                Buffer& b = *v[r() % v.size()];
                const int e = xr_mem_place(&t.m, &b.b, r() % 4 != 0, &at);
                ASSERT_EQ(e, 0) << step;
                if (b.b.on_card) {
                    ASSERT_EQ(at % b.b.align, 0u);
                    ASSERT_TRUE(Buffer::is(t.onCard(b), b.b.size, b.mark)) << step;
                    std::memset(b.p, 0xdd, 64);  // its pages count for nothing now
                } else ASSERT_TRUE(Buffer::is(b.p, b.b.size, b.mark)) << step;
                xr_mem_used(&t.m, &b.b, t.gt.seq);
            }
        } else if (what == 8) {
            Buffer& b = *v[r() % v.size()];
            ASSERT_EQ(xr_mem_bring_home(&t.m, &b.b), 0);
            ASSERT_TRUE(Buffer::is(b.p, b.b.size, b.mark)) << step;
        } else {
            const size_t i = r() % v.size();
            xr_mem_forget(&t.m, &v[i]->b); v.erase(v.begin() + i);
        }
        t.sound(t.m.table); t.sound(t.m.vram);
        if (HasFatalFailure()) return;
    }
    EXPECT_GT(t.m.evicted, 50u);
    ASSERT_EQ(xr_mem_empty(&t.m), 0);
    for (auto& b : v) EXPECT_TRUE(Buffer::is(b->p, b->b.size, b->mark));
    t.clean();
}

TEST(XrMem, AHangInAMoveLosesNothing) {
    Memory t(2 * kMB); t.start();
    Buffer a(2 * kMB), b(2 * kMB);
    a.fill(1); b.fill(2);
    uint64_t at;
    t.card.hang_copies = 1;
    ASSERT_EQ(t.place(a, true, &at), 0);
    EXPECT_TRUE(Buffer::is(t.onCard(a), a.b.size, 1));
    t.card.hang_copies = 1;                      // at the way out, now
    ASSERT_EQ(t.place(b, true, &at), 0);
    EXPECT_TRUE(Buffer::is(a.p, a.b.size, 1)); EXPECT_TRUE(Buffer::is(t.onCard(b), b.b.size, 2));
    EXPECT_EQ(t.gt.resets, 2u);
    xr_mem_forget(&t.m, &a.b); xr_mem_forget(&t.m, &b.b);
    t.clean();
}

TEST(XrMem, WhenTheEngineIsLostItSaysSo) {
    Memory t; t.start();
    Buffer a(kMB), b(kMB);
    a.fill(1); b.fill(2);
    uint64_t at;
    ASSERT_EQ(t.place(a, true, &at), 0);
    ASSERT_EQ(t.place(b, false, &at), 0);
    t.card.hang_copies = 100;
    EXPECT_EQ(xr_mem_bring_home(&t.m, &a.b), EIO);
    t.card.stays_hung = true;
    EXPECT_EQ(xr_mem_bring_home(&t.m, &a.b), EIO);
    EXPECT_FALSE(t.gt.on);
    EXPECT_EQ(t.place(b, true, &at), EIO);
    EXPECT_EQ(xr_mem_bring_home(&t.m, &b.b), 0); // that one never left
    EXPECT_TRUE(Buffer::is(b.p, kMB, 2));
    EXPECT_EQ(xr_mem_empty(&t.m), EIO);
    EXPECT_EQ(t.m.vram.used, 0u); EXPECT_EQ(t.m.table.used, 0u);
}

TEST(XrMem, ItsOwnTryPassesAndSeesAFault) {
    Memory t; t.start();
    Buffer a(kMB), b(kMB), c(kMB);
    void* const pages[3] = {a.p, b.p, c.p};
    uint32_t* const cpu[3] = {a.p, b.p, c.p};
    xr_mem_report r;
    const uint64_t end = t.m.vram.end;
    EXPECT_EQ(xr_mem_test(&t.m, pages, cpu, kMB, &r), 0);
    EXPECT_EQ(r.wrong, 0u); EXPECT_EQ(t.m.evicted, 1u); EXPECT_EQ(t.m.vram.end, end);
    t.clean();
    t.card.lose_copies = true;                   // it says "done", and copied nothing
    EXPECT_EQ(xr_mem_test(&t.m, pages, cpu, kMB, &r), EIO);
    EXPECT_GT(r.wrong, 0u);
    t.clean();
}

}  // namespace
