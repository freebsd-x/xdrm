# xdrm_radeon — plan

Native driver for the displays of AMD GPUs, no LinuxKPI. First target: Turks
(DCE 5), the Radeon HD 6730M/6770M (1002:6740) in an iMac12,1. Display only:
Mesa has no Vulkan driver for this generation, so the desktop draws in
software on it whatever the kernel driver does.

1. **Readout** (done, run on the iMac 2026-12-15: takeover possible):
   decode what the firmware set up (`drivers/radeon/xr_readout.c`) and decide
   whether it can be kept. `tools/xr_dump` shows it on the machine, read only.
2. **Takeover** (runs on the iMac since 2026-12-16: xdrm_try's full-screen
   flips at 57.9 Hz of 59.8, 5.3 ms to copy a picture at 1.6 GB/s; the desktop
   too: colours, dragging, pointer and keyboard seen to be right, 0.7 to 3.5 ms
   a picture): `drivers/radeon/xr_drv.c`. Keeps the firmware's
   mode and picture layout. The display reads video memory only, so there are
   two pictures of ours there, 32 and 64 MB in: what changed is copied into the
   one not shown, then GRPH_PRIMARY_SURFACE_ADDRESS flips to it at vblank. The
   hardware cursor, 64x64. Off, and on a VT switch, the firmware's picture comes
   back for the console. The pixel clock is measured against the system's.
   The module (`xr_freebsd.c`) refuses next to drm-kmod, when the console's
   picture is not the one this card shows, and sleep (S3) unless told otherwise
   (4). First runs: `hwtest/radeon-prepare.sh`, then as root `radeon.sh attach`,
   then `radeon.sh show`.
3. **Panel** (done, on the iMac 2026-12-16: every level by hand and from the
   desktop; idle, the desktop dims, locks and turns it off, fully dark to the
   eye, and a key brings it back as it was): brightness through `/dev/backlight`, and the light off and on for DPMS. It
   comes back on when the console takes the screen, and the firmware's level when
   the driver goes. The registers (0x6588, 0x659c, 0x65a4, 0x65a8) are in no
   list for this generation. They were found by running the link control table
   of the iMac's video BIOS on paper (`tools/xr_rom` saves it: root, once;
   `drivers/radeon/xr_atom.c` finds its way in it): dimming at 200 Hz, as its
   panel table asks for, the level in 1/16 of the period's ticks. Only on a card
   with Apple's 106b:6740 (`hw.xdrm_radeon.backlight` overrides), and only if
   they hold what the video BIOS leaves there; else the log says why not.
   `tools/xr_dump` shows them.
   At every boot: `radeon-default.sh` (root; `off` undoes it), next to the
   modules `radeon-prepare.sh` built. It installs them in /boot/modules and a
   service, `hwtest/rc-xdrm_radeon`, which loads them before xsessiond. If a
   boot stops while they load, later ones go without; `set xdrm_radeon.skip=1`
   at the boot loader's prompt goes without once. On the iMac since 2026-12-16.
4. **Modesetting**, for sleep (S3) first: through the command tables in the
   card's video BIOS, as Linux does.
   - Running them (done): `drivers/radeon/xr_exec.c`. It gives up after
     5 s or 5 million steps: some wait for the card with no end of their own.
     Checked against a second interpreter, in Python, on every table of the
     iMac's video BIOS: 2732 runs, the same registers in the same order.
   - On paper (done): from a blank card, ASIC_Init, then Linux's order (display
     clock, pixel clock, timing, encoder, panel power, link, CRTC) gives the
     iMac's timing registers exactly. They were given 1920x1080 with 160 and 31
     blanking at 138.15 MHz, DIG 4, UNIPHY2 link A, 2 lanes at 2.7 GHz, 10 bpc,
     DCPLL as reference, HPD 3. Panel power-on writes 0x11 to 0x6588, as found
     there, and waits for 4 in bits 15:8 of 0x658c, with no end of its own.
   - The whole of sleep and wake (done, simulated only):
     `drivers/radeon/xr_wake.c`. Down: the panel is asked for its link and its
     clock, then light, video, link, panel and CRTC go off; if it does not
     answer, or the video BIOS is not one we know, sleep is refused with
     everything still on. Up: ASIC_Init, where the memory is (0x2024 and
     around), does it hold what it is given, display clock, link, timing, the
     picture's registers and colour table, encoder, panel power, training over
     AUX, video, CRTC; then the pictures and the cursor are drawn anew and the
     light comes on last. What the command tables leave out is put back as it
     was on taking over. How the light is dimmed is set up by the transmitter's
     brightness action and nothing else.
   - With the iMac's own video BIOS, on a card that is only memory and a panel
     that answers on AUX, it runs to its end in about 12 ms of waiting. Of the
     70 registers xr_dump shows, 53 end as on the iMac; the rest are status
     bits, other outputs, the video BIOS's notes, and the cursor and light,
     which the driver sets after. On a card full of junk it does the same, or
     gives up and says so.
   - Left: the real card. Sleep is refused unless `hw.xdrm_radeon.sleep=1`
     is set before loading. Nothing shows yet that its memory and the link come
     up.
   - FreeBSD 15.2 has not woken this iMac from S3, with no graphics driver
     loaded (`hwtest/sleep.sh`, 2026-12-16). The rehearsal (suspend_bounce:
     devices only, the power stays on) came back in 8 s with disk, Wi-Fi, USB
     and the card's mode intact. Asleep for real it went quiet, and neither the
     power button (first try) nor the clock's alarm (second; `tools/rtc_wake`,
     seen to ring while awake) brought anything back to the log; both were
     armed in PM1_EN the second time. Not known: whether the firmware wakes at
     all, or it hangs before the disk is back. To find out, the wake code would
     have to leave marks in the clock's memory. Paused there.

5. **The copy engine**, a first try (run on the iMac 2026-12-25: it works, and is no
   faster than the CPU):
   `drivers/radeon/xr_engine.c`. Turks has an engine beside its 3D one that
   fills and copies memory ("async DMA"). In Linux it is started with a dozen
   register writes and no firmware. The try starts it with its ring in video
   memory, has it write a word, fill and copy a rectangle a row at a time
   (one command for a rectangle came with the next generation), and times a
   screen's picture against the CPU's copy; then stops it and puts its
   registers back. It refuses if the card's page table is on, so the engine
   cannot be given an address in main memory, and writes only 32 MB of video
   memory, 96 MB in. Not known until it runs: whether the engine takes a
   ring in video memory (Linux keeps it in main memory, behind the page
   table). `hwtest/radeon-engine.sh` (root, from a boot with
   `xdrm_radeon.skip=1` and no desktop) runs `tools/xr_engine` and keeps what
   it says. It cannot blend: that is the 3D engine's, which needs firmware.
   On the iMac: it started with no firmware and took its ring from video
   memory; the word, the fill and the copy were right, with nothing around
   them touched, and the display's registers read the same before and after.
   A 1920x1080 picture: copied in 4.4 ms as one run and 8.2 ms row by row,
   filled in 2.6 ms. The driver's own copy into video memory takes 5.3 ms,
   so there is little to win with it, and the desktop's drawing is not built
   on it. One thing is open: at the end a register of the engine did not
   read as before, or it did not say it was idle; that run did not say which
   (the next will).
6. **The 3D engine's command processor**, a first try (run on the iMac
   2026-12-25: it starts): `drivers/radeon/xr_cp.c`. Everything the card
   draws in 3D goes through two small processors that run AMD's programs
   (`TURKS_pfp.bin`, 4480 bytes, and `TURKS_me.bin`, 5504; linux-firmware's
   `radeon/`, not in this repository) and take commands from a ring. The try
   loads the two programs, resets the processor and what it feeds, gives it
   a ring in video memory, sends the command that starts it, has it write
   one spare register, and halts it; the page table stays off, and the
   memory controller's program is not needed on a card the firmware set up.
   `hwtest/radeon-cp.sh` (root, the display driver not loaded, no desktop)
   runs `tools/xr_engine cp` and keeps what it says. On the iMac: the
   processor was halted as the firmware leaves it (control 0x14000000), took
   its programs and its ring from video memory, and wrote the register in
   63 us; halted again, its other registers and the display's read as
   before.

7. **A rectangle and a triangle** (on the iMac 2026-12-26: it draws both):
   the same try goes on after the register write. It writes the 3D engine's
   part of Linux's one-time set-up (`evergreen_gpu_init`: about 40
   registers in 0x8000-0x9fff and 0x28000-0x28fff and two at 0x3f90, saved
   first and put back; nothing of the display, the memory controller or the
   bus), sends the state a drawing begins with, two small shaders, a 256x256
   texture and a picture to draw in (all in the scratch part of video
   memory), draws one rectangle and one triangle from the texture, and
   checks every pixel. Pictures are tried in rows first (what the CPU
   reads), then in the card's tiles in two orders. What hung was the first
   try's order: drawings came before that set-up, and the status
   (0xb2707828) says the part that fetches textures and vertices never
   finished. The second attempt then had the set-up but not a fair start:
   the reset between them left that part out, so it stayed stuck
   (0xa0007828). Now the set-up comes first, with the four registers of the
   textures' caches it lacked, and an engine that hangs, or is found hung,
   is reset whole as Linux does (`evergreen_gpu_soft_reset`). With that,
   on a card an earlier try had left hung and with no power off between: both
   were right to the pixel in 182 us, in tiles of 4x2 blocks (within a tile
   of 8x8 the bits of the place are x0 x1 y0 x2 y1 y2). In rows the card
   drew too, but not where the CPU looked: of 12288 pixels 9216 were wrong,
   so what "rows" are to the card is open. The texture caches' two registers
   (0x3f90, 0x9148) read 0xffff0000 as found; whether they or the rest of
   the set-up cured the hang was not tried apart. The sequence
   and its tables follow Linux 3.8's copy with this engine
   (`r600_blit_kms.c`, `evergreen_blit_shaders.c`, MIT). Run as step 6.

8. **The page table** (passes on the iMac, 2026-12-26, the first time it was
   run there): `drivers/radeon/xr_gart.c`. The card reaches the system's
   memory only through its own page table. The try builds one in the
   scratch part of video memory for 16 MB placed after video memory, turns
   it on as Linux's `evergreen_pcie_gart_enable` does, runs the command
   processor with its ring in the system's memory, has it write a page of
   that memory (its read pointer and the spare register, copied out), and
   turns everything off and back. It writes none of the memory controller's
   program: where the system aperture as found does not cover video memory
   it refuses, with nothing written (step 7's run logs those registers, so
   we know before trying; where the firmware left it unset, as the iMac's
   does, the try sets it to video memory for its time). The pages come
   from a module of their own, `xdrm_radeon_pages.ko`
   (`drivers/radeon/xr_pages_freebsd.c`; on the iMac 2026-12-26 beside the
   running driver: 256 pages lent, checked and given back, some above
   4 GB): it lends pages from bus_dma with the card's tag (one page each,
   below 2^40) to the program that runs the try, which maps them, and it
   turns the card's bus mastering on and off. It writes no register. If the
   program ends without saying the card has forgotten the pages, they are
   never given back and bus mastering is turned off. `tools/xr_engine
   pages` checks the lending alone, beside a running driver;
   `hwtest/radeon-gart.sh` runs the whole try, with no driver loaded. On
   the iMac: the processor ran a ring in the machine's memory (one command
   in 61 us, as from video memory), the card wrote both words to it and no
   other page, no access was refused, and all registers went back. The
   driver takes its pages the same way.
9. **The engine on in the driver** (runs on the iMac, 2026-12-26, without
   and with the desktop: drawn right in 130 us each time, every "done"
   signal's interrupt came, and an engine hung on purpose drew again after
   17 to 18 ms): `drivers/radeon/xr_gt.c`, on the code of steps
   7 and 8. It stays on beside the desktop, above the display's part of
   video memory (from 98 MB). New: "done" signals (the card writes a number
   to memory once all before it is drawn), the interrupt that comes with
   one, and the recovery of an engine that hangs. The interrupts need a
   third program of AMD's, for the "RLC"; without it, or if none comes, the
   driver looks at the number instead. The three programs are FreeBSD's
   packages `gpu-firmware-radeon-kmod-turks` and `-btc`; without them there
   is no 3D and all else is as before. Off unless asked for: tunable
   `hw.xdrm_radeon.gt=1`, or `sysctl dev.drmn.0.gpu=1` (on, and tested: the
   rectangle and the triangle), `=2` (hung on purpose as well, recovered,
   drawn again), `=0` (off). `dev.drmn.0.gpu_status` says how it went;
   `hw.xdrm_radeon.irq=0`: no interrupts. `hwtest/radeon-gt.sh` runs it all.
   No program can use it yet: buffers and commands of theirs come next.
   The cursor is moved through the same index and data registers as the
   engine's context registers: both now go through one lock.
10. **Buffers** (the driver's own try passes on the iMac, 2026-12-26,
   without and with the desktop: three of 4 MB to the card and back, one
   made to leave for another, no word wrong; 4 MB take 2.7 ms each way,
   and 409 MB of video memory are for buffers. What programs see has only
   run on the simulated card): `drivers/radeon/xr_mem.c` says where a buffer is, `xr_gem.c` is
   what programs see, the radeon driver's ioctls as Mesa's r600 uses them.
   Each buffer has pages of the machine's memory, which the card reaches
   through the page table (512 MB of addresses now); or it is in video
   memory, copied there and back by the card itself, the longest unwanted
   leaving first. It arrives with what its pages hold, zeros if new, so no
   program sees what another left. One that is mapped, passed on or shown
   stays in the machine's memory for good: nothing moves under a mapping.
   A copy during which the engine hangs is done again after the reset.
   Before a sleep all come home. `sysctl dev.drmn.0.gpu=3` tries it on the
   card, for the driver alone. Programs get none of it yet: the tunable
   `hw.xdrm_radeon.programs=1` offers it, for tests only (an `xdrm.ko` of
   the same source is needed: the core has two new hooks), as there are no
   commands (step 11). Known: a buffer in video memory costs the machine's
   memory too; and a move waits for the card with the device's lock held
   (step 11 has what programs asked for done first, without it).
11. **Commands from programs** (passes on the iMac, 2026-12-26, on the
   text console with `hwtest/radeon-draw.sh`: two programs draw a
   rectangle and a triangle through the ioctls, 16612 pixels each and
   none wrong, in 0.7 ms; four kinds of commands that reach outside are
   refused; 500 small jobs run at 62 000 a second; a job that hangs is
   ended after 5.0 s and both programs draw right after the reset. Not
   yet run with the desktop on the same driver): the card has one address
   space for everybody, so `drivers/radeon/xr_cs.c` looks through every
   command before the card gets it. What is let through is what Linux
   lets through (its `evergreen_cs.c`, MIT), as Mesa counts on that; an
   address is counted from the start of a buffer the program names and is
   made the card's once what is read or written there is seen to lie in
   the buffer. Stricter than Linux: sizes are counted in 64 bits; index
   buffers, shaders' constants, the rings between shaders, what queries
   and counters write and where a shader begins must lie inside their
   buffers too; `CLEAR_STATE` and all but the plain `CONTEXT_CONTROL` are
   refused (Mesa 24.1 doesn't send them to this card); and nothing is
   left over from the commands before: each job is preceded by commands
   of the kernel's that take away every picture, ring and constant
   buffer set, and after another program's, a reset, or a buffer that
   moved or went, all textures and vertex buffers too. Not seen, as in
   Linux: what a shader does with pictures 8 to 11, which only shaders
   write and whose size is one register nobody checks, and where
   pictures with several samples a pixel keep the rest of them (only
   where that begins). So it stops mistakes and most of what is meant to
   harm, but is no wall like an address space of one's own.
   `xr_gem.c` takes the jobs (`DRM_RADEON_CS`): the commands are copied
   into memory only the kernel has (16 places of 64 KB, Mesa's largest),
   looked through there, and run from there (`INDIRECT_BUFFER`), each
   followed by a "done" signal. A job keeps its buffers until it is
   done, so one that is closed meanwhile stays where the card expects
   it. Jobs have the numbers the core has the screen wait for. A thread
   waits for them without the device's lock; one that takes 5 s is a
   hang: the engine is reset, everybody's jobs count as done, and a
   program whose jobs hung it three times gets no more (EIO). Without
   the interrupt the engine isn't offered to programs. Before a sleep
   the jobs are run to the end, and commands that come meanwhile wait.
   Tests: `tests/xr_cs_test.cc` (what passes and what is refused, with
   400 000 randomly damaged drawings whose patched commands another
   reader goes through), `tests/xr_run_test.cc` (programs drawing
   through libdrm on the made-up card, which runs the commands and
   draws). Known: a program can still slow others by 5 s three times;
   and the mapping of a buffer that is on the card waits for all jobs.
12. **Mesa on top** (passes on the iMac, 2026-12-26, on the text console:
   Mesa 26.2.2 says "AMD TURKS (DRM 2.50.0)", OpenGL ES 3.1; a
   triangle, a texture, a drawn picture as a texture, depth, four
   samples a pixel and a picture of 1024x1024 all come back right to
   the pixel; the first drawing 0.8 ms; 500 blended pictures of
   1024x1024 in 673 ms, 780 million pixels a second, where Mesa's
   software drawing on this machine's processor did 1525 million; 2000
   small triangles 347 ms, software 180 ms. Not faster than the
   processor in these two, then: to be measured properly in step 13
   before the desktop uses it). The
   installed Mesa's OpenGL driver for this generation (`r600`,
   unchanged) starts on the driver and draws. What it asks first is
   `DRM_RADEON_INFO` (`ioctl_card_info` in `xr_gem.c`), answered as
   Linux does for a Turks: the PCI number, 2 backends, 4 tile pipes,
   the tiling word (banks from `MC_ARB_RAMCFG`), the engine's counter
   and the clock it runs on, which engines work, a few status
   registers, how much memory is in use. The clock is the firmware's
   reference clock (FirmwareInfo, offset 82) as the card's pins have it
   (`CG_CLKPIN_CNTL`; Linux's `rv770_get_xclk`): Mesa 26 divides by it
   at start, so without one the engine is not offered. What is not for
   this card or not known here is EINVAL (a second address space, the
   engine's speed, the temperature, video decoding), which Mesa takes
   for "no": it then uses the buffers-by-number way of step 11.
   `tests/xr_mesa_test.cc` loads Mesa into the test, on the made-up
   card: a triangle, textures of all shapes with smaller copies, depth
   and stencil, blending, four samples a pixel, queries, results fed
   back, uniform blocks, reading back, a compute shader writing a
   picture. The kernel refuses none of what Mesa sends for these (the
   made-up card follows the commands but draws only the simplest, so
   the pictures are looked at on the machine: `hwtest/radeon-gl.sh`,
   whose program's drawing is a part of that test too).
   Mesa sends some copies to the card's other engine ("async DMA")
   whenever it thinks it better, and takes it for there on this
   generation without asking: that is the next step. (This one was run
   with `R600_DEBUG=nodma`: Mesa then copies with the 3D engine.)
13. **The copy engine for programs** (passes on the iMac, 2026-12-26, on
   the text console: its own copies right word by word, 998 MB a
   second; Mesa's pictures right with it and without; nothing reset;
   not yet with the desktop): the jobs
   Mesa sends it (`RADEON_CS_RING_DMA`) are looked through (`xr_dma.c`,
   after Linux's `evergreen_dma_cs_parse`) and run. Only what Mesa
   sends this generation is let through: copies between buffers, by
   words or by bytes, and between a picture in rows and one in tiles
   (texture uploads and read-backs). Writes of words, fills and the
   next generation's copies are refused. Stricter than Linux for
   pictures in tiles: Linux checks only that as many bytes as are
   copied lie in the buffer from its start, but the engine works out
   where a row lies from the size and layout in the command; here the
   whole picture so described must lie in its buffer, in whole tiles,
   and the rows copied in the picture.
   The engine needs no firmware, but must be told how the card lays
   out tiles (`DMA_TILING_CONFIG`, as the 3D engine's `GB_ADDR_CONFIG`):
   without that its own copies into tiles and back still agree, but a
   picture the 3D engine drew comes out jumbled (the first run on the
   iMac, 2026-12-26). Its ring (128 KB) lies in the kernel's
   memory beside the 3D engine's jobs; it is started with the first job
   and again after sleep. A job is run at once, and waited for with the
   lock held: first for all the 3D engine was given before, so the two
   engines need no order kept between them, then for the copies (no
   interrupt). When it has not ended after a second the engine alone is
   reset, the job fails (EIO) and counts as a hang of that program's,
   as with the 3D engine.
   Tests: the checker alone, with 300000 made-up commands of which all
   that pass must lie inside their buffers; jobs on the made-up card
   (copies, refusals, a hang, sleep, the ring's end); Mesa's scenes
   without `nodma`, in which the kernel refuses nothing; and what
   `hwtest/radeon-copy` asks of the machine. On the machine:
   `hwtest/radeon-gl.sh` now runs `radeon-copy` first (each copy
   looked at word by word, a picture into tiles and back, refusals, how
   fast), then `radeon-gl` with Mesa using the copy engine, and once
   more without.
   Known: a job that copies very much (gigabytes) can take longer than
   the second and is then taken for a hang; and the wait is with the
   lock held, so other programs' jobs wait that long.
14. **Vulkan on top** (a first picture passes on the iMac, 2026-12-26, on
   the text console): the desktop's compositor draws with Vulkan, and
   Mesa has no Vulkan driver for this generation. Terakan, a Vulkan
   driver for it kept in a fork of Mesa (gitlab.freedesktop.org,
   Triang3l/mesa, branch Terakan; commit 34540c2 of 2026-12-21), talks
   to the kernel with the same radeon calls Mesa's OpenGL driver does,
   and all of those ours answers. Built unchanged beside the installed
   Mesa (`-Dvulkan-drivers=amd_terascale`, nothing else), it takes the
   card ("AMD Radeon HD 6700M Series", Vulkan 1.0) and draws what
   `hwtest/radeon-vk` asks: a rectangle and a texture blended over the
   clear colour, copied back, every pixel right; a frame in 0.8 ms. The
   kernel refuses none of its commands; nothing was reset.
   Of what the compositor asks of the device, external memory as file
   descriptors, dedicated allocation and dma-bufs are there; the DRM
   format modifiers and the foreign queue family, with which its frames
   reach the screen without a copy, are not.
   Tests: with `XR_TERAKAN_ICD` naming the built driver's ICD file the
   Mesa test runs `radeon-vk` through it on the made-up card. On the
   machine: `hwtest/radeon-vk.sh`.
   Known: Terakan says itself it is not conformant, for testing only.
   It reports Vulkan 1.0; the compositor asks for 1.3 when it starts,
   and what of that it uses is not yet tried on it. Its error messages
   crash where it should print them (its `terakan_instance_logv` reads
   its arguments twice, and frees what it didn't allocate): seen when it
   could not stat() the device file.
   `hwtest/radeon-desk` measures frames like the desktop's with Mesa's
   OpenGL on the card, to know how fast the card is at such work (not
   yet run on the machine).
   The desktop itself, 2026-12-26, on the iMac without a screen: the
   compositor, the shell and seven apps (each with its own Vulkan
   device) drew on the card through Terakan, and their pictures are the
   processor's but for rounding and what had changed meanwhile. 1373
   jobs, none hung, none refused by the checker. What it took:
   - Jobs of up to 32768 words (Terakan's command buffers; Mesa's
     OpenGL sends 16384 at most). With less a full window's frame was
     turned away, and Terakan crashed in its error message.
   - The card keeps saying what its page table last refused, also over
     the driver being loaded anew: the next start's own check failed on
     it. It is told to forget at the start (bit 0 of 0x1430, taken from
     what Linux does for context 1; the iMac's card obeys), and looked
     at when jobs are done: logged, and counted in `gpu_status`.
   Seen then, and understood on 2026-12-29: the card read a page that
   no buffer had (33 times in that run, later hundreds an hour on the
   desktop), always one or two pages below a buffer in use. Two faults
   of the driver, both found with the desktop on the card:
   - Behind the page table a buffer was placed at any page, not where
     its alignment says (only on the card was it). Terakan asks 128 KB
     for every buffer (the tiling's row, banks and pipes), and a tiled
     picture that starts elsewhere has the card read between the
     aligned address below and its start: refused where nothing is,
     another buffer's contents where something is. Placed as asked
     (`xr_mem.c`, `XrMem.BehindThePageTableABufferIsAlignedAsAsked`):
     none refused in 13 000 jobs, where there had been 431 in twenty
     minutes. It takes more of the page table's 512 MB: at most some
     4000 buffers at 128 KB each. How many a full desktop holds was
     not measured.
   - A "done" signal emptied the caches the card reads through, but
     without the word that says all of each (FULL_CACHE_ENA, which
     Linux's r600_fence_ring_emit has for an RV770 and later). A
     program went on seeing parts of a picture as they had been before
     another program drew into it: noise in the first 128 by 32 pixels
     (the first macro tile) of a full-width picture, and things that
     looked not drawn, coming and going as programs took turns. With
     the word: none in 56 runs of a test desktop that had shown it in
     about one run in three (`/home/wheel/vm/xdrm/engine/noise/` on
     the iMac has the scripts: a hidden desktop on the card, captured
     and compared with the processor's).
   On the screen, the same evening: the display side takes Terakan's
   frames as they are (the buffers are the driver's own, passed as file
   descriptors), so the compositor showed them without a copy. The
   shell and seven apps looked right to the person at the machine; no
   errors, hangs or resets.
   Not yet: measured against drawing by the processor; what happens to
   the desktop when the card stops; and the 3D engine is still off
   unless asked for (`hw.xdrm_radeon.programs=1`), and Terakan not
   installed.

Register offsets follow Linux 6.12 radeon (MIT). The timing registers are not
in its headers; they come from amdgpu's list for DCE 6, which agrees with
radeon's for the display registers both have, and on the iMac they decode to
exactly VESA's reduced-blanking 1920x1080 (total 2080x1111, 138.5 MHz).

The iMac's panel: CRTC 0, DIG 4, link 4, DisplayPort, 2 lanes, 10 bpc; a linear
32-bit picture 64 KB into 512 MB of video memory. Counted against the clock it
runs at 59.82 Hz, 0.2 % under the standard's 59.93; not explained yet.
