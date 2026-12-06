/* 同一诊断镜像切换大块复制实现。小对象仍走原路径。 */
#include <stdbool.h>
#include <stdatomic.h>
#include <string.h>

static atomic_bool s_sdk_copy;
void szpi_display_bench_copy(bool enabled)
{
    atomic_store(&s_sdk_copy, enabled);
}

void *__real_lv_memcpy(void *dst, const void *src, size_t len);
void *__wrap_lv_memcpy(void *dst, const void *src, size_t len)
{
    if (len >= 64 && atomic_load_explicit(&s_sdk_copy, memory_order_relaxed))
        return memcpy(dst, src, len);
    return __real_lv_memcpy(dst, src, len);
}
