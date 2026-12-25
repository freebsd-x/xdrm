# xdrm.ko — the DRM framework.
X=	${.CURDIR}/../..
.PATH:	${X}/core ${X}/os/freebsd

KMOD=	xdrm
SRCS=	xdrm_mode.c xdrm_edid.c xdrm_dp.c xdrm_fb.c xdrm_gem.c xdrm_sync.c xdrm_vblank.c xdrm_atomic.c \
	xdrm_ioctl.c xdrm_freebsd.c xdrm_console.c xdrm_fbcon.c opt_syscons.h opt_splash.h opt_teken.h

CFLAGS+= -I${X}/include -I${X}/contrib -I${X}/core -I${X}/compat

# The framework is an API for driver modules (xdrm_fb, ...).
EXPORT_SYMS=	YES

.include <bsd.kmod.mk>
