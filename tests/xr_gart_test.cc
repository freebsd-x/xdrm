// xdrm_radeon's try of the card's page table, on the card made up in
// xr_card_sim.h: the table is read from its video memory as the card would,
// and the pages of the machine's memory are a map of their own, reached by
// the card only through the table.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "xr_card_sim.h"
#include "xr_gart.h"

namespace {

using namespace xr_card_sim;

constexpr unsigned kPages = 40;
constexpr uint64_t kPte = 0x67;      // valid, system, snooped, readable, writeable

// Every register the try may write: the table's and its caches', the request
// to forget the table, and the processor's (as xr_cp_test has them). Nothing
// of the display, nor of where video memory is or how the CPU reaches it.
bool allowed(uint32_t r) {
    static const std::set<uint32_t> table = {0x1400, 0x1404, 0x1408, 0x1410, 0x1414, 0x1470, 0x1518, 0x153c, 0x155c, 0x157c,
                                             0x2234, 0x2238, 0x223c, 0x2240, 0x2654, 0x2658, 0x265c};
    // (The 3D engine's few are put back as they were when the processor is stopped.)
    return table.count(r) || r == 0x5480 || (r >= 0x8000 && r < 0x8800) || (r >= 0xc100 && r < 0xc200) || r == 0x8958 ||
           r == 0x895c || r == 0x8974 || (r >= 0x8c00 && r <= 0x8c28) || r == 0x8d8c || r == 0x8e2c;
}

struct Try {
    Card card;
    xr_engine_hw hw{};
    std::vector<uint8_t> pfp = std::vector<uint8_t>(XR_CP_PFP_BYTES), me = std::vector<uint8_t>(XR_CP_ME_BYTES);
    xr_cp_fw fw{};
    std::vector<void*> cpu;
    std::vector<uint64_t> bus;
    xr_gart_pages pages{};
    xr_gart_report rep{};
    std::map<uint32_t, uint32_t> before;
    std::map<uint64_t, std::vector<uint8_t>> sys_before;
    Try() {
        for (size_t i = 0; i < pfp.size(); ++i) pfp[i] = static_cast<uint8_t>(i * 7 + 1);
        for (size_t i = 0; i < me.size(); ++i) me[i] = static_cast<uint8_t>(i * 5 + 3);
        hw.arg = &card; hw.rd = rd; hw.wr = wr; hw.delay_us = delay; hw.now_ns = now; hw.log = say;
        hw.vram = card.mem.data(); hw.vram_size = kVram; hw.scratch = kScratch; hw.scratch_size = XR_ENGINE_SCRATCH;
        fw = {pfp.data(), me.data(), pfp.size(), me.size()};
        // Pages all over the machine's memory, in no order, most of them above 4 GB.
        for (unsigned k = 0; k < kPages; ++k) bus.push_back(k == 5 ? 0x7f123000ull : 0x240000000ull + ((k * 37) % 64) * 0x3000ull);
        for (uint64_t b : bus) card.sys[b] = std::vector<uint8_t>(4096, 0xa5);
        setPages();
    }
    void setPages() {
        cpu.clear();
        for (uint64_t b : bus) cpu.push_back(card.sys.count(b) ? card.sys[b].data() : card.sys[bus[0]].data());
        pages = {static_cast<unsigned>(bus.size()), cpu.data(), bus.data()};
    }
    int run() { before = card.reg; sys_before = card.sys; return xr_gart_try(&hw, &fw, &pages, &rep); }
    // Every register written reads as it did before; but the one that answers a request.
    void expectAllAsBefore() {
        for (uint32_t r : card.written)
            if (r != 0x1470) EXPECT_EQ(card.rdAny(r), before.count(r) ? before[r] : 0u) << std::hex << "register 0x" << r;
    }
    void expectOnlyAllowed() {
        for (uint32_t r : card.written) EXPECT_TRUE(allowed(r)) << std::hex << r;
        EXPECT_EQ(card.fb_lost, 0u);
    }
    std::string said() const { std::string s; for (const auto& l : card.log) s += l + "\n"; return s; }
    // Video memory but the 64 KB of the table is as it was.
    bool restUntouched() const {
        for (uint64_t i = 0; i < kVram; ++i)
            if ((i < kScratch || i >= kScratch + (64u << 10)) && card.mem[i] != 0x5a) return false;
        return true;
    }
    uint64_t entry(unsigned n) const { uint64_t e; std::memcpy(&e, &card.mem[kScratch + n * 8ull], 8); return e; }
    uint32_t sysWord(unsigned page, unsigned word) { uint32_t v; std::memcpy(&v, &card.sys[bus[page]][word * 4], 4); return v; }
    void tableOffAndHalted() {
        EXPECT_EQ(card.reg[0x1410] & 1, 0u);
        EXPECT_EQ(card.reg[0x1414] & 1, 0u);
        EXPECT_EQ(card.reg[0x86d8] & kHalt, kHalt);
        for (uint32_t r : Card::kTlb) EXPECT_EQ(card.reg[r], before[r]) << std::hex << r;
    }
    void videoMemoryAt(uint64_t first) {
        card.first = first;
        card.reg[0x2024] = static_cast<uint32_t>(first >> 24) | static_cast<uint32_t>((first + (512ull << 20) - 1) >> 24) << 16;
        card.reg[0x2034] = static_cast<uint32_t>(first >> 12);
        card.reg[0x2038] = static_cast<uint32_t>((first + (512ull << 20) - 1) >> 12);
    }
};

TEST(XrGart, RunsARingInTheMachinesMemoryAndWritesToIt) {
    Try t;
    ASSERT_EQ(t.run(), 0) << t.said();
    EXPECT_EQ(t.rep.reached, XR_GART_DONE);
    EXPECT_TRUE(t.rep.restored);
    EXPECT_TRUE(t.rep.wb_rptr);
    EXPECT_TRUE(t.rep.wb_scratch);
    EXPECT_TRUE(t.rep.others_kept);
    EXPECT_EQ(t.rep.rptr_copy, 7u + 3 + 1200);   // the start, the register, 600 commands of two words
    EXPECT_EQ(t.rep.fault_status, 0u);
    EXPECT_GT(t.rep.word_us, 0u);
    // The card: nothing refused, nothing read or written where no page is, the table
    // never used other than as it was when the card was last told to forget it.
    EXPECT_EQ(t.card.faults, 0u);
    EXPECT_EQ(t.card.wild, 0u);
    EXPECT_EQ(t.card.stale_table, 0u);
    EXPECT_EQ(t.card.stale, 0u);
    EXPECT_EQ(t.card.unknown, 0u);
    EXPECT_EQ(t.card.loaded_running, 0u);
    EXPECT_TRUE(t.card.inited);
    // The table, as Linux makes one: after the 512 MB of video memory, 16 MB; the first
    // page given is the dummy page, which every entry without a page names, not valid.
    const std::string said = t.said();
    EXPECT_NE(said.find("register 0x155c was 0x00000000, written 0x00020000, reads 0x00020000"), std::string::npos) << said;
    EXPECT_NE(said.find("register 0x157c was 0x00000000, written 0x00020fff"), std::string::npos) << said;
    EXPECT_NE(said.find("register 0x153c was 0x00000000, written 0x00001000"), std::string::npos) << said;   // at 16 MB
    EXPECT_NE(said.find("register 0x1518 was 0x00000000, written 0x00240000"), std::string::npos) << said;
    EXPECT_NE(said.find("register 0x1400 was 0x0001c002, written 0x0001c203"), std::string::npos) << said;
    EXPECT_NE(said.find("register 0x1408 was 0x00000000, written 0x00000080"), std::string::npos) << said;
    EXPECT_NE(said.find("register 0x2654 was 0x00168000, written 0x0016801b"), std::string::npos) << said;
    EXPECT_NE(said.find("register 0x2240 was 0x00000000, written 0x0016801b"), std::string::npos) << said;
    EXPECT_NE(said.find("register 0x1410 was 0x00000000, written 0x00000011"), std::string::npos) << said;
    EXPECT_EQ(t.entry(0), t.bus[0] | 0x2);
    EXPECT_EQ(t.entry(1), t.bus[1] | kPte);
    EXPECT_EQ(t.entry(5), 0x7f123000ull | kPte);
    EXPECT_EQ(t.entry(17), (0x240000000ull + ((17 * 37) % 64) * 0x3000ull) | kPte);
    EXPECT_EQ(t.entry(kPages - 1), t.bus[kPages - 1] | kPte);
    EXPECT_EQ(t.entry(kPages), t.bus[0] | 0x2);
    EXPECT_EQ(t.entry(4095), t.bus[0] | 0x2);
    // The ring was the 16 pages after the dummy page: the command that starts the
    // processor is at the beginning of the first. What it copied out is in the page after.
    EXPECT_EQ(t.sysWord(1, 0), 0xc0054400u);
    EXPECT_EQ(t.sysWord(17, 256), 1210u);
    EXPECT_EQ(t.sysWord(17, 0), 0xdeadbeefu);
    // The dummy page and the pages only in the table hold what the try put there.
    EXPECT_EQ(t.sysWord(0, 3), 0x77000003u);
    EXPECT_EQ(t.sysWord(18, 0), 0x77012000u);
    EXPECT_EQ(t.sysWord(kPages - 1, 1023), 0x77000000u | (kPages - 1) << 12 | 1023u);
    // All as it was: the table off, the processor halted, every register.
    t.expectAllAsBefore();
    t.tableOffAndHalted();
    EXPECT_EQ(t.card.reg[0x1400], 0x0001c002u);
    EXPECT_EQ(t.card.reg[0x8500], 0x12345678u);
    EXPECT_EQ(t.card.reg[0xc104], 0x00000a0fu);
    EXPECT_NE(said.find("the table is off; all registers are as they were"), std::string::npos) << said;
    EXPECT_NE(said.find("the card wrote both to the machine's memory"), std::string::npos) << said;
    // The display is never touched.
    t.expectOnlyAllowed();
    EXPECT_TRUE(t.card.written.count(0x265c) && t.card.written.count(0x1470) && t.card.written.count(0xc100));
    EXPECT_TRUE(t.restUntouched());
}

TEST(XrGart, ACardThatCopiesItsReadPointerOutByTheBlock) {
    Try t;
    t.card.copies_by_block = true;
    ASSERT_EQ(t.run(), 0) << t.said();
    EXPECT_TRUE(t.rep.wb_rptr);
    EXPECT_EQ(t.rep.rptr_copy, 1024u);
    EXPECT_TRUE(t.rep.wb_scratch);
    t.expectAllAsBefore();
}

TEST(XrGart, VideoMemoryNotAtZero) {
    Try t;
    t.videoMemoryAt(0x40000000);
    ASSERT_EQ(t.run(), 0) << t.said();
    EXPECT_EQ(t.rep.reached, XR_GART_DONE);
    const std::string said = t.said();
    EXPECT_NE(said.find("written 0x00060000"), std::string::npos) << said;   // the range: from 1.5 GB
    EXPECT_NE(said.find("written 0x00060fff"), std::string::npos) << said;
    EXPECT_NE(said.find("register 0x153c was 0x00000000, written 0x00041000"), std::string::npos) << said;
    EXPECT_EQ(t.card.faults + t.card.wild + t.card.stale_table, 0u);
    t.expectAllAsBefore();
    t.expectOnlyAllowed();
    EXPECT_TRUE(t.restUntouched());
}

TEST(XrGart, RefusesWithoutWriting) {
    const auto refused = [](Try& t, const char* why) {
        EXPECT_EQ(t.run(), ENODEV) << why;
        EXPECT_EQ(t.rep.reached, XR_GART_CHECKS) << why;
        EXPECT_TRUE(t.card.written.empty()) << why;
        EXPECT_TRUE(std::all_of(t.card.mem.begin(), t.card.mem.end(), [](uint8_t b) { return b == 0x5a; })) << why;
        EXPECT_TRUE(t.card.sys == t.sys_before) << why;
    };
    { Try t; t.card.reg[0x5428] = 0; refused(t, "a card never set up"); }
    { Try t; t.card.reg[0x1410] = 1; refused(t, "the page table on"); }
    { Try t; t.card.reg[0x1414] = 1; refused(t, "the other page table on"); }
    { Try t; t.fw.me_size -= 4; refused(t, "a short program"); }
    { Try t; t.pages.count = 31; refused(t, "too few pages"); }
    { Try t; t.pages.count = 4097; refused(t, "more pages than the table has entries"); }
    { Try t; t.pages.cpu = nullptr; refused(t, "no pages"); }
    { Try t; t.bus[20] = 1ull << 40; t.setPages(); refused(t, "a page the card can't address"); }
    { Try t; t.bus[39] = t.bus[39] + 0x800; t.setPages(); refused(t, "a page not on a 4 KB boundary"); }
    { Try t; t.cpu[7] = nullptr; refused(t, "a page the CPU can't reach"); }
    { Try t; t.hw.scratch = kScratch + 4096; refused(t, "not on a 64 KB boundary"); }
    { Try t; t.hw.scratch_size = 32u << 10; refused(t, "no room"); }
    { Try t; t.hw.vram_size = kScratch; refused(t, "outside what is mapped"); }
    // The system aperture, which the try does not write: not all of video memory in it
    // (the screen would lose its picture), or the table's range in it too.
    { Try t; t.card.reg[0x2038] = 0; refused(t, "no system aperture"); EXPECT_NE(t.said().find("0x2034, 0x2038, 0x203c read 0x0, 0x0"), std::string::npos) << t.said(); }
    { Try t; t.card.reg[0x2034] = 0x100; refused(t, "the aperture begins after video memory does"); }
    { Try t; t.card.reg[0x2038] = 0x20000; refused(t, "the aperture has the table's range too"); }
    { Try t; t.card.reg[0x2024] = 0xffff0000; refused(t, "no addresses left after video memory"); }
    {   // 256 MB of memory in a range of 512 MB, the aperture over the memory: enough.
        Try t;
        t.card.reg[0x5428] = 256;
        t.card.reg[0x2038] = ((256u << 20) - 1) >> 12;
        // (The made-up card would count the screen lost: it takes all 512 MB as memory.)
        EXPECT_EQ(t.run(), 0) << t.said();
    }
}

TEST(XrGart, StopsWhereItFailsAndPutsAllBack) {
    const auto failed = [](Try& t, xr_gart_step at, const char* why) {
        EXPECT_EQ(t.run(), EIO) << why;
        EXPECT_EQ(t.rep.reached, at) << why << "\n" << t.said();
        EXPECT_TRUE(t.rep.restored) << why << "\n" << t.said();
        t.expectAllAsBefore();
        t.tableOffAndHalted();
        t.expectOnlyAllowed();
        EXPECT_TRUE(t.restUntouched()) << why;
        EXPECT_EQ(t.card.stale_table, 0u) << why;
        EXPECT_NE(t.said().find("failed: status 0x"), std::string::npos) << why;
    };
    {   // The table never takes effect: the ring, behind it, can't be read.
        Try t;
        t.card.table_dead = true;
        failed(t, XR_GART_RING, "the table does nothing");
        EXPECT_GT(t.card.wild, 0u);
        const std::string said = t.said();
        EXPECT_NE(said.find("not started: control 0x"), std::string::npos) << said;
        EXPECT_NE(said.find("at the end: refused accesses"), std::string::npos) << said;
        EXPECT_NE(said.find("the table is off; all registers are as they were"), std::string::npos) << said;
        EXPECT_TRUE(t.rep.others_kept);
    }
    {   // It reads through the table and can't write through it.
        Try t;
        t.card.table_reads_only = true;
        failed(t, XR_GART_WRITEBACK, "it can't write through the table");
        EXPECT_FALSE(t.rep.wb_rptr);
        EXPECT_FALSE(t.rep.wb_scratch);
        EXPECT_GT(t.rep.word_us, 0u);
        const std::string said = t.said();
        EXPECT_NE(said.find("the processor ran a ring in the machine's memory"), std::string::npos) << said;
        EXPECT_NE(said.find("where it copies its read pointer to reads 0x77011100 (the ring was filled to word 0x4ba;"), std::string::npos) << said;
        EXPECT_NE(said.find("the card wrote nothing to the machine's memory"), std::string::npos) << said;
    }
    {   // Told to forget what it remembers of the table, it says it could not.
        Try t;
        t.card.forget_fails = true;
        failed(t, XR_GART_ENABLE, "it can't forget the table");
        EXPECT_TRUE(t.card.pfp.empty());      // the processor was never begun
        EXPECT_FALSE(t.card.written.count(0xc100));
    }
    {   // The processor never reads its ring, wherever that is.
        Try t;
        t.card.no_start = true;
        failed(t, XR_GART_RING, "it never reads its ring");
    }
    {   // It reads the command and does nothing.
        Try t;
        t.card.wont_write = true;
        failed(t, XR_GART_RING, "it reads the command and does nothing");
        EXPECT_EQ(t.card.wild, 0u);
    }
}

TEST(XrGart, ARefusedAccessIsReported) {
    // A table whose entries are not as the card wants them is caught: this card takes
    // "readable" from another bit than Linux's. Every read of the ring is refused and
    // goes to the dummy page, and the card says which page it refused.
    Try t;
    t.card.readable_bit = 1ull << 7;
    EXPECT_EQ(t.run(), EIO);
    EXPECT_EQ(t.rep.reached, XR_GART_RING) << t.said();
    EXPECT_TRUE(t.rep.restored);
    EXPECT_GT(t.card.faults, 0u);
    EXPECT_GT(t.card.unknown, 0u);                  // the dummy page is no ring
    EXPECT_EQ(t.card.wild, 0u);
    EXPECT_EQ(t.rep.fault_status, 1u << 4);
    EXPECT_EQ(t.rep.fault_addr, 0x20001u);          // the ring's first page, as the card counts
    EXPECT_NE(t.said().find("status 0x00000010, page 0x00020001"), std::string::npos) << t.said();
    // What it read instead was the dummy page, which is as it was.
    EXPECT_TRUE(t.rep.others_kept);
    t.expectAllAsBefore();
    t.tableOffAndHalted();
}

TEST(XrGart, ARegisterThatDoesNotGoBackIsReported) {
    {   // One of the table's.
        Try t;
        t.card.stuck = 0x155c;
        EXPECT_EQ(t.run(), EIO);
        EXPECT_EQ(t.rep.reached, XR_GART_DONE) << t.said();
        EXPECT_FALSE(t.rep.restored);
        EXPECT_NE(t.said().find("register 0x155c reads 0x20000,"), std::string::npos) << t.said();
        EXPECT_NE(t.said().find("the table is off, but registers are NOT as they were"), std::string::npos) << t.said();
        EXPECT_EQ(t.card.reg[0x1410] & 1, 0u);
        EXPECT_EQ(t.card.reg[0x86d8] & kHalt, kHalt);
    }
    {   // One of the processor's.
        Try t;
        t.card.sticky = true;
        t.card.reg[0x8540] = 0xff;
        EXPECT_EQ(t.run(), EIO);
        EXPECT_FALSE(t.rep.restored);
        EXPECT_EQ(t.card.reg[0x1410] & 1, 0u);
    }
}

}  // namespace
