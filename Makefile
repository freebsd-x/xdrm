# Kernel modules: make (in this directory); out-of-tree, against /usr/src.
SUBDIR=	modules/xdrm modules/xdrm_fb modules/xdrm_intel modules/xdrm_radeon

.include <bsd.subdir.mk>
