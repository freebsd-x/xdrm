#!/bin/sh
# Build what radeon.sh needs into ~/vm/xdrm/radeon (no root; loads nothing).
set -eu
X=$(cd "$(dirname "$0")/.." && pwd)
D=${XDRM_RADEON_DIR:-$HOME/vm/xdrm/radeon}
O=$D/obj
mkdir -p "$O"
for m in xdrm xdrm_radeon xdrm_radeon_pages; do
	{ MAKEOBJDIRPREFIX=$O make -s -C "$X/modules/$m" obj &&
	    MAKEOBJDIRPREFIX=$O make -s -C "$X/modules/$m"; } > "$D/build-$m.log" 2>&1 ||
	    { tail -20 "$D/build-$m.log"; exit 1; }
	cp "$O$X/modules/$m/$m.ko" "$D/"
done
cc -O2 -Wall -o "$D/xdrm_try" "$X/tools/xdrm_try.c" $(pkg-config --cflags --libs libdrm)
cc -O2 -Wall -o "$D/xdrm_off" "$X/tools/xdrm_off.c" $(pkg-config --cflags --libs libdrm)
cc -O2 -Wall -I"$X/drivers/radeon" -o "$D/xr_dump" "$X/tools/xr_dump.c" "$X/drivers/radeon/xr_readout.c"
cc -O2 -Wall -I"$X/drivers/radeon" -o "$D/xr_rom" "$X/tools/xr_rom.c" "$X/drivers/radeon/xr_atom.c" "$X/drivers/radeon/xr_readout.c"
cc -O2 -Wall -I"$X/drivers/radeon" -o "$D/xr_engine" "$X/tools/xr_engine.c" "$X/drivers/radeon/xr_engine.c" "$X/drivers/radeon/xr_cp.c" "$X/drivers/radeon/xr_gart.c" "$X/drivers/radeon/xr_readout.c"
install -m 755 "$X/hwtest/radeon-engine.sh" "$X/hwtest/radeon-cp.sh" "$X/hwtest/radeon-gart.sh" "$D/"
install -m 755 "$X/hwtest/radeon.sh" "$X/hwtest/radeon-default.sh" "$X/hwtest/rc-xdrm_radeon" "$D/"
ls -l "$D"
