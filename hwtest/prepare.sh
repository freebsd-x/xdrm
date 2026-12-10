#!/bin/sh
# Build what run.sh needs into ~/vm/xdrm/hw (no root).
set -eu
X=$(cd "$(dirname "$0")/.." && pwd)
D=${XDRM_HW_DIR:-$HOME/vm/xdrm/hw}
O=$D/obj
mkdir -p "$O"
MAKEOBJDIRPREFIX=$O make -s -C "$X" obj
MAKEOBJDIRPREFIX=$O make -s -C "$X" > "$D/build.log" 2>&1 || { tail -20 "$D/build.log"; exit 1; }
for m in xdrm xdrm_intel; do
	cp "$O$X/modules/$m/$m.ko" "$D/"
done
cc -O2 -Wall -o "$D/xdrm_try" "$X/tools/xdrm_try.c" $(pkg-config --cflags --libs libdrm)
cc -O2 -Wall -I"$X/drivers/intel" -o "$D/xi_dump" "$X/tools/xi_dump.c" "$X/drivers/intel/xi_readout.c"
cp "$X/hwtest/run.sh" "$D/run.sh"
ls -l "$D"
