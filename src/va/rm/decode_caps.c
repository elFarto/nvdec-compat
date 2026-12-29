#include "decode_caps.h"

#include <errno.h>

#include <class/cl2080.h>
#include <ctrl/ctrl0080/ctrl0080nvdec.h>

#include "../../common/nvdec_caps.h"
#include "device.h"
#include "transport.h"

#define DECODE_CAP(width, height, depth, chroma_mask) \
   {.supported = true,                                \
    .max_width = (width),                             \
    .max_height = (height),                           \
    .max_surface_width = (width),                     \
    .max_surface_height = (height),                   \
    .max_bit_depth = (depth),                         \
    .chroma = (chroma_mask)}

#define CHROMA_420 NV_DECODE_CHROMA_420
#define CHROMA_420_422 (NV_DECODE_CHROMA_420 | NV_DECODE_CHROMA_422)
#define CHROMA_420_422_444 (NV_DECODE_CHROMA_420 | NV_DECODE_CHROMA_422 | NV_DECODE_CHROMA_444)

_Static_assert(NV_DECODE_CODEC_COUNT == 9, "decode capability table needs every codec");

/*
 * Capabilities are keyed by PureVideo decode version, not GPU generation.
 * Version 0 means unknown; versions 1-3 are not supported by current
 * drivers. The mapping is VP2=A, VP3=B, VP4=C, VP5=D, VP6=E, VP7=F,
 * VP8=H, VP9=I, VP10=J, VP11=K. The limits below follow NVIDIA's VDPAU
 * decoder table. Individual product differences are filtered from the
 * NVDEC capability table when it is available.
 */
static const nv_decode_caps
    decode_caps_table[RM_MAX_VIDEO_VERSION + 1] =
        {
            [4] =
                {
                    .version = 4,
                    .codecs =
                        {
                            [NV_DECODE_CODEC_MPEG1] = DECODE_CAP(2048, 2048, 8, CHROMA_420),
                            [NV_DECODE_CODEC_MPEG2] = DECODE_CAP(2048, 2048, 8, CHROMA_420),
                            [NV_DECODE_CODEC_MPEG4] = DECODE_CAP(2048, 2048, 8, CHROMA_420),
                            [NV_DECODE_CODEC_VC1] = DECODE_CAP(2048, 2048, 8, CHROMA_420),
                            [NV_DECODE_CODEC_H264] = DECODE_CAP(2048, 2048, 8, CHROMA_420),
                        },
                },
            [5] =
                {
                    .version = 5,
                    .codecs =
                        {
                            [NV_DECODE_CODEC_MPEG1] = DECODE_CAP(4032, 4048, 8, CHROMA_420),
                            [NV_DECODE_CODEC_MPEG2] = DECODE_CAP(4032, 4048, 8, CHROMA_420),
                            [NV_DECODE_CODEC_MPEG4] = DECODE_CAP(2048, 2048, 8, CHROMA_420),
                            [NV_DECODE_CODEC_VC1] = DECODE_CAP(2048, 2048, 8, CHROMA_420),
                            [NV_DECODE_CODEC_H264] = DECODE_CAP(4032, 4080, 8, CHROMA_420),
                        },
                },
            [6] =
                {
                    .version = 6,
                    .codecs =
                        {
                            [NV_DECODE_CODEC_MPEG1] = DECODE_CAP(4080, 4080, 8, CHROMA_420),
                            [NV_DECODE_CODEC_MPEG2] = DECODE_CAP(4080, 4080, 8, CHROMA_420),
                            [NV_DECODE_CODEC_MPEG4] = DECODE_CAP(2048, 2048, 8, CHROMA_420),
                            [NV_DECODE_CODEC_VC1] = DECODE_CAP(2048, 2048, 8, CHROMA_420),
                            [NV_DECODE_CODEC_H264] = DECODE_CAP(4096, 4096, 8, CHROMA_420),
                        },
                },
            [7] =
                {
                    .version = 7,
                    .codecs =
                        {
                            [NV_DECODE_CODEC_MPEG1] = DECODE_CAP(4080, 4080, 8, CHROMA_420),
                            [NV_DECODE_CODEC_MPEG2] = DECODE_CAP(4080, 4080, 8, CHROMA_420),
                            [NV_DECODE_CODEC_MPEG4] = DECODE_CAP(2048, 2048, 8, CHROMA_420),
                            [NV_DECODE_CODEC_VC1] = DECODE_CAP(2048, 2048, 8, CHROMA_420),
                            [NV_DECODE_CODEC_H264] = DECODE_CAP(4096, 4096, 8, CHROMA_420),
                            [NV_DECODE_CODEC_HEVC] = DECODE_CAP(4096, 2304, 10, CHROMA_420),
                            [NV_DECODE_CODEC_VP9] = DECODE_CAP(4096, 2304, 8, CHROMA_420),
                        },
                },
            [8] =
                {
                    .version = 8,
                    .codecs =
                        {
                            [NV_DECODE_CODEC_MPEG1] = DECODE_CAP(4080, 4080, 8, CHROMA_420),
                            [NV_DECODE_CODEC_MPEG2] = DECODE_CAP(4080, 4080, 8, CHROMA_420),
                            [NV_DECODE_CODEC_MPEG4] = DECODE_CAP(2048, 2048, 8, CHROMA_420),
                            [NV_DECODE_CODEC_VC1] = DECODE_CAP(2048, 2048, 8, CHROMA_420),
                            [NV_DECODE_CODEC_H264] = DECODE_CAP(4096, 4096, 8, CHROMA_420),
                            [NV_DECODE_CODEC_HEVC] = DECODE_CAP(8192, 8192, 12, CHROMA_420),
                            /* Product support is filtered by caps[4] bit 2. */
                            [NV_DECODE_CODEC_VP8] = DECODE_CAP(4096, 4096, 8, CHROMA_420),
                            [NV_DECODE_CODEC_VP9] = DECODE_CAP(8192, 8192, 12, CHROMA_420),
                        },
                },
            [9] =
                {
                    .version = 9,
                    .codecs =
                        {
                            [NV_DECODE_CODEC_MPEG1] = DECODE_CAP(4080, 4080, 8, CHROMA_420),
                            [NV_DECODE_CODEC_MPEG2] = DECODE_CAP(4080, 4080, 8, CHROMA_420),
                            [NV_DECODE_CODEC_MPEG4] = DECODE_CAP(2048, 2048, 8, CHROMA_420),
                            [NV_DECODE_CODEC_VC1] = DECODE_CAP(2048, 2048, 8, CHROMA_420),
                            [NV_DECODE_CODEC_H264] = DECODE_CAP(4096, 4096, 8, CHROMA_420),
                            [NV_DECODE_CODEC_HEVC] = DECODE_CAP(8192, 8192, 12, CHROMA_420),
                            [NV_DECODE_CODEC_VP8] = DECODE_CAP(4096, 4096, 8, CHROMA_420),
                            [NV_DECODE_CODEC_VP9] = DECODE_CAP(8192, 8192, 12, CHROMA_420),
                        },
                },
            [10] =
                {
                    .version = 10,
                    .codecs =
                        {
                            [NV_DECODE_CODEC_MPEG1] = DECODE_CAP(4080, 4080, 8, CHROMA_420),
                            [NV_DECODE_CODEC_MPEG2] = DECODE_CAP(4080, 4080, 8, CHROMA_420),
                            [NV_DECODE_CODEC_MPEG4] = DECODE_CAP(2048, 2048, 8, CHROMA_420),
                            [NV_DECODE_CODEC_VC1] = DECODE_CAP(2048, 2048, 8, CHROMA_420),
                            [NV_DECODE_CODEC_H264] = DECODE_CAP(4096, 4096, 8, CHROMA_420),
                            [NV_DECODE_CODEC_HEVC] = DECODE_CAP(8192, 8192, 12, CHROMA_420_422_444),
                            [NV_DECODE_CODEC_VP8] = DECODE_CAP(4096, 4096, 8, CHROMA_420),
                            [NV_DECODE_CODEC_VP9] = DECODE_CAP(8192, 8192, 12, CHROMA_420),
                        },
                },
            [11] =
                {
                    .version = 11,
                    .codecs =
                        {
                            [NV_DECODE_CODEC_MPEG1] = DECODE_CAP(4080, 4080, 8, CHROMA_420),
                            [NV_DECODE_CODEC_MPEG2] = DECODE_CAP(4080, 4080, 8, CHROMA_420),
                            [NV_DECODE_CODEC_MPEG4] = DECODE_CAP(2048, 2048, 8, CHROMA_420),
                            [NV_DECODE_CODEC_VC1] = DECODE_CAP(2048, 2048, 8, CHROMA_420),
                            [NV_DECODE_CODEC_H264] = DECODE_CAP(4096, 4096, 10, CHROMA_420_422),
                            [NV_DECODE_CODEC_HEVC] = DECODE_CAP(8192, 8192, 12, CHROMA_420_422_444),
                            [NV_DECODE_CODEC_VP8] = DECODE_CAP(4096, 4096, 8, CHROMA_420),
                            [NV_DECODE_CODEC_VP9] = DECODE_CAP(8192, 8192, 12, CHROMA_420),
                            [NV_DECODE_CODEC_AV1] = DECODE_CAP(8192, 8192, 10, CHROMA_420),
                        },
                },
};

static void apply_bsp_caps(nv_decode_caps* out, const uint8_t* caps) {
   if (nvdec_caps_h264_disabled(caps)) {
      out->codecs[NV_DECODE_CODEC_H264] = (nv_decode_codec_caps){0};
   }
   if (nvdec_caps_hevc_disabled(caps)) {
      out->codecs[NV_DECODE_CODEC_HEVC] = (nv_decode_codec_caps){0};
   }
   if (!nvdec_caps_vp8_supported(caps)) {
      out->codecs[NV_DECODE_CODEC_VP8] = (nv_decode_codec_caps){0};
   }
   if (!nvdec_caps_vp9_high_supported(caps)) {
      nv_decode_codec_caps* vp9 = &out->codecs[NV_DECODE_CODEC_VP9];
      if (vp9->supported && vp9->max_bit_depth > 8u) {
         vp9->max_bit_depth = 8u;
         vp9->chroma = NV_DECODE_CHROMA_420;
      }
   }
}

int rm_decode_caps_resolve(uint8_t version, const uint8_t* bsp_caps, size_t bsp_caps_size, nv_decode_caps* out) {
   if (!out) {
      return -EINVAL;
   }
   *out = (nv_decode_caps){0};

   if (!version || version > RM_MAX_VIDEO_VERSION) {
      return -ENOTSUP;
   }
   if (bsp_caps && bsp_caps_size < 5) {
      return -EINVAL;
   }

   const nv_decode_caps* caps = &decode_caps_table[version];
   bool any_supported = false;
   for (size_t i = 0; i < NV_DECODE_CODEC_COUNT; ++i) {
      if (caps->codecs[i].supported) {
         any_supported = true;
         break;
      }
   }
   if (!any_supported) {
      return -ENOTSUP;
   }

   *out = *caps;
   out->version = version;
   if (bsp_caps) {
      apply_bsp_caps(out, bsp_caps);
   }
   return 0;
}

int rm_decode_caps_query(rm_device* dev, nv_decode_caps* out) {
   if (!dev || !out) {
      return -EINVAL;
   }

   NV0080_CTRL_NVDEC_GET_CAPS_PARAMS_V2 caps = {
       .instanceId = NV2080_ENGINE_TYPE_NVDEC_IDX(dev->profile.engine),
   };
   int rc = rm_control(dev, dev->device, NV0080_CTRL_CMD_NVDEC_GET_CAPS_V2, &caps, sizeof caps);
   if (rc) {
      NV0080_CTRL_NVDEC_GET_CAPS_PARAMS legacy = {
          .capsTblSize = NV0080_CTRL_NVDEC_CAPS_TBL_SIZE,
          .capsTbl = (NvP64)caps.capsTbl,
          .instanceId = NV2080_ENGINE_TYPE_NVDEC_IDX(dev->profile.engine),
      };
      rc = rm_control(dev, dev->device, NV0080_CTRL_CMD_NVDEC_GET_CAPS, &legacy, sizeof legacy);
      if (rc) {
         return rc;
      }
   }

   return rm_decode_caps_resolve(dev->profile.video_version, caps.capsTbl, sizeof caps.capsTbl, out);
}
