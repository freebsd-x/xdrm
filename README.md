# xdrm

FreeBSD-X's DRM framework: a native FreeBSD kernel implementation of the
Linux DRM/KMS interface, plus drivers on top of it.

- **Same userspace ABI as Linux.** `/dev/dri/cardN`, the DRM ioctls, events,
  dumb buffers, atomic modesetting: libdrm, Mesa and our compositor work
  unchanged. The ioctl headers in `contrib/drm/` are Linux's (MIT).
- **Native FreeBSD.** No Linux compatibility layer: the core is written
  against a small OS interface (`include/xdrm/xdrm_os.h`) implemented with
  FreeBSD kernel primitives (`os/freebsd`). The same core also builds in
  userspace (`os/user`) and is tested there with real libdrm.

Drivers:

| driver    | hardware                                        | status |
|-----------|-------------------------------------------------|--------|
| `xdrm_fb` | the framebuffer the firmware set up (UEFI GOP, VESA) | built, tested in userspace; kernel untested |
| Intel display | Gen9 (Kaby Lake) first, from Linux i915 display code | planned |
| AMD display | Turks (Radeon HD 6730M/6770M) first; `docs/radeon.md` | takes over the firmware's screen, in simulation only |

## Build

    make                                   # xdrm.ko, xdrm_fb.ko (bsd.kmod.mk, needs /usr/src)
    ninja -C builddir xdrm_libdrm_test     # userspace tests (workspace build)
    sh tests/run-asan.sh                   # the tests under ASan + UBSan
    cc tools/xdrm_try.c $(pkg-config --cflags --libs libdrm) -o xdrm_try

## Load

Only one stack can drive the display. `xdrm_fb` refuses to load while
drm-kmod (`i915kms`, `amdgpu`, `radeonkms`) is loaded.

    kldload ./xdrm.ko ./xdrm_fb.ko         # /dev/dri/cardN
    xdrm_try /dev/dri/card0 --show 10      # from a text console

See `docs/design.md`.

## License

BSD-2-Clause (`LICENSE`). The ioctl headers in `contrib/drm/` are Linux's, under
MIT; they and the Linux code we followed are credited in
`LICENSE.third-party`. GPL code is never copied.
