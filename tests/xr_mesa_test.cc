// The installed Mesa's OpenGL driver for this card (r600), unchanged, on
// xdrm_radeon and the card made up in xr_card_sim.h: does it start, and does
// the kernel let through and run what it sends? The made-up card draws only
// the simplest things, so pictures are not looked at here.
// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 The FreeBSD-X Project
#include <sys/stat.h>
#include <sys/types.h>
#include <gtest/gtest.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl31.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>

#include <cerrno>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "../os/user/xdrm_test.h"
#include "xr_card_sim.h"
#include "xr_gem_sim.h"
#include "xr_mem.h"
#include "xr_sim.h"

extern "C" int xdrm_test_is_ours(int fd);
// hwtest/radeon-gl.c, the program that is run on the machine.
extern "C" int radeon_gl_main(int argc, char** argv);
extern "C" int radeon_desk_main(int argc, char** argv);
extern "C" int radeon_vk_main(int argc, char** argv);

extern "C" void xr_gem_let_compute(bool on);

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
    if (strcmp(path, kCard) == 0) return errno = ENOENT, -1;   // (never the machine's own)
    static auto real = reinterpret_cast<int (*)(const char*, int, ...)>(dlsym(RTLD_NEXT, "open"));
    return real(path, flags, mode);
}

// (A Vulkan driver asks what the two files are: device files, wherever this runs.)
__attribute__((visibility("default"))) int stat(const char* path, struct stat* st) {
    const bool node = strcmp(path, kNode) == 0;
    if (node || strcmp(path, kCard) == 0) {
        memset(st, 0, sizeof(*st));
        st->st_mode = S_IFCHR | 0660;
        st->st_rdev = makedev(226, node ? 128 : 0);
        return 0;
    }
    static auto real = reinterpret_cast<int (*)(const char*, struct stat*)>(dlsym(RTLD_NEXT, "stat"));
    return real(path, st);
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
    a->bus.bus = 1;
    a->d.businfo.pci = &a->bus;
    a->info.vendor_id = 0x1002;
    a->info.device_id = 0x6740;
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

using namespace xr_card_sim;

constexpr uint64_t kMB = 1 << 20;

// The made-up card, with xdrm_radeon on it.
class RadeonCard : public ::testing::Test {
public:
    Card card;
    xr_gt gt{};
    std::vector<uint8_t> pfp = std::vector<uint8_t>(XR_CP_PFP_BYTES), me = std::vector<uint8_t>(XR_CP_ME_BYTES);
    std::vector<void*> cpu;
    std::vector<uint64_t> real, low;

    void SetUp() override {
        if (access("/usr/local/lib/dri/r600_dri.so", R_OK) != 0) GTEST_SKIP() << "no Mesa with r600 here";
        setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
        setenv("RADEON_THREAD", "false", 1);   // jobs go to the kernel where they are made
        for (unsigned k = 0; k < XR_GT_PAGES; ++k) {
            cpu.push_back(std::aligned_alloc(4096, 4096));
            real.push_back(reinterpret_cast<uint64_t>(cpu.back())); low.push_back(0x1000ull * (k + 1));
            card.sys[low[k]] = {};
        }
        card.pointers = card.tile_blocks = card.programs = true;
        card.lowToReal = [this](uint64_t page) { for (size_t i = 0; i < low.size(); ++i) if (low[i] == page) return real[i]; return page; };
        gt.hw.arg = &card; gt.hw.rd = rd; gt.hw.wr = wr; gt.hw.delay_us = delay; gt.hw.now_ns = now; gt.hw.log = say;
        gt.hw.vram = card.mem.data(); gt.hw.vram_size = kVram; gt.hw.scratch = kScratch; gt.hw.scratch_size = XR_GT_VRAM;
        gt.fw = {pfp.data(), me.data(), pfp.size(), me.size()};
        gt.pages = {XR_GT_PAGES, cpu.data(), low.data()};
        ASSERT_EQ(xr_gt_start(&gt), 0);
        xr_gem_let_compute(true);   // (off unless asked for: Mesa's compute is among what is tried here)
        xdrm_test_set_privileged(false);
        xsim_reset(0);
        const char* why = nullptr;
        ASSERT_EQ(xsim_create(&why), 0) << (why ? why : "");
        ASSERT_EQ(gsim_attach(&gt, kScratch + XR_GT_VRAM, kScratch + XR_GT_VRAM + 8 * kMB), 0);

    }
    void TearDown() override {
        if (xdrm_test_device() == nullptr) return;
        EXPECT_EQ(gsim_refused(), 0u) << "the kernel refused commands of Mesa's";
        std::printf("  the copy engine: %u jobs, %u copies between buffers, %zu between tiles and rows\n", card.copy_jobs, card.copy_copies, card.tiled.size());
        for (uint32_t h : card.strangers) std::printf("  the made-up card doesn't know 0x%08x (op 0x%02x)\n", h, (h >> 8) & 0xff);
        EXPECT_EQ(card.unknown, 0u) << "commands the made-up card doesn't know";
        EXPECT_EQ(card.copy_unknown, 0u) << "copies its copy engine doesn't know";
        EXPECT_EQ(card.tiled_outside, 0u) << "copies outside the picture in tiles they describe";
        EXPECT_EQ(card.tiled_jumbled, 0u) << "copies with tiles not laid out as the 3D engine's";
        xdrm_test_destroy_device();
        EXPECT_EQ(card.faults, 0u); EXPECT_EQ(card.wild, 0u); EXPECT_EQ(card.stale_table, 0u);
        for (void* p : cpu) std::free(p);
    }
};

// And Mesa started on it, for OpenGL ES 3.
class RadeonMesa : public RadeonCard {
public:
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;

    void SetUp() override {
        RadeonCard::SetUp();
        if (HasFatalFailure() || IsSkipped()) return;
        dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
        ASSERT_NE(dpy, EGL_NO_DISPLAY);
        EGLint major = 0, minor = 0;
        ASSERT_TRUE(eglInitialize(dpy, &major, &minor)) << std::hex << eglGetError();
        ASSERT_TRUE(eglBindAPI(EGL_OPENGL_ES_API));
        const EGLint want[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE};
        EGLConfig cfg;
        EGLint n = 0;
        ASSERT_TRUE(eglChooseConfig(dpy, want, &cfg, 1, &n));
        ASSERT_EQ(n, 1);
        const EGLint attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
        ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, attrs);
        ASSERT_NE(ctx, EGL_NO_CONTEXT) << std::hex << eglGetError();
        ASSERT_TRUE(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));
    }
    void TearDown() override {
        if (ctx != EGL_NO_CONTEXT) {
            glFinish();
            EXPECT_EQ(glGetError(), GLenum(GL_NO_ERROR));
        }
        if (dpy != EGL_NO_DISPLAY) {
            eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            if (ctx != EGL_NO_CONTEXT) eglDestroyContext(dpy, ctx);
            eglTerminate(dpy);
        }
        RadeonCard::TearDown();
    }
};

TEST_F(RadeonMesa, TakesTheCard) {
    const std::string renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    std::printf("Mesa says: %s, %s\n", renderer.c_str(), reinterpret_cast<const char*>(glGetString(GL_VERSION)));
    EXPECT_NE(renderer.find("TURKS"), std::string::npos) << renderer;
}


GLuint program(const char* vs, const char* fs) {
    const GLuint p = glCreateProgram();
    for (auto [kind, src] : {std::pair<GLenum, const char*>{GL_VERTEX_SHADER, vs}, {GL_FRAGMENT_SHADER, fs}}) {
        const GLuint s = glCreateShader(kind);
        glShaderSource(s, 1, &src, nullptr);
        glCompileShader(s);
        GLint ok = 0;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        EXPECT_TRUE(ok);
        glAttachShader(p, s);
        glDeleteShader(s);
    }
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    EXPECT_TRUE(ok);
    return p;
}

// A picture to draw in, a clear and a triangle, and the picture read back: the
// kernel lets all of it through, and the engine runs it.
TEST_F(RadeonMesa, DrawsATriangle) {
    GLuint tex = 0, fbo = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 256, 256);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GLenum(GL_FRAMEBUFFER_COMPLETE));
    glViewport(0, 0, 256, 256);
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    const GLuint p = program("#version 300 es\nin vec2 at;\nvoid main() { gl_Position = vec4(at, 0.0, 1.0); }\n",
                             "#version 300 es\nprecision mediump float;\nout vec4 c;\nvoid main() { c = vec4(1.0, 0.0, 0.0, 1.0); }\n");
    glUseProgram(p);
    const float corners[] = {-0.5f, -0.5f, 0.5f, -0.5f, 0.0f, 0.5f};
    GLuint vbo = 0, vao = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(corners), corners, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
    const unsigned ran = card.indirect;
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();
    EXPECT_GT(card.indirect, ran) << "its commands reached the engine";
    uint32_t px[4] = {};
    glReadPixels(128, 128, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, px);
    EXPECT_EQ(glGetError(), GLenum(GL_NO_ERROR));
}


const char kVs[] = "#version 310 es\nin vec2 at;\nout vec2 uv;\nvoid main() { uv = at * 0.5 + 0.5; gl_Position = vec4(at, 0.0, 1.0); }\n";
const char kRed[] = "#version 310 es\nprecision mediump float;\nin vec2 uv;\nout vec4 c;\nvoid main() { c = vec4(1.0, uv, 1.0); }\n";

// A picture of w by h to draw in; the triangle's corners in a buffer.
struct Scene {
    GLuint tex = 0, fbo = 0, vbo = 0, vao = 0;
    Scene(int w, int h, GLenum format = GL_RGBA8) {
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexStorage2D(GL_TEXTURE_2D, 1, format, w, h);
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        glViewport(0, 0, w, h);
        static const float corners[] = {-1, -1, 1, -1, -1, 1, 1, 1};
        glGenVertexArrays(1, &vao);
        glBindVertexArray(vao);
        glGenBuffers(1, &vbo);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(corners), corners, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
    }
};

TEST_F(RadeonMesa, TexturesWithSmallerCopies) {
    Scene sc(512, 512);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GLenum(GL_FRAMEBUFFER_COMPLETE));
    std::vector<uint32_t> px(256 * 256, 0xff3366ccu);
    GLuint t = 0;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 256, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 16, 16, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    const GLuint p = program(kVs, "#version 310 es\nprecision mediump float;\nuniform sampler2D s;\nin vec2 uv;\nout vec4 c;\nvoid main() { c = texture(s, uv * 3.0); }\n");
    glUseProgram(p);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    // Others: a cube, layers, a block of them; and a copy of what was drawn.
    GLuint more[3];
    glGenTextures(3, more);
    glBindTexture(GL_TEXTURE_CUBE_MAP, more[0]);
    for (int f = 0; f < 6; ++f) glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + f, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    glGenerateMipmap(GL_TEXTURE_CUBE_MAP);
    glBindTexture(GL_TEXTURE_2D_ARRAY, more[1]);
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA, 64, 64, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    glBindTexture(GL_TEXTURE_3D, more[2]);
    glTexImage3D(GL_TEXTURE_3D, 0, GL_RGBA, 32, 32, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    glGenerateMipmap(GL_TEXTURE_3D);
    glBindTexture(GL_TEXTURE_2D, t);
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 100, 100, 128, 128);
    const GLuint q = program(kVs, "#version 310 es\nprecision mediump float;\nuniform samplerCube a;\nuniform mediump sampler2DArray b;\nuniform mediump sampler3D d;\nin vec2 uv;\nout vec4 c;\n"
                                  "void main() { c = texture(a, vec3(uv, 1.0)) + texture(b, vec3(uv, 2.0)) + texture(d, vec3(uv, 0.5)); }\n");
    glUseProgram(q);
    glUniform1i(glGetUniformLocation(q, "a"), 1); glUniform1i(glGetUniformLocation(q, "b"), 2); glUniform1i(glGetUniformLocation(q, "d"), 3);
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_CUBE_MAP, more[0]);
    glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D_ARRAY, more[1]);
    glActiveTexture(GL_TEXTURE3); glBindTexture(GL_TEXTURE_3D, more[2]);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    std::vector<uint32_t> out(512 * 512);
    glReadPixels(0, 0, 512, 512, GL_RGBA, GL_UNSIGNED_BYTE, out.data());
}

TEST_F(RadeonMesa, DepthStencilBlendingAndManySamples) {
    Scene sc(640, 480);
    GLuint ds = 0;
    glGenRenderbuffers(1, &ds);
    glBindRenderbuffer(GL_RENDERBUFFER, ds);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, 640, 480);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, ds);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GLenum(GL_FRAMEBUFFER_COMPLETE));
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST); glEnable(GL_STENCIL_TEST); glEnable(GL_BLEND); glEnable(GL_SCISSOR_TEST);
    glStencilFunc(GL_ALWAYS, 1, 0xff); glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glScissor(10, 10, 300, 200);
    const GLuint p = program(kVs, kRed);
    glUseProgram(p);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    const uint16_t idx[] = {0, 1, 2, 2, 1, 3};
    GLuint ibo = 0;
    glGenBuffers(1, &ibo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
    glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, nullptr);
    glDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, nullptr, 5);
    const uint32_t wide[] = {0, 1, 2};
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(wide), wide, GL_STREAM_DRAW);
    glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_INT, nullptr);
    glDisable(GL_SCISSOR_TEST);
    // Four samples a pixel, and made one.
    GLuint ms[2], fbo = 0;
    glGenRenderbuffers(2, ms);
    glBindRenderbuffer(GL_RENDERBUFFER, ms[0]);
    glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_RGBA8, 640, 480);
    glBindRenderbuffer(GL_RENDERBUFFER, ms[1]);
    glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, GL_DEPTH_COMPONENT24, 640, 480);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, ms[0]);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, ms[1]);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GLenum(GL_FRAMEBUFFER_COMPLETE));
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glDrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_INT, nullptr);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, sc.fbo);
    glBlitFramebuffer(0, 0, 640, 480, 0, 0, 640, 480, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, sc.fbo);
    uint32_t px[16];
    glReadPixels(100, 100, 4, 4, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

TEST_F(RadeonMesa, QueriesUniformBlocksAndWhatComesBack) {
    Scene sc(256, 256, GL_RGBA16F);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GLenum(GL_FRAMEBUFFER_COMPLETE));
    const GLuint p = program("#version 310 es\nin vec2 at;\nout vec2 uv;\nout vec4 fed;\nlayout(std140) uniform U { vec4 k; };\n"
                             "void main() { uv = at; fed = k + vec4(at, 0.0, 1.0); gl_Position = fed; }\n", kRed);
    const char* names[] = {"fed"};
    glTransformFeedbackVaryings(p, 1, names, GL_INTERLEAVED_ATTRIBS);
    glLinkProgram(p);
    glUseProgram(p);
    const float k[4] = {0.1f, 0.2f, 0, 0};
    GLuint ubo = 0, tfb = 0, q[2];
    glGenBuffers(1, &ubo);
    glBindBuffer(GL_UNIFORM_BUFFER, ubo);
    glBufferData(GL_UNIFORM_BUFFER, sizeof(k), k, GL_DYNAMIC_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, ubo);
    glGenBuffers(1, &tfb);
    glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, tfb);
    glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, 1024, nullptr, GL_DYNAMIC_READ);
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, tfb);
    glGenQueries(2, q);
    glBeginQuery(GL_ANY_SAMPLES_PASSED, q[0]);
    glBeginQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, q[1]);
    glBeginTransformFeedback(GL_TRIANGLES);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glEndTransformFeedback();
    glEndQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN);
    glEndQuery(GL_ANY_SAMPLES_PASSED);
    glFlush();
    GLuint ready = 0;
    glGetQueryObjectuiv(q[0], GL_QUERY_RESULT_AVAILABLE, &ready);
    // Through a buffer of pixels, and one mapped.
    GLuint pbo = 0;
    glGenBuffers(1, &pbo);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
    glBufferData(GL_PIXEL_PACK_BUFFER, 256 * 256 * 16, nullptr, GL_STREAM_READ);
    glReadPixels(0, 0, 256, 256, GL_RGBA, GL_FLOAT, nullptr);
    EXPECT_NE(glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, 4096, GL_MAP_READ_BIT), nullptr);
    glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    GLsync done = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    EXPECT_NE(glClientWaitSync(done, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000), GLenum(GL_WAIT_FAILED));
    glDeleteSync(done);
}

TEST_F(RadeonMesa, ComputesAndWritesPictures) {
    Scene sc(128, 128);
    const char* src = "#version 310 es\nlayout(local_size_x = 8, local_size_y = 8) in;\nlayout(rgba8, binding = 0) uniform writeonly highp image2D img;\n"
                      "layout(std430, binding = 1) buffer B { uint n[64]; };\n"
                      "void main() { imageStore(img, ivec2(gl_GlobalInvocationID.xy), vec4(1.0)); n[gl_LocalInvocationIndex] += 1u; }\n";
    const GLuint s = glCreateShader(GL_COMPUTE_SHADER), p = glCreateProgram();
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    ASSERT_TRUE(ok);
    glAttachShader(p, s);
    glLinkProgram(p);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    ASSERT_TRUE(ok);
    glUseProgram(p);
    GLuint ssbo = 0;
    glGenBuffers(1, &ssbo);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
    glBufferData(GL_SHADER_STORAGE_BUFFER, 256, nullptr, GL_DYNAMIC_COPY);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, ssbo);
    glBindImageTexture(0, sc.tex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
    glDispatchCompute(16, 16, 1);
    glMemoryBarrier(GL_ALL_BARRIER_BITS);
    uint32_t px[4];
    glReadPixels(0, 0, 2, 2, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

// The program that is run on the machine (hwtest/radeon-gl.c): nothing of what
// it has Mesa send is refused. (What it then sees in its pictures is not
// right here: this card draws no textures or depth.)
TEST_F(RadeonCard, WhatTheMachineTestDraws) {
    char name[] = "radeon-gl", any[] = "any";
    char* args[] = {name, any, nullptr};
    const unsigned ran = card.indirect;
    testing::internal::CaptureStdout();
    (void)radeon_gl_main(2, args);
    const std::string said = testing::internal::GetCapturedStdout();
    EXPECT_NE(said.find("TURKS"), std::string::npos) << said.substr(0, 200);
    EXPECT_NE(said.find("no error of OpenGL's: ok"), std::string::npos);
    EXPECT_GT(card.indirect, ran + 20);
}

// The one that draws with Vulkan (hwtest/radeon-vk.c), when there is a Vulkan driver for the
// card: Terakan, built from its fork of Mesa, its ICD file named by XR_TERAKAN_ICD.
TEST_F(RadeonCard, WhatTheMachineTestDrawsWithVulkan) {
    const char* icd = getenv("XR_TERAKAN_ICD");
    if (icd == nullptr || access(icd, R_OK) != 0) GTEST_SKIP() << "no Vulkan driver for the card here (XR_TERAKAN_ICD)";
    setenv("VK_ICD_FILENAMES", icd, 1); setenv("VK_DRIVER_FILES", icd, 1);
    char name[] = "radeon-vk";
    char* args[] = {name, nullptr};
    const unsigned ran = card.indirect;
    testing::internal::CaptureStdout();
    (void)radeon_vk_main(1, args);
    const std::string said = testing::internal::GetCapturedStdout();
    std::printf("%s", said.c_str());
    EXPECT_NE(said.find("Vulkan draws with"), std::string::npos);
    EXPECT_NE(said.find("frame 2 took"), std::string::npos) << "it got as far as drawing twice";
    EXPECT_GT(card.indirect, ran + 1);
}

// A card that hangs at every drawing: the driver resets it each time and Terakan goes on,
// with pictures that are not right, and the test program says so. (A program is refused
// only after three hangs, which this one is too short for: then Terakan reports the device
// lost, and the desktop starts again in software. Not tried here.)
TEST_F(RadeonCard, VulkanOnACardThatHangsGoesOnAndSaysNotPassed) {
    const char* icd = getenv("XR_TERAKAN_ICD");
    if (icd == nullptr || access(icd, R_OK) != 0) GTEST_SKIP() << "no Vulkan driver for the card here (XR_TERAKAN_ICD)";
    setenv("VK_ICD_FILENAMES", icd, 1); setenv("VK_DRIVER_FILES", icd, 1);
    card.hangs_on_draw = true;
    char name[] = "radeon-vk";
    char* args[] = {name, nullptr};
    testing::internal::CaptureStdout();
    const int rc = radeon_vk_main(1, args);
    const std::string said = testing::internal::GetCapturedStdout();
    std::printf("%s", said.c_str());
    card.hangs_on_draw = false;
    EXPECT_NE(rc, 0);
    EXPECT_EQ(said.find("Vulkan on the card: PASSED"), std::string::npos);
    EXPECT_GT(gt.resets, 0u);
}

// And the one that measures frames like the desktop's (hwtest/radeon-desk.c), a frame of each.
TEST_F(RadeonCard, WhatTheMachineTestMeasures) {
    char name[] = "radeon-desk", any[] = "any", frames[] = "1";
    char* args[] = {name, any, frames, nullptr};
    const unsigned ran = card.indirect;
    testing::internal::CaptureStdout();
    (void)radeon_desk_main(3, args);
    const std::string said = testing::internal::GetCapturedStdout();
    EXPECT_NE(said.find("TURKS"), std::string::npos) << said.substr(0, 200);
    EXPECT_NE(said.find("and that part read back"), std::string::npos) << said;
    EXPECT_EQ(said.find("an error of OpenGL's"), std::string::npos);
    EXPECT_GT(card.indirect, ran + 14);
}

}  // namespace
