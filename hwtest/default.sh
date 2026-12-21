#!/bin/sh
# Make xdrm_intel the graphics driver at every boot, instead of i915kms.
#   sudo sh default.sh       turn it on
#   sudo sh default.sh off   undo everything this did
# The modules come from the freebsd-x-kmod package, which puts them in
# /boot/modules (and loads nothing):
#   packaging/mkkmod.sh && sudo packaging/install.sh dist/freebsd-x-kmod-*.pkg
# This script only writes the boot settings, and nothing else:
#   /etc/rc.conf.d/kld                    kld_list="xdrm_intel": overrides
#                                         rc.conf's i915kms, which stays
#   /boot/loader.conf.d/xdrm.conf         the render engine on
#                                         (hw.xdrm_intel.gt=1), the
#                                         panel's link ours to turn off
#                                         and start again, which sleep
#                                         needs (hw.xdrm_intel.panel_off=1:
#                                         without it the driver refuses
#                                         to suspend), and devmatch not
#                                         to load i915kms
# Run it again to update the boot settings it wrote.
# The text console stays if the driver fails; `default.sh off` (or deleting
# the two files above) then gives i915kms back from the next boot.
set -eu
[ "$(id -u)" = 0 ] || { echo "run as root"; exit 1; }
KLD=/etc/rc.conf.d/kld
LDR=/boot/loader.conf.d/xdrm.conf
MARK="installed by FreeBSD-X's kernel/xdrm/hwtest/default.sh"
ours() { grep -qs "hwtest/default.sh" "$1"; }

if [ "${1:-}" = off ]; then
	ours "$KLD" && rm -f "$KLD"
	ours "$LDR" && rm -f "$LDR"
	sync
	echo "off: the next boot loads i915kms again (xdrm stays loaded until then;"
	echo "     the modules stay installed: sudo pkg delete freebsd-x-kmod removes them)"
	exit 0
fi
[ $# -eq 0 ] || { echo "usage: default.sh [off]"; exit 2; }

for m in xdrm xdrm_intel; do
	[ -f "/boot/modules/$m.ko" ] || {
		echo "no /boot/modules/$m.ko: install the freebsd-x-kmod package first"
		exit 1
	}
done
pkg info -e freebsd-x-kmod 2>/dev/null ||
	echo "note: /boot/modules/xdrm*.ko are not from the freebsd-x-kmod package"
# The test-boot file (arm.sh) is replaced; anything else there is left alone.
if [ -e "$KLD" ] && ! ours "$KLD" && ! grep -qs hwtest/arm.sh "$KLD"; then
	echo "$KLD exists and is not ours; not touching it"
	exit 1
fi
if [ -e "$LDR" ] && ! ours "$LDR"; then
	echo "$LDR exists and is not ours; not touching it"
	exit 1
fi
[ -f /boot/modules/i915_kbl_dmc_ver1_04_bin.ko ] ||
	echo "note: no DMC program in /boot/modules (gpu-firmware-intel-kmod): no deep sleep"

rm -f /etc/fbx-testboot
printf '# %s\nkld_list="xdrm_intel"\n' "$MARK" > "$KLD"
mkdir -p /boot/loader.conf.d
printf '# %s\nhw.xdrm_intel.gt="1"\nhw.xdrm_intel.panel_off="1"\ndevmatch_blocklist="i915kms drm amdgpu radeonkms"\n' \
    "$MARK" > "$LDR"
chmod 644 "$KLD" "$LDR"
sync
echo "on: xdrm_intel from the next boot on"
echo "  (undo: sudo sh $(cd "$(dirname "$0")" && pwd)/default.sh off)"
