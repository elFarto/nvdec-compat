# NVDEC compatibility report

From the repository root on Linux x86-64, build with Meson 1.3 or later, Ninja, Python 3, a GNU C23-capable compiler, `pkg-config`, EGL, GLES, libdrm, SDL2 and GStreamer codecparser development headers, and the NVIDIA source/header checkouts. FFmpeg with MPEG-2, libx264, libx265, libaom, SVT-AV1, dav1d and libvpx generates the test streams and references.

```sh
./fetch-nvidia.sh
meson setup build
meson compile -C build
meson test -C build --print-errorlogs
meson compile -C build compat-samples
./build/nvdec_compat
```

Run `meson setup` once per build directory. The default build produces `nvdec_compat`, `rmtrace-cuvid.so` and `trace-nvdec`. Meson adds the optional `rmtrace.so` VDPAU tracer when X11 and VDPAU development packages are available. Use `-Dvdpau=disabled` to omit those tools. The tests exercise RM profile selection, print the RM ABI sizes and check the trace launcher without using a GPU. Run `meson compile -C build --clean` to clean build products.

[`fetch-nvidia.sh`](../fetch-nvidia.sh) clones the latest commit from each default branch into `open-gpu-doc` and `open-gpu-kernel-modules` in the repository root. It skips existing directories containing the expected headers. To use checkouts elsewhere, skip the script and pass their paths at setup time.

```sh
meson setup build -Dopen_gpu_doc=/path/to/open-gpu-doc -Dopen_gpu_kernel_modules=/path/to/open-gpu-kernel-modules
```

The build reads DRM ioctl definitions from `kernel-open/nvidia-drm` and NVKMS layouts from `src/nvidia-modeset` in the selected kernel module checkout. The [DRM header selector](../src/compat/nv_drm.h) handles both `nv_drm_common_ioctl.h` and the older `nvidia-drm-ioctl.h`. The NVIDIA header includes `<drm/drm.h>` from the Linux userspace headers.

For a report without traces, copy the output of `nvdec_compat` into the issue. Use `--info-only` to collect inventory without submitting GPU tests, `--minor N` to choose one NVIDIA card, or `--samples DIR` to use another fixture directory. The report prints the kernel release, loaded NVIDIA driver and available GSP firmware version, GPU name and PCI IDs, architecture and revision, RM classes and engine IDs, and the raw NVDEC capability bytes per instance.

### Reports and worker isolation

The build embeds the Git commit of the project, `open-gpu-doc` and
`open-gpu-kernel-modules`. Meson refreshes the values at build time using
the configured header paths. A `-dirty` suffix denotes tracked changes.
An unpacked source tree without its own Git metadata reports `unknown`.

The compact report groups decode results, AV1 stream validation and synthetic
DMA-BUF checks by GPU. Use `--verbose` for full inventory and codec diagnostics.
For MPEG comparisons, `max-rgb-delta=8/9` means the largest channel difference
was 8 and the allowed maximum was 9. A rejected format is a failure only
when EGL advertised the format and modifier together.

Each decode fixture, AV1 stream check and the synthetic DMA-BUF group runs in
a separate child process. Workers run sequentially. The parent records a
signal, missing result or timeout as a failure and continues. The default
limit is 30 seconds per worker. `--timeout N` accepts 1 to 86400 seconds.
It includes setup, decoding, comparison and cleanup. Increase it for
interactive `--vp9-show-mismatch` sessions. A driver stuck in a kernel
wait can outlast a kill request, and a GPU reset can affect later tests.

A failure takes priority over all other results. Without failures, zero
passing decodes gives `UNTESTED`. Skips alongside passing decodes give
`PARTIAL`, including tests outside the selected decoder profile. Interop
mode counts only its requested MPEG-2 fixtures. The overall result also
accounts for GPUs where no tests ran. `FAIL` returns 1, invalid arguments
return 2 and other report outcomes return 0.

### Predicted VDPAU capabilities

The compact report includes a predicted VDPAU mask. Run `./build/nvdec_compat --info-only`
to expand it into profile IDs, levels, maximum macroblock counts, widths and heights.
The model uses NVDEC0's capability bytes and requires a known decoder class and
architecture 0x160 or later. Older GPUs such as Pascal use a different VDPAU path.

The table in [report.c](../src/compat/report.c) models the mask at GPU+0x60 in
`libvdpau_nvidia.so` 615.78.08. The library also checks a second mask at GPU+0x1c
whose source is unknown. A masked profile has its bit cleared, while a missing
entry has no bit in the recovered table. Neither result determines which direct
decode tests run.

## NVIDIA decode with Intel EGL

Choose the consumer by DRM render node. Check the PCI paths on each machine
because render node numbers can change. The example uses the Intel node on
the GP106 test machine. Add `--vdpau-reference` for an exact comparison when
the two MPEG-2 VDPAU reference files are available.

```sh
ls -l /dev/dri/by-path/*-render
./build/nvdec_compat --interop /dev/dri/renderD129 --vdpau-reference
```

This opt-in mode runs only the two 640×360 MPEG-2 streams. The normal suite
continues to sample the original NVIDIA surfaces. The copy path requires the
C06F/C2B0 profile, class C1B5 and COPY0. It was tested on GP106 with 580.196.11. The program
matches the requested node to an EGL device and prints its GL renderer.

On Intel HD Graphics 4600, Mesa advertised linear NV12 and two Intel
modifiers. A direct import of the GTX 1060 reconstruction with NVIDIA
modifier `0x03000000004fe011` failed. This does not establish whether Intel
can access the underlying VRAM independently of the layout.

1. NVDEC writes block-linear NV12 in VRAM. All decoder references stay there.
2. A second C06F FIFO shares the decoder's GPU address space. Its
   [Pascal copy engine](../open-gpu-doc/classes/dma-copy/clc1b5.h) reads
   two-GOB-high blocks and writes pitched system memory. Both planes have
   640-byte pitch. UV begins at byte `0x3c000` (row 384), on a block boundary.
   One 640-byte × 564-row launch covers padded luma and 180 chroma rows.
3. The program exports that RM allocation once through NVKMS and PRIME.
   Intel imports the same fd for both planes with offsets 0 and `0x3c000`
   and `DRM_FORMAT_MOD_LINEAR` on each. Neither video buffer is CPU mapped.
4. The host waits for NVDEC completion before copying in display order and
   for a flushed copy-engine semaphore before drawing. Intel GLES compares
   the image with an independently imported reference in an offscreen
   pbuffer. Reading the comparison result completes sampling before reuse.
   An asynchronous client would need to signal when it has finished with
   each output buffer. This test does not rely on implicit DMA-BUF fences.

Both streams passed on the HD 4600 with 36 copies and one video import each.
All 72 rendered frames matched VDPAU with zero RGB delta, including 23 B
pictures. The comparison measures rendered colors.

## Capture NVDEC traces

The default launcher uses NVDEC for every codec and works on Wayland or
without a display server. It needs x86-64 glibc, the NVIDIA CUDA and CUVID
driver libraries, and an NVDEC-capable FFmpeg or mpv. The capture runs
independently of the [direct decoder profile selection](rm-portability.md#profile-selection). Use `--minor N`
to select the same Linux GPU minor for both the report and NVDEC tracing.
By default, each video is traced once per GPU in the report.

The [CUDA probe](../src/compat/trace/cuda_devices.py) runs in the client environment,
including any `CUDA_VISIBLE_DEVICES` or `CUDA_DEVICE_ORDER` settings. Its
`cuda-devices.txt` lists visible ordinals and PCI addresses. The launcher
matches each reported PCI address to a unique CUDA ordinal and passes it
to FFmpeg via `-hwaccel_device` or mpv via `--cuda-decode-device`. It
skips missing or ambiguous targets, keeps tracing other GPUs and returns
an incomplete batch. Selecting a hidden GPU never falls back to CUDA 0.

For independent verification, the report records the RM device instance
from `GPU_GET_ID_INFO_V2`. The [submission tracker](../src/compat/trace/submission.c)
follows the decoder's FIFO and optional channel group back to the client's
`NV01_DEVICE_0` allocation. Every recorded submission must identify the
same expected instance. Check `minor`, `pci`, `rm-instance`, `cuda` and
`gpu-verified` in each capture result. Missing or mixed identities and
mismatches produce `INCOMPLETE`, with the observed instances logged.

```sh
# All generated videos in samples/compat, one archive
./build/trace-nvdec -o traces.tar.gz
# Just the requested inputs
./build/trace-nvdec --frames 8 -o short.tar.gz samples/compat/mpeg2-ipb.ts samples/compat/hevc-ip.hevc
# Alternative headless client
./build/trace-nvdec --client mpv --samples /path/to/videos -o mpv.tar.gz
tar -xOzf traces.tar.gz report.txt capture.txt
```

With no explicit files the script selects videos by suffix in the sample
directory, excluding sidecars and the retired `mpeg1-ipb.ts` fixture.
It does not recurse. Explicit local files can have other extensions.
Each capture starts a fresh process with the tracer preloaded. Defaults
are 16 output frames and a 60-second timeout per trace client. Adjust with
`--frames` and `--timeout`. Reordering, hidden pictures and client buffering
can cause the number of decoded pictures to exceed the output frame limit.

FFmpeg requests CUDA frames with `-hwaccel cuda -hwaccel_output_format cuda`
and sends them to the null muxer with `-pix_fmt +cuda`, avoiding pixel
readback. mpv uses `--hwdec=nvdec-copy --vo=null` with software fallback
disabled. This copies decoded output to host memory for mpv without
creating a graphics context. Both clients use the [CUVID hook](../src/compat/trace/cuvid.c)
to snapshot the NVDEC ring after each `cuvidDecodePicture`.

The old launcher name `trace-vdpau` also defaults to NVDEC. For a comparison
on X11, use `--backend vdpau` with a supported input and the optional
VDPAU tracer. This backend runs once per video on the GPU selected by
`DISPLAY`. With `--minor` its submissions must match that GPU minor.
Otherwise the observed instance must match exactly one reported GPU.
VDPAU has no VP8 profile.

The tracer runs `nvdec_compat --verbose` once. Use `--test-timeout` to
adjust its per-worker timeout and `--report-timeout` to change the overall
report limit (1200 seconds by default). The archive saves output and errors as
`report.txt` in the archive. The default includes all enabled direct tests
from `--samples`, even when you specify individual videos for tracing.
Use `--info-only` to skip direct tests. The previous `--full-report` option
still works. A failed test does not prevent trace collection for GPUs with complete inventory records.

The top-level `capture.txt` records the report exit status and maps numbered
directories to filenames and results. Each attempted capture contains `rmtrace.log`,
`nvdec.log`, `client.log` (client output) and its own `capture.txt`. The
script refuses to overwrite existing archives. It returns nonzero for
a failed report or any incomplete capture and keeps the archive. A client
failure, timeout, empty RM log or absence of pushbuffers or readable picture
setups makes that input incomplete. PASS confirms capture, not pixel accuracy.

On the RTX 5070 with driver 615.78.08, both clients captured all 26
fixtures with `DISPLAY` and `WAYLAND_DISPLAY` unset.

Review the archive before sharing. It excludes the input files, but logs
can contain paths, process addresses, compressed video data and bytes adjacent
to firmware descriptors.

`nvdec.log` contains GPFIFO entries' command words in hexadecimal and picture setup bytes resolved from `SET_DRV_PIC_SETUP_OFFSET`. Each entry identifies the render call, RM client, channel, decoder, ring slot, and GPU address. Capture follows RM mappings and snapshots the NVDEC ring after the VDPAU render or CUVID decode call. It uses the known MPEG-2 or VP8 struct length, or a bounded read ending at the slice-table address or mapping limit for other formats. The log identifies the sizing rule. Setup bytes captured with a mapping window can include adjacent data.

This is a render-time snapshot. GPU-only mappings, unfamiliar channel or packet layouts, overwritten ring entries, and stores after the last callback can limit coverage. The tracer follows USERD PUT when readable and otherwise records changed GPFIFO entries. The fallback can miss identical entries reused after ring wrap. Capture is capped at 256 submissions per process, or 768 for split video engines. The archive records inaccessible setup addresses when they can be identified. Direct doorbell stores are outside the snapshot. To enable the same capture when preloading another VDPAU client, set `RMTRACE_NVDEC` to the output log path alongside `RMTRACE_OUT`.

### GTX 760 trace on R470

After building and generating the samples, collect the six inputs that
FFmpeg decoded on the GTX 760 in [issue 3](https://github.com/elFarto/nvdec-compat/issues/3).

```sh
./build/trace-nvdec --info-only -o gtx760-kepler.tar.gz \
  samples/compat/h264-ip.h264 samples/compat/mpeg2-ip.ts \
  samples/compat/mpeg2-ipb.ts samples/compat/mpeg4-ip.m4v \
  samples/compat/mpeg4-ipb.m4v samples/compat/vc1-ip.vc1
```

`--info-only` skips the direct decoder suite while retaining GPU identification
and all six FFmpeg runs. Share the archive even if a capture is incomplete.

The [R470 trace](../src/compat/trace/submission.c) follows three A06F channels.
Each setup dump is a window of up to 1 KiB,
limited by the readable mapping. It may include adjacent data.

| Engine | Class | Capture |
|---|---|---|
| [MSVLD](https://github.com/chaotic-cx/mesa-mirror/blob/main/src/gallium/drivers/nouveau/nvc0/nvc0_video_bsp.c) | 0x95b1 | Bitstream commands and codec-specific picture parameters (below) |
| [MSPDEC](https://github.com/chaotic-cx/mesa-mirror/blob/main/src/gallium/drivers/nouveau/nvc0/nvc0_video_vp.c) | 0x95b2 | Reconstruction commands and picture parameters at method 0x710 |
| [MSPPP](https://github.com/chaotic-cx/mesa-mirror/blob/main/src/gallium/drivers/nouveau/nvc0/nvc0_video_ppp.c) | 0x90b3 | Post-processing channel commands, without dumping pixels |

On all six inputs in the [second GTX 760 report](https://github.com/elFarto/nvdec-compat/issues/3#issuecomment-7703039499),
the tracer found the three rings but could not read them. For tracked RM
mappings, it now retries failed or partial `process_vm_readv` reads through
a private pipe. This lets the kernel copy readable device memory without
pinning its pages. The log records the read method for each ring, pushbuffer
and setup. `no-gpu-map` means the tracer could not resolve the GPU address.
`no-cpu-map` means it found the allocation but lacks a CPU mapping for that range.

The [third GTX 760 report](https://github.com/elFarto/nvdec-compat/issues/3#issuecomment-7703664147)
confirmed pipe reads for all six fixtures. All 89 MSVLD picture submissions
selected a codec at method `0x200` and programmed a mapped address one
256-byte unit below the address at `0x704`. The method carrying that address
varied by codec.

| Codec | Selector | MSVLD setup method | Pictures |
|---|---|---|---:|
| H.264 | 3 | `0x400` | 12 |
| VC-1 | 2 | `0x500` | 12 |
| MPEG-2 | 1 | `0x600` | 37 |
| MPEG-4 Part 2 | 4 | `0xe00` | 28 |

The [fourth GTX 760 report](https://github.com/elFarto/nvdec-compat/issues/3#issuecomment-7704032515)
on driver `470.256.02` with build `9b4f8d3` captured all six supported
fixtures. Every one of the 89 picture submissions had a readable 1 KiB
window at both the codec-specific MSVLD address and the MSPDEC address
(178 dumps). The two stages had matching render numbers. The
remaining 20 fixtures were AV1, HEVC, VP8 and VP9. FFmpeg reported
`format supported: no` for each of them.

For MPEG-2 and MPEG-4 Part 2 the first two little-endian 16-bit values
at the MSVLD address were 640 and 368, consistent with a 640×360 picture
padded to macroblocks. For VC-1 they were 320 and 240. The MPEG-2 MSPDEC
window started with 40 and 23, the same padded dimensions in macroblocks.
The first 256 bytes of each MSPDEC dump matched the corresponding bytes
from build `1fc4913` across all 89 pictures. Some later bytes differed.
The 1 KiB dump length should not be taken as the descriptor size.

Each fixture included four MSPPP initialization submissions without a
per-picture MSPPP execute. A nonzero MSPPP count alone does not establish
that the driver post-processed any frames.

The tracer checks for delayed submissions after `cuvidMapVideoFrame64`
(`callback=map`). For a split-engine capture to pass, `capture.txt` must
show pushbuffers from all three engines and readable setups from both
MSVLD and MSPDEC. The [GK104 direct decoder](rm-portability.md#mpeg-2-on-kepler)
runs the two MPEG-2 fixtures, [H.264 I/P](h264-nvdec.md#kepler-on-r470),
[MPEG-4 Part 2](mpeg4-nvdec.md#kepler-on-r470) and
[VC-1](vc1-nvdec.md#kepler-on-r470) on R470. It checks NV12 by reading the
surfaces in display order. It does not need DRM preflight or an EGL display.
The MPEG-4 Part 2 and VC-1 paths are implemented from the trace but have not
yet been run on a GTX 760. A run with the first three fixtures passing reports
`PARTIAL` because the other 23 decoder tests are outside the profile.


## What the suite exercises

AV1 uses native EGL import for all keyframes and display events, including
retained pictures. The renderer samples the original NV12 or P010 VRAM
allocation and a linear dav1d reference. It compares the rendered 8-bit RGB
values, so zero differing pixels does not establish bit-exact P010 samples.
Film-grain fixtures repeat the comparison with the clean prediction surface
and a second dav1d reference decoded without grain. The verbose report lists
those frames, imports and differences separately. These checks require DRM
render-node access even when running headless.

| Case | Verification |
| --- | --- |
| MPEG-2 I/P and I/P/B | Two 36-frame moving 640×360 transport streams. Each case opens a clean channel, verifies host and NVDEC semaphores and compares every display frame through native NV12 EGL. The FFmpeg software comparison allows a peak RGB channel delta of 9 for reconstruction and rounding differences. VDPAU requires zero differing pixels. |
| MPEG-4 Part 2 I/P and I/P/B | Two moving 640×360 elementary streams exercise Simple and Advanced Simple. The suite uses the original VRAM allocations for decode, references and native EGL. It checks every displayed frame against FFmpeg with an RGB per-channel limit of 8, or against VDPAU with an exact RGB comparison. [MPEG-4 Part 2 decode and EGL notes](mpeg4-nvdec.md) |
| H.264 I/P | A 12-frame progressive 640×360 Constrained Baseline Annex B stream. Direct NVDEC decode and prediction share two NV12 VRAM surfaces with native EGL import. Every rendered frame matches both the software and VDPAU references on GP106 and GB205. [H.264 decode and EGL notes](h264-nvdec.md) |
| HEVC I/P | A 12-frame progressive 640×360 Main Annex B stream. The direct path follows the short-term reference picture set and shares its NV12 VRAM with native EGL. All 12 displayed frames match VDPAU on GP106 and GB205. [HEVC decode and EGL notes](hevc-nvdec.md) |
| VC-1 I/P | A 12-frame progressive 320×240 Advanced Profile stream with coded P and skipped pictures. The original NV12 VRAM surfaces are imported natively into EGL and all 12 rendered frames match VDPAU on GP106 and GB205. [VC-1 fixture and decode notes](vc1-nvdec.md) |
| VP8 key/inter | A 12-frame moving 640×360 version 0 IVF stream. NVDEC retains GOLDEN, ALTREF and LAST as VRAM surface slots. Every frame is sampled from the original NV12 allocation through native EGL and compared against libvpx. [VP8 decode and EGL notes](vp8-nvdec.md) |
| AV1 keyframes | One 8-bit NV12 and two 10-bit P010 640×360 keyframes decoded via RM. The app generates the picture setup from each stream, loads the selected NVDEC default entropy table and requires an exact rendered RGB match to dav1d. |
| AV1 moving 8-bit and 10-bit | Both streams decode through RM and compare each displayed NV12 or P010 frame with dav1d. Each has 26 coded pictures and 24 display events, including six displayed from retained reconstructions. |
| AV1 segmentation | An 8-bit moving IVF generated with libaom variance AQ. The suite requires a segmentation-map write and a displayed reuse of a reference map, and compares every displayed NV12 frame with dav1d. |
| AV1 temporal segmentation | Compare all 20 displayed NV12 frames with dav1d and require at least one displayed temporal update. Chaining depends on the encoder and is reported separately with `--verbose`. If no displayed update occurs, matching frames yield SKIP. A pixel mismatch still fails. |
| AV1 loop restoration | An 8-bit moving IVF that exercises Wiener and self-guided filtering. The suite requires restoration on a displayed inter frame and compares all 24 displayed NV12 frames against dav1d. |
| AV1 super-resolution | An 8-bit moving IVF generated with SVT-AV1. The suite requires super-resolution on a displayed inter frame and compares all 24 upscaled NV12 frames with dav1d. |
| AV1 film grain | An 8-bit moving IVF with luma and chroma grain. For all 24 display events the suite compares the grain-applied output and the grain-free reconstruction with separate dav1d references. The suite requires at least one grain-applied `show_existing_frame`. |
| AV1 10-bit film grain overlap | A moving P010 case with overlap enabled on all 24 displayed pictures. The suite compares both the grain-applied output and the grain-free reconstruction with dav1d and requires overlap on every display event. |
| VP9 8-bit keyframe | One generated 640×360 Profile 0 IVF keyframe. The direct decoder builds its probabilities and picture setup from the packet and compares every NV12 byte with libvpx. |
| VP9 8-bit moving | A 24-frame Profile 0 IVF. Direct decode retains references and adapts saved probabilities using GPU counts. The suite requires reuse of an adapted context and compares all displayed NV12 bytes with libvpx. |
| VP9 10-bit and 12-bit moving | Two 24-frame Profile 2 4:2:0 IVF streams. The decoder retains full-precision references and the suite compares every displayed P010 or P012 byte with libvpx. |
| VP9 display order | A 24-display moving IVF from two-pass libvpx encoding with hierarchical ALTREF. The suite requires a multi-picture superframe, a hidden picture and a `show_existing_frame` event that displays a hidden reconstruction. Every displayed NV12 frame must match libvpx. |
| VP9 segmentation | A 24-frame moving IVF generated with libvpx variance AQ. The suite requires map writes, saved-map reuse and temporal updates, and compares every displayed NV12 byte with libvpx. |
| VP9 multi-tile | A 24-frame moving IVF with a 2×2 grid throughout. The suite requires multiple rows and columns on every displayed frame and compares every displayed NV12 byte with libvpx. |
| VP9 zero-copy DMA-BUF display | With `--vp9-display`, the three moving depth fixtures use the original decode/reference VRAM objects for EGL sampling. A GLES shader renders RGB and checks full-depth YUV samples against libvpx on all 72 frames. |
| VP9 native EGL probe | With `--vp9-native-display`, standard EGL samples the original VRAM reconstruction with the native NV12, P010 or P012 FourCC. The firmware parser also accepts zeroed or omitted uncompressed headers via `--vp9-native-zero-header` and `--vp9-native-omit-header`. Use `--vp9-native-host` for application 9. [Layout and results](vp9-nvdec.md#direct-firmware-parser-and-native-egl) |
| DMA-BUF | Allocate synthetic block-linear VRAM for each listed format and export it through NVIDIA DRM PRIME. Query the same GPU's headless EGL device and attempt import with the per-plane pitches, offsets and modifier. PRIME results, advertised format/modifier support and actual import results are printed separately. These checks do not establish decoder writes, reference reads or rendered pixel correctness for those formats. |

On GP106 the five VP9 Profile 0 cases always use host parsing and native NV12 EGL. Profile 2 is skipped. On GB205, `--vdpau-reference` selects native EGL for all Profile 0 cases. Firmware-parser and R8 experiments apply to the moving depth tests on GB205. See the [VP9 trace comparison](vp9-nvdec.md#pascal-and-blackwell-traces).

On a graphical desktop, run `./build/nvdec_compat --vp9-show-mismatch` to open a window for the first mismatched frame of each moving VP9 fixture. Native EGL RGB is on the left and the same frame from libvpx is on the right. The window title identifies the format and zero-based display-frame index. Close the window or press Escape to continue. The test still reports the original pixel differences and its exit status.

GB205 on `615.78.08` and `620.85.02` with CA6F/C661/CFB0 runs the full suite. GP106 on `580.196.11` with C06F/C2B0 runs MPEG-2, MPEG-4 Part 2, H.264, HEVC, 8-bit VP9, VC-1 and the synthetic DMA-BUF checks. Both require NVDEC0. See the [trace comparison and hardware results](rm-portability.md#mpeg-2-on-pascal-and-blackwell). GK104 on R470 runs MPEG-2 and H.264 with NV12 readback. See [profile selection](rm-portability.md#profile-selection) for other configurations. Missing fixtures or an unavailable DRM node are shown as skips. The process exits nonzero for a failed test, a failed inventory operation, or no matching GPU. An EGL rejection of a pair the driver did not advertise is reported as a compatibility result.

For exact MPEG-2, MPEG-4 Part 2, H.264, HEVC, VC-1 and VP9 Profile 0 comparisons on a machine with a working VDPAU X display, generate hardware references and select them explicitly.

```sh
./samples/gencompat.sh --vdpau
./build/nvdec_compat --vdpau-reference
```

`meson compile -C build compat-samples` generates the synthetic fixtures from FFmpeg’s `testsrc2` source, including the three AV1 keyframes and all VP9 fixtures. The 8-bit keyframe uses cropped and tiled frames to exercise IntraBC. To generate the same set directly, run `./samples/gencompat.sh --av1-variants`.

The same command prepares the VC-1 fixture from FFmpeg FATE using curl and SHA-256 verification. Set `VC1_FATE_SAMPLE` to the absolute path of a local `SA00050.vc1` to skip the download. `gencompat.sh --vdpau` also generates the VC-1 hardware reference. Use `sh samples/genvc1.sh --vdpau` to generate just the VC-1 fixture and its two references. [VC-1 sample details](vc1-nvdec.md)

IVF stores compressed AV1, VP8 and VP9 packets and their timestamps. The generated `.ts`, `.h264`, `.hevc`, `.vc1`, `.m4v` and `.ivf` streams and the `.raw`, `.nv12`, `.p010` and `.p012` pixel references are ignored by Git. Old `.setup` files are firmware descriptor captures from earlier experiments. The suite builds its own descriptors at runtime.

The only files to track under `samples/compat` are `av1-key.cdf` and `av1-default-q3.cdf`, 12 KiB each. They contain packed NVDEC default entropy tables for quantizer categories 2 and 3. The encoder generates the video and dav1d generates the AV1 pixel references. NVDEC loads the packed tables to initialize hardware entropy decoding. [AV1 firmware and seed notes](av1-nvdec.md)

See the [codec feature coverage matrix](nvdec-codec-coverage.md) for the published capability inventory and the implementation and fixture gaps.

## Source layout

The inventory and report are in [report.c](../src/compat/report.c), the typed ioctl layer in [rm.c](../src/compat/rm.c), and channel submission in [channel.c](../src/compat/channel.c). The codec cases live in [mpeg2.c](../src/compat/decode/mpeg2.c) and [av1.c](../src/compat/decode/av1.c), with shared NV12 comparison in [codec.c](../src/compat/decode/codec.c). [dmabuf.c](../src/compat/dmabuf.c) handles DRM export and EGL import.

The [batch script](../src/compat/trace/trace-vdpau.py) and [preload tracer](../src/compat/trace/rmtrace.c) live in `../src/compat/trace`.
