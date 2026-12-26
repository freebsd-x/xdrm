/*
 * How long frames like the desktop's take with the installed Mesa's OpenGL
 * driver on a Radeon (docs/radeon.md, step 14), and how much of the processor
 * they use: windows with shadows over a wallpaper, one of them moved; a
 * window scrolled (its picture sent to the card anew each frame); a line
 * typed; a blurred panel; and the frame read back, which is its way to the
 * screen as long as the screen is not shown from the card's own picture.
 * Run with "any" it measures Mesa's drawing by the processor instead.
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The FreeBSD-X Project
 *
 *   cc -O2 $(pkg-config --cflags egl glesv2) -o radeon-desk radeon-desk.c \
 *       $(pkg-config --libs egl glesv2) -lm
 *   radeon-desk [any] [frames]
 */
#include <sys/resource.h>
#include <sys/time.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define W	1920
#define H	1080
#define WINDOWS	6
#define WIN_W	1200
#define WIN_H	800

static int failed;

static double
now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return ((double)t.tv_sec + (double)t.tv_nsec / 1e9);
}

/* The processor's time this program has used, in the kernel too. */
static double
used(void)
{
	struct rusage r;

	getrusage(RUSAGE_SELF, &r);
	return ((double)(r.ru_utime.tv_sec + r.ru_stime.tv_sec) +
	    (double)(r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1e6);
}

static GLuint
program(const char *fs)
{
	static const char vs[] =
	    "#version 300 es\n"
	    "in vec2 at; uniform vec4 rect; out vec2 uv;\n"
	    "void main() { uv = at; gl_Position = vec4(rect.xy + at * rect.zw,"
	    " 0.0, 1.0); }\n";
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
	return (p);
}

static const char fs_picture[] =
    "#version 300 es\nprecision mediump float;\n"
    "in vec2 uv; uniform sampler2D t; out vec4 c;\n"
    "void main() { c = texture(t, uv); }\n";
/* A soft shadow around a rounded rectangle, as the compositor's. */
static const char fs_shadow[] =
    "#version 300 es\nprecision mediump float;\n"
    "in vec2 uv; uniform vec2 size; out vec4 c;\n"
    "void main() { vec2 d = abs(uv - 0.5) * size - (size * 0.5 - 40.0);\n"
    " float far = length(max(d, 0.0));\n"
    " c = vec4(0.0, 0.0, 0.0, 0.45 * (1.0 - smoothstep(0.0, 32.0, far))); }\n";
static const char fs_blur[] =
    "#version 300 es\nprecision mediump float;\n"
    "in vec2 uv; uniform sampler2D t; uniform vec2 step; uniform vec4 part;\n"
    "out vec4 c;\n"
    "void main() { vec2 p = part.xy + uv * part.zw; c = vec4(0.0);\n"
    " for (int i = -4; i <= 4; i++)\n"
    "  c += texture(t, p + step * float(i)) * (1.0 / 9.0); }\n";

static GLuint p_picture, p_shadow, p_blur;

/* A rectangle of the screen, in pixels from its top left. */
static void
rect(GLuint p, float x, float y, float w, float h)
{

	glUseProgram(p);
	glUniform4f(glGetUniformLocation(p, "rect"), x / W * 2 - 1,
	    y / H * 2 - 1, w / W * 2, h / H * 2);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static GLuint
picture(int w, int h, uint32_t colour)
{
	uint32_t *px = malloc((size_t)w * h * 4);
	GLuint t;
	int i;

	for (i = 0; i < w * h; i++)
		px[i] = colour ^ (uint32_t)((i % w / 16 + i / w / 16) % 2 *
		    0x00101010);
	glGenTextures(1, &t);
	glBindTexture(GL_TEXTURE_2D, t);
	glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
	glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA,
	    GL_UNSIGNED_BYTE, px);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	free(px);
	return (t);
}

static GLuint
target(int w, int h, GLuint *tex)
{
	GLuint fbo;

	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	*tex = picture(w, h, 0);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
	    GL_TEXTURE_2D, *tex, 0);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) !=
	    GL_FRAMEBUFFER_COMPLETE) {
		printf("a picture of %dx%d can't be drawn in\n", w, h);
		failed++;
	}
	return (fbo);
}

static GLuint wallpaper, win[WINDOWS], bar, screen_fbo, screen_tex, half_fbo,
    half_tex;

/* The whole desktop: the first window moved by `moved` pixels. */
static void
desktop(float moved)
{
	int i;

	glBindFramebuffer(GL_FRAMEBUFFER, screen_fbo);
	glViewport(0, 0, W, H);
	glDisable(GL_BLEND);
	glBindTexture(GL_TEXTURE_2D, wallpaper);
	rect(p_picture, 0, 0, W, H);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	for (i = WINDOWS - 1; i >= 0; i--) {
		const float x = 60 + i * 110 + (i == 0 ? moved : 0),
		    y = 40 + i * 36;

		glUseProgram(p_shadow);
		glUniform2f(glGetUniformLocation(p_shadow, "size"),
		    WIN_W + 80, WIN_H + 80);
		rect(p_shadow, x - 40, y - 40, WIN_W + 80, WIN_H + 80);
		glBindTexture(GL_TEXTURE_2D, win[i]);
		rect(p_picture, x, y, WIN_W, WIN_H);
	}
	glBindTexture(GL_TEXTURE_2D, bar);
	rect(p_picture, 0, H - 48, W, 48);
}

/* What is behind a panel on the right, blurred: across, then down. */
static void
blurred(void)
{
	const float pw = 640, ph = H;

	glDisable(GL_BLEND);
	glUseProgram(p_blur);
	glBindFramebuffer(GL_FRAMEBUFFER, half_fbo);
	glViewport(0, 0, (int)pw, (int)ph);
	glBindTexture(GL_TEXTURE_2D, screen_tex);
	glUniform2f(glGetUniformLocation(p_blur, "step"), 2.0f / W, 0);
	glUniform4f(glGetUniformLocation(p_blur, "part"), 1 - pw / W, 0,
	    pw / W, 1);
	glUniform4f(glGetUniformLocation(p_blur, "rect"), -1, -1, 2, 2);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glBindFramebuffer(GL_FRAMEBUFFER, screen_fbo);
	glViewport(0, 0, W, H);
	glBindTexture(GL_TEXTURE_2D, half_tex);
	glUniform2f(glGetUniformLocation(p_blur, "step"), 0, 2.0f / H);
	glUniform4f(glGetUniformLocation(p_blur, "part"), 0, 0, 1, 1);
	rect(p_blur, W - pw, 0, pw, ph);
}

enum { MOVE, SCROLL, TYPE, BLUR, MOVE_BACK, SCROLL_BACK, TYPE_BACK, SCENES };
static const char *const names[SCENES] = {
	"a window moved (all of the screen drawn)",
	"a window scrolled (1200x800 sent to the card, and drawn)",
	"a line typed (400x32 sent and drawn)",
	"a window moved under a blurred panel",
	"a window moved, and the frame read back",
	"a window scrolled, and that part read back",
	"a line typed, and that part read back",
};

int
main(int argc, char **argv)
{
	static const float unit[] = { 0, 0, 1, 0, 0, 1, 1, 1 };
	const EGLint want[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
	    EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE };
	const EGLint attrs[] = { EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE };
	const int any = argc > 1 && strcmp(argv[1], "any") == 0;
	const int frames = argc > 2 ? atoi(argv[2]) : 120;
	EGLDisplay dpy;
	EGLConfig cfg;
	EGLContext ctx;
	EGLint n = 0;
	GLuint vbo, vao;
	uint32_t *content, *back, px = 0;
	const char *renderer;
	double t0, u0, t, longest, wall, cpu;
	int scene, f, i;

	setvbuf(stdout, NULL, _IOLBF, 0);
	dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,
	    EGL_DEFAULT_DISPLAY, NULL);
	if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL) ||
	    !eglBindAPI(EGL_OPENGL_ES_API) ||
	    !eglChooseConfig(dpy, want, &cfg, 1, &n) || n != 1 ||
	    (ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, attrs)) ==
	    EGL_NO_CONTEXT ||
	    !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
		printf("Mesa does not start (0x%x): NOT MEASURED\n",
		    eglGetError());
		return (1);
	}
	renderer = (const char *)glGetString(GL_RENDERER);
	printf("Mesa draws with: %s\n", renderer);
	if (!any && strstr(renderer, "TURKS") == NULL) {
		printf("that is not the card: NOT MEASURED\n");
		return (1);
	}
	glGenVertexArrays(1, &vao);
	glBindVertexArray(vao);
	glGenBuffers(1, &vbo);
	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof(unit), unit, GL_STATIC_DRAW);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
	glEnableVertexAttribArray(0);
	p_picture = program(fs_picture);
	p_shadow = program(fs_shadow);
	p_blur = program(fs_blur);
	wallpaper = picture(W, H, 0xff704020);
	for (i = 0; i < WINDOWS; i++)
		win[i] = picture(WIN_W, WIN_H, 0xff000000 | (0x00f0f0f0u -
		    (uint32_t)i * 0x00201008));
	bar = picture(W, 48, 0xd0202020);
	screen_fbo = target(W, H, &screen_tex);
	half_fbo = target(640, H, &half_tex);
	content = malloc(WIN_W * WIN_H * 4);
	back = malloc(W * H * 4);
	for (i = 0; i < WIN_W * WIN_H; i++)
		content[i] = 0xff000000 | (uint32_t)i * 2654435761u >> 8;

	/* Once, unmeasured: shaders are made at their first use. And is it
	 * the desktop that is drawn? */
	desktop(0);
	blurred();
	desktop(0);
	glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &px);
	if ((px & 0x00ffffff) != 0x00704020 && (px & 0x00ffffff) != 0x00603010) {
		printf("the wallpaper's corner is 0x%08x: NOT as it should "
		    "be\n", px);
		failed++;
	}
	glReadPixels(60 + WIN_W / 2, H - 1 - (40 + WIN_H / 2), 1, 1, GL_RGBA,
	    GL_UNSIGNED_BYTE, &px);
	if ((px & 0x00e0e0e0) != 0x00e0e0e0) {
		printf("the front window's middle is 0x%08x: NOT as it should "
		    "be\n", px);
		failed++;
	}

	printf("%d frames of %dx%d each; a frame at 60 a second has 16.7 ms\n",
	    frames, W, H);
	for (scene = 0; scene < SCENES; scene++) {
		longest = 0;
		t0 = now();
		u0 = used();
		for (f = 0; f < frames; f++) {
			t = now();
			content[f % (WIN_W * WIN_H)] ^= 0x00ffffff;
			switch (scene) {
			case MOVE:
			case MOVE_BACK:
				desktop((float)(f % 60) * 8);
				break;
			case BLUR:
				desktop((float)(f % 60) * 8);
				blurred();
				break;
			case SCROLL:
			case SCROLL_BACK:
				glBindTexture(GL_TEXTURE_2D, win[0]);
				glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, WIN_W,
				    WIN_H, GL_RGBA, GL_UNSIGNED_BYTE, content);
				glEnable(GL_SCISSOR_TEST);
				glScissor(60, H - 40 - WIN_H, WIN_W, WIN_H);
				desktop(0);
				glDisable(GL_SCISSOR_TEST);
				break;
			default:
				glBindTexture(GL_TEXTURE_2D, win[0]);
				glTexSubImage2D(GL_TEXTURE_2D, 0, 100, 200,
				    400, 32, GL_RGBA, GL_UNSIGNED_BYTE,
				    content);
				glEnable(GL_SCISSOR_TEST);
				glScissor(160, H - 240 - 32, 400, 32);
				desktop(0);
				glDisable(GL_SCISSOR_TEST);
				break;
			}
			if (scene == MOVE_BACK)
				glReadPixels(0, 0, W, H, GL_RGBA,
				    GL_UNSIGNED_BYTE, back);
			else if (scene == SCROLL_BACK)
				glReadPixels(60, H - 40 - WIN_H, WIN_W, WIN_H,
				    GL_RGBA, GL_UNSIGNED_BYTE, back);
			else if (scene == TYPE_BACK)
				glReadPixels(160, H - 240 - 32, 400, 32,
				    GL_RGBA, GL_UNSIGNED_BYTE, back);
			else
				glFinish();
			t = now() - t;
			if (t > longest)
				longest = t;
		}
		wall = (now() - t0) / frames * 1e3;
		cpu = (used() - u0) / frames * 1e3;
		printf("%-58s %6.2f ms a frame (longest %6.2f), %6.2f ms of "
		    "the processor\n", names[scene], wall, longest * 1e3, cpu);
	}
	if (glGetError() != GL_NO_ERROR) {
		printf("an error of OpenGL's\n");
		failed++;
	}
	printf("%s\n", failed ? "desktop frames: NOT MEASURED right" :
	    "desktop frames: MEASURED");
	return (failed != 0);
}
