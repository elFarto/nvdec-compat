# VA-API decoder design

This is a proposal for a decode-only VA-API driver built on the RM and NVDEC
work in this repository. The compatibility tester is the experimental basis.
It does not yet implement these VA entry points or the multi-context scheduler.

**The display owns memory mappings. Each decoder owns a submission channel.
A surface owns its pixels and one reusable block of auxiliary storage.**
A surface remembers its last decoder through a weak pointer. Destroying that
decoder clears the association and leaves the image usable.

```text
VADisplay
└── nv_driver
    ├── nv_device ── RM client, device, subdevice, shared GPU mappings
    │   └── optional copy channel
    ├── configs
    ├── contexts
    │   ├── H.264 context ── NVDEC channel, scratch, pending jobs
    │   └── HEVC context  ── NVDEC channel, scratch, pending jobs
    ├── surfaces
    │   └── surface ── image planes, auxiliary region, access fences
    │             └╌╌╌ weak link to the last decoder
    ├── buffers
    └── images
```

The C sketches below describe internal types and ownership. They omit API
dispatch tables, individual firmware fields and error plumbing. A **pin**
keeps an object alive after its public ID is removed. A **borrowed** pointer
is usable only while the owner is alive and the stated lock or pin is held.

## Proposed source layout

This is the target library layout. Paths in the rest of this document link
to the current prototypes. Keep the tester and library on the same RM,
DRM and NVDEC implementation so a hardware fix reaches both.

```text
src/
├── va/                      libva entry points and ID ownership
│   ├── driver.c  config.c  context.c  surface.c
│   ├── buffer.c  image.c  export.c
│   └── decode/              VA parameters to nv_picture
│       ├── h264.c  hevc.c  av1.c  vp9.c
│       └── mpeg2.c  mpeg4.c  vc1.c  vp8.c
├── nvdec/                   shared descriptor builders and submission
│   ├── decoder.c  picture.c  bitstream.c
│   ├── h264.c  hevc.c  av1.c  vp9.c
│   └── mpeg2.c  mpeg4.c  vc1.c  vp8.c
├── rm/
│   ├── device.c  profile.c  memory.c
│   └── channel.c  fence.c  copy.c
├── drm/
│   └── device.c  dmabuf.c  format.c  layout.c
└── common/
    └── pool.c  log.c  stats.c
```

Keep each module's interface in an adjacent header. Only `va/` includes
libva types. The tester retains its fixture parsers, EGL checks and trace
tools. The shared code consumes neither GStreamer parser structs nor
CUVID parameters.

### Shared picture representation

```text
FFmpeg / browser → VA buffers → va/decode/ ──┐
                                             ├→ nv_picture → nvdec/ → rm/
compat fixture → tester stream parser ────────┘
```

The VA adapter resolves IDs, pins objects and translates parameters.
The tester supplies equivalent references from its own frame pool.
Both populate the same codec-specific picture data. Only the shared
builder chooses firmware fields, hardware slots and methods. For example,
the HEVC adapter may recover a missing RPS count from a slice while the
tester gets it from GStreamer. Both pass the resulting count to one builder.

## Public objects and IDs

| VA object | Internal type and owner | Created by | Released by |
|---|---|---|---|
| Display driver data | `nv_driver` in `VADriverContext::pDriverData` | Driver init during `vaInitialize` | Driver termination during final `vaTerminate` |
| `VAConfigID` | Config pool owns `nv_config` | `vaCreateConfig` validates profile, entry point and attributes | `vaDestroyConfig`. Contexts keep a value copy of their settings |
| `VAContextID` | Context pool owns `nv_decoder_context` | `vaCreateContext` | `vaDestroyContext` drains jobs and clears weak links |
| `VASurfaceID` | Surface pool owns `nv_surface` | `vaCreateSurfaces` through either driver entry point | `vaDestroySurfaces` after contexts using the surfaces have been destroyed and remaining pins retire |
| `VABufferID` | Buffer pool owns `nv_va_buffer` | `vaCreateBuffer` or image creation | Client calls `vaDestroyBuffer` for ordinary buffers. Image destruction releases its own buffer |
| `VAImageID` | Image pool owns `nv_image` | `vaCreateImage` for readback | `vaDestroyImage` releases the image buffer |

Termination reclaims any remaining pool entries. See the
[libva API contracts](https://github.com/intel/libva/blob/master/va/va.h)
and [driver dispatch interface](https://github.com/intel/libva/blob/master/va/va_backend.h).

```c
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <va/va.h>

struct nv_object {
    uint32_t id;
    unsigned pins;
    bool closing;
};

struct nv_slot {
    struct nv_object *object;
    uint32_t generation, next_free;
};

struct nv_pool {
    struct nv_slot *slots;
    uint32_t capacity, free_head;
    void (*destroy)(struct nv_object *);
};

enum nv_codec {
    NV_MPEG12, NV_MPEG4, NV_VC1, NV_H264, NV_HEVC, NV_VP8, NV_VP9, NV_AV1
};

struct nv_config {
    struct nv_object base;
    VAProfile profile;
    VAEntrypoint entrypoint;
    uint32_t rt_format;
    const struct nv_codec_ops *ops;
};

struct nv_driver {
    pthread_mutex_t lock;
    pthread_cond_t idle;
    bool terminating;
    struct nv_device *decode_device;
    struct nv_display_device *presentation;
    struct nv_pool configs, contexts, surfaces, buffers, images;
};
```

The driver initialises all five pools and destroys their slot arrays last.
Allocate objects separately so growing a pool never moves a live object.
Encode a slot index and reuse generation in each ID, reserving invalid VA
values. The expected pool comes from the entry point. Slot generations guard
against stale public IDs. There is no decoder instance counter.

Under the driver lock, look up and pin an object before dropping the lock.
Closing prevents new lookups. Remove the ID before releasing the pool's
ownership and defer final destruction until pins are gone. Run destructors
outside the lock. A failed multi-surface creation unwinds the entire batch.

## Device, memory and channels

```c
struct nv_device {
    struct rm_device *rm;
    const struct rm_profile *profile;
    int drm_fd;
    uint32_t virtual_memory;
    struct nv_channel *copy;
    pthread_mutex_t rm_lock;
};

struct nv_buffer {
    struct nv_device *device;
    uint32_t handle;
    uint64_t size, gpu_va;
    void *cpu, *map_base;
    size_t map_length;
    int import_fd;
    unsigned refs;
};

struct nv_region {
    struct nv_buffer *buffer;
    uint64_t offset, size;
};

struct nv_timeline {
    struct nv_region semaphore;
    uint64_t submitted, completed;
    unsigned refs;
};

struct nv_fence {
    struct nv_timeline *timeline;
    uint64_t value;
};

struct nv_channel {
    struct nv_device *device;
    uint32_t fifo, engine, error_dma, pb_virtual, token, put;
    struct nv_region pushbuffer, userd, notifier, doorbell;
    struct nv_timeline *timeline;
};
```

| Type or resource | Creation and ownership | Retirement |
|---|---|---|
| `nv_device`, `rm_device`, `rm_profile` | Driver opens the selected GPU once, owns the RM session and DRM fd, and retains the selected profile | Driver closes after all mappings and channels are gone. Duplicate any borrowed fd needed independently |
| RM virtual memory handle | Device creates `NV01_MEMORY_VIRTUAL` once before the first allocation | Free after the last channel and DMA mapping |
| `nv_buffer` | Device allocator creates an RM allocation or imports storage and maps it into GPU VA. CPU mapping is optional | Last reference unmaps CPU and GPU mappings, releases RM objects and closes owned fds |
| `nv_region` | Owner creates a bounded view into a buffer. Each owning region retains one buffer reference | Release the reference when the region is discarded, including when two regions share an allocation |
| `nv_channel` | Context creates one NVDEC channel. Device creates a copy channel on demand | Owning context or device drains and destroys it. Release engine, FIFO, notification objects, mappings and backing buffers in dependency order |
| `nv_timeline`, `nv_fence` | Channel creates a timeline. A submitted job records a value. Each retained fence holds a timeline reference | Drop completed fences when retired. Last reference releases semaphore storage even if the channel has already closed |

Move the fixed handles in [channel.c](../src/compat/channel.c) and codec tests to
a per-client allocator protected by `rm_lock`. Allocate unique handles across
channels, allocations and imports. Keep channel ABI selection in the
[RM profile layer](rm-portability.md). Retain the CPU mapping base and length
from [rm_mapping](../src/compat/rm.h) for unmapping. Complete any deferred TLB
invalidation before publishing a mapping for submission.

The [current channel setup](../src/compat/rm_channel_580.h) passes the shared
virtual memory handle in `hObjectBuffer`. It leaves `hVASpace` and
`hContextShare` zero. The decoder and copy engine already share addresses.
Two simultaneous decoder channels still need testing. Keep GPU address
resolution behind a region-and-channel helper in case a profile needs
per-channel mappings. Sharing mappings provides no memory isolation between
contexts. Validate every client-derived range, pitch, index and offset.

See [GPU initialisation](gpu-initialization.md) and [RM calls](rm-kernel-api.md)
for the underlying objects and parameters.

### Presentation device and Optimus

```c
enum nv_output_mode { NV_NATIVE, NV_IMPORTED, NV_LINEAR_COPY };

struct nv_display_device {
    int drm_fd;
    bool same_gpu;
};
```

The driver owns the NVIDIA decode device. During initialisation it can
also record a presentation hint from the supplied DRM fd. Duplicate the fd
if retained, compare device identity rather than fd numbers and release the
duplicate on termination. A null presentation pointer means unknown.
Choose the output mode per surface and keep the exported layout stable.

| Input | Proposed behaviour | What remains unknown |
|---|---|---|
| NVIDIA DRM fd | Prefer the matching NVIDIA device and native tiled export | The client can still pass the DMA-BUF to Intel |
| Intel DRM fd with `LIBVA_DRIVER_NAME=nvidia` | Experiment with using Intel as the presentation hint and selecting NVIDIA separately for decode | Forcing driver selection this way is a workaround. Test which clients pass the Intel fd through |
| No usable fd | Select NVIDIA explicitly or by the normal discovery rules | The eventual importer is unknown |
| Client-provided storage | Validate the actual allocation for direct decode and reference reads | The fd alone cannot establish layout compatibility |

`vaExportSurfaceHandle` supplies no destination GPU. A client can import the
same fd into multiple contexts. We cannot detect a failed Intel import from
the exporter or change a previously returned descriptor. Test an explicit
linear-output option for ambiguous cases before committing to an automatic
policy. The [existing copy channel](../src/compat/channel.c) establishes that GPU
detiling is possible on a tested setup. General Optimus selection remains open.

For linear output, allocate a separate presentation region on first export.
Keep references in native VRAM. Copy the current generation if necessary,
then update the same linear allocation on **every subsequent write** even
when the client exports only once. Include the copy in surface completion
and track its read of the native image. Support read-only presentation first.
Reject writable export of a detached copy until write-back is defined.
Release the region with its surface after outstanding copies retire.

### Shared format database

```c
struct nv_plane_format {
    uint32_t drm_fourcc;
    uint8_t channels, bytes_per_channel, x_divisor, y_divisor;
};

struct nv_format {
    uint32_t drm_fourcc;
    uint8_t bit_depth, container_bits, plane_count;
    struct nv_plane_format planes[4];
};

struct nv_va_format {
    uint32_t va_fourcc, rt_format;
    const struct nv_format *format;
};
```

Use immutable tables with library lifetime. The VA table maps public
formats to shared DRM records. For NV12 the plane views are R8 and GR88,
with UV dimensions rounded up after division by two on both axes. P010
and P012 use R16 and GR1616 with different valid bit counts. NV16 and
P210 retain full chroma height. Keep format geometry independent of the
device-specific pitch, padded rows, offsets and modifiers in `nv_layout`.

Use these records for capability queries, allocation, import validation,
image readback and both export layer arrangements. Filter the table by the
actual GPU, codec and operation before advertising a format.

## Surfaces and auxiliary storage

```c
struct nv_plane {
    uint32_t object_index, pitch, rows;
    uint64_t offset, modifier;
};

struct nv_layout {
    uint32_t width, height, fourcc;
    unsigned plane_count, object_count;
    struct nv_plane planes[4];
};

struct nv_fence_set {
    struct nv_fence *items;
    size_t count, capacity;
};

enum nv_content { NV_EMPTY, NV_PENDING, NV_READY, NV_FAILED };

struct nv_surface {
    struct nv_object base;
    struct nv_layout layout;
    struct nv_region objects[4];
    struct nv_region aux;
    enum nv_output_mode output;
    struct nv_region presentation;
    struct nv_layout presentation_layout;
    struct nv_decoder_context *decoder;  /* weak, protected by driver lock */
    uint64_t generation;
    enum nv_content content;
    VAStatus result;
    struct nv_fence last_writer;
    struct nv_fence_set readers;
};
```

The surface constructor chooses a compatible layout from the requested
format, dimensions and device capabilities. The render target list supplied
to `vaCreateContext` is a hint. A compatible surface can be created before
or after a context, used by several contexts in turn and exported before its
first decode. Keep the backing storage and layout stable for its lifetime.

For the initial implementation, allocate storage at surface creation so
allocation failures are reported there. Use checked arithmetic throughout.

```text
image_end  = max(plane.offset + plane.pitch × plane.padded_rows)
aux_start  = align_up(image_end, required_alignment)
aux_size   = max(codec.aux_size(layout) for compatible codecs on this GPU)
allocation = align_up(aux_start + aux_size, allocation_alignment)

             image object
             ┌───────────┬───────────┬─────────┬────────────────┐
             │ padded Y  │ padded UV │ padding │ reusable aux   │
             └───────────┴───────────┴─────────┴────────────────┘
                                               ↑ aux_start
```

This example assumes one internally allocated NV12 object. Plane offsets are
relative to their object. The codec sees the GPU base plus the region and
plane offsets. The surface owns the layout, regions and fence set from
creation to destruction. No codec owns the surface. The auxiliary region
has one interpretation at a time. Per-picture CPU metadata belongs to the
decoder's reference slots and is keyed by surface and content generation.

* **Internal storage.** Prefer one allocation if the export can exclude the
  private tail and NVDEC can address it. Until both are established, allocate
  a separate private auxiliary buffer. The region interface is identical.
* **Imported storage.** Preserve object indices, pitches, offsets and modifiers.
  Retain driver-owned references to the imported objects and allocate private
  auxiliary storage. Never assume spare bytes after the last plane. Reject
  incompatible or ambiguous layouts. See [client imports](nvdec-client-import.md).
* **Export.** Build composed or separate layers from the same plane table.
  Return fresh caller-owned DMA-BUF fds per exported object. Close temporary
  RM fds and GEM handles after export and unwind partial exports on failure.
  Omitting the tail from plane descriptors alone cannot restrict fd access.
  Export does not wait for decoding. The client synchronises before reading
  and completes external accesses before reuse.
* **Aliasing.** If two imported IDs name the same storage, share access
  tracking at the backing-object level or reject overlapping imports until
  supported. Different fd numbers do not establish independence.

See [surface formats](nvdec-surfaces.md) and [small surfaces](nvdec-small-surfaces.md).
Only advertise layouts that work for the requested profile and use.

### What belongs in the auxiliary block?

| State | Proposed home | Constraint |
|---|---|---|
| AV1 saved CDF, temporal motion vectors and segmentation map | Three aligned ranges in the reconstruction surface's aux block | [Current AV1 layout](../src/compat/decode/av1.c) uses 12 KiB plus NVIDIA's two [size macros](../open-gpu-doc/classes/video/nvdec_drv.h#L1678). At 3840×2160 this is 780 KiB |
| H.264 and HEVC colocated motion vectors | Surface aux if individually addressable | Investigate base-plus-index addressing. Reserve a contiguous context array if required |
| VP9 previous motion vectors, segmentation and probability state | Context while the current ping-pong scheme suffices | Move only state that follows a retained picture into surface aux |
| MPEG-1/2, MPEG-4, VC-1 and VP8 | Context scratch by default | Establish which data must survive to reference a specific picture before charging every surface for it |
| AV1 film grain output | Separate display image when grain is requested | Keep the reconstruction grain-free for prediction. A full image is outside the aux budget |

Each codec supplies sizing and binding functions. Use the maximum of their
aligned totals, including any required internal padding. Scratch offsets
from fixed-size captures are not general sizing formulas.

AV1 can inherit a segmentation map or saved CDF from an older reconstruction.
If B inherits A's map and C later references B, reusing A must not corrupt
B. Prefer materialising the inherited state in B's block before signalling
completion. Verify firmware behaviour first. Otherwise copy only the
inherited ranges on the GPU or retain independent storage until the last
dependent reference retires. A fence for an already completed read cannot
protect data needed by a future submission.

## Decoder, buffers and outstanding work

```c
struct nv_va_buffer {
    struct nv_object base;
    VABufferType type;
    size_t element_size, count, capacity;
    void *data;
    unsigned maps;
};

struct nv_image {
    struct nv_object base;
    VAImage description;
    struct nv_va_buffer *buffer;
};

struct nv_dimensions { uint32_t width, height; };

struct nv_bitstream {
    uint8_t *data;
    size_t size, capacity;
    uint32_t *offsets;
    size_t count, offset_capacity;
    bool fragment_open;
};

struct nv_reference {
    struct nv_surface *surface;
    uint64_t generation;
    unsigned slot;
};

struct nv_picture {
    struct nv_surface *target;
    struct nv_reference *references;
    size_t count;
    void *parameters;
    struct nv_dimensions coded, reconstructed, display;
    struct nv_bitstream stream;
};

struct nv_job {
    struct nv_picture picture;
    struct nv_region input, setup, status;
    struct nv_fence_set dependencies;
    struct nv_fence done;
    uint64_t target_generation;
    struct nv_job *next;
};

struct nv_codec_ops {
    enum nv_codec codec;
    bool (*aux_size)(const struct nv_layout *, uint64_t *);
    VAStatus (*init)(struct nv_decoder_context *);
    VAStatus (*begin)(struct nv_decoder_context *, struct nv_picture *);
    VAStatus (*render_buffer)(struct nv_decoder_context *, const struct nv_va_buffer *);
    VAStatus (*end)(struct nv_decoder_context *, struct nv_picture *);
    VAStatus (*submit)(struct nv_decoder_context *, struct nv_job *);
    void (*destroy)(struct nv_decoder_context *);
};

struct nv_decoder_context {
    struct nv_object base;
    pthread_mutex_t lock;
    VAProfile profile;
    uint32_t width, height, rt_format;
    const struct nv_codec_ops *ops;
    void *codec_state;
    struct nv_channel *channel;
    struct nv_region scratch;
    struct nv_picture *building;
    struct nv_job *pending;
    pthread_t worker;
    pthread_cond_t work_available;
    bool stopping;
};
```

| Type | Created and owned by | End of lifetime |
|---|---|---|
| `nv_codec_ops` | Static VA adapter table per codec, selected by configuration. Its submit hook calls the shared builder | Library unload |
| `nv_decoder_context` | Driver copies validated config values and initialises a channel, scratch and codec state | Context teardown below |
| Codec state and `nv_reference` | Codec init creates typed private state behind `codec_state`. Decoder maintains reference slots, picture order, field state and stream history as needed | Release slot pins on eviction or reset. Codec destroy frees remaining state after drain |
| `nv_va_buffer` | API buffer constructor allocates CPU data. Map/unmap borrows the data while mapped | Free after removal and final use. `vaRenderPicture` copies required contents so the client can reuse or destroy its buffer |
| `nv_image` | Image constructor owns a buffer ID. | Destroy the buffer with its image |
| `nv_picture` | Context begins one picture, pins targets and references and accumulates parameters and slice bytes | Transfer to a job at end, or release on abort |
| `nv_job` | Context queues a submission with owned input, setup, status, dependency fences and picture pins | Retire after completion and status processing. Release pins, regions and fences, then recycle the slot |
| `nv_fence_set` | Surface or job owns the array and retained timeline references | Prune completed entries and free the array on owner destruction |

Codec-specific state can use separate `nv_h264_state`, `nv_hevc_state`,
`nv_av1_state` and equivalent structures in each codec module. Their exact
firmware fields follow the [coverage matrix](nvdec-codec-coverage.md).
The public VA buffers are distinct from the GPU allocations called
`nv_buffer`. CPU image readback may need staging. Native DMA-BUF export
does not go through the CPU image path.

The sketches above combine layers for readability. Keep `nv_codec_ops`,
the VA context and lifetime pins in the adapter. The shared builder borrows
surface layouts and regions for the duration of submission. It never uses
the surface's decoder back-pointer. The picture owns a typed parameter
block selected by codec. Free it on abort or job retirement. Track coded,
reconstructed and visible dimensions per picture independently of context
limits and allocated plane geometry. AV1 size overrides and super-resolution
can change these without changing pitch or allocation.

### Bitstream assembly

Each picture owns an `nv_bitstream`. The VA adapter copies slice parameters
until their data arrives, including across multiple `vaRenderPicture` calls.
The builder reserves space, appends bytes, records offsets and inserts
codec-required start codes once per logical slice. Handle arrays of slices
and the VA begin, middle, end and complete slice flags. Reject invalid
fragment order, unfinished slices at end, out-of-range source spans and
overflow before growing storage or narrowing offsets to firmware fields.

Reset the builder on abort or after the GPU releases the slot. Reuse its
capacity with a bound on retained memory. A later optimisation can write
directly into mapped job input memory. In that case the job owns the
allocation and the builder borrows the byte span. Never retain a pointer
into a client's VA buffer after processing the call.

### Image API priorities

Prioritise DMA-BUF export and `vaGetImage` for explicit CPU downloads such
as FFmpeg's `hwdownload`. Investigate copy-engine detiling into reusable
linear staging storage. Keep `vaDeriveImage` unsupported initially. Some
clients have preferred it over DMA-BUF when available. Recheck client
behaviour and measure copies before enabling it. Defer `vaPutImage` until
a concrete upload use case warrants it.

## One picture, from submission to reuse

1. **Begin.** Pin the context and target, validate format and dimensions,
   and open one picture under the context lock. Leave the previous writer
   and generation untouched.
2. **Render.** Copy parameters and slice data. Resolve references through
   the display pool, check their content generation and validate required
   codec state. Merely having a valid GPU address is insufficient. Reject
   unsupported cross-context references. A different decoder may still
   overwrite the surface as a fresh target.
3. **End.** Prepare a job and collect its read and write sets, including
   any separate display target. Reserve dependencies atomically under the
   driver lock. Reads depend on the last writer. Writes depend on the last
   writer and all readers. Merge duplicate accesses before reserving.
   Publish a pending fence so another channel cannot miss the reservation.
4. **Submit.** Queue work without blocking the calling thread on GPU
   completion. Use ordered submission within a channel and initially let a
   worker wait for cross-channel dependencies. On successful submission
   associate each written surface with the decoder, advance its generation
   and mark it pending. A later reservation must observe the pending write
   before consuming its metadata. Queue reservations in a single display-wide
   order so jobs can only depend on earlier reservations. On pre-submit failure cancel the reservation,
   wake dependants with an error and preserve the old contents if untouched.
5. **Retire.** Check hardware completion and decode status. Publish ready
   or failed only for the matching generation. Release job resources.
   `vaSyncSurface` waits for the relevant write and returns its result.
   `vaQuerySurfaceStatus` polls without waiting. Keep failure information
   on the surface so it survives context destruction.

The driver lock protects pools, weak links, generation changes and hazard
reservations. The context lock serialises picture assembly and channel
submission. Pin under the driver lock, drop it, then take the context lock.
When both are needed, take the context lock first. Never wait for the GPU,
join workers or perform blocking RM calls with the driver lock held.
A worker belongs to its context from scheduler startup until drain and join.
An implementation can replace worker waits with verified GPU semaphore
dependencies later. Handle hardware counter wrap before reusing a value.

## Destruction and failure paths

### `vaDestroyContext`

1. Mark the context closing and remove its public ID. Wait for active API
   calls to leave, cancel any unfinished picture, then drain accepted jobs
   and stop the worker. Outstanding reads on other channels must retain
   their own references to any storage they still use.
2. Under the driver lock, scan the display's live surface pool once.

   ```c
   if (surface->decoder == ctx)
       surface->decoder = NULL;
   ```

   Only the last writer matches. If another decoder has overwritten the
   surface, leave its association alone. Clear any extra context-owned
   metadata links here as well. Detached surfaces must clear their weak
   link on removal from the pool.
3. Release reference slots, codec state, scratch and channel resources.
   Destroy the context lock and free the context. No code may retain a
   borrowed decoder pointer across unlocking without pinning it first.

The scan costs O(number of live surfaces) only at context destruction.
Clearing the pointer invalidates decoder-specific associations. It does
not erase pixels, zero auxiliary bytes, discard results or revoke exported
fds. Initialise any required auxiliary fields before their next use.
A CPU upload or external write also invalidates prior decode metadata.
Where external writes cannot be observed, require fresh decode state
before accepting the surface as a codec reference again.

### `vaTerminate` and exceptional exits

Block new calls and wait for active API users. Drain all decoders while the
copy channel and device remain available. Drain any remaining copy work
before releasing its inputs. Destroy contexts using the same
path as above, then images, remaining VA buffers, surfaces and configs.
Close the copy channel, release mappings and RM objects, close owned fds, destroy pools
and locks, and clear driver data. Never close fds returned to clients.

Constructors unwind acquired resources in reverse order on failure.
A timeout is not proof that DMA has stopped. Mark the affected channel
failed, fail queued dependencies and retain GPU-visible memory until
channel shutdown or device teardown establishes quiescence. Verify the RM
failure path before enabling recovery or reuse.

## Reuse from nvidia-vaapi-driver

The links below pin the [existing driver][old] at the revision reviewed.
Preserve its [licence notice][license] with adapted source.

| Existing work | Carry forward | Change for direct submission |
|---|---|---|
| [VA dispatch and config queries][backend] | Entry point registration, profile mappings and client-facing error behaviour | Split by object type. Replace CUVID capability queries with device and codec checks |
| [Codec registration and format types][types] | Per-codec handlers and plane descriptions | Add explicit init, begin, render, end and destroy hooks. Centralise geometry in the format tables |
| [H.264][h264] and [HEVC][hevc] | Slice grouping, scaling lists, reference ordering and HEVC recovery of `NumDeltaPocs[RefRpsIdx]` | Feed normalised parameters into shared builders. Test truncated slices and multiple data buffers |
| [AV1][av1] | Order hints, tile sizing, OBU boundaries, tile offsets and frame-size overrides | Check assumptions about complete frames against actual client buffers |
| [VP9][vp9] | Inventory of missing VA fields and extra header parsing | Establish which fields the firmware parser still needs before retaining a software parser dependency |
| [DRM helpers][drm] | NVIDIA fd identification and modeset checks | Match the RM GPU by device identity and retain any presentation hint separately |
| [Logging][backend] and [statistics][stats] | Keep `NVD_LOG`, `NVD_LOG_VERBOSE`, `NVD_STATS`, `NVD_STATS_LOG` and explicit `NVD_GPU` selection | Count live and peak VRAM by purpose, imported storage separately, native exports, GPU copies, host downloads, stalls and errors |

Replace the linked-list object lookup, CUVID picture-index eviction and
resolve thread with pools, codec-local slots and submission completion.
Leave CUDA loading, EGLStream backend selection and single-buffer overrides
behind. Defer video processing. Test actual device access under browser
sandboxing before deciding whether any initialisation override is needed.

### Browser memory pressure

Keep `NVD_MAX_INSTANCES` as an optional process-wide driver instance limit
initially. The existing guard was introduced because pages with dozens of
video elements could exhaust memory. It counts driver instances, so many
contexts on one display can still consume substantial VRAM. Reserve a slot
under a process lock, roll it back on every initialisation failure and
release it once on termination.

Compare the old and new drivers on pages with dozens of concurrent videos.
Include paused elements, repeated navigation, multiple contexts per display
and pools of 16–32 surfaces. Measure peak and retained memory separately
for pixels, aux, context scratch and linear presentation copies. Check
failure cleanup under allocation pressure. Native export may reduce memory
enough to retire the limit. Decide from those measurements.

## Regression strategy

Generate each moving fixture once. Use the same encoded bytes for three
runs and compare both hardware paths to an independent software reference.

| Run | Exercises | Compare |
|---|---|---|
| Software decoder | Reference output in display order | Record dimensions, frame count and full-precision planes |
| Direct compatibility tester | Fixture parser, shared descriptor builder, RM and native EGL | Check every displayed frame against the reference |
| FFmpeg through the new VA driver | VA translation, object lifetimes and the same shared backend | Check every downloaded frame, then independently test exported DMA-BUFs with EGL |

Record the actual driver and GPU, verify hardware decode was selected and
report skips separately from passes. Match display order, visible crop,
bit depth and colour range. Use exact plane comparisons where normative,
document codec tolerances otherwise and keep EGL colour conversion checks
separate. A VA-only failure suggests inspecting translated pictures and
export or download first. A shared failure warrants checking the common
descriptor and RM path. Use the old driver for behavioural comparisons.

Port the existing [AV1 size override][size], [picture index reuse][reuse],
[render node selection][node] and [detached backing reimport][import] tests.
Preserve externally observable expectations, including fd ownership across
teardown, while removing dependencies on CUVID slot counts. Add an Optimus
matrix covering Intel and NVIDIA input fds, native and Intel importers,
and repeated writes after a single export. Verify native runs report zero
presentation copies and that reference-only surfaces never allocate a
linear output.

### Additional lifecycle and hardware tests

- Allocate surfaces before creating two independent NVDEC channels. Decode
  H.264 and HEVC concurrently, swap target pools at stream boundaries,
  allocate more surfaces mid-stream and compare native EGL output.
- Destroy A after B has overwritten one of A's surfaces. Check that B's
  association survives, A's remaining links are null and completed images
  still export. Repeat with a recycled context ID.
- Queue a reference read on A followed by an overwrite on B. Force delayed
  completion, decode failure and cancellation. Check status and generation.
- Establish worst-case aux sizes, indexed motion-vector addressing, AV1
  inherited-state lifetime and the actual accessible extent of exported fds.
- Exercise imported surfaces, repeated exports, partial allocation failures
  and termination with live objects. Check RM handles, mappings and fd
  counts across repeated create/destroy cycles on Pascal and Blackwell.

[old]: https://github.com/elFarto/nvidia-vaapi-driver/tree/c599fb8790d0bdaadf4f695bd52be6ce61962af9
[license]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/COPYING
[backend]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/src/vabackend.c
[types]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/src/vabackend.h
[h264]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/src/h264.c
[hevc]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/src/hevc.c
[av1]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/src/av1.c
[vp9]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/src/vp9.c
[drm]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/src/backend-common.c
[stats]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/src/stats.c
[size]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/tests/test_av1_frame_size_override.sh
[reuse]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/tests/test_picture_index_reuse.sh
[node]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/tests/test_render_node_selection.sh
[import]: https://github.com/elFarto/nvidia-vaapi-driver/blob/c599fb8790d0bdaadf4f695bd52be6ce61962af9/tests/test_detached_backing_reimport.c
