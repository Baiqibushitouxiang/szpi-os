/* 录音写卡任务独占；格式固定为 16 kHz、16 位、双声道 PCM。 */
#pragma once

#include "svc_audio.h"

#define REC_BYTES_PER_SEC (16000u * 4u)
#define REC_SEGMENT_BYTES (300u * REC_BYTES_PER_SEC)

typedef struct {
    int fd;
    const char *path;       /* 普通录音为完整路径，会议录音为挂载点 */
    uint32_t session_id;
    bool test_tone;
    uint32_t bytes;
    uint32_t synced;
    uint32_t segments;
    uint64_t committed;
} record_file_t;

svc_record_error_t record_file_open(record_file_t *file);
svc_record_error_t record_file_append(record_file_t *file, const uint8_t *pcm, size_t len);
svc_record_error_t record_file_finish(record_file_t *file);
void record_file_abort(record_file_t *file);
bool record_part_id(const char *name, uint32_t *session_id);
svc_record_error_t record_file_recover(const char *root, const char *name);
