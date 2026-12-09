# xdrm_fb.ko — the framebuffer driver.
X=	${.CURDIR}/../..
.PATH:	${X}/drivers/fb

KMOD=	xdrm_fb
SRCS=	xdrm_fbdrv.c xdrm_fb_freebsd.c

CFLAGS+= -I${X}/include -I${X}/uapi -I${X}/compat

.include <bsd.kmod.mk>
