#!/bin/sh
# Run the xdrm VM test (root: bhyve). A fresh copy of the 15.1 image boots
# with a UEFI framebuffer; the guest loads xdrm + xdrm_fb, shows the test
# pattern, unloads, does it again with the console drawn through the driver
# (hw.xdrm.fbcon), and crashes on purpose. Serial log + screenshots land in
# $VM/run/. Needs: pkg install edk2-bhyve. Takes about 2 minutes.
#   sudo sh kernel/xdrm/vmtest/run.sh
# "run.sh desktop" boots the whole FreeBSD-X desktop on xdrm_fb instead (after
# prepare-desktop.sh); its results land in $VM/run-desktop/.
set -u
MODE=${1:-}
X=$(cd "$(dirname "$0")/.." && pwd)
VM=${XDRM_VM_DIR:-/home/wheel/vm/xdrm}
IMG=$VM/FreeBSD-15.1-RELEASE-amd64-BASIC-CLOUDINIT-ufs.raw
FW=/usr/local/share/uefi-firmware/BHYVE_UEFI.fd
NAME=xdrmtest
OUT=$VM/run
CIDATA=$VM/cidata.iso
MEM=1G CPUS=2
if [ "$MODE" = desktop ]; then
    OUT=$VM/run-desktop CIDATA=$VM/cidata-desktop.iso MEM=2560M CPUS=4
fi
VNC=127.0.0.1:5977

[ "$(id -u)" -eq 0 ] || { echo "run as root: sudo sh $0" >&2; exit 1; }
# Everything also goes to $VM/run.log, readable without root.
LOG=$OUT.log
if [ -z "${XDRM_VM_LOGGING:-}" ]; then
    : > "$LOG"; chown "$(stat -f %u "$VM")" "$LOG"
    XDRM_VM_LOGGING=1 sh "$0" "$@" 2>&1 | tee -a "$LOG"
    exit 0
fi
echo "=> $(date), $(uname -r)"
[ -f "$FW" ] || { echo "missing $FW: pkg install edk2-bhyve" >&2; exit 1; }
[ -f "$IMG" ] && [ -f "$CIDATA" ] || { echo "run prepare.sh (or prepare-desktop.sh) first" >&2; exit 1; }
kldstat -q -m vmm || kldload vmm || { echo "kldload vmm failed" >&2; exit 1; }

rm -rf "$OUT"; mkdir -p "$OUT"
echo "=> fresh disk"
cp "$IMG" "$OUT/disk.raw"
DESKTOP=
if [ "$MODE" = desktop ]; then
    cp "$VM/desktop.img" "$OUT/desktop.raw"
    DESKTOP="-s 5,virtio-blk,$OUT/desktop.raw"
fi
bhyvectl --destroy --vm=$NAME 2>/dev/null

echo "=> booting (log: $OUT/serial.log)"
bhyve -c $CPUS -m $MEM -H -w -A \
    -s 0,hostbridge \
    -s 3,ahci-cd,"$CIDATA" \
    -s 4,virtio-blk,"$OUT/disk.raw" $DESKTOP \
    -s 29,fbuf,tcp=$VNC,w=1024,h=768 \
    -s 30,xhci,tablet \
    -s 31,lpc -l com1,stdio -l bootrom,$FW \
    $NAME > "$OUT/serial.log" 2>&1 < /dev/null &
BHYVE=$!

snap() { python3 "$X/vmtest/vncsnap.py" $VNC "$OUT/$1.png" 2>>"$OUT/snap.err" && echo "   screenshot $1.png"; }
wait_for() {	# marker, timeout in seconds
    i=0
    while [ $i -lt $2 ]; do
        grep -q "XDRM-VM: $1" "$OUT/serial.log" 2>/dev/null && return 0
        kill -0 $BHYVE 2>/dev/null || return 1
        sleep 1; i=$((i + 1))
    done
    return 1
}

if [ "$MODE" = desktop ]; then
    if wait_for begin 240; then
        wait_for "wait: desktop" 150 && { sleep 2; snap 1-desktop; }
        wait_for "wait: apps" 60 && { sleep 2; snap 2-apps; }
        if wait_for "wait: input" 90; then
            # Move the pointer, click, and type: does input reach the desktop?
            python3 "$X/vmtest/vncinput.py" $VNC 203 346 2>>"$OUT/snap.err"
            sleep 2; snap 3-input
        fi
        wait_for "wait: away" 60 && { sleep 2; snap 4-away; }
        wait_for "wait: back" 60 && { sleep 2; snap 5-back; }
        wait_for "wait: console" 60 && { sleep 2; snap 6-console; }
        wait_for end 120
    else
        echo "guest never reached the test script"; snap 0-stuck
    fi
elif wait_for begin 240; then
    sleep 1; snap 1-console
    if wait_for show-start 60; then
        sleep 3; snap 2-pattern
        sleep 2; snap 3-pattern-later
    fi
    wait_for show-done 60 && { sleep 2; snap 4-after; }
    wait_for "wait: fbcon" 60 && { sleep 2; snap 5-fbcon; }
    wait_for "wait: fbcon-after" 90 && { sleep 2; snap 6-fbcon-after; }
    wait_for "wait: fbcon-gone" 60 && { sleep 2; snap 7-fbcon-gone; }
    if wait_for crash 60; then
        sleep 5; snap 8-crash
        grep -q "^panic: kdb_sysctl_panic\|panic: " "$OUT/serial.log" &&
            echo "   crashed, as asked" || echo "   no crash in the log"
        kill $BHYVE 2>/dev/null
    fi
else
    echo "guest never reached the test script"; snap 0-stuck
fi
i=0
while kill -0 $BHYVE 2>/dev/null && [ $i -lt 60 ]; do sleep 1; i=$((i + 1)); done
kill $BHYVE 2>/dev/null; sleep 1
bhyvectl --destroy --vm=$NAME 2>/dev/null
rm -f "$OUT/disk.raw" "$OUT/desktop.raw"
chown -R "$(stat -f %u "$VM")" "$OUT"

echo "=> results"
grep 'XDRM-VM:' "$OUT/serial.log" | tr -d '\r'
ls "$OUT"
