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
- GStreamer needs `gst-inspect-1.0`, `gst-launch-1.0`, the `va` plugin and the
  appropriate parsers. Each case uses a fresh registry and defaults to
  `GST_VA_ALL_DRIVERS=1`. It selects a VA decoder by device path and checks
  for decoded buffers at a headless sink.
- Firefox and Chrome (or Chromium) use MP4 and WebM directly and remux raw
  streams with FFmpeg without re-encoding. They play a muted video from a
  temporary loopback page. Playback must reach
  the end with a positive frame count. The runner requests accelerated
  decoding and leaves browser sandboxes enabled by default.

Chrome uses the [README launch settings](../README.md#chrome-and-chromium-setup)
for ANGLE Vulkan on X11 and ANGLE OpenGL when `WAYLAND_DISPLAY` is set.
The documented Wayland workaround disables Chrome's GPU sandbox, reducing
isolation. To opt in for local test clips, configure
`-Dplayback_envs=wayland+NV_TEST_DISABLE_GPU_SANDBOX=1`. This flag has no
effect on X11 or Firefox.

The full inventory includes known unsupported profiles and experimental streams.
See the [coverage matrix](nvdec-codec-coverage.md#shared-decode-and-display-coverage)
for observed failures.

Missing applications, absent DRM nodes, missing desktop sessions for browsers
and unsupported adapters are skips. Only FFmpeg covers MPEG-4 Part 2, H.263, VC-1 and WMV3.
Browsers also skip MPEG-2. Missing requested files and missing VA decoder
factories on an installed GStreamer stack are failures.

Inspect `meson-logs/playback.txt` and `meson-logs/playback.json` under the build
directory when using `--logbase playback`. These smoke tests cannot rule out
partial software fallback, dropped frames or pixel corruption. Keep using
the codec-specific `tests/check-va-*.sh` scripts for exact output and cadence.
