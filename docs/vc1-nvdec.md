# Direct VC-1 decode and EGL import

The compatibility suite decodes the first 12 displayed pictures of the FFmpeg FATE `SA00050.vc1` sample. It is a 320×240 progressive 8-bit 4:2:0 Advanced Profile elementary stream. The fixture has one I picture, six coded P pictures and five skipped pictures. The suite compares each native EGL render against FFmpeg's software-decoded NV12 reference by default or a VDPAU download with `--vdpau-reference`. [FFmpeg FATE VC-1 samples](https://fate-suite.ffmpeg.org/vc1/)

```sh
meson setup build
meson compile -C build
meson compile -C build compat-samples
./build/nvdec_compat
```

The sample target checks the downloaded source by SHA-256, extracts 12 pictures with stream copy and generates the independent pixel reference. Set `VC1_FATE_SAMPLE` to a local copy of `SA00050.vc1` for offline generation. Generated media live in `samples/compat` and are ignored by Git.

To generate both references on a machine with a working VDPAU display, run the following commands. The direct test reads the selected file and uses the kernel driver for decode.

```sh
sh samples/genvc1.sh --vdpau
./build/nvdec_compat --vdpau-reference
```

## Pascal and Blackwell traces

All 12 pairs of VDPAU setup dumps matched byte for byte. The trace covers 512 bytes from the setup base to the slice table. The in-tree `nvdec_vc1_pic_s` occupies 404 bytes of that region. The two drivers emitted the same NVDEC method sequence on every picture.

| Captured command or layout | GTX 1060 / 580.196.11 | RTX 5070 / 615.78.08 |
|---|---|---|
| FIFO / decoder | C06F / C2B0 | CA6F / CFB0 |
| Application / watchdog | 2 / `0x0fffffff` | Same |
| Control / execute | `0x12092` / 0 | Same |
| Host acquire packet | 5 words, `0x1001` | 6 words, `0x1000` |
| Picture including acquire and releases | 51 words | 52 words |
| NVDEC slot / completion releases | 1 / `0x101` | Same |
| Native NV12 modifier on both planes | `0x03000000004fe011` | `0x0300000000606011` |

The [channel layer](../src/compat/channel.c) handles the FIFO differences. The captured GPU addresses vary, but their relationships match. History begins `0x200` bytes after picture scratch and co-located data begins `0x3c00` bytes after history. Slots 0 and 2 and the display methods all point to the current destination. Slot 1 points to the same surface on the I picture and to the preceding reconstruction on each subsequent picture, including skipped pictures. The direct test uses one completion fence per picture and checks firmware status before sampling.

## Submission and surfaces

1. Read Advanced Profile sequence and entry-point start codes. GStreamer parses the unescaped headers for the descriptor and classifies each picture. NVDEC receives the original start-coded picture and parses the compressed syntax itself. The fixture uses a single offset-table entry at zero, and the submission includes the 16-byte zero padding observed in both traces. [Firmware descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L1013) [Direct VC-1 implementation](../src/compat/decode/vc1.c)
2. Select VC-1 application 2. Bind the picture setup, compressed stream, slice offsets, picture scratch, history, co-located data and status. For each P or skipped picture, bind the preceding reconstruction as the forward reference. The current picture and reference occupy separate slots. The decode fence and firmware status gate presentation. [NVDEC methods](../open-gpu-doc/classes/video/clc9b0.h)
3. Use KBL with two GOBs per block and `output_memory_layout=0` for progressive NV12. The luma and chroma methods receive the same slot base, and the descriptor provides the UV offset. Export both VRAM slots through NVIDIA DRM PRIME and import them as NV12 with the device-specific modifier above, a 320-byte pitch on both planes, and UV at `0x14000`. The synchronous EGL comparison finishes before a slot is reused. [DMA-BUF export](../src/compat/dmabuf.c) [EGL comparison](../src/compat/dmabuf_display.c)

Both GPUs matched their own VDPAU reference on all 12 displayed frames with zero RGB pixel differences. The VDPAU NV12 downloads also matched the software reference byte for byte. The two original VRAM allocations serve as decode targets, references and EGL images. The implemented subset covers progressive Advanced Profile I/P and skipped pictures. WMV3 framing, B/BI pictures, interlacing, range remapping, multiple slices and other dimensions need separate work.

## Kepler on R470

The [GTX 760 trace](nvdec-compat.md#gtx-760-trace-on-r470) runs the same progressive Advanced Profile fixture through MSVLD and MSPDEC. The [Kepler path](../src/compat/decode/vc1_kepler.c) submits a 24-byte compact BSP header with macroblock-padded dimensions and no tile-format flags, followed by the compact MSPDEC descriptor. MSVLD uses setup methods `0x500` through `0x514` with a `0x4c000`-byte ring and a `0x100`-byte bucket. MSPDEC uses the shared `0x700`/`0x710`/`0x714`/`0x718`/`0x71c`/`0x720`/`0x724` sequence. Both reference slots at `0x730` and `0x734` point to the preceding picture; the first I picture binds both to its own destination.

The compact descriptor carries bucket size `3 * width_mb`, ring size, strides, plane offsets, dimensions and the profile/entry-point flags. The trace populates the otherwise reserved word at `+0x04` with the aligned frame height. The path reuses the shared two-surface NV12 field-tile comparison and is awaiting hardware verification on the GTX 760.
