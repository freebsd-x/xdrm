#!/bin/sh
# Prepare the xdrm VM test (no root needed): build the modules and xdrm_try,
# pack them with the guest script into cidata.iso, unpack the VM image once.
#   sh kernel/xdrm/vmtest/prepare.sh      then:  sudo sh kernel/xdrm/vmtest/run.sh
set -eu
X=$(cd "$(dirname "$0")/.." && pwd)
VM=${XDRM_VM_DIR:-$HOME/vm/xdrm}
IMG=FreeBSD-15.1-RELEASE-amd64-BASIC-CLOUDINIT-ufs.raw
OBJ=$VM/obj
mkdir -p "$VM/cidata" "$OBJ"

echo "=> modules"
(cd "$X" && MAKEOBJDIRPREFIX=$OBJ make obj >/dev/null && MAKEOBJDIRPREFIX=$OBJ make >/dev/null)
cp "$OBJ$X/modules/xdrm/xdrm.ko" "$OBJ$X/modules/xdrm_fb/xdrm_fb.ko" "$VM/cidata/"
echo "=> xdrm_try"
cc -O2 -Wall -Werror $(pkg-config --cflags libdrm) "$X/tools/xdrm_try.c" \
    -o "$VM/cidata/xdrm_try" $(pkg-config --libs libdrm)
cp /usr/local/lib/libdrm.so.2 "$VM/cidata/"
cp "$X/vmtest/user-data" "$X/vmtest/meta-data" "$VM/cidata/"
echo "=> cidata.iso"
makefs -t cd9660 -o rockridge -o label=CIDATA "$VM/cidata.iso" "$VM/cidata"

if [ ! -f "$VM/$IMG" ]; then
    echo "=> unpacking $IMG.xz"
    xz -dk "$VM/$IMG.xz"
fi
ls -lh "$VM/cidata.iso" "$VM/$IMG"
echo "ready: sudo sh $X/vmtest/run.sh"
