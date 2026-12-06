/* 使用真实文件，模拟 FatFs 的禁止覆盖和静默写坏；设备源文件直接参与编译。 */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_heap_caps.h"
#ifdef _WIN32
#include <malloc.h>
#undef open
#define NATIVE_OPEN(p,f) _open((p),(f)|_O_BINARY,_S_IREAD|_S_IWRITE)
#define NATIVE_READ _read
#else
#define NATIVE_OPEN(p,f) open((p),(f),0600)
#define NATIVE_READ read
#endif

static const char *fault;
static int watched = -1, original = -1, entry_tmp = -1;
static size_t bytes;
static void *ram;
static int is(const char *s) { return strcmp(s, fault) == 0; }
void *heap_caps_aligned_alloc(size_t a, size_t n, unsigned caps)
{
    assert(!ram && a >= 64 && caps == (MALLOC_CAP_INTERNAL|MALLOC_CAP_DMA));
    if (is("oom")) return NULL;
#ifdef _WIN32
    ram = _aligned_malloc(n, a);
#else
    ram = aligned_alloc(a, n);
#endif
    assert(ram && (uintptr_t)ram % a == 0);
    return ram;
}
void heap_caps_free(void *p)
{
    assert(p == ram);
#ifdef _WIN32
    _aligned_free(p);
#else
    free(p);
#endif
    ram = NULL;
}
static int test_open(const char *path, int flags, ...)
{
    if (strstr(path, ".part") && (flags & O_CREAT)) assert(flags & O_EXCL);
    if (strstr(path,"pantry.first")) abort();
    if (strstr(path,"/apps/") && strncmp(path, "./apps/tournament/main.", sizeof("./apps/tournament/main.")-1)) abort();
    int fd = NATIVE_OPEN(path, flags);
    if (fd >= 0 && strstr(path, "pantry.seed-")) { watched = fd; bytes = 0; }
    if (fd >= 0 && strstr(path, "pantry.szapp")) original = fd;
    if (fd >= 0 && strstr(path, "/main.seed-") && (flags & O_CREAT)) entry_tmp = fd;
    return fd;
}
static ssize_t test_read(int fd, void *p, size_t n)
{
    assert(p == ram);
    if (fd == original && is("readfail")) { errno=EIO; return -1; }
    return NATIVE_READ(fd,p,n);
}
static ssize_t test_write(int fd, const void *p, size_t n)
{
    assert(p == ram);
    if (fd == watched && !bytes && is("short")) return write(fd,p,n-1);
    if (fd == entry_tmp && is("entrycorrupt")) ((unsigned char *)ram)[0] ^= 1;
    if (fd == watched && bytes == 4096 && is("corrupt")) ((unsigned char *)ram)[11] ^= 1;
    if (fd == watched) bytes += n;
    return write(fd,p,n);
}
static int test_sync(int fd)
{
    if (fd == watched && is("syncfail")) { errno=EIO; return -1; }
    return fsync(fd);
}
static int test_close(int fd)
{
    int fail = fd == watched && is("closefail");
    if (fd == watched) watched = -1;
    if (fd == original) original = -1;
    if (fd == entry_tmp) entry_tmp = -1;
    int rc = close(fd);
    if (fail) { errno=EIO; return -1; }
    return rc;
}
static int test_rename(const char *from, const char *to)
{
    if (strstr(from,"/main.lua") && is("entrybackupfail")) { errno=EIO; return -1; }
    if (strstr(from,"/main.seed-") && is("entrypublishfail")) { errno=EIO; return -1; }
    if (strstr(from,"/main.seed-") && is("entryrace")) {
        int fd = NATIVE_OPEN(to,O_WRONLY|O_CREAT|O_EXCL);
        assert(fd >= 0 && write(fd,"external",8)==8 && close(fd)==0);
    }
    if (strstr(from,"pantry.seed-") && is("publishfail")) { errno=EIO; return -1; }
    if (strstr(from,"pantry.seed-") && is("race")) {
        int fd = NATIVE_OPEN(to,O_WRONLY|O_CREAT|O_EXCL);
        assert(fd >= 0 && write(fd,"new owner",9)==9 && close(fd)==0);
    }
    struct stat st;
    if (!stat(to,&st)) { errno=EEXIST; return -1; }
    if (errno != ENOENT) return -1;
    return rename(from,to);
}
#undef open
#undef write
#undef close
#undef fsync
#define open test_open
#define read test_read
#define write test_write
#define close test_close
#define fsync test_sync
#define rename test_rename
#include "szapp_bundled.c"

int main(int argc, char **argv)
{
    assert(argc == 3);
    fault = argv[2];
    if (!strcmp(argv[1],"seed")) return szapp_seed_bundled() == ESP_OK ? 0 : 1;
#ifdef SZPI_PLATFORM_CHECK
    assert(!strcmp(argv[1],"repair"));
    return szapp_repair_first_import() == ESP_OK ? 0 : 1;
#else
    return 2;
#endif
}
