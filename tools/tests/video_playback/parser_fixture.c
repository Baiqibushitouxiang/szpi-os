/* 自制 MJPEG 主机验证：链接类型桥接后的 esp_jpeg 与 source TJPGD。 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "video_mjpeg.h"
#include "jpeg_decoder.h"

static unsigned allocations, frees, fail_at, emitted, decode_calls, stop_after;
static size_t live_bytes, peak_bytes;
static uint8_t *pixels, *scratch;
static FILE *output;
static int decode_error;
static void *tracked_alloc(size_t size)
{
    ++allocations;
    if (fail_at == allocations) return NULL;
    size_t *p = malloc(sizeof(size_t) + size);
    if (!p) return NULL;
    *p = size; live_bytes += size;
    if (live_bytes > peak_bytes) peak_bytes = live_bytes;
    return p + 1;
}
static void tracked_free(void *ptr)
{
    if (!ptr) return;
    size_t *p = (size_t *)ptr - 1;
    live_bytes -= *p; ++frees; free(p);
}
static vj_result_t frame(const vj_frame_t *f, void *user)
{
    (void)user;
    size_t bytes = (size_t)f->width * f->height * 2;
    if (!pixels) pixels = tracked_alloc(bytes + 32);
    if (!scratch) scratch = tracked_alloc(8192);
    if (!pixels || !scratch) { decode_error = 2; return VJ_STOP; }
    memset(pixels, 0xa5, 16);
    memset(pixels + 16 + bytes, 0x5a, 16);
    esp_jpeg_image_cfg_t cfg = {0};
    cfg.indata = (uint8_t *)f->data; cfg.indata_size = (uint32_t)f->size;
    cfg.outbuf = pixels + 16; cfg.outbuf_size = (uint32_t)bytes;
    cfg.out_format = JPEG_IMAGE_FORMAT_RGB565; cfg.out_scale = JPEG_IMAGE_SCALE_0;
    cfg.advanced.working_buffer = scratch; cfg.advanced.working_buffer_size = 8192;
    esp_jpeg_image_output_t info = {0};
    ++decode_calls;
    esp_err_t err = esp_jpeg_decode(&cfg, &info);
    for (unsigned i = 0; i < 16; ++i) {
        if (pixels[i] != 0xa5 || pixels[16 + bytes + i] != 0x5a) abort();
    }
    if (err || info.width != f->width || info.height != f->height || info.output_len != bytes) {
        decode_error = 1; return VJ_STOP;
    }
    if (output && fwrite(pixels + 16, 1, bytes, output) != bytes) {
        decode_error = 3; return VJ_STOP;
    }
    ++emitted;
    if (stop_after && emitted == stop_after) return VJ_STOP;
    return VJ_OK;
}
int main(int argc, char **argv)
{
    if (argc < 4) return 64;
    unsigned chunk = (unsigned)strtoul(argv[2], NULL, 10);
    fail_at = argc > 4 ? (unsigned)strtoul(argv[4], NULL, 10) : 0;
    stop_after = argc > 5 ? (unsigned)strtoul(argv[5], NULL, 10) : 0;
    if (!chunk || chunk > 8192) return 64;
    FILE *in = fopen(argv[1], "rb");
    if (!in) return 65;
    output = strcmp(argv[3], "-") ? fopen(argv[3], "wb") : NULL;
    if (strcmp(argv[3], "-") && !output) { fclose(in); return 66; }
    uint8_t read_buffer[8192];
    uint8_t *compressed = tracked_alloc(65536);
    vj_parser_t p;
    vj_init(&p, compressed, 65536, 320, 240, frame, NULL);
    vj_result_t result = compressed ? VJ_OK : VJ_STOP;
    clock_t begin = clock();
    while (result == VJ_OK) {
        size_t n = fread(read_buffer, 1, chunk, in);
        if (n) result = vj_feed(&p, read_buffer, n);
        if (n < chunk) {
            if (ferror(in)) { decode_error = 3; result = VJ_STOP; }
            else if (result == VJ_OK) result = vj_finish(&p);
            break;
        }
    }
    double elapsed = (double)(clock() - begin) / CLOCKS_PER_SEC;
    fclose(in); if (output) fclose(output);
    tracked_free(compressed); tracked_free(pixels); tracked_free(scratch);
    printf("{\"result\":\"%s\",\"frames\":%u,\"decoded\":%u,\"decode_error\":%d,\"allocations\":%u,\"frees\":%u,\"live\":%zu,\"peak\":%zu,\"seconds\":%.6f}\n",
           vj_result_name(result), emitted, decode_calls, decode_error, allocations, frees,
           live_bytes, peak_bytes, elapsed);
    return result == VJ_OK || (result == VJ_STOP && !decode_error && stop_after) ? 0 : 2;
}
