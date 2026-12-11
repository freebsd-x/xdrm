// xdrm_intel's GPU as programs use it: the i915 ioctls, through real libdrm,
// on a simulated GPU and display.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <i915_drm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <cerrno>
#include <cstring>
#include <vector>

#include "../os/user/xdrm_test.h"
#include "xi_gpu_sim.h"
#include "xi_sim.h"

namespace {

constexpr uint64_t kPinned = EXEC_OBJECT_PINNED | EXEC_OBJECT_SUPPORTS_48B_ADDRESS;
constexpr uint64_t kA = 0x10'0000'0000, kB = 0x20'0000'0000;

struct Buf {
    uint32_t handle = 0;
    uint64_t size = 0;
    uint32_t* p = nullptr;
};

class Gem : public ::testing::Test {
protected:
    int fd = -1;
    long before = 0;
    bool leaks = false;

    void SetUp() override {
        before = xdrm_test_allocations();
        sim_reset();
        gpu_reset(GPU_OK);
        const char* why = nullptr;
        ASSERT_EQ(0, sim_create(&why)) << why;
        ASSERT_EQ(0, gpu_attach());
        xdrm_test_set_privileged(false);
        fd = xdrm_test_open();
        ASSERT_GE(fd, 0);
    }
    void TearDown() override {
        xdrm_test_close(fd);
        xdrm_test_destroy_device();
        if (leaks)
            EXPECT_GT(xdrm_test_allocations(), before);
        else
            EXPECT_EQ(before, xdrm_test_allocations());
        EXPECT_EQ(0u, gpu_bad()) << gpu_bad_why();
        EXPECT_EQ(0u, sim_bad_writes());
    }

    // 0 or errno.
    static int io(int f, unsigned long req, void* arg) {
        return drmIoctl(f, req, arg) == 0 ? 0 : errno;
    }
    int io(unsigned long req, void* arg) { return io(fd, req, arg); }

    Buf make(uint64_t size, int f = -1) {
        if (f < 0) f = fd;
        drm_i915_gem_create c = {};
        c.size = size;
        EXPECT_EQ(0, io(f, DRM_IOCTL_I915_GEM_CREATE, &c));
        Buf b;
        b.handle = c.handle;
        b.size = c.size;
        drm_i915_gem_mmap_offset m = {};
        m.handle = c.handle;
        m.flags = I915_MMAP_OFFSET_WB;
        EXPECT_EQ(0, io(f, DRM_IOCTL_I915_GEM_MMAP_OFFSET, &m));
        b.p = static_cast<uint32_t*>(xdrm_test_mmap(f, m.offset, c.size));
        EXPECT_NE(nullptr, b.p);
        return b;
    }
    uint32_t context(int f = -1) {
        drm_i915_gem_context_create c = {};
        EXPECT_EQ(0, io(f < 0 ? fd : f, DRM_IOCTL_I915_GEM_CONTEXT_CREATE, &c));
        return c.ctx_id;
    }
    static drm_i915_gem_exec_object2 at(const Buf& b, uint64_t va) {
        drm_i915_gem_exec_object2 o = {};
        o.handle = b.handle;
        o.offset = va;
        o.flags = kPinned;
        return o;
    }
    int exec(std::vector<drm_i915_gem_exec_object2> o, uint32_t ctx = 0,
             int f = -1, uint64_t flags = 0, uint32_t start = 0) {
        drm_i915_gem_execbuffer2 e = {};
        e.buffers_ptr = reinterpret_cast<uintptr_t>(o.data());
        e.buffer_count = o.size();
        e.batch_start_offset = start;
        e.flags = I915_EXEC_RENDER | I915_EXEC_NO_RELOC |
                  I915_EXEC_HANDLE_LUT | flags;
        e.rsvd1 = ctx;
        return io(f < 0 ? fd : f, DRM_IOCTL_I915_GEM_EXECBUFFER2, &e);
    }
    static void store(const Buf& b, uint64_t to, uint32_t val, uint32_t off = 0) {
        const uint32_t c[] = {0x10000002, uint32_t(to), uint32_t(to >> 32), val,
                              0x05000000, 0};
        memcpy(b.p + off / 4, c, sizeof(c));
    }
    static void hang(const Buf& b, uint64_t va) {
        const uint32_t c[] = {0x18800101, uint32_t(va), uint32_t(va >> 32)};
        memcpy(b.p, c, sizeof(c));
    }
    int param(int which) {
        int v = -1;
        drm_i915_getparam_t g = {};
        g.param = which;
        g.value = &v;
        const int e = io(DRM_IOCTL_I915_GETPARAM, &g);
        return e != 0 ? -e : v;
    }
};

TEST_F(Gem, RunsABatch) {
    const Buf batch = make(4096), out = make(4096);
    store(batch, kB + 8, 0xabcd);
    ASSERT_EQ(0, exec({at(out, kB), at(batch, kA)}));
    EXPECT_EQ(0xabcdu, out.p[2]);
}

TEST_F(Gem, BatchFirstAndOffset) {
    const Buf batch = make(8192), out = make(4096);
    store(batch, kB, 1);
    store(batch, kB + 4, 2, 4096);
    ASSERT_EQ(0, exec({at(batch, kA), at(out, kB)}, 0, -1,
                      I915_EXEC_BATCH_FIRST, 4096));
    EXPECT_EQ(0u, out.p[0]);
    EXPECT_EQ(2u, out.p[1]);
}

TEST_F(Gem, HighAddressesAreSignExtended) {
    const Buf batch = make(4096), out = make(4096);
    const uint64_t va = 0xffff'8000'0000'0000;
    store(batch, va & 0xffff'ffff'ffff, 7);
    ASSERT_EQ(0, exec({at(out, va), at(batch, kA)}));
    EXPECT_EQ(7u, out.p[0]);
    EXPECT_EQ(EINVAL, exec({at(out, va & 0xffff'ffff'ffff), at(batch, kA)}));
    EXPECT_EQ(EINVAL, exec({at(out, 1ull << 48), at(batch, kA)}));
    const Buf two = make(8192);  // past the end
    EXPECT_EQ(EINVAL, exec({at(two, ~0xfffull), at(batch, kA)}));
}

TEST_F(Gem, WhatIsMovedAwayIsReallyGone) {
    const Buf batch = make(4096), x = make(4 * 4096), y = make(4096);
    store(batch, kB + 4096, 1);
    ASSERT_EQ(0, exec({at(x, kB), at(batch, kA)}));
    EXPECT_EQ(1u, x.p[1024]);
    // y takes the second page of where x was: all of x goes.
    store(batch, kB + 4096, 2);
    ASSERT_EQ(0, exec({at(y, kB + 4096), at(batch, kA)}));
    EXPECT_EQ(1u, x.p[1024]);
    EXPECT_EQ(2u, y.p[0]);
    store(batch, kB + 8192, 3);
    ASSERT_EQ(0, exec({at(y, kB + 4096), at(batch, kA)}));
    EXPECT_EQ(0u, x.p[2048]);
    // And x over y, starting before it.
    store(batch, kB + 4096, 4);
    ASSERT_EQ(0, exec({at(x, kB), at(batch, kA)}));
    EXPECT_EQ(4u, x.p[1024]);
    EXPECT_EQ(2u, y.p[0]);
    // No trace of y is left there, to take x's page along.
    drm_gem_close c = {};
    c.handle = y.handle;
    ASSERT_EQ(0, io(DRM_IOCTL_GEM_CLOSE, &c));
    store(batch, kB + 4096, 5);
    ASSERT_EQ(0, exec({at(x, kB), at(batch, kA)}));
    EXPECT_EQ(5u, x.p[1024]);
}

TEST_F(Gem, ClosedBufferIsUnmapped) {
    const Buf batch = make(4096);
    Buf out = make(4096);
    store(batch, kB, 5);
    ASSERT_EQ(0, exec({at(out, kB), at(batch, kA)}));
    drm_gem_close c = {};
    c.handle = out.handle;
    drm_i915_gem_get_aperture a1 = {}, a2 = {};
    ASSERT_EQ(0, io(DRM_IOCTL_I915_GEM_GET_APERTURE, &a1));
    ASSERT_EQ(0, io(DRM_IOCTL_GEM_CLOSE, &c));
    ASSERT_EQ(0, io(DRM_IOCTL_I915_GEM_GET_APERTURE, &a2));
    EXPECT_EQ(a1.aper_available_size + 4096, a2.aper_available_size);
    ASSERT_EQ(0, exec({at(batch, kA)}));
    ASSERT_EQ(ENOENT, exec({at(out, kB), at(batch, kA)}));
}

TEST_F(Gem, ManyBuffersInAndOut) {
    const Buf batch = make(4096);
    for (int round = 0; round < 20; round++) {
        std::vector<Buf> b;
        std::vector<drm_i915_gem_exec_object2> o;
        for (int i = 0; i < 100; i++) {
            b.push_back(make(4096 * (1 + (i * 7 + round) % 5)));
            o.push_back(at(b.back(), kB + uint64_t((i * 37) % 100) * 0x8000));
        }
        o.push_back(at(batch, kA));
        store(batch, kB + uint64_t((42 * 37) % 100) * 0x8000, round + 1);
        ASSERT_EQ(0, exec(o));
        EXPECT_EQ(uint32_t(round + 1), b[42].p[0]);
        for (auto& x : b) {
            drm_gem_close c = {};
            c.handle = x.handle;
            ASSERT_EQ(0, io(DRM_IOCTL_GEM_CLOSE, &c));
        }
    }
}

TEST_F(Gem, ContextsHaveTheirOwnAddresses) {
    const uint32_t c1 = context(), c2 = context();
    EXPECT_NE(c1, c2);
    const Buf batch = make(4096), x = make(4096), y = make(4096);
    store(batch, kB, 1);
    ASSERT_EQ(0, exec({at(x, kB), at(batch, kA)}, c1));
    ASSERT_EQ(0, exec({at(y, kB), at(batch, kA)}, c2));
    store(batch, kB, 2);
    ASSERT_EQ(0, exec({at(batch, kA)}, c1));  // x is still there
    EXPECT_EQ(2u, x.p[0]);
    EXPECT_EQ(1u, y.p[0]);
    drm_i915_gem_context_destroy d = {};
    d.ctx_id = c1;
    ASSERT_EQ(0, io(DRM_IOCTL_I915_GEM_CONTEXT_DESTROY, &d));
    EXPECT_EQ(ENOENT, io(DRM_IOCTL_I915_GEM_CONTEXT_DESTROY, &d));
    EXPECT_EQ(ENOENT, exec({at(batch, kA)}, c1));
    ASSERT_EQ(0, exec({at(y, kB), at(batch, kA)}, c2));
}

TEST_F(Gem, FilesAreApart) {
    const int other = xdrm_test_open();
    ASSERT_GE(other, 0);
    const uint32_t ctx = context();
    const Buf mine = make(4096);
    make(4096);
    const Buf batch = make(4096, other);
    EXPECT_EQ(ENOENT, exec({at(batch, kA)}, ctx, other));
    drm_i915_gem_exec_object2 o = {};
    o.handle = 2;  // mine only
    o.flags = kPinned;
    EXPECT_EQ(ENOENT, exec({o}, 0, other));
    // Where my buffer is, the other file finds nothing.
    const Buf b = make(4096);
    store(b, kB, 1);
    ASSERT_EQ(0, exec({at(mine, kB), at(b, kA)}));
    store(batch, kB, 2);
    ASSERT_EQ(0, exec({at(batch, kA)}, 0, other));
    EXPECT_EQ(1u, mine.p[0]);
    xdrm_test_close(other);
    ASSERT_EQ(0, exec({at(mine, kB), at(b, kA)}));
}

TEST_F(Gem, RefusesWhatItDoesNotDo) {
    const Buf batch = make(4096), out = make(4096);
    store(batch, kB, 1);
    const unsigned ran = gpu_batches();
    for (uint64_t f : {uint64_t(I915_EXEC_SECURE), uint64_t(I915_EXEC_FENCE_IN),
                       uint64_t(I915_EXEC_FENCE_OUT),
                       uint64_t(I915_EXEC_FENCE_ARRAY | I915_EXEC_USE_EXTENSIONS),
                       uint64_t(I915_EXEC_BLT), uint64_t(1) << 40})
        EXPECT_EQ(EINVAL, exec({at(batch, kA)}, 0, -1, f)) << f;
    EXPECT_EQ(EINVAL, exec({}));
    EXPECT_EQ(EINVAL, exec({at(batch, kA)}, 0, -1, 0, 4));
    EXPECT_EQ(EINVAL, exec({at(batch, kA)}, 0, -1, 0, 4096));
    EXPECT_EQ(EINVAL, exec({at(batch, kA + 8)}));
    EXPECT_EQ(EINVAL, exec({at(out, kA), at(batch, kA)}));
    EXPECT_EQ(EINVAL, exec({at(batch, kB), at(batch, kB)}));
    auto o = at(batch, kA);
    o.flags &= ~uint64_t(EXEC_OBJECT_PINNED);
    EXPECT_EQ(EINVAL, exec({o}));
    o = at(batch, kA);
    o.flags &= ~uint64_t(EXEC_OBJECT_SUPPORTS_48B_ADDRESS);
    EXPECT_EQ(EINVAL, exec({o}));
    o = at(batch, kA);
    o.relocation_count = 1;
    EXPECT_EQ(EINVAL, exec({o}));
    o = at(batch, kA);
    o.handle = 999;
    EXPECT_EQ(ENOENT, exec({o}));
    EXPECT_EQ(ENOENT, exec({at(batch, kA)}, 77));
    drm_i915_gem_execbuffer2 e = {};
    e.buffer_count = 0x7fffffff;
    e.buffers_ptr = 8;
    EXPECT_EQ(EINVAL, io(DRM_IOCTL_I915_GEM_EXECBUFFER2, &e));
    EXPECT_EQ(ran, gpu_batches());
}

TEST_F(Gem, AHangIsTold) {
    const uint32_t bad = context(), good = context();
    const Buf batch = make(4096), ok = make(4096), out = make(4096);
    hang(batch, kA);
    EXPECT_EQ(EIO, exec({at(batch, kA)}, bad));
    EXPECT_EQ(EIO, exec({at(batch, kA)}, bad));
    drm_i915_reset_stats s = {};
    s.ctx_id = bad;
    ASSERT_EQ(0, io(DRM_IOCTL_I915_GET_RESET_STATS, &s));
    EXPECT_EQ(1u, s.batch_active);
    s = {};
    s.ctx_id = good;
    ASSERT_EQ(0, io(DRM_IOCTL_I915_GET_RESET_STATS, &s));
    EXPECT_EQ(0u, s.batch_active);
    store(ok, kB, 3);
    ASSERT_EQ(0, exec({at(out, kB), at(ok, kA)}, good));
    EXPECT_EQ(3u, out.p[0]);
}

// The buffers it had must never be used again: that they stay (and all else
// goes) is what TearDown would find.
TEST_F(Gem, NoResetKeepsTheBuffers) {
    const Buf batch = make(4096);
    hang(batch, kA);
    gpu_set_mode(GPU_NO_RESET);
    EXPECT_EQ(EIO, exec({at(batch, kA)}));
    EXPECT_EQ(EIO, exec({at(batch, kA)}, context()));
    drm_gem_close c = {};
    c.handle = batch.handle;
    ASSERT_EQ(0, io(DRM_IOCTL_GEM_CLOSE, &c));
    EXPECT_EQ(0x18800101u, batch.p[0]);
    leaks = true;
}

TEST_F(Gem, WhatMesaAsksFor) {
    EXPECT_EQ(0x5917, param(I915_PARAM_CHIPSET_ID));
    EXPECT_EQ(7, param(I915_PARAM_REVISION));
    EXPECT_EQ(1, param(I915_PARAM_HAS_WAIT_TIMEOUT));
    EXPECT_EQ(1, param(I915_PARAM_HAS_EXECBUF2));
    EXPECT_EQ(1, param(I915_PARAM_HAS_EXEC_SOFTPIN));
    EXPECT_EQ(1, param(I915_PARAM_HAS_EXEC_ASYNC));
    EXPECT_EQ(1, param(I915_PARAM_HAS_EXEC_CAPTURE));
    EXPECT_EQ(4, param(I915_PARAM_MMAP_GTT_VERSION));
    EXPECT_EQ(1, param(I915_PARAM_SLICE_MASK));
    EXPECT_EQ(7, param(I915_PARAM_SUBSLICE_MASK));
    EXPECT_EQ(3, param(I915_PARAM_SUBSLICE_TOTAL));
    EXPECT_EQ(24, param(I915_PARAM_EU_TOTAL));
    EXPECT_EQ(12000000, param(I915_PARAM_CS_TIMESTAMP_FREQUENCY));
    EXPECT_EQ(1, param(I915_PARAM_HAS_EXEC_FENCE_ARRAY));
    EXPECT_EQ(1, param(I915_PARAM_HAS_EXEC_TIMELINE_FENCES));
    EXPECT_EQ(0, param(I915_PARAM_HAS_EXEC_FENCE));
    EXPECT_EQ(-EINVAL, param(12345));
    drm_i915_gem_userptr u = {};
    EXPECT_EQ(ENODEV, io(DRM_IOCTL_I915_GEM_USERPTR, &u));
    drm_i915_reg_read rr = {};
    rr.offset = 0x2358 | I915_REG_READ_8B_WA;
    EXPECT_EQ(0, io(DRM_IOCTL_I915_REG_READ, &rr));
    rr.offset = 0x2080;
    EXPECT_EQ(EINVAL, io(DRM_IOCTL_I915_REG_READ, &rr));
}

TEST_F(Gem, ContextParams) {
    drm_i915_gem_context_param p = {};
    p.param = I915_CONTEXT_PARAM_GTT_SIZE;
    ASSERT_EQ(0, io(DRM_IOCTL_I915_GEM_CONTEXT_GETPARAM, &p));
    EXPECT_EQ(1ull << 48, p.value);
    p = {};
    p.param = I915_CONTEXT_PARAM_PRIORITY;
    p.value = uint64_t(-512);
    EXPECT_EQ(0, io(DRM_IOCTL_I915_GEM_CONTEXT_SETPARAM, &p));
    p.value = 512;
    EXPECT_EQ(EPERM, io(DRM_IOCTL_I915_GEM_CONTEXT_SETPARAM, &p));
    p.value = 5000;
    EXPECT_EQ(EINVAL, io(DRM_IOCTL_I915_GEM_CONTEXT_SETPARAM, &p));
    p = {};
    p.param = I915_CONTEXT_PARAM_RECOVERABLE;
    EXPECT_EQ(0, io(DRM_IOCTL_I915_GEM_CONTEXT_SETPARAM, &p));
    p.value = 9;
    EXPECT_EQ(0, io(DRM_IOCTL_I915_GEM_CONTEXT_GETPARAM, &p));
    EXPECT_EQ(0u, p.value);
    p = {};
    p.param = I915_CONTEXT_PARAM_VM;
    EXPECT_EQ(EINVAL, io(DRM_IOCTL_I915_GEM_CONTEXT_GETPARAM, &p));

    drm_i915_gem_context_create_ext_setparam a = {}, b = {};
    a.base.name = b.base.name = I915_CONTEXT_CREATE_EXT_SETPARAM;
    a.base.next_extension = reinterpret_cast<uintptr_t>(&b);
    a.param.param = I915_CONTEXT_PARAM_RECOVERABLE;
    b.param.param = I915_CONTEXT_PARAM_PRIORITY;
    drm_i915_gem_context_create_ext c = {};
    c.flags = I915_CONTEXT_CREATE_FLAGS_USE_EXTENSIONS;
    c.extensions = reinterpret_cast<uintptr_t>(&a);
    EXPECT_EQ(0, io(DRM_IOCTL_I915_GEM_CONTEXT_CREATE_EXT, &c));
    EXPECT_NE(0u, c.ctx_id);
    b.base.next_extension = reinterpret_cast<uintptr_t>(&a);  // round and round
    EXPECT_EQ(E2BIG, io(DRM_IOCTL_I915_GEM_CONTEXT_CREATE_EXT, &c));
    b.base.next_extension = 0;
    b.param.param = I915_CONTEXT_PARAM_ENGINES;
    EXPECT_EQ(EINVAL, io(DRM_IOCTL_I915_GEM_CONTEXT_CREATE_EXT, &c));
}

TEST_F(Gem, OnlySoManyContexts) {
    int n = 0, e = 0;
    while (n < 1000) {
        drm_i915_gem_context_create c = {};
        if ((e = io(DRM_IOCTL_I915_GEM_CONTEXT_CREATE, &c)) != 0) break;
        n++;
    }
    EXPECT_EQ(64, n);
    EXPECT_EQ(ENOSPC, e);
    for (uint32_t id = 1; id < 300; id++) {
        drm_i915_gem_context_destroy d = {};
        d.ctx_id = id;
        ASSERT_EQ(0, io(DRM_IOCTL_I915_GEM_CONTEXT_DESTROY, &d));
        context();
    }
}

TEST_F(Gem, MemoryHasALimit) {
    gpu_set_gem_limit(64 * 4096);
    drm_i915_gem_create c = {};
    c.size = 65 * 4096;
    EXPECT_EQ(ENOMEM, io(DRM_IOCTL_I915_GEM_CREATE, &c));
    c.size = ~0ull;
    EXPECT_EQ(ENOMEM, io(DRM_IOCTL_I915_GEM_CREATE, &c));
    c.size = 0;
    EXPECT_EQ(EINVAL, io(DRM_IOCTL_I915_GEM_CREATE, &c));
    const Buf b = make(40 * 4096 - 5);
    EXPECT_EQ(40u * 4096, b.size);
    drm_i915_gem_get_aperture a = {};
    EXPECT_EQ(0, io(DRM_IOCTL_I915_GEM_GET_APERTURE, &a));
    EXPECT_EQ(24u * 4096, a.aper_available_size);
    c.size = 25 * 4096;
    EXPECT_EQ(ENOMEM, io(DRM_IOCTL_I915_GEM_CREATE, &c));
    drm_gem_close cl = {};
    cl.handle = b.handle;
    ASSERT_EQ(0, io(DRM_IOCTL_GEM_CLOSE, &cl));
    make(64 * 4096);
}

TEST_F(Gem, BufferNotes) {
    const Buf b = make(8192);
    drm_i915_gem_set_tiling s = {};
    s.handle = b.handle;
    s.tiling_mode = I915_TILING_X;
    s.stride = 512;
    EXPECT_EQ(0, io(DRM_IOCTL_I915_GEM_SET_TILING, &s));
    drm_i915_gem_get_tiling g = {};
    g.handle = b.handle;
    EXPECT_EQ(0, io(DRM_IOCTL_I915_GEM_GET_TILING, &g));
    EXPECT_EQ(uint32_t(I915_TILING_X), g.tiling_mode);
    EXPECT_EQ(uint32_t(I915_BIT_6_SWIZZLE_NONE), g.swizzle_mode);
    drm_i915_gem_madvise m = {};
    m.handle = b.handle;
    m.madv = I915_MADV_DONTNEED;
    EXPECT_EQ(0, io(DRM_IOCTL_I915_GEM_MADVISE, &m));
    EXPECT_EQ(1u, m.retained);
    drm_i915_gem_wait w = {};
    w.bo_handle = b.handle;
    w.timeout_ns = -1;
    EXPECT_EQ(0, io(DRM_IOCTL_I915_GEM_WAIT, &w));
    w.bo_handle = 99;
    EXPECT_EQ(ENOENT, io(DRM_IOCTL_I915_GEM_WAIT, &w));
    drm_i915_gem_busy bu = {};
    bu.handle = b.handle;
    EXPECT_EQ(0, io(DRM_IOCTL_I915_GEM_BUSY, &bu));
    EXPECT_EQ(0u, bu.busy);
}

// The display reads memory past the caches: from when it is to show a buffer,
// the GPU draws past them too.
TEST_F(Gem, WhatIsDrawnCanBeShown) {
    drmModeRes* res = drmModeGetResources(fd);
    ASSERT_NE(nullptr, res);
    drmModeConnector* c = drmModeGetConnector(fd, res->connectors[0]);
    ASSERT_NE(nullptr, c);
    const Buf b = make(SIM_W * 4 * SIM_H);
    const Buf batch = make(4096);
    store(batch, kB + 64, 0x112233);
    ASSERT_EQ(0, exec({at(b, kB), at(batch, kA)}));
    EXPECT_EQ(0x83u, gpu_store_pte() & 0xfff);  // cached
    const unsigned flushes = xdrm_test_flushes();
    uint32_t fb = 0, again = 0;
    ASSERT_EQ(0, drmModeAddFB(fd, SIM_W, SIM_H, 24, 32, SIM_W * 4, b.handle, &fb));
    EXPECT_EQ(flushes + 1, xdrm_test_flushes());  // what was drawn before
    ASSERT_EQ(0, drmModeAddFB(fd, SIM_W, SIM_H, 24, 32, SIM_W * 4, b.handle, &again));
    EXPECT_EQ(flushes + 1, xdrm_test_flushes());
    ASSERT_EQ(0, drmModeRmFB(fd, again));
    EXPECT_EQ(0, drmModeSetCrtc(fd, res->crtcs[0], fb, 0, 0, res->connectors,
                                1, c->modes));
    xdrm_test_advance(50'000'000);
    EXPECT_EQ(0x112233u, sim_pixel(16, 0));
    // The same addresses, in the same context: not as they were.
    store(batch, kB + 64, 0x445566);
    ASSERT_EQ(0, exec({at(b, kB), at(batch, kA)}));
    EXPECT_EQ(0x1bu, gpu_store_pte() & 0xfff);
    EXPECT_EQ(0x445566u, sim_pixel(16, 0));
    // Nor at others, or after it is not shown any more.
    ASSERT_EQ(0, drmModeRmFB(fd, fb));
    store(batch, kB + 0x1000000 + 64, 1);
    ASSERT_EQ(0, exec({at(b, kB + 0x1000000), at(batch, kA)}));
    EXPECT_EQ(0x1bu, gpu_store_pte() & 0xfff);
    drm_i915_gem_caching ca = {};
    ca.handle = b.handle;
    EXPECT_EQ(0, io(DRM_IOCTL_I915_GEM_GET_CACHING, &ca));
    EXPECT_EQ(uint32_t(I915_CACHING_NONE), ca.caching);
    ca.caching = I915_CACHING_CACHED;
    EXPECT_NE(0, io(DRM_IOCTL_I915_GEM_SET_CACHING, &ca));
    drmModeFreeConnector(c);
    drmModeFreeResources(res);
}

TEST_F(Gem, DumbBuffersCanBeRenderedTo) {
    drm_mode_create_dumb d = {};
    d.width = d.height = 64;
    d.bpp = 32;
    ASSERT_EQ(0, io(DRM_IOCTL_MODE_CREATE_DUMB, &d));
    drm_mode_map_dumb m = {};
    m.handle = d.handle;
    ASSERT_EQ(0, io(DRM_IOCTL_MODE_MAP_DUMB, &m));
    Buf out;
    out.handle = d.handle;
    out.p = static_cast<uint32_t*>(xdrm_test_mmap(fd, m.offset, d.size));
    const Buf batch = make(4096);
    store(batch, kB + 64, 0xff8800);
    ASSERT_EQ(0, exec({at(out, kB), at(batch, kA)}));
    EXPECT_EQ(0xff8800u, out.p[16]);
    EXPECT_EQ(0x1bu, gpu_store_pte() & 0xfff);  // uncached, as the display is
    const Buf own = make(4096);
    ASSERT_EQ(0, exec({at(own, kB), at(batch, kA)}));
    EXPECT_EQ(0x83u, gpu_store_pte() & 0xfff);  // cached
}

}  // namespace
