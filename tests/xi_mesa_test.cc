// The installed Mesa's Vulkan driver for Intel GPUs, on xdrm_intel, on the
// simulated GPU: does it start, and does what it sends run? The simulation
// draws nothing, but it does follow the commands.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <gtest/gtest.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

#include <cerrno>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "../os/user/xdrm_test.h"
#include "xi_gpu_sim.h"
#include "xi_sim.h"

extern "C" int xdrm_test_is_ours(int fd);

namespace {
constexpr char kNode[] = "/dev/dri/renderD128", kCard[] = "/dev/dri/card0";
std::mutex g_maps_lock;
std::set<void*> g_maps;
}  // namespace

// What Mesa calls, and gets our device from.
extern "C" {

__attribute__((visibility("default"))) int open(const char* path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    const int mode = va_arg(ap, int);
    va_end(ap);
    if (strcmp(path, kNode) == 0) return xdrm_test_open_render();
    static auto real = reinterpret_cast<int (*)(const char*, int, ...)>(dlsym(RTLD_NEXT, "open"));
    return real(path, flags, mode);
}

__attribute__((visibility("default"))) void* mmap(void* at, size_t len, int prot, int flags, int fd,
                                                  off_t off) {
    if (xdrm_test_is_ours(fd)) {
        void* p = xdrm_test_mmap(fd, off, len);
        if (p == nullptr || (flags & MAP_FIXED)) return errno = EINVAL, MAP_FAILED;
        std::lock_guard<std::mutex> l(g_maps_lock);
        g_maps.insert(p);
        return p;
    }
    static auto real = reinterpret_cast<void* (*)(void*, size_t, int, int, int, off_t)>(
        dlsym(RTLD_NEXT, "mmap"));
    return real(at, len, prot, flags, fd, off);
}

__attribute__((visibility("default"))) int munmap(void* at, size_t len) {
    {
        std::lock_guard<std::mutex> l(g_maps_lock);
        if (g_maps.count(at)) return 0;
    }
    static auto real = reinterpret_cast<int (*)(void*, size_t)>(dlsym(RTLD_NEXT, "munmap"));
    return real(at, len);
}

__attribute__((visibility("default"))) int drmGetDevices2(uint32_t, drmDevicePtr devices[], int n) {
    if (devices == nullptr || n < 1) return 1;
    struct All {
        drmDevice d;
        char* nodes[DRM_NODE_MAX];
        drmPciBusInfo bus;
        drmPciDeviceInfo info;
    };
    auto* a = static_cast<All*>(calloc(1, sizeof(All)));
    a->d.nodes = a->nodes;
    a->nodes[DRM_NODE_PRIMARY] = const_cast<char*>(kCard);
    a->nodes[DRM_NODE_RENDER] = const_cast<char*>(kNode);
    a->d.available_nodes = 1 << DRM_NODE_PRIMARY | 1 << DRM_NODE_RENDER;
    a->d.bustype = DRM_BUS_PCI;
    a->bus.dev = 2;
    a->d.businfo.pci = &a->bus;
    a->info.vendor_id = 0x8086;
    a->info.device_id = 0x5917;
    a->info.revision_id = 7;
    a->d.deviceinfo.pci = &a->info;
    devices[0] = &a->d;
    return 1;
}

__attribute__((visibility("default"))) int drmGetDevice2(int, uint32_t f, drmDevicePtr* d) {
    return drmGetDevices2(f, d, 1) == 1 ? 0 : -ENODEV;
}

__attribute__((visibility("default"))) void drmFreeDevice(drmDevicePtr* d) {
    free(*d);
    *d = nullptr;
}

__attribute__((visibility("default"))) void drmFreeDevices(drmDevicePtr devices[], int n) {
    for (int i = 0; i < n; i++) free(devices[i]);
}

}  // extern "C"

namespace {

class Mesa : public ::testing::Test {
protected:
    PFN_vkGetInstanceProcAddr get = nullptr;
    VkInstance inst = nullptr;
    VkPhysicalDevice phys = nullptr;
    VkDevice dev = nullptr;
    VkQueue queue = nullptr;

    template <typename F> F fn(const char* name) {
        auto p = get(inst, name);
        EXPECT_NE(nullptr, p) << name;
        return reinterpret_cast<F>(p);
    }
#define VK(name) fn<PFN_##name>(#name)

    void SetUp() override {
        setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
        void* lib = dlopen("/usr/local/lib/libvulkan_intel.so", RTLD_NOW | RTLD_LOCAL);
        if (lib == nullptr) GTEST_SKIP() << "no Mesa: " << dlerror();
        get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vk_icdGetInstanceProcAddr"));
        ASSERT_NE(nullptr, get);
        sim_reset();
        gpu_reset(GPU_OK);
        const char* why = nullptr;
        ASSERT_EQ(0, sim_create(&why)) << why;
        ASSERT_EQ(0, gpu_attach());

        VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo ci = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ci.pApplicationInfo = &app;
        ASSERT_EQ(VK_SUCCESS, VK(vkCreateInstance)(&ci, nullptr, &inst));
        uint32_t n = 1;
        ASSERT_EQ(VK_SUCCESS, VK(vkEnumeratePhysicalDevices)(inst, &n, &phys));
        ASSERT_EQ(1u, n) << "Mesa does not take the device";

        const float one = 1;
        VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qi.queueCount = 1;
        qi.pQueuePriorities = &one;
        VkPhysicalDeviceVulkan12Features f12 = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        f12.timelineSemaphore = VK_TRUE;
        const char* ext[] = {"VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf",
                             "VK_KHR_external_semaphore_fd", "VK_EXT_image_drm_format_modifier"};
        VkDeviceCreateInfo di = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f12};
        di.queueCreateInfoCount = 1;
        di.pQueueCreateInfos = &qi;
        di.enabledExtensionCount = 4;
        di.ppEnabledExtensionNames = ext;
        ASSERT_EQ(VK_SUCCESS, VK(vkCreateDevice)(phys, &di, nullptr, &dev));
        VK(vkGetDeviceQueue)(dev, 0, 0, &queue);
    }
    void TearDown() override {
        if (dev != nullptr) VK(vkDestroyDevice)(dev, nullptr);
        if (inst != nullptr) VK(vkDestroyInstance)(inst, nullptr);
        if (xdrm_test_device() != nullptr) xdrm_test_destroy_device();
        EXPECT_EQ(0u, gpu_bad()) << gpu_bad_why();
    }

    uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags want) {
        VkPhysicalDeviceMemoryProperties p;
        VK(vkGetPhysicalDeviceMemoryProperties)(phys, &p);
        for (uint32_t i = 0; i < p.memoryTypeCount; i++)
            if ((bits & 1u << i) && (p.memoryTypes[i].propertyFlags & want) == want) return i;
        ADD_FAILURE() << "no such memory";
        return 0;
    }
    VkCommandBuffer begin(VkCommandPool* pool) {
        VkCommandPoolCreateInfo ci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        EXPECT_EQ(VK_SUCCESS, VK(vkCreateCommandPool)(dev, &ci, nullptr, pool));
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = *pool;
        ai.commandBufferCount = 1;
        VkCommandBuffer cb = nullptr;
        EXPECT_EQ(VK_SUCCESS, VK(vkAllocateCommandBuffers)(dev, &ai, &cb));
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        EXPECT_EQ(VK_SUCCESS, VK(vkBeginCommandBuffer)(cb, &bi));
        return cb;
    }
};

TEST_F(Mesa, TakesTheDevice) {
    VkPhysicalDeviceProperties p;
    VK(vkGetPhysicalDeviceProperties)(phys, &p);
    EXPECT_EQ(0x8086u, p.vendorID);
    EXPECT_EQ(0x5917u, p.deviceID);
    EXPECT_NE(std::string::npos, std::string(p.deviceName).find("620")) << p.deviceName;
    EXPECT_EQ(VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, p.deviceType);
    std::printf("Mesa says: %s\n", p.deviceName);
}

TEST_F(Mesa, RunsCommands) {
    VkCommandPool pool;
    VkCommandBuffer cb = begin(&pool);
    VkEventCreateInfo ei = {VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
    VkEvent ev;
    ASSERT_EQ(VK_SUCCESS, VK(vkCreateEvent)(dev, &ei, nullptr, &ev));
    EXPECT_EQ(VK_EVENT_RESET, VK(vkGetEventStatus)(dev, ev));
    VK(vkCmdSetEvent)(cb, ev, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    ASSERT_EQ(VK_SUCCESS, VK(vkEndCommandBuffer)(cb));

    VkSemaphoreTypeCreateInfo ti = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    ti.initialValue = 3;
    VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &ti};
    VkSemaphore sem;
    ASSERT_EQ(VK_SUCCESS, VK(vkCreateSemaphore)(dev, &si, nullptr, &sem));
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    ASSERT_EQ(VK_SUCCESS, VK(vkCreateFence)(dev, &fi, nullptr, &fence));

    const uint64_t from = 3, to = 8;
    VkTimelineSemaphoreSubmitInfo tl = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    tl.waitSemaphoreValueCount = tl.signalSemaphoreValueCount = 1;
    tl.pWaitSemaphoreValues = &from;
    tl.pSignalSemaphoreValues = &to;
    const VkPipelineStageFlags at = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo sub = {VK_STRUCTURE_TYPE_SUBMIT_INFO, &tl};
    sub.waitSemaphoreCount = sub.signalSemaphoreCount = sub.commandBufferCount = 1;
    sub.pWaitSemaphores = sub.pSignalSemaphores = &sem;
    sub.pWaitDstStageMask = &at;
    sub.pCommandBuffers = &cb;
    const unsigned ran = gpu_batches();
    ASSERT_EQ(VK_SUCCESS, VK(vkQueueSubmit)(queue, 1, &sub, fence));
    EXPECT_EQ(VK_SUCCESS, VK(vkWaitForFences)(dev, 1, &fence, VK_TRUE, 1000000000));
    EXPECT_EQ(VK_SUCCESS, VK(vkQueueWaitIdle)(queue));
    EXPECT_GT(gpu_batches(), ran);
    EXPECT_EQ(VK_EVENT_SET, VK(vkGetEventStatus)(dev, ev));
    uint64_t v = 0;
    EXPECT_EQ(VK_SUCCESS, VK(vkGetSemaphoreCounterValue)(dev, sem, &v));
    EXPECT_EQ(8u, v);
    VK(vkDestroyFence)(dev, fence, nullptr);
    VK(vkDestroySemaphore)(dev, sem, nullptr);
    VK(vkDestroyEvent)(dev, ev, nullptr);
    VK(vkDestroyCommandPool)(dev, pool, nullptr);
}

// What the compositor does: a linear image of Mesa's, put on the screen.
TEST_F(Mesa, PicturesReachTheScreen) {
    VkExternalMemoryImageCreateInfo ei = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    ei.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &ei};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_B8G8R8A8_UNORM;
    ii.extent = {SIM_W, SIM_H, 1};
    ii.mipLevels = ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_LINEAR;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    VkImage img;
    ASSERT_EQ(VK_SUCCESS, VK(vkCreateImage)(dev, &ii, nullptr, &img));
    VkMemoryRequirements req;
    VK(vkGetImageMemoryRequirements)(dev, img, &req);
    VkExportMemoryAllocateInfo em = {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
    em.handleTypes = ei.handleTypes;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &em};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    VkDeviceMemory m;
    ASSERT_EQ(VK_SUCCESS, VK(vkAllocateMemory)(dev, &ai, nullptr, &m));
    ASSERT_EQ(VK_SUCCESS, VK(vkBindImageMemory)(dev, img, m, 0));
    const VkImageSubresource sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
    VkSubresourceLayout l;
    VK(vkGetImageSubresourceLayout)(dev, img, &sub, &l);
    EXPECT_EQ(0u, l.offset);
    EXPECT_EQ(0u, l.rowPitch % 64) << "the display cannot show it";
    void* p = nullptr;
    ASSERT_EQ(VK_SUCCESS, VK(vkMapMemory)(dev, m, 0, VK_WHOLE_SIZE, 0, &p));
    for (uint32_t y = 0; y < SIM_H; y++)
        for (uint32_t x = 0; x < SIM_W; x++)
            reinterpret_cast<uint32_t*>(static_cast<char*>(p) + y * l.rowPitch)[x] =
                0xff000000 | x << 10 | y;

    VkMemoryGetFdInfoKHR gi = {VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
    gi.memory = m;
    gi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    int fd = -1;
    ASSERT_EQ(VK_SUCCESS,
              reinterpret_cast<PFN_vkGetMemoryFdKHR>(
                  VK(vkGetDeviceProcAddr)(dev, "vkGetMemoryFdKHR"))(dev, &gi, &fd));
    // As the display's side of it, another file of the device's.
    const int card = xdrm_test_open();
    ASSERT_GE(card, 0);
    uint32_t h = 0, fb = 0;
    ASSERT_EQ(0, drmPrimeFDToHandle(card, fd, &h));
    const uint32_t hs[4] = {h}, pitches[4] = {uint32_t(l.rowPitch)}, offs[4] = {};
    ASSERT_EQ(0, drmModeAddFB2(card, SIM_W, SIM_H, DRM_FORMAT_XRGB8888, hs, pitches, offs, &fb, 0));
    EXPECT_EQ(0, drmCloseBufferHandle(card, h));
    drmModeRes* res = drmModeGetResources(card);
    ASSERT_NE(nullptr, res);
    drmModeConnector* c = drmModeGetConnector(card, res->connectors[0]);
    ASSERT_NE(nullptr, c);
    EXPECT_EQ(0, drmModeSetCrtc(card, res->crtcs[0], fb, 0, 0, res->connectors, 1, c->modes));
    drmModeFreeConnector(c);
    drmModeFreeResources(res);
    xdrm_test_advance(50'000'000);
    EXPECT_EQ(0u, sim_pixel(0, 0));
    EXPECT_EQ(300u << 10 | 200, sim_pixel(300, 200));
    EXPECT_EQ((SIM_W - 1u) << 10 | (SIM_H - 1u), sim_pixel(SIM_W - 1, SIM_H - 1));

    // It can go on drawing in it.
    VkCommandPool pool;
    VkCommandBuffer cb = begin(&pool);
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VK(vkCmdPipelineBarrier)(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b);
    const VkClearColorValue red = {{1, 0, 0, 1}};
    VK(vkCmdClearColorImage)(cb, img, VK_IMAGE_LAYOUT_GENERAL, &red, 1, &b.subresourceRange);
    ASSERT_EQ(VK_SUCCESS, VK(vkEndCommandBuffer)(cb));
    VkSubmitInfo s = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    s.commandBufferCount = 1;
    s.pCommandBuffers = &cb;
    EXPECT_EQ(VK_SUCCESS, VK(vkQueueSubmit)(queue, 1, &s, VK_NULL_HANDLE));
    EXPECT_EQ(VK_SUCCESS, VK(vkQueueWaitIdle)(queue));
    VK(vkDestroyCommandPool)(dev, pool, nullptr);

    close(fd);
    xdrm_test_close(card);
    VK(vkDestroyImage)(dev, img, nullptr);
    VK(vkFreeMemory)(dev, m, nullptr);
}

// What the compositor does to draw straight into what the screen shows:
// a tiled layout that the plane offers (IN_FORMATS) and Mesa can draw in.
TEST_F(Mesa, TiledPicturesReachTheScreen) {
    const int card = xdrm_test_open();
    ASSERT_GE(card, 0);
    drmSetClientCap(card, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
    std::set<uint64_t> offered;
    drmModePlaneRes* pr = drmModeGetPlaneResources(card);
    ASSERT_NE(nullptr, pr);
    for (uint32_t i = 0; i < pr->count_planes; i++) {
        drmModeObjectProperties* ps =
            drmModeObjectGetProperties(card, pr->planes[i], DRM_MODE_OBJECT_PLANE);
        for (uint32_t j = 0; j < ps->count_props; j++) {
            drmModePropertyRes* prop = drmModeGetProperty(card, ps->props[j]);
            if (std::string(prop->name) == "IN_FORMATS") {
                drmModePropertyBlobRes* b = drmModeGetPropertyBlob(card, uint32_t(ps->prop_values[j]));
                drmModeFormatModifierIterator it{};
                while (drmModeFormatModifierBlobIterNext(b, &it))
                    if (it.fmt == DRM_FORMAT_XRGB8888) offered.insert(it.mod);
                drmModeFreePropertyBlob(b);
            }
            drmModeFreeProperty(prop);
        }
        drmModeFreeObjectProperties(ps);
    }
    drmModeFreePlaneResources(pr);

    // What Mesa can draw in, of B8G8R8A8.
    VkDrmFormatModifierPropertiesListEXT ml = {
        VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
    VkFormatProperties2 fp = {VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &ml};
    VK(vkGetPhysicalDeviceFormatProperties2)(phys, VK_FORMAT_B8G8R8A8_UNORM, &fp);
    std::vector<VkDrmFormatModifierPropertiesEXT> mp(ml.drmFormatModifierCount);
    ml.pDrmFormatModifierProperties = mp.data();
    VK(vkGetPhysicalDeviceFormatProperties2)(phys, VK_FORMAT_B8G8R8A8_UNORM, &fp);
    std::set<uint64_t> drawable;
    for (const auto& m : mp)
        if (m.drmFormatModifierPlaneCount == 1 &&
            (m.drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
            drawable.insert(m.drmFormatModifier);

    drmModeRes* res = drmModeGetResources(card);
    ASSERT_NE(nullptr, res);
    drmModeConnector* c = drmModeGetConnector(card, res->connectors[0]);
    ASSERT_NE(nullptr, c);
    const uint64_t mods[] = {I915_FORMAT_MOD_X_TILED, I915_FORMAT_MOD_Y_TILED};
    for (uint64_t mod : mods) {
        SCOPED_TRACE(mod == I915_FORMAT_MOD_X_TILED ? "X" : "Y");
        EXPECT_TRUE(offered.count(mod));
        ASSERT_TRUE(drawable.count(mod)) << "Mesa does not draw in it";

        VkImageDrmFormatModifierListCreateInfoEXT li = {
            VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT};
        li.drmFormatModifierCount = 1;
        li.pDrmFormatModifiers = &mod;
        VkExternalMemoryImageCreateInfo ei = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &li};
        ei.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, &ei};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = VK_FORMAT_B8G8R8A8_UNORM;
        ii.extent = {SIM_W, SIM_H, 1};
        ii.mipLevels = ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
        ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VkImage img;
        ASSERT_EQ(VK_SUCCESS, VK(vkCreateImage)(dev, &ii, nullptr, &img));
        VkImageDrmFormatModifierPropertiesEXT ip = {
            VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT};
        ASSERT_EQ(VK_SUCCESS, fn<PFN_vkGetImageDrmFormatModifierPropertiesEXT>(
                                  "vkGetImageDrmFormatModifierPropertiesEXT")(dev, img, &ip));
        EXPECT_EQ(mod, ip.drmFormatModifier);
        const VkImageSubresource sub = {VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0};
        VkSubresourceLayout l;
        VK(vkGetImageSubresourceLayout)(dev, img, &sub, &l);
        VkMemoryRequirements req;
        VK(vkGetImageMemoryRequirements)(dev, img, &req);
        VkMemoryDedicatedAllocateInfo ded = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        ded.image = img;
        VkExportMemoryAllocateInfo em = {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, &ded};
        em.handleTypes = ei.handleTypes;
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &em};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        VkDeviceMemory m;
        ASSERT_EQ(VK_SUCCESS, VK(vkAllocateMemory)(dev, &ai, nullptr, &m));
        ASSERT_EQ(VK_SUCCESS, VK(vkBindImageMemory)(dev, img, m, 0));

        // Tiles as the GPU lays them out (as xi_drv_test writes them).
        void* p = nullptr;
        ASSERT_EQ(VK_SUCCESS, VK(vkMapMemory)(dev, m, 0, VK_WHOLE_SIZE, 0, &p));
        const uint32_t pitch = uint32_t(l.rowPitch);
        for (uint32_t y = 0; y < SIM_H; y++)
            for (uint32_t x = 0; x < SIM_W; x++) {
                const uint32_t bx = x * 4;
                uint32_t at;
                if (mod == I915_FORMAT_MOD_X_TILED)
                    at = ((y / 8) * (pitch / 512) + bx / 512) * 4096 + (y % 8) * 512 + bx % 512;
                else
                    at = ((y / 32) * (pitch / 128) + bx / 128) * 4096 + (bx % 128) / 16 * 512 +
                         (y % 32) * 16 + bx % 16;
                *reinterpret_cast<uint32_t*>(static_cast<char*>(p) + l.offset + at) = x << 10 | y;
            }
        VK(vkUnmapMemory)(dev, m);

        VkMemoryGetFdInfoKHR gi = {VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
        gi.memory = m;
        gi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        int fd = -1;
        ASSERT_EQ(VK_SUCCESS,
                  reinterpret_cast<PFN_vkGetMemoryFdKHR>(
                      VK(vkGetDeviceProcAddr)(dev, "vkGetMemoryFdKHR"))(dev, &gi, &fd));
        uint32_t h = 0, fb = 0;
        ASSERT_EQ(0, drmPrimeFDToHandle(card, fd, &h));
        const uint32_t hs[4] = {h}, pitches[4] = {pitch}, offs[4] = {uint32_t(l.offset)};
        const uint64_t fbmods[4] = {mod};
        ASSERT_EQ(0, drmModeAddFB2WithModifiers(card, SIM_W, SIM_H, DRM_FORMAT_XRGB8888, hs,
                                                pitches, offs, fbmods, &fb,
                                                DRM_MODE_FB_MODIFIERS))
            << "pitch " << pitch << " offset " << l.offset << " size " << req.size;
        EXPECT_EQ(0, drmCloseBufferHandle(card, h));
        EXPECT_EQ(0, drmModeSetCrtc(card, res->crtcs[0], fb, 0, 0, res->connectors, 1, c->modes));
        xdrm_test_advance(50'000'000);
        EXPECT_EQ(0u, sim_pixel(0, 0));
        EXPECT_EQ(300u << 10 | 200, sim_pixel(300, 200));
        EXPECT_EQ((SIM_W - 1u) << 10 | (SIM_H - 1u), sim_pixel(SIM_W - 1, SIM_H - 1));
        EXPECT_EQ(0, drmModeSetCrtc(card, res->crtcs[0], 0, 0, 0, nullptr, 0, nullptr));
        drmModeRmFB(card, fb);
        close(fd);
        VK(vkDestroyImage)(dev, img, nullptr);
        VK(vkFreeMemory)(dev, m, nullptr);
    }
    drmModeFreeConnector(c);
    drmModeFreeResources(res);
    xdrm_test_close(card);
}

TEST_F(Mesa, PassesMemoryOn) {
    VkExternalMemoryBufferCreateInfo eb = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    eb.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &eb};
    bi.size = 65536;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer b;
    ASSERT_EQ(VK_SUCCESS, VK(vkCreateBuffer)(dev, &bi, nullptr, &b));
    VkMemoryRequirements req;
    VK(vkGetBufferMemoryRequirements)(dev, b, &req);
    VkExportMemoryAllocateInfo em = {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
    em.handleTypes = eb.handleTypes;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &em};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    VkDeviceMemory m, n;
    ASSERT_EQ(VK_SUCCESS, VK(vkAllocateMemory)(dev, &ai, nullptr, &m));
    void *p = nullptr, *q = nullptr;
    ASSERT_EQ(VK_SUCCESS, VK(vkMapMemory)(dev, m, 0, VK_WHOLE_SIZE, 0, &p));
    strcpy(static_cast<char*>(p), "hello");

    VkMemoryGetFdInfoKHR gi = {VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
    gi.memory = m;
    gi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    int fd = -1;
    ASSERT_EQ(VK_SUCCESS,
              reinterpret_cast<PFN_vkGetMemoryFdKHR>(
                  VK(vkGetDeviceProcAddr)(dev, "vkGetMemoryFdKHR"))(dev, &gi, &fd));
    VkImportMemoryFdInfoKHR im = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
    im.handleType = gi.handleType;
    im.fd = fd;
    ai.pNext = &im;
    ASSERT_EQ(VK_SUCCESS, VK(vkAllocateMemory)(dev, &ai, nullptr, &n));
    ASSERT_EQ(VK_SUCCESS, VK(vkMapMemory)(dev, n, 0, VK_WHOLE_SIZE, 0, &q));
    EXPECT_STREQ("hello", static_cast<char*>(q));
    VK(vkFreeMemory)(dev, n, nullptr);
    VK(vkFreeMemory)(dev, m, nullptr);
    VK(vkDestroyBuffer)(dev, b, nullptr);
}

}  // namespace
