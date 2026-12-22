#include "config.h"

#include <errno.h>
#include <stdlib.h>

#include "driver.h"
#include "decode/mpeg2.h"
#include "decode/mpeg4.h"
#include "decode/vc1.h"
#include "decode/h264.h"

#include "drm/layout.h"

#define PROFILE_DESC(va_profile, nv_codec, depth, chroma_mask, formats) \
    { .profile = (va_profile), .entrypoint = VAEntrypointVLD, .codec = (nv_codec), .bit_depth = (depth), .chroma = (chroma_mask), .rt_formats = (formats) }

static const nv_va_profile_desc profile_descs[] = {
    PROFILE_DESC(VAProfileMPEG2Simple,             NV_DECODE_CODEC_MPEG2, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileMPEG2Main,               NV_DECODE_CODEC_MPEG2, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileH263Baseline,            NV_DECODE_CODEC_MPEG4, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileMPEG4Simple,             NV_DECODE_CODEC_MPEG4, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileMPEG4AdvancedSimple,     NV_DECODE_CODEC_MPEG4, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileH264Main,                NV_DECODE_CODEC_H264,  8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileH264High,                NV_DECODE_CODEC_H264,  8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileVC1Simple,               NV_DECODE_CODEC_VC1,   8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileVC1Main,                 NV_DECODE_CODEC_VC1,   8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileVC1Advanced,             NV_DECODE_CODEC_VC1,   8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileH264ConstrainedBaseline, NV_DECODE_CODEC_H264,  8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileVP8Version0_3,           NV_DECODE_CODEC_VP8,   8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileHEVCMain,                NV_DECODE_CODEC_HEVC,  8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileHEVCMain10,              NV_DECODE_CODEC_HEVC, 10, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420_10),
    PROFILE_DESC(VAProfileVP9Profile0,             NV_DECODE_CODEC_VP9,   8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileVP9Profile1,             NV_DECODE_CODEC_VP9,   8, NV_DECODE_CHROMA_444, VA_RT_FORMAT_YUV444),
    PROFILE_DESC(VAProfileVP9Profile2,             NV_DECODE_CODEC_VP9,  10, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420_10 | VA_RT_FORMAT_YUV420_12),
    PROFILE_DESC(VAProfileVP9Profile3,             NV_DECODE_CODEC_VP9,  10, NV_DECODE_CHROMA_444, VA_RT_FORMAT_YUV444_10 | VA_RT_FORMAT_YUV444_12),
    PROFILE_DESC(VAProfileHEVCMain12,              NV_DECODE_CODEC_HEVC, 12, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420_12),
    PROFILE_DESC(VAProfileHEVCMain422_10,          NV_DECODE_CODEC_HEVC, 10, NV_DECODE_CHROMA_422, VA_RT_FORMAT_YUV422_10),
    PROFILE_DESC(VAProfileHEVCMain422_12,          NV_DECODE_CODEC_HEVC, 12, NV_DECODE_CHROMA_422, VA_RT_FORMAT_YUV422_12),
    PROFILE_DESC(VAProfileHEVCMain444,             NV_DECODE_CODEC_HEVC,  8, NV_DECODE_CHROMA_444, VA_RT_FORMAT_YUV444),
    PROFILE_DESC(VAProfileHEVCMain444_10,          NV_DECODE_CODEC_HEVC, 10, NV_DECODE_CHROMA_444, VA_RT_FORMAT_YUV444_10),
    PROFILE_DESC(VAProfileHEVCMain444_12,          NV_DECODE_CODEC_HEVC, 12, NV_DECODE_CHROMA_444, VA_RT_FORMAT_YUV444_12),
    PROFILE_DESC(VAProfileAV1Profile0,             NV_DECODE_CODEC_AV1,   8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV420_10),
    PROFILE_DESC(VAProfileAV1Profile1,             NV_DECODE_CODEC_AV1,   8, NV_DECODE_CHROMA_444, VA_RT_FORMAT_YUV444 | VA_RT_FORMAT_YUV444_10),
    PROFILE_DESC(VAProfileH264High10,              NV_DECODE_CODEC_H264, 10, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420_10),
    PROFILE_DESC(VAProfileH264High422,             NV_DECODE_CODEC_H264, 10, NV_DECODE_CHROMA_422, VA_RT_FORMAT_YUV422_10),
};

#undef PROFILE_DESC

_Static_assert(sizeof profile_descs / sizeof *profile_descs <= NV_VA_MAX_PROFILES,
               "VA profile list does not fit the reported maximum");

static bool rt_format_supported(const nv_layout_policy *layout, uint32_t rt_format)
{
    for (uint32_t i = 0; i < layout->fourcc_count && i < 16; ++i) {
        const nv_format *format = nv_format_find(layout->supported_fourccs[i]);
        if (!format || format->plane_count < 2) {
            continue;
        }

        bool is_420 = format->plane_count >= 2 &&
                      format->planes[1].x_divisor == 2 &&
                      format->planes[1].y_divisor == 2;
        bool is_422 = format->plane_count >= 2 &&
                      format->planes[1].x_divisor == 2 &&
                      format->planes[1].y_divisor == 1;
        bool is_444 = format->plane_count >= 3 &&
                      format->planes[1].x_divisor == 1 &&
                      format->planes[1].y_divisor == 1;
        switch (rt_format) {
        case VA_RT_FORMAT_YUV420:
            if (format->bit_depth == 8 && is_420) {
                return true;
            }
            break;
        case VA_RT_FORMAT_YUV422:
            if (format->bit_depth == 8 && is_422) {
                return true;
            }
            break;
        case VA_RT_FORMAT_YUV444:
            if (format->bit_depth == 8 && is_444) {
                return true;
            }
            break;
        case VA_RT_FORMAT_YUV420_10:
            if (format->bit_depth == 10 && is_420) {
                return true;
            }
            break;
        case VA_RT_FORMAT_YUV422_10:
            if (format->bit_depth == 10 && is_422) {
                return true;
            }
            break;
        case VA_RT_FORMAT_YUV444_10:
            if (format->bit_depth == 10 && is_444) {
                return true;
            }
            break;
        case VA_RT_FORMAT_YUV420_12:
            if (format->bit_depth == 12 && is_420) {
                return true;
            }
            break;
        case VA_RT_FORMAT_YUV422_12:
            if (format->bit_depth == 12 && is_422) {
                return true;
            }
            break;
        case VA_RT_FORMAT_YUV444_12:
            if (format->bit_depth == 12 && is_444) {
                return true;
            }
            break;
        default:
            break;
        }
    }
    return false;
}

static uint32_t supported_rt_formats(const nv_layout_policy *layout,
                                    uint32_t rt_formats)
{
    uint32_t supported = 0;
    for (uint32_t bit = 1; bit; bit <<= 1) {
        if ((rt_formats & bit) && rt_format_supported(layout, bit)) {
            supported |= bit;
        }
    }
    return supported;
}

int nv_va_profiles_resolve(nv_va_profiles *out, const rm_profile *profile,
                           const nv_layout_policy *layout,
                           const nv_decode_caps *decode_caps, bool cross_gpu)
{
    if (!out || !profile || !layout || !decode_caps) {
        return -EINVAL;
    }
    *out = (nv_va_profiles){ .hardware = *decode_caps };
    static const nv_va_codec_ops *const adapters[NV_DECODE_CODEC_COUNT] = {
        [NV_DECODE_CODEC_MPEG2] = &nv_va_mpeg2_ops,
        [NV_DECODE_CODEC_MPEG4] = &nv_va_mpeg4_ops,
        [NV_DECODE_CODEC_VC1] = &nv_va_vc1_ops,
        [NV_DECODE_CODEC_H264] = &nv_va_h264_ops,
    };
    for (unsigned i = 0; i < NV_DECODE_CODEC_COUNT; ++i) {
        if (!adapters[i] || !decode_caps->codecs[i].supported) {
            continue;
        }
        out->backend[i] = nv_decoder_select(i, profile, layout, cross_gpu);
        if (out->backend[i]) {
            out->frontend[i] = adapters[i];
        }
    }

    for (size_t i = 0; i < sizeof profile_descs / sizeof *profile_descs; ++i) {
        const nv_va_profile_desc *desc = &profile_descs[i];
        const nv_decode_codec_caps *codec = &decode_caps->codecs[desc->codec];
        if (!out->frontend[desc->codec] || !codec->supported ||
            codec->max_bit_depth < desc->bit_depth ||
            (codec->chroma & desc->chroma) != desc->chroma ||
            !supported_rt_formats(layout, desc->rt_formats)) {
            continue;
        }
        if (nv_va_profiles_contains(out, desc->profile)) {
            continue;
        }
        if (out->count >= NV_VA_MAX_PROFILES) {
            return -EOVERFLOW;
        }
        out->list[out->count++] = desc->profile;
    }
    return 0;
}

bool nv_va_profiles_contains(const nv_va_profiles *profiles, VAProfile profile)
{
    if (!profiles) {
        return false;
    }
    for (uint32_t i = 0; i < profiles->count && i < NV_VA_MAX_PROFILES; ++i) {
        if (profiles->list[i] == profile) {
            return true;
        }
    }
    return false;
}

const nv_va_profile_desc *nv_va_profile_find(VAProfile profile,
                                             VAEntrypoint entrypoint)
{
    for (size_t i = 0; i < sizeof profile_descs / sizeof *profile_descs; ++i) {
        const nv_va_profile_desc *desc = &profile_descs[i];
        if (desc->profile == profile && desc->entrypoint == entrypoint) {
            return desc;
        }
    }
    return NULL;
}

int nv_va_config_attrib_value(const nv_va_profile_desc *desc,
                              const nv_layout_policy *layout,
                              const nv_decode_caps *decode_caps,
                              VAConfigAttribType type, uint32_t *value)
{
    if (!desc || !layout || !decode_caps || !value ||
        desc->codec >= NV_DECODE_CODEC_COUNT) {
        return -EINVAL;
    }
    const nv_decode_codec_caps *codec = &decode_caps->codecs[desc->codec];
    if (!codec->supported) {
        *value = VA_ATTRIB_NOT_SUPPORTED;
        return 0;
    }

    switch (type) {
    case VAConfigAttribRTFormat:
        *value = supported_rt_formats(layout, desc->rt_formats);
        break;
    case VAConfigAttribMaxPictureWidth:
        *value = codec->max_width;
        break;
    case VAConfigAttribMaxPictureHeight:
        *value = codec->max_height;
        break;
    default:
        *value = VA_ATTRIB_NOT_SUPPORTED;
        break;
    }
    return 0;
}

VAStatus nv_va_config_pool_create(nv_driver *drv, VAProfile profile,
                                  VAEntrypoint entrypoint,
                                  const VAConfigAttrib *attrib_list,
                                  uint32_t num_attribs, VAConfigID *config_id)
{
    if (!nv_va_profiles_contains(&drv->profiles, profile)) {
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }
    const nv_va_profile_desc *desc = nv_va_profile_find(profile, entrypoint);
    if (!desc) {
        return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
    }

    uint32_t formats = 0;
    if (nv_va_config_attrib_value(desc, &drv->layout,
                                  &drv->profiles.hardware, VAConfigAttribRTFormat,
                                  &formats) ||
        !formats || formats == VA_ATTRIB_NOT_SUPPORTED) {
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    }
    for (uint32_t i = 0; i < num_attribs; ++i) {
        if (attrib_list[i].type != VAConfigAttribRTFormat) {
            return VA_STATUS_ERROR_ATTR_NOT_SUPPORTED;
        }
        uint32_t requested = attrib_list[i].value;
        if (!requested || (requested & ~formats)) {
            return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
        }
        formats = requested;
    }

    nv_va_config *config = malloc(sizeof *config);
    if (!config) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    config->desc = *desc;
    config->desc.rt_formats = formats;

    pthread_mutex_lock(&drv->lock);
    VAStatus status = nv_va_pool_insert(drv, &drv->configs, config, config_id);
    pthread_mutex_unlock(&drv->lock);
    if (status != VA_STATUS_SUCCESS) {
        free(config);
    }
    return status;
}

VAStatus nv_va_config_pool_destroy(nv_driver *drv, VAConfigID config_id)
{
    pthread_mutex_lock(&drv->lock);
    nv_va_config *config = nv_va_pool_remove(&drv->configs, config_id);
    pthread_mutex_unlock(&drv->lock);
    if (!config) {
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }
    free(config);
    return VA_STATUS_SUCCESS;
}

VAStatus nv_va_config_pool_get(nv_driver *drv, VAConfigID id,
                               nv_va_config *out)
{
    pthread_mutex_lock(&drv->lock);
    const nv_va_config *config = nv_va_pool_get(&drv->configs, id);
    if (!config) {
        pthread_mutex_unlock(&drv->lock);
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }
    *out = *config;
    pthread_mutex_unlock(&drv->lock);
    return VA_STATUS_SUCCESS;
}
