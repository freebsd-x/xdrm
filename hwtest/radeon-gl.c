/*
 * Draws on a Radeon with the installed Mesa's OpenGL driver (r600), unchanged,
 * on xdrm_radeon (docs/radeon.md, step 12), and looks at what comes back
 * pixel by pixel: a triangle, a texture, depth, four samples a pixel, a
 * large picture; then how long drawing takes.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 *   cc -O2 $(pkg-config --cflags egl glesv2) -o radeon-gl radeon-gl.c \
 *       $(pkg-config --libs egl glesv2)
 *   radeon-gl [any]	(as radeon-gl.sh runs it; any: Mesa's software
 *			drawing will do too, to try this program itself)
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int failed;

static void
expect(const char *what, long got, long least, long most)
{
	const int ok = got >= least && got <= most;

	printf("%s: %s (%ld%s", what, ok ? "ok" : "NOT as it should be", got,
	    ok ? ")\n" : "");
	if (!ok) {
		printf(", should be %ld to %ld)\n", least, most);
		failed++;
	}
	fflush(stdout);
}

static double
now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return ((double)t.tv_sec + (double)t.tv_nsec / 1e9);
}

static GLuint
program(const char *vs, const char *fs)
{
	const GLuint p = glCreateProgram();
	const char *src[2] = { vs, fs };
	GLint ok = 0;
	char log[512];
	int i;

	for (i = 0; i < 2; i++) {
		const GLuint s = glCreateShader(i == 0 ? GL_VERTEX_SHADER :
		    GL_FRAGMENT_SHADER);

		glShaderSource(s, 1, &src[i], NULL);
		glCompileShader(s);
		glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
		if (!ok) {
			glGetShaderInfoLog(s, sizeof(log), NULL, log);
			printf("a shader does not compile: %s\n", log);
			failed++;
		}
		glAttachShader(p, s);
		glDeleteShader(s);
	}
	glBindAttribLocation(p, 0, "at");
	glLinkProgram(p);
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) {
		printf("a program does not link\n");
		failed++;
	}
	glUseProgram(p);
	return (p);
}

/* A picture of w by h to draw in, with depth if asked, of so many samples. */
static GLuint
target(int w, int h, int samples, int depth, GLuint *tex)
{
	GLuint fbo, rb[2];

	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	if (samples > 1) {
		glGenRenderbuffers(2, rb);
		glBindRenderbuffer(GL_RENDERBUFFER, rb[0]);
		glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples,
		    GL_RGBA8, w, h);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
		    GL_RENDERBUFFER, rb[0]);
	} else {
		glGenTextures(1, tex);
		glBindTexture(GL_TEXTURE_2D, *tex);
		glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
		    GL_TEXTURE_2D, *tex, 0);
	}
	if (depth) {
		glGenRenderbuffers(1, &rb[1]);
		glBindRenderbuffer(GL_RENDERBUFFER, rb[1]);
		glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w,
		    h);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER,
		    GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb[1]);
	}
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) !=
	    GL_FRAMEBUFFER_COMPLETE) {
		printf("a picture of %dx%d, %d samples, can't be drawn in\n",
		    w, h, samples);
		failed++;
	}
	glViewport(0, 0, w, h);
	return (fbo);
}

static const char vs_plain[] =
    "#version 300 es\n"
    "in vec3 at;\nout vec2 uv;\n"
    "void main() { uv = at.xy * 0.5 + 0.5; gl_Position = vec4(at, 1.0); }\n";
static const char fs_colour[] =
    "#version 300 es\nprecision mediump float;\n"
    "uniform vec4 colour;\nout vec4 c;\nvoid main() { c = colour; }\n";
static const char fs_texture[] =
    "#version 300 es\nprecision mediump float;\n"
    "uniform sampler2D s;\nin vec2 uv;\nout vec4 c;\n"
    "void main() { c = texture(s, uv); }\n";
/* Each pixel says where it is: x in red and green's low bit, y likewise. */
static const char fs_where[] =
    "#version 300 es\nprecision highp float;\nout vec4 c;\n"
    "void main() { ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "c = vec4(float(p.x % 256), float(p.y % 256), float(p.x / 256 + "
    "p.y / 256 * 16), 255.0) / 255.0; }\n";

static void
corners(const float *v, int n, GLenum how)
{

	glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(n * 3 * sizeof(float)), v,
	    GL_STREAM_DRAW);
	glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, NULL);
	glDrawArrays(how, 0, n);
}

static void
quad(float z)
{
	const float v[] = { -1, -1, z, 1, -1, z, -1, 1, z, 1, 1, z };

	corners(v, 4, GL_TRIANGLE_STRIP);
}

static uint32_t *
pixels(int w, int h)
{
	uint32_t *px = calloc((size_t)w * h, 4);

	glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
	return (px);
}

#define RED	0xff0000ffu		/* as bytes R, G, B, A */
#define GREEN	0xff00ff00u
#define BLUE	0xffff0000u

int
main(int argc, char **argv)
{
	static const float tri[] = { -0.5f, -0.5f, 0, 0.5f, -0.5f, 0, 0, 0.5f,
	    0 };
	const EGLint want[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
	    EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE };
	const EGLint attrs[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE };
	const int any = argc > 1 && strcmp(argv[1], "any") == 0;
	EGLDisplay dpy;
	EGLConfig cfg;
	EGLContext ctx;
	EGLint n = 0;
	GLuint p, fbo, ms, tex, t, vbo, vao;
	uint32_t *px, checker[16];
	const char *renderer;
	long red, blue, other, part, wrong;
	double t0, t1;
	int i, x, y;

	setvbuf(stdout, NULL, _IOLBF, 0);
	dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,
	    EGL_DEFAULT_DISPLAY, NULL);
	if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL) ||
	    !eglBindAPI(EGL_OPENGL_ES_API) ||
	    !eglChooseConfig(dpy, want, &cfg, 1, &n) || n != 1 ||
	    (ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, attrs)) ==
	    EGL_NO_CONTEXT ||
	    !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
		printf("Mesa does not start (0x%x): NOT PASSED\n",
		    eglGetError());
		return (1);
	}
	renderer = (const char *)glGetString(GL_RENDERER);
	printf("Mesa draws with: %s; %s\n", renderer,
	    (const char *)glGetString(GL_VERSION));
	if (!any && strstr(renderer, "TURKS") == NULL) {
		printf("that is not the card: NOT PASSED\n");
		return (1);
	}
	glGenVertexArrays(1, &vao);
	glBindVertexArray(vao);
	glGenBuffers(1, &vbo);
	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	glEnableVertexAttribArray(0);

	/* 1: a red triangle on blue. */
	fbo = target(256, 256, 1, 0, &tex);
	glClearColor(0, 0, 1, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	p = program(vs_plain, fs_colour);
	glUniform4f(glGetUniformLocation(p, "colour"), 1, 0, 0, 1);
	t0 = now();
	corners(tri, 3, GL_TRIANGLES);
	glFinish();
	t1 = now();
	px = pixels(256, 256);
	red = blue = other = 0;
	for (i = 0; i < 256 * 256; i++)
		if (px[i] == RED)
			red++;
		else if (px[i] == BLUE)
			blue++;
		else
			other++;
	expect("a triangle: red pixels", red, 8100, 8300);
	expect("a triangle: blue pixels", blue, 65536 - 8300, 65536 - 8100);
	expect("a triangle: any other", other, 0, 0);
	expect("a triangle: its middle is red", px[128 * 256 + 128] == RED, 1,
	    1);
	expect("a triangle: a corner of the picture is blue", px[0] == BLUE, 1,
	    1);
	printf("  the first drawing took %.1f ms\n", (t1 - t0) * 1e3);
	free(px);

	/* 2: a texture of 4 by 4 squares over the picture made in 1. */
	for (i = 0; i < 16; i++)
		checker[i] = ((i + i / 4) & 1) != 0 ? GREEN : RED;
	glGenTextures(1, &t);
	glBindTexture(GL_TEXTURE_2D, t);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_RGBA,
	    GL_UNSIGNED_BYTE, checker);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	p = program(vs_plain, fs_texture);
	quad(0);
	px = pixels(256, 256);
	wrong = 0;
	for (y = 0; y < 256; y++)
		for (x = 0; x < 256; x++)
			wrong += px[y * 256 + x] != checker[y / 64 * 4 + x / 64];
	expect("a texture: wrong pixels", wrong, 0, 0);
	free(px);
	/* And what was drawn, as a texture itself, in a larger picture. */
	(void)target(512, 512, 1, 0, &t);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	quad(0);
	px = pixels(512, 512);
	wrong = 0;
	for (y = 0; y < 512; y++)
		for (x = 0; x < 512; x++)
			wrong += px[y * 512 + x] != checker[y / 128 * 4 + x / 128];
	expect("a drawn picture as a texture: wrong pixels", wrong, 0, 0);
	free(px);

	/* 3: depth. What is nearer stays, whichever is drawn first. */
	(void)target(256, 256, 1, 1, &t);
	glEnable(GL_DEPTH_TEST);
	glClearColor(0, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	p = program(vs_plain, fs_colour);
	glUniform4f(glGetUniformLocation(p, "colour"), 0, 1, 0, 1);
	corners(tri, 3, GL_TRIANGLES);		/* green, in the middle */
	glUniform4f(glGetUniformLocation(p, "colour"), 1, 0, 0, 1);
	quad(0.5f);				/* red, behind it */
	glUniform4f(glGetUniformLocation(p, "colour"), 0, 0, 1, 1);
	{
		const float near[] = { -1, -1, -0.5f, 1, -1, -0.5f, -1, 0,
		    -0.5f, 1, 0, -0.5f };

		corners(near, 4, GL_TRIANGLE_STRIP);	/* blue, the lower half */
	}
	px = pixels(256, 256);
	expect("depth: behind the triangle is red", px[250 * 256 + 5] == RED, 1,
	    1);
	expect("depth: the triangle's top is green", px[160 * 256 + 128] ==
	    GREEN, 1, 1);
	expect("depth: the nearer lower half is blue", px[100 * 256 + 128] ==
	    BLUE, 1, 1);
	free(px);
	glDisable(GL_DEPTH_TEST);

	/* 4: four samples a pixel: the triangle's edges are in between. */
	ms = target(256, 256, 4, 0, &t);
	glClearColor(0, 0, 1, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glUniform4f(glGetUniformLocation(p, "colour"), 1, 0, 0, 1);
	corners(tri, 3, GL_TRIANGLES);
	fbo = target(256, 256, 1, 0, &t);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, ms);
	glBlitFramebuffer(0, 0, 256, 256, 0, 0, 256, 256, GL_COLOR_BUFFER_BIT,
	    GL_NEAREST);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
	px = pixels(256, 256);
	red = blue = part = other = 0;
	for (i = 0; i < 256 * 256; i++) {
		const uint32_t r = px[i] & 0xff, b = px[i] >> 16 & 0xff;

		if (px[i] == RED)
			red++;
		else if (px[i] == BLUE)
			blue++;
		else if ((px[i] >> 8 & 0xff) == 0 && r + b >= 250 &&
		    r + b <= 260)
			part++;
		else
			other++;
	}
	expect("four samples: red pixels", red, 7800, 8200);
	expect("four samples: pixels in between, on the edges", part, 100, 600);
	expect("four samples: any other", other, 0, 0);
	free(px);

	/* 5: a large picture, each pixel saying where it is. */
	(void)target(1024, 1024, 1, 0, &t);
	p = program(vs_plain, fs_where);
	quad(0);
	px = pixels(1024, 1024);
	wrong = 0;
	for (y = 0; y < 1024; y++)
		for (x = 0; x < 1024; x++)
			wrong += px[y * 1024 + x] != (0xff000000u |
			    (uint32_t)(x / 256 + y / 256 * 16) << 16 |
			    (uint32_t)(y % 256) << 8 | (uint32_t)(x % 256));
	expect("a large picture: wrong pixels", wrong, 0, 0);
	free(px);

	/* 6: how long. Full pictures of 1024 by 1024, blended. */
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	p = program(vs_plain, fs_colour);
	glUniform4f(glGetUniformLocation(p, "colour"), 1, 1, 1, 0.01f);
	glFinish();
	t0 = now();
	for (i = 0; i < 500; i++)
		quad(0);
	glFinish();
	t1 = now();
	printf("  500 blended pictures of 1024x1024: %.1f ms, %.0f million "
	    "pixels a second\n", (t1 - t0) * 1e3, 500 * 1.048576 / (t1 - t0));
	t0 = now();
	for (i = 0; i < 2000; i++) {
		corners(tri, 3, GL_TRIANGLES);
		if (i % 100 == 99)
			glFlush();
	}
	glFinish();
	t1 = now();
	printf("  2000 small triangles: %.1f ms\n", (t1 - t0) * 1e3);
	expect("no error of OpenGL's", glGetError(), 0, 0);

	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(dpy, ctx);
	eglTerminate(dpy);
	printf("Mesa on the card: %s\n", failed == 0 ? "PASSED" : "NOT PASSED");
	return (failed != 0);
}
