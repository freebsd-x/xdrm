# xdrm — design

Status: 2026-12-10. Framework + `xdrm_fb` written; 15 libdrm tests pass in
userspace (also under ASan/UBSan). Kernel-verified in a bhyve VM (UEFI GOP,
1024x768): load, modeset, 480 flips in 8.00 s = 60.0 Hz with events,
software cursor, correct colours (VNC screenshots), reuse, busy unload,
clean unload (vmtest/).

## 1. Why

FreeBSD's graphics drivers are Linux's, run through linuxkpi (drm-kmod). We
want a stack we control, shaped like Linux's so userspace does not notice:
a shared framework (objects, atomic state, ioctls, GEM, events, vblank) and
per-hardware drivers.

## 2. Layers

    libdrm / compositor ──ioctl, read, poll, mmap──▶ /dev/dri/cardN
    os/freebsd   cdev, sx/mtx, callout, OBJT_SWAP VM objects, _sleep
    core/        mode objects + properties (xdrm_mode.c)
                 framebuffers (xdrm_fb.c), GEM + dumb buffers (xdrm_gem.c)
                 atomic state, checks, commit, legacy ioctls (xdrm_atomic.c)
                 vblank, flips, events, read (xdrm_vblank.c)
                 ioctl table, queries, master/auth, files (xdrm_ioctl.c)
    drivers/     xdrm_fb (portable part + FreeBSD module glue)

The core sees only `xdrm_os.h`. `os/user` implements it for a
single-threaded test process with a fake clock: sleeping moves the clock to
the next timer, so vblank timing is tested exactly.

## 3. Behaviour taken from Linux

- Atomic: a plane's update pulls in its CRTC; ALLOW_MODESET needed for mode,
  active or connector changes; TEST_ONLY; NONBLOCK returns EBUSY while a flip
  is still running; blocking commits return after their vblank.
- Legacy SETCRTC / PAGE_FLIP / SETPLANE / CURSOR / SETPROPERTY are atomic
  updates (as the atomic helpers do); RMFB takes a shown framebuffer off the
  screen, CLOSEFB does not; DPMS drives ACTIVE.
- Master: first opener becomes master; SET_MASTER needs root or a file that
  was master (VT switching); modeset ioctls need master.
- Atomic properties hidden from non-atomic clients; primary/cursor planes
  hidden without UNIVERSAL_PLANES. Two-call copy protocol for arrays.
- Events: 4096 bytes of pending events per file (ENOMEM beyond).
- Damage: full update when there are no clips or the source moved.
- ioctl structs of other sizes: zero-extend / truncate, as Linux.

## 4. Vblank

Software vblank per CRTC from the monotonic clock: vblank n at
epoch + (n - base) * period. One device timer, armed only for the earliest
vblank somebody waits for. A commit on an active CRTC completes at its next
vblank: events go out, the replaced state is freed (at the next ioctl —
freeing may sleep). Drivers with vblank interrupts will feed the same
bookkeeping.

## 5. GEM memory

OBJT_SWAP VM object, pages wired and mapped into the kernel (the blitter
reads them); `d_mmap_single` hands out the object, so user mappings keep the
pages alive after the buffer is freed. A file may only map buffers it holds a
handle to.

## 6. xdrm_fb

Like Linux's simpledrm. One CRTC with the firmware's mode (60 Hz software
vblank), a primary plane (XRGB/ARGB/XBGR/ABGR8888, RGB565) that must cover
the screen 1:1, a software cursor plane (ARGB8888, premultiplied, up to
64x64), one connector (type Unknown, 96 dpi assumed). Commits copy the
damaged rectangles to the screen, converting to the screen's format (any
16/24/32 bpp masks). While the CRTC is off the screen memory is not touched,
so the console can use it. Refuses to load next to drm-kmod.
Turning the CRTC off blanks the screen (as Linux's sysfb drivers do) and
hands it back to vt(4), which repaints a text console at its next flush
(VDF_INVALID, as after a window switch); a session's graphics-mode window
is left alone. Unloading while on hands it back too. Closing a file takes
its framebuffers, and so the display, down unless CLOSEFB was used.

## 7. Not yet

- PRIME / dma-buf (GET_CAP PRIME = 0). The compositor renders with Vulkan
  and imports via PRIME; on an xdrm_fb-only machine it needs a software
  path into dumb buffers (compositor work).
- Gamma/CTM, hardware vblank interrupts, hotplug, leases, syncobj.
- Render nodes and command submission (3D) — the hardware drivers' work.
