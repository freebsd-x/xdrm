#!/bin/sh
# Try the Radeon's 3D engine, once (tools/xr_engine.c cp): load its two
# programs, start its command processor, have it write one register, tell it
# what a drawing begins with, have it draw a rectangle and a triangle of a
# texture into a picture of 256x256 (both in video memory the screen doesn't
# use) and check every pixel, halt it. The result says which layout of the
# pictures it drew right in: row after row, or one of two kinds of tiles.
# If state or drawing fails with the 3D engine as the firmware left it, the
# processor is started again and they are tried once more after what Linux
# writes of the engine by hand once at start; the result says which passed.
# As root, from the text console of a boot without the display driver: at
# the boot menu, Esc,
#	set xdrm_radeon.skip=1
#	boot
# and the desktop not started. About 10 seconds. It installs and loads no
# driver; everything goes to cp-result.txt, on the disk line by line.
# AMD's two files, TURKS_pfp.bin and TURKS_me.bin (linux-firmware, radeon/),
# are to be beside this script.
D=$(cd "$(dirname "$0")" && pwd)
R=$D/cp-result.txt
[ "$(id -u)" = 0 ] || { echo "run as root"; exit 1; }
for m in xdrm_radeon xdrm radeonkms amdgpu i915kms; do
	if kldstat -q -n $m.ko; then
		echo "$m is loaded: restart with xdrm_radeon.skip=1 first (see the top of this script)"
		exit 1
	fi
done
for f in TURKS_pfp.bin TURKS_me.bin; do
	[ -s "$D/$f" ] || { echo "$f isn't beside this script"; exit 1; }
done
[ -s "$R" ] && mv "$R" "$R.prev"
: > "$R"; chown "$(stat -f %u:%g "$D")" "$R"
say() { echo "$*" | tee -a "$R"; sync; }
say "$(date) $(uname -r) 3D engine start"
say "== the display before"; timeout 20 "$D/xr_dump" >> "$R" 2>&1; sync
say "== the try"
timeout -k 5 60 "$D/xr_engine" cp "$D/TURKS_pfp.bin" "$D/TURKS_me.bin" "$R"; rc=$?
[ $rc = 0 ] || say "-- exit $rc"
say "== the display after"; timeout 20 "$D/xr_dump" >> "$R" 2>&1; sync
if [ $rc = 0 ]; then say "PASSED"; else say "NOT PASSED"; fi
echo "Details: $R"
echo "Now restart the computer the usual way."
exit $rc
