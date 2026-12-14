# xdrm ioctl fuzzing

`xdrm_fuzz.c` is a libFuzzer harness (ASan + UBSan) for the ioctl interface:
each input runs a series of ioctls on a fresh simulated Intel device (the GPU
simulator the unit tests use), as the master or as a render node, then
destroys the device and checks that every allocation was freed.

    sh kernel/xdrm/tests/fuzz/run-fuzz.sh                 # 10 minutes
    sh kernel/xdrm/tests/fuzz/run-fuzz.sh -max_total_time=3600 -timeout=10 \
        -max_len=4096 /tmp/xdrm-fuzz.$(id -u)/corpus
    XDRM_FUZZ_BUILD_ONLY=1 sh kernel/xdrm/tests/fuzz/run-fuzz.sh

It builds in `/tmp/xdrm-fuzz.<uid>` (or `$XDRM_FUZZ_DIR`); crash, leak and
timeout inputs are written there, and passing one as the only argument
replays it.

The core is built with `XDRM_FUZZ`: a user pointer inside an ioctl struct is
then an offset into the input's "arena" bytes, and anything outside them
faults as `copyin(9)` would (`os/user/xdrm_user.c`). Only the userland test
build uses this; the kernel module never defines `XDRM_FUZZ`.

Input layout: the top of `xdrm_fuzz.c`.
