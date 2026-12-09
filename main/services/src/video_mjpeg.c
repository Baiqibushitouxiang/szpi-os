/* SPDX-License-Identifier: MIT
 * 完整基线 JPEG 串流；段内伪 EOI、熵编码转义和重启标记分别处理。
 */
#include "video_mjpeg.h"
#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_log.h"
static const char *TAG = "svc.video.mjpeg";
#endif

enum { SOI_FF, SOI_D8, MARK_FF, MARK_CODE, LEN_HI, LEN_LO, PAYLOAD, SCAN, SCAN_FF };
static vj_result_t fail(vj_parser_t *p, vj_result_t result)
{
    p->error = result;
#ifdef ESP_PLATFORM
    if (result != VJ_STOP) ESP_LOGW(TAG, "%s frame=%lu offset=%u", vj_result_name(result),
                                    (unsigned long)p->frames, (unsigned)p->used);
#endif
    return result;
}
static unsigned be16(const uint8_t *p) { return ((unsigned)p[0] << 8) | p[1]; }
static vj_result_t segment_done(vj_parser_t *p)
{
    if (p->marker == 0xc0) {
        if (p->have_sof || p->prefix_size < 6 || p->prefix[0] != 8)
            return fail(p, VJ_BAD_STREAM);
        unsigned n = p->prefix[5];
        if ((n != 1 && n != 3) || p->prefix_size != 6 + 3 * n)
            return fail(p, VJ_UNSUPPORTED);
        unsigned h = be16(p->prefix + 1), w = be16(p->prefix + 3);
        if (!w || !h || w > p->max_width || h > p->max_height ||
            (size_t)w > SIZE_MAX / 2 / h)
            return fail(p, VJ_BAD_DIMENSIONS);
        if (p->frames && (w != p->fixed_width || h != p->fixed_height))
            return fail(p, VJ_DIMENSIONS_CHANGED);
        p->width = (uint16_t)w;
        p->height = (uint16_t)h;
        p->have_sof = 1;
    } else if (p->marker == 0xc4) {
        p->have_dht = 1;
    } else if (p->marker == 0xda) {
        if (!p->have_sof || p->have_sos) return fail(p, VJ_BAD_STREAM);
        if (!p->have_dht) return fail(p, VJ_MISSING_DHT);
        if (p->prefix_size < 6 || p->prefix_size != 4 + 2u * p->prefix[0] ||
            p->prefix[p->prefix_size - 3] != 0 ||
            p->prefix[p->prefix_size - 2] != 63 ||
            p->prefix[p->prefix_size - 1] != 0)
            return fail(p, VJ_UNSUPPORTED);
        p->have_sos = 1;
        p->state = SCAN;
        return VJ_OK;
    }
    p->state = MARK_FF;
    return VJ_OK;
}
void vj_init(vj_parser_t *p, uint8_t *buffer, size_t capacity,
             uint16_t max_width, uint16_t max_height, vj_frame_cb cb, void *user)
{
    memset(p, 0, sizeof(*p));
    p->buffer = buffer; p->capacity = capacity;
    p->max_width = max_width; p->max_height = max_height;
    p->callback = cb; p->user = user;
    if (!buffer || !capacity || !cb || !max_width || !max_height) p->error = VJ_BAD_STREAM;
}
vj_result_t vj_feed(vj_parser_t *p, const void *data, size_t size)
{
    if (!p || (!data && size)) return VJ_BAD_STREAM;
    if (p->error) return p->error;
    const uint8_t *bytes = data;
    for (size_t i = 0; i < size; ++i) {
        unsigned c = bytes[i];
        if (p->used == p->capacity) return fail(p, VJ_TOO_LARGE);
        p->buffer[p->used++] = (uint8_t)c;
        switch (p->state) {
        case SOI_FF:
            if (c != 0xff) return fail(p, VJ_BAD_STREAM);
            p->state = SOI_D8; break;
        case SOI_D8:
            if (c != 0xd8) return fail(p, VJ_BAD_STREAM);
            p->state = MARK_FF; break;
        case MARK_FF:
            if (c != 0xff) return fail(p, VJ_BAD_STREAM);
            p->state = MARK_CODE; break;
        case MARK_CODE:
            if (c == 0xff) break;
            if (!c || c == 0xd8 || c == 0xd9 || c == 1 || (c >= 0xd0 && c <= 0xd7))
                return fail(p, VJ_BAD_STREAM);
            if ((c >= 0xc1 && c <= 0xcf && c != 0xc4) || c == 0xcc)
                return fail(p, VJ_UNSUPPORTED);
            p->marker = c; p->state = LEN_HI; break;
        case LEN_HI:
            p->length_hi = c; p->state = LEN_LO; break;
        case LEN_LO: {
            unsigned length = (p->length_hi << 8) | c;
            if (length < 2) return fail(p, VJ_BAD_STREAM);
            if ((size_t)(length - 2) > p->capacity - p->used)
                return fail(p, VJ_TOO_LARGE);
            p->remaining = length - 2; p->prefix_size = 0;
            if ((p->marker == 0xc0 || p->marker == 0xda) && p->remaining > sizeof(p->prefix))
                return fail(p, VJ_UNSUPPORTED);
            p->state = PAYLOAD;
            if (!p->remaining && segment_done(p)) return p->error;
            break;
        }
        case PAYLOAD:
            if (p->prefix_size < sizeof(p->prefix)) p->prefix[p->prefix_size++] = (uint8_t)c;
            if (!--p->remaining && segment_done(p)) return p->error;
            break;
        case SCAN:
            if (c == 0xff) p->state = SCAN_FF;
            break;
        case SCAN_FF:
            if (c == 0xff) break;
            if (!c || (c >= 0xd0 && c <= 0xd7)) { p->state = SCAN; break; }
            if (c != 0xd9) return fail(p, VJ_UNSUPPORTED);
            if (!p->have_sos) return fail(p, VJ_BAD_STREAM);
            if (p->frames == UINT32_MAX) return fail(p, VJ_TOO_LARGE);
            if (!p->frames) { p->fixed_width = p->width; p->fixed_height = p->height; }
            {   vj_frame_t f = { p->buffer, p->used, p->width, p->height, p->frames++ };
                vj_result_t result = p->callback(&f, p->user);
                if (result) return fail(p, result);
            }
            p->used = 0; p->state = SOI_FF;
            p->have_sof = p->have_dht = p->have_sos = 0;
            break;
        default: return fail(p, VJ_BAD_STREAM);
        }
    }
    return VJ_OK;
}
vj_result_t vj_finish(vj_parser_t *p)
{
    if (!p) return VJ_BAD_STREAM;
    if (p->error) return p->error;
    return (!p->used && p->frames) ? VJ_OK : fail(p, VJ_TRUNCATED);
}
const char *vj_result_name(vj_result_t result)
{
    static const char *const names[] = {
        "ok", "stopped", "bad_stream", "truncated", "frame_too_large", "unsupported_jpeg",
        "bad_dimensions", "dimensions_changed", "missing_dht"
    };
    return (unsigned)result < sizeof(names) / sizeof(*names) ? names[result] : "unknown";
}
