/* SPDX-FileCopyrightText: 2026 SZPI-OS */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IMG_PATH_MAX 512

typedef struct {
    int64_t modified;
    char path[];
} image_entry_t;

typedef struct {
    image_entry_t **items;
    size_t count, capacity;
    bool partial;
} image_index_t;

bool image_has_ext(const char *path, const char *extension);
bool image_supported(const char *path);
bool image_index_add(image_index_t *index, const char *path, int64_t modified);
void image_index_scan(image_index_t *index, const char *root, bool (*cancel)(unsigned), unsigned generation);
void image_index_sort(image_index_t *index);
void image_index_free(image_index_t *index);
