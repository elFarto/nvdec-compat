# Direct NVIDIA VA-API driver

This Linux driver lets VA-API applications decode video on NVIDIA GPUs.
It submits work directly to the NVIDIA kernel driver without CUDA, CUVID
or VDPAU. A separate tracer records NVIDIA's own decoder submissions to
help bring up new hardware.

See [tested GPUs](docs/rm-portability.md#tested-gpus) and [codec coverage](docs/nvdec-codec-coverage.md).

## Build

From the repository root, fetch NVIDIA's headers and build the driver and tracer.

```sh
./fetch-nvidia.sh
meson setup build
meson compile -C build
```

Use x86-64 Linux with glibc, a GNU C23 compiler, Meson 1.3+ and
[libva 2.23+](https://github.com/intel/libva/releases/tag/2.23.0) (VA-API 1.23+).
Older headers lack `VAProfileH264High422`. Check the API version with
`pkg-config --modversion libva`.

Run the first command for your distribution. Uncomment the second for
compatibility testing and both extra commands for the full regression suite.

### Required Packages

**Fedora 44**

```sh
sudo dnf install git gcc meson ninja-build python3 pkgconf-pkg-config kernel-headers libdrm-devel libva-devel
# sudo dnf install curl ffmpeg libglvnd-devel  # compatibility
# sudo dnf install ffmpeg-devel mesa-libgbm-devel libva-utils gstreamer1-plugins-bad-free-devel  # regression
```

For testing, use [RPM Fusion's full FFmpeg](https://rpmfusion.org/Howto/Multimedia).
Fedora's `ffmpeg-free` lacks required encoders.

**Ubuntu 26.04 or Debian with libva 2.23+** (Debian 13 ships [2.22](https://packages.debian.org/trixie/libva-dev))

```sh
sudo apt install git build-essential meson ninja-build python3 pkg-config libdrm-dev libva-dev
# sudo apt install curl ffmpeg libegl-dev libgl-dev libgles-dev  # compatibility
# sudo apt install libavutil-dev libgbm-dev vainfo libgstreamer-plugins-bad1.0-dev  # regression
```

**Arch Linux**

```sh
sudo pacman -S --needed git base-devel meson ninja python libdrm libva
# sudo pacman -S --needed curl ffmpeg libglvnd  # compatibility
# sudo pacman -S --needed mesa libva-utils gst-plugins-bad-libs  # regression
```

## Run the VA-API hardware checks

Enable NVIDIA DRM modesetting (`nvidia-drm.modeset=1`). Your user needs
access to the NVIDIA devices and the DRM render node. Replace `128` with
the suffix of your render node, such as `129` for `/dev/dri/renderD129`.

```sh
meson setup --reconfigure build -Dtest_groups=compat -Dtest_routes=auto@128
meson test -C build --suite compat --print-errorlogs
```

Meson prepares eight short clips automatically, including a checksum-verified
VC-1 download. The tests use the local build. MPEG-2 checks decode and DRM
export. The other seven compare displayed pixels through EGL. Check which
profiles were skipped. See the [testing guide](docs/testing-infrastructure.md)
for multi-GPU routes and regression tests.

## Capture a trace and report a problem

Tracing works headlessly even when the VA driver fails. It requires FFmpeg
with NVDEC support and NVIDIA's `libcuda` and `libnvcuvid`.

```sh
meson compile -C build trace-compat
```

This prepares the same clips and prints the path to a new archive. To trace
only `/dev/nvidia1`, prefix the command with `NV_TRACE_MINOR=1`.

**Review the archive before sharing.** It can contain local paths, memory
addresses and video fragments. Check `report.txt` and `capture.txt`, then
[open a compatibility report](https://github.com/elFarto/nvdec-compat/issues/new?template=compatibility.yml)
with the archive, distribution and test results. [Tracing details](docs/rm-tracer.md)

## Run Firefox or Chrome

Use a native browser package and close existing browser processes first.
Run the commands from the repository root. To verify decoding, play a video
and look for `vaEndPicture` lines with `-> 0` in the terminal.

**Note:** This driver is named the same as the existing nvidia-vaapi-driver, so will 
overwrite it if it's installed. Be sure to backup any existing files before copying the 
new driver. 

### Firefox setup

In `about:config`, set `media.hardware-video-decoding.force-enabled` to
`true`. Install the module in its own directory so Firefox's decoder sandbox
can read it without replacing the distribution's driver.

```sh
driverdir="$(pkg-config --variable=driverdir libva)/nvdec-compat"
sudo install -Dm755 build/nvidia_drv_video.so "$driverdir/nvidia_drv_video.so"
LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$driverdir" NVD_LOG=debug firefox
```

On X11, add `MOZ_X11_EGL=1` if Firefox is not using EGL.

### Chrome and Chromium setup

Use `chromium` in place of `google-chrome` if appropriate. Leave
`NVD_SPLIT_PLANES` unset to avoid a [GPU process crash](docs/va-vulkan-import.md#chrome-x11-split-plane-crash).

**X11**

```sh
LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$PWD/build" NVD_LOG=debug \
google-chrome --enable-features=Vulkan,DefaultANGLEVulkan,VulkanFromANGLE,AcceleratedVideoDecodeLinuxGL,AcceleratedVideoDecodeLinuxZeroCopyGL,VaapiOnNvidiaGPUs,VaapiIgnoreDriverChecks
```

**Wayland**

```sh
LIBVA_DRIVER_NAME=nvidia LIBVA_DRIVERS_PATH="$PWD/build" NVD_LOG=debug \
google-chrome --ozone-platform=wayland --use-gl=angle --use-angle=gl --disable-features=Vulkan \
    --enable-features=AcceleratedVideoDecodeLinuxGL,AcceleratedVideoDecodeLinuxZeroCopyGL,VaapiOnNvidiaGPUs,VaapiIgnoreDriverChecks
```

On Wayland, some builds also require `--disable-gpu-sandbox`. This reduces
isolation. Use it only for [trusted local playback tests](docs/va-playback.md#interpret-results).
