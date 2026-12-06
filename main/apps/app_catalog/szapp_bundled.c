/* 由用户导入，日常开机不访问应用包目录。 */
#include <stdbool.h>
#include "szapp_bundled.h"
#include "szapp_paths.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef SZPI_PLATFORM_CHECK
#include "psa/crypto.h"
#endif

static const char *TAG = "app.bundle";
#define PACKS(X) X(pantry) X(splitbill) X(flashcards) X(resistor) X(nonogram) \
                 X(packing) X(habit) X(loanbook) X(mastermind) X(tournament)
#define DECL(id) extern const unsigned char _binary_##id##_szapp_start[], _binary_##id##_szapp_end[];
PACKS(DECL)
#define ITEM(id) {#id, _binary_##id##_szapp_start, _binary_##id##_szapp_end},
static const struct { const char *id; const unsigned char *start, *end; } bundles[] = {PACKS(ITEM)};
size_t szapp_bundle_count(void) { return sizeof(bundles)/sizeof(bundles[0]); }
const char *szapp_bundle_id(size_t i) { return i < szapp_bundle_count() ? bundles[i].id : NULL; }

enum { IO_CHUNK = 4096, IO_ALIGN = 64, PATH_CAP = 96, NAME_LIMIT = 10000 };
static atomic_flag s_importing = ATOMIC_FLAG_INIT;

static unsigned char *io_buffer(void)
{
    return heap_caps_aligned_alloc(IO_ALIGN, IO_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
}

/* 只有内容、长度不同才返回 INVALID_RESPONSE；读卡、关文件失败不能作为修复授权。 */
static esp_err_t verify(size_t i, const char *path, unsigned char *buf)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return errno == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    const unsigned char *src = bundles[i].start;
    size_t size = bundles[i].end - src;
    size_t pos = 0;
    esp_err_t err = ESP_OK;
    for (;;) {
        size_t want = size - pos;
        if (want > IO_CHUNK) want = IO_CHUNK;
        ssize_t got = read(fd, buf, want ? want : 1);
        if (got < 0) {
            ESP_LOGE(TAG, "read %s offset=%zu errno=%d", path, pos, errno);
            err = ESP_FAIL;
            break;
        }
        if (!got || !want) {
            if (got || want) {
                ESP_LOGW(TAG, "length mismatch %s offset=%zu (%s)", path, pos, got ? "extra" : "EOF");
                err = ESP_ERR_INVALID_RESPONSE;
            }
            break;
        }
        if (memcmp(src + pos, buf, (size_t)got)) {
            size_t k = 0;
            while (buf[k] == src[pos + k]) ++k;
            ESP_LOGW(TAG, "byte mismatch %s offset=%zu expected=%02x actual=%02x",
                     path, pos + k, (unsigned)src[pos+k], (unsigned)buf[k]);
            err = ESP_ERR_INVALID_RESPONSE;
            break;
        }
        pos += (size_t)got;
    }
    return close(fd) == 0 ? err : ESP_FAIL;
}

bool szapp_bundle_matches(size_t i, const char *path)
{
    if (i >= szapp_bundle_count() || !path) return false;
    unsigned char *buf = io_buffer();
    if (!buf) return false;
    esp_err_t err = verify(i, path, buf);
    heap_caps_free(buf);
    return err == ESP_OK;
}

/* 编号跳过断电遗留的临时文件。O_EXCL 在本机 FatFs 上对应 FA_CREATE_NEW。 */
static int create_temp(const char *directory, const char *name, char tmp[PATH_CAP])
{
    for (unsigned n = 1; n <= NAME_LIMIT; ++n) {
        snprintf(tmp, PATH_CAP, "%s/%s.seed-%u.part", directory, name, n);
        int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd >= 0 || errno != EEXIST) return fd;
    }
    return -1;
}

static esp_err_t stage(size_t i, int fd, const char *tmp, unsigned char *buf)
{
    const unsigned char *src = bundles[i].start;
    size_t size = bundles[i].end - src;
    esp_err_t err = ESP_OK;
    for (size_t pos = 0; pos < size;) {
        size_t n = size - pos;
        if (n > IO_CHUNK) n = IO_CHUNK;
        memcpy(buf, src + pos, n);
        ssize_t wrote = write(fd, buf, n);
        if (wrote != (ssize_t)n) {
            ESP_LOGE(TAG, "short/failed write %s offset=%zu wrote=%d", tmp,
                     pos + (wrote > 0 ? (size_t)wrote : 0), (int)wrote);
            err = ESP_FAIL;
            break;
        }
        pos += n;
    }
    if (err == ESP_OK && fsync(fd) != 0) err = ESP_FAIL;
    if (close(fd) != 0) err = ESP_FAIL;
    return err == ESP_OK ? verify(i, tmp, buf) : err;
}

#ifdef SZPI_PLATFORM_CHECK
static bool first_import_id(const char *id)
{
    static const char *const allowed[] = {"pantry", "splitbill", "nonogram", "habit", "loanbook", "mastermind"};
    for (size_t j = 0; j < sizeof(allowed)/sizeof(allowed[0]); ++j) {
        if (!strcmp(id, allowed[j])) return true;
    }
    return false;
}

/* FatFs 的 f_rename 在卷锁内拒绝已有目标；碰到同名备份就试下一个编号。 */
static esp_err_t backup_original(const char *directory, const char *name, const char *path, char backup[PATH_CAP])
{
    for (unsigned n = 1; n <= NAME_LIMIT; ++n) {
        snprintf(backup, PATH_CAP, "%s/%s.first-%u.bak", directory, name, n);
        if (rename(path, backup) == 0) {
            ESP_LOGI(TAG, "original retained: %s", backup);
            return ESP_OK;
        }
        if (errno != EEXIST) break;
    }
    return ESP_FAIL;
}

static esp_err_t verify_first_tournament(const char *path, unsigned char *buf)
{
    static const uint8_t expected[32] = {
        0xbf,0x78,0x22,0x0e,0x52,0xa4,0x49,0x9f,0x82,0xfb,0x7a,0x8c,0x63,0xc2,0x60,0x13,
        0x58,0x0e,0x40,0x27,0x6c,0x51,0x70,0xeb,0x19,0xdf,0x05,0x6a,0xea,0xd3,0x08,0x81,
    };
    int fd = open(path, O_RDONLY);
    if (fd < 0) return ESP_FAIL;
    psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
    psa_status_t status = psa_crypto_init();
    if (status == PSA_SUCCESS) status = psa_hash_setup(&hash, PSA_ALG_SHA_256);
    esp_err_t err = ESP_FAIL;
    while (status == PSA_SUCCESS) {
        ssize_t got = read(fd, buf, IO_CHUNK);
        if (got < 0) break;
        if (!got) {
            status = psa_hash_verify(&hash, expected, sizeof(expected));
            if (status == PSA_SUCCESS) err = ESP_OK;
            else if (status == PSA_ERROR_INVALID_SIGNATURE) err = ESP_ERR_INVALID_STATE;
            break;
        }
        status = psa_hash_update(&hash, buf, (size_t)got);
    }
    psa_hash_abort(&hash);
    if (close(fd) != 0) err = ESP_FAIL;
    if (err != ESP_OK) ESP_LOGW(TAG, "first-import SHA-256 not verified: %s", path);
    return err;
}

typedef struct {
    const char *path, *dir, *name;
    bool old, staged, moved, published;
    char tmp[PATH_CAP], backup[PATH_CAP];
} tournament_file_t;

static esp_err_t repair_tournament(size_t i, unsigned char *buf)
{
    tournament_file_t files[] = {
        {.path=SZAPP_PACKAGES "/tournament.szapp", .dir=SZAPP_PACKAGES, .name="tournament"},
        {.path=SZAPP_APPS "/tournament/main.lua", .dir=SZAPP_APPS "/tournament", .name="main"},
    };
    esp_err_t err;
    for (size_t k = 0; k < 2; ++k) {
        tournament_file_t *f = &files[k];
        err = verify(i, f->path, buf);
        if (err == ESP_OK) continue;
        if (err != ESP_ERR_INVALID_RESPONSE) return err;
        err = verify_first_tournament(f->path, buf);
        if (err != ESP_OK) return err;
        f->old = true;
    }
    if (!files[0].old && !files[1].old) return ESP_OK;
    for (size_t k = 0; k < 2; ++k) {
        tournament_file_t *f = &files[k];
        if (!f->old) continue;
        int fd = create_temp(f->dir, f->name, f->tmp);
        if (fd < 0) { err = ESP_FAIL; goto cleanup; }
        f->staged = true;
        err = stage(i, fd, f->tmp, buf);
        if (err != ESP_OK) goto cleanup;
    }
    /* 两个临时件都已关盘并回读。重新核对两端，再将旧文件移到同目录的唯一备份名。 */
    for (size_t k = 0; k < 2; ++k) {
        tournament_file_t *f = &files[k];
        err = f->old ? verify_first_tournament(f->path, buf) : verify(i, f->path, buf);
        if (err != ESP_OK) goto cleanup;
    }
    for (size_t k = 0; k < 2; ++k) {
        tournament_file_t *f = &files[k];
        if (!f->old) continue;
        err = backup_original(f->dir, f->name, f->path, f->backup);
        if (err != ESP_OK) goto cleanup;
        f->moved = true;
        err = verify_first_tournament(f->backup, buf);
        if (err != ESP_OK) goto cleanup;
    }
    for (size_t k = 0; k < 2; ++k) {
        tournament_file_t *f = &files[k];
        if (f->old) {
            if (rename(f->tmp, f->path) != 0) { err = ESP_FAIL; goto cleanup; }
            f->staged = false;
            f->published = true;
        }
        err = verify(i, f->path, buf);
        if (err != ESP_OK) goto cleanup;
    }
cleanup:
    for (size_t k = 0; k < 2; ++k) {
        tournament_file_t *f = &files[k];
        if (f->moved && !f->published && rename(f->backup, f->path) != 0)
            ESP_LOGE(TAG, "restore failed; original retained at %s", f->backup);
        if (f->staged && unlink(f->tmp) != 0) ESP_LOGW(TAG, "temporary file retained: %s", f->tmp);
    }
    return err;
}
#endif

static esp_err_t publish(size_t i, unsigned char *buf, bool repair)
{
    char path[PATH_CAP], tmp[PATH_CAP];
    snprintf(path, sizeof(path), SZAPP_PACKAGES "/%s.szapp", bundles[i].id);
    struct stat st;
    bool existing = stat(path, &st) == 0;
    if (existing) {
        if (!S_ISREG(st.st_mode)) return ESP_ERR_INVALID_STATE;
        esp_err_t err = verify(i, path, buf);
        if (err != ESP_ERR_INVALID_RESPONSE) return err;
        if (!repair) return ESP_ERR_INVALID_STATE;
    } else if (errno != ENOENT) {
        return ESP_FAIL;
    }
    int fd = create_temp(SZAPP_PACKAGES, bundles[i].id, tmp);
    if (fd < 0) return ESP_FAIL;
    esp_err_t err = stage(i, fd, tmp, buf);
#ifdef SZPI_PLATFORM_CHECK
    char backup[PATH_CAP];
    bool backed_up = false;
    if (err == ESP_OK && existing && repair) {
        /* 临时件写入期间外部可能已修好或移走原件，重新确认后再移动。 */
        err = verify(i, path, buf);
        if (err == ESP_OK) {
            unlink(tmp);
            return ESP_OK;
        }
        if (err == ESP_ERR_INVALID_RESPONSE) {
            err = backup_original(SZAPP_PACKAGES, bundles[i].id, path, backup);
            backed_up = err == ESP_OK;
        }
    }
#endif
    if (err == ESP_OK) {
        if (rename(tmp, path) == 0) return verify(i, path, buf);
        err = ESP_FAIL;
#ifdef SZPI_PLATFORM_CHECK
        if (backed_up && rename(backup, path) != 0)
            ESP_LOGE(TAG, "restore failed; original retained at %s", backup);
#endif
    }
    if (unlink(tmp) != 0) ESP_LOGW(TAG, "temporary file retained: %s", tmp);
    return err;
}

static esp_err_t import_bundles(bool repair)
{
    if (atomic_flag_test_and_set(&s_importing)) return ESP_ERR_INVALID_STATE;
    unsigned char *buf = io_buffer();
    esp_err_t result = ESP_OK;
    if (!buf) result = ESP_ERR_NO_MEM;
    else if (mkdir(SZAPP_PACKAGES, 0755) && errno != EEXIST) result = ESP_FAIL;
    else {
        for (size_t i = 0; i < szapp_bundle_count(); ++i) {
            esp_err_t err;
#ifdef SZPI_PLATFORM_CHECK
            if (repair && !strcmp(bundles[i].id, "tournament")) {
                err = repair_tournament(i, buf);
            } else if (repair && !first_import_id(bundles[i].id)) {
                continue;
            } else
#endif
            {
                err = publish(i, buf, repair);
            }
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "bundle %s: %s", bundles[i].id, esp_err_to_name(err));
                result = err;
            }
        }
    }
    heap_caps_free(buf);
    atomic_flag_clear(&s_importing);
    return result;
}

esp_err_t szapp_seed_bundled(void)
{
    return import_bundles(false);
}

#ifdef SZPI_PLATFORM_CHECK
esp_err_t szapp_repair_first_import(void)
{
    return import_bundles(true);
}
#endif
