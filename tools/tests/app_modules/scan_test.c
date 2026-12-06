/* 用真实生产迭代器与扫描器验证隔离目录；仅替换主机目录适配和观测点。 */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "svc_storage.h"
#include "fw_script.h"
#ifdef _WIN32
#include <windows.h>
#ifndef S_ISDIR
#define S_ISDIR(mode) (((mode) & _S_IFMT) == _S_IFDIR)
#endif
enum { DT_UNKNOWN = 0, DT_DIR = 4, DT_REG = 8 };
struct dirent { unsigned char d_type; char d_name[256]; };
typedef struct {
    HANDLE handle;
    WIN32_FIND_DATAW data;
    bool first;
    struct dirent entry;
} DIR;
#else
#include <dirent.h>
#include <time.h>
#endif

static unsigned stat_calls, meta_opens, dir_opens, dir_live, iter_live, file_live, warnings;
static bool force_unknown, fail_stat, fail_alloc;

#ifdef _WIN32
/* 主机适配显式使用 UTF-8；转换失败立即终止，不用替换字符掩盖路径错误。 */
static void host_wide(const char *text, wchar_t *wide, int cap)
{
    assert(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, wide, cap) > 0);
}

static DIR *host_opendir(const char *path)
{
    char pattern[512];
    if (snprintf(pattern, sizeof(pattern), "%s/*", path) >= (int)sizeof(pattern)) return NULL;
    wchar_t wide[512];
    host_wide(pattern, wide, 512);
    DIR *dir = calloc(1, sizeof(*dir));
    if (!dir) return NULL;
    dir->handle = FindFirstFileW(wide, &dir->data);
    if (dir->handle == INVALID_HANDLE_VALUE) { free(dir); return NULL; }
    dir->first = true;
    ++dir_opens;
    ++dir_live;
    return dir;
}

static struct dirent *host_readdir(DIR *dir)
{
    if (!dir->first && !FindNextFileW(dir->handle, &dir->data)) return NULL;
    dir->first = false;
    assert(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, dir->data.cFileName, -1,
                              dir->entry.d_name, (int)sizeof(dir->entry.d_name), NULL, NULL) > 0);
    dir->entry.d_type = force_unknown ? DT_UNKNOWN :
        (dir->data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? DT_DIR : DT_REG;
    return &dir->entry;
}

static int host_closedir(DIR *dir)
{
    int rc = FindClose(dir->handle) ? 0 : -1;
    free(dir);
    assert(dir_live);
    --dir_live;
    return rc;
}
#else
static DIR *host_opendir(const char *path)
{
    DIR *dir = opendir(path);
    if (dir) { ++dir_opens; ++dir_live; }
    return dir;
}
static struct dirent *host_readdir(DIR *dir)
{
    struct dirent *entry = readdir(dir);
    if (entry && force_unknown) entry->d_type = DT_UNKNOWN;
    return entry;
}
static int host_closedir(DIR *dir)
{
    int rc = closedir(dir);
    assert(dir_live);
    --dir_live;
    return rc;
}
#endif

static size_t host_strlcpy(char *dest, const char *src, size_t cap)
{
    size_t len = strlen(src);
    if (cap) {
        size_t copied = len < cap ? len : cap - 1;
        memcpy(dest, src, copied);
        dest[copied] = 0;
    }
    return len;
}

static int tracked_stat(const char *path, struct stat *st)
{
    ++stat_calls;
    if (fail_stat) { errno = EIO; return -1; }
#ifdef _WIN32
    wchar_t wide[512];
    host_wide(path, wide, 512);
    struct _stat64i32 native;
    int rc = _wstat64i32(wide, &native);
    if (!rc) {
        /* 生产迭代器只使用类型与尺寸，避免混用 MSVC 的两种 stat 结构。 */
        memset(st, 0, sizeof(*st));
        st->st_mode = native.st_mode;
        st->st_size = native.st_size;
    }
    return rc;
#else
    return stat(path, st);
#endif
}
static FILE *tracked_fopen(const char *path, const char *mode)
{
    ++meta_opens;
#ifdef _WIN32
    wchar_t wide[512], wide_mode[16];
    host_wide(path, wide, 512);
    host_wide(mode, wide_mode, 16);
    FILE *file = _wfopen(wide, wide_mode);
#else
    FILE *file = fopen(path, mode);
#endif
    if (file) ++file_live;
    return file;
}
static int tracked_fclose(FILE *file)
{
    assert(file_live);
    --file_live;
    return fclose(file);
}
static void *tracked_calloc(size_t count, size_t size)
{
    if (fail_alloc) return NULL;
    void *ptr = calloc(count, size);
    if (ptr) ++iter_live;
    return ptr;
}
static void tracked_free(void *ptr)
{
    if (ptr) { assert(iter_live); --iter_live; }
    free(ptr);
}

#define opendir host_opendir
#define readdir host_readdir
#define closedir host_closedir
#define strlcpy host_strlcpy
#define stat(path, st) tracked_stat(path, st)
#define calloc tracked_calloc
#define free tracked_free
#include "scan_iterator.inc"
#undef calloc
#undef free
#define fopen tracked_fopen
#define fclose tracked_fclose
#define ESP_LOGW(...) (++warnings)
#include "scan_runtime.inc"
#undef fopen
#undef fclose
#undef stat
#undef opendir
#undef readdir
#undef closedir

static svc_storage_entry_t *next_mode(svc_storage_iter_t iter, bool with_size)
{
#if SCAN_CANDIDATE
    return with_size ? svc_storage_iter_next(iter) : svc_storage_iter_next_ex(iter, false);
#else
    (void)with_size;
    return svc_storage_iter_next(iter);
#endif
}

static void reset_counters(void)
{
    assert(!dir_live && !iter_live && !file_live);
    stat_calls = meta_opens = dir_opens = warnings = 0;
}

static void iterator_case(bool unknown, bool with_size, bool io_failure)
{
    reset_counters();
    force_unknown = unknown;
    fail_stat = io_failure;
    svc_storage_iter_t iter = NULL;
    assert(svc_storage_iter_start("types", &iter) == ESP_OK);
    bool saw_dir = false, saw_file = false;
    svc_storage_entry_t *entry;
    while ((entry = next_mode(iter, with_size)) != NULL) {
        if (!strcmp(entry->name, "folder")) {
            saw_dir = true;
            bool expected_dir = !unknown || (SCAN_CANDIDATE && !io_failure);
            assert(entry->is_dir == expected_dir);
            struct stat folder_stat;
            assert(stat("types/folder", &folder_stat) == 0);
            size_t expected_size = unknown && !SCAN_CANDIDATE && !io_failure ? (size_t)folder_stat.st_size : 0;
            assert(entry->size == expected_size);
        } else if (!strcmp(entry->name, "sample.lua")) {
            saw_file = true;
            assert(!entry->is_dir);
            size_t expected_size = !io_failure && (with_size || !SCAN_CANDIDATE) ? 7 : 0;
            assert(entry->size == expected_size);
        } else assert(!"dot entries must be skipped");
    }
    assert(saw_dir && saw_file);
    unsigned expected_calls = unknown ? 2 : (with_size || !SCAN_CANDIDATE) ? 1 : 0;
    assert(stat_calls == expected_calls);
    svc_storage_iter_end(iter);
    assert(!dir_live && !iter_live);
    force_unknown = fail_stat = false;
}

static void unit_cases(void)
{
    assert(svc_storage_iter_start(NULL, NULL) == ESP_ERR_INVALID_ARG);
    assert(!svc_storage_iter_next(NULL));
    assert(!next_mode(NULL, false));
    svc_storage_iter_end(NULL);
    svc_storage_iter_t iter = NULL;
    assert(svc_storage_iter_start("missing-root", &iter) == ESP_ERR_NOT_FOUND);
    assert(!dir_live && !iter_live);
    fail_alloc = true;
    assert(svc_storage_iter_start("types", &iter) == ESP_ERR_NO_MEM);
    fail_alloc = false;
    for (unsigned unknown = 0; unknown < 2; ++unknown)
        for (unsigned with_size = 0; with_size < 2; ++with_size)
            for (unsigned fail = 0; fail < 2; ++fail)
                iterator_case(unknown != 0, with_size != 0, fail != 0);
    /* 未知目录查询失败仍是旧接口的非目录、尺寸 0；不声称类型已确认。 */
    assert(!dir_live && !iter_live && !file_live);
}

static int compare_info(const void *a, const void *b)
{
    return strcmp(((const fw_script_info_t *)a)->path, ((const fw_script_info_t *)b)->path);
}
static uint64_t digest_text(uint64_t hash, const char *text)
{
    do { hash = (hash ^ (unsigned char)*text) * UINT64_C(1099511628211); } while (*text++);
    return hash;
}
static double clock_us(void)
{
#ifdef _WIN32
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return (double)now.QuadPart * 1000000.0 / (double)freq.QuadPart;
#else
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec * 1000000.0 + (double)now.tv_nsec / 1000.0;
#endif
}

static void scan_cases(void)
{
    const size_t caps[] = { 0, 1, 64 };
    fw_script_info_t *out = calloc(64, sizeof(*out));
    assert(out);
    size_t count = 123;
    assert(fw_script_scan(NULL, 64, &count) == ESP_ERR_INVALID_ARG);
    assert(fw_script_scan(out, 64, NULL) == ESP_ERR_INVALID_ARG);
    for (size_t cap_index = 0; cap_index < sizeof(caps) / sizeof(*caps); ++cap_index) {
        size_t cap = caps[cap_index];
        uint64_t expected_digest = 0;
        for (unsigned run = 0; run < 34; ++run) {
            reset_counters();
            memset(out, 0, 64 * sizeof(*out));
            double start = clock_us();
            assert(fw_script_scan(out, cap, &count) == ESP_OK);
            double elapsed = clock_us() - start;
            assert(count <= cap && !dir_live && !iter_live && !file_live);
            qsort(out, count, sizeof(*out), compare_info);
            uint64_t digest = UINT64_C(14695981039346656037);
            for (size_t i = 0; i < count; ++i) {
                digest = digest_text(digest, out[i].path);
                digest = digest_text(digest, out[i].name);
                digest = digest_text(digest, out[i].desc);
            }
            if (run) assert(digest == expected_digest);
            expected_digest = digest;
            if (!cap) assert(!dir_opens && !meta_opens && !stat_calls);
            if (run >= 3)
                printf("{\"cap\":%zu,\"count\":%zu,\"digest\":\"%016" PRIx64 "\","
                       "\"stat_calls\":%u,\"meta_opens\":%u,\"dir_opens\":%u,"
                       "\"warnings\":%u,\"dir_live\":%u,\"iter_live\":%u,\"file_live\":%u,"
                       "\"host_us\":%.3f}\n",
                       cap, count, digest, stat_calls, meta_opens, dir_opens, warnings,
                       dir_live, iter_live, file_live, elapsed);
        }
    }
#if SCAN_CANDIDATE
    /* 所有目录项不提供类型时仍应找到同一批脚本，且不得泄漏句柄。 */
    reset_counters();
    force_unknown = true;
    assert(fw_script_scan(out, 64, &count) == ESP_OK);
    qsort(out, count, sizeof(*out), compare_info);
    uint64_t unknown_digest = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < count; ++i) {
        unknown_digest = digest_text(unknown_digest, out[i].path);
        unknown_digest = digest_text(unknown_digest, out[i].name);
        unknown_digest = digest_text(unknown_digest, out[i].desc);
    }
    force_unknown = false;
    size_t known_count = 0;
    fw_script_info_t *known = calloc(64, sizeof(*known));
    assert(known && fw_script_scan(known, 64, &known_count) == ESP_OK);
    qsort(known, known_count, sizeof(*known), compare_info);
    uint64_t known_digest = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < known_count; ++i) {
        known_digest = digest_text(known_digest, known[i].path);
        known_digest = digest_text(known_digest, known[i].name);
        known_digest = digest_text(known_digest, known[i].desc);
    }
    assert(count == known_count && unknown_digest == known_digest);
    free(known);
#endif
    free(out);
    assert(!dir_live && !iter_live && !file_live);
}

/* 受控夹具的字段不含制表符或换行；输出原始 UTF-8 字节供预期字符串断言。 */
static void dump_results(void)
{
    fw_script_info_t *out = calloc(64, sizeof(*out));
    assert(out);
    size_t count = 0;
    reset_counters();
    assert(fw_script_scan(out, 64, &count) == ESP_OK);
    qsort(out, count, sizeof(*out), compare_info);
    for (size_t i = 0; i < count; ++i)
        printf("%s\t%s\t%s\n", out[i].path, out[i].name, out[i].desc);
    free(out);
    assert(!dir_live && !iter_live && !file_live);
}

int main(int argc, char **argv)
{
    unit_cases();
    if (argc == 2 && !strcmp(argv[1], "--dump")) dump_results();
    else {
        assert(argc == 1);
        scan_cases();
    }
    return 0;
}
