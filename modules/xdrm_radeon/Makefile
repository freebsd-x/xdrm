# xdrm_radeon.ko — the Radeon display driver.
X=	${.CURDIR}/../..
.PATH:	${X}/drivers/radeon

KMOD=	xdrm_radeon
SRCS=	xr_readout.c xr_atom.c xr_exec.c xr_wake.c xr_drv.c xr_cp.c xr_gart.c xr_gt.c \
	xr_mem.c xr_cs.c xr_dma.c xr_gem.c xr_freebsd.c device_if.h bus_if.h pci_if.h \
	backlight_if.h

CFLAGS+= -I${X}/include -I${X}/contrib -I${X}/compat -I${X}/drivers/radeon

.include <bsd.kmod.mk>
