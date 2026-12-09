/* 真服务、真 JPEG 解码；Windows 线程代替 FreeRTOS 调度，文件按流读取。 */
#include "svc_video.h"
#include "svc_storage.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <windows.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

typedef union { double align[2]; struct { size_t size; unsigned magic; } h; } allocation_t;
static SRWLOCK heap_lock = SRWLOCK_INIT;
static size_t live, peak;
static unsigned calls, fail_at, pixel_allocs;
static HANDLE threads[128], start_gate, read_gate, read_entered;
static unsigned thread_count, tests;
static volatile LONG active, files;
static volatile LONG64 clock_us;
static bool fail_task, block_read, fail_read, short_read;
static const char *asset;
void host_log(const char *fmt, ...) { (void)fmt; }
void *host_malloc(size_t n, unsigned caps)
{
    (void)caps;
    AcquireSRWLockExclusive(&heap_lock);
    unsigned call = ++calls;
    if (call == fail_at) { ReleaseSRWLockExclusive(&heap_lock); return NULL; }
    allocation_t *a = malloc(sizeof(*a) + n + 16);
    assert(a);
    a->h.size = n; a->h.magic = 0x13572468;
    memset((unsigned char *)(a+1) + n, 0xa5, 16);
    live += n; if (live > peak) peak = live;
    if (n == 153600) ++pixel_allocs;
    ReleaseSRWLockExclusive(&heap_lock);
    return a + 1;
}
void *host_calloc(size_t n, size_t size, unsigned caps)
{
    void *p = host_malloc(n*size, caps); if (p) memset(p, 0, n*size); return p;
}
void host_free(void *p)
{
    if (!p) return;
    AcquireSRWLockExclusive(&heap_lock);
    allocation_t *a = (allocation_t *)p - 1;
    assert(a->h.magic == 0x13572468);
    for (unsigned i=0; i<16; ++i) assert(((unsigned char *)p)[a->h.size+i] == 0xa5);
    live -= a->h.size; memset(p, 0xdd, a->h.size); a->h.magic = 0;
    free(a); ReleaseSRWLockExclusive(&heap_lock);
}
int64_t esp_timer_get_time(void) { return InterlockedCompareExchange64(&clock_us, 0, 0); }
typedef struct { void (*fn)(void *); void *arg; } thread_arg_t;
static DWORD WINAPI trampoline(void *arg)
{
    thread_arg_t job = *(thread_arg_t *)arg; free(arg);
    assert(WaitForSingleObject(start_gate, 10000) == WAIT_OBJECT_0);
    job.fn(job.arg); assert(0); return 0;
}
BaseType_t xTaskCreate(void (*fn)(void *), const char *name, unsigned stack,
                       void *arg, unsigned priority, TaskHandle_t *out)
{
    (void)name; assert(stack == 4096 && priority == 2);
    if (fail_task) return 0;
    thread_arg_t *job = malloc(sizeof(*job)); assert(job);
    *job = (thread_arg_t){fn, arg}; InterlockedIncrement(&active);
    HANDLE thread = CreateThread(NULL, 0, trampoline, job, 0, NULL); assert(thread);
    assert(thread_count < 128); threads[thread_count++] = thread; *out = thread; return pdPASS;
}
void vTaskDelay(unsigned ticks) { InterlockedAdd64(&clock_us, (LONG64)ticks*1000); Sleep(1); }
void vTaskDelete(TaskHandle_t task) { assert(!task); InterlockedDecrement(&active); ExitThread(0); }
esp_err_t svc_storage_stream_read(const char *path, size_t *out, svc_storage_read_cb_t cb, void *user)
{
    (void)path;
    FILE *f = fopen(asset, "rb"); if (!f) return ESP_ERR_NOT_FOUND;
    InterlockedIncrement(&files);
    unsigned char *buf = host_malloc(8192, 0);
    if (!buf) { fclose(f); InterlockedDecrement(&files); return ESP_ERR_NO_MEM; }
    esp_err_t err = ESP_OK; size_t total = 0;
    if (block_read) {
        SetEvent(read_entered);
        assert(WaitForSingleObject(read_gate, 10000) == WAIT_OBJECT_0);
    }
    while (!feof(f)) {
        size_t n = fread(buf, 1, short_read ? 257 : 8192, f);
        if (!n) { if (ferror(f)) err = ESP_FAIL; break; }
        total += n; err = cb(buf, n, user);
        if (err != ESP_OK) break;
        if (fail_read) { err = ESP_FAIL; break; }
    }
    if (out) *out = total;
    host_free(buf); assert(fclose(f) == 0); InterlockedDecrement(&files); return err;
}
static void join_all(void)
{
    SetEvent(start_gate); SetEvent(read_gate);
    for (unsigned i=0; i<thread_count; ++i) {
        assert(WaitForSingleObject(threads[i], 10000) == WAIT_OBJECT_0); CloseHandle(threads[i]);
    }
    thread_count = 0; assert(active == 0 && files == 0);
}
static void reset(void)
{
    join_all(); assert(live == 0);
    calls = fail_at = pixel_allocs = 0; peak = 0; fail_task = block_read = fail_read = short_read = false;
    ResetEvent(read_entered); SetEvent(start_gate); SetEvent(read_gate);
}
static void pass(const char *name)
{
    join_all(); assert(live == 0); ++tests;
    printf("PASS %s live=%zu files=%ld active=%ld peak=%zu\n", name, live, files, active, peak);
}
static svc_video_status_t finish(svc_video_t *v)
{
    svc_video_status_t s = {0};
    for (unsigned i=0; i<10000; ++i) {
        assert(svc_video_get_status(v, &s) == ESP_OK);
        if (!s.running) return s;
        Sleep(1);
    }
    assert(0); return s;
}
static unsigned checksum(const void *data, size_t n)
{
    const unsigned char *p = data; unsigned sum = 2166136261u;
    for (size_t i=0; i<n; ++i) sum = (sum ^ p[i])*16777619u;
    return sum;
}
static svc_video_t *open_video(void)
{
    svc_video_t *v = NULL; assert(svc_video_open("/sdcard/demo.mjpeg",25,&v) == ESP_OK && v); return v;
}
int main(int argc, char **argv)
{
    assert(argc == 3); asset = argv[1];
    start_gate = CreateEvent(NULL,TRUE,TRUE,NULL); read_gate = CreateEvent(NULL,TRUE,TRUE,NULL);
    read_entered = CreateEvent(NULL,TRUE,FALSE,NULL); assert(start_gate && read_gate && read_entered);
    reset(); svc_video_t *v = open_video(); svc_video_status_t s = finish(v);
    assert(s.error == ESP_OK && s.decoded == 24 && s.dropped == 23);
    svc_video_frame_t frame; assert(svc_video_take_frame(v,&frame) == ESP_OK && frame.index == 23);
    assert(svc_video_close(&v) == ESP_ERR_INVALID_STATE && v);
    assert(svc_video_release_frame(v,frame.slot) == ESP_OK);
    assert(svc_video_release_frame(v,frame.slot) == ESP_ERR_INVALID_STATE);
    assert(svc_video_close(&v) == ESP_OK && !v && svc_video_close(&v) == ESP_OK);
    pass("natural_eof_final_frame_double_release_double_close");

    reset(); ResetEvent(start_gate); v = open_video();
    assert(svc_video_close(&v) == ESP_OK && !v && svc_video_close(&v) == ESP_OK);
    svc_video_t *next = NULL; assert(svc_video_open("/sdcard/demo.mjpeg",10,&next) == ESP_ERR_INVALID_STATE && !next);
    join_all(); v = open_video(); assert(svc_video_close(&v) == ESP_OK); pass("cancel_before_start_busy_then_reopen");

    reset(); block_read = true; ResetEvent(read_gate); v = open_video();
    assert(WaitForSingleObject(read_entered,10000) == WAIT_OBJECT_0 && files == 1);
    assert(svc_video_close(&v) == ESP_OK && !v && files == 1 && active == 1);
    assert(svc_video_open("/sdcard/demo.mjpeg",10,&next) == ESP_ERR_INVALID_STATE && !next);
    pass("nonblocking_close_during_io_worker_retains_last_reference");

    reset(); v = open_video(); bool held = false;
    for (unsigned i=0; i<10000; ++i) {
        if (svc_video_take_frame(v,&frame) == ESP_OK) { held = true; break; }
        Sleep(1);
    }
    assert(held); unsigned before = checksum(frame.pixels,frame.bytes);
    s = finish(v); assert(s.decoded == 24 && s.error == ESP_OK);
    assert(checksum(frame.pixels,frame.bytes) == before);
    svc_video_frame_t second; assert(svc_video_take_frame(v,&second) == ESP_OK && second.slot != frame.slot);
    assert(svc_video_close(&v) == ESP_ERR_INVALID_STATE);
    assert(svc_video_release_frame(v,frame.slot) == ESP_OK && svc_video_release_frame(v,second.slot) == ESP_OK);
    assert(svc_video_close(&v) == ESP_OK); pass("display_buffer_never_overwritten_two_held_close_guard");

    for (unsigned fail=1; fail<=6; ++fail) {
        reset(); fail_at = fail; esp_err_t err = svc_video_open("/sdcard/demo.mjpeg",25,&v);
        if (err == ESP_OK) { s = finish(v); assert(s.error == ESP_ERR_NO_MEM); assert(svc_video_close(&v) == ESP_OK); }
        else assert(fail == 1 && err == ESP_ERR_NO_MEM && !v);
        pass("each_allocation_failure");
    }
    reset(); fail_task = true; assert(svc_video_open("/sdcard/demo.mjpeg",10,&v) == ESP_ERR_NO_MEM && !v);
    pass("task_create_failure");
    reset(); fail_read = true; v = open_video(); s=finish(v); assert(s.error != ESP_OK);
    assert(svc_video_close(&v) == ESP_OK); pass("read_failure_cleanup");
    reset(); short_read = true; v = open_video(); s=finish(v); assert(s.error == ESP_OK && s.decoded == 24);
    assert(svc_video_close(&v) == ESP_OK); pass("positive_short_reads");
    reset(); asset = argv[2]; v = open_video(); s=finish(v);
    assert(s.error != ESP_OK && pixel_allocs == 0 && s.decoded == 0);
    assert(svc_video_close(&v) == ESP_OK); pass("sof_dimensions_rejected_before_decoder_memory");
    asset=argv[1];
    for (unsigned i=0; i<20; ++i) {
        reset(); v=open_video(); if (i&1) { s=finish(v); assert(s.error == ESP_OK && s.decoded == 24); }
        assert(svc_video_close(&v) == ESP_OK && svc_video_close(&v) == ESP_OK); pass("repeated_start_cancel_or_eof");
    }
    reset(); assert(svc_video_open("/outside/a",10,&v) == ESP_ERR_INVALID_ARG && !v);
    assert(svc_video_open("/sdcard/a",4,&v) == ESP_ERR_INVALID_ARG && !v); pass("invalid_arguments");
    CloseHandle(start_gate); CloseHandle(read_gate); CloseHandle(read_entered);
    printf("PASS total=%u; real svc_video.c + video_mjpeg.c + adapted esp_jpeg + source TJPGD\n",tests);
    return 0;
}
