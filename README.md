# NVIDIA NVDEC compatibility tester

Use `nvdec_compat` to check whether this project's video decoder works with your NVIDIA GPU, driver and Linux kernel. 
The results help us build a VA-API driver that submits video directly to NVDEC through NVIDIA's kernel driver.

The tester reports your hardware and driver versions. When the driver branch and GPU classes match a [supported profile](src/compat/rm_profile.c),
it also decodes test videos, compares the frames with reference images and checks DMA-BUF export and EGL import.
If your combination is unverified, an NVDEC trace helps us add support.

For driver development, see [Run VA-API application playback tests](#run-va-api-application-playback-tests).

## GPU support

**The table records hardware we’ve tested.**
Patch versions can vary. See [how profiles are selected](docs/rm-portability.md#profile-selection). If the suite skips
your GPU, [send a trace](#capture-a-trace-and-report-a-problem).

| Architecture | Example GPUs | Direct decode status | Verified chip and Linux driver |
| --- | --- | --- | --- |
| Rubin | Rubin GPU in Vera Rubin NVL72 | ❓ Untested | — |
| Blackwell | **GeForce RTX 5070** | ✅ Verified | GB205 · `615.78.08`, `620.85.02` |
| Blackwell | **GeForce RTX 5080** | ✅ Verified | GB203 · [`620.85.02`](https://github.com/elFarto/nvdec-compat/issues/6) |
| Blackwell | GeForce RTX 5090, B200 | ❓ Untested | — |
| Ada Lovelace | **GeForce RTX 4080 SUPER** | ✅ Verified | AD103 · [`620.85.02`](https://github.com/elFarto/nvdec-compat/pull/5) |
| Ada Lovelace | GeForce RTX 4060, RTX 4070, RTX 4090 | ❓ Untested | — |
| Hopper | H100, H200 | ❓ Untested | — |
| Ampere | **GeForce RTX 3090** | ✅ Verified | GA102 · `620.70.10` |
| Ampere | **GeForce RTX 3060 Ti** | ✅ Verified | GA104 · [`620.85.02`](https://github.com/elFarto/nvdec-compat/issues/4) |
| Ampere | GeForce RTX 3060, RTX 3080, A100 | ❓ Untested | — |
| Turing | GeForce GTX 1660, RTX 2060, RTX 2080 | ❓ Untested | — |
| Volta | TITAN V, Tesla V100 | ❓ Untested | — |
| Pascal | **GeForce GTX 1060** | ✅ Verified | GP106 · `580.196.11` |
| Pascal | GeForce GTX 1070, GTX 1080 | ❓ Untested | — |
| Maxwell | GeForce GTX 750 Ti, GTX 960, GTX 980 | ❓ Untested | — |
| Kepler | **GeForce GTX 760** | ✅ Verified | GK104 · `470.256.02` |
| Kepler | GeForce GTX 680, GTX 780 | ❓ Untested | — |
| Fermi | GeForce GTX 480, GTX 580 | ❓ Untested | — |
| Tesla | GeForce GTX 280, GTX 285 | ❓ Untested | — |

The table covers CUDA-era discrete GPUs. Verification applies to the [tested codec features](docs/nvdec-codec-coverage.md). See the [driver profiles](src/compat/rm_profile.c) for the class checks and NVIDIA's [video support matrix](https://developer.nvidia.com/video-encode-decode-support-matrix), [current GPU list](https://developer.nvidia.com/cuda/gpus), [legacy GPU list](https://developer.nvidia.com/cuda/gpus/legacy) and [Rubin specifications](https://www.nvidia.com/en-us/data-center/vera-rubin-nvl72/) for hardware details.

## Install dependencies

Use the command for your distribution on x86-64 Linux with glibc. These packages cover the build and sample generation. The build requires Meson 1.3 or newer and a compiler with GNU C23 support.

### Fedora

```sh
sudo dnf install git gcc meson ninja-build python3 pkgconf-pkg-config kernel-headers curl \
    libglvnd-devel libdrm-devel libva-devel sdl2-compat-devel gstreamer1-plugins-bad-free-devel
```

Fedora's `ffmpeg-free` lacks encoders used by the sample generator. Enable [RPM Fusion Free](https://rpmfusion.org/Configuration) and install `ffmpeg` with `sudo dnf install ffmpeg`. If you already have `ffmpeg-free`, follow [RPM Fusion's swap instructions](https://rpmfusion.org/Howto/Multimedia) instead.

### Ubuntu and Debian

On Ubuntu, enable the Universe repository if needed.

```sh
sudo apt update
sudo apt install git build-essential meson ninja-build python3 pkg-config curl ffmpeg \
    libegl-dev libgles-dev libdrm-dev libva-dev libsdl2-dev libgstreamer-plugins-bad1.0-dev
```

### Arch Linux

```sh
sudo pacman -S --needed git base-devel meson ninja python curl ffmpeg \
    libglvnd libdrm libva sdl2-compat gst-plugins-bad-libs
```

### Optional VDPAU tracing

The default NVDEC tracer works without X11. To build the optional VDPAU tracer, also install `libvdpau-devel libX11-devel` on Fedora, `libvdpau-dev libx11-dev` on Ubuntu or Debian, or `libvdpau libx11` on Arch before running Meson.

## Build

Run these commands from the repository root.

```sh
./fetch-nvidia.sh
meson setup build
meson compile -C build
```

The script shallow-clones NVIDIA's two header repositories and leaves existing checkouts alone. Run `meson setup` once per build directory.

## Use the VA-API driver in browsers

The same build directory also contains a direct VA-API driver, `nvidia_drv_video.so`. It submits decoding to NVDEC through the NVIDIA kernel driver and does not need CUDA, CUVID, VDPAU or the existing `nvidia-vaapi-driver` installation. Build it explicitly with:

```sh
meson compile -C build va
```

The driver requires NVIDIA DRM modesetting (`nvidia-drm.modeset=1`) and access for the browser user to the NVIDIA device nodes and DRM render node. It does not need to be installed system-wide; `LIBVA_DRIVERS_PATH` can select the module in the build directory. Firefox's RDD sandbox cannot read a module from the build tree, so either install it under the system VA driver directory or disable the RDD sandbox as described below.

### Firefox setup

Use a distribution Firefox package rather than a Snap or Flatpak build, which may not be able to see a locally built driver or the NVIDIA devices. Firefox also needs a media stack built with VA-API support; HEVC support depends on how Firefox and FFmpeg were packaged. Set these preferences in `about:config`:

| Preference | Value | Purpose |
| --- | --- | --- |
| `media.ffmpeg.vaapi.enabled` | `true` | Enables VA-API playback. Required before Firefox 137 and harmless on newer releases. |
| `media.hardware-video-decoding.force-enabled` | `true` | Enables hardware video decoding on Firefox 137 and later. |
| `media.rdd-ffmpeg.enabled` | `true` | Keeps FFmpeg and VA-API decoding in the RDD process. Enabled by default on current releases. |
| `gfx.x11-egl.force-enabled` | `true` | Ensures Firefox uses EGL on X11. Test with `MOZ_X11_EGL=1` before setting it permanently. |
| `widget.dmabuf.force-enabled` | `true` | Required on NVIDIA 470 series drivers for DMA-BUF display. |

To load the driver straight from the build directory, launch Firefox from a terminal with an absolute `LIBVA_DRIVERS_PATH`:

```sh
LIBVA_DRIVER_NAME=nvidia \
LIBVA_DRIVERS_PATH="$PWD/build" \
MOZ_DISABLE_RDD_SANDBOX=1 \
NV_LOG=info \
firefox
```

`MOZ_DISABLE_RDD_SANDBOX=1` is needed for that local path only because the RDD process's sandbox broker denies opening `nvidia_drv_video.so` from a home or build directory. The sandbox already permits the `/dev/dri` and `/dev/nvidia*` device nodes needed for direct submission. To keep the RDD sandbox enabled, put the module in a system VA driver directory, for example:

```sh
driverdir=$(pkg-config --variable=driverdir libva)
sudo install -Dm755 build/backend/nvidia_drv_video.so "$driverdir/nvidia_drv_video.so"
LIBVA_DRIVER_NAME=nvidia NV_LOG=info firefox
```

This replaces the distribution's `nvidia_drv_video.so` in `driverdir`; back up the old file first. Paths under `/usr/lib` and `/usr/lib64` are readable by the RDD sandbox. On X11, add `MOZ_X11_EGL=1` for the first run to check that EGL works before changing `about:config`.

To diagnose a sandbox failure, add `MOZ_SANDBOX_LOGGING=1` and `NV_LOG=debug`. Firefox prints denied opens from the broker, for example `SandboxBroker: denied op=open ... path=/home/.../build/backend/nvidia_drv_video.so`, followed by `libva info: va_openDriver() returns -1`; no `nv-va:` lines appear because the driver never loaded. The log is very verbose, so redirect stderr and grep for `SandboxBroker: denied`, `libva info:` and `nv-va:`.

On Wayland, Firefox 162 can fail with `zwp_linux_buffer_params_v1 error 7` when `gfx.color_management.hdr` is set to `true`; the Linux default is `false`. That preference enables Firefox's native compositor and direct NV12 attachment. Mutter imports the chroma plane as `DRM_FORMAT_GR88`, which NVIDIA EGL rejects with `EGL_BAD_MATCH` because it only accepts `DRM_FORMAT_RG88`. Keep `gfx.color_management.hdr` at `false`, or set `gfx.webrender.compositor` to `false` if you need to keep the HDR preference, and restart Firefox. Firefox then uses its RGB WebRender path while still decoding through VA-API, with no Wayland protocol error. The same failure occurs with the distribution `nvidia_drv_video.so`, so it is not a driver regression. Newer Firefox builds contain the [NVIDIA YUV direct-composition workaround](https://bugzilla.mozilla.org/show_bug.cgi?id=2076178).

`NV_LOG=info` prints the selected decode GPU and driver setup to stderr. Use `NV_LOG=debug` for per-picture calls and decoder selection. While a video plays, `nvidia-smi` should show a Firefox process using the decode engine (`C` in the `Type` column). On a multi-GPU system, `NVD_GPU=0` or `NVD_GPU=0x<gpu_id>` selects the decoder explicitly; otherwise the driver follows the NVIDIA DRM fd passed by Firefox. Set `NVD_SPLIT_PLANES=1` only if a Vulkan client displays corrupted colors with the default single DMA-BUF export.

H.264, HEVC, VP8, VP9 and AV1 are the browser playback targets. Legacy VA-API profiles such as MPEG-2, MPEG-4, H.263 and VC-1 are implemented for VA clients and may be rejected by Firefox itself.

### Chrome and Chromium setup

Leave `NVD_SPLIT_PLANES` unset on X11. Chrome’s Vulkan importer expects both planes in one DMA-BUF. Separate objects can [crash the GPU process](docs/va-vulkan-import.md#chrome-x11-split-plane-crash).

Chrome and Chromium on X11 use ANGLE's OpenGL backend by default. That backend cannot import the NV12 and P010 DMA-BUFs the driver exports, so Chrome tries its image processor and falls back to software. Enable ANGLE's Vulkan backend so the driver's native surfaces can be rendered zero-copy on X11. Do not pass `--use-angle=gl`; it overrides the Vulkan backend and returns to software decoding.

Launch Chrome or Chromium from a terminal with the local driver selected:

```sh
LIBVA_DRIVER_NAME=nvidia \
LIBVA_DRIVERS_PATH="$PWD/build" \
NV_LOG=info \
google-chrome \
  --enable-features=Vulkan,DefaultANGLEVulkan,VulkanFromANGLE,AcceleratedVideoDecodeLinuxGL,AcceleratedVideoDecodeLinuxZeroCopyGL,VaapiOnNvidiaGPUs,VaapiIgnoreDriverChecks
```

Replace `google-chrome` with `chromium-browser` or `chromium` if that is the installed browser. The three Vulkan features are required on X11; `AcceleratedVideoDecodeLinuxGL` and `AcceleratedVideoDecodeLinuxZeroCopyGL` are kept for older Chrome builds even though current builds enable the first by default. No sandbox-disabling flag is needed when the Vulkan path is selected.

On Wayland, do not use the ANGLE Vulkan flags above. Chrome 159 and Chromium 159 on NVIDIA render a black window with ANGLE Vulkan even though VA-API decoding runs. Use ANGLE's OpenGL backend instead:

```sh
LIBVA_DRIVER_NAME=nvidia \
LIBVA_DRIVERS_PATH="$PWD/build" \
NV_LOG=info \
google-chrome \
  --ozone-platform=wayland \
  --use-gl=angle \
  --use-angle=gl \
  --disable-features=Vulkan \
  --disable-gpu-sandbox \
  --enable-features=AcceleratedVideoDecodeLinuxGL,AcceleratedVideoDecodeLinuxZeroCopyGL,VaapiOnNvidiaGPUs,VaapiIgnoreDriverChecks
```

The `--disable-gpu-sandbox` flag is required for this local driver's VAAPI path in the ANGLE GL configuration; renderer sandboxing is unchanged. Chrome may still log `'--ozone-platform=wayland' is not compatible with Vulkan`; the message is harmless with this configuration.

`NV_LOG=debug` prints per-picture `vaBeginPicture`/`vaEndPicture` calls and the selected decoder. While a video plays, `nvidia-smi` should show the browser process using the decode engine (`C` in the `Type` column). On a multi-GPU system, `NVD_GPU` selects the decoder as described for Firefox above. Use the same generated codec test page described below.

On GeForce RTX 5070 with driver 620.85.02 and an X11 session, Chrome 159.0.8154.58 decoded H.264 High 8-bit, HEVC Main 8-bit, VP8 8-bit, VP9 Profile 0 8-bit, VP9 Profile 2 10-bit and AV1 Main 8/10-bit through this driver. Chromium 159.0.8154.58 decoded H.264 High 8-bit through the same setup. H.264 High 10-bit fell back to software, and Chrome reported no supported stream for HEVC Main 10.

On GNOME Wayland with Mutter 50.6 and the same driver, Chrome 159.0.8154.58 and Chromium 159.0.8154.58 both used the driver through the ANGLE GL command above for H.264 High 8-bit, HEVC Main 8-bit, VP8 8-bit, VP9 Profile 0 8-bit, VP9 Profile 2 10-bit and AV1 Main 8/10-bit. A captured H.264 High frame at 2 seconds matched the X11 hardware frame exactly for both browsers. H.264 High 10-bit did not use VA-API, and HEVC Main 10 reported no supported streams.

To exercise the browser path, generate the compat fixtures and serve the test page. The page generator creates its own colour bars with FFmpeg. Set `VA_API_NVIDIA_SAMPLES` to reuse an existing directory of `smptebars_*` clips. The [full playback sample target](docs/va-playback.md#generate-the-full-inventory) also builds this page.

```sh
meson compile -C build compat-samples
samples/gencodec-test.sh build/codec-test
python3 -m http.server -d build/codec-test 8000
```

Open `http://localhost:8000/` in the browser instance launched above and select a codec profile.

## Run VA-API application playback tests

Meson can run FFmpeg, GStreamer, Firefox and Chrome or Chromium against the
VA-API driver built from this checkout. These tests are opt-in. Meson builds
the driver and the runner selects it without a system-wide install.

After [fetching the NVIDIA headers](#build), start with the three default
clips (H.264, VP9 and AV1). The default route, `auto@128`, selects the
NVIDIA decoder automatically and uses `/dev/dri/renderD128` for the VA
display. Check the render node number on your machine before running.

```sh
b=build/playback
meson setup "$b" -Dplayback_apps=ffmpeg,gstreamer,firefox,chrome
meson compile -C "$b" compat-samples
meson test -C "$b" --suite playback --list
meson test -C "$b" --suite ffmpeg --print-errorlogs
```

Use `--suite playback` to run all configured applications or replace
`ffmpeg` with an application name. The `chrome` option also covers Chromium.
Browser tests open temporary profiles on your desktop or start headless
Weston when no desktop is available. **Use trusted clips.** The runner
disables Firefox's RDD sandbox by default to load the build-tree driver.

### Select GPUs, environment variables and clips

Meson registers one test per combination. For example, to decode on
`/dev/nvidia0` and test two presentation devices with and without split planes,
run the following commands in the same shell.

```sh
meson setup --reconfigure "$b" \
  -Dplayback_routes=0@129,0@128 \
  -Dplayback_envs=default,split+NVD_SPLIT_PLANES=1 \
  -Dplayback_samples=h264-ip.h264,vp9-inter.ivf
meson test -C "$b" --suite playback --list
meson test -C "$b" 'firefox-0@129-split-h264-ip.h264'
```

The number before `@` is the NVIDIA minor passed to `NVD_GPU`. The number
after it is the DRM render node suffix. Each environment has a label followed
by zero or more `+KEY=value` settings. Meson omits split-plane cases for
Chrome and Chromium because of a [GPU process crash](docs/va-vulkan-import.md#chrome-x11-split-plane-crash).

### Run the full sample set

Generate the clips before reconfiguring. Meson reads the inventory at setup
time and keeps your application, route and environment selections.

```sh
meson compile -C "$b" playback-samples
meson setup --reconfigure "$b" -Dplayback_samples=all
meson test -C "$b" --suite playback --logbase playback
```

Cases run serially. Check `$b/meson-logs/playback.txt` for individual results.
A pass requires successful hardware decode submissions on the requested
route. Playback tests do not compare displayed pixels. See the
[playback guide](docs/va-playback.md) for dependencies, sample downloads,
per-application checks, private Xorg and Weston setup, and known failures.

## Run the compatibility tests

Use your normal user account with access to the NVIDIA devices and DRM render node. The display checks need NVIDIA DRM modesetting enabled. To generate the test videos and reference frames, use an FFmpeg build with libx264, libx265, libvpx, libaom, SVT-AV1 and dav1d.

```sh
meson compile -C build compat-samples
./build/nvdec_compat
```

Generate the samples once. The command uses `curl` to download the VC-1 sample from FFmpeg FATE and `sha256sum` to verify it. For offline generation, set `VC1_FATE_SAMPLE` to the absolute path of a local copy of `SA00050.vc1`.

On a multi-GPU system, add `--minor 1` to test only `/dev/nvidia1`, for example. Use `./build/nvdec_compat --info-only` to collect inventory without generating samples or submitting decode jobs.

The report records the Git revisions used to build the tester and both NVIDIA header repositories. Add `--verbose` for full class and engine lists, pixel comparison statistics and surface modifiers. Each decoder test runs in a separate process with a 30-second timeout. Increase it with `--timeout 60` on slower machines.

### Headless and SSH sessions

The display tests use offscreen EGL. No display server is required. Before a display test,
the tester opens the matching DRM render node for reading and writing and
checks NVIDIA DRM allocation support. If access is denied, the report shows
the device path, group and mode when available. Decode and DMA-BUF checks
are skipped for that GPU. You can still [capture NVDEC traces](#capture-a-trace-and-report-a-problem)
if the NVIDIA driver and FFmpeg can access the GPU.

Check permissions in the session that runs the tester. Substitute the path
from the report if it differs.

```sh
id
ls -l /dev/dri/renderD128
getfacl /dev/dri/renderD128
```

A graphical login can have a session ACL that an SSH login lacks. If the
node grants access to the `render` group, ask your administrator about
joining it and start a fresh login session after any membership change.
If file permissions already allow access, check container or sandbox device
restrictions.

### Reading the summary

```text
  GPU 0 summary  PASS
    Decode       26 passed, 0 failed, 0 skipped, 484 frames
    Validation   2 passed, 0 failed, 0 skipped
    DMA-BUF      PASS  8/8 exported, 5 imported, 3 unadvertised rejections, 0 skipped

Overall PASS  GPUs=1 failures=0
```

| Result | Meaning |
| --- | --- |
| `PASS` | All requested checks ran successfully. Reports from working systems are welcome. |
| `PARTIAL` | Some decoding passed and other checks or GPUs were skipped. Check the sample files, GPU profile and render node access. |
| `UNTESTED` | No decode test ran successfully and there were no failures. This is expected with `--info-only`. For an unknown driver branch or GPU profile, capture a trace below. |
| `FAIL` | A check failed, crashed or timed out, or GPU discovery failed. Capture a trace and include the error in your issue. |

The frame count covers passing decode tests. EGL can reject formats it did not advertise without failing the DMA-BUF test.

## Capture a trace and report a problem

**Tracing works on Wayland and headless systems without X11 or XWayland.** After generating samples, run the command below to collect the compatibility report and per-video NVDEC traces in one archive. You can do this even on an unverified GPU.

Tracing needs FFmpeg with CUDA/NVDEC acceleration and the NVIDIA driver's `libcuda` and `libnvcuvid`. The direct tests run independently of these libraries.

```sh
./build/trace-nvdec -o nvdec-traces.tar.gz
tar -xOzf nvdec-traces.tar.gz report.txt capture.txt
```

On multi-GPU systems the tracer runs each video once per reported NVIDIA GPU. To test and trace only `/dev/nvidia1`, use the following command.

```sh
./build/trace-nvdec --minor 1 -o gpu1-traces.tar.gz
```

The tracer matches CUDA devices by PCI address and checks the GPU behind the captured decoder commands. It respects `CUDA_VISIBLE_DEVICES`. A hidden, ambiguous or mismatched GPU makes the batch `INCOMPLETE`. Check `capture.txt` and `cuda-devices.txt` in the archive.

Use a new filename for each run. If the tracer reports `INCOMPLETE`, it still keeps the archive. Check `report.txt` for compatibility failures and `capture.txt` for the list of usable traces. A capture marked `PASS` means the commands were recorded successfully.

**Review the archive before sharing it.** Logs can contain local paths, memory addresses and fragments of video data. Use the generated test videos to avoid sharing private recordings.

[Open a compatibility report](https://github.com/elFarto/nvdec-compat/issues/new?template=compatibility.yml), attach the reviewed `nvdec-traces.tar.gz`, and mention your Linux distribution, the command you ran and any errors. If no archive was created, paste the terminal output instead.

## Further reading

- [Compatibility options, reference frames and tracing with mpv](docs/nvdec-compat.md)
- [Codec and feature coverage](docs/nvdec-codec-coverage.md)
- [GPU and driver compatibility](docs/rm-portability.md)
- [Proposed VA-API driver design and object lifetimes](docs/va-api-design.md)
