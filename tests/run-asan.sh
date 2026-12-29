#!/bin/sh
# Run the xdrm libdrm tests under AddressSanitizer + UBSan.
#
# The core and the harness go into a shared library: ASan's own read()/
# ioctl() interceptors then forward to the harness (the next definition
# after the executable) instead of clashing with it, and the shared ASan
# runtime (which crashes at startup on FreeBSD 15) is not needed.
#   sh kernel/xdrm/tests/run-asan.sh [gtest args]
set -e
X=$(cd "$(dirname "$0")/.." && pwd)
O=${XDRM_ASAN_DIR:-/tmp/xdrm-asan.$(id -u)}
mkdir -p "$O"
S="-fsanitize=address,undefined -fno-sanitize=vptr -fno-omit-frame-pointer -fno-sanitize-recover=undefined -g"
objs=""
for f in "$X"/core/*.c "$X"/drivers/fb/xdrm_fbdrv.c "$X"/drivers/intel/xi_readout.c "$X"/drivers/intel/xi_drv.c "$X"/drivers/intel/xi_aux.c "$X"/drivers/intel/xi_link.c "$X"/drivers/intel/xi_vbt.c "$X"/drivers/intel/xi_ports.c "$X"/drivers/intel/xi_pll.c "$X"/drivers/intel/xi_hdmi.c "$X"/drivers/intel/xi_plane.c "$X"/drivers/intel/xi_mon.c "$X"/drivers/intel/xi_wm.c "$X"/drivers/intel/xi_dmc.c "$X"/drivers/intel/xi_gt.c "$X"/drivers/intel/xi_vm.c "$X"/drivers/intel/xi_golden.c "$X"/drivers/intel/xi_gem.c "$X"/tests/xi_sim.c "$X"/tests/xi_gpu_sim.c "$X"/drivers/radeon/xr_readout.c "$X"/drivers/radeon/xr_atom.c "$X"/drivers/radeon/xr_exec.c "$X"/drivers/radeon/xr_wake.c "$X"/drivers/radeon/xr_drv.c "$X"/drivers/radeon/xr_cp.c "$X"/drivers/radeon/xr_gart.c "$X"/drivers/radeon/xr_gt.c "$X"/drivers/radeon/xr_mem.c "$X"/drivers/radeon/xr_cs.c "$X"/drivers/radeon/xr_dma.c "$X"/drivers/radeon/xr_gem.c "$X"/tests/xr_sim.c "$X"/tests/xr_gem_sim.c "$X"/os/user/xdrm_user.c "$X"/tests/xdrm_harness.c; do
	o="$O/$(basename "$f" .c).o"
	case $f in	# (whole page tables and buffers, word by word)
	*/xr_cp.c|*/xr_gart.c|*/xr_gt.c|*/xr_mem.c|*/xr_cs.c|*/xr_dma.c) opt=-O2 ;;
	*) opt= ;;
	esac
	cc -std=c11 -D_DEFAULT_SOURCE -fPIC $opt $S -Wall -Werror -I"$X/include" -I"$X/contrib" -I"$X/os/user" -I"$X/core" -c "$f" -o "$o"
	objs="$objs $o"
done
cc -shared -o "$O/libxdrmtest.so" $objs -lpthread
for t in xdrm_dp_test xdrm_libdrm_test xi_drv_test xi_gt_test xi_gem_test xi_sync_test xi_dmc_test xr_drv_test; do
	c++ -std=c++17 $S $(pkg-config --cflags libdrm gtest) -I"$X/include" -I"$X/contrib" -I"$X/os/user" -c "$X/tests/$t.cc" -o "$O/$t.o"
	c++ $S -o "$O/$t" "$O/$t.o" -L"$O" -Wl,-rpath,"$O" -lxdrmtest $(pkg-config --libs libdrm gtest_main) -lpthread
	"$O/$t" "$@"
done
# xdrm_radeon's readout needs nothing of the above.
cc -std=c11 $S -Wall -Wextra -Werror -I"$X/drivers/radeon" -c "$X/drivers/radeon/xr_readout.c" -o "$O/xr_readout.o"
c++ -std=c++17 $S $(pkg-config --cflags gtest) -I"$X/drivers/radeon" -o "$O/xr_readout_test" "$X/tests/xr_readout_test.cc" "$O/xr_readout.o" $(pkg-config --libs gtest_main) -lpthread
"$O/xr_readout_test" "$@"
# Nor does the try of its copy engine, on a card of its own.
cc -std=c11 $S -Wall -Wextra -Werror -I"$X/drivers/radeon" -c "$X/drivers/radeon/xr_engine.c" -o "$O/xr_engine.o"
c++ -std=c++17 $S $(pkg-config --cflags gtest) -I"$X/drivers/radeon" -o "$O/xr_engine_test" "$X/tests/xr_engine_test.cc" "$O/xr_engine.o" $(pkg-config --libs gtest_main) -lpthread
"$O/xr_engine_test" "$@"
cc -std=c11 -O2 $S -Wall -Wextra -Werror -I"$X/drivers/radeon" -c "$X/drivers/radeon/xr_cp.c" -o "$O/xr_cp.o"
c++ -std=c++17 -O2 $S $(pkg-config --cflags gtest) -I"$X/drivers/radeon" -o "$O/xr_cp_test" "$X/tests/xr_cp_test.cc" "$O/xr_cp.o" $(pkg-config --libs gtest_main) -lpthread
"$O/xr_cp_test" "$@"
# Nor that of its page table, which starts the same processor.
cc -std=c11 -O2 $S -Wall -Wextra -Werror -I"$X/drivers/radeon" -c "$X/drivers/radeon/xr_gart.c" -o "$O/xr_gart.o"
c++ -std=c++17 -O2 $S $(pkg-config --cflags gtest) -I"$X/drivers/radeon" -o "$O/xr_gart_test" "$X/tests/xr_gart_test.cc" "$O/xr_gart.o" "$O/xr_cp.o" $(pkg-config --libs gtest_main) -lpthread
"$O/xr_gart_test" "$@"
# Nor the 3D engine as the driver has it on, on both of these.
cc -std=c11 -O2 $S -Wall -Wextra -Werror -I"$X/drivers/radeon" -c "$X/drivers/radeon/xr_gt.c" -o "$O/xr_gt.o"
c++ -std=c++17 -O2 $S $(pkg-config --cflags gtest) -I"$X/drivers/radeon" -o "$O/xr_gt_test" "$X/tests/xr_gt_test.cc" "$O/xr_gt.o" "$O/xr_gart.o" "$O/xr_cp.o" $(pkg-config --libs gtest_main) -lpthread
"$O/xr_gt_test" "$@"
# Nor where its buffers are.
cc -std=c11 -O2 $S -Wall -Wextra -Werror -I"$X/drivers/radeon" -c "$X/drivers/radeon/xr_mem.c" -o "$O/xr_mem.o"
c++ -std=c++17 -O2 $S $(pkg-config --cflags gtest) -I"$X/drivers/radeon" -o "$O/xr_mem_test" "$X/tests/xr_mem_test.cc" "$O/xr_mem.o" "$O/xr_gt.o" "$O/xr_gart.o" "$O/xr_cp.o" $(pkg-config --libs gtest_main) -lpthread
"$O/xr_mem_test" "$@"
# The same as programs have them: with the core, and libdrm.
c++ -std=c++17 -O2 $S $(pkg-config --cflags libdrm gtest) -I"$X/drivers/radeon" -o "$O/xr_gem_test" "$X/tests/xr_gem_test.cc" -L"$O" -Wl,-rpath,"$O" -lxdrmtest $(pkg-config --libs libdrm gtest_main) -lpthread
"$O/xr_gem_test" "$@"
# And their commands: what looks through them, alone; then all of it.
cc -std=c11 -O2 $S -Wall -Wextra -Werror -I"$X/drivers/radeon" -c "$X/drivers/radeon/xr_cs.c" -o "$O/xr_cs_alone.o"
c++ -std=c++17 -O1 $S $(pkg-config --cflags gtest) -I"$X/drivers/radeon" -o "$O/xr_cs_test" "$X/tests/xr_cs_test.cc" "$O/xr_cs_alone.o" $(pkg-config --libs gtest_main) -lpthread
"$O/xr_cs_test" "$@"
# And their copies for the copy engine.
cc -std=c11 -O2 $S -Wall -Wextra -Werror -I"$X/drivers/radeon" -c "$X/drivers/radeon/xr_dma.c" -o "$O/xr_dma_alone.o"
c++ -std=c++17 -O1 $S $(pkg-config --cflags gtest) -I"$X/drivers/radeon" -o "$O/xr_dma_test" "$X/tests/xr_dma_test.cc" "$O/xr_dma_alone.o" $(pkg-config --libs gtest_main) -lpthread
"$O/xr_dma_test" "$@"
c++ -std=c++17 -O2 $S $(pkg-config --cflags libdrm gtest) -I"$X/drivers/radeon" -o "$O/xr_run_test" "$X/tests/xr_run_test.cc" -L"$O" -Wl,-rpath,"$O" -lxdrmtest $(pkg-config --libs libdrm gtest_main) -lpthread
"$O/xr_run_test" "$@"
# Nor does what it reads of the card's video BIOS.
cc -std=c11 $S -Wall -Wextra -Werror -I"$X/drivers/radeon" -c "$X/drivers/radeon/xr_atom.c" -o "$O/xr_atom.o"
c++ -std=c++17 $S $(pkg-config --cflags gtest) -I"$X/drivers/radeon" -o "$O/xr_atom_test" "$X/tests/xr_atom_test.cc" "$O/xr_atom.o" $(pkg-config --libs gtest_main) -lpthread
"$O/xr_atom_test" "$@"
cc -std=c11 $S -Wall -Wextra -Werror -I"$X/drivers/radeon" -c "$X/drivers/radeon/xr_exec.c" -o "$O/xr_exec.o"
c++ -std=c++17 $S $(pkg-config --cflags gtest) -I"$X/drivers/radeon" -o "$O/xr_exec_test" "$X/tests/xr_exec_test.cc" "$O/xr_exec.o" "$O/xr_atom.o" $(pkg-config --libs gtest_main) -lpthread
"$O/xr_exec_test" "$@"
# Nor does the firmware's list of monitor ports.
cc -std=c11 $S -Wall -Wextra -Werror -c "$X/drivers/intel/xi_vbt.c" -o "$O/xi_vbt.o"
c++ -std=c++17 $S $(pkg-config --cflags gtest) -o "$O/xi_vbt_test" "$X/tests/xi_vbt_test.cc" "$O/xi_vbt.o" $(pkg-config --libs gtest_main) -lpthread
"$O/xi_vbt_test" "$@"
c++ -std=c++17 $S -I"$X/include" -I"$X/contrib" -I"$X/os/user" $(pkg-config --cflags gtest) -o "$O/xi_pll_test" "$X/tests/xi_pll_test.cc" "$O/xi_pll.o" $(pkg-config --libs gtest_main) -lpthread
"$O/xi_pll_test" "$@"
c++ -std=c++17 $S -I"$X/include" -I"$X/contrib" -I"$X/os/user" $(pkg-config --cflags gtest) -o "$O/xi_hdmi_test" "$X/tests/xi_hdmi_test.cc" "$O/xi_hdmi.o" "$O/xi_pll.o" $(pkg-config --libs gtest_main) -lpthread
"$O/xi_hdmi_test" "$@"
# The installed Mesa's driver for the Radeon, on it and the made-up card
# (docs/radeon.md, step 12). Mesa is loaded into the test, so no sanitizers:
# what it needs is built once more without them.
if pkg-config --exists egl glesv2 && [ -e /usr/local/lib/dri/r600_dri.so ]; then
	M="$O/mesa"
	mkdir -p "$M"
	mobjs=""
	for f in "$X"/core/*.c "$X"/drivers/fb/xdrm_fbdrv.c "$X"/drivers/radeon/xr_readout.c "$X"/drivers/radeon/xr_atom.c "$X"/drivers/radeon/xr_exec.c "$X"/drivers/radeon/xr_wake.c "$X"/drivers/radeon/xr_drv.c "$X"/drivers/radeon/xr_cp.c "$X"/drivers/radeon/xr_gart.c "$X"/drivers/radeon/xr_gt.c "$X"/drivers/radeon/xr_mem.c "$X"/drivers/radeon/xr_cs.c "$X"/drivers/radeon/xr_dma.c "$X"/drivers/radeon/xr_gem.c "$X"/tests/xr_sim.c "$X"/tests/xr_gem_sim.c "$X"/os/user/xdrm_user.c "$X"/tests/xdrm_harness.c; do
		o="$M/$(basename "$f" .c).o"
		cc -std=c11 -D_DEFAULT_SOURCE -O2 -g -Wall -Werror -I"$X/include" -I"$X/contrib" -I"$X/os/user" -I"$X/core" -c "$f" -o "$o"
		mobjs="$mobjs $o"
	done
	# (The program that is run on the machine, as a part of the test.)
	cc -O1 -g -Wall -Dmain=radeon_gl_main $(pkg-config --cflags egl glesv2) -c "$X/hwtest/radeon-gl.c" -o "$M/radeon-gl.o"
	cc -O1 -g -Wall -Wno-missing-field-initializers -Dmain=radeon_vk_main -I/usr/local/include -c "$X/hwtest/radeon-vk.c" -o "$M/radeon-vk.o"
	cc -O1 -g -Wall -Dmain=radeon_desk_main $(pkg-config --cflags egl glesv2) -c "$X/hwtest/radeon-desk.c" -o "$M/radeon-desk.o"
	c++ -std=c++17 -O1 -g -Wall $(pkg-config --cflags libdrm gtest egl glesv2) -I"$X/drivers/radeon" -c "$X/tests/xr_mesa_test.cc" -o "$M/xr_mesa_test.o"
	c++ -rdynamic -o "$M/xr_mesa_test" "$M/xr_mesa_test.o" "$M/radeon-gl.o" "$M/radeon-desk.o" "$M/radeon-vk.o" $mobjs $(pkg-config --libs libdrm gtest_main egl glesv2) -lvulkan -lpthread
	"$M/xr_mesa_test" "$@"
else
	echo "xr_mesa_test: no Mesa with r600 here, not run"
fi
