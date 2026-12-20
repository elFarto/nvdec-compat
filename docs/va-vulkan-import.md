# Importing separate NV12 layers into Vulkan

On a GeForce RTX 5070 with driver 620.85.02, mpv 0.41.0 and libplacebo
7.360.1, the location of the UV byte offset in the Vulkan calls determined
whether mpv displayed correct colours. The VA driver exported one DMA-BUF
with two layers and modifier `0x0300000000606011`.

## Trace

[mpv's DMA-BUF importer](https://github.com/mpv-player/mpv/blob/v0.41.0/video/out/hwdec/dmabuf_interop_pl.c#L38-L85)
passes each layer's offset, pitch and object to libplacebo.
[libplacebo's image creation code](https://github.com/haasn/libplacebo/blob/v7.360.1/src/vulkan/gpu_tex.c#L347-L415)
puts that offset in `VkImageDrmFormatModifierExplicitCreateInfoEXT.pPlaneLayouts[0].offset`
and clears the offset used for memory binding.

Tracing `vaExportSurfaceHandle`, `vkCreateImage`, `vkAllocateMemory` and
`vkBindImageMemory` confirmed this at runtime. The two FD imports had the
same DMA-BUF inode and distinct VkDeviceMemory handles. Both binds used
offset zero. The luma image used R8_UNORM and the chroma image R8G8_UNORM.
The pitch was identical for both planes.

| MPEG-2 source | Pitch in bytes | VA UV offset in bytes | Vulkan UV layout offset in bytes |
|---|---:|---:|---:|
| 640×360 | 640 | 245760 | 245760 |
| 1920×1080 | 1920 | 2088960 | 2088960 |
| 3840×2160 | 3840 | 8355840 | 8355840 |

## Controlled comparisons

The source was FFmpeg SMPTE colour bars encoded as MPEG-2. mpv used
`--no-config --vo=gpu-next --hwdec=vaapi --hwdec-codecs=mpeg2video --hwdec-software-fallback=no --geometry=640x360`.
Compare window screenshots with `--gpu-api=vulkan` against
`--gpu-api=opengl --gpu-context=x11egl`. The measurements cover rendered,
scaled RGB output, not full-resolution NV12 reconstruction.

| RM allocation / mapping requests | UV image layout offset | UV memory bind offset | Result at all three resolutions |
|---|---:|---:|---|
| 4 KiB / 4 KiB | UV | 0 | Corrupt |
| BIG / BIG | UV | 0 | Corrupt |
| 4 KiB / 4 KiB | 0 | 0 | Different corruption |
| 4 KiB / 4 KiB | 0 | UV | Correct |
| BIG / BIG | 0 | UV | Correct |

The temporary BIG build set both NVOS32_ATTR_PAGE_SIZE_BIG and
NVOS46_FLAGS_PAGE_SIZE_BIG for block-linear image storage. The driver
accepted those requests. Actual physical page sizes were not measured.

A test interposer moved the UV offset from the explicit plane layout to
the memory bind, keeping both imports of the same object. Screenshots
matched EGL exactly at 360p and 1080p. At 2160p the largest difference was
one 8-bit channel level. All tested imports were non-dedicated, with 1024-byte
image memory alignment and sufficient backing storage for the shifted bind.
Do not generalise this workaround to dedicated allocations, misaligned offsets
or multi-planar images without checking their binding requirements.

The experiment isolates the Vulkan import path but does not establish
the driver's internal address calculation. Halving the layout offset gave
incorrect colours at 360p and 1080p and caused an Xid 13 graphics MMU fault
at 2160p. Avoid repeating that experiment.

Keep the actual UV byte offset in VA descriptors. Only the importer controls
the Vulkan binding. Changing the exported offset would also break EGL clients.

## Can RM export each plane at offset zero?

The [Linux export ioctl](../open-gpu-kernel-modules/kernel-open/common/inc/nv-ioctl.h#L136)
accepts arrays of handles, offsets and sizes. On the RTX 5070, two calls to
`NV_ESC_EXPORT_TO_DMABUF_FD` on the GPU FD succeeded with the same VRAM
handle. Each used a new FD (`fd = -1`), one object, and a page-aligned
range. For mpv's 128×128 probe the ranges were [0, 16384) and [16384, 65536).
Both calls returned NV_OK.

Import failed before playback. Vulkan offered no compatible memory types
and EGL returned EGL_BAD_ALLOC. The kernel logged
`NVRM: attaching GPU is not supported`. The
[attachment callback](../open-gpu-kernel-modules/kernel-open/nvidia/nv-dmabuf.c#L1056)
explicitly rejects NVIDIA GPU attachments to framebuffer memory exported
by this API. This restriction is specific to that exporter and memory type.
The usual [NVKMS import](../open-gpu-kernel-modules/src/nvidia-modeset/kapi/src/nvkms-kapi.c#L1685)
takes the whole RM object and a size. Its
[parameters](../open-gpu-kernel-modules/src/nvidia-modeset/kapi/interface/nvkms-kapi-private.h#L52)
have no field for a starting byte offset.

### Two objects in one decoder address range

Set `NVD_SPLIT_PLANES=1` to enable this workaround before opening the VA
display. All other values leave it disabled. The driver chooses the backing
strategy at allocation time, before either export or decode. Only same-GPU
tiled NV12 surfaces with virtual range support use the workaround.

1. Compute the usual padded NV12 layout. Let U be its chroma byte offset
   and S the total GPU mapping size. Reserve S bytes with NV50_MEMORY_VIRTUAL.
2. Allocate two block-linear local RM objects. Round each object size up to
   64 KiB independently. The unrounded 16 KiB luma allocation in mpv's
   format probe failed Vulkan import with VK_ERROR_OUT_OF_DEVICE_MEMORY.
3. Map U bytes of Y and S − U bytes of UV into the reservation using
   4 KiB pages. Pass relative DMA offsets 0 and U, with DMA_OFFSET_FIXED
   clear. [RM adds the reservation base](../open-gpu-kernel-modules/src/nvidia/src/kernel/gpu/mem_mgr/dma.c#L111).
   Verify the returned UV address equals the returned Y address plus U.
   Keep the existing NVDEC picture offsets, pitch and reference bindings.
4. Export each whole object through NVKMS and DRM PRIME. Cache both FDs.
   Return a fresh CLOEXEC duplicate of each per export. Set the plane
   object indices to 0 and 1, both byte offsets to zero, and preserve
   pitches and modifier. The decoder's UV offset belongs to the GPU mapping
   and must stay separate from these exported offsets.
5. Keep both mappings and the reservation alive with the surface storage.
   Unmap both before freeing the reservation or releasing the RM objects.

For 640×360, U = 245760 and S = 393216. The two objects occupy 256 KiB
and 192 KiB. The unused tail of the first object is outside its GPU mapping.
There is no extra frame copy. The cost in this case is 64 KiB of padding
and an additional allocation, mapping and exported object per surface.

Unmodified mpv displayed the colour bars correctly through Vulkan and
EGL at all three resolutions. The EGL plane comparison matched all 216
NV12 frames against VDPAU across the two moving MPEG-2 streams and the
normal, padded and mixed surface pools. The latter two retained the
original FDs from a composed export before context creation and verified
both object identities against subsequent separate-layer exports. This
checks plane sampling, not every client's support for multi-object
composed NV12. The workaround is disabled by default.

A frame-stepped mpv comparison used the two-object build with Vulkan and
the original single-object build with EGL. All 72 presentation timestamps
matched across the two moving streams. The maximum difference between
corresponding 640×360 window screenshots was one 8-bit RGB channel level.
