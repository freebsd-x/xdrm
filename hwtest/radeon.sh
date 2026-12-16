#!/bin/sh
# xdrm_radeon on this machine. As root, best over ssh:
#   radeon.sh attach   load the driver, see what it says, unload it. It
#                      does not write to the card's display.
#   radeon.sh show     the same, with 10 s of moving colour bars in between
#   radeon.sh light    brightness up, down and back, then the screen off
#                      for 5 s
#   radeon.sh unload   take the driver out, if a run was cut short
# Everything goes to result.txt, saved to disk before each step.
D=$(cd "$(dirname "$0")" && pwd)
R=$D/result.txt
[ "$(id -u)" = 0 ] || { echo "run as root"; exit 1; }
loaded() { kldstat -q -n "$1"; }
unload() {
	rc=0
	if loaded xdrm_radeon.ko; then kldunload xdrm_radeon || rc=1; fi
	if loaded xdrm.ko; then kldunload xdrm || rc=1; fi
	return $rc
}
case "${1:-}" in
attach|show|light) ;;
unload) unload; exit ;;
*) echo "usage: radeon.sh attach | show | light | unload"; exit 1 ;;
esac
for m in i915kms amdgpu radeonkms xdrm_fb; do
	if loaded $m.ko; then echo "$m is loaded: it has the screen"; exit 1; fi
done
if loaded xdrm_radeon.ko; then echo "already loaded: radeon.sh unload"; exit 1; fi
say() { echo "$*" | tee -a "$R"; sync; }
run() { say "== $*"; "$@" >> "$R" 2>&1; rc=$?; say "-- exit $rc"; return $rc; }
said() { dmesg | grep -E '^(drmn|xdrm|vgapci)' | tail -20; }
# How fast the card is connected, at its end and the other.
link() {
	for d in vgapci0 "$(sysctl -n dev.vgapci.0.%parent | sed 's/^pci/pcib/')"; do
		echo "link of $d:"; pciconf -lc "$d" 2>&1 | grep -E 'link|speed|pciconf'
	done
}
[ -s "$R" ] && mv "$R" "$R.prev"
: > "$R"; chown "$(stat -f %u:%g "$D")" "$R"
say "$(date) $(uname -r) $1"
# Cut short: the driver puts the light back as it goes.
trap 'trap - INT TERM HUP; echo "stopped"; unload; exit 1' INT TERM HUP
B=/dev/backlight/backlight0
level() {
	run timeout 10 backlight -f "$B" "$1" || OK=1
	run timeout 10 "$D/xr_dump" || OK=1
}
OK=1
run timeout 20 "$D/xr_dump" || { say "FAILED: no dump"; exit 1; }
if run kldload "$D/xdrm.ko" && run kldload "$D/xdrm_radeon.ko"; then
	sleep 1
	if [ -c /dev/dri/card0 ]; then
		OK=0
		run timeout 10 "$D/xdrm_try" /dev/dri/card0 || OK=1
		if [ "$1" = show ] && [ $OK = 0 ]; then
			echo "Colour bars on the screen now, for about 15 seconds..."
			(sleep 4; { link; timeout 20 "$D/xr_dump"; } > "$D/during.txt" 2>&1; sync) &
			run timeout -k 5 40 "$D/xdrm_try" /dev/dri/card0 --show 10 || OK=1
			wait
			say "== the display while the bars showed"; cat "$D/during.txt" >> "$R"
		fi
		if [ "$1" = light ] && [ $OK = 0 ]; then
			if [ -c "$B" ]; then
				for l in 100 50 10 0 50; do
					echo "Brightness $l %"; level $l; sleep 3
				done
				echo "Grey, then the screen dark for 5 s, then grey"
				run timeout -k 5 30 "$D/xdrm_off" /dev/dri/card0 5 &
				sleep 5
				timeout 20 "$D/xr_dump" > "$D/during.txt" 2>&1
				wait $! || OK=1
				say "== while it was dark"; cat "$D/during.txt" >> "$R"
			else
				say "no backlight device"; OK=1
			fi
		fi
	else
		say "the driver did not take the screen"
	fi
fi
say "== kernel messages"; said | tee -a "$R"
run unload || OK=1
run timeout 20 "$D/xr_dump"
sync
[ $OK = 0 ] && say "PASSED" || say "FAILED"
echo "Details: $R"
exit $OK
