// xdrm_intel's render engine, on a simulated one (xi_gpu_sim.c).
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <string>
#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>

#include "../drivers/intel/xi_gt.h"
#include "../os/user/xdrm_test.h"
#include "xi_gpu_sim.h"

namespace {

constexpr uint32_t kGgtt = 0x30000000, kGgttEnd = 0x31000000;
constexpr uint64_t kVa = 0x7ff8'1234'5000;

class Gt : public ::testing::Test {
protected:
    xi_gt* gt = nullptr;
    const char* why = nullptr;
    long before = 0;
    unsigned ran = 0;  // batches, to set it up

    int start(int mode = GPU_OK, uint32_t end = kGgttEnd) {
        before = xdrm_test_allocations();
        gpu_reset(mode);
        xi_hw hw;
        gpu_hw(&hw);
        const int error = xi_gt_create(&hw, kGgtt, end, &gt, &why);
        ran = gpu_batches();
        return error;
    }
    void stop() {
        xi_gt_destroy(gt);
        gt = nullptr;
        EXPECT_EQ(0u, gpu_bad()) << gpu_bad_why();  // before a reset forgets
    }
    void TearDown() override {
        if (gt != nullptr) stop();
        EXPECT_EQ(0u, gpu_bad()) << gpu_bad_why();
    }
};

// An address space with a few pages at kVa, and a context.
struct User {
    xi_vm* vm;
    xi_ctx* ctx;
    xdrm_mem* mem;
    uint32_t* p = nullptr;

    explicit User(xi_gt* gt, uint64_t va = kVa) {
        vm = xi_vm_create(gt);
        ctx = xi_ctx_create(gt, vm);
        mem = xdrm_mem_alloc(4 * 4096, false, reinterpret_cast<void**>(&p));
        EXPECT_EQ(0, xi_vm_map(vm, va, mem, 0, 4, true));
    }
    ~User() {
        xi_ctx_destroy(ctx);
        xi_vm_destroy(vm);
        xdrm_mem_free(mem);
    }
    // Batch at the start: store val at `to`.
    void store(uint64_t to, uint32_t val, uint32_t op = 0x10000002) {
        const uint32_t b[] = {op, uint32_t(to), uint32_t(to >> 32), val,
                              0x05000000, 0};
        memcpy(p, b, sizeof(b));
    }
};

TEST_F(Gt, RunsABatch) {
    ASSERT_EQ(0, start());
    User u(gt);
    u.store(kVa + 4096, 0x12345678);
    ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
    EXPECT_EQ(0x12345678u, u.p[1024]);
    EXPECT_EQ(ran + 1, gpu_batches());
}

TEST_F(Gt, ManyBatchesGoRoundTheRing) {
    ASSERT_EQ(0, start());
    User u(gt);
    for (uint32_t i = 0; i < 1000; i++) {
        u.store(kVa + 4096, i);
        ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100)) << i;
        ASSERT_EQ(i, u.p[1024]);
    }
    EXPECT_EQ(ran + 1000, gpu_batches());
}

TEST_F(Gt, AddressSpacesAreApart) {
    ASSERT_EQ(0, start());
    User a(gt), b(gt);
    a.store(kVa + 4096, 1);
    b.store(kVa + 4096, 2);
    ASSERT_EQ(0, xi_ctx_run(a.ctx, kVa, 100));
    EXPECT_EQ(0u, b.p[1024]);
    ASSERT_EQ(0, xi_ctx_run(b.ctx, kVa, 100));
    EXPECT_EQ(1u, a.p[1024]);
    EXPECT_EQ(2u, b.p[1024]);
}

TEST_F(Gt, UnmappedGoesNowhere) {
    ASSERT_EQ(0, start());
    User u(gt);
    for (uint64_t va : {uint64_t(0), kVa + (1 << 30), kVa + 4 * 4096,
                        uint64_t(0xffff'ffff'f000)}) {
        u.store(va, 77);
        ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
        EXPECT_EQ(0x81u, gpu_store_pte() & 0xfff);  // and cannot be written
    }
}

TEST_F(Gt, RemappedIsSeen) {
    ASSERT_EQ(0, start());
    User u(gt);
    u.store(kVa + 4096, 1);
    ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
    uint32_t* other;
    xdrm_mem* m = xdrm_mem_alloc(4096, false, (void**)&other);
    ASSERT_EQ(0, xi_vm_map(u.vm, kVa + 4096, m, 0, 1, true));
    u.store(kVa + 4096, 2);
    ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
    EXPECT_EQ(1u, u.p[1024]);
    EXPECT_EQ(2u, other[0]);
    xi_vm_unmap(u.vm, kVa + 4096, 1);
    u.store(kVa + 4096, 3);
    ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
    EXPECT_EQ(2u, other[0]);
    xdrm_mem_free(m);
}

TEST_F(Gt, MapChecksItsArguments) {
    ASSERT_EQ(0, start());
    User u(gt);
    EXPECT_EQ(EINVAL, xi_vm_map(u.vm, kVa + 1, u.mem, 0, 1, true));
    EXPECT_EQ(EINVAL, xi_vm_map(u.vm, 1ull << 48, u.mem, 0, 1, true));
    EXPECT_EQ(EINVAL, xi_vm_map(u.vm, (1ull << 48) - 4096, u.mem, 0, 2, true));
    EXPECT_EQ(EINVAL, xi_vm_map(u.vm, ~0xfffull, u.mem, 0, 1, true));
    EXPECT_EQ(EINVAL, xi_vm_map(u.vm, 0, u.mem, 0, SIZE_MAX, true));
    EXPECT_EQ(0, xi_vm_map(u.vm, (1ull << 48) - 4096, u.mem, 0, 1, false));
    xi_vm_unmap(u.vm, (1ull << 48) - 4096, 1);
    xi_vm_unmap(u.vm, 1ull << 40, 3);  // nothing there
}

TEST_F(Gt, ABatchIsNotTrusted) {
    ASSERT_EQ(0, start());
    User u(gt);
    // The kernel's memory, through the GGTT.
    u.store(kGgtt, 0x666, 0x10400002);
    ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
    EXPECT_EQ(1u, gpu_denied());
    // A register: where the status page is.
    const uint32_t b[] = {0x11000001, 0x2080, 0, 0x05000000};
    memcpy(u.p, b, sizeof(b));
    ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
    EXPECT_EQ(2u, gpu_denied());
    // One it is allowed.
    u.p[1] = 0x7014;
    u.p[2] = 0x10001;
    ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
    EXPECT_EQ(2u, gpu_denied());
}

TEST_F(Gt, AHangEndsOnlyItsContext) {
    ASSERT_EQ(0, start());
    User a(gt), b(gt);
    const uint32_t loop[] = {0x18800101, uint32_t(kVa), uint32_t(kVa >> 32)};
    memcpy(a.p, loop, sizeof(loop));
    EXPECT_EQ(ETIMEDOUT, xi_ctx_run(a.ctx, kVa, 50));
    EXPECT_NE(nullptr, strstr(gpu_log(), "GPU hang")) << gpu_log();
    EXPECT_EQ(EIO, xi_ctx_run(a.ctx, kVa, 50));
    for (uint32_t i = 0; i < 20; i++) {
        b.store(kVa + 4096, i);
        ASSERT_EQ(0, xi_ctx_run(b.ctx, kVa, 50));
        ASSERT_EQ(i, b.p[1024]);
    }
}

TEST_F(Gt, AContextNeverSavedIsAHang) {
    ASSERT_EQ(0, start());
    gpu_set_mode(GPU_NEVER_IDLE);
    User u(gt);
    u.store(kVa + 4096, 1);
    EXPECT_EQ(ETIMEDOUT, xi_ctx_run(u.ctx, kVa, 50));
}

// 1150 MHz and 300, in units of 50/3 MHz.
constexpr uint32_t kFast = 69u << 23, kSlow = 18u << 23;

TEST_F(Gt, FastWhileBusy) {
    ASSERT_EQ(0, start());
    EXPECT_EQ(0xd92u, gpu_reg(0xa024));
    EXPECT_EQ(kFast, gpu_reg(0xa014));
    xdrm_test_advance(60'000'000);
    EXPECT_EQ(kSlow, gpu_reg(0xa008));
    {
        User u(gt);
        u.store(kVa + 4096, 1);
        for (int i = 0; i < 10; i++) {
            ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
            EXPECT_EQ(kFast, gpu_reg(0xa008)) << i;
            xdrm_test_advance(40'000'000);  // a frame or two of nothing
            EXPECT_EQ(kFast, gpu_reg(0xa008)) << i;
        }
        xdrm_test_advance(11'000'000);
        EXPECT_EQ(kSlow, gpu_reg(0xa008));
        // One batch that takes long is not nothing.
        ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
        xdrm_test_advance(49'000'000);
        gpu_set_mode(GPU_SLOW);  // 3 ms: past the 50
        ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
        EXPECT_EQ(kFast, gpu_reg(0xa008));
        gpu_set_mode(GPU_OK);
        const uint32_t loop[] = {0x18800101, uint32_t(kVa), uint32_t(kVa >> 32)};
        memcpy(u.p, loop, sizeof(loop));
        EXPECT_EQ(ETIMEDOUT, xi_ctx_run(u.ctx, kVa, 200));
        // Reset, and set up again.
        EXPECT_EQ(0xd92u, gpu_reg(0xa024));
        EXPECT_EQ(kSlow, gpu_reg(0xa008));
        User v(gt);
        v.store(kVa + 4096, 1);
        ASSERT_EQ(0, xi_ctx_run(v.ctx, kVa, 100));
        EXPECT_EQ(kFast, gpu_reg(0xa008));
    }
    stop();
    EXPECT_EQ(before, xdrm_test_allocations());
    EXPECT_EQ(0x77u, gpu_reg(0xa008));  // as it was
    EXPECT_EQ(0x88u, gpu_reg(0xa024));
    xdrm_test_advance(100'000'000);
    EXPECT_EQ(0x77u, gpu_reg(0xa008));
}

TEST_F(Gt, AClockWeDoNotKnowIsLeftAlone) {
    for (uint32_t cap : {0u, 0x171217u, 0x061206u, 0x0612ffu, 0x011217u}) {
        before = xdrm_test_allocations();
        gpu_reset(GPU_OK);
        gpu_set_reg(0x145998, cap);
        xi_hw hw;
        gpu_hw(&hw);
        ASSERT_EQ(0, xi_gt_create(&hw, kGgtt, kGgttEnd, &gt, &why));
        EXPECT_EQ(0, xi_gt_selftest(gt, false));
        EXPECT_EQ(0x77u, gpu_reg(0xa008)) << std::hex << cap;
        EXPECT_EQ(0x88u, gpu_reg(0xa024));
        stop();
        EXPECT_EQ(before, xdrm_test_allocations());
    }
    gpu_reset(GPU_OK);
    xi_hw hw;
    gpu_hw(&hw);
    hw.keep_clock = true;
    ASSERT_EQ(0, xi_gt_create(&hw, kGgtt, kGgttEnd, &gt, &why));
    EXPECT_EQ(0x77u, gpu_reg(0xa008));
}

uint32_t sleptMs() { return static_cast<uint32_t>(uint64_t(gpu_peek(0x138108)) * 1280 / 1000000); }

TEST_F(Gt, SleepsWhenIdle) {
    ASSERT_EQ(0, start());
    EXPECT_EQ(0x88040000u, gpu_reg(0xa090));
    EXPECT_EQ(3u, gpu_reg(0xa210));
    {
        User u(gt);
        u.store(kVa + 4096, 1);
        ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
        xdrm_test_advance(4'000'000);
        EXPECT_EQ(1u, gpu_reg(0x130044) & 1);  // not yet: there may be more
        uint32_t was = sleptMs();
        xdrm_test_advance(2'000'000);
        EXPECT_EQ(0u, (gpu_reg(0x130044) | gpu_reg(0xd84) | gpu_reg(0xd88)) & 1);
        EXPECT_EQ(kFast, gpu_reg(0xa008));
        xdrm_test_advance(100'000'000);
        EXPECT_EQ(kSlow, gpu_reg(0xa008));
        EXPECT_NEAR(101, sleptMs() - was, 1);
        // Awake, and all is as it was.
        for (uint32_t i = 0; i < 5; i++) {
            u.store(kVa + 4096, 100 + i);
            ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
            EXPECT_EQ(100 + i, u.p[1024]);
            EXPECT_EQ(0x88040000u, gpu_reg(0xa090));
            EXPECT_EQ(kFast, gpu_reg(0xa008));
            xdrm_test_advance(20'000'000);
        }
        xdrm_test_advance(100'000'000);
        was = sleptMs();
        xi_gt_timestamp(gt);  // wakes it; not for good
        xdrm_test_advance(10'000'000);
        EXPECT_NEAR(5, sleptMs() - was, 1);
        // Not in a batch, however long it takes.
        gpu_set_mode(GPU_SLOW);
        was = sleptMs();
        ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
        EXPECT_EQ(was, sleptMs());
        gpu_set_mode(GPU_OK);
        // A hang does not keep it awake.
        const uint32_t loop[] = {0x18800101, uint32_t(kVa), uint32_t(kVa >> 32)};
        memcpy(u.p, loop, sizeof(loop));
        EXPECT_EQ(ETIMEDOUT, xi_ctx_run(u.ctx, kVa, 50));
        EXPECT_EQ(0x88040000u, gpu_reg(0xa090));
        xdrm_test_advance(10'000'000);
        EXPECT_EQ(0u, gpu_reg(0x130044) & 1);
    }
    stop();  // while it sleeps
    EXPECT_EQ(before, xdrm_test_allocations());
    EXPECT_EQ(0u, gpu_reg(0xa090) | gpu_reg(0xa210));
}

std::string g_awake;  // what the GPU told the display: 1 awake, 0 asleep

// The display hears of each wake and each sleep, once (and its deep sleep
// waits for them).
TEST_F(Gt, SaysWhenItWakesAndSleeps) {
    gpu_reset(GPU_OK);
    xi_hw hw;
    gpu_hw(&hw);
    g_awake.clear();
    hw.gpu_awake = [](void*, bool awake) { g_awake += awake ? '1' : '0'; };
    ASSERT_EQ(0, xi_gt_create(&hw, kGgtt, kGgttEnd, &gt, &why));
    xdrm_test_advance(60'000'000);
    g_awake.clear();  // whatever starting took
    {
        User u(gt);
        u.store(kVa + 4096, 1);
        ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
        ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
        EXPECT_EQ("1", g_awake);
        xdrm_test_advance(10'000'000);
        EXPECT_EQ("10", g_awake);
        xdrm_test_advance(100'000'000);  // the clock turned down: not a wake
        EXPECT_EQ("10", g_awake);
        xi_gt_timestamp(gt);
        xdrm_test_advance(10'000'000);
        EXPECT_EQ("1010", g_awake);
    }
    stop();
}

TEST_F(Gt, SaysWhatItIsUpTo) {
    ASSERT_EQ(0, start());
    char line[320], little[8];
    User u(gt);
    u.store(kVa + 4096, 1);
    xdrm_test_advance(60'000'000);
    auto status = [&] { xi_gt_status(gt, line, sizeof(line)); return std::string(line); };
    EXPECT_NE(std::string::npos, status().find("may sleep, idle for 60 ms; clock slow; batches 1, reads 0, wakes 0, sleeps 1, nudges 0")) << line;
    xi_gt_timestamp(gt);
    ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
    xdrm_test_advance(3'000'000);
    EXPECT_NE(std::string::npos, status().find("held awake, idle for 3 ms; clock fast; batches 2, reads 1, wakes 1, sleeps 1,")) << line;
    EXPECT_NE(std::string::npos, status().find("acks 1 1 1")) << line;
    EXPECT_NE(std::string::npos, status().find("control 88040000")) << line;
    xdrm_test_advance(3'000'000);
    EXPECT_NE(std::string::npos, status().find("acks 0 0 0")) << line;  // it does not wake it
    xi_gt_status(gt, little, sizeof(little));
    EXPECT_STREQ("may sle", little);
}

xi_gt* g_gt;
int g_reads;

void readWhileItRuns() {
    xi_gt_timestamp(g_gt);
    g_reads++;
}

// Another thread reads the clock and is done, while a batch runs: the GPU is
// not to sleep for that.
TEST_F(Gt, DoesNotSleepWhileAnyoneIsAtIt) {
    ASSERT_EQ(0, start());
    User u(gt);
    u.store(kVa + 4096, 3);
    g_gt = gt;
    gpu_set_mode(GPU_LONG);  // 30 ms
    gpu_on_wait(readWhileItRuns);
    const uint32_t was = sleptMs();
    ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
    EXPECT_GE(g_reads, 1);
    EXPECT_EQ(was, sleptMs());
    EXPECT_EQ(3u, u.p[1024]);
    gpu_on_wait(nullptr);
    xdrm_test_advance(10'000'000);
    EXPECT_EQ(0u, gpu_reg(0x130044) & 1);  // but then
    char line[320];
    xi_gt_status(gt, line, sizeof(line));
    EXPECT_NE(nullptr, strstr(line, "may sleep")) << line;
}

TEST_F(Gt, AskedAgainItWakesUp) {
    ASSERT_EQ(0, start(GPU_WAKES_LATE)) << why;
    User u(gt);
    for (uint32_t i = 0; i < 3; i++) {
        u.store(kVa + 4096, i);
        ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
        EXPECT_EQ(i, u.p[1024]);
        xdrm_test_advance(20'000'000);
        EXPECT_EQ(0u, gpu_reg(0x130044) & 1);
    }
}

TEST_F(Gt, NeverWakesUpAgain) {
    ASSERT_EQ(0, start());
    User u(gt);
    xdrm_test_advance(20'000'000);
    gpu_set_mode(GPU_ASLEEP);
    u.store(kVa + 4096, 1);
    EXPECT_EQ(EIO, xi_ctx_run(u.ctx, kVa, 100));
    EXPECT_STREQ("the GPU does not wake up", gpu_log());
    EXPECT_EQ(0u, xi_gt_timestamp(gt));
    gpu_set_mode(GPU_OK);
    EXPECT_EQ(EIO, xi_ctx_run(u.ctx, kVa, 100));  // its context is lost
    User v(gt);
    v.store(kVa + 4096, 2);
    EXPECT_EQ(0, xi_ctx_run(v.ctx, kVa, 100));
    xdrm_test_advance(20'000'000);
    EXPECT_EQ(0u, gpu_reg(0x130044) & 1);  // it did not lose count
}

TEST_F(Gt, NoSleepIfItForgets) {
    ASSERT_EQ(0, start());
    gpu_set_mode(GPU_FORGETS);
    xdrm_test_advance(20'000'000);
    xi_gt_timestamp(gt);
    EXPECT_NE(nullptr, strstr(gpu_log(), "lost")) << gpu_log();
    EXPECT_EQ(0u, gpu_reg(0xa090));
    xdrm_test_advance(100'000'000);
    EXPECT_EQ(1u, gpu_reg(0x130044) & 1);
    stop();
    gpu_reset(GPU_OK);
    xi_hw hw;
    gpu_hw(&hw);
    ASSERT_EQ(0, xi_gt_create(&hw, kGgtt, kGgttEnd, &gt, &why));
    gpu_set_mode(GPU_FORGETS);
    // It goes on without.
    EXPECT_EQ(0, xi_gt_selftest(gt, false));
    EXPECT_NE(0u, gpu_reg(0x40e0));
    EXPECT_NE(0u, gpu_reg(0xc800));
    EXPECT_EQ(0u, gpu_reg(0xa090));
    stop();
    for (bool stay : {true, false}) {  // asked not to; nowhere to save to
        gpu_reset(GPU_OK);
        gpu_hw(&hw);
        hw.stay_awake = stay;
        if (!stay) gpu_set_reg(0x8504, 0);
        ASSERT_EQ(0, xi_gt_create(&hw, kGgtt, kGgttEnd, &gt, &why));
        EXPECT_EQ(0u, gpu_reg(0xa090));
        EXPECT_EQ(0, xi_gt_selftest(gt, false));
        xdrm_test_advance(100'000'000);
        EXPECT_EQ(1u, gpu_reg(0x130044) & 1);
        EXPECT_EQ(kSlow, gpu_reg(0xa008));
        stop();
    }
}

TEST_F(Gt, AnInterruptSaysWhen) {
    ASSERT_EQ(0, start());
    EXPECT_EQ(0xfffffeffu, gpu_reg(0x44304));
    EXPECT_EQ(0x100u, gpu_reg(0x4430c));
    EXPECT_EQ(0u, gpu_reg(0x4440c));  // the display's: none
    EXPECT_EQ(0u, gpu_reg(0xc400c));
    {
    User u(gt);
    gpu_set_mode(GPU_SLOW);
    for (uint32_t i = 0; i < 20; i++) {
        const unsigned irqs = gpu_irqs(), waits = gpu_waits();
        const uint64_t from = xdrm_now_ns();
        u.store(kVa + 4096, i);
        ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
        EXPECT_EQ(i, u.p[1024]);
        EXPECT_GT(gpu_irqs(), irqs);
        EXPECT_EQ(waits + 1, gpu_waits());         // slept, once
        EXPECT_GT(4'000'000u, xdrm_now_ns() - from);  // and not for longer
    }
    }
    stop();
    EXPECT_EQ(0u, gpu_reg(0x44200) | gpu_reg(0x4430c));
}

TEST_F(Gt, LostInterruptsOnlyCostTime) {
    ASSERT_EQ(0, start());
    User u(gt);
    gpu_set_mode(GPU_SLOW_NO_IRQ);
    u.store(kVa + 4096, 1);
    const uint64_t from = xdrm_now_ns();
    for (int i = 0; i < 2; i++) ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
    EXPECT_GT(25'000'000u, xdrm_now_ns() - from);
    EXPECT_EQ(nullptr, strstr(gpu_log(), "polling"));
    // One that comes: they are not all lost.
    gpu_set_mode(GPU_SLOW);
    ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
    gpu_set_mode(GPU_SLOW_NO_IRQ);
    for (int i = 0; i < 2; i++) ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
    EXPECT_EQ(nullptr, strstr(gpu_log(), "polling"));
    ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
    EXPECT_NE(nullptr, strstr(gpu_log(), "polling")) << gpu_log();
    const uint64_t then = xdrm_now_ns();
    ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
    EXPECT_GT(4'000'000u, xdrm_now_ns() - then);
}

TEST_F(Gt, WithoutInterruptsItPolls) {
    before = xdrm_test_allocations();
    gpu_reset(GPU_SLOW);
    xi_hw hw;
    gpu_hw(&hw);
    hw.irqs = nullptr;
    hw.irq_wait = nullptr;
    ASSERT_EQ(0, xi_gt_create(&hw, kGgtt, kGgttEnd, &gt, &why));
    EXPECT_EQ(0xffffffffu, gpu_reg(0x20a8));
    EXPECT_EQ(0u, gpu_reg(0x44200));
    User u(gt);
    u.store(kVa + 4096, 9);
    ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
    EXPECT_EQ(9u, u.p[1024]);
    EXPECT_EQ(0u, gpu_irqs());
}

TEST_F(Gt, FullResetIfNeedBe) {
    ASSERT_EQ(0, start(GPU_ONLY_FULL_RESET));
    EXPECT_EQ(0, xi_gt_selftest(gt, false));
}

TEST_F(Gt, DoesNotWakeUp) {
    EXPECT_EQ(EIO, start(GPU_ASLEEP));
    EXPECT_STREQ("the GPU does not wake up", why);
    EXPECT_EQ(before, xdrm_test_allocations());
    gt = nullptr;
}

// Then it may still be writing: no memory it knows may be used for other
// things, ever.
TEST_F(Gt, NoResetNoFree) {
    EXPECT_EQ(EIO, start(GPU_NO_RESET));
    EXPECT_STREQ("the render engine does not reset", why);
    EXPECT_GT(xdrm_test_allocations(), before);
    gt = nullptr;
}

TEST_F(Gt, LostWhileRunning) {
    ASSERT_EQ(0, start());
    xi_vm* vm = xi_vm_create(gt);
    xi_ctx* ctx = xi_ctx_create(gt, vm);
    uint32_t* p;
    xdrm_mem* mem = xdrm_mem_alloc(4096, false, (void**)&p);
    ASSERT_EQ(0, xi_vm_map(vm, kVa, mem, 0, 1, true));
    const uint32_t loop[] = {0x18800101, uint32_t(kVa), uint32_t(kVa >> 32)};
    memcpy(p, loop, sizeof(loop));
    gpu_set_mode(GPU_NO_RESET);
    EXPECT_EQ(ETIMEDOUT, xi_ctx_run(ctx, kVa, 50));
    EXPECT_TRUE(xi_gt_lost(gt));
    EXPECT_EQ(EIO, xi_ctx_run(ctx, kVa, 50));
    const long n = xdrm_test_allocations();
    xi_ctx_destroy(ctx);
    xi_vm_destroy(vm);
    stop();
    EXPECT_EQ(n - 7, xdrm_test_allocations());  // only what the CPU alone had
}

TEST_F(Gt, NoRoom) {
    EXPECT_EQ(ENOSPC, start(GPU_OK, kGgtt + 4096));
    EXPECT_EQ(before, xdrm_test_allocations());
    gt = nullptr;
    ASSERT_EQ(0, start(GPU_OK, kGgtt + 40 * 4096));
    xi_vm* vm = xi_vm_create(gt);
    xi_ctx* ctx = xi_ctx_create(gt, vm);
    EXPECT_NE(nullptr, ctx);
    EXPECT_EQ(nullptr, xi_ctx_create(gt, vm));
    xi_ctx_destroy(ctx);
    xi_vm_destroy(vm);
}

TEST_F(Gt, LeavesNothingBehind) {
    ASSERT_EQ(0, start());
    for (int i = 0; i < 300; i++) {  // more than there is room for at once
        User u(gt);
        u.store(kVa + 4096, 5);
        ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
    }
    stop();
    EXPECT_EQ(before, xdrm_test_allocations());
    for (uint32_t a = kGgtt; a < kGgttEnd; a += 4096)
        ASSERT_EQ(0xdead0001u, gpu_ggtt(a)) << std::hex << a;
    EXPECT_EQ(0u, gpu_reg(0xd84) & 1);  // asleep again
    EXPECT_EQ(0u, gpu_reg(0x130044) & 1);
    EXPECT_EQ(0u, gpu_reg(0xd88) & 1);
}

TEST_F(Gt, SetsUpTheEngine) {
    ASSERT_EQ(0, start());
    EXPECT_EQ(0x00030907u, gpu_reg(0x40e0));  // what Linux writes here
    EXPECT_EQ(0x3b2b1b0bu, gpu_reg(0x40e4));
    EXPECT_EQ(0x09u, gpu_reg(0xc800));
    EXPECT_EQ(0x30u, gpu_reg(0xc804));
    EXPECT_EQ(0x3bu, gpu_reg(0xc808));
    EXPECT_EQ(0x30u, gpu_reg(0xc80c));
    EXPECT_EQ(0x37u, gpu_reg(0xc8fc));
    EXPECT_EQ(0x00300010u, gpu_reg(0xb020));
    EXPECT_EQ(0x00300030u, gpu_reg(0xb024));
    EXPECT_EQ(0x00100030u, gpu_reg(0xb09c));
    EXPECT_EQ(0x8000u, gpu_reg(0x229c) & 0x8000);
    EXPECT_EQ(0xfffffeffu, gpu_reg(0x20a8));  // of its interrupts, one
}

// Suspend, the power lost (the GGTT the firmware's again, too), resume: the
// same contexts run on, new ones too, set up as at the start, with
// interrupts, and the GPU sleeps when idle again.
TEST_F(Gt, ComesBackAfterThePowerWasLost) {
    ASSERT_EQ(0, start());
    {
        User u(gt), v(gt, kVa + 0x100000);
        u.store(kVa + 4096, 1);
        ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
        for (bool ggtt : {true, false}) {
            xi_gt_suspend(gt);
            EXPECT_EQ(0u, gpu_reg(0x44200)) << "interrupts off";
            EXPECT_EQ(0u, gpu_reg(0x2080)) << "its page let go of";
            gpu_power_loss(ggtt);
            xdrm_test_advance(1'000'000'000);
            ASSERT_EQ(0, xi_gt_resume(gt)) << gpu_log();
            EXPECT_EQ(0x00030907u, gpu_reg(0x40e0)) << "PAT";
            EXPECT_EQ(0x09u, gpu_reg(0xc800)) << "MOCS";
            EXPECT_EQ(0x00300010u, gpu_reg(0xb020)) << "workarounds";
            EXPECT_EQ(0x8000u, gpu_reg(0x229c) & 0x8000) << "run lists";
            EXPECT_EQ(0xfffffeffu, gpu_reg(0x44304)) << "its interrupt";
            EXPECT_EQ(0x88040000u, gpu_reg(0xa090)) << "sleep";
            for (uint32_t i = 0; i < 5; i++) {
                const unsigned irqs = gpu_irqs();
                u.store(kVa + 4096, 10 + i);
                ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100)) << gpu_log();
                EXPECT_EQ(10 + i, u.p[1024]);
                EXPECT_GT(gpu_irqs(), irqs);
                v.store(kVa + 0x100000 + 4096, 20 + i);
                ASSERT_EQ(0, xi_ctx_run(v.ctx, kVa + 0x100000, 100));
                EXPECT_EQ(20 + i, v.p[1024]);
            }
            User w(gt, kVa + 0x200000);
            w.store(kVa + 0x200000 + 4096, 7);
            ASSERT_EQ(0, xi_ctx_run(w.ctx, kVa + 0x200000, 100));
            EXPECT_EQ(7u, w.p[1024]);
            xdrm_test_advance(10'000'000);
            EXPECT_EQ(0u, (gpu_reg(0x130044) | gpu_reg(0xd84) | gpu_reg(0xd88)) & 1)
                << "asleep when idle";
        }
    }
    stop();
    EXPECT_EQ(before, xdrm_test_allocations());
}

// Suspended while asleep, and resumed without the power going: as well.
TEST_F(Gt, SuspendWhileAsleep) {
    ASSERT_EQ(0, start());
    User u(gt);
    u.store(kVa + 4096, 1);
    ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
    xdrm_test_advance(100'000'000);
    ASSERT_EQ(0u, gpu_reg(0x130044) & 1);
    xi_gt_suspend(gt);
    ASSERT_EQ(0, xi_gt_resume(gt));
    u.store(kVa + 4096, 2);
    ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
    EXPECT_EQ(2u, u.p[1024]);
}

// It does not wake up after resume: lost, and says so; nothing runs.
TEST_F(Gt, DoesNotComeBack) {
    ASSERT_EQ(0, start());
    {
        User u(gt);
        xi_gt_suspend(gt);
        gpu_power_loss(true);
        gpu_set_mode(GPU_ASLEEP);
        EXPECT_EQ(EIO, xi_gt_resume(gt));
        EXPECT_TRUE(xi_gt_lost(gt));
        EXPECT_NE(nullptr, strstr(gpu_log(), "resume")) << gpu_log();
        u.store(kVa + 4096, 1);
        EXPECT_NE(0, xi_ctx_run(u.ctx, kVa, 100));
    }
    gpu_set_mode(GPU_OK);
}

// What the machine's UHD 620 says of itself: one slice, 3 x 8 EUs, all on.
TEST_F(Gt, AsksForAllEus) {
    ASSERT_EQ(0, start());
    User u(gt);
    u.store(kVa + 4096, 1);
    ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
    EXPECT_EQ(0x80000088u, gpu_reg(0x20c8));
}

TEST_F(Gt, ContextGetsItsWorkarounds) {
    ASSERT_EQ(0, start());
    User u(gt);
    u.store(kVa + 4096, 1);
    ASSERT_EQ(0, xi_ctx_run(u.ctx, kVa, 100));
    EXPECT_EQ(0x2100u, gpu_reg(0x7014));
    EXPECT_EQ(0x8030u, gpu_reg(0x7300));
    EXPECT_EQ(0x0004u, gpu_reg(0x2580));
    // The switch batch saved L3SQCREG4, changed it, and put it back.
    EXPECT_EQ(1u << 21, gpu_reg(0xb118));
}

TEST_F(Gt, DeadEngine) {
    EXPECT_EQ(ETIMEDOUT, start(GPU_DEAF));
    EXPECT_STREQ("the render engine does not run", why);
    EXPECT_EQ(before, xdrm_test_allocations());
    gt = nullptr;
}

// What one context leaves in the registers, no other ever sees.
TEST_F(Gt, ContextsDoNotSeeEachOthersRegisters) {
    ASSERT_EQ(0, start());
    User a(gt);
    const uint32_t set[] = {0x11000001, 0x2600, 0x5ec2e7, 0x05000000};
    memcpy(a.p, set, sizeof(set));
    ASSERT_EQ(0, xi_ctx_run(a.ctx, kVa, 100));
    EXPECT_EQ(0x5ec2e7u, gpu_reg(0x2600));
    User b(gt);
    b.store(kVa + 4096, 1);
    ASSERT_EQ(0, xi_ctx_run(b.ctx, kVa, 100));
    EXPECT_EQ(0u, gpu_reg(0x2600));
    a.store(kVa + 4096, 1);
    ASSERT_EQ(0, xi_ctx_run(a.ctx, kVa, 100));
    EXPECT_EQ(0x5ec2e7u, gpu_reg(0x2600));
}

TEST_F(Gt, Selftest) {
    ASSERT_EQ(0, start());
    EXPECT_EQ(0, xi_gt_selftest(gt, true));
    EXPECT_STREQ("GPU test: passed", gpu_log());
}

TEST_F(Gt, SelftestOnADeadEngine) {
    ASSERT_EQ(0, start());
    gpu_set_mode(GPU_DEAF);
    EXPECT_EQ(ETIMEDOUT, xi_gt_selftest(gt, true));
    EXPECT_STREQ("GPU test: FAILED", gpu_log());
    stop();
    EXPECT_EQ(before, xdrm_test_allocations());
}

}  // namespace
