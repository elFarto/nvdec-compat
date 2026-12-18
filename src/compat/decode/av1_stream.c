#include "av1_stream.h"

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

enum { IVF_HEADER = 32, IVF_PACKET_HEADER = 12, MAX_PACKET = 64 * 1024 * 1024 };

struct av1_stream {
    GstAV1Parser *parser;
    GstAV1SequenceHeaderOBU sequence;
    GstAV1FrameOBU frame;
    struct { unsigned reconstruction; struct av1_cdf_state cdf; } slots[8];
    unsigned decoded, displayed;
};

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int consume_picture(struct av1_stream *stream, const GstAV1OBU *obu,
                           av1_picture_fn callback, void *context)
{
    GstAV1FrameHeaderOBU *header = &stream->frame.frame_header;
    struct av1_stream_picture picture = { .sequence = &stream->sequence, .header = header };
    if (header->show_existing_frame) {
        unsigned slot = header->frame_to_show_map_idx;
        if (slot >= 8 || !stream->slots[slot].reconstruction)
            return -EINVAL;
        picture.reconstruction = stream->slots[slot].reconstruction;
        picture.saved_cdf = stream->slots[slot].cdf;
        picture.display = ++stream->displayed;
    } else {
        const GstAV1TileGroupOBU *tiles = &stream->frame.tile_group;
        if (tiles->num_tiles != 1 || tiles->tg_start || tiles->tg_end)
            return -ENOTSUP;
        size_t start = tiles->entry[0].tile_offset, bytes = tiles->entry[0].tile_size;
        if (start > obu->obu_size || !bytes || bytes > obu->obu_size - start ||
            stream->decoded == UINT_MAX)
            return -EINVAL;
        picture.tile = obu->data + start;
        picture.tile_bytes = bytes;
        picture.reconstruction = ++stream->decoded;
        if (!header->frame_is_intra) {
            for (unsigned i = 0; i < 7; ++i) {
                unsigned slot = header->ref_frame_idx[i];
                if (slot >= 8 || !stream->slots[slot].reconstruction)
                    return -EINVAL;
                picture.references[i] = stream->slots[slot].reconstruction;
            }
        }
        if (header->primary_ref_frame < 7) {
            if (header->frame_is_intra)
                return -EINVAL;
            unsigned slot = header->ref_frame_idx[header->primary_ref_frame];
            picture.primary_reference = stream->slots[slot].reconstruction;
            picture.input_cdf = stream->slots[slot].cdf;
        } else if (header->primary_ref_frame == 7) {
            unsigned qindex = header->quantization_params.base_q_idx;
            picture.input_cdf.default_category = (qindex > 20) + (qindex > 60) + (qindex > 120);
        } else {
            return -EINVAL;
        }
        picture.saved_cdf = picture.input_cdf;
        if (!header->disable_cdf_update && !header->disable_frame_end_update_cdf)
            picture.saved_cdf.reconstruction = picture.reconstruction;
        if (header->show_frame)
            picture.display = ++stream->displayed;
    }
    int rc = callback(&picture, context);
    if (rc)
        return rc;
    if (!header->show_existing_frame || header->frame_type == GST_AV1_KEY_FRAME) {
        if (gst_av1_parser_reference_frame_update(stream->parser, header) != GST_AV1_PARSER_OK)
            return -EINVAL;
        for (unsigned i = 0; i < 8; ++i)
            if (header->refresh_frame_flags & (1u << i)) {
                stream->slots[i].reconstruction = picture.reconstruction;
                stream->slots[i].cdf = picture.saved_cdf;
            }
    }
    return 0;
}

static int consume_packet(struct av1_stream *stream, const uint8_t *data, uint32_t size,
                          av1_picture_fn callback, void *context)
{
    while (size) {
        GstAV1OBU obu;
        guint32 consumed = 0;
        GstAV1ParserResult parsed = gst_av1_parser_identify_one_obu(stream->parser, data, size, &obu, &consumed);
        if (parsed != GST_AV1_PARSER_OK || !consumed || consumed > size)
            return -EINVAL;
        data += consumed;
        size -= consumed;
        switch (obu.obu_type) {
        case GST_AV1_OBU_SEQUENCE_HEADER:
            parsed = gst_av1_parser_parse_sequence_header_obu(stream->parser, &obu, &stream->sequence);
            break;
        case GST_AV1_OBU_TEMPORAL_DELIMITER:
            parsed = gst_av1_parser_parse_temporal_delimiter_obu(stream->parser, &obu);
            break;
        case GST_AV1_OBU_FRAME:
        case GST_AV1_OBU_FRAME_HEADER: {
            bool combined = obu.obu_type == GST_AV1_OBU_FRAME;
            parsed = combined ? gst_av1_parser_parse_frame_obu(stream->parser, &obu, &stream->frame) :
                gst_av1_parser_parse_frame_header_obu(stream->parser, &obu, &stream->frame.frame_header);
            if (parsed != GST_AV1_PARSER_OK)
                return -EINVAL;
            if (!combined && !stream->frame.frame_header.show_existing_frame)
                return -ENOTSUP;
            int rc = consume_picture(stream, &obu, callback, context);
            if (rc)
                return rc;
            break;
        }
        case GST_AV1_OBU_PADDING:
        case GST_AV1_OBU_METADATA:
            break;
        default:
            return -ENOTSUP;
        }
        if (parsed != GST_AV1_PARSER_OK)
            return -EINVAL;
    }
    return 0;
}

int av1_read_ivf(FILE *input, av1_picture_fn callback, void *context)
{
    uint8_t header[IVF_HEADER];
    if (fread(header, 1, sizeof header, input) != sizeof header)
        return -EINVAL;
    if (memcmp(header, "DKIF", 4) || le32(header + 4) != (IVF_HEADER << 16) ||
        memcmp(header + 8, "AV01", 4))
        return -EINVAL;
    struct av1_stream *stream = calloc(1, sizeof *stream);
    if (!stream)
        return -ENOMEM;
    stream->parser = gst_av1_parser_new();
    if (!stream->parser) {
        free(stream);
        return -ENOMEM;
    }
    uint8_t packet[IVF_PACKET_HEADER], *buffer = NULL;
    size_t count, capacity = 0;
    int rc = 0;
    while ((count = fread(packet, 1, sizeof packet, input)) == sizeof packet) {
        uint32_t size = le32(packet);
        if (!size || size > MAX_PACKET) {
            rc = -EINVAL;
            break;
        }
        if (size > capacity) {
            uint8_t *next = realloc(buffer, size);
            if (!next) {
                rc = -ENOMEM;
                break;
            }
            buffer = next;
            capacity = size;
        }
        if (fread(buffer, 1, size, input) != size) {
            rc = -EIO;
            break;
        }
        rc = consume_packet(stream, buffer, size, callback, context);
        if (rc)
            break;
    }
    if (!rc && (count || ferror(input) || !stream->decoded))
        rc = -EINVAL;
    free(buffer);
    gst_av1_parser_free(stream->parser);
    free(stream);
    return rc;
}
