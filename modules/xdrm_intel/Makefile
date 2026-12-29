# xdrm_intel.ko — the Intel display driver.
X=	${.CURDIR}/../..
.PATH:	${X}/drivers/intel

KMOD=	xdrm_intel
SRCS=	xi_readout.c xi_drv.c xi_wm.c xi_dmc.c xi_aux.c xi_link.c xi_vbt.c xi_ports.c xi_pll.c xi_hdmi.c xi_plane.c xi_mon.c xi_vm.c xi_gt.c xi_golden.c xi_gem.c xi_freebsd.c \
	device_if.h bus_if.h pci_if.h backlight_if.h opt_syscons.h opt_splash.h opt_teken.h

CFLAGS+= -I${X}/include -I${X}/contrib -I${X}/compat -I${X}/drivers/intel

.include <bsd.kmod.mk>
