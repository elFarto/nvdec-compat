# Direct HEVC decode and EGL import

The compatibility suite decodes a generated 640×360 progressive 8-bit 4:2:0 Main Annex B stream. It contains an IDR followed by eleven single-slice P pictures with one active past reference and no display reordering. GStreamer parses the parameter sets and slice headers. The Linux NVIDIA kernel driver submits the compressed pictures to NVDEC without CUVID or VDPAU. The suite independently decodes the same fixture with FFmpeg and compares the native EGL output for every frame.

```sh
meson setup build
meson compile -C build
meson compile -C build compat-samples
./build/nvdec_compat
```

For the hardware comparison, generate the reference on the target machine with a working VDPAU display. FFmpeg downloads VDPAU output into `samples/compat/hevc-ip.vdpau.nv12`. Only the reference generation needs VDPAU.

```sh
./samples/gencompat.sh --vdpau
./build/nvdec_compat --vdpau-reference
```

## Pascal and Blackwell traces

The VDPAU captures used identical input bytes. The following values apply to the 640×360 Main fixture. Select the HEVC layout by the decoder class allocated by the channel. The FIFO class determines host synchronization independently.

| VDPAU setting | GTX 1060 / 580.196.11 | RTX 5070 / 615.78.08 |
|---|---|---|
| FIFO / decoder | C06F / C2B0 | CA6F / CFB0 |
| Application / control / execute | 7 / `0x2057` / `0x100` | Same |
| Host acquire including packet header | 5 words | 6 words |
| Picture including acquire and both NVDEC releases | 103 words | 108 words |
| Intra-top buffer `0x4c8` and unnamed method `0x4dc` | Absent | Both bound |
| `reserved6` at byte `0x71` | 0 | 9 |
| `v1.hevc_main10_444_ext.HevcFltAboveOffset` at `0xf0` | `0x1f28` | `0x1f95` |
| `v1.hevc_main10_444_ext.HevcSaoAboveOffset` at `0xf4` | `0x20ae` | `0x251c` |
| DRM modifier for both NV12 planes | `0x03000000004fe011` | `0x0300000000606011` |

The table records VDPAU placement. The direct decoder uses `0x1f95` and `0x251c` on both classes, in 256-byte units from the filter buffer. Using the larger layout on GP106 passed all 12 frames with zero differing RGB pixels. The required region sizes for other geometries remain unverified.

Across all 12 picture pairs, only those two fields and `reserved6` differed within the public `nvdec_hevc_pic_s` (size `0x114`). The tracer captured a 4096-byte region per picture. Byte `0x11c` outside the struct was zero on Pascal and six on Blackwell. Its purpose is unknown. The direct implementation leaves that byte zero on both GPUs.

For the command comparison, join split picture submissions across ring wrap and exclude independent host releases. The NVDEC method order matches on all 12 pictures after accounting for the two extra Blackwell bindings. VDPAU writes 17 luma and 17 chroma bases with UV at `+0x3c000` for every slot. The serial direct test binds four slots, requests NVDEC status and waits on a single completion fence.

## Submission and references

1. Open the selected C2B0 or CFB0 decode object and select HEVC application 7. Allocate mapped scratch for the NVIDIA picture descriptor, bitstream, scaling and tile tables, filter and SAO data, intra-top data, co-located motion data and status. The Blackwell HEVC trace also binds method `0x4dc` to writable scratch. The public class headers do not identify its purpose. [GPU initialization](gpu-initialization.md) [NVDEC method definitions](../open-gpu-doc/classes/video/clc9b0.h)
2. Populate `nvdec_hevc_pic_s` from the active SPS, PPS and slice. The bitstream holds a start code followed by the slice NAL. The single-tile geometry table contains the width and height in CTUs. The scratch stride and filter, SAO and bitstream-control offsets use the shared 640×360 layout above. [Firmware descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L353) [HEVC implementation](../src/compat/decode/hevc.c)
3. Resolve the negative short-term references by picture order count and retain the slots listed in the reference picture set. Populate the initial list and POC differences in the firmware descriptor. Bind luma and chroma VAs independently and use the same slot for the corresponding motion data. Wait for the NVDEC fence and check the decoded macroblock count and firmware error fields.
4. Use KBL, two GOBs per block, and the class-specific value in `reserved6` at byte `0x71` of the picture descriptor. Export the existing decode/reference VRAM as a PRIME DMA-BUF and import it as NV12 with the modifier reported for that device. Both planes have a 640-byte pitch, with Y at zero and UV at `0x3c000`. EGL completes its readback before the slot can be reused. [DRM export](../src/compat/dmabuf.c) [EGL comparison](../src/compat/dmabuf_display.c)

## Verification

On both GPUs, all 12 frames in display order matched the native EGL rendering of the local VDPAU reference with zero differing RGB pixels. Both VDPAU NV12 downloads matched the FFmpeg software reference byte for byte. The fixture used three of the four allocated VRAM slots. The display path used the same allocations as decode and prediction.

## Blackwell layout experiment

On Blackwell with `reserved6=0` and the same geometry, native YUV EGL sampling showed mismatches. The raw-byte test with the four-row GOB address map matched FFmpeg at every visible sample. Restoring `9` made native EGL sampling match again. A byte dump of the first frame with `9` matched the entire visible FFmpeg reference when read with the progressive MPEG-2 map, with eight rows per group, 8-byte luma groups and 16-byte UV groups. This establishes that the undocumented byte affects the reconstruction's address layout for this configuration. The meaning of its individual bits remains unknown.

Reading the `reserved6=9` dump with the VP9 KBL viewer applies the inverse of the address permutation observed when EGL reads a four-row KBL surface. Composing the measured NV12 EGL luma and chroma permutations with the four-row KBL address map gave the progressive MPEG-2 address for every visible byte. The UV permutation is its own inverse, so the two wrong interpretations read identical chroma bytes on the paired HEVC captures. The Y permutation is not its own inverse, and the two interpretations differ at 48,432 visible luma bytes for that frame. [Measured EGL plane addressing](vp9-nvdec.md#separate-nv12-egl-plane-imports)

The implemented subset uses Annex B, single-slice IDR/P pictures, one active short-term past reference and no reordering. Main 10, B pictures, tiles, WPP, multiple slices and other dimensions need separate work.
