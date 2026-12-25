# xdrm_radeon_pages.ko — memory for a try of the Radeon's page table. Not
# installed with the drivers: hwtest/radeon-gart.sh loads it for its run.
X=	${.CURDIR}/../..
.PATH:	${X}/drivers/radeon

KMOD=	xdrm_radeon_pages
SRCS=	xr_pages_freebsd.c device_if.h bus_if.h pci_if.h

CFLAGS+= -I${X}/drivers/radeon

.include <bsd.kmod.mk>
