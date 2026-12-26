#!/bin/sh
# The Radeon's 3D engine in the driver (docs/radeon.md, step 9). As root.
#   radeon-gt.sh           on the text console, the desktop not running: loads
#                          the driver beside this script in place of the one
#                          that is loaded, then turns the engine on, draws,
#                          hangs it on purpose, recovers, moves buffers to the
#                          card and back, turns it off.
#   radeon-gt.sh desktop   the same with the desktop running (from Terminal),
#                          after the first has passed. Loads nothing.
# The driver here isn't installed: after a restart the old one is back.
# AMD's programs come from two packages; it says so if they are missing.
# Everything goes to gt-result.txt, on the disk line by line.
D=$(cd "$(dirname "$0")" && pwd)
R=$D/gt-result.txt
[ "$(id -u)" = 0 ] || { echo "run as root"; exit 1; }
for f in radeon_TURKS_pfp_bin radeon_TURKS_me_bin radeon_BTC_rlc_bin; do
	[ -s /boot/modules/$f.ko ] || { echo "$f.ko is missing: pkg install" \
	    "gpu-firmware-radeon-kmod-turks gpu-firmware-radeon-kmod-btc"; exit 1; }
done
if [ "$1" != desktop ]; then
	[ -s "$D/xdrm_radeon.ko" ] || { echo "xdrm_radeon.ko isn't beside this script"; exit 1; }
	if fuser /dev/dri/* 2>/dev/null | grep -q '[0-9]'; then
		echo "the desktop is running: leave it first"
		exit 1
	fi
	[ -s "$R" ] && mv "$R" "$R.prev"
	: > "$R"; chown "$(stat -f %u:%g "$D")" "$R"
fi
say() { echo "$*" | tee -a "$R"; sync; }
say "$(date) $(uname -r) 3D engine ${1:-console}"
if [ "$1" != desktop ]; then
	if kldstat -q -n xdrm_radeon.ko; then
		kldunload xdrm_radeon || { say "the loaded driver does not unload"; exit 1; }
	fi
	kldload "$D/xdrm_radeon.ko" || { say "the driver did not load"; exit 1; }
	sleep 1
fi
sysctl -n dev.drmn.0.gpu > /dev/null 2>&1 || { say "the driver that is loaded has no 3D engine"; exit 1; }
rc=0
# $1: what is written to the switch
step() {
	say "== gpu=$1"
	timeout -k 5 60 sysctl dev.drmn.0.gpu="$1" >> "$R" 2>&1 || rc=1
	dmesg | tail -n 200 | grep drmn0 >> "$R"	# (some of the step before, too)
	say "$(sysctl -n dev.drmn.0.gpu_status)"
}
step 1; [ $rc = 0 ] && step 2; [ $rc = 0 ] && step 1; [ $rc = 0 ] && step 3
step 0
if [ $rc = 0 ]; then say "PASSED"; else say "NOT PASSED"; fi
echo "Details: $R"
exit $rc
