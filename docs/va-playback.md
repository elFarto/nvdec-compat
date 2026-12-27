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

## Choose cases

Meson combines all four options and omits Chrome and Chromium cases with
`NVD_SPLIT_PLANES=1` because of the [GPU process crash](va-vulkan-import.md#chrome-x11-split-plane-crash).
This applies on both X11 and Wayland regardless of the variant name.
Confirm device numbering on the
host first. The following example runs two NVIDIA decoders against both NVIDIA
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

Use `-Dplayback_samples=all` after sample generation to register all recognized
VA-compatible videos in `samples/compat`. Run `meson setup --reconfigure "$b"`
after adding files. MPEG-1 has no VA profile. List the inventory with
`python3 tests/playback/playback.py --list`.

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
- Firefox and Chrome (or Chromium) use FFmpeg to remux without re-encoding,
  then play a muted video from a temporary loopback page. Playback must reach
  the end with a positive frame count. The runner requests accelerated
  decoding and leaves browser sandboxes enabled by default.

Chrome uses the [README launch settings](../README.md#chrome-and-chromium-setup)
for ANGLE Vulkan on X11 and ANGLE OpenGL when `WAYLAND_DISPLAY` is set.
The documented Wayland workaround disables Chrome's GPU sandbox, reducing
isolation. To opt in for local test clips, configure
`-Dplayback_envs=wayland+NV_TEST_DISABLE_GPU_SANDBOX=1`. This flag has no
effect on X11 or Firefox.

Missing applications, absent DRM nodes, missing desktop sessions for browsers
and unsupported adapters are skips. Only FFmpeg covers MPEG-4 Part 2 and VC-1.
Browsers also skip MPEG-2. Missing requested files and missing VA decoder
factories on an installed GStreamer stack are failures.

Inspect `meson-logs/playback.txt` and `meson-logs/playback.json` under the build
directory when using `--logbase playback`. These smoke tests cannot rule out
partial software fallback, dropped frames or pixel corruption. Keep using
the codec-specific `tests/check-va-*.sh` scripts for exact output and cadence.
