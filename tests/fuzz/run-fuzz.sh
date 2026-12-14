#!/bin/sh
# Build and run the xdrm ioctl fuzzer (xdrm_fuzz.c) with libFuzzer + ASan +
# UBSan. The core, drivers, simulators and test harness go into a shared
# library, as in run-asan.sh (the harness's read()/ioctl() would clash with
# ASan's interceptors in the executable), built with XDRM_FUZZ: user
# addresses are offsets into the fuzzer's buffer (os/user/xdrm_user.c).
#   sh kernel/xdrm/tests/fuzz/run-fuzz.sh [libFuzzer args]
# Defaults: 10 minutes, corpus in $O/corpus. Crash inputs go to $O.
set -e
X=$(cd "$(dirname "$0")/../.." && pwd)
O=${XDRM_FUZZ_DIR:-/tmp/xdrm-fuzz.$(id -u)}
mkdir -p "$O/corpus"
S="-fsanitize=address,undefined -fno-sanitize=vptr -fno-omit-frame-pointer -fno-sanitize-recover=undefined -g -O1"
objs=""
for f in "$X"/core/*.c "$X"/drivers/fb/xdrm_fbdrv.c "$X"/drivers/intel/xi_readout.c "$X"/drivers/intel/xi_drv.c "$X"/drivers/intel/xi_aux.c "$X"/drivers/intel/xi_link.c "$X"/drivers/intel/xi_wm.c "$X"/drivers/intel/xi_dmc.c "$X"/drivers/intel/xi_gt.c "$X"/drivers/intel/xi_vm.c "$X"/drivers/intel/xi_golden.c "$X"/drivers/intel/xi_gem.c "$X"/tests/xi_sim.c "$X"/tests/xi_gpu_sim.c "$X"/os/user/xdrm_user.c "$X"/tests/xdrm_harness.c; do
	o="$O/$(basename "$f" .c).o"
	cc -std=c11 -D_DEFAULT_SOURCE -DXDRM_FUZZ -fPIC $S -fsanitize=fuzzer-no-link -Wall -Werror -I"$X/include" -I"$X/contrib" -I"$X/os/user" -I"$X/core" -c "$f" -o "$o"
	objs="$objs $o"
done
cc -shared -o "$O/libxdrmfuzz.so" $objs -lpthread
cc -std=c11 -D_DEFAULT_SOURCE $S -fsanitize=fuzzer -Wall -Werror -I"$X/include" -I"$X/contrib" -I"$X/os/user" -I"$X/tests" \
    -c "$X/tests/fuzz/xdrm_fuzz.c" -o "$O/xdrm_fuzz.o"
cc $S -fsanitize=fuzzer -o "$O/xdrm_fuzz" "$O/xdrm_fuzz.o" -L"$O" -Wl,-rpath,"$O" -lxdrmfuzz -lpthread
[ "${XDRM_FUZZ_BUILD_ONLY:-0}" = 1 ] && exit 0
cd "$O"
if [ $# -eq 0 ]; then
	set -- -max_total_time=600 -timeout=10 -max_len=4096 "$O/corpus"
fi
exec "$O/xdrm_fuzz" "$@"
