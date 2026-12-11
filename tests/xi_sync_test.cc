// xdrm's sync objects, sync files, dma-bufs and render node, through real
// libdrm, on the simulated GPU and display.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <fcntl.h>
#include <i915_drm.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <cerrno>
#include <cstring>
#include <string>
#include <vector>

#include "../os/user/xdrm_test.h"
#include "xi_gpu_sim.h"
#include "xi_sim.h"

namespace {

constexpr uint64_t kA = 0x10'0000'0000, kB = 0x20'0000'0000;

// <linux/dma-buf.h>, <linux/sync_file.h>
struct SyncFd { uint32_t flags; int32_t fd; };
struct Merge { char name[32]; int32_t fd2, fence; uint32_t flags, pad; };
struct Info { char name[32]; int32_t status; uint32_t flags, n, pad; uint64_t at; };
struct FenceInfo { char obj[32], drv[32]; int32_t status; uint32_t flags; uint64_t ns; };
constexpr unsigned long kExport = _IOWR('b', 2, SyncFd), kImport = _IOW('b', 3, SyncFd),
    kSync = _IOW('b', 0, uint64_t), kMerge = _IOWR('>', 3, Merge), kInfo = _IOWR('>', 4, Info);

int g_fd;
uint32_t g_handle;

class Sync : public ::testing::Test {
protected:
    int fd = -1;
    long before = 0;
    uint64_t next = kA;

    void SetUp() override {
        before = xdrm_test_allocations();
        sim_reset();
        gpu_reset(GPU_OK);
        const char* why = nullptr;
        ASSERT_EQ(0, sim_create(&why)) << why;
        ASSERT_EQ(0, gpu_attach());
        xdrm_test_set_privileged(false);
        fd = xdrm_test_open_render();
        ASSERT_GE(fd, 0);
    }
    void TearDown() override {
        xdrm_test_hold_workers(false);
        close(fd);
        xdrm_test_destroy_device();
        EXPECT_EQ(before, xdrm_test_allocations());
        EXPECT_EQ(0u, gpu_bad()) << gpu_bad_why();
    }

    static int io(int f, unsigned long req, void* arg) {
        return drmIoctl(f, req, arg) == 0 ? 0 : errno;
    }
    uint32_t obj(uint32_t flags = 0, int f = -1) {
        uint32_t h = 0;
        EXPECT_EQ(0, drmSyncobjCreate(f < 0 ? fd : f, flags, &h));
        return h;
    }
    int wait(std::vector<uint32_t> h, int64_t until = 0, uint32_t flags = 0,
             uint32_t* first = nullptr) {
        return -drmSyncobjWait(fd, h.data(), h.size(), until, flags, first);
    }
    int waitAt(uint32_t h, uint64_t point, int64_t until = 0, uint32_t flags = 0) {
        return -drmSyncobjTimelineWait(fd, &h, &point, 1, until, flags, nullptr);
    }
    int signalAt(uint32_t h, uint64_t point) {
        return drmSyncobjTimelineSignal(fd, &h, &point, 1) == 0 ? 0 : errno;
    }
    uint64_t value(uint32_t h) {
        uint64_t v = ~0ull;
        EXPECT_EQ(0, drmSyncobjQuery(fd, &h, &v, 1));
        return v;
    }
    uint32_t* map(int f, uint32_t handle, uint64_t size) {
        drm_i915_gem_mmap_offset m = {};
        m.handle = handle;
        m.flags = I915_MMAP_OFFSET_WB;
        EXPECT_EQ(0, io(f, DRM_IOCTL_I915_GEM_MMAP_OFFSET, &m));
        return static_cast<uint32_t*>(xdrm_test_mmap(f, m.offset, size));
    }
    uint32_t buf(uint64_t size = 4096, int f = -1) {
        drm_i915_gem_create c = {};
        c.size = size;
        EXPECT_EQ(0, io(f < 0 ? fd : f, DRM_IOCTL_I915_GEM_CREATE, &c));
        return c.handle;
    }
    // A batch that stores 7 to the start of `out`.
    int exec(uint32_t out, std::vector<drm_i915_gem_exec_fence> fences,
             const std::vector<uint64_t>* points = nullptr, bool hang = false) {
        const uint64_t at = (next += 4096);  // none waits for the last one's place
        const uint32_t batch = buf();
        const uint32_t store[] = {0x10000002, uint32_t(kB), uint32_t(kB >> 32), 7, 0x05000000, 0};
        const uint32_t loop[] = {0x18800101, uint32_t(at), uint32_t(at >> 32)};
        memcpy(map(fd, batch, 4096), hang ? loop : store, hang ? sizeof(loop) : sizeof(store));
        drm_i915_gem_exec_object2 o[2] = {};
        o[0].handle = out;
        o[0].offset = kB;
        o[1].handle = batch;
        o[1].offset = at;
        for (auto& x : o) x.flags = EXEC_OBJECT_PINNED | EXEC_OBJECT_SUPPORTS_48B_ADDRESS;
        drm_i915_gem_execbuffer2 e = {};
        e.buffers_ptr = reinterpret_cast<uintptr_t>(o);
        e.buffer_count = 2;
        e.flags = I915_EXEC_RENDER | I915_EXEC_NO_RELOC | I915_EXEC_HANDLE_LUT;
        drm_i915_gem_execbuffer_ext_timeline_fences t = {};
        if (points != nullptr) {
            t.base.name = DRM_I915_GEM_EXECBUFFER_EXT_TIMELINE_FENCES;
            t.fence_count = fences.size();
            t.handles_ptr = reinterpret_cast<uintptr_t>(fences.data());
            t.values_ptr = reinterpret_cast<uintptr_t>(points->data());
            e.flags |= I915_EXEC_USE_EXTENSIONS;
            e.cliprects_ptr = reinterpret_cast<uintptr_t>(&t);
        } else if (!fences.empty()) {
            e.flags |= I915_EXEC_FENCE_ARRAY;
            e.num_cliprects = fences.size();
            e.cliprects_ptr = reinterpret_cast<uintptr_t>(fences.data());
        }
        const int r = io(fd, DRM_IOCTL_I915_GEM_EXECBUFFER2, &e);
        drmCloseBufferHandle(fd, batch);
        return r;
    }
};

TEST_F(Sync, SaysItIsI915) {
    drmVersionPtr v = drmGetVersion(fd);
    ASSERT_NE(nullptr, v);
    EXPECT_STREQ("i915", v->name);
    EXPECT_EQ(1, v->version_major);
    EXPECT_EQ(6, v->version_minor);
    drmFreeVersion(v);
    uint64_t cap = 0;
    for (int c : {DRM_CAP_SYNCOBJ, DRM_CAP_SYNCOBJ_TIMELINE}) {
        EXPECT_EQ(0, drmGetCap(fd, c, &cap));
        EXPECT_EQ(1u, cap);
    }
    EXPECT_EQ(0, drmGetCap(fd, DRM_CAP_PRIME, &cap));
    EXPECT_EQ(3u, cap);
}

TEST_F(Sync, RenderNodeCannotTouchTheDisplay) {
    // It is no master, though first: the next one is.
    const int card = xdrm_test_open();
    EXPECT_TRUE(drmIsMaster(card));
    EXPECT_EQ(nullptr, drmModeGetResources(fd));
    EXPECT_EQ(EACCES, errno);
    drm_mode_create_dumb d = {};
    d.width = d.height = 16;
    d.bpp = 32;
    EXPECT_EQ(EACCES, io(fd, DRM_IOCTL_MODE_CREATE_DUMB, &d));
    EXPECT_EQ(EACCES, drmSetMaster(fd) == 0 ? 0 : errno);
    drm_auth a = {};
    EXPECT_EQ(EACCES, io(fd, DRM_IOCTL_GET_MAGIC, &a));
    EXPECT_NE(0u, buf());
    close(card);
}

TEST_F(Sync, ComingIsNotDone) {
    const uint32_t out = buf(), a = obj(), b = obj(), t = obj();
    uint32_t* p = map(fd, out, 4096);
    xdrm_test_hold_workers(true);
    ASSERT_EQ(0, exec(out, {{a, I915_EXEC_FENCE_SIGNAL}}));
    EXPECT_EQ(ETIMEDOUT, wait({a}));  // not EINVAL: it is coming
    EXPECT_EQ(0, waitAt(a, 0, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE));
    EXPECT_EQ(0u, p[0]);
    // A batch may wait for one that is queued.
    ASSERT_EQ(0, exec(out, {{a, I915_EXEC_FENCE_WAIT}, {b, I915_EXEC_FENCE_SIGNAL}}));
    EXPECT_EQ(0u, p[0]);
    EXPECT_EQ(0, wait({a}, INT64_MAX));
    EXPECT_EQ(7u, p[0]);
    EXPECT_EQ(0, wait({b}));
    // Points.
    std::vector<uint64_t> p1 = {10}, p2 = {20};
    ASSERT_EQ(0, exec(out, {{t, I915_EXEC_FENCE_SIGNAL}}, &p1));
    ASSERT_EQ(0, exec(out, {{t, I915_EXEC_FENCE_SIGNAL}}, &p2));
    EXPECT_EQ(0u, value(t));
    uint64_t v = 0;
    uint32_t h = t;
    EXPECT_EQ(0, drmSyncobjQuery2(fd, &h, &v, 1, DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED));
    EXPECT_EQ(20u, v);
    EXPECT_EQ(ETIMEDOUT, waitAt(t, 5));
    EXPECT_EQ(ETIMEDOUT, waitAt(t, 20));
    EXPECT_EQ(EINVAL, waitAt(t, 21));
    EXPECT_EQ(0, signalAt(t, 30));  // not before those before it
    EXPECT_EQ(0u, value(t));
    EXPECT_EQ(ETIMEDOUT, waitAt(t, 30));
    // It goes along to another.
    EXPECT_EQ(0, drmSyncobjTransfer(fd, a, 0, t, 10, 0));
    EXPECT_EQ(ETIMEDOUT, wait({a}));
    // And as a file only when it is done.
    memset(p, 0, 4);
    int f = -1;
    EXPECT_EQ(0, drmSyncobjExportSyncFile(fd, a, &f));
    EXPECT_EQ(7u, p[0]);
    close(f);
    EXPECT_EQ(30u, value(t));
    EXPECT_EQ(0, waitAt(t, 30));
    EXPECT_EQ(0, wait({a}));
    // Reset, or signalled: the batch has no say any more.
    ASSERT_EQ(0, exec(out, {{a, I915_EXEC_FENCE_SIGNAL}, {b, I915_EXEC_FENCE_SIGNAL}}));
    EXPECT_EQ(0, drmSyncobjReset(fd, &a, 1));
    EXPECT_EQ(EINVAL, wait({a}));
    EXPECT_EQ(0, drmSyncobjSignal(fd, &b, 1));
    EXPECT_EQ(0, wait({b}));
    std::vector<uint64_t> p3 = {9};
    const uint32_t t2 = obj();
    EXPECT_EQ(0, signalAt(t2, 5));
    ASSERT_EQ(0, exec(out, {{t2, I915_EXEC_FENCE_SIGNAL}}, &p3));
    EXPECT_EQ(0, waitAt(t2, 5));
    EXPECT_EQ(ETIMEDOUT, waitAt(t2, 9));
    EXPECT_EQ(5u, value(t2));
    EXPECT_EQ(0, drmSyncobjReset(fd, &t2, 1));
    EXPECT_EQ(0, signalAt(t2, 1));
    EXPECT_EQ(0, waitAt(t2, 1));
    // Gone, with one on the way.
    ASSERT_EQ(0, exec(out, {{a, I915_EXEC_FENCE_SIGNAL}}));
    EXPECT_EQ(0, drmSyncobjDestroy(fd, a));
    xdrm_test_work();
}

TEST_F(Sync, MorePointsThanItKeeps) {
    const uint32_t out = buf(), t = obj();
    xdrm_test_hold_workers(true);
    std::vector<uint64_t> p = {1};
    ASSERT_EQ(0, exec(out, {{t, I915_EXEC_FENCE_SIGNAL}}, &p));
    for (uint64_t i = 2; i <= 40; i++) EXPECT_EQ(0, signalAt(t, i));
    EXPECT_EQ(ETIMEDOUT, waitAt(t, 1));
    EXPECT_EQ(ETIMEDOUT, waitAt(t, 40));
    EXPECT_EQ(0u, value(t));
    xdrm_test_work();
    EXPECT_EQ(40u, value(t));
    EXPECT_EQ(0, waitAt(t, 1));
}

TEST_F(Sync, AFileOfABufferWaits) {
    const uint32_t out = buf();
    uint32_t* p = map(fd, out, 4096);
    int f = -1;
    ASSERT_EQ(0, drmPrimeHandleToFD(fd, out, DRM_RDWR, &f));
    xdrm_test_hold_workers(true);
    ASSERT_EQ(0, exec(out, {}));
    uint64_t end = 4 | 1, start = 1;
    EXPECT_EQ(0, ioctl(f, kSync, &end));
    EXPECT_EQ(0u, p[0]);
    EXPECT_EQ(0, ioctl(f, kSync, &start));
    EXPECT_EQ(7u, p[0]);
    p[0] = 0;
    ASSERT_EQ(0, exec(out, {}));
    SyncFd s = {1, -1};
    EXPECT_EQ(0, ioctl(f, kExport, &s));
    EXPECT_EQ(7u, p[0]);
    close(s.fd);
    close(f);
}

TEST_F(Sync, SignalResetWait) {
    const uint32_t a = obj(), b = obj(DRM_SYNCOBJ_CREATE_SIGNALED);
    EXPECT_NE(a, b);
    EXPECT_EQ(EINVAL, wait({a}));  // nothing to wait for
    EXPECT_EQ(ETIMEDOUT, wait({a}, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT));
    EXPECT_EQ(0, wait({b}));
    uint32_t first = 99;
    EXPECT_EQ(0, wait({a, b}, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, &first));
    EXPECT_EQ(1u, first);
    EXPECT_EQ(ETIMEDOUT, wait({a, b}, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT |
                                             DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL));
    EXPECT_EQ(0, drmSyncobjSignal(fd, &a, 1));
    EXPECT_EQ(0, wait({a, b}, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL));
    EXPECT_EQ(0, drmSyncobjReset(fd, &b, 1));
    EXPECT_EQ(EINVAL, wait({b}));
    EXPECT_EQ(ENOENT, wait({a, 77}));
    EXPECT_EQ(0, drmSyncobjDestroy(fd, a));
    EXPECT_NE(0, drmSyncobjDestroy(fd, a));
    EXPECT_EQ(ENOENT, wait({a}));
}

TEST_F(Sync, WaitingTakesUntilTheDeadline) {
    const uint32_t a = obj();
    const uint64_t t = xdrm_test_now() + 3000000;
    EXPECT_EQ(ETIMEDOUT, wait({a}, int64_t(t), DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT));
    EXPECT_GE(xdrm_test_now(), t);
}

TEST_F(Sync, WaitingEndsWhenSignalled) {
    g_fd = fd;
    g_handle = obj();
    const unsigned woken = xdrm_test_wakeups();
    xdrm_test_on_sleep([] { drmSyncobjSignal(g_fd, &g_handle, 1); });
    EXPECT_EQ(0, wait({g_handle}, INT64_MAX, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT));
    EXPECT_GT(xdrm_test_wakeups(), woken);
    // Or not when it goes meanwhile: that is for whoever made it to know.
    g_handle = obj();
    xdrm_test_on_sleep([] { drmSyncobjDestroy(g_fd, g_handle); });
    EXPECT_EQ(ETIMEDOUT, wait({g_handle}, int64_t(xdrm_test_now()) + 1000,
                              DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT));
}

TEST_F(Sync, Timeline) {
    const uint32_t a = obj();
    EXPECT_EQ(0u, value(a));
    EXPECT_EQ(0, signalAt(a, 5));
    EXPECT_EQ(5u, value(a));
    EXPECT_EQ(0, waitAt(a, 4));
    EXPECT_EQ(0, waitAt(a, 5));
    EXPECT_EQ(EINVAL, waitAt(a, 6));
    EXPECT_EQ(ETIMEDOUT, waitAt(a, 6, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT));
    EXPECT_EQ(ETIMEDOUT, waitAt(a, 6, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE));
    EXPECT_EQ(0, signalAt(a, 3));  // never back
    EXPECT_EQ(5u, value(a));
    EXPECT_EQ(0, signalAt(a, 1ull << 40));
    EXPECT_EQ(1ull << 40, value(a));
    // As a whole, it is there.
    EXPECT_EQ(0, wait({a}));
    EXPECT_EQ(0, drmSyncobjReset(fd, &a, 1));
    EXPECT_EQ(0u, value(a));
    EXPECT_EQ(EINVAL, waitAt(a, 1));
    // One that is signalled, not as a timeline, has no points.
    EXPECT_EQ(0, drmSyncobjSignal(fd, &a, 1));
    EXPECT_EQ(EINVAL, waitAt(a, 1));
}

TEST_F(Sync, Transfer) {
    const uint32_t line = obj(), one = obj();
    EXPECT_EQ(EINVAL, drmSyncobjTransfer(fd, one, 0, line, 2, 0) == 0 ? 0 : errno);
    EXPECT_EQ(0, signalAt(line, 2));
    EXPECT_EQ(0, drmSyncobjTransfer(fd, one, 0, line, 2, 0));
    EXPECT_EQ(0, wait({one}));
    EXPECT_EQ(0, drmSyncobjTransfer(fd, line, 9, one, 0, 0));
    EXPECT_EQ(9u, value(line));
    EXPECT_EQ(ETIMEDOUT, drmSyncobjTransfer(fd, one, 0, line, 10,
                  DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) == 0 ? 0 : errno);
}

TEST_F(Sync, ObjectsGoToOtherFiles) {
    const int other = xdrm_test_open_render();
    const uint32_t a = obj();
    obj(0, other);
    int pass = -1;
    uint32_t b = 0;
    ASSERT_EQ(0, drmSyncobjHandleToFD(fd, a, &pass));
    ASSERT_EQ(0, drmSyncobjFDToHandle(other, pass, &b));
    EXPECT_NE(a, b);
    close(pass);
    EXPECT_EQ(0, drmSyncobjSignal(other, &b, 1));
    EXPECT_EQ(0, wait({a}));
    // The file alone keeps it.
    ASSERT_EQ(0, drmSyncobjHandleToFD(fd, a, &pass));
    drmSyncobjDestroy(fd, a);
    drmSyncobjDestroy(other, b);
    ASSERT_EQ(0, drmSyncobjFDToHandle(fd, pass, &b));
    EXPECT_EQ(0, wait({b}));
    close(pass);
    close(other);
    // Not just any file.
    EXPECT_NE(0, drmSyncobjFDToHandle(fd, 0, &b));
    EXPECT_NE(0, drmSyncobjFDToHandle(fd, -1, &b));
    EXPECT_NE(0, drmSyncobjFDToHandle(fd, fd, &b));
}

TEST_F(Sync, SyncFiles) {
    const uint32_t a = obj(), b = obj();
    int f = -1;
    EXPECT_NE(0, drmSyncobjExportSyncFile(fd, a, &f));  // of nothing yet
    EXPECT_EQ(0, drmSyncobjSignal(fd, &a, 1));
    ASSERT_EQ(0, drmSyncobjExportSyncFile(fd, a, &f));
    EXPECT_EQ(0, drmSyncobjImportSyncFile(fd, b, f));
    EXPECT_EQ(0, wait({b}));
    EXPECT_NE(0, drmSyncobjImportSyncFile(fd, b, fd));

    Info i = {};
    EXPECT_EQ(0, ioctl(f, kInfo, &i));
    EXPECT_EQ(1, i.status);
    EXPECT_EQ(1u, i.n);
    FenceInfo one = {};
    i.at = reinterpret_cast<uintptr_t>(&one);
    EXPECT_EQ(0, ioctl(f, kInfo, &i));
    EXPECT_EQ(1, one.status);
    EXPECT_NE(0u, one.ns);

    Merge m = {};
    m.fd2 = f;
    EXPECT_EQ(0, ioctl(f, kMerge, &m));
    EXPECT_EQ(0, drmSyncobjImportSyncFile(fd, b, m.fence));
    close(m.fence);
    m.fd2 = fd;
    EXPECT_EQ(-1, ioctl(f, kMerge, &m));
    EXPECT_EQ(-1, ioctl(f, kSync, &m));

    // At a point of a timeline.
    drm_syncobj_handle h = {};
    h.handle = obj();
    const uint32_t line = h.handle;
    h.flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE | DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_TIMELINE;
    h.fd = f;
    h.point = 12;
    EXPECT_EQ(0, io(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &h));
    EXPECT_EQ(12u, value(line));
    close(f);
    h.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE | DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_TIMELINE;
    h.point = 13;
    EXPECT_EQ(EINVAL, io(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h));
    h.point = 11;
    EXPECT_EQ(0, io(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h));
    close(h.fd);
    h.flags = 0;  // a point without a timeline
    EXPECT_EQ(EINVAL, io(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h));
}

TEST_F(Sync, BatchesWaitAndSignal) {
    const uint32_t out = buf(), in = obj(), done = obj();
    const std::vector<drm_i915_gem_exec_fence> f = {{in, I915_EXEC_FENCE_WAIT},
                                                    {done, I915_EXEC_FENCE_SIGNAL}};
    EXPECT_EQ(EINVAL, exec(out, f));
    EXPECT_EQ(EINVAL, wait({done}));
    EXPECT_EQ(0, drmSyncobjSignal(fd, &in, 1));
    EXPECT_EQ(0, exec(out, f));
    EXPECT_EQ(0, wait({done}));
    EXPECT_EQ(7u, *map(fd, out, 4096));
    EXPECT_EQ(ENOENT, exec(out, {{99, I915_EXEC_FENCE_SIGNAL}}));
    EXPECT_EQ(EINVAL, exec(out, {{done, 8}}));
    EXPECT_EQ(EINVAL, exec(out, {{done, 0}}));
    EXPECT_EQ(EINVAL, exec(out, std::vector<drm_i915_gem_exec_fence>(5000, {done, I915_EXEC_FENCE_SIGNAL})));
}

TEST_F(Sync, BatchesOnTimelines) {
    const uint32_t out = buf(), line = obj(), one = obj();
    const std::vector<drm_i915_gem_exec_fence> f = {{line, I915_EXEC_FENCE_WAIT},
                                                    {line, I915_EXEC_FENCE_SIGNAL},
                                                    {one, I915_EXEC_FENCE_SIGNAL}};
    const std::vector<uint64_t> p = {3, 4, 0};
    EXPECT_EQ(EINVAL, exec(out, f, &p));
    EXPECT_EQ(0, signalAt(line, 2));
    EXPECT_EQ(EINVAL, exec(out, f, &p));
    EXPECT_EQ(0, signalAt(line, 3));
    EXPECT_EQ(0, exec(out, f, &p));
    EXPECT_EQ(4u, value(line));
    EXPECT_EQ(0, wait({one}));
    EXPECT_EQ(0u, value(one));
    // Waiting changes nothing.
    const std::vector<uint64_t> zero = {0};
    EXPECT_EQ(0, exec(out, {{line, I915_EXEC_FENCE_WAIT}}, &zero));
    EXPECT_EQ(4u, value(line));
    const std::vector<uint64_t> none;
    EXPECT_EQ(EFAULT, exec(out, {{line, I915_EXEC_FENCE_WAIT}}, &none));
}

TEST_F(Sync, AHangStillSignals) {
    const uint32_t out = buf(), done = obj();
    EXPECT_EQ(0, exec(out, {{done, I915_EXEC_FENCE_SIGNAL}}, nullptr, true));
    EXPECT_EQ(0, wait({done}));
}

TEST_F(Sync, BuffersGoToOtherFiles) {
    const int other = xdrm_test_open_render();
    const uint32_t a = buf(8192);
    buf(4096, other);
    uint32_t* p = map(fd, a, 8192);
    p[5] = 55;
    int pass = -1;
    ASSERT_EQ(0, drmPrimeHandleToFD(fd, a, DRM_CLOEXEC | DRM_RDWR, &pass));
    EXPECT_EQ(8192, lseek(pass, 0, SEEK_END));
    uint32_t b = 0, again = 0;
    ASSERT_EQ(0, drmPrimeFDToHandle(other, pass, &b));
    EXPECT_NE(a, b);
    EXPECT_EQ(55u, map(other, b, 8192)[5]);
    // One handle a file, here too.
    EXPECT_EQ(0, drmPrimeFDToHandle(other, pass, &again));
    EXPECT_EQ(b, again);
    EXPECT_EQ(0, drmPrimeFDToHandle(fd, pass, &again));
    EXPECT_EQ(a, again);
    // The file alone keeps it.
    drmCloseBufferHandle(fd, a);
    drmCloseBufferHandle(other, b);
    ASSERT_EQ(0, drmPrimeFDToHandle(fd, pass, &again));
    EXPECT_EQ(55u, map(fd, again, 8192)[5]);
    close(pass);
    close(other);
    EXPECT_NE(0, drmPrimeFDToHandle(fd, 0, &again));
    EXPECT_NE(0, drmPrimeFDToHandle(fd, fd, &again));
    EXPECT_NE(0, drmPrimeHandleToFD(fd, 99, 0, &pass));
    EXPECT_NE(0, drmPrimeHandleToFD(fd, again, 1 << 30, &pass));
}

TEST_F(Sync, KindsOfFilesAreNotMixed) {
    int b = -1, s = -1, dummy = -1;
    uint32_t h = 0;
    ASSERT_EQ(0, drmPrimeHandleToFD(fd, buf(), 0, &b));
    ASSERT_EQ(0, drmSyncobjHandleToFD(fd, obj(), &s));
    EXPECT_NE(0, drmPrimeFDToHandle(fd, s, &h));
    EXPECT_NE(0, drmSyncobjFDToHandle(fd, b, &h));
    EXPECT_NE(0, drmSyncobjImportSyncFile(fd, obj(), b));
    EXPECT_EQ(-1, ioctl(s, kInfo, &dummy));
    EXPECT_EQ(ENOTTY, errno);
    close(b);
    close(s);
}

TEST_F(Sync, DmaBufSyncFiles) {
    int b = -1;
    ASSERT_EQ(0, drmPrimeHandleToFD(fd, buf(), DRM_RDWR, &b));
    SyncFd s = {3, -1};
    EXPECT_EQ(0, ioctl(b, kExport, &s));
    EXPECT_EQ(0, drmSyncobjImportSyncFile(fd, obj(), s.fd));
    EXPECT_EQ(0, ioctl(b, kImport, &s));
    close(s.fd);
    s.fd = fd;
    EXPECT_EQ(-1, ioctl(b, kImport, &s));
    s.flags = 0;
    EXPECT_EQ(-1, ioctl(b, kExport, &s));
    uint64_t how = 3;
    EXPECT_EQ(0, ioctl(b, kSync, &how));
    how = 8;
    EXPECT_EQ(-1, ioctl(b, kSync, &how));
    close(b);
}

TEST_F(Sync, BadArguments) {
    uint32_t h = obj();
    drm_syncobj_create c = {};
    c.flags = 2;
    EXPECT_EQ(EINVAL, io(fd, DRM_IOCTL_SYNCOBJ_CREATE, &c));
    EXPECT_EQ(EINVAL, wait({h}, 0, 1 << 10));
    EXPECT_EQ(EINVAL, wait({h}, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE));
    drm_syncobj_array a = {};
    EXPECT_EQ(EINVAL, io(fd, DRM_IOCTL_SYNCOBJ_RESET, &a));
    a.count_handles = ~0u;
    EXPECT_EQ(EINVAL, io(fd, DRM_IOCTL_SYNCOBJ_SIGNAL, &a));
    a.count_handles = 1;
    EXPECT_EQ(EFAULT, io(fd, DRM_IOCTL_SYNCOBJ_SIGNAL, &a));
    drm_syncobj_wait w = {};
    EXPECT_EQ(0, io(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w));  // for none
}

}  // namespace
