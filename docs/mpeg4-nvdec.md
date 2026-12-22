# Direct MPEG-4 Part 2 decode and EGL import

The compatibility suite decodes two generated 640×360 progressive 8-bit 4:2:0 elementary streams. The Simple Profile fixture has one I-VOP and 11 P-VOPs. The Advanced Simple Profile fixture has two I-VOPs, four P-VOPs and ten B-VOPs. The suite compares the native EGL rendering of every decoded picture in display order. [Fixture generator](../samples/gencompat.sh) · [MPEG-4 Part 2 implementation](../src/compat/decode/mpeg4.c)

```sh
meson setup build
meson compile -C build
meson compile -C build compat-samples
./build/nvdec_compat

# With VDPAU available on the local X display
./samples/gencompat.sh --av1-variants --vdpau
./build/nvdec_compat --vdpau-reference
```

## Pascal and Blackwell traces

The VDPAU archives list the two streams in opposite orders. Matching by filename and picture index gives 12 Simple and 16 Advanced Simple picture pairs. Every NVDEC method sequence matched. All 28 pairs of 4096-byte setup capture windows were byte-identical. The public `nvdec_mpeg4_pic_s` occupies 368 bytes. The window also includes the beginning of the compressed stream at `+0x600`.

| VDPAU setting | GTX 1060 / 580.196.11 | RTX 5070 / 615.78.08 |
|---|---|---|
| FIFO / decoder | C06F / C2B0 | CA6F / CFB0 |
| Application / watchdog | 4 / `0x0effffff` | Same |
| Control / execute | `0x2044` / 0 | Same |
| Host acquire | 5 words ending in `0x1001` | 6 words ending in `0x1000` |
| Picture including acquire and both releases | 45 words | 46 words |
| Slot / completion release | 1 / `0x101` | Same |
| Native NV12 modifier for both planes | `0x03000000004fe011` | `0x0300000000606011` |

Both captures use the same reference relationships. The Advanced Simple sequence in decode order was `IPBBPBBPBBIBBPBB`. Every B-VOP bound the older reference at slot 1 and the newer reference at slot 2. Each slot used the same base for its luma and chroma methods. The direct test waits for each submission and checks that the number of displayed frames equals the number submitted after the last reference is presented.

## Submission and references

1. Bind the profile’s C2B0 or CFB0 decoder to the channel and select MPEG-4 application 4 and codec type 4. Set the macroblock timer and error concealment bits seen in the VDPAU capture. GStreamer parses VOL and VOP headers for dimensions, time increments, rounding and motion-vector range. NVDEC reads the original start-coded packet, including any headers preceding the VOP. Use one slice and append the 16 zero bytes included in the captured stream length. [NVDEC methods](../open-gpu-doc/classes/video/clc9b0.h) · [MPEG-4 descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L1213)
2. Bind the descriptor and bitstream along with picture scratch, history, colocated motion-vector storage and firmware status. The 640×360 capture used `0x400` bytes of picture scratch and `0x7800` bytes of history. The implementation reserves `0x2d400` bytes after the colocated binding, the interval to the first surface in the trace.
3. Bind destinations to surface index 0. For a P-VOP, bind the most recent reference at index 1. For a B-VOP, bind the past reference at index 1 and future reference at index 2. Compute `trd` from the reference timestamps and `trb` from the past reference to the B timestamp. Use both entries of each array for these progressive B-VOPs, as in the capture.
4. Retain two references and reuse the third slot for B-VOPs. Present those B-VOPs immediately after decode. A new reference makes the previous pending reference ready for display. Present the final pending reference at end of stream. The decoder waits for the NVDEC fence before each status check. It accepts CFB0 status 8 for B-VOPs only when the expected 920 macroblocks decoded, the error macroblock count is zero, and the slice-header status is zero. The accepted B-VOPs matched the VDPAU reference.

## NV12 layout and results

The direct path selects KBL and two GOBs per block, with current and reference layout fields set to zero. Bind luma and chroma methods to the same surface base and set the chroma offset in the descriptor. Export each displayed allocation through DRM PRIME and import as NV12 with the device-specific modifier above, a 640-byte pitch per plane and UV at `0x3c000`. The exact same VRAM serves as the reconstruction, reference and EGL image. [DRM export](../src/compat/dmabuf.c) · [EGL comparison](../src/compat/dmabuf_display.c)

Both GPUs matched their own VDPAU references with zero differing RGB pixels in all 28 frames. The Simple fixture used two EGL imports and Advanced Simple used three. The NV12 reference files from the two machines matched byte for byte. On the GTX 1060, VDPAU also produced identical NV12 bytes from `DX50` and `XVID` AVI remuxes of the Advanced Simple stream. Those remuxes preserve the elementary stream and do not exercise packed DivX syntax. The FFmpeg software reference uses its Xvid IDCT. Both fixtures had a maximum rendered RGB channel delta of 6 against software with a limit of 8. A separate Advanced Simple encode at quantizer 4 matched VDPAU exactly but showed isolated larger differences against software on B-VOPs. The software tolerance is specific to the generated regression streams.

The implemented subset covers coded rectangular I/P/B VOPs with H.263 quantization. DivX 4/5 streams can use this elementary path when they meet those constraints. Packed bitstreams, uncoded VOPs, short headers, quarter-pel, interlacing, custom matrices and legacy DivX 3/MS MPEG-4 require separate coverage.

## Kepler on R470

The [GTX 760 trace](nvdec-compat.md#gtx-760-trace-on-r470) uses the split MSVLD/MSPDEC engines for the same Simple and Advanced Simple fixtures. The [Kepler path](../src/compat/decode/mpeg4_kepler.c) submits the compact MSVLD BSP header with macroblock-padded dimensions and the MSPDEC descriptor at method `0x710`. MSVLD uses setup methods `0xe00` through `0xe14` with a `0xe1200`-byte ring and a `0x400`-byte bucket. MSPDEC uses the shared `0x700`/`0x710`/`0x714`/`0x718`/`0x71c`/`0x720`/`0x724` sequence and binds destination, forward and backward surfaces at `0x72c`, `0x730` and `0x734`.

The compact descriptor maps the public fields directly: strides and plane offsets, `trd`/`trb`, motion-vector range, rounding, picture type and flags. The trace also supplies the constant `+0x2c = 0x5a000` and `+0x30 = 0x2d0` words, named `unknown1` and `unknown2` until their meaning is established. The path shares the three-surface display-order comparison with the modern decoder and waits before comparing surfaces. On the GTX 760 with R470.256.02, the I/P fixture matched VDPAU exactly. The I/P/B fixture differed by one NV12 byte with an absolute delta of 3 across 16 frames. This occurred with both the original segmented and corrected contiguous MSVLD stream descriptors. Both fixtures passed the standard FFmpeg comparison.

## VA-API on NVDEC

The [VA frontend](../src/va/va/decode/mpeg4.c) accepts progressive Simple and Advanced Simple I/P/B pictures with H.263 quantization and one complete slice buffer per picture. FFmpeg starts the slice at the byte containing the first macroblock. The frontend reconstructs a VOP start code and header, choosing the unary time-base length to land on the supplied macroblock bit offset. Only the byte shared by header and payload needs merging. The VA TRB and TRD values supply direct prediction timing. FFmpeg handles display order.

The [NVDEC backend](../src/va/nvdec/mpeg4_nvdec.c) keeps co-located data in decoder-owned VRAM across bitstream reallocations. It reserves three history units per macroblock column and budgets 256 bytes per macroblock with an even row count for co-located data. This is a conservative allocation, and the minimum has not been established. Native presentation shares the NV12 reconstruction allocation.

Run the [EGL check](../tests/check-va-mpeg4.sh) after generating the compat samples. It needs FFmpeg with the libxvid encoder.

```sh
tests/check-va-mpeg4.sh build /dev/dri/renderD128
```

On RTX 5070 with R620.85.02, all 106 displayed frames passed the per-sample limit of 3 against FFmpeg software decoding with `-idct xvid`. Both compat streams also matched the saved VDPAU NV12 references exactly. The test imports both planes through EGL and checks every visible byte in display order. Other codecs retain exact comparison by default.

| Input | Displayed frames | Mean absolute NV12 error |
|---|---:|---:|
| Simple I/P | 12 | 0.013376 |
| Advanced Simple I/P/B | 16 | 0.006404 |
| DIVX and DX50 AVI remuxes | 16 each | 0.006404 |
| libxvid 352×288 AVI | 34 | 0.010699 |
| Advanced Simple 1920×1080 | 12 | 0.004890 |

The AVI remuxes test FourCC handling only. Packed DivX, DivX-specific rounding, legacy DivX 3, interlacing, sprite prediction, quarter-pel, data partitioning and MPEG quantization remain outside this coverage.
