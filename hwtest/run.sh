#!/bin/sh
# xdrm_intel on this machine, after a test boot (arm.sh). As root:
#   run.sh          10 s of moving colour bars (and 3 s each in tiles), then
#                   back to the console
#   run.sh keep     the same, and leave the driver loaded for a desktop
#   run.sh keep paneloff   ...and let it turn a dark panel's power off
#   run.sh show nopsr  (or keep nopsr, desktop nopsr) without panel self refresh
#   run.sh show nodc   (or desktop nodc; dc5 for DC5 only) without deep sleep
#   run.sh gpu      set up the render engine too, and try it
#   run.sh gpuhang  ...and hang it on purpose: does it recover?
#   run.sh vk       the render engine, and Vulkan on it
#   run.sh desktop  the same, and leave it loaded for a desktop drawn by the GPU
#   run.sh unload   take the driver out again
# Works over ssh too. Everything goes to result.txt, saved before each step.
D=$(cd "$(dirname "$0")" && pwd)
R=$D/result.txt
[ "$(id -u)" = 0 ] || { echo "run as root"; exit 1; }
loaded() { kldstat -q -n "$1"; }
unload() { kldunload xdrm_intel && kldunload xdrm; }
if [ "${1:-}" = unload ]; then unload; exit; fi
for m in i915kms amdgpu radeonkms; do
	if loaded $m; then
		echo "$m is loaded: this needs a test boot (testboot.sh, then reboot)."
		exit 1
	fi
done
# What the driver said since it was loaded. (The buffer is a ring: no counting.)
said() { dmesg | grep -E '^(drmn|xdrm|vgapci)' | awk '/Intel Gen9 display/ { t = "" } { t = t $0 "\n" } END { printf "%s", t }'; }
say() { echo "$*" | tee -a "$R"; sync; }
run() { say "== $*"; sync; "$@" >> "$R" 2>&1; rc=$?; say "-- exit $rc"; return $rc; }
[ -s "$R" ] && mv "$R" "$R.prev"
: > "$R"; chown "$(stat -f %u:%g "$D")" "$R"
say "$(date) $(uname -r)"
run timeout 10 "$D/xi_dump"
if loaded xdrm_intel; then unload || { say "FAILED: an earlier xdrm_intel is in use"; exit 1; }; fi
loaded xdrm || run kldload "$D/xdrm.ko" || { say "FAILED: kldload xdrm"; exit 1; }
kenv -q -u hw.xdrm_intel.panel_off > /dev/null 2>&1
kenv -q -u hw.xdrm_intel.gt > /dev/null 2>&1
kenv -q -u hw.xdrm_intel.psr > /dev/null 2>&1
kenv -q -u hw.xdrm_intel.dc > /dev/null 2>&1
[ "${2:-}" = paneloff ] && run kenv hw.xdrm_intel.panel_off=1
[ "${2:-}" = nopsr ] && run kenv hw.xdrm_intel.psr=0
[ "${2:-}" = nodc ] && run kenv hw.xdrm_intel.dc=0
[ "${2:-}" = dc5 ] && run kenv hw.xdrm_intel.dc=5
[ "${1:-}" = gpu ] && run kenv hw.xdrm_intel.gt=1
case "${1:-}" in vk|desktop) VK=1 ;; *) VK= ;; esac
[ -n "$VK" ] && run kenv hw.xdrm_intel.gt=1
[ "${1:-}" = gpuhang ] && run kenv hw.xdrm_intel.gt=2
run kldload "$D/xdrm_intel.ko" || { say "FAILED: kldload xdrm_intel"; exit 1; }
sleep 1
if [ ! -c /dev/dri/card0 ]; then
	say "FAILED: the driver did not take the screen. It said:"
	said | tee -a "$R"
	unload
	exit 1
fi
echo "Colour bars on the laptop's screen now, for 16 seconds, then 3 still..."
(sleep 5; timeout 5 "$D/xi_dump" > "$D/during.txt" 2>&1; sync) &
run timeout -k 5 40 "$D/xdrm_try" --show 10; OK=$?
say "underruns: $(sysctl -n dev.drmn.0.underruns 2>/dev/null)"
say "psr: $(sysctl -n dev.drmn.0.psr 2>/dev/null)"
say "dc: $(sysctl -n dev.drmn.0.dc 2>/dev/null)"
sleep 1
wait
say "== the display while the bars showed"; cat "$D/during.txt" >> "$R"
if [ -n "$VK" ]; then
	run ls -lL /dev/dri
	run sysctl hw.dri
	echo "Vulkan..."
	run timeout -k 5 60 "$D/vk_try" || OK=1
fi
say "== interrupts"; vmstat -i | grep -iE 'drmn|vgapci' >> "$R"
say "== kernel messages"
said >> "$R"
case "${1:-}" in
keep) ;;
desktop) [ $OK = 0 ] || run unload ;;	# not on that
*) run unload ;;
esac
sync
[ $OK = 0 ] && say "PASSED" || say "FAILED"
grep -E 'flips in|^underruns|^psr|^dc|DMC|deep sleep|after a still|memory latencies|self refresh|^pipe|takeover|GPU |no 3D|interrupt|GPU clock|^device:|: right|: WRONG|^FAILED:|VULKAN' "$R"
echo "Details: $R"
