# MSPPP (post-processing engine) on Kepler

Status: **working from userspace on a GeForce GTX 760 (GK104, arch `0xe0`) under
the R470 blob driver (470.256.02).** This document records how the MSPPP engine
is driven, the exact method sequence, the blockers, and two verified output
paths: *tile16×16 → pitch-linear* (bit 10 of `0x700` cleared) and *tile16×16 →
block* (bit 10 set — the encoding the real codec ids use). Both layouts were
verified byte-exact on hardware at two geometries and both fields. Note the
block output is **not** the KBL 4-row-GOB layout the display path consumes, nor
Tile16×16 — see *Output format*.

All addresses, strides and offsets below were validated against live hardware, not
just against nouveau. Where nouveau and the blob driver agree, that is noted.

## What MSPPP is

MSPPP ("multi-stream post-processing pipeline") is the **third** video engine on
Kepler, alongside the two the repo already drives:

| Engine | Class | RM engine type | Role |
|---|---|---|---|
| MSVLD | `0x95b1` | `0x13` (BSP) | bitstream parse |
| MSPDEC | `0x95b2` | `0x1e` (VP) | reconstruction into a tiled reference |
| **MSPPP** | **`0x90b3`** | **`0x20` (PPP)** | **post-process / reformat the reference into a final surface** |

`0x90b3` = `GF100_MSPPP`. On the test GPU RM reports the class in its class list
and `0x20` (`NV2080_ENGINE_TYPE_PPP`, from `cl2080_notification.h`) in its engine
list. Note the engine-type value is `0x20`, **not** `0x1d`; `0x1d` is absent from
the engine list.

MSPPP is created as a **child object of an `A06F` (`0xa06f`) GPFIFO channel**, the
same relationship the repo's MSPDEC reconstruction channel already uses:

1. Allocate the `A06F` channel with `engineType = 0x20` in the channel params and
   `NVA06F_CTRL_CMD_BIND { engineType = 0x20 }`.
2. Allocate class `0x90b3` with **NULL parameters** as a child of the channel.
3. `NV906F_CTRL_GET_CLASS_ENGINEID` on the new object returns `0x90b3`; that value
   is what `SET_OBJECT` consumes.

## The method sequence

Strides are in **macroblock (16-pixel) units**; buffer addresses are in
**256-byte units** (i.e. `va >> 8`). This matches nouveau `nvc0_video_ppp.c`
exactly.

### One-time engine init (per channel/subchannel)

```
SET_OBJECT          (method 0x000) = classEngineID        /* 0x90b3 */
SET_APPLICATION_ID  (method 0x200) = 3                    /* <-- REQUIRED, see below */
SET_WATCHDOG_TIMER  (method 0x204) = 0x0effffff           /* or 0; blob trace uses a large value */
```

### Per-picture

```
0x700 (1 dword)  = (stride_out << 24) | (stride_out << 16) | codec
0x704 (1 dword)  = (stride_in  << 24) | (stride_in  << 16) | (dec_h << 8) | dec_w
0x708 (4 dw)     = in0, in1, in2, in3          /* input plane addresses, 256B units */
0x718 (4 dw)     = out0, out1, out2, out3      /* output plane addresses, 256B units */
0x734 (2 dw)     = comm_seq, ppp_caps          /* ppp_caps = 0x10 */
0x240 (3 dw)     = sem_hi, sem_lo, seq         /* NVC9B0_SEMAPHORE_A, release-on-execute */
0x300 (1 dword)  = execute                     /* NVC9B0_EXECUTE, value 1 */
```

`codec` (the low field of `0x700`): H.264 `0x1413`, VC-1 `0x1412`,
MPEG-1/2 `0x1410 | mpeg2`. `stride_out = stride_in = dec_w = (W+15)/16`,
`dec_h = (H+15)/16`. **Note:** these `0x14xx` ids set bit 10 of `0x700`, which
selects the *block* output layout; clearing that bit selects the pitch-linear
de-tile — see *Output format*.

The `0x240` semaphore is released by the engine when the picture completes, so it
is a clean completion signal (nouveau uses the same method as its debug fence).

### The blocker: `SET_APPLICATION_ID` (0x200) = 3

Without `SET_APPLICATION_ID = 3` the engine **silently does nothing**: it consumes
every method without faulting, never writes a pixel, and never releases the
`0x240` semaphore. The channel stays healthy (a follow-up host semaphore still
releases), and the error notifier shows no fault. This is what made the engine
look "alive but inert" for a long time.

nouveau sends this once at decoder creation:

```c
BEGIN_NVC0(push[2], SUBC_PPP(0x200), 2);
PUSH_DATA (push[2], ppp_codec);   /* ppp_codec = 3 */
PUSH_DATA (push[2], timeout);     /* 0 */
```

`0x200` is `NVC9B0_SET_APPLICATION_ID` and `0x204` is
`NVC9B0_SET_WATCHDOG_TIMER` — the two dwords nouveau writes are exactly the
application-id and watchdog methods. The value `3` is the PPP engine's
application id (independent of the per-picture `codec` field in `0x700`). Adding
this single method was the difference between "no output" and "correct output".

## Geometry and addressing (tile16×16 input)

For a `W×H` picture, in 256-byte units:

```
mb_w   = (W + 15) / 16
y2     = ((H + 31) / 32) * mb_w          /* one Y field */
cbcr   = 2 * y2
cbcr2  = cbcr + mb_w * (((H + 63) & ~63) >> 6)
```

Input size = `(2*(cbcr2 - cbcr) + cbcr) << 8`; one Y field = `y2 << 8`; one CbCr
field = `(cbcr2 - cbcr) << 8`.

The four input addresses are the four plane bases of the decoder's tile16×16
output:

```
in0 = base            /* Y  (even field)   */
in1 = base + y2       /* Y  (odd field)    */
in2 = base + cbcr     /* CbCr (even)       */
in3 = base + cbcr2    /* CbCr (odd)        */
```

For 640×360 this gives `y2 = 0x1e0`, `cbcr = 0x3c0`, `cbcr2 = 0x4b0`, i.e. byte
offsets `Y@0`, `Y-odd@0x1e000`, `UV@0x3c000`, `UV-odd@+0xf000` — **identical to
the MSPDEC output plane bases already documented in `rm-portability.md`**. So
MSPPP consumes the MSPDEC reference surface directly, with no reformat in between;
the offsets are plain 256-byte-unit additions onto the surface VA.

The four output addresses are the Y and CbCr destination bases plus their
second-field halves:

```
out0 = Y_base                 out1 = Y_base  + y_field
out2 = C_base                 out3 = C_base  + c_field
```

## Output format: bit 10 of `0x700` selects pitch-linear or block

MSPPP has two distinct destination layouts, selected by **bit 10 of the `0x700`
low field** — not by `caps`, not by `0x704`. Both were verified byte-exact on
hardware with unique-valued synthetic inputs at 640×360 and 256×240. In both
modes the even field goes to output resource 0 (the first `y_bytes` of the Y
destination) and the odd field to resource 1 (the second `y_bytes`), each with
the same internal layout.

**Correction.** The first revision of this document reported the destination as
*block-linear* from data-preservation checks alone; the second reported the
pitch-linear de-tile as the only mode and called the `0x14xx` (bit 10 set)
output "degenerate". Position-resolved analysis of unique-valued tiles shows
both modes are real and both are fully characterised below.

### Pitch-linear de-tile (bit 10 = 0) — proven

With bit 10 cleared, the engine emits a **pitch-linear (row-major) de-tile** of
the tile16×16 input — the layout a CPU/Optimus consumer needs. For luma row
`Y` and 16-pixel cell `X` at width `W`:

```
out[Y*W + X .. +16] == input tile (Y/16, X/16)     /* stride W */
```

Verified with 0 mismatches at 640×360 (7360 cells) and at 256×240 (both fields,
rows 0–119, every cell unique-valued). Allocate the destination in system memory
(`rm_sysmem_alloc` + a DMA map) for the Optimus path.

### Block output (bit 10 = 1) — proven

With bit 10 set (what the real `0x14xx` codec ids do), the engine writes a
**block layout** instead. The full picture is written, organised into 1024-byte
blocks:

- one block per **16 pixel rows × 64 pixel columns** (four tile columns);
- blocks in row-major order: block `b = (y/16) * (W/64) + (x/64)`;
- within a block, plain row-major: pixel row `k` at `k*64`, tile column `q` at
  `q*16`.

For 8-bit luma at output pixel `(x, y)`, with `W` a multiple of 64:

```
out[(y/16)*(W/64)*1024 + (x/64)*1024 + (y%16)*64 + ((x%64)/16)*16 + (x%16)]
    == input tile (y/16, x/16), byte (y%16, x%16)
```

Verified byte-exact at 640×360 (30 unique marker tiles plus all 480 tile
positions) and at 256×240 (all 128 tiles of each field unique-valued): every
fully-written tile of both output resources matches the formula. The destination
`_FORMAT` allocation attribute does not change the bytes: `PITCH`, `SWIZZLED`
and `BLOCK_LINEAR` allocations produce identical output in both modes.

**Chroma uses the same block layout.** With unique-valued chroma tiles
(640×360: 240 tiles = 40×6 per field), the CbCr output matches the identical
formula — same 1024-byte blocks, same `b = tr*(W/64) + tc/4` placement, 0
mismatching 16-byte rows in the written region. The tile *grid* is confirmed;
the Cb/Cr byte arrangement *inside* a 256-byte chroma tile is not (the fill is
constant per tile, so it cannot be resolved this way). Capture: 
`reports/msppp/msppp_nv12_block_640x360.bin`.

**Edge rule.** The engine writes `ceil(H/32)*16 - 8` rows per field — the last
tile row contributes only its first 8 pixel rows (360 → 184 rows, 240 → 120
rows; the remainder is left untouched). Observed for heights with a partial
final macroblock row only; `H % 32 == 0` is untested. The same rule bounds the
pitch-linear mode. Chroma halves the count: 92 rows per field at H=360 (last
chroma tile row contributes 12 of its 16 rows), consistent with 4:2:0.

**This layout is none of the repo's known tile formats.** It is not the
`Tile16x16` input format (no 256-byte input tiles survive in the output), and
it is not the KBL 4-row-GOB layout the display path consumes
(`docs/nvdec-surfaces.md`, `detile_4row_gob` in `src/decode/codec.c`): the two
share the 1 KB / pitch-in-64-blocks outer structure, but KBL interleaves rows
inside each block (GOB / half-GOB ordering) while MSPPP writes them row-major —
direct comparison against the KBL formula mismatches 75% of 16-byte cells.
Whether any GPU consumer (texturing, scanout, motion compensation) interprets
this layout natively is unverified; treat it as *a tiled GPU-side output whose
byte map is known*.

### The selector lives in `0x700`, not `0x704`

Bit 10 of the `0x700` low field selects the output layout; overriding `dec_w`/
`stride_in` in `0x704` or the `stride_out` copies in `0x700` changed nothing.
Sweeping the `0x700` low field at fixed geometry (256×240, unique-valued tiles):

| `0x700` low | bit 10 | result |
|---|---|---|
| `0x1413` / `0x1412` / `0x1411` (real codec ids) | 1 | block layout, full width |
| `0x1c13` / `0x5413` (bits 11 / 14 also set) | 1 | block layout, unchanged |
| `0x3413` (bit 13 set) | 1 | output written but semaphore never releases; channel ends DEAD-or-STUCK |
| `0x9413` (bit 15 set) | 1 | no output; channel dies |
| `0x1013` / `0x1012` / `0x1011` | 0 | **pixel-perfect pitch-linear de-tile** |
| `0x1813` (bit 11 also set) | 0 | pitch-linear, unchanged |
| `0x1000` / `0x1003` | 0 | garbage — the `[7:4]` nibble must be `1` (valid codec class) |

So for a pitch-linear destination program
`0x700 = (stride_out << 24) | (stride_out << 16) | 0x1000 | codec` with
`codec ∈ {0x11, 0x12, 0x13}` — the real codec ids **with bit 10 cleared**; for a
block destination the real codec ids work as-is. The codec byte does not affect
the luma layout (`0x1011/0x1012/0x1013` all match bit-exactly); it presumably
selects chroma handling. Bits 11 and 14 are don't-care; bits 13 and 15 are
harmful.

`ppp_caps` (`0x734`) does **not** select the output format — sweeping it produced
no layout change. It only gates whether the engine runs at all.

## What the blob driver does for a linear copy (not MSPPP)

Tracing `cuvidMapVideoFrame64` — the CUVID entry that forces a pitch-linear/host
copy — on the GTX 760 shows the decode path is **MSVLD + MSPDEC only**: MSPPP
receives just its four init messages, never a per-picture execute. The tiled →
linear conversion is done by a **CUDA kernel**: host `libnvcuvid` launches a
kernel resolved via `cuModuleGetFunction` named `ConvertNV24toNV12` (see
`mpeg2-nvdec.md` / `av1-nvdec.md`). NVIDIA's own "copy to linear" path therefore
does not use the MSPPP engine; it de-tiles in a compute kernel.

That leaves two viable routes for this driver:

- **MSPPP de-tile** (proven above): GPU-only, no CUDA context required, with
  bit 10 of `0x700` cleared; or
- replicate the blob driver's **CUDA de-tile kernel**, which needs a CUDA context
  and a kernel matching the exact tile layout.

## Subchannel

`SET_OBJECT` and all per-picture methods must target the **same** subchannel, but
which subchannel is not fixed by hardware: subchannels **1–4 all worked**
(identical results on 2 and 4). Subchannels 0 is the host/semaphore subchannel
used for the channel-alive probe; 5–7 terminate the channel. The repo's
`SUBCH_KEPLER_VIDEO = 4` is therefore valid, and nouveau's Kepler choice of `2`
is equally valid — they are just different indices into the same channel.

## Error notifier is not a fault signal here

The error-notifier buffer picks up writes during ordinary channel operation (the
same three-word pattern appears in both successful and inert runs, e.g.
`16ffa600 18f169aa 00000010`). These are **not** faults. In particular the
"engine bound but inert" state (missing `SET_APPLICATION_ID`) produces **no**
notifier fault, so the notifier cannot be used to diagnose it. Diagnose by
whether the `0x240` semaphore releases and whether the destination surfaces change.

## Reproducing

A self-contained probe lives at `build/msppp_probe.c` (scratch; links
`src/rm.c` + `src/report.c`). It allocates the channel/objects above, fills a
tile16×16 input, runs one MSPPP picture, waits on the `0x240` semaphore, and
dumps the de-tiled outputs. Build and run:

```sh
gcc -std=gnu11 -D_GNU_SOURCE -I../src -I../open-gpu-doc \
    -I../open-gpu-kernel-modules/src/common/sdk/nvidia/inc \
    -I../open-gpu-kernel-modules/src/common/inc \
    -I../open-gpu-kernel-modules/kernel-open/common/inc \
    -I../open-gpu-kernel-modules/src/nvidia/arch/nvalloc/unix/include \
    msppp_probe.c ../src/rm.c ../src/report.c -o msppp_probe
./msppp_probe --subch 2 --dump /tmp/ppp        # 640x360, H.264 codec id, VRAM input
```

Useful flags: `--codec {h264,vc1,mpeg2}`, `--caps N`, `--execute N`,
`--subch N`, `--nowatchdog`, `--sysmem-in`, `--width N --height N`, `--dump PATH`,
`--nv12out PATH` (one NV12-ordered file: Y resource — even then odd field —
followed by the CbCr resource),
`--low700 N` (override the `0x700` low field — `0x1013`/`0x1012`/`0x1011` give
the pitch-linear de-tile, the real `0x14xx` ids the block layout), `--out-format
N` (0=pitch, 1=swizzled, 2=block-linear), `--sysmem-out`, `--stride-out N`,
`--decw N`, `--uniq` (unique per-tile values everywhere: odd-field Y offset
by 128, both chroma fields on the same scheme as their luma counterparts).
A successful
run prints `semaphore released after execute=1` and non-`0xcc` output statistics.
`--width 256 --height 240 --uniq` makes every tile of both fields uniquely
valued — the cleanest way to resolve output layouts.

## Open items

- **Block layout identity.** The bit-10 block layout is byte-mapped above, but
  it matches no documented NVIDIA tile format checked so far: not `Tile16x16`,
  not KBL 4-row-GOB (`TBL` remains uncharacterised). Whether any GPU consumer
  (texturing, scanout, motion compensation) interprets it natively is unverified.
- **Chroma layout in both modes.** In block mode the chroma *tile placement*
  is now verified (same 1024-byte block formula as luma, 40×6 tile grid at
  640×360, 0 mismatches); the Cb/Cr byte arrangement inside a 256-byte chroma
  tile is still unknown, and the pitch-mode chroma layout is unpinned.
- **Interlace handling.** The engine maps input field 0/1 to separate output
  resources in both modes; no field-combining (weave/bob) behaviour was observed.
  Whether some `caps`/method combination combines fields is untested.
- **Edge rule completeness.** `ceil(H/32)*16 - 8` rows written per field was
  observed for H = 360 and 240 (both with partial final macroblock rows);
  `H % 32 == 0` and other remainders are untested.
- **Real decoder integration.** The proof uses a synthetic input; chaining
  MSPDEC → MSPPP on a live decode is the remaining work. The R470 blob trace
  shows only MSPPP *init* messages, never a per-picture execute, and the blob
  driver's own linear copy uses a CUDA kernel rather than MSPPP — so nouveau is
  the only template for the per-picture sequence.
- **`ppp_caps` values** other than `0x10` (e.g. VC-1 quantiser path via method
  `0x400`) are untested; `caps` does not affect the output format.