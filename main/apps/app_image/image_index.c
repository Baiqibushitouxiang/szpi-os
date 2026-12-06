/* SPDX-FileCopyrightText: 2026 SZPI-OS */
#include "image_index.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

static const char *TAG = "app.image.index";

bool image_has_ext(const char *path, const char *extension)
{
    const char *dot = strrchr(path, '.');
    return dot && strcasecmp(dot, extension) == 0;
}

bool image_supported(const char *path)
{
    return image_has_ext(path, ".png") || image_has_ext(path, ".jpg") ||
           image_has_ext(path, ".jpeg") || image_has_ext(path, ".gif") || image_has_ext(path, ".bmp");
}

bool image_index_add(image_index_t *index, const char *path, int64_t modified)
{
    if (index->count == index->capacity) {
        size_t cap = index->capacity ? index->capacity * 2 : 32;
        void *items = heap_caps_realloc(index->items, cap * sizeof(*index->items),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!items) return false;
        index->items = items;
        index->capacity = cap;
    }
    size_t len = strlen(path) + 1;
    image_entry_t *entry = heap_caps_malloc(sizeof(*entry) + len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!entry) return false;
    entry->modified = modified;
    memcpy(entry->path, path, len);
    index->items[index->count++] = entry;
    return true;
}

void image_index_free(image_index_t *index)
{
    for (size_t i = 0; i < index->count; ++i) free(index->items[i]);
    free(index->items);
    *index = (image_index_t){0};
}

static int newest_first(const void *a, const void *b)
{
    const image_entry_t *x = *(image_entry_t *const *)a;
    const image_entry_t *y = *(image_entry_t *const *)b;
    if (x->modified != y->modified) return x->modified > y->modified ? -1 : 1;
    return strcmp(y->path, x->path);
}

void image_index_sort(image_index_t *index)
{
    if (index->count > 1) qsort(index->items, index->count, sizeof(*index->items), newest_first);
}

/* 旧固件直接写最终文件名，中断后目录项可能只含 BMP 头或部分像素。 */
static bool complete_camera_bmp(const char *path, off_t size)
{
    if (strncasecmp(path, "/sdcard/DCIM/IMG_", sizeof("/sdcard/DCIM/IMG_") - 1) ||
        !image_has_ext(path, ".bmp")) return true;
    uint8_t header[6];
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    bool ok = fread(header, 1, sizeof(header), file) == sizeof(header);
    fclose(file);
    if (!ok || header[0] != 'B' || header[1] != 'M') return false;
    uint32_t expected = (uint32_t)header[2] | ((uint32_t)header[3] << 8) |
                        ((uint32_t)header[4] << 16) | ((uint32_t)header[5] << 24);
    return expected >= 54 && (uint64_t)size >= expected;
}

typedef struct directory {
    struct directory *next;
    char path[];
} directory_t;

static bool push_dir(directory_t **pending, const char *path)
{
    size_t len = strlen(path) + 1;
    directory_t *dir = heap_caps_malloc(sizeof(*dir) + len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!dir) return false;
    memcpy(dir->path, path, len);
    dir->next = *pending;
    *pending = dir;
    return true;
}

/* 每次只开一个目录。目录栈在堆上，深树不会耗尽任务栈或 TF 卡的打开句柄。 */
void image_index_scan(image_index_t *index, const char *root, bool (*cancel)(unsigned), unsigned generation)
{
    directory_t *pending = NULL;
    bool have_memory = push_dir(&pending, root);
    while (pending && have_memory && !cancel(generation)) {
        directory_t *current = pending;
        pending = current->next;
        DIR *dir = opendir(current->path);
        if (!dir) {
            if (errno != ENOENT && errno != ENODEV) index->partial = true;
            free(current);
            continue;
        }
        while (have_memory && !cancel(generation)) {
            errno = 0;
            struct dirent *de = readdir(dir);
            if (!de) {
                if (errno) index->partial = true;
                break;
            }
            if (de->d_name[0] == '.') continue;
            char path[IMG_PATH_MAX];
            if (snprintf(path, sizeof(path), "%s/%s", current->path, de->d_name) >= (int)sizeof(path)) {
                index->partial = true;
                continue;
            }
            if (de->d_type == DT_DIR) {
                have_memory = push_dir(&pending, path);
            } else if (image_supported(path)) {
                struct stat st;
                if (stat(path, &st) != 0) {
                    if (errno != ENOENT) index->partial = true;
                } else if (S_ISREG(st.st_mode) && st.st_size > 0 && complete_camera_bmp(path, st.st_size)) {
                    have_memory = image_index_add(index, path, st.st_mtime);
                }
            }
        }
        closedir(dir);
        free(current);
    }
    if (!have_memory) {
        index->partial = true;
        ESP_LOGW(TAG, "no memory indexing %s", root);
    }
    while (pending) {
        directory_t *next = pending->next;
        free(pending);
        pending = next;
    }
}
