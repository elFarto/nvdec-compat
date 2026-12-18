# Direct H.264 decode and EGL import

The compatibility suite decodes a 640×360 progressive 8-bit 4:2:0 Constrained Baseline Annex B stream with one slice per picture, picture order count type 2 and one short-term reference. The stream has one IDR followed by eleven P pictures, so it displays in decode order. GStreamer parses the SPS, PPS and slice headers. The application submits the compressed slices to NVDEC through RM. FFmpeg supplies an NV12 reference using its software decoder by default or VDPAU with the option below.

```sh
meson setup build
meson compile -C build
meson compile -C build compat-samples
./build/nvdec_compat
```

To generate the VDPAU reference on a system with a working VDPAU display, run the following from the project root.

```sh
./samples/gencompat.sh --vdpau
./build/nvdec_compat --vdpau-reference
```

## Kepler on R470

The GTX 760 (GK104, driver 470.256.02) uses the same Annex B parser and
reference tracking as newer GPUs. Its [split decoder](../src/compat/decode/h264_kepler.c)
submits separately to MSVLD and MSPDEC on the two [A06F channels](rm-portability.md#mpeg-2-on-kepler).
The commands follow the [GTX 760 capture](https://github.com/elFarto/nvdec-compat/issues/3#issuecomment-7704032515).
Nouveau's [bitstream](https://github.com/chaotic-cx/mesa-mirror/blob/main/src/gallium/drivers/nouveau/nouveau_vp3_video_bsp.c)
and [reconstruction](https://github.com/chaotic-cx/mesa-mirror/blob/main/src/gallium/drivers/nouveau/nouveau_vp3_video_vp.c)
layouts helped identify the fields.

* MSVLD takes the SPS and PPS fields as individual words at the address
  supplied to method `0x400`. The stream has a three-byte start code,
  the slice NAL and two padded end-of-stream markers. The single slice
  starts at offset zero. Methods `0x404` through `0x418` describe the
  intermediate parameters, ring and macroblock history.
* MSPDEC takes a 0x220-byte picture setup at method `0x710`. Its first
  0x30 bytes describe dimensions, pitches, field offsets and scratch sizes.
  The remaining bytes match the packed flags through the end of the scaling
  lists in NVIDIA's [nvdec_h264_pic_s](../open-gpu-doc/classes/video/nvdec_drv.h).
  The decoded picture buffer starts at offset 0x40 and the scaling lists
  start at 0x140.
* Two surfaces alternate between destination and short-term reference.
  The current picture and its co-located motion data use the same slot
  index. The first three addresses start at `0x72c` and the remaining
  fourteen at `0x400`. Unused entries point at the current picture.
  The verifier reads the field-separated NV12 tiles directly from system
  memory. This path skips EGL and DMA-BUF.

All 12 pictures matched the FFmpeg software and pre-generated VDPAU
references exactly. A separate FFmpeg CUDA hardware download on the
GTX 760 matched both references. An additional moving testsrc2 run used
70 frames and a fixed 35-frame GOP with the same Baseline settings.
It matched FFmpeg software across four frame number wraps and a second
IDR. These tests cover one reference and one slice per progressive I/P
picture. B pictures, multiple references and other profiles remain untested.

## Pascal and Blackwell traces

The GTX 1060 (GP106, 580.196.11) and RTX 5070 (GB205, 615.78.08) VDPAU captures used the same Annex B input. All 12 pairs of setup dumps matched byte for byte. Each dump spans 768 bytes up to the slice offsets at `+0x300`. The in-tree `nvdec_h264_pic_s` occupies 764 bytes. The remaining four bytes are outside the struct. No earlier descriptor variant was needed for this fixture.

| Captured command | GP106 | GB205 |
|---|---|---|
| FIFO / decoder | C06F / C2B0 | CA6F / CFB0 |
| Application / watchdog / control | 3 / `0x0effffff` / `0x2053` | Same |
| Host acquire word order | VA high, low, value, `0x1001` | VA low, high, value, zero, `0x1000` |
| Acquire plus NVDEC picture commands | 103 words | 104 words |
| NVDEC execute / slot release / completion release | 0 / 1 / `0x101` | Same |
| Native NV12 modifier on both planes | `0x03000000004fe011` | `0x0300000000606011` |

Picture 10 crossed the pushbuffer wrap. Its two segments contained 89 and 14 words on Pascal and 80 and 24 on Blackwell. Excluding the intervening host release and joining the segments gives the same NVDEC method sequence on both GPUs for every picture. VDPAU sets the macroblock history address, control, stream, picture index, setup, slice offsets, co-located data and history. It writes all 17 luma and 17 chroma bases before execution. Each slot uses the same base for both planes. The first two slots alternate the destination and previous reference. Pascal reused the first two destination addresses for pictures 11 and 12. Blackwell used 12 distinct destinations in this run.

The [direct implementation](../src/compat/decode/h264.c) waits for completion and finishes sampling before reusing a surface. It binds only the two needed slots, requests firmware status and waits on one release per picture. This works with the shared [channel implementation](../src/compat/channel.c) on both profiles.

## Submission and references

1. Allocate the profile’s C2B0 or CFB0 NVDEC object on the existing channel and select H.264 application 3. Allocate a mapped scratch buffer for the NVIDIA picture descriptor, slice offsets, bitstream, history, macroblock history, co-located motion data and status. [Channel setup](gpu-initialization.md) [H.264 application and methods](../open-gpu-doc/classes/video/clc9b0.h)
2. Populate `nvdec_h264_pic_s` from the active SPS, PPS and slice header. Bind the bitstream and the offset of its single Annex B slice. The CFB0 trace included 16 bytes past the slice. The direct path zero-fills this padding. The observed history sizes and watchdog value come from the trace for this geometry. [Firmware descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L873) [Implementation](../src/compat/decode/h264.c)
3. Alternate between two picture slots and give the current picture its own co-located index. For each P picture, install the preceding picture as a short-term frame in the DPB and retain its surface and co-located data. The luma and chroma methods take the same allocation base for each slot. The descriptor supplies the chroma offset. Wait for the NVDEC fence and check the completed macroblock count and error status before sampling.
4. Use KBL, `gob_height=0`, `output_memory_layout=0` and 640-byte pitches. Export each original VRAM allocation as a PRIME DMA-BUF and import it once into EGL as NV12 with the modifier reported for that GPU above, Y at offset zero and UV at `0x3c000`. The synchronous EGL comparison completes before a slot is reused. Decode, reference reads and EGL sampling share the two allocations. [DMA-BUF export](../src/compat/dmabuf.c) [EGL comparison](../src/compat/dmabuf_display.c)

All 12 displayed frames on each GPU had zero differing RGB pixels against VDPAU, with two EGL imports per run. The NV12 files downloaded through VDPAU on both machines also matched the software reference byte for byte. This verifies the visible result through standard EGL sampling. Main and High profiles, B pictures, multiple slices and larger reference pools are outside the current implementation.
