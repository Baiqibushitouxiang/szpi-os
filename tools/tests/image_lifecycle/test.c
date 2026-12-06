/* SPDX-FileCopyrightText: 2026 SZPI-OS
 * 主机适配器只替代 LVGL 文件 API 和堆；解码函数从生产源原样抽取。
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 内存文件避免将主机磁盘缓存误当成 TF 卡性能。 */
typedef struct { size_t pos; bool opened; } lv_fs_file_t;
typedef int lv_fs_res_t;
enum { LV_FS_RES_OK, LV_FS_RES_FS_ERR, LV_FS_MODE_RD, LV_FS_SEEK_SET };
static uint8_t *input;
static size_t input_size;
static unsigned opens, closes, reads, seeks, allocs, live_files, live_allocs;
static unsigned fail_open, fail_seek, fail_read, short_read, fail_alloc;
static size_t live_bytes, peak_bytes, read_bytes;
static struct { void *ptr; size_t bytes; } blocks[8];
static unsigned cases;
static bool first_record = true;
static const char *output_dir;

static lv_fs_res_t lv_fs_open(lv_fs_file_t *f, const char *path, int mode)
{
    assert(strcmp(path, "A:/fixture.bmp") == 0 && mode == LV_FS_MODE_RD);
    ++opens;
    if (fail_open) return LV_FS_RES_FS_ERR;
    f->pos = 0;
    f->opened = true;
    ++live_files;
    return LV_FS_RES_OK;
}
static lv_fs_res_t lv_fs_close(lv_fs_file_t *f)
{
    assert(f->opened && live_files == 1);
    f->opened = false;
    --live_files;
    ++closes;
    return LV_FS_RES_OK;
}
static lv_fs_res_t lv_fs_seek(lv_fs_file_t *f, uint32_t pos, int whence)
{
    assert(f->opened && whence == LV_FS_SEEK_SET);
    if (++seeks == fail_seek) return LV_FS_RES_FS_ERR;
    f->pos = pos;
    return LV_FS_RES_OK;
}
static lv_fs_res_t lv_fs_read(lv_fs_file_t *f, void *buf, uint32_t count, uint32_t *rn)
{
    assert(f->opened);
    *rn = 0;
    if (++reads == fail_read) return LV_FS_RES_FS_ERR;
    size_t available = f->pos < input_size ? input_size - f->pos : 0;
    size_t n = count < available ? count : available;
    if (reads == short_read && n) --n;
    memcpy(buf, input + (f->pos < input_size ? f->pos : input_size), n);
    f->pos += n;
    *rn = (uint32_t)n;
    read_bytes += n;
    return LV_FS_RES_OK;
}
static void *tracked_malloc(size_t n)
{
    if (++allocs == fail_alloc) return NULL;
    void *p = malloc(n);
    assert(p);
    for (unsigned i = 0; i < 8; ++i) {
        if (blocks[i].ptr) continue;
        blocks[i].ptr = p;
        blocks[i].bytes = n;
        ++live_allocs;
        live_bytes += n;
        if (live_bytes > peak_bytes) peak_bytes = live_bytes;
        return p;
    }
    abort();
}
static void tracked_free(void *p)
{
    if (!p) return;
    for (unsigned i = 0; i < 8; ++i) {
        if (blocks[i].ptr != p) continue;
        --live_allocs;
        live_bytes -= blocks[i].bytes;
        blocks[i].ptr = NULL;
        free(p);
        return;
    }
    abort();
}
#define malloc tracked_malloc
#define free tracked_free
#include "bmp_loader.inc"
#undef malloc
#undef free

static void reset(void)
{
    assert(live_files == 0 && live_allocs == 0 && live_bytes == 0);
    opens = closes = reads = seeks = allocs = 0;
    fail_open = fail_seek = fail_read = short_read = fail_alloc = 0;
    peak_bytes = read_bytes = 0;
}
static void wr32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (i * 8));
}
static uint16_t expected(int32_t x, int32_t y)
{
    /* 直接定义 RGB565 预期，再编码为 BGR 输入；不复写被测转换公式。 */
    static const uint16_t palette[] = {0xf800, 0x07e0, 0x001f, 0xffff, 0, 0x7bef, 0xa514};
    return palette[(unsigned)(x * 5 + y * 3 + x * y) % 7];
}
static size_t make_bmp(int32_t w, int32_t h, unsigned bpp, bool top, uint32_t offset)
{
    free(input);
    const size_t step = bpp / 8;
    const size_t row = ((size_t)w * step + 3) & ~(size_t)3;
    input_size = offset + row * (size_t)h;
    input = malloc(input_size);
    assert(input);
    memset(input, 0xed, input_size);
    memset(input, 0, 54);
    input[0] = 'B'; input[1] = 'M';
    wr32(input + 2, (uint32_t)input_size);
    wr32(input + 10, offset); wr32(input + 14, 40);
    wr32(input + 18, (uint32_t)w); wr32(input + 22, (uint32_t)(top ? -h : h));
    input[26] = 1; input[28] = (uint8_t)bpp;
    for (int32_t file_y = 0; file_y < h; ++file_y) {
        int32_t y = top ? file_y : h - 1 - file_y;
        for (int32_t x = 0; x < w; ++x) {
            uint16_t value = expected(x, y);
            uint8_t *p = input + offset + (size_t)file_y * row + (size_t)x * step;
            p[0] = (uint8_t)((value & 31) << 3);
            p[1] = (uint8_t)(((value >> 5) & 63) << 2);
            p[2] = (uint8_t)(((value >> 11) & 31) << 3);
            if (step == 4) p[3] = (uint8_t)(x + file_y);
        }
    }
    return row;
}
static void success(const char *name, int32_t w, int32_t h, unsigned bpp, bool top, uint32_t offset)
{
    reset();
    size_t row = make_bmp(w, h, bpp, top, offset);
    int32_t got_w = -1, got_h = -1;
    uint8_t *px = load_bmp("A:/fixture.bmp", &got_w, &got_h);
    assert(px && got_w == w && got_h == h);
    const uint16_t *values = (const uint16_t *)px;
    for (int32_t y = 0; y < h; ++y)
        for (int32_t x = 0; x < w; ++x)
            assert(values[(size_t)y * (size_t)w + (size_t)x] == expected(x, y));
    assert(opens == 1 && closes == 1 && live_files == 0);
    assert(seeks == (EXPECT_SEQUENTIAL ? 1u : (unsigned)h));
    assert(reads == (unsigned)h + 1 && read_bytes == 54 + row * (size_t)h);
    assert(allocs == 2 && live_allocs == 1 && live_bytes == (size_t)w * 2 * (size_t)h);
    assert(peak_bytes == live_bytes + row);
    if (output_dir) {
        char path[1024];
        int length = snprintf(path, sizeof(path), "%s/%s.rgb565", output_dir, name);
        assert(length > 0 && (size_t)length < sizeof(path));
        FILE *file = fopen(path, "wb");
        assert(file && fwrite(px, 1, live_bytes, file) == live_bytes);
        assert(fclose(file) == 0);
        length = snprintf(path, sizeof(path), "%s/%s.bmp", output_dir, name);
        assert(length > 0 && (size_t)length < sizeof(path));
        file = fopen(path, "wb");
        assert(file && fwrite(input, 1, input_size, file) == input_size);
        assert(fclose(file) == 0);
    }
    tracked_free(px);
    assert(live_bytes == 0 && live_allocs == 0);
    if (!first_record) printf(",");
    first_record = false;
    printf("{\"case\":\"%s\",\"pixels\":%u,\"seeks\":%u,\"reads\":%u,"
           "\"read_bytes\":%zu,\"peak_bytes\":%zu,\"live_bytes_after_free\":%zu}",
           name, (unsigned)(w * h), seeks, reads, read_bytes, peak_bytes, live_bytes);
    ++cases;
}
static void rejected(void)
{
    int32_t w = -7, h = -9;
    uint8_t *px = load_bmp("A:/fixture.bmp", &w, &h);
    assert(!px && w == -7 && h == -9);
    assert(live_files == 0 && live_allocs == 0 && live_bytes == 0);
    assert(opens == 1 && closes == (fail_open ? 0u : 1u));
    ++cases;
}
static void failures(void)
{
    /* 每个原有 seek、每个 header/row read 的错误均验证回收。 */
    unsigned seek_count = EXPECT_SEQUENTIAL ? 1u : 5u;
    for (unsigned i = 1; i <= seek_count; ++i) {
        reset(); make_bmp(3, 5, 24, false, 122); fail_seek = i; rejected();
    }
    for (unsigned i = 1; i <= 6; ++i) {
        reset(); make_bmp(3, 5, 24, false, 122); fail_read = i; rejected();
        reset(); make_bmp(3, 5, 24, false, 122); short_read = i; rejected();
    }
    for (unsigned i = 1; i <= 2; ++i) {
        reset(); make_bmp(3, 5, 24, false, 122); fail_alloc = i; rejected();
    }
    reset(); make_bmp(3, 5, 24, false, 122); fail_open = 1; rejected();
    /* 自然截断：头部每一字节、非默认偏移前及每个像素区字节。 */
    make_bmp(3, 5, 24, false, 122);
    for (size_t length = 0; length < 54; ++length) {
        reset(); input_size = length; rejected();
    }
    for (size_t length = 121; length < 182; ++length) {
        reset(); input_size = length; rejected();
    }
    for (unsigned invalid = 0; invalid < 10; ++invalid) {
        reset(); make_bmp(3, 5, 24, false, 54);
        switch (invalid) {
        case 0: input[0] = 'X'; break;
        case 1: wr32(input + 14, 39); break;
        case 2: wr32(input + 18, 0); break;
        case 3: wr32(input + 22, 0); break;
        case 4: wr32(input + 18, 4097); break;
        case 5: wr32(input + 22, 4097); break;
        case 6: wr32(input + 18, 1280); wr32(input + 22, 961); break;
        case 7: input[28] = 16; break;
        case 8: wr32(input + 30, 1); break;
        default: wr32(input + 18, UINT32_MAX); break;
        }
        rejected();
    }
#if EXPECT_SEQUENTIAL
    /* 旧基线会在有符号取负时触发未定义行为，此反例仅检查当前实现。 */
    reset(); make_bmp(1, 1, 24, true, 54);
    assert(input_size == 58);
    wr32(input + 22, (uint32_t)INT32_MIN);
    rejected();
    assert(reads == 1 && seeks == 0 && allocs == 0);
#endif
}
int main(int argc, char **argv)
{
    assert(argc <= 2);
    output_dir = argc == 2 ? argv[1] : NULL;
    printf("{\"successful_images\":[");
    success("camera_bottom_24", 320, 212, 24, false, 54);
    success("camera_top_24", 320, 212, 24, true, 54);
    success("pad3_offset122", 3, 5, 24, false, 122);
    success("pad1_top_offset70", 5, 7, 24, true, 70);
    success("pad2_bottom", 2, 9, 24, false, 54);
    success("rgba_bottom_offset138", 9, 4, 32, false, 138);
    success("rgba_top", 2, 9, 32, true, 54);
    success("one_pixel", 1, 1, 24, true, 54);
    success("max_width", 4096, 1, 24, false, 54);
    success("max_height", 1, 4096, 24, false, 54);
    success("max_height_top", 1, 4096, 24, true, 54);
    success("max_pixels", 1280, 960, 24, false, 54);
    failures();
    /* 重复打开、交还像素缓冲：每轮退出点文件句柄及追踪分配为零。 */
    for (unsigned i = 0; i < 16; ++i) {
        reset(); make_bmp(3, 5, i % 2 ? 24u : 32u, i % 3 == 0, 122);
        int32_t w, h;
        uint8_t *px = load_bmp("A:/fixture.bmp", &w, &h);
        assert(px && w == 3 && h == 5);
        tracked_free(px);
        assert(!live_allocs && !live_bytes && !live_files);
        ++cases;
    }
    free(input);
    printf("],\"height_min_checked\":%s,\"passed_cases\":%u,\"live_bytes\":%zu,\"live_files\":%u}\n", EXPECT_SEQUENTIAL ? "true" : "false", cases, live_bytes, live_files);
    return 0;
}
