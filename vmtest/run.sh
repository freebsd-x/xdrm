#!/bin/sh
# Run the xdrm VM test (root: bhyve). A fresh copy of the 15.1 image boots
# with a UEFI framebuffer; the guest loads xdrm + xdrm_fb, shows the test
# pattern, unloads and powers off. Serial log + screenshots land in
# $VM/run/. Needs: pkg install edk2-bhyve. Takes about 2 minutes.
#   sudo sh kernel/xdrm/vmtest/run.sh
set -u
X=$(cd "$(dirname "$0")/.." && pwd)
VM=${XDRM_VM_DIR:-/home/wheel/vm/xdrm}
IMG=$VM/FreeBSD-15.1-RELEASE-amd64-BASIC-CLOUDINIT-ufs.raw
FW=/usr/local/share/uefi-firmware/BHYVE_UEFI.fd
NAME=xdrmtest
OUT=$VM/run
VNC=127.0.0.1:5977

[ "$(id -u)" -eq 0 ] || { echo "run as root: sudo sh $0" >&2; exit 1; }
# Everything also goes to $VM/run.log, readable without root.
LOG=$VM/run.log
if [ -z "${XDRM_VM_LOGGING:-}" ]; then
    : > "$LOG"; chown "$(stat -f %u "$VM")" "$LOG"
    XDRM_VM_LOGGING=1 sh "$0" "$@" 2>&1 | tee -a "$LOG"
    exit 0
fi
echo "=> $(date), $(uname -r)"
[ -f "$FW" ] || { echo "missing $FW: pkg install edk2-bhyve" >&2; exit 1; }
[ -f "$IMG" ] && [ -f "$VM/cidata.iso" ] || { echo "run prepare.sh first" >&2; exit 1; }
kldstat -q -m vmm || kldload vmm || { echo "kldload vmm failed" >&2; exit 1; }

rm -rf "$OUT"; mkdir -p "$OUT"
echo "=> fresh disk"
cp "$IMG" "$OUT/disk.raw"
bhyvectl --destroy --vm=$NAME 2>/dev/null

echo "=> booting (log: $OUT/serial.log)"
bhyve -c 2 -m 1G -H -w -A \
    -s 0,hostbridge \
    -s 3,ahci-cd,"$VM/cidata.iso" \
    -s 4,virtio-blk,"$OUT/disk.raw" \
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

if wait_for begin 240; then
    sleep 1; snap 1-console
    if wait_for show-start 60; then
        sleep 3; snap 2-pattern
        sleep 2; snap 3-pattern-later
    fi
    wait_for show-done 60 && { sleep 2; snap 4-after; }
    wait_for end 120
else
    echo "guest never reached the test script"; snap 0-stuck
fi
i=0
while kill -0 $BHYVE 2>/dev/null && [ $i -lt 60 ]; do sleep 1; i=$((i + 1)); done
kill $BHYVE 2>/dev/null; sleep 1
bhyvectl --destroy --vm=$NAME 2>/dev/null
rm -f "$OUT/disk.raw"
chown -R "$(stat -f %u "$VM")" "$OUT"

echo "=> results"
grep 'XDRM-VM:' "$OUT/serial.log" | tr -d '\r'
ls "$OUT"
