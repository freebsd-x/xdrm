#!/bin/sh
# Try the Radeon's page table, once (tools/xr_engine.c gart): borrow 256
# pages of the system's memory, write a table of them in video memory the
# screen doesn't use, tell the card to use it, run the 3D engine's command
# processor with its ring in those pages, have the card write to one of them,
# and turn everything off and back as it was.
# As root, with no display driver loaded and the desktop not running, and
# after the machine was switched off and on if a try of the 3D engine hung
# (the try says so and writes nothing). About 10 seconds. It loads one small
# module for its time, xdrm_radeon_pages.ko, which lends the pages; if the
# card could not be put back as it was, the pages are lost until the
# computer is restarted and the card is kept from memory: restart it then.
# Everything goes to gart-result.txt, on the disk line by line.
# AMD's two files, TURKS_pfp.bin and TURKS_me.bin (linux-firmware, radeon/),
# are to be beside this script.
D=$(cd "$(dirname "$0")" && pwd)
R=$D/gart-result.txt
[ "$(id -u)" = 0 ] || { echo "run as root"; exit 1; }
for m in xdrm_radeon xdrm radeonkms amdgpu i915kms; do
	if kldstat -q -n $m.ko; then
		echo "$m is loaded: stop the display driver first"
		exit 1
	fi
done
for f in TURKS_pfp.bin TURKS_me.bin xdrm_radeon_pages.ko xr_engine xr_dump; do
	[ -s "$D/$f" ] || { echo "$f isn't beside this script"; exit 1; }
done
[ -s "$R" ] && mv "$R" "$R.prev"
: > "$R"; chown "$(stat -f %u:%g "$D")" "$R"
say() { echo "$*" | tee -a "$R"; sync; }
say "$(date) $(uname -r) page table"
kldstat -q -n xdrm_radeon_pages.ko || kldload "$D/xdrm_radeon_pages.ko" ||
    { say "xdrm_radeon_pages.ko did not load"; exit 1; }
say "== the pages alone"
timeout -k 5 30 "$D/xr_engine" pages >> "$R" 2>&1; rc=$?
tail -1 "$R"
if [ $rc = 0 ]; then
	say "== the display before"; timeout 20 "$D/xr_dump" >> "$R" 2>&1; sync
	say "== the try"
	timeout -k 5 60 "$D/xr_engine" gart "$D/TURKS_pfp.bin" "$D/TURKS_me.bin" "$R"; rc=$?
	[ $rc = 0 ] || say "-- exit $rc"
	say "== the display after"; timeout 20 "$D/xr_dump" >> "$R" 2>&1; sync
fi
kldunload xdrm_radeon_pages 2>> "$R" ||
    say "xdrm_radeon_pages.ko did not unload: restart the computer before another try"
if [ $rc = 0 ]; then say "PASSED"; else say "NOT PASSED"; fi
echo "Details: $R"
exit $rc
