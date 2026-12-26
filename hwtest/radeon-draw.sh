#!/bin/sh
# The Radeon's 3D engine for programs (docs/radeon.md, step 11). As root, on
# the text console, the desktop not running.
#   radeon-draw.sh
# Loads the two drivers beside this script (the core too: the installed one is
# older) with the engine offered to programs, has radeon-draw draw through it,
# and loads the installed drivers again. Nothing here is installed: after a
# restart everything is as before in any case.
# Everything goes to draw-result.txt, on the disk line by line.
D=$(cd "$(dirname "$0")" && pwd)
R=$D/draw-result.txt
[ "$(id -u)" = 0 ] || { echo "run as root"; exit 1; }
for f in radeon_TURKS_pfp_bin radeon_TURKS_me_bin radeon_BTC_rlc_bin; do
	[ -s /boot/modules/$f.ko ] || { echo "$f.ko is missing: pkg install" \
	    "gpu-firmware-radeon-kmod-turks gpu-firmware-radeon-kmod-btc"; exit 1; }
done
for f in xdrm.ko xdrm_radeon.ko radeon-draw; do
	[ -s "$D/$f" ] || { echo "$f isn't beside this script"; exit 1; }
done
if fuser /dev/dri/* 2>/dev/null | grep -q '[0-9]'; then
	echo "the desktop is running: leave it first"
	exit 1
fi
[ -s "$R" ] && mv "$R" "$R.prev"
: > "$R"; chown "$(stat -f %u:%g "$D")" "$R"
say() { echo "$*" | tee -a "$R"; sync; }
# The installed drivers again; $1: what to say if they don't load.
back() {
	kenv -q -u hw.xdrm_radeon.programs
	kldstat -q -n xdrm_radeon.ko && kldunload xdrm_radeon
	kldstat -q -n xdrm.ko && kldunload xdrm
	kldload xdrm_radeon || say "$1"
}
say "$(date) $(uname -r) 3D engine for programs"
if kldstat -q -n xdrm_radeon.ko; then
	kldunload xdrm_radeon || { say "the loaded driver does not unload"; exit 1; }
fi
if kldstat -q -n xdrm.ko && ! kldunload xdrm; then
	say "the loaded core (xdrm.ko) does not unload: NOT RUN"
	kldload xdrm_radeon
	exit 1
fi
rc=0
if kldload "$D/xdrm.ko" && kenv -q hw.xdrm_radeon.programs=1 &&
    kldload "$D/xdrm_radeon.ko"; then
	sleep 1
	dmesg | tail -n 200 | grep -E 'drmn0|xdrm' >> "$R"
	say "== radeon-draw"
	timeout -k 5 180 "$D/radeon-draw" 2>&1 | tee -a "$R"
	tail -n 1 "$R" | grep -q ': PASSED$' || rc=1
	sync
	dmesg | tail -n 60 | grep -E 'drmn0|xdrm' >> "$R"
	say "$(sysctl -n dev.drmn.0.gpu_status 2>&1)"
else
	say "the drivers did not load"
	rc=1
fi
back "the installed driver did not load again: restart"
if [ $rc = 0 ]; then say "PASSED"; else say "NOT PASSED"; fi
echo "Details: $R"
exit $rc
