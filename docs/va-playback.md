# VA-API application playback tests

Use a separate build directory to opt in. The regular build only runs the
hardware-independent runner checks. Meson builds the local driver as a test
dependency. Generate the clips once if they are missing.

```sh
b=build/playback
meson setup "$b" -Dplayback_apps=ffmpeg,gstreamer,firefox,chrome
meson compile -C "$b" compat-samples
meson test -C "$b" --suite playback --list
meson test -C "$b" --suite playback --logbase playback
```

Browsers open real windows in your desktop session using temporary profiles.
Cases run serially. The default clips are H.264, VP9 and AV1. Each test name
identifies the application, GPU pair, environment and file. For example,
`ffmpeg-auto@128-default-h264-ip.h264` uses automatic NVIDIA selection and
`/dev/dri/renderD128`.

## Generate the full inventory

Keep `compat-samples` for the small compatibility suite. For the complete
application matrix, use one build directory for generation and testing.
Meson reads the inventory at configuration time, so reconfigure after
generating or adding clips.

```sh
b=build/playback
meson compile -C "$b" playback-samples
meson setup --reconfigure "$b" -Dplayback_samples=all
python3 tests/playback/playback.py --list "$b"
meson test -C "$b" --suite playback --list
meson test -C "$b" --suite ffmpeg
```

The target generates the following inputs.

- `samples/compat` contains the standard clips and AV1 variants, including
  edge cases with verified headers. MPEG-1 has no VA profile and is excluded.
- `$b/va-samples` contains the extra streams from the codec checks. The scripts
  in `samples/va` share the same recipes with `tests/check-va-*.sh`. Generation
  includes high-depth profiles, field variants and range mapping regardless
  of local decoder capabilities. The HEVC multi-slice case needs NVENC.
- `$b/codec-test/videos` contains browser-ready clips. Serve the interactive
  page with `python3 -m http.server -d "$b/codec-test" 8000`.

Use Bash, Python 3, curl, sha256sum and FFmpeg with libx264, libx265, libxvid,
libvpx, libaom, SVT-AV1 and dav1d. The first run downloads checksum-pinned
H.264 and VC-1/WMV3 streams. To reuse an existing cache, set
`VA_SAMPLE_CACHE` to the absolute path of the build directory containing
`h264-samples` and `vc1-samples`. The target needs no display or VA device.
Run generation separately from other writers to `samples/compat`.

## Choose cases

Meson combines all four options and omits Chrome and Chromium cases with
`NVD_SPLIT_PLANES=1` because of the [GPU process crash](va-vulkan-import.md#chrome-x11-split-plane-crash).
This applies on both X11 and Wayland regardless of the variant name.
Confirm device numbering on the host first. The following example runs two NVIDIA decoders against both NVIDIA
nodes and an Intel node. The number before `@` is the NVIDIA minor passed to
`NVD_GPU`. The number after it is the DRM render node suffix.

```sh
meson configure "$b" \
  -Dplayback_routes=0@129,1@130,0@130,1@129,0@128,1@128 \
  -Dplayback_envs=default,split+NVD_SPLIT_PLANES=1 \
  -Dplayback_samples=h264-ip.h264,vp9-inter.ivf
meson test -C "$b" --suite ffmpeg
meson test -C "$b" --suite h264
meson test -C "$b" --suite '1@129'
meson test -C "$b" --suite split
meson test -C "$b" 'firefox-0@129-split-h264-ip.h264'
```

Each environment has a unique label followed by optional `+KEY=value` entries,
for example `split-debug+NVD_SPLIT_PLANES=1+GST_DEBUG=2`. Commas separate
variants. Avoid secrets since Meson records arguments and the environment.
The runner clears inherited `NVD_GPU` and `NVD_SPLIT_PLANES`, sets the requested
route, forces the local NVIDIA module and enables `NV_LOG=debug`. It inherits
other variables. Split planes are a request and only affect eligible layouts.

## Interpret results

Every pass requires at least one successful `vaEndPicture` in the driver log.
All observed successful submissions must match the requested NVIDIA minor
(unless automatic) and the DRM device minor of the VA display. The latter
doesn't identify the desktop compositor's GPU. Browser device selection is
best effort. Wrong devices, software-only playback and missing submission
diagnostics fail the test.

- FFmpeg uses VA hardware frames and exports them to DRM PRIME through
  `hwmap`. Empty output and FFmpeg errors fail the case.
- GStreamer needs `gst-inspect-1.0`, `gst-launch-1.0`, the `va` plugin,
  `fakevideosink` and the appropriate parsers. Each case uses a fresh registry
  and defaults to `GST_VA_ALL_DRIVERS=1`. It selects a VA decoder by device
  path, requires `video/x-raw(memory:DMABuf)` and checks that decoded buffers
  reach `fakevideosink`. Negotiation fails if only system or VA memory is available.
- Firefox and Chrome (or Chromium) use MP4 and WebM directly and remux raw
  streams with FFmpeg without re-encoding. MP4 remuxes shift timestamps to
  start at zero to avoid trimming initial AVC and HEVC frames. Browsers play a muted video from a
  temporary loopback page. Playback must reach
  the end with a positive frame count. The runner requests accelerated
  decoding. See the sandbox settings below before running local clips.

Chrome uses the [README launch settings](../README.md#chrome-and-chromium-setup)
for ANGLE Vulkan on X11 and ANGLE OpenGL when `WAYLAND_DISPLAY` is set.
The documented Wayland workaround disables Chrome's GPU sandbox, reducing
isolation. To opt in for local test clips, configure
`-Dplayback_envs=wayland+NV_TEST_DISABLE_GPU_SANDBOX=1`. This flag has no
effect on X11 or Firefox.

### Headless browser playback

When neither `DISPLAY` nor `WAYLAND_DISPLAY` is set, browser cases start a
private 1280×720 Weston headless display with GL and a virtual input seat
when supported. Missing Weston skips these cases. To exercise this path
even from a desktop, use `-Dplayback_envs=headless+NV_TEST_HEADLESS=1`
or force it for a single run of an existing build.

```sh
NV_TEST_HEADLESS=1 meson test -C "$b" --suite firefox --logbase firefox-headless
```

The render node after `@` selects the presentation GPU independently of
`NVD_GPU`. Weston's headless backend lacks the DRM backend's `--drm-device`
option. The runner selects the NVIDIA or Mesa EGL vendor for Weston alone
using the installed GLVND manifest. With multiple Mesa candidates it also
sets `DRI_PRIME` to the requested PCI address. Vendor selection alone cannot
pick between multiple proprietary NVIDIA GPUs.

Check the Weston log in the Meson test output. A mismatched render node
fails the case. When Weston omits the device (observed on NVIDIA 580),
the runner checks for a GL renderer and a single distinct render node
among Weston's open file descriptors. This is weaker evidence than a
renderer-reported node. Existing desktop compositors are left unchanged.

Firefox uses the route's render node via `MOZ_DRM_DEVICE`. Its own
`--headless` mode disables hardware video decoding. The test runner defaults
to `MOZ_DISABLE_RDD_SANDBOX=1` to load the build-tree module. This reduces
isolation, so use trusted clips. It applies to Firefox tests on both
existing desktops and private Weston displays.

The full inventory includes known unsupported profiles and experimental streams.
The runner uses `ffprobe` and the selected VA display's advertised profile list
to skip clips whose VA profile is not available on that device. Advertised
experimental streams still run and may fail; see the
[coverage matrix](nvdec-codec-coverage.md#shared-decode-and-display-coverage)
for observed failures.

Missing applications, absent DRM nodes, missing desktop sessions without
weston for browsers, unadvertised VA profiles and unsupported adapters are
skips. Only FFmpeg covers
MPEG-4 Part 2, H.263, VC-1 and WMV3. Browsers also skip MPEG-2. Missing
requested files and missing VA decoder factories on an installed GStreamer
stack are failures.

Inspect `meson-logs/playback.txt` and `meson-logs/playback.json` under the build
directory when using `--logbase playback`. These smoke tests cannot rule out
partial software fallback, dropped frames or pixel corruption. Keep using
the codec-specific `tests/check-va-*.sh` scripts for exact output and cadence.

## Firefox 162.0 on GTX 1060 with headless Weston

With NVIDIA 580.196.11 and Weston 15.0.2, the GTX 1060 decoded on both
`0@128` (Intel HD 4600 presentation) and `0@129` (GTX 1060 presentation).
Each route passed 26 H.264, seven HEVC and 11 VP9 cases with no failures.
Of 182 cases per route, 72 lacked a browser adapter and 66 required
unadvertised profiles. These included all VP8 and AV1 clips. This run
predated the [C2B0 surface format update](hevc-nvdec.md#gtx-1060-main-10-and-main-12).
With P010 and P012 enabled, a targeted Firefox rerun passed all four
previously skipped HEVC Main 10 and Main 12 clips on each route
(276 additional frames per route).

Firefox initially reported short frame counts for three interlaced H.264
and four HEVC streams on both routes. Rerunning all 22 raw AVC and HEVC
cases per route with `-avoid_negative_ts make_zero` restored the counts.
With that change, Firefox's reported totals matched the source counts
for each passing clip (1,860 frames per route). These counts include
dropped frames and do not verify displayed pixels. On the NVIDIA route
Weston logged `failed to initialize allocator` but started its NVIDIA GL
renderer and opened only `renderD129` among the render nodes.

## GStreamer 1.28.10 on RTX 5070

The default `auto@128` run with NVIDIA 620.85.02 used the in-tree driver
and the GStreamer `va` plugin. Reproduce it after generating the full
inventory with `meson test -C "$b" --suite gstreamer --logbase gst-dmabuf`.

Of 182 clips, 99 passed, 14 failed and 69 were skipped because the plugin
had no VA decoder for MPEG-4 Part 2, H.263, VC-1 or WMV3. All AV1 (30),
VP8 (11), VP9 (17) and MPEG-2 (3) clips passed, along with 26 of 32 H.264
and 12 of 20 HEVC clips. A separate check confirmed EOS and matched sink
buffer counts against `ffprobe -count_frames` for each passing clip
(3,265 frames total).

Two groups failed before the first `vaEndPicture` call.

- `vah264dec` omitted High 10 and High 4:2:2 from its sink caps. Three
  clips of each profile failed to link or negotiate.
- `vah265dec` advertised the corresponding HEVC profiles but exposed only
  NV12, P010_10LE, P012_LE and Y444 output formats. All five 4:2:2 and
  three high-depth 4:4:4 clips failed output negotiation. The 8-bit 4:4:4
  clip passed.

Every case retained its previous result when switching from `fakesink`
to `fakevideosink` with mandatory DMA-BUF output. Sink caps for the 99
passing clips showed NV12 (78), P010 (15) and P012 (5) with NVIDIA modifier
`0x0300000000606011`, plus YU24 (1) without an explicit modifier.
The original `fakesink` required `vaGetImage` for all 120 frames of
`h264-high.mp4` even after enabling writable export.

With [writable exports](va-api-design.md#writable-dma-buf-exports) enabled,
the forced path delivered all 120 frames as DMA-BUF memory with NV12
modifier `0x0300000000606011`. A libva trace showed 12 successful
read/write exports with separate layers (flags `0x7`) and no
`vaGetImage` calls. This checks buffer delivery without exercising client
writes or verifying pixels.
