#!/bin/sh
# Does this machine wake from sleep (S3) at all? With no graphics driver, so
# the screen is likely to stay black even if it does. As root:
#   sleep.sh check      is everything ready? Changes nothing (no root needed)
#   sleep.sh rehearse   every device put to sleep and woken, but the power
#                       stays on: first, for what hangs there hangs in S3
#   sleep.sh now        asleep: wait 20 s or more, wake with the power button
#   sleep.sh timer      asleep, and woken by the clock's alarm a minute later:
#                       touch nothing (needs tools/rtc_wake.c, built, here)
#   sleep.sh keep       do not restart after all
# 3 minutes after waking it RESTARTS the machine, cleanly: with a black
# screen and no network there may be no other way to ask for that. Save your
# work first. Everything goes to sleep.txt here, saved before each step.
D=$(cd "$(dirname "$0")" && pwd)
R=$D/sleep.txt
KEEP=$D/.keep
MESSAGES=${SLEEP_MESSAGES:-/var/log/messages}
MODE=${1:-}
case "$MODE" in check|rehearse|now|timer|keep) ;;
*) echo "usage: sleep.sh check | rehearse | now | timer | keep"; exit 1 ;; esac
[ "$MODE" = check ] || [ "$(id -u)" = 0 ] || { echo "run as root"; exit 1; }
if [ "$MODE" = keep ]; then
	touch "$KEEP" && echo "it will not restart"
	exit
fi

ready() {
	ok=0
	for m in xdrm_radeon xdrm_intel xdrm_fb radeonkms i915kms amdgpu; do
		if kldstat -q -n $m.ko; then
			echo "$m is loaded: this test is without it"; ok=1
		fi
	done
	if pgrep -q freebsdx; then echo "the desktop runs: stop it first"; ok=1; fi
	# (The file outlives a forced power-off, and the number may be another's.)
	if [ -s "$D/.running" ] && ps -o command= -p "$(cat "$D/.running")" 2>/dev/null |
	    grep -q 'sleep\.sh'; then
		echo "a test is already running"; ok=1
	fi
	case " $(sysctl -n hw.acpi.supported_sleep_state) " in
	*" S3 "*) ;;
	*) echo "the machine offers no S3"; ok=1 ;;
	esac
	if [ ! -x "$D/rtc_wake" ]; then
		echo "no rtc_wake here: timer will not work"
		[ "$MODE" != timer ] || ok=1
	fi
	return $ok
}
if [ -z "${SLEEP_CHILD:-}" ]; then
	ready || exit 1
	if [ "$MODE" = check ]; then echo "ready"; exit 0; fi
	rm -f "$KEEP"
	[ -s "$R" ] && mv "$R" "$R.prev"
	: > "$R"; chown "$(stat -f %u:%g "$D")" "$R"
	# In the background: a dropped ssh session must not end it.
	SLEEP_CHILD=1 daemon -f -p "$D/.running" sh "$D/$(basename "$0")" "$MODE" || exit 1
	if [ "$MODE" = timer ]; then
		echo "In about 15 s it sleeps, and a minute later it should wake by itself."
		echo "Touch nothing; watch and listen for it starting up again."
	elif [ "$MODE" = now ]; then
		echo "In about 10 s it sleeps. Wait 20 s, press the power button ONCE, briefly."
	else
		echo "In about 10 s the rehearsal starts; it takes a few seconds."
	fi
	echo "The screen may stay black. 3 minutes after waking it restarts by itself"
	echo "(sleep.sh keep stops that). Black for 6 minutes: hold the power button."
	echo "Then read $R"
	exit 0
fi

say() { echo "$*" >> "$R"; sync; }
run() { say "== $*"; "$@" >> "$R" 2>&1; rc=$?; say "-- exit $rc"; return $rc; }
resumes() { n=$(grep -c 'acpi.*resumed at' "$MESSAGES" 2>/dev/null); echo "${n:-0}"; }
# What we change, as it was. All of it is forgotten by a restart, too.
BUTTON=$(sysctl -n hw.acpi.power_button_state)
BOUNCE=$(sysctl -n debug.acpi.suspend_bounce)
VERBOSE=$(sysctl -n hw.acpi.verbose)
back() {
	sysctl "debug.acpi.suspend_bounce=$BOUNCE" "hw.acpi.verbose=$VERBOSE" \
	    "hw.acpi.power_button_state=$BUTTON" >> "$R" 2>&1
}
trap 'back; [ "$MODE" != timer ] || "$D/rtc_wake" off; rm -f "$D/.running"' EXIT
trap 'exit 1' INT TERM HUP

say "$(date) $(uname -r) $(kenv -q smbios.system.product) $MODE"
run sysctl hw.acpi.supported_sleep_state hw.acpi.suspend_state hw.acpi.reset_video
run ifconfig -l
dmesg > "$D/.before"
was=$(resumes)

[ "$MODE" = rehearse ] && B=1 || B=0
# A second press of the button must not switch it off.
run sysctl hw.acpi.verbose=1 hw.acpi.power_button_state=NONE
run sysctl debug.acpi.suspend_bounce=$B
if [ "$(sysctl -n debug.acpi.suspend_bounce)" != $B ]; then
	say "RESULT: not tried, the rehearsal setting could not be set"; exit 1
fi
sleep "${SLEEP_FIRST:-5}"
if [ "$MODE" = timer ]; then
	run timeout 20 "$D/rtc_wake" test || {
		say "RESULT: not tried, the alarm does not work even awake"; exit 1; }
	# The sleep itself takes some 8 s to begin.
	run timeout 20 "$D/rtc_wake" 70 || {
		say "RESULT: not tried, the alarm could not be set"; exit 1; }
elif [ -x "$D/rtc_wake" ]; then
	run timeout 20 "$D/rtc_wake" show
fi
say "== $(date +%T) going to sleep. If nothing follows this line, it did not come back"
last=$(date +%s)
if ! run acpiconf -s 3; then
	say "RESULT: refused, it never slept"; exit 1
fi
# Back: the wall clock has jumped, or rc.resume has said so.
i=0; slept=0; woke=
while [ $i -lt "${SLEEP_WAIT:-90}" ]; do
	now=$(date +%s)
	[ $((now - last)) -gt 8 ] && { slept=$((now - last)); woke=1; break; }
	[ "$(resumes)" -gt "$was" ] && { woke=1; break; }
	last=$now; i=$((i + 1))
	sleep 1
done
say "== $(date +%T) running again"
dmesg > "$D/.after"
say "== kernel messages since"
diff "$D/.before" "$D/.after" | sed -n 's/^> //p' >> "$R"; sync
rm -f "$D/.before" "$D/.after"
if [ -z "$woke" ]; then
	say "RESULT: it did not sleep"; exit 1
elif [ "$MODE" = rehearse ]; then
	say "RESULT: the rehearsal came back"
elif [ $slept -gt 0 ]; then
	say "RESULT: it woke, after about $slept s"
else
	say "RESULT: it came back, but the clock shows no time asleep"
fi

sleep "${SLEEP_SETTLE:-20}"		# Wi-Fi takes a while
say "== disk"
dd if=/dev/random of="$D/.disk" bs=1m count=8 2>> "$R" && sync && rm -f "$D/.disk" &&
    say "disk: writes" || say "disk: FAILED"
run ifconfig -a
gw=$(route -n get default 2>/dev/null | awk '/gateway/ { print $2 }')
if [ -n "$gw" ] && ping -c 3 -t 10 "$gw" > /dev/null 2>&1; then
	say "network: works"
else
	say "network: does not"
fi
run usbconfig
# Now a brief press of the power button shuts down cleanly again.
back
# The card last: reading one that was not set up again could hang.
run pciconf -lbc vgapci0
if [ -x "$D/xr_dump" ]; then
	say "== reading the graphics card. If nothing follows, that hung it"
	run timeout 10 "$D/xr_dump"
fi
say "== restarting in 3 minutes, unless told to keep going"
i=0
while [ $i -lt "${SLEEP_RESTART:-180}" ]; do
	if [ -f "$KEEP" ]; then rm -f "$KEEP"; say "kept running, as asked"; exit 0; fi
	sleep 1; i=$((i + 1))
done
say "== $(date +%T) restarting"
shutdown -r now >> "$R" 2>&1
