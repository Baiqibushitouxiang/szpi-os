/* TF 卡文本分页。每块独立排版，前后各看三个字节以识别跨块的 UTF-8 和 CRLF。 */
#include "reader_text.h"
#include <inttypes.h>
#include <limits.h>
#include <string.h>
#include <stdio.h>
#ifdef ESP_PLATFORM
#include "esp_log.h"
static const char *TAG = "app.reader.text";
#endif

bool reader_tf_path(const char *path)
{
    if (!path || strncmp(path, "/sdcard/", 8) != 0 || strlen(path) >= READER_PATH_BYTES ||
        strchr(path, '\\')) return false;
    const char *p = path + 8;
    for (;;) {
        size_t n = strcspn(p, "/");
        if (!n || (n == 1 && p[0] == '.') || (n == 2 && memcmp(p, "..", 2) == 0)) return false;
        if (!p[n]) return true;
        p += n + 1;
    }
}

void reader_bookmark_key(const char *path, char key[10])
{
    uint32_t hash = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)path; *p; ++p)
        hash = (hash ^ *p) * 16777619u;
    snprintf(key, 10, "b%08" PRIx32, hash);
}

bool reader_bookmark_matches(const reader_bookmark_t *mark, const char *path,
                             uint32_t size, int64_t modified)
{
    return mark->size == size && mark->position < size && mark->modified == modified &&
           strncmp(mark->path, path, sizeof(mark->path)) == 0;
}

/* 遇到损坏或截断的序列只消耗一个字节，避免吞掉后面的有效字符。 */
static unsigned decode(const uint8_t *p, size_t left, uint32_t *cp)
{
    uint8_t lead = p[0];
    if (lead < 0x80) {
        *cp = lead;
        if (lead == '\r') {
            *cp = '\n';
            if (left >= 2 && p[1] == '\n') return 2;
        }
        return 1;
    }
    unsigned n = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    if (lead >= 0xc2 && lead <= 0xf4 && left >= n) {
        uint32_t v = lead & (0x7fu >> n);
        for (unsigned i = 1; i < n; ++i) {
            if ((p[i] & 0xc0) != 0x80) goto invalid;
            v = (v << 6) | (p[i] & 0x3f);
        }
        if ((n != 3 || v >= 0x800) && (n != 4 || v >= 0x10000) &&
            !(v >= 0xd800 && v <= 0xdfff) && v <= 0x10ffff) {
            *cp = v;
            return n;
        }
    }
invalid:
    *cp = 0xfffd;
    return 1;
}

static uint32_t boundary(const reader_block_t *b, uint32_t cut, uint32_t limit)
{
    for (uint32_t i = cut - b->base > 3 ? cut - 3 : b->base; i < cut; ++i) {
        uint32_t cp;
        unsigned n = decode(b->bytes + (i - b->base), limit - i, &cp);
        if (n > cut - i) return i + n;
    }
    return cut;
}

bool reader_read_block(FILE *file, uint32_t size, uint32_t index, reader_block_t *b,
                       bool (*cancelled)(void *), void *context)
{
    if (index > (size ? size - 1 : 0) / READER_BLOCK_BYTES) return false;
    uint32_t start = index * READER_BLOCK_BYTES;
    uint32_t end = size - start > READER_BLOCK_BYTES ? start + READER_BLOCK_BYTES : size;
    b->base = start ? start - 3 : 0;
    uint32_t limit = size - end > 3 ? end + 3 : size;
#if LONG_MAX < UINT32_MAX
    if (b->base > LONG_MAX) return false;
#endif
    if ((cancelled && cancelled(context)) || fseek(file, (long)b->base, SEEK_SET) != 0)
        return false;
    for (uint32_t i = b->base; i < limit;) {
        size_t n = limit - i > 256 ? 256 : limit - i;
        if (cancelled && cancelled(context)) return false;
        if (fread(b->bytes + (i - b->base), 1, n, file) != n) {
#ifdef ESP_PLATFORM
            ESP_LOGW(TAG, "short read at %" PRIu32, i);
#endif
            return false;
        }
        i += (uint32_t)n;
    }
    b->first = boundary(b, start, limit);
    b->end = boundary(b, end, limit);
    return true;
}

static void make_page(const reader_block_t *b, uint32_t start, const reader_layout_t *layout,
                      reader_page_t *page)
{
    size_t used = 0;
    unsigned line = 1, width = 0;
    uint32_t i = start;
    while (i < b->end) {
        const uint8_t *src = b->bytes + (i - b->base);
        uint32_t cp;
        unsigned n = decode(src, b->end - i, &cp);
        if (i == 0 && cp == 0xfeff) {
            i += n;
            continue;
        }
        if (cp == '\n') {
            i += n;
            if (line == layout->lines || used + 1 == sizeof(page->text)) break;
            page->text[used++] = '\n';
            ++line;
            width = 0;
            continue;
        }
        const char *text = (const char *)src;
        unsigned bytes = n;
        if (cp == '\t') {
            cp = ' ';
            text = " ";
        } else if (cp < 32 || cp == 127 || cp == 0xfffd) {
            cp = 0xfffd;
            text = "\xef\xbf\xbd";
            bytes = 3;
        }
        unsigned glyph = layout->glyph_width(cp);
        bool wrap = width && width + glyph > layout->width;
        if ((wrap && line == layout->lines) || used + wrap + bytes >= sizeof(page->text)) break;
        if (wrap) {
            page->text[used++] = '\n';
            ++line;
            width = 0;
        }
        memcpy(page->text + used, text, bytes);
        used += bytes;
        width += glyph;
        i += n;
    }
    page->text[used] = 0;
    page->start = start;
    page->next = i;
}

void reader_find_page(const reader_block_t *b, uint32_t position, const reader_layout_t *layout,
                      reader_page_t *page)
{
    uint32_t start = b->first;
    do {
        make_page(b, start, layout, page);
        start = page->next;
    } while (start <= position && start < b->end);
}
