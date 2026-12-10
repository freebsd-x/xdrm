# How xdrm works without LinuxKPI

LinuxKPI is needed to **port** a Linux driver, meaning to run Linux's own
code on FreeBSD. xdrm_intel is not a port. It is a new, much smaller driver
that talks to the hardware directly, so there is no Linux code to support.

## Why ports need LinuxKPI

Linux's `i915` is hundreds of thousands of lines that call Linux kernel
functions everywhere (`kmalloc`, `mutex_lock`, workqueues and so on).
LinuxKPI imitates those functions on FreeBSD. That is how `drm-kmod` works.

## What xdrm does instead

| Layer | What it does | Where it is |
|---|---|---|
| **xdrm core** | Handles the standard DRM calls from programs | `core/` |
| **FreeBSD layer** | Memory, locks, timers and `/dev/dri/card0`, using FreeBSD's own functions | `os/freebsd/` |
| **xdrm_intel** | Reads and writes the Intel chip's registers | `drivers/intel/` |

Programs still work because xdrm accepts the same DRM calls as Linux, so the
standard `libdrm` library can't tell the difference. For those calls it uses
Linux's MIT-licensed interface headers, which only define the data formats.

## How a frame gets on screen

1. The firmware has already turned the panel on and set its mode at boot.
2. The driver allocates memory for our picture.
3. It puts that memory's addresses into the graphics chip's page table (the
   GGTT).
4. It writes the picture's address to one register, `PLANE_SURF`, and the
   chip switches to it at the next screen refresh.

Linux's `i915` source (MIT-licensed there) served as a hardware reference
for register addresses and the order to write them.

## Why it can be so small

The driver itself is only a few hundred lines because it leaves out the hard
parts:

- **3D acceleration:** drawing uses the CPU.
- **Changing modes and external monitors:** it keeps the firmware's mode on
  one screen.
- **Panel power and sleep:** not handled yet.

The last two can be added step by step (see [intel.md](intel.md)). 3D is by
far the biggest job, and it is the main thing given up for now by leaving
`drm-kmod`.

## Status (2026-12-10)

xdrm_intel passes its tests on a simulated Intel display. It has not run on
real hardware yet.
