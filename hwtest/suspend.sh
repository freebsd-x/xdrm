#!/bin/sh
# Suspend to RAM (S3) and back, after a test boot (arm.sh). As root:
#   suspend.sh bare   no graphics driver at all: does the firmware light the
#                     screen again on its own, does the GGTT survive?
#   suspend.sh        xdrm_intel on the console (this build, loaded afresh):
#                     bars, suspend, wake it, then the screen, bars and Vulkan
#   suspend.sh load   load this build as the suspend needs (panel_off=1,
#                     gt=1) and leave it, for a desktop (start it, then:)
#   suspend.sh now    suspend and back with the desktop running (only with
#                     the driver suspend.sh load loaded: an older one has no
#                     resume)
# Wake the machine with the power button. It runs on in the background, so
# an ssh session may drop meanwhile: everything goes to suspend.txt here,
# saved before the machine sleeps.
D=$(cd "$(dirname "$0")" && pwd)
R=$D/suspend.txt
[ "$(id -u)" = 0 ] || { echo "run as root"; exit 1; }
loaded() { kldstat -q -n "$1"; }
MODE=${1:-console}
case "$MODE" in bare|console|load|now) ;; *) echo "bare, load, now or nothing"; exit 1 ;; esac
for m in i915kms amdgpu radeonkms; do
	if loaded $m; then
		echo "$m is loaded: this needs a test boot (arm.sh, then reboot)."
		exit 1
	fi
done
if [ "$MODE" = bare ] && loaded xdrm_intel; then
	echo "xdrm_intel is loaded: bare is without it (reboot, then bare first)."
	exit 1
fi

# This build, afresh (an older one has no resume); its kldstat id noted.
ID=$D/.loaded-id
load() {
	rm -f "$ID"
	if loaded xdrm_intel; then kldunload xdrm_intel || return 1; fi
	if loaded xdrm; then kldunload xdrm || return 1; fi
	kldload "$D/xdrm.ko" || return 1
	kenv hw.xdrm_intel.panel_off=1 > /dev/null
	kenv hw.xdrm_intel.gt=1 > /dev/null
	kldload "$D/xdrm_intel.ko" || return 1
	sleep 1
	[ -c /dev/dri/card0 ] || return 1
	kldstat -q -n xdrm_intel && kldstat -n xdrm_intel | awk 'NR == 2 { print $1 }' > "$ID"
}
ours() { [ -s "$ID" ] && [ "$(kldstat -n xdrm_intel 2>/dev/null | awk 'NR == 2 { print $1 }')" = "$(cat "$ID")" ]; }
if [ "$MODE" = load ]; then
	load && echo "loaded: start the desktop, then suspend.sh now" ||
	    { echo "FAILED (in use? stop the desktop first): see dmesg"; exit 1; }
	exit 0
fi
if [ "$MODE" = now ] && ! ours; then
	echo "the driver loaded is not the one suspend.sh load loaded: run that first"
	exit 1
fi
if [ "$MODE" = now ] && ! pgrep -q freebsdx; then
	echo "the desktop isn't running: start it first (now tests the desktop)"
	exit 1
fi
if [ "$MODE" = console ] && pgrep -q freebsdx; then
	echo "the desktop runs: stop it first (or use load + now)"
	exit 1
fi

# The rest goes on in the background: a dropped ssh session must not end it.
if [ -z "${XI_SUSPEND_CHILD:-}" ]; then
	[ -s "$R" ] && mv "$R" "$R.prev"
	: > "$R"; chown "$(stat -f %u:%g "$D")" "$R"
	XI_SUSPEND_CHILD=1 daemon -f sh "$0" "$MODE"
	echo "Running in the background. In ~10 s the machine sleeps: wake it"
	echo "with the power button, wait ~30 s, then read $R"
	exit 0
fi

say() { echo "$*" >> "$R"; sync; }
# How often the desktop has come back to its VT, from its log: fbx-startx
# keeps it in the state folder; scripts/startx kept it in the source tree's
# logs/.
LOG=/home/wheel/.local/state/freebsdx/freebsdx.log
[ -f "$LOG" ] || LOG=/home/wheel/freebsd-x/logs/freebsdx.log
backs() { grep -c 'back on our VT' "$LOG" 2>/dev/null || echo 0; }
run() { say "== $*"; "$@" >> "$R" 2>&1; rc=$?; say "-- exit $rc"; return $rc; }
said() { dmesg | grep -E '^(drmn|xdrm|vgapci)|suspend|resume|wakeup|acpi.*sleep' | tail -60; }
say "$(date) $(uname -r) mode $MODE"
if [ "$MODE" = console ]; then
	say "== loading this build of xdrm_intel (panel_off=1, gt=1)"
	load || { say "FAILED: it did not load"; said >> "$R"; exit 1; }
fi
if loaded xdrm_intel; then
	say "panel_off=$(kenv -q hw.xdrm_intel.panel_off) gt=$(kenv -q hw.xdrm_intel.gt)"
	[ "$(kenv -q hw.xdrm_intel.panel_off)" = 1 ] ||
	    say "NOTE: without panel_off=1 the driver refuses to suspend"
fi
say "== before"
timeout 10 "$D/xi_dump" >> "$R" 2>&1; sync
if [ "$MODE" = console ]; then
	run timeout -k 5 20 "$D/xdrm_try" --show 3
fi
say "== suspending (wake it with the power button)"
sync; sleep 2
run acpiconf -s 3
# Back when the wall clock jumps: the time asleep. (Two minutes awake
# without one: it did not sleep.)
i=0; last=$(date +%s); slept=0
while [ $i -lt 120 ]; do
	sleep 1
	now=$(date +%s)
	if [ $((now - last)) -gt 5 ]; then slept=$((now - last)); break; fi
	last=$now; i=$((i + 1))
done
if [ $slept -gt 0 ]; then say "== back after ${slept} s asleep"; else say "== it did not sleep"; fi
sleep 5		# what wakes after us, too
say "== after ($(date +%T); desktop came back $(backs) times)"
timeout 10 "$D/xi_dump" >> "$R" 2>&1; sync
if loaded xdrm_intel; then
	say "underruns: $(sysctl -n dev.drmn.0.underruns 2>/dev/null)"
	say "psr: $(sysctl -n dev.drmn.0.psr 2>/dev/null)"
	say "dc: $(sysctl -n dev.drmn.0.dc 2>/dev/null)"
	say "gpu: $(sysctl -n dev.drmn.0.gpu_status 2>/dev/null)"
fi
if [ "$MODE" = now ]; then
	# Has the desktop's repaint reached the plane by now? (Its own log
	# says when it came back to its VT: compare the times.)
	sleep 10
	say "== 15 s after ($(date +%T); desktop came back $(backs) times)"
	timeout 10 "$D/xi_dump" 2>&1 | grep -E 'plane ctl|takeover|^psr|^dc' >> "$R"
	say "psr: $(sysctl -n dev.drmn.0.psr 2>/dev/null)"
fi
if [ "$MODE" = console ]; then
	run timeout -k 5 20 "$D/xdrm_try" --show 5 && OK=1 || OK=
	run timeout -k 5 60 "$D/vk_try" || OK=
fi
say "== kernel messages"
said >> "$R"
sync
grep -E '^== back|did not sleep|resume:|suspend:|did not come back|no 3D|^underruns|^psr|^dc|^gpu|ggtt|^pipe|takeover|: right|: WRONG|VULKAN|FAILED' "$R" > "$R.summary"
cat "$R.summary" >> "$R"; rm -f "$R.summary"
say "done"
