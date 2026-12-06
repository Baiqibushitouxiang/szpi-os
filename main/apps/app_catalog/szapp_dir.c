/* SPDX-FileCopyrightText: 2026 SZPI-OS */
#include "szapp_dir.h"
#include "szapp_paths.h"
#ifdef ESP_PLATFORM
#include "esp_log.h"
static const char *TAG = "app.directory";
#endif
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#include <unistd.h>
#else
#include <dirent.h>
#endif

esp_err_t szapp_dir_type(const char *path, bool directory)
{
    struct stat st;
#ifdef _WIN32
    DWORD attr = GetFileAttributesA(path);
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT))
        return ESP_ERR_INVALID_STATE;
#endif
#if defined(_WIN32) || defined(ESP_PLATFORM)
    /* 板上的 TF 卡为 FatFs，不支持符号链接。 */
    int rc = stat(path, &st);
#else
    int rc = lstat(path, &st);
#endif
    if (rc) return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    return (directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode)) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static bool equals_ci(const char *s, size_t n, const char *word)
{
    if (strlen(word) != n) return false;
    for (size_t i = 0; i < n; ++i) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (c != word[i]) return false;
    }
    return true;
}

static bool valid_component(const char *s, size_t n)
{
    if (!n || s[0] == '.' || s[n-1] == '.' || s[n-1] == ' ') return false;
    for (size_t i = 0; i < n; ++i)
        if ((unsigned char)s[i] < 32 || s[i] == 127 || strchr("\\:*?\"<>|~", s[i])) return false;
    size_t stem = 0;
    while (stem < n && s[stem] != '.') ++stem;
    if (equals_ci(s, stem, "con") || equals_ci(s, stem, "prn") ||
        equals_ci(s, stem, "aux") || equals_ci(s, stem, "nul")) return false;
    return !(stem == 4 && s[3] >= '1' && s[3] <= '9' &&
             (equals_ci(s, 3, "com") || equals_ci(s, 3, "lpt")));
}

/* 外部引用用逻辑卡路径持久化；测试时卡根映射到隔离的工作目录。 */
esp_err_t szapp_dir_entry(const char *absolute, const char *id, char entry[SZAPP_PATH_CAP], bool check)
{
    if (!absolute || strncmp(absolute, "/sdcard/", 8) ||
        strlen(absolute) + sizeof("/main.lua") > SZAPP_PATH_CAP ||
        strcmp(strrchr(absolute, '/') + 1, id)) return ESP_ERR_INVALID_ARG;
    const char *s = absolute + 8;
    strcpy(entry, SZAPP_ROOT);
    while (*s) {
        size_t n = strcspn(s, "/");
        if (!valid_component(s, n) || (s == absolute + 8 &&
            (equals_ci(s,n,"packages") || equals_ci(s,n,"system volume information") ||
             equals_ci(s,n,"$recycle.bin") || equals_ci(s,n,"apps")))) return ESP_ERR_INVALID_ARG;
        size_t at = strlen(entry);
        entry[at++] = '/';
        memcpy(entry + at, s, n);
        entry[at + n] = 0;
        if (check) {
            esp_err_t err = szapp_dir_type(entry, true);
            if (err != ESP_OK) return err;
        }
        s += n;
        if (*s) ++s;
    }
    strcat(entry, "/main.lua");
    return check ? szapp_dir_type(entry, false) : ESP_OK;
}

static esp_err_t list_one(const char *name, bool directory_seen,
                          szapp_launcher_entry_t *out, size_t cap, size_t *count)
{
    if (!szapp_valid_id(name)) return ESP_OK;
    szapp_info_t item;
    esp_err_t err = szapp_dir_status(name, directory_seen, &item);
    if (err == ESP_OK) {
        size_t stored = *count < cap ? *count : cap;
        size_t pos = stored;
        while (pos && strcmp(item.id, out[pos - 1].id) < 0) --pos;
        /* 超过桌面容量时仍保留 ID 最靠前的项目，不受 FAT 枚举顺序影响。 */
        if (pos < cap) {
            size_t tail = stored < cap ? stored : cap - 1;
            memmove(out + pos + 1, out + pos, (tail - pos) * sizeof(*out));
            memcpy(out[pos].id, item.id, sizeof(item.id));
            memcpy(out[pos].name, item.name, sizeof(item.name));
        }
        ++*count;
    }
    if (err == ESP_FAIL || err == ESP_ERR_NO_MEM) {
#ifdef ESP_PLATFORM
        ESP_LOGW(TAG, "cannot enumerate %s: %s", name, esp_err_to_name(err));
#endif
        return err;
    }
    return ESP_OK;
}

esp_err_t szapp_dir_list(szapp_launcher_entry_t *out, size_t cap, size_t *count)
{
    esp_err_t err = szapp_dir_type(SZAPP_APPS, true);
    if (err == ESP_ERR_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
#ifdef _WIN32
    WIN32_FIND_DATAA data;
    HANDLE h = FindFirstFileA(SZAPP_APPS "/*", &data);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND ? ESP_OK : ESP_FAIL;
    do {
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            err = list_one(data.cFileName, false, out, cap, count);
    } while (err == ESP_OK && FindNextFileA(h, &data));
    if (err == ESP_OK && GetLastError() != ERROR_NO_MORE_FILES) err = ESP_FAIL;
    FindClose(h);
#else
    DIR *dir = opendir(SZAPP_APPS);
    if (!dir) return ESP_FAIL;
    while (err == ESP_OK) {
        errno = 0;
        struct dirent *e = readdir(dir);
        if (!e) {
            if (errno) err = ESP_FAIL;
            break;
        }
#ifdef ESP_PLATFORM
        /* FatFs 直接提供目录类型，不必为每个条目重查父目录。 */
        if (e->d_type == DT_REG) continue;
        err = list_one(e->d_name, e->d_type == DT_DIR, out, cap, count);
#else
        err = list_one(e->d_name, false, out, cap, count);
#endif
    }
    if (closedir(dir)) err = ESP_FAIL;
#endif
    return err;
}
