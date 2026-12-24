#include "av1_grain.h"

#include "../../common/av1_grain.h"

#include <string.h>

void av1_prepare_grain(const GstAV1FilmGrainParams *grain, unsigned depth,
                       av1_fgs_cfg_t *config, AV1FilmGrainMemory *memory)
{
    nv_av1_grain_params params = {
        .apply_grain = true,
        .overlap_flag = grain->overlap_flag,
        .clip_to_restricted_range = grain->clip_to_restricted_range,
        .chroma_scaling_from_luma = grain->chroma_scaling_from_luma,
        .grain_seed = grain->grain_seed,
        .num_y_points = grain->num_y_points,
        .num_cb_points = grain->num_cb_points,
        .num_cr_points = grain->num_cr_points,
        .grain_scaling_minus_8 = grain->grain_scaling_minus_8,
        .ar_coeff_lag = grain->ar_coeff_lag,
        .ar_coeff_shift_minus_6 = grain->ar_coeff_shift_minus_6,
        .grain_scale_shift = grain->grain_scale_shift,
        .cb_mult = grain->cb_mult,
        .cb_luma_mult = grain->cb_luma_mult,
        .cb_offset = grain->cb_offset,
        .cr_mult = grain->cr_mult,
        .cr_luma_mult = grain->cr_luma_mult,
        .cr_offset = grain->cr_offset,
    };
    memcpy(params.point_y_value, grain->point_y_value, sizeof params.point_y_value);
    memcpy(params.point_y_scaling, grain->point_y_scaling, sizeof params.point_y_scaling);
    memcpy(params.point_cb_value, grain->point_cb_value, sizeof params.point_cb_value);
    memcpy(params.point_cb_scaling, grain->point_cb_scaling, sizeof params.point_cb_scaling);
    memcpy(params.point_cr_value, grain->point_cr_value, sizeof params.point_cr_value);
    memcpy(params.point_cr_scaling, grain->point_cr_scaling, sizeof params.point_cr_scaling);
    for (unsigned i = 0; i < sizeof params.ar_coeffs_y; ++i)
        params.ar_coeffs_y[i] = (int8_t)(grain->ar_coeffs_y_plus_128[i] - 128);
    for (unsigned i = 0; i < sizeof params.ar_coeffs_cb; ++i) {
        params.ar_coeffs_cb[i] = (int8_t)(grain->ar_coeffs_cb_plus_128[i] - 128);
        params.ar_coeffs_cr[i] = (int8_t)(grain->ar_coeffs_cr_plus_128[i] - 128);
    }
    nv_av1_prepare_grain(&params, depth, config, memory);
}
