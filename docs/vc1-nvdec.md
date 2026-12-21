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

Both GPUs matched their own VDPAU reference on all 12 displayed frames with zero RGB pixel differences. The VDPAU NV12 downloads also matched the software reference byte for byte. The two original VRAM allocations serve as decode targets, references and EGL images. The compatibility tool covers progressive Advanced Profile I/P and skipped pictures. WMV3 framing, B/BI pictures, interlacing, range remapping, multiple slices and other dimensions need separate work.

## Kepler on R470

The [GTX 760 trace](nvdec-compat.md#gtx-760-trace-on-r470) runs the same progressive Advanced Profile fixture through MSVLD and MSPDEC. The [Kepler path](../src/compat/decode/vc1_kepler.c) submits a 24-byte compact BSP header with macroblock-padded dimensions and no tile-format flags, followed by the compact MSPDEC descriptor. MSVLD uses setup methods `0x500` through `0x514` with a `0x4c000`-byte ring and a `0x100`-byte bucket. MSPDEC uses the shared `0x700`/`0x710`/`0x714`/`0x718`/`0x71c`/`0x720`/`0x724` sequence. Both reference slots at `0x730` and `0x734` point to the preceding picture; the first I picture binds both to its own destination.

The compact descriptor carries bucket size `3 * width_mb`, ring size, strides, plane offsets, dimensions and the profile/entry-point flags. The trace populates the otherwise reserved word at `+0x04` with the aligned frame height. The path reuses the shared two-surface NV12 field-tile comparison and is awaiting hardware verification on the GTX 760.

## VA-API on RTX 5070

The [VA frontend](../src/va/va/decode/vc1.c) accepts progressive Advanced
Profile I, P, B, BI and skipped pictures. It maps VA profile 3 to firmware profile 2,
keeps the escaped picture payload, and supplies one start code per slice.
The first uses `00 00 01 0d` and subsequent slices use `00 00 01 0b`.
Offsets include these markers. The VA bitplane buffer contains decoded
flags already present in compressed form in the payload. NVDEC parses them.
The [backend](../src/va/nvdec/vc1_nvdec.c) uses the compatibility decoder's
control word and combined NV12 slot bases, with pitches and field offsets
from the planned allocation. The same VRAM surfaces back prediction,
reconstruction and native EGL export.

### WMV3 framing

Simple and Main use VA sequence profiles 0 and 1 respectively. Both select
NVDEC profile 1. FFmpeg supplies sequence metadata from the container through
the VA picture parameters, including MULTIRES, SYNCMARKER, RANGERED and
MAXBFRAMES. A Main context can also accept Simple sequences.

The R620 CUVID trace for each WMV3 stream shows one raw packet at offset
zero. Preserve the full picture header and payload without scanning for
start codes or appending padding. Set `stream_len` to the packet length,
`prefixStartCode` to `00 00 01 0d` and `explicitEOSPresentFlag` to one.
The 16-byte `eos` field contains two copies of `00 00 01 0a 00 00 00 00`.
Surface binding, workspace sizing and submission use the same backend
as Advanced Profile.

### Workspace measurements

On x86-64 libnvcuvid.so.620.85.02 the sizing code at `0x3ad44–0x3ad8c`
sets picture scratch to 768 bytes, history to 768 bytes per macroblock
column, and co-located data to 192 bytes per macroblock rounded up to
a 256-byte boundary. The macroblock count includes an even number of
rows. The earlier VDPAU capture used 512 bytes of picture scratch.
The following sizes were checked in the running CUVID process before
allocation rounding and against the setup and method traces.

| FATE stream | Coded pixels | History units of 256 bytes | Co-located bytes | Frames matched |
|---|---|---:|---:|---:|
| SA00040 | 176×144 | 33 | 21,248 | 15 |
| SA00050 | 320×240 | 60 | 61,440 | 30 |
| SA10091 | 720×480 | 135 | 259,328 | 30 |
| SA20021 | 704×480 | 132 | 253,440 | 60 |

The driver packs these regions into one decoder-owned VRAM allocation.
It stays mapped across pictures independently of the growable input
mapping. The co-located data must survive until all B pictures using the latest
anchor have finished decoding.

### B and BI pictures

For progressive VC-1 in decode order, one co-located buffer per decoder
suffices. The future anchor in display order has already been decoded when
the client submits a B picture. Its motion vectors supply direct prediction.
The image slots are 0 for the destination, 1 for the past anchor and 2 for
the future anchor. A BI picture is intra-coded and requires no reference
surfaces, even when FFmpeg supplies both IDs. FFmpeg handles presentation
order and the delayed final anchor.

On the 5070, R620 CUVID rotated the two anchor addresses and kept
`SET_COLOC_DATA_OFFSET` at the same address across all 72 submissions.
As a negative control on an earlier version of the fixture, redirecting
only B pictures to an unused co-located region produced a luma mismatch
on the first direct B picture. Keeping the original region through a
B, BI, B group worked. This assumes normal VC-1 decode order. A client
that returns to an older future anchor after decoding a newer one would
need the corresponding saved state.

The [fixture generator](../tests/gen-vc1-b.py) inserts three non-reference
pictures after each coded P in SA00050. Direct B pictures at one quarter
and three quarters bracket either a BI made from the initial I payload
or a B mixing forward, backward and interpolated prediction. The B
macroblocks have no residual. The libva trace contained one I, 14 coded P,
15 skipped, 35 B and seven BI pictures. The generated stream is temporary.

### Hardware regression

Run from the repository root with a configured Meson build directory.

```sh
bash tests/check-va-vc1.sh build /dev/dri/renderD128
NVD_SPLIT_PLANES=1 bash tests/check-va-vc1.sh build /dev/dri/renderD128
```

The [test](../tests/check-va-vc1.sh) downloads and checksums missing FFmpeg
files in the build directory. Pass a third argument to use an existing
sample directory. FFmpeg decodes once in software and once through VA-API.
The test imports both DMA-BUF layers into EGL and reads back the visible
pixels in display order. Only the test performs readback. On the RTX 5070
both modes matched all 616 NV12 frames exactly using modifier
`0x0300000000606011`. This includes 207 Advanced Profile pictures
(135 original and 72 generated) and the following 409 WMV3 pictures.

| Source | Profile | Size | Displayed frames |
| --- | --- | --- | ---: |
| [sb-spl-q80.avi](https://samples.ffmpeg.org/V-codecs/WMV9/sb_wmv9_samples/sb-spl-q80.avi) | Simple | 640×480 | 192 |
| [sb-main-q80.avi](https://samples.ffmpeg.org/V-codecs/WMV9/sb_wmv9_samples/sb-main-q80.avi) | Main | 640×480 | 192 |
| [SMM0015.rcv](https://fate-suite.ffmpeg.org/vc1/SMM0015.rcv) | Main | 720×576 | 25 |

### Additional Main Profile comparisons

Three more streams with B pictures were checked in display order with
normal DMA-BUF export on the same RTX 5070. These remain outside the
passing regression set. Each count requires exact equality on both planes.

| Stream | Frames matching FFmpeg software | Frames matching FFmpeg CUDA/CUVID |
| --- | ---: | ---: |
| [SMM0005.rcv](https://fate-suite.ffmpeg.org/vc1/SMM0005.rcv) | 17/24 | 24/24 |
| [bloodyback.wmv](https://samples.ffmpeg.org/V-codecs/WMV9/B-frames/bloodyback.wmv) | 74/1769 | 1766/1769 |
| [guitar.wmv](https://samples.ffmpeg.org/V-codecs/WMV9/B-frames/guitar.wmv) | 163/4886 | 4886/4886 |

FFmpeg reports a demux error on SMM0005, but emits all 24 declared
pictures without `-xerror`. Zero-based frames 9, 11, 13, 15, 17, 19 and 21
differ from software, all B pictures. Both WMV files also show P-picture
differences. The three differences from CUVID on bloodyback occur on
B pictures 1289, 1307 and 1331. The cause remains open.

### Advanced Profile limitations

A separate FFmpeg CUDA/CUVID download matched the four original streams
and 65 of 72 generated pictures. All seven BI pictures differed from
software, which reconstructed the original I image as expected. The
direct VA path matched software on those pictures too. The cause of
the CUDA/CUVID difference remains undetermined.

Interlaced sequences, range mapping and
fragmented slices are outside this implementation. VA reports picture
post-processing but lacks a separate sequence POSTPROCFLAG. Inferring the
flag from nonzero picture post-processing is unverified for streams that
signal the flag and use a zero picture value.
