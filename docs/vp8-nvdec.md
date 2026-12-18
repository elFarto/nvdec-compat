# Direct VP8 decode and EGL import

The compatibility suite generates a moving 640×360 VP8 version 0 IVF stream from `testsrc2` using libvpx. It contains one keyframe and eleven inter frames. GStreamer parses the headers and the NVIDIA kernel driver submits pictures to NVDEC. FFmpeg with libvpx generates the independent NV12 reference. [Fixture generator](../samples/gencompat.sh) · [VP8 bitstream specification](https://www.rfc-editor.org/rfc/rfc6386.html)

```sh
meson setup build
meson compile -C build
meson compile -C build compat-samples
./build/nvdec_compat
```

## Submission and state on CFB0

1. Initialize a CFB0 decode channel and select VP8 application 5. Allocate coherent scratch for the picture descriptor, bitstream and firmware status. Allocate a separate 64 KiB VRAM object for probabilities and history. [GPU initialization](gpu-initialization.md) · [NVDEC methods](../open-gpu-doc/classes/video/clc9b0.h)
2. Seed the start of the context from the VP8 defaults. Pack 96 coefficient records of 11 bytes with one zero byte each, then four luma-mode bytes, three chroma-mode bytes plus one zero, and two motion-vector records of 19 bytes plus one zero each. The seed occupies `0x4b0` bytes. Bind it with `VP8_SET_PROB_DATA_OFFSET`. Keep the context alive across submissions so firmware can carry probability state between pictures. Bind `SET_HISTORY_OFFSET` to context offset `0x4b00` with `HistBufferSize` set to `0x50` units of 256 bytes. [VP8 implementation](../src/compat/decode/vp8.c)
3. Write `nvdec_vp8_pic_s` with the parsed frame type, VP8 version and first partition size. The descriptor uses macroblock-aligned height 368. Start the input at the first compressed partition by skipping the 10-byte keyframe or 3-byte inter-frame uncompressed header. Set `VLDBufferSize` to the full packet size and zero the corresponding bytes at the end of the submitted buffer. [Firmware descriptor](../open-gpu-doc/classes/video/nvdec_drv.h#L1298)
4. Program the luma and chroma addresses for GOLDEN, ALTREF, LAST and current, in that order. Choose an output slot outside the retained reference set for an inter picture. Submit and wait for the semaphore, then check the firmware error fields and count of correctly decoded macroblocks. Update the slot bindings using the header's reference copy and refresh flags. A keyframe assigns all three references to the new reconstruction. [libvpx reference update order](https://chromium.googlesource.com/webm/libvpx/+/refs/heads/main/vp8/decoder/onyxd_if.c#218)

## Native NV12 display

The picture descriptor uses KBL, `gob_height = 0` and progressive output and reference layouts. Display uses the same VRAM objects, exported through NVIDIA DRM PRIME and imported as native NV12 in EGL with modifier `0x0300000000606011`. Both planes have pitch 640, with luma at offset zero and chroma at `0x3c000`. EGL uses the visible 640×360 dimensions. The comparison finishes before the output slot can be reused. [DMA-BUF export](../src/compat/dmabuf.c) · [EGL comparison](../src/compat/dmabuf_display.c)

On a GeForce RTX 5070 with driver 615.78.08, all 12 frames matched the EGL rendering of the libvpx reference with zero differing RGB pixels. The direct decode and display use no surface resolve, conversion copy or CPU detiling. Verification reads back the rendered RGB result.

The tested subset covers displayed, unscaled 640×360 version 0 frames with one token partition and segmentation disabled. [Codec coverage matrix](nvdec-codec-coverage.md)
