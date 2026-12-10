#!/bin/sh
# Prepare the whole-desktop VM test (no root needed). Needs a built compositor
# (default builddir/freebsdx) and the rest of the desktop in out/.
#   sh kernel/xdrm/vmtest/prepare-desktop.sh [path/to/freebsdx]
#   then:  sudo sh kernel/xdrm/vmtest/run.sh desktop
set -eu
X=$(cd "$(dirname "$0")/.." && pwd)
VM=${XDRM_VM_DIR:-$HOME/vm/xdrm}
COMPOSITOR=${1:-$X/../../builddir/freebsdx}

sh "$X/vmtest/prepare.sh"
echo "=> desktop"
python3 -I "$X/vmtest/pack-desktop.py" "$COMPOSITOR" "$VM/desktop"
makefs -t ffs -o version=2,label=FBXDESKTOP -b 25% -f 10% "$VM/desktop.img" "$VM/desktop"
rm -rf "$VM/desktop" "$VM/cidata-desktop"
mkdir "$VM/cidata-desktop"
cp "$VM/cidata/xdrm.ko" "$VM/cidata/xdrm_fb.ko" "$X/vmtest/meta-data" "$VM/cidata-desktop/"
cp "$X/vmtest/user-data-desktop" "$VM/cidata-desktop/user-data"
makefs -t cd9660 -o rockridge -o label=CIDATA "$VM/cidata-desktop.iso" "$VM/cidata-desktop"
ls -lh "$VM/desktop.img" "$VM/cidata-desktop.iso"
echo "ready: sudo sh $X/vmtest/run.sh desktop"
