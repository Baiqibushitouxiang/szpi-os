/* TF 卡文本分页，与文件大小无关的读窗口；偏移量始终按原文件字节计。 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define READER_BLOCK_BYTES 1024u
#define READER_PATH_BYTES 256

typedef struct {
    uint32_t base, first, end;
    uint8_t bytes[READER_BLOCK_BYTES + 6];
} reader_block_t;

typedef struct {
    uint32_t start, next;
    char text[768];
} reader_page_t;

typedef struct {
    unsigned width, lines;
    unsigned (*glyph_width)(uint32_t cp);
} reader_layout_t;

typedef struct {
    uint32_t size, position;
    int64_t modified;
    char path[READER_PATH_BYTES];
} reader_bookmark_t;

bool reader_tf_path(const char *path);
void reader_bookmark_key(const char *path, char key[10]);
bool reader_bookmark_matches(const reader_bookmark_t *mark, const char *path,
                             uint32_t size, int64_t modified);
bool reader_read_block(FILE *file, uint32_t size, uint32_t index, reader_block_t *block,
                       bool (*cancelled)(void *), void *context);
void reader_find_page(const reader_block_t *block, uint32_t position,
                      const reader_layout_t *layout, reader_page_t *page);
