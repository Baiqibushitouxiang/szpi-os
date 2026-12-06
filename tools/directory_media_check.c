/* SPDX-FileCopyrightText: 2026 SZPI-OS
 * 诊断镜像从独立任务调用。开始时 Home 在前台，十个内置包已安装。
 * 运行期间保持 TF 卡挂载、独占界面和测试目录。嵌入项均为 BINARY，包括 Lua。
 */
#include "app_home.h"
#include "fw_asset.h"
#include "fw_script.h"
#include "svc_audio.h"
#include "svc_event_bus.h"
#include "svc_power.h"
#include "szapp.h"
#include "szapp_bundled.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define ID "media-shelf"
#define LAB "/sdcard/MediaLab"
#define ROOT LAB "/" ID
#define REG "/sdcard/apps/" ID
#define SAVE REG "/data/favorites.txt"
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define MEDIA_FILES(X) \
    X("main.lua", main_lua) \
    X("modules/library.lua", modules_library_lua) \
    X("modules/phone.lua", modules_phone_lua) \
    X("assets/harbor.bin", assets_harbor_bin) \
    X("assets/chime.wav", assets_chime_wav) \
    X("assets/sail1.bin", assets_sail1_bin) \
    X("assets/sail2.bin", assets_sail2_bin) \
    X("assets/sail3.bin", assets_sail3_bin) \
    X("assets/sail4.bin", assets_sail4_bin) \
    X("assets/sail5.bin", assets_sail5_bin) \
    X("assets/sail6.bin", assets_sail6_bin)
#define DECL(path, key) extern const unsigned char _binary_media_shelf_##key##_start[], \
                                                  _binary_media_shelf_##key##_end[];
MEDIA_FILES(DECL)
#define ITEM(path, key) {path, _binary_media_shelf_##key##_start, _binary_media_shelf_##key##_end},

typedef struct {
    const char *path;
    const unsigned char *start, *end;
} entry_t;
static const entry_t tree[] = {
    {"modules", NULL, NULL}, {"assets", NULL, NULL}, MEDIA_FILES(ITEM)
};
static const char *TAG = "check.directory";
enum { PATH_CAP = 128, CHUNK = 4096, POLLS = 250 };

static bool directory(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool same_bytes(const char *path, const unsigned char *src, size_t size, unsigned char *buf)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    bool ok = true;
    while (size) {
        size_t n = size > CHUNK ? CHUNK : size;
        ssize_t got = read(fd, buf, n);
        if (got <= 0 || memcmp(buf, src, (size_t)got)) {
            ok = false;
            break;
        }
        src += got;
        size -= (size_t)got;
    }
    if (ok) ok = read(fd, buf, 1) == 0;
    return close(fd) == 0 && ok;
}

/* 每层只接受清单中的精确名称，额外文件（包括空目录）也算不匹配。 */
static bool check_names(const char *path, const char *prefix)
{
    DIR *dir = opendir(path);
    if (!dir) return false;
    bool ok = true;
    while (ok) {
        errno = 0;
        struct dirent *de = readdir(dir);
        if (!de) {
            ok = errno == 0;
            break;
        }
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        ok = false;
        for (size_t i = 0; i < COUNT(tree); ++i) {
            const char *name = tree[i].path;
            if (*prefix) {
                size_t n = strlen(prefix);
                if (strncmp(name, prefix, n) || name[n] != '/') continue;
                name += n + 1;
            }
            if (!strcmp(name, de->d_name)) { ok = true; break; }
        }
        if (!ok) ESP_LOGE(TAG, "unexpected %s/%s", path, de->d_name);
    }
    return closedir(dir) == 0 && ok;
}

static bool verify_tree(const char *root, unsigned char *buf)
{
    if (!check_names(root, "")) return false;
    for (size_t i = 0; i < COUNT(tree); ++i) {
        const entry_t *e = &tree[i];
        char path[PATH_CAP];
        snprintf(path, sizeof(path), "%s/%s", root, e->path);
        struct stat st;
        if (stat(path, &st) || !(e->start ?
            S_ISREG(st.st_mode) && same_bytes(path, e->start, e->end - e->start, buf) :
            S_ISDIR(st.st_mode) && check_names(path, e->path))) {
            ESP_LOGE(TAG, "tree mismatch or read error: %s", path);
            return false;
        }
    }
    return true;
}

static bool write_file(int fd, const entry_t *e, unsigned char *buf)
{
    const unsigned char *p = e->start;
    bool ok = true;
    while (p != e->end) {
        size_t n = (size_t)(e->end - p);
        if (n > CHUNK) n = CHUNK;
        memcpy(buf, p, n);
        if (write(fd, buf, n) != (ssize_t)n) { ok = false; break; }
        p += n;
    }
    if (ok) ok = fsync(fd) == 0;
    return close(fd) == 0 && ok;
}

static bool publish(unsigned char *buf)
{
    if (mkdir(LAB, 0777) && (errno != EEXIST || !directory(LAB))) return false;
    struct stat st;
    if (stat(ROOT, &st) == 0) return S_ISDIR(st.st_mode) && verify_tree(ROOT, buf);
    if (errno != ENOENT) return false;

    char stage[64], path[PATH_CAP];
    unsigned serial = 0;
    do {
        snprintf(stage, sizeof(stage), LAB "/.media-stage-%u", ++serial);
        if (mkdir(stage, 0700) == 0) break;
        if (errno != EEXIST || serial == 1000) return false;
    } while (true);

    size_t created = 0;
    bool ok = true;
    while (created < COUNT(tree) && ok) {
        const entry_t *e = &tree[created];
        snprintf(path, sizeof(path), "%s/%s", stage, e->path);
        if (e->start) {
            int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
            if (fd < 0) { ok = false; break; }
            ok = write_file(fd, e, buf);
        } else if (mkdir(path, 0700)) {
            ok = false;
            break;
        }
        ++created;
    }
    /* 同卷 FatFs rename 拒绝已有目标。断电遗留的同级暂存目录不会被复用。 */
    if (ok && verify_tree(stage, buf) && rename(stage, ROOT) == 0) return true;
    while (created) {
        const entry_t *e = &tree[--created];
        snprintf(path, sizeof(path), "%s/%s", stage, e->path);
        if (e->start ? unlink(path) : rmdir(path)) ESP_LOGW(TAG, "retained %s", path);
    }
    if (rmdir(stage)) ESP_LOGW(TAG, "retained %s", stage);
    return false;
}

static bool register_tree(unsigned char *buf)
{
    szapp_info_t info;
    esp_err_t err = szapp_status(ID, &info);
    if (err == ESP_ERR_NOT_FOUND) {
        err = szapp_link_directory(ROOT);
        if (err == ESP_OK) err = szapp_status(ID, &info);
    }
    /* 复跑时同名、同标题的另一个引用绝不能作为本测试的入口。 */
    static const unsigned char link[] = "SZAPP-DIR-1\n" ROOT "\n";
    return err == ESP_OK && info.directory && info.linked && info.api == 1 && info.version == 1 &&
           !strcmp(info.id, ID) && !strcmp(info.name, "随身影音") &&
           !strcmp(info.perm, "file,audio,timer,net") &&
           (same_bytes(REG "/.szapp-link", link, sizeof(link)-1, buf) ||
            same_bytes(REG "/.szapp-link", link, sizeof(link)-2, buf));
}

static bool original_entries(void)
{
    if (szapp_bundle_count() != 10) return false;
    for (size_t i = 0; i < 10; ++i) {
        const char *id = szapp_bundle_id(i);
        szapp_info_t info;
        if (!id || szapp_status(id, &info) != ESP_OK || strcmp(id, info.id)) {
            ESP_LOGE(TAG, "missing original entry %s", id ? id : "?");
            return false;
        }
    }
    return true;
}

/* 在 LVGL 锁内使用；指针不带出当前屏。 */
static lv_obj_t *find_obj(lv_obj_t *obj, const lv_obj_class_t *cls, const char *label)
{
    if (!obj) return NULL;
    if (lv_obj_check_type(obj, cls) && (!label || !strcmp(lv_label_get_text(obj), label)))
        return obj;
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        lv_obj_t *found = find_obj(lv_obj_get_child(obj, i), cls, label);
        if (found) return found;
    }
    return NULL;
}

static bool click_label(lv_obj_t *parent, const char *text)
{
    lv_obj_t *label = find_obj(parent, &lv_label_class, text);
    if (!label || !lv_obj_is_visible(label)) return false;
    lv_obj_t *button = lv_obj_get_parent(label);
    return lv_obj_check_type(button, &lv_button_class) &&
           lv_obj_send_event(button, LV_EVENT_SHORT_CLICKED, NULL) == LV_RESULT_OK;
}

static bool idle_home(lv_obj_t *home)
{
    return home && lv_screen_active() == home && fw_app_mgr_is_foreground(FW_APP_HOME_NAME) &&
           !fw_script_is_running() && !fw_script_owns_screen() && !xTaskGetHandle("script_task");
}

static bool desktop_click(lv_obj_t *home)
{
    for (unsigned t = 0; t < POLLS; ++t) {
        size_t page, cell;
        bool clicked = false;
        lvgl_port_lock(0);
        if (idle_home(home) && app_home_package_position(ID, &page, &cell)) {
            lv_obj_t *tv = find_obj(home, &lv_tileview_class, NULL);
            if (tv && page < lv_obj_get_child_count(tv)) {
                lv_tileview_set_tile_by_index(tv, page, 0, LV_ANIM_OFF);
                lv_obj_update_layout(tv);
                lv_obj_t *tile = lv_tileview_get_tile_active(tv);
                /* Home 的 tile 首个子对象是网格，格号来自同一次扫描。 */
                if (tile == lv_obj_get_child(tv, page) && lv_obj_get_child_count(tile)) {
                    lv_obj_t *grid = lv_obj_get_child(tile, 0);
                    if (cell < lv_obj_get_child_count(grid))
                        clicked = click_label(lv_obj_get_child(grid, cell), "随身影音");
                }
            }
        }
        lvgl_port_unlock();
        if (clicked) return true;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return false;
}

static bool wait_home(lv_obj_t *home)
{
    for (unsigned t = 0; t < POLLS; ++t) {
        lvgl_port_lock(0);
        bool done = idle_home(home);
        lvgl_port_unlock();
        if (done) return true;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return false;
}

static bool image_matches(lv_obj_t *screen, const char *file)
{
    lv_obj_t *image = find_obj(screen, &lv_image_class, NULL);
    const void *src = image ? lv_image_get_src(image) : NULL;
    char absolute[PATH_CAP], expected[PATH_CAP];
    snprintf(absolute, sizeof(absolute), ROOT "/assets/%s", file);
    if (!src || lv_image_src_get_type(src) != LV_IMAGE_SRC_FILE ||
        fw_asset_fs_path(absolute, expected, sizeof(expected)) != ESP_OK || strcmp(src, expected) ||
        !lv_obj_is_visible(image)) return false;
    lv_image_header_t h;
    if (lv_image_decoder_get_info(src, &h) != LV_RESULT_OK || h.cf != LV_COLOR_FORMAT_RGB565 ||
        h.h != 48 || h.w != (!strcmp(file, "harbor.bin") ? 192 : 144) || h.stride != 2*h.w ||
        lv_image_get_src_width(image) != h.w || lv_image_get_src_height(image) != h.h) return false;
    /* 由控件实际使用的 A: 驱动抽读中间一行，包括像素；不能只命中 LVGL 头部缓存。 */
    for (size_t i = 0; i < COUNT(tree); ++i) {
        if (strcmp(tree[i].path, absolute + sizeof(ROOT))) continue;
        uint32_t offset = sizeof(h) + (h.h / 2) * h.stride;
        unsigned char row[192 * 2];
        if ((size_t)(tree[i].end - tree[i].start) < offset + h.stride) return false;
        lv_fs_file_t stream;
        if (lv_fs_open(&stream, src, LV_FS_MODE_RD) != LV_FS_RES_OK) return false;
        uint32_t got = 0;
        bool ok = lv_fs_seek(&stream, offset, LV_FS_SEEK_SET) == LV_FS_RES_OK &&
                  lv_fs_read(&stream, row, h.stride, &got) == LV_FS_RES_OK &&
                  got == h.stride && !memcmp(row, tree[i].start + offset, got);
        return lv_fs_close(&stream) == LV_FS_RES_OK && ok;
    }
    return false;
}

/* 文本、图源就绪后才向同一活动脚本屏上的按钮投递一次事件。 */
static bool app_step(const char *heading, const char *image, const char *click)
{
    for (unsigned t = 0; t < POLLS; ++t) {
        lvgl_port_lock(0);
        lv_obj_t *screen = lv_screen_active();
        lv_obj_t *label = fw_script_owns_screen() && fw_script_is_running() ?
                          find_obj(screen, &lv_label_class, heading) : NULL;
        if (label) lv_obj_update_layout(screen);
        bool ok = label && lv_obj_is_visible(label) && (!image || image_matches(screen, image)) &&
                  (!click || click_label(screen, click));
        lvgl_port_unlock();
        if (ok) return true;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    ESP_LOGE(TAG, "screen timeout: %s image=%s click=%s", heading, image ? image : "-",
             click ? click : "-");
    return false;
}

static bool read_favorites(char bits[4], bool *exists)
{
    struct stat st;
    if (stat(SAVE, &st) != 0) {
        if (errno != ENOENT) return false;
        *exists = false;
        strcpy(bits, "000");
        return true;
    }
    *exists = true;
    if (!S_ISREG(st.st_mode) || st.st_size != 8) return false;
    char raw[9];
    int fd = open(SAVE, O_RDONLY);
    if (fd < 0) return false;
    ssize_t n = read(fd, raw, sizeof(raw));
    if (close(fd) || n != 8 || memcmp(raw, "MS1 ", 4) || raw[7] != '\n') return false;
    memcpy(bits, raw + 4, 3);
    bits[3] = 0;
    return strspn(bits, "01") == 3;
}

static bool page_step(const char *name, char flag, const char *image, const char *click)
{
    char title[64];
    snprintf(title, sizeof(title), "%s / %s", name, flag == '1' ? "已收藏" : "未收藏");
    return app_step(title, image, click);
}

static bool play_chime(char flag)
{
    if (svc_audio_get_state() != SVC_AUDIO_STATE_IDLE || xTaskGetHandle("svc_audio") ||
        !page_step("灯塔小调", flag, "harbor.bin", "打开")) return false;

    TickType_t started = 0;
    TickType_t duration = 0;
    bool playing = false;
    bool idle = false;
    for (unsigned i = 0; i < POLLS; ++i) {
        if (svc_audio_get_state() == SVC_AUDIO_STATE_PLAYING && !playing) {
            playing = true;
            started = xTaskGetTickCount();
        }
        if (playing && svc_audio_get_state() == SVC_AUDIO_STATE_IDLE && !xTaskGetHandle("svc_audio")) {
            idle = true;
            duration = xTaskGetTickCount() - started;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (!idle) svc_audio_stop();
    bool ok = idle && duration >= pdMS_TO_TICKS(1000) && duration <= pdMS_TO_TICKS(4000);
    ESP_LOGI(TAG, "wav playing=%d idle=%d observed_ms=%u pass=%d", playing, idle,
             (unsigned)(duration * portTICK_PERIOD_MS), ok);
    return ok;
}

static bool exercise(lv_obj_t *home)
{
    char bits[4], actual[4];
    bool saved;
    if (!read_favorites(bits, &saved) || !desktop_click(home)) return false;
    bool ok = true;
    if (!saved) {
        ok = page_step("灯塔小调", '0', "harbor.bin", "收藏");
        bits[0] = '1';
    }
    ok = ok && play_chime(bits[0]) &&
         page_step("灯塔小调", bits[0], "harbor.bin", "下页") &&
         page_step("帆影短片", bits[1], "sail1.bin", "打开") &&
         page_step("帆影短片", bits[1], "sail6.bin", "下页") &&
         page_step("手机文本", bits[2], "harbor.bin", "退出") && wait_home(home) &&
         read_favorites(actual, &saved) && saved && !strcmp(bits, actual) &&
         desktop_click(home) && page_step("灯塔小调", bits[0], "harbor.bin", "退出") &&
         wait_home(home);
    if (!ok) {
        const char *why = fw_script_last_error();
        ESP_LOGE(TAG, "exercise failed: %s", why ? why : "");
        if (fw_script_is_running()) {
            fw_script_stop();
            wait_home(home);
        }
    }
    return ok;
}

static bool wait_package(bool present)
{
    for (unsigned i = 0; i < POLLS; ++i) {
        size_t page, cell;
        if (app_home_package_position(ID, &page, &cell) == present) return true;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return false;
}

static bool storage_events(lv_obj_t *home)
{
    if (!wait_package(true)) return false;
    lvgl_port_lock(0);
    lv_obj_t *tv = find_obj(home, &lv_tileview_class, NULL);
    uint32_t installed_pages = tv ? lv_obj_get_child_count(tv) : 0;
    lvgl_port_unlock();
    if (!installed_pages || svc_event_bus_publish(SVC_EVENT_SD_UNMOUNTED, NULL, 0) != ESP_OK)
        return false;

    bool removed = false;
    for (unsigned i = 0; i < POLLS; ++i) {
        lvgl_port_lock(0);
        removed = idle_home(home) && lv_obj_get_child_count(tv) < installed_pages;
        lvgl_port_unlock();
        if (removed) break;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    /* 恢复桌面和状态栏的卡状态，TF 卡全程保持真实挂载。 */
    bool restored = svc_event_bus_publish(SVC_EVENT_SD_MOUNTED, NULL, 0) == ESP_OK &&
                    wait_package(true);
    ESP_LOGI(TAG, "card_events synthetic=1 removed=%d restored=%d", removed, restored);
    return removed && restored;
}

void directory_media_check(void)
{
    svc_power_wake();
    lvgl_port_lock(0);
    lv_obj_t *home = lv_display_get_default() ? lv_screen_active() : NULL;
    bool ready = idle_home(home);
    lvgl_port_unlock();
    unsigned char *buf = heap_caps_aligned_alloc(64, CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    bool before = ready && original_entries();
    bool tree_ok = before && buf && publish(buf);
    bool linked = tree_ok && register_tree(buf);
    heap_caps_free(buf);
    /* Home 在恢复时异步重扫。由桌面实际按钮启动，两次启动都走这个入口。 */
    bool ui = linked && fw_app_mgr_launch("About") == ESP_OK && fw_app_mgr_back() == ESP_OK &&
              exercise(home);
    bool events = ui && storage_events(home);
    bool originals = original_entries();
    ESP_LOGI(TAG, "home=%d before=%d tree=%d link=%d ui_data_exit=%d originals=%d events=%d pass=%d",
             ready, before, tree_ok, linked, ui, originals, events, ui && originals && events);
}
