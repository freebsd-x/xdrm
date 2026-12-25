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
cc -O2 -Wall -I"$X/drivers/intel" -o "$D/xi_dump" "$X/tools/xi_dump.c" "$X/drivers/intel/xi_readout.c" "$X/drivers/intel/xi_vbt.c"
glslangValidator -V --vn vk_try_comp -o "$O/vk_try.h" "$X/tools/vk_try.comp" > /dev/null
cc -O2 -Wall -I"$O" -I/usr/local/include -o "$D/vk_try" "$X/tools/vk_try.c" -L/usr/local/lib -lvulkan
cp "$X/hwtest/run.sh" "$D/run.sh" && chmod 755 "$D/run.sh"
cp "$X/hwtest/suspend.sh" "$D/suspend.sh" && chmod 755 "$D/suspend.sh"
ls -l "$D"
