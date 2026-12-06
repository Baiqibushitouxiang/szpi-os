/* SPDX-FileCopyrightText: 2026 SZPI-OS */
#include "szapp.h"
#include "szapp_paths.h"
#include "szapp_dir.h"
#include "fw_script.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lua.h"
#include "lauxlib.h"
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *TAG = "app.catalog";
static atomic_flag s_busy = ATOMIC_FLAG_INIT;
static char s_launched[SZAPP_ID_MAX + 1];
enum { PATH_CAP = SZAPP_PATH_CAP };
#define LINK_FILE ".szapp-link"
#define LINK_MAGIC "SZAPP-DIR-1\n"
_Static_assert(sizeof(SZAPP_PACKAGES) + SZAPP_ID_MAX + 8 < PATH_CAP, "package path");
_Static_assert(sizeof(SZAPP_APPS) + SZAPP_ID_MAX + 32 < PATH_CAP, "entry path");

bool szapp_valid_id(const char *id)
{
    if (!id || *id < 'a' || *id > 'z') return false;
    size_t n = 0;
    for (; id[n]; ++n) {
        char c = id[n];
        if (n >= SZAPP_ID_MAX || !((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
            return false;
    }
    if (!strcmp(id, "con") || !strcmp(id, "aux") || !strcmp(id, "nul") || !strcmp(id, "prn")) return false;
    return !(n == 4 && id[3] >= '1' && id[3] <= '9' &&
             (!strncmp(id, "com", 3) || !strncmp(id, "lpt", 3)));
}

static bool valid_text(const unsigned char *p, size_t n)
{
    for (size_t i = 0; i < n;) {
        unsigned c = p[i++];
        if (c < 128) {
            if ((c < 32 && c != '\n' && c != '\t' && c != '\r') || c == 127) return false;
            continue;
        }
        if (c < 0xc2 || c > 0xf4) return false;
        unsigned tails = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        if (n - i < tails || (c == 0xe0 && p[i] < 0xa0) || (c == 0xed && p[i] >= 0xa0) ||
            (c == 0xf0 && p[i] < 0x90) || (c == 0xf4 && p[i] >= 0x90)) return false;
        while (tails--) if ((p[i++] & 0xc0) != 0x80) return false;
    }
    return true;
}

static bool positive_number(const char *s, uint32_t *out)
{
    uint32_t n = 0;
    if (*s < '1' || *s > '9') return false;
    for (; *s; ++s) {
        if (*s < '0' || *s > '9' || n > (UINT32_MAX - (unsigned)(*s - '0')) / 10) return false;
        n = n * 10 + (unsigned)(*s - '0');
    }
    *out = n;
    return true;
}

static bool permissions(const char *s)
{
    static const char *const modules[] = {
        "ui","sys","timer","input","event","io","file","audio","net","mqtt","ws","bt",
        "camera","imu","settings","util","json","web"
    };
    unsigned used = 0;
    while (*s) {
        size_t n = strcspn(s, ", \t");
        size_t i = 0;
        while (i < sizeof(modules)/sizeof(*modules) &&
               (strlen(modules[i]) != n || strncmp(s, modules[i], n))) ++i;
        if (i == sizeof(modules)/sizeof(*modules) || (used & (1u << i))) return false;
        used |= 1u << i;
        s += n;
        while (*s == ' ' || *s == '\t') ++s;
        if (*s == ',') {
            ++s;
            while (*s == ' ' || *s == '\t') ++s;
            if (!*s) return false;
        }
    }
    return used != 0;
}

static esp_err_t manifest_line(const char *id, const char *text, size_t n, unsigned lines,
                               unsigned *seen, szapp_info_t *out)
{
    unsigned fields = *seen;
    enum { ID=1, VERSION=2, API=4, NAME=8, PERM=16, LAYOUT=32 };
    if ((fields & 31) != 31 && (lines > 20 || n >= 159)) return ESP_ERR_INVALID_RESPONSE;
        if (n && text[n-1] == '\r') --n;
        const char *p = text;
        while (n && (*p == ' ' || *p == '\t')) { ++p; --n; }
        if (n >= 2) { p += 2; n -= 2; }
        while (n && (*p == ' ' || *p == '\t')) { ++p; --n; }
        char line[160];
        if (n && *p == '@') {
            if (n >= sizeof(line)) return ESP_ERR_INVALID_RESPONSE;
            memcpy(line, p, n);
            while (n && (line[n-1] == ' ' || line[n-1] == '\t')) --n;
            line[n] = 0;
            char *v = strpbrk(line, " \t");
            if (!v) return ESP_ERR_INVALID_RESPONSE;
            *v++ = 0;
            v += strspn(v, " \t");
            if (!*v || strchr(v, '\r') || strstr(v, "@perm")) return ESP_ERR_INVALID_RESPONSE;
            unsigned bit;
            if (!strcmp(line, "@id")) {
                if (strcmp(v, id)) return ESP_ERR_INVALID_RESPONSE;
                strcpy(out->id, id);
                bit = ID;
            } else if (!strcmp(line, "@version")) {
                if (!positive_number(v, &out->version)) return ESP_ERR_INVALID_VERSION;
                bit = VERSION;
            } else if (!strcmp(line, "@api")) {
                if (strcmp(v, "1")) return ESP_ERR_NOT_SUPPORTED;
                out->api = 1;
                bit = API;
            } else if (!strcmp(line, "@name")) {
                if (strlen(v) >= sizeof(out->name) || strchr(v, '\t')) return ESP_ERR_INVALID_RESPONSE;
                strcpy(out->name, v);
                bit = NAME;
            } else if (!strcmp(line, "@perm")) {
                if (strlen(v) >= sizeof(out->perm) || !permissions(v)) return ESP_ERR_INVALID_RESPONSE;
                strcpy(out->perm, v);
                bit = PERM;
            } else if (!strcmp(line, "@layout")) {
                if (strcmp(v, "directory") && strcmp(v, "dir")) return ESP_ERR_NOT_SUPPORTED;
                out->directory = true;
                bit = LAYOUT;
            } else return ESP_ERR_INVALID_RESPONSE;
            if (fields & bit) return ESP_ERR_INVALID_RESPONSE;
            fields |= bit;
        } else if (!(fields & PERM)) {
            /* fw_script 取第一处 @perm，包括普通注释中出现的字样。 */
            for (size_t j = 0; j + 5 <= n; ++j)
                if (!memcmp(p + j, "@perm", 5)) return ESP_ERR_INVALID_RESPONSE;
        }
    *seen = fields;
    return ESP_OK;
}

/* 文件模式在正文第一行的首个非注释标记即停止。内存模式解析实际交给 Lua 的快照。 */
static esp_err_t manifest(const char *id, FILE *f, const char *text, szapp_info_t *out)
{
    unsigned char prefix[3];
    size_t prefetched = 0, consumed = 0;
    if (f) {
        prefetched = fread(prefix, 1, sizeof(prefix), f);
        if (ferror(f)) return ESP_FAIL;
        if (prefetched == sizeof(prefix) && !memcmp(prefix, "\xef\xbb\xbf", sizeof(prefix)))
            consumed = prefetched;
    } else if (!strncmp(text, "\xef\xbb\xbf", 3)) text += 3;
    unsigned seen = 0, lines = 0;
    size_t scanned = 0;
    for (;;) {
        char line[160];
        size_t n = 0;
        bool comment = false, dash = false, body = false, oversized = false;
        int c;
        for (;;) {
            /* 即使文件以大量空白或注释开头，状态查询也只读固定大小的头部。 */
            if (f && scanned >= 4096) return ESP_ERR_INVALID_RESPONSE;
            c = f ? (consumed < prefetched ? prefix[consumed++] : fgetc(f)) :
                *text ? (unsigned char)*text++ : EOF;
            ++scanned;
            if (c == EOF || c == '\n') break;
            if (!c) return ESP_ERR_INVALID_RESPONSE;
            if (!comment) {
                if (dash && c == '-') comment = true;
                else if (!dash && c == '-') dash = true;
                else if (dash || (c != ' ' && c != '\t' && c != '\r')) body = true;
            }
            if (body) break;
            if (n < sizeof(line) - 1) line[n++] = (char)c;
            else oversized = true;
        }
        if (f && ferror(f)) return ESP_FAIL;
        if (body || (dash && !comment)) return (seen & 31) == 31 ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
        if (oversized) {
            /* v1 允许完整清单后的长普通注释；声明本身始终有长度上限。 */
            line[n] = 0;
            const char *p = line + strspn(line, " \t");
            if (strncmp(p, "--", 2) || (seen & 31) != 31) return ESP_ERR_INVALID_RESPONSE;
            p += 2;
            p += strspn(p, " \t");
            if (!*p || *p == '@') return ESP_ERR_INVALID_RESPONSE;
        } else {
            if (!valid_text((const unsigned char *)line, n)) return ESP_ERR_INVALID_RESPONSE;
            esp_err_t err = manifest_line(id, line, n, lines + 1, &seen, out);
            if (err != ESP_OK) return err;
        }
        ++lines;
        if (c == EOF) return ESP_ERR_INVALID_RESPONSE;
    }
}

static esp_err_t io_error(void)
{
    return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
}

/* 调用者已检查路径类型（主机上也排除符号链接）。从打开的文件取大小，不遍历到文件尾。 */
static esp_err_t load_entry(const char *id, const char *path, szapp_info_t *info, char **bytes, size_t *length)
{
    if (!info || !szapp_valid_id(id)) return ESP_ERR_INVALID_ARG;
    *info = (szapp_info_t){0};
    FILE *f = fopen(path, "rb");
    if (!f) return io_error();
    esp_err_t err = ESP_OK;
    struct stat st;
    char *buf = NULL;
    size_t size = 0;
    if (fstat(fileno(f), &st)) err = ESP_FAIL;
    else if (!S_ISREG(st.st_mode)) err = ESP_ERR_INVALID_STATE;
    else if (st.st_size < 1 || (uintmax_t)st.st_size > SZAPP_MAX_BYTES) err = ESP_ERR_INVALID_SIZE;
    else {
        size = (size_t)st.st_size;
        if (!bytes) err = manifest(id, f, NULL, info);
        else if (!(buf = malloc(size + 1))) err = ESP_ERR_NO_MEM;
        else if (fread(buf, 1, size, f) != size || fgetc(f) != EOF || ferror(f)) err = ESP_FAIL;
    }
    if (fclose(f)) err = ESP_FAIL;
    if (err == ESP_OK && bytes) {
        buf[size] = 0;
        err = valid_text((unsigned char *)buf, size) ? manifest(id, NULL, buf, info) : ESP_ERR_INVALID_RESPONSE;
    }
    if (err == ESP_OK && bytes) {
        *bytes = buf;
        *length = (size_t)size;
    } else free(buf);
    return err;
}

/* 先检查两个占位文件；损坏的引用、冲突的入口也不能被覆盖。 */
static esp_err_t registration(const char *id, char path[PATH_CAP], bool directory_seen, bool *linked)
{
    esp_err_t err;
    if (!directory_seen) {
        err = szapp_dir_type(SZAPP_APPS, true);
        if (err != ESP_OK) return err;
        snprintf(path, PATH_CAP, SZAPP_APPS "/%s", id);
        err = szapp_dir_type(path, true);
        if (err != ESP_OK) return err;
    }
    snprintf(path, PATH_CAP, SZAPP_APPS "/%s/main.lua", id);
    esp_err_t direct = szapp_dir_type(path, false);
    if (direct != ESP_OK && direct != ESP_ERR_NOT_FOUND) return direct;
    char marker[PATH_CAP];
    snprintf(marker, sizeof(marker), SZAPP_APPS "/%s/" LINK_FILE, id);
    err = szapp_dir_type(marker, false);
    if (err == ESP_ERR_NOT_FOUND) {
        *linked = false;
        return direct;
    }
    if (err != ESP_OK) return err;
    if (direct == ESP_OK) return ESP_ERR_INVALID_STATE;
    *linked = true;
    strcpy(path, marker);
    return ESP_OK;
}

static esp_err_t resolve_link(const char *marker, const char *id, char entry[PATH_CAP], bool check)
{
    FILE *f = fopen(marker, "rb");
    if (!f) return io_error();
    char record[sizeof(LINK_MAGIC) + PATH_CAP + 1];
    size_t n = fread(record, 1, sizeof(record), f);
    bool failed = ferror(f) != 0;
    if (fclose(f) || failed) return ESP_FAIL;
    size_t prefix = sizeof(LINK_MAGIC) - 1;
    if (n <= prefix || n == sizeof(record) || record[n-1] != '\n' ||
        memcmp(record, LINK_MAGIC, prefix) || memchr(record, 0, n)) return ESP_ERR_INVALID_RESPONSE;
    record[n-1] = 0;
    return szapp_dir_entry(record + prefix, id, entry, check);
}

static esp_err_t load_installed(const char *id, char entry[PATH_CAP], bool directory_seen, szapp_info_t *info,
                                char **bytes, size_t *size)
{
    bool linked;
    esp_err_t err = registration(id, entry, directory_seen, &linked);
    if (err == ESP_OK && linked) err = resolve_link(entry, id, entry, true);
    if (err == ESP_OK) err = load_entry(id, entry, info, bytes, size);
    if (err == ESP_OK) {
        if (linked && !info->directory) return ESP_ERR_INVALID_RESPONSE;
        info->linked = linked;
    }
    return err;
}

static esp_err_t load_source(const char *id, szapp_info_t *info, char **bytes, size_t *size)
{
    esp_err_t err = szapp_dir_type(SZAPP_PACKAGES, true);
    if (err != ESP_OK) return err;
    char path[PATH_CAP];
    snprintf(path, sizeof(path), SZAPP_PACKAGES "/%s.szapp", id);
    err = szapp_dir_type(path, false);
    if (err != ESP_OK) return err;
    err = load_entry(id, path, info, bytes, size);
    return err == ESP_OK && info->directory ? ESP_ERR_NOT_SUPPORTED : err;
}

esp_err_t szapp_status(const char *id, szapp_info_t *out)
{
    return szapp_dir_status(id, false, out);
}

esp_err_t szapp_dir_status(const char *id, bool directory_seen, szapp_info_t *out)
{
    if (!out || !szapp_valid_id(id)) return ESP_ERR_INVALID_ARG;
    char entry[PATH_CAP];
    return load_installed(id, entry, directory_seen, out, NULL, NULL);
}

esp_err_t szapp_source_info(const char *id, szapp_info_t *out)
{
    if (!out || !szapp_valid_id(id)) return ESP_ERR_INVALID_ARG;
    return load_source(id, out, NULL, NULL);
}

esp_err_t szapp_list_installed(szapp_launcher_entry_t *out, size_t capacity, size_t *count)
{
    if (!count || (!out && capacity)) return ESP_ERR_INVALID_ARG;
    *count = 0;
    esp_err_t err = szapp_dir_list(out, capacity, count);
    return err == ESP_OK && out && *count > capacity ? ESP_ERR_INVALID_SIZE : err;
}

static esp_err_t check_lua(const char *id, const char *buf, size_t n)
{
    lua_State *L = luaL_newstate();
    if (!L) return ESP_ERR_NO_MEM;
    if (n >= 3 && !memcmp(buf, "\xef\xbb\xbf", 3)) { buf += 3; n -= 3; }
    int rc = luaL_loadbufferx(L, buf, n, id, "t");
    lua_close(L);
    return rc == LUA_OK ? ESP_OK : rc == LUA_ERRMEM ? ESP_ERR_NO_MEM : ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t ensure_dir(const char *path)
{
    if (mkdir(path, 0777) && errno != EEXIST) return io_error();
    return szapp_dir_type(path, true);
}

static esp_err_t publish(const char *id, const char *filename, const char *buf, size_t size)
{
    char dir[PATH_CAP], final[PATH_CAP], part[PATH_CAP];
    snprintf(dir, sizeof(dir), SZAPP_APPS "/%s", id);
    esp_err_t err = ensure_dir(SZAPP_APPS);
    if (err == ESP_OK) err = ensure_dir(dir);
    if (err != ESP_OK) return err;
    bool linked;
    err = registration(id, final, false, &linked);
    if (err != ESP_ERR_NOT_FOUND) return err == ESP_OK ? ESP_ERR_INVALID_STATE : err;
    snprintf(final, sizeof(final), SZAPP_APPS "/%s/%s", id, filename);

    /* 始终独占新建；断电遗留的 .part 和用户同名文件都不截断、不删除。 */
    static uint32_t serial;
    int fd;
    do {
        snprintf(part, sizeof(part), SZAPP_APPS "/%s/.install-%08lx.part", id, (unsigned long)++serial);
        fd = open(part, O_WRONLY | O_CREAT | O_EXCL, 0666);
    } while (fd < 0 && errno == EEXIST);
    if (fd < 0) return ESP_FAIL;
    static _Alignas(4) unsigned char dma_buf[1024];
    err = ESP_OK;
    while (size && err == ESP_OK) {
        size_t chunk = size < sizeof(dma_buf) ? size : sizeof(dma_buf);
        memcpy(dma_buf, buf, chunk);
        if (write(fd, dma_buf, chunk) != (ssize_t)chunk) err = ESP_FAIL;
        buf += chunk;
        size -= chunk;
    }
    if (err == ESP_OK && fsync(fd)) err = ESP_FAIL;
    if (close(fd)) err = ESP_FAIL;
    if (err == ESP_OK) {
#if defined(ESP_PLATFORM) || defined(_WIN32)
        /* FatFs 和 Windows 的 rename 都拒绝已存在的目标。 */
        if (!rename(part, final)) return ESP_OK;
#else
        if (!link(part, final)) {
            unlink(part);
            return ESP_OK;
        }
#endif
        err = errno == EEXIST ? ESP_ERR_INVALID_STATE : ESP_FAIL;
    }
    if (unlink(part)) ESP_LOGW(TAG, "staging cleanup failed: %s", part);
    return err;
}

esp_err_t szapp_install(const char *id)
{
    if (!szapp_valid_id(id)) return ESP_ERR_INVALID_ARG;
    if (atomic_flag_test_and_set(&s_busy)) return ESP_ERR_TIMEOUT;
    szapp_info_t info;
    char *bytes = NULL;
    size_t n = 0;
    esp_err_t err = load_source(id, &info, &bytes, &n);
    if (err == ESP_OK) err = check_lua(id, bytes, n);
    if (err == ESP_OK) err = publish(id, "main.lua", bytes, n);
    free(bytes);
    atomic_flag_clear(&s_busy);
    return err;
}

esp_err_t szapp_link_directory(const char *absolute_dir)
{
    const char *slash = absolute_dir ? strrchr(absolute_dir, '/') : NULL;
    if (!slash || !szapp_valid_id(slash + 1)) return ESP_ERR_INVALID_ARG;
    const char *id = slash + 1;
    if (atomic_flag_test_and_set(&s_busy)) return ESP_ERR_TIMEOUT;
    char entry[PATH_CAP];
    esp_err_t err = szapp_dir_entry(absolute_dir, id, entry, true);
    szapp_info_t info;
    char *bytes = NULL;
    size_t size = 0;
    if (err == ESP_OK) err = load_entry(id, entry, &info, &bytes, &size);
    if (err == ESP_OK && !info.directory) err = ESP_ERR_INVALID_RESPONSE;
    if (err == ESP_OK) err = check_lua(id, bytes, size);
    free(bytes);
    if (err == ESP_OK) {
        char record[sizeof(LINK_MAGIC) + PATH_CAP + 1];
        int n = snprintf(record, sizeof(record), LINK_MAGIC "%s\n", absolute_dir);
        err = publish(id, LINK_FILE, record, (size_t)n);
    }
    atomic_flag_clear(&s_busy);
    return err;
}

esp_err_t szapp_remove(const char *id)
{
    if (!szapp_valid_id(id)) return ESP_ERR_INVALID_ARG;
    if (atomic_flag_test_and_set(&s_busy)) return ESP_ERR_TIMEOUT;
    char path[PATH_CAP];
    bool linked;
    esp_err_t err = registration(id, path, false, &linked);
    if (err == ESP_OK && !strcmp(id, s_launched) && xTaskGetHandle("script_task")) err = ESP_ERR_INVALID_STATE;
    if (err == ESP_OK) {
        if (linked) {
            char entry[PATH_CAP];
            err = resolve_link(path, id, entry, false);
        } else {
            szapp_info_t info;
            err = load_entry(id, path, &info, NULL, NULL);
            if (err == ESP_OK && info.directory) err = ESP_ERR_NOT_SUPPORTED;
        }
        if (err == ESP_OK && unlink(path)) err = io_error();
    }
    atomic_flag_clear(&s_busy);
    return err;
}

esp_err_t szapp_launch(const char *id)
{
    if (!szapp_valid_id(id)) return ESP_ERR_INVALID_ARG;
    if (atomic_flag_test_and_set(&s_busy)) return ESP_ERR_TIMEOUT;
    szapp_info_t info;
    char *bytes = NULL;
    size_t size = 0;
    char path[PATH_CAP];
    esp_err_t err = load_installed(id, path, false, &info, &bytes, &size);
    if (err == ESP_OK && info.directory) {
        char data[PATH_CAP];
        snprintf(data, sizeof(data), SZAPP_APPS "/%s/data", id);
        err = ensure_dir(data);
    }
    if (err == ESP_OK) {
        err = fw_script_run_package(path, bytes, size, info.perm);
        if (err == ESP_OK) strcpy(s_launched, id);
    }
    if (err != ESP_OK) free(bytes);
    atomic_flag_clear(&s_busy);
    return err;
}
