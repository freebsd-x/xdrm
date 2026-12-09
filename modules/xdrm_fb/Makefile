# xdrm_fb.ko — the framebuffer driver.
X=	${.CURDIR}/../..
.PATH:	${X}/drivers/fb

KMOD=	xdrm_fb
SRCS=	xdrm_fbdrv.c xdrm_fb_freebsd.c opt_syscons.h opt_splash.h opt_teken.h

CFLAGS+= -I${X}/include -I${X}/contrib -I${X}/compat

.include <bsd.kmod.mk>
