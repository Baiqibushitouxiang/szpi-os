/* 会议录音只在完整提交后发布 WAV；重启后可从 .part 的实际长度重建。 */
#include "record_file.h"
#include "esp_log.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define REC_PATH_SIZE 96
#define REC_SYNC_BYTES (64u * 1024u)
#define WAV_HEADER_SIZE 44

static const char *TAG = "svc.record_file";

static svc_record_error_t io_error(void)
{
    return errno == ENOSPC ? SVC_REC_NO_SPACE : SVC_REC_IO;
}

/* ESP32-S3 的 PCM 与 RIFF 均为小端。 */
static void wav_header(uint8_t *h, uint32_t bytes)
{
    const uint32_t riff = bytes + 36;
    const uint8_t format[WAV_HEADER_SIZE] = {
        'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ',
        16,0,0,0, 1,0, 2,0, 0x80,0x3e,0,0, 0,0xfa,0,0, 4,0, 16,0,
        'd','a','t','a', 0,0,0,0
    };
    memcpy(h, format, sizeof(format));
    memcpy(h + 4, &riff, 4);
    memcpy(h + 40, &bytes, 4);
}

static svc_record_error_t write_bytes(int fd, const uint8_t *data, size_t len)
{
    errno = 0;
    ssize_t n = write(fd, data, len);
    if (n == (ssize_t)len) return SVC_REC_OK;
    /* FatFs 用成功的短写表示空间不足。 */
    if (n >= 0 && errno == 0) return SVC_REC_NO_SPACE;
    return io_error();
}

static svc_record_error_t write_header(int fd, uint32_t bytes)
{
    uint8_t header[WAV_HEADER_SIZE];
    wav_header(header, bytes);
    if (lseek(fd, 0, SEEK_SET) != 0) return io_error();
    return write_bytes(fd, header, sizeof(header));
}

static void segment_path(const record_file_t *f, const char *extension, char *path)
{
    snprintf(path, REC_PATH_SIZE, "%s/REC_%c%08X_%06u.%s", f->path, f->test_tone ? 'T' : 'M',
             (unsigned)f->session_id, (unsigned)f->segments + 1, extension);
}

static svc_record_error_t require_absent(const char *path)
{
    struct stat st;
    if (stat(path, &st) == 0) return SVC_REC_IO;
    return errno == ENOENT ? SVC_REC_OK : io_error();
}

svc_record_error_t record_file_open(record_file_t *f)
{
    char path[REC_PATH_SIZE];
    const char *target = f->path;
    int flags = O_CREAT | O_WRONLY | O_TRUNC;
    if (f->session_id) {
        segment_path(f, "wav", path);
        svc_record_error_t err = require_absent(path);
        if (err) return err;
        segment_path(f, "part", path);
        target = path;
        flags = O_CREAT | O_WRONLY | O_EXCL;
    }
    f->fd = open(target, flags, 0666);
    if (f->fd < 0) return io_error();
    f->bytes = 0;
    f->synced = 0;
    return write_header(f->fd, 0);
}

void record_file_abort(record_file_t *f)
{
    if (f->fd >= 0) close(f->fd);
    f->fd = -1;
}

static svc_record_error_t seal(int fd, uint32_t bytes)
{
    svc_record_error_t err = write_header(fd, bytes);
    if (!err && fsync(fd) < 0) err = io_error();
    if (close(fd) < 0 && !err) err = io_error();
    return err;
}

svc_record_error_t record_file_finish(record_file_t *f)
{
    if (f->fd < 0) return f->segments ? SVC_REC_OK : SVC_REC_EMPTY;
    if (f->session_id && (f->bytes == 0 || f->bytes % 4 != 0)) {
        record_file_abort(f);
        return f->bytes ? SVC_REC_INVALID_FILE : SVC_REC_EMPTY;
    }
    svc_record_error_t err = seal(f->fd, f->bytes);
    f->fd = -1;
    if (err) return err;
    if (f->session_id) {
        char part[REC_PATH_SIZE], wav[REC_PATH_SIZE];
        segment_path(f, "part", part);
        segment_path(f, "wav", wav);
        err = require_absent(wav);
        if (err) return err;
        if (rename(part, wav) < 0) {
            const int saved_errno = errno;
            err = io_error();
            ESP_LOGE(TAG, "rename %s to %s failed (errno %d)", part, wav, saved_errno);
            return err;
        }
    }
    f->committed += f->bytes;
    f->segments++;
    return SVC_REC_OK;
}

svc_record_error_t record_file_append(record_file_t *f, const uint8_t *pcm, size_t len)
{
    while (len) {
        svc_record_error_t err;
        if (f->fd < 0 && (err = record_file_open(f)) != SVC_REC_OK) return err;
        size_t count = len;
        if (f->session_id && count > REC_SEGMENT_BYTES - f->bytes)
            count = REC_SEGMENT_BYTES - f->bytes;
        err = write_bytes(f->fd, pcm, count);
        if (err) return err;
        pcm += count;
        len -= count;
        f->bytes += count;
        if (f->session_id && f->bytes == REC_SEGMENT_BYTES) {
            err = record_file_finish(f);
            if (err) return err;
        } else if (f->bytes - f->synced >= REC_SYNC_BYTES) {
            if (fsync(f->fd) < 0) return io_error();
            f->synced = f->bytes;
        }
    }
    return SVC_REC_OK;
}

bool record_part_id(const char *name, uint32_t *session_id)
{
    /* 只处理本服务拥有的精确文件名，排除其他临时文件和路径。 */
    if (strlen(name) != 25 || strncmp(name, "REC_", 4) || (name[4] != 'M' && name[4] != 'T') || name[13] != '_' ||
        strcmp(name + 20, ".part")) return false;
    uint32_t id = 0;
    for (int i = 5; i < 13; i++) {
        char c = name[i];
        unsigned digit;
        if (c >= '0' && c <= '9') digit = c - '0';
        else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
        else return false;
        id = id * 16 + digit;
    }
    for (int i = 14; i < 20; i++)
        if (name[i] < '0' || name[i] > '9') return false;
    *session_id = id;
    return id != 0 && strncmp(name + 14, "000000", 6) != 0;
}

svc_record_error_t record_file_recover(const char *root, const char *name)
{
    uint32_t id;
    if (!record_part_id(name, &id)) return SVC_REC_INVALID_FILE;
    char part[REC_PATH_SIZE], wav[REC_PATH_SIZE];
    if (snprintf(part, sizeof(part), "%s/%s", root, name) >= (int)sizeof(part) ||
        snprintf(wav, sizeof(wav), "%s/%.20s_R.wav", root, name) >= (int)sizeof(wav))
        return SVC_REC_INVALID_FILE;
    svc_record_error_t err = require_absent(wav);
    if (err) return err;
    int fd = open(part, O_RDWR);
    if (fd < 0) return io_error();
    uint8_t header[WAV_HEADER_SIZE], expected[WAV_HEADER_SIZE];
    wav_header(expected, 0);
    off_t end = lseek(fd, 0, SEEK_END);
    if (end < 0) err = io_error();
    else if (end < WAV_HEADER_SIZE + 4) err = SVC_REC_EMPTY;
    else if (end > WAV_HEADER_SIZE + REC_SEGMENT_BYTES) err = SVC_REC_INVALID_FILE;
    else if (lseek(fd, 0, SEEK_SET) < 0 || read(fd, header, sizeof(header)) != sizeof(header))
        err = SVC_REC_IO;
    else if (memcmp(header, expected, 4) || memcmp(header + 8, expected + 8, 32))
        err = SVC_REC_INVALID_FILE;
    if (!err) {
        /* 只裁掉残缺采样，不移动 PCM。修复或改名中断时原 .part 仍可重试。 */
        uint32_t bytes = ((uint32_t)end - WAV_HEADER_SIZE) & ~3u;
        if (end != WAV_HEADER_SIZE + bytes && ftruncate(fd, WAV_HEADER_SIZE + bytes) < 0)
            err = io_error();
        if (!err) {
            err = seal(fd, bytes);
            fd = -1;
        }
    }
    if (fd >= 0) close(fd);
    if (!err && rename(part, wav) < 0) err = io_error();
    return err;
}
