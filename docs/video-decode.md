# Hardware video decode (xdrm_intel)

Video in the browser and the media apps is decoded by ffmpeg on the CPU
(sdk/xkit/src/video_decoder.cc, all cores), then each frame is converted
to RGBA on the CPU too (sws_scale), then copied to the compositor. On the
laptop's UHD 620 a 1080p YouTube stream keeps the CPU busy and the package
out of its deeper sleeps the whole time.

The GPU has a video engine (VCS, "BSD" in i915's words) with fixed-function
decoders for H.264, HEVC (8 and 10 bit), VP8, VP9 (8-bit; 10-bit from Kaby
Lake), and MPEG-2/VC-1; AV1 it does not have (YouTube then falls back to
VP9, which it sends when the browser says it can't do AV1). Intel's
VA-API driver (iHD, `libva-intel-media-driver`, MIT) drives it through
i915's interface, as Mesa drives the render engine. So, as with 3D: the
kernel driver offers the engine through i915's ioctls, and the userland
stack runs unchanged.

Reference: Linux's i915 (MIT), gt/: intel_engine_cs.c (engine bases, VCS0 at
0x12000), intel_execlists_submission.c, intel_lrc.c (xcs context layout),
intel_workarounds.c (engine workarounds), intel_gt_irq.c (the GT's
interrupt banks); i915_query.c, i915_getparam.c. iHD's own sources
(mos_bufmgr) for what it asks of the kernel. Nothing copied.

## What's there already

- The render engine (RCS) end to end: execlists, contexts and their VMs,
  the batch queue, interrupts (MSI), RC6 sleep, hang recovery, suspend.
  xi_gt.c already knows the other engines' bases (for reset).
- i915's interface for Mesa: GEM, execbuffer2, contexts, syncobjs,
  dma-buf, queries. HAS_BSD / HAS_VEBOX answer 0 today.
- The compositor takes client buffers as dma-buf (Vulkan import).

## The steps

0. **What iHD asks for.** Install libva-intel-media-driver and
   libva-utils; run `vainfo` and a short decode against the driver with
   each refused ioctl or param logged (the driver logs; a hwtest script
   collects it). That list, not a guess, is the interface work. Also in
   userland tests: iHD's start-up against the test harness (as
   xi_mesa_test runs Mesa), so the interface is checked on every build.

1. **The video engine.** Bring VCS0 up beside the render engine: its
   ring and execlists (ELSP, context status buffer) at 0x12000, its
   own context image (the "xcs" layout, smaller than the render one),
   its workarounds and MOCS, its hardware status page. Interrupts: its
   bits in the GT's second interrupt bank, through the same MSI. Power:
   the media forcewake domain (the driver wakes render and GT today),
   media power gating with RC6. Hang detection and reset per engine.
   Sim: tests/xi_gpu_sim.c gets a second engine that runs
   MI_STORE_DWORD batches (as the render one does), its interrupts,
   its forcewake, hangs. No video decoding in the sim: the engine's
   plumbing only.

2. **Batches on it.** execbuffer2 with I915_EXEC_BSD (and its ring
   selector, BSD ring 1, the only one on GT2); HAS_BSD 1; the engine
   in DRM_I915_QUERY_ENGINE_INFO; contexts that run on both engines
   (one VM, one image per engine); the batch queue per engine, so a
   long decode doesn't hold up the compositor's frames, and the
   ordering between engines kept by the fences already there (a frame
   decoded on VCS, then sampled by the render engine).
   Sim: batches on both engines, ordering, a hang on one leaving the
   other running.

3. **Whatever step 0 found besides.** Likely: HAS_HUC / HUC_STATUS
   (answer: no HuC; KBL decode doesn't need it), the video engine's
   timestamp frequency, I915_PARAM_HAS_EXEC_SOFTPIN (already), maybe
   GEM_SET_TILING for Y-tiled surfaces, maybe userptr. Each with a
   harness test.

4. **On the laptop.** `vainfo` lists the profiles; `ffmpeg -hwaccel
   vaapi` decodes a sample H.264, HEVC and VP9 file to null; the
   frames' checksums match software decoding (bit-exact for these
   codecs). Then long runs (an hour of video), suspend during a decode,
   a decode during heavy 3D. Watch: GPU hangs, the CPU's package
   C-states (the point of all this), underruns.

5. **xkit's decoder uses it.** In video_decoder.cc: open the VA-API
   device (render node) with av_hwdevice_ctx_create, decode into
   hardware frames, fall back to software for what the hardware can't
   do (AV1, odd profiles) or when there is no VA-API. First version:
   download the decoded NV12 frame (av_hwframe_transfer_data) and keep
   the existing RGBA path: decode on the GPU, conversion still on the
   CPU. Already most of the saving.

6. **No copy at all.** Hand the decoded NV12 surface to the compositor
   as a dma-buf (VA's export, vaExportSurfaceHandle) and let the
   compositor sample it, converting YUV to RGB in its shader (Vulkan
   with a sampler YCbCr conversion, or two planes and a few lines of
   shader). No CPU touches a pixel. This needs a protocol for a client
   to give the compositor NV12 buffers (today: RGBA) and the shader;
   compositor and xkit work, in the shared repos.

7. **The browser and the apps.** xweb's <video> and MSE already go
   through xkit's decoder: they get it from step 5. Codec support said
   honestly (MediaSource.isTypeSupported, canPlayType) so YouTube
   picks VP9 or H.264 the hardware can do.

## What's usable when

- After 4: `ffmpeg -hwaccel vaapi`, mpv and other VA-API programs work.
- After 5: the browser's and media apps' video decoded by the GPU.
- After 6: video costs almost no CPU at all.

## Open questions

- Apps are sandboxed: decoding needs the render node in the app. Check
  how the sandbox treats /dev/dri/renderD128 (Mesa in apps?). If apps
  may not have it, the decoder runs in a small broker process and hands
  frames over as dma-bufs (step 6 makes that natural).
- iHD vs the legacy i965 VA driver: iHD is Intel's current one and
  supports Kaby Lake; i965 is a fallback if iHD wants an interface
  we'd rather not offer.
- Encoding (screen recording, video calls) uses the same engine and
  is a small step after decode; HuC is needed only for some of its
  rate control.

## What's needed from you

- `pkg install libva-intel-media-driver libva-utils` (root) when step 0
  starts.
- On step 4: run a test script and send its output, as for suspend.
