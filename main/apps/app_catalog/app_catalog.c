/* SPDX-FileCopyrightText: 2026 SZPI-OS */
#include "app_catalog.h"
#include "szapp_bundled.h"
#include "szapp_paths.h"
#include "fw_common.h"
#include "fw_icons.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <dirent.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static const char *TAG = "app.catalog";
enum { PAGE_SIZE = 8 };
typedef enum { SCAN, SEED, INSTALL, RUN, REMOVE, LINK } action_t;
typedef enum { LIST, DETAIL, CONFIRM, LINK_CONFIRM } page_t;
typedef struct {
    char id[SZAPP_ID_MAX + 1];
    szapp_info_t source, installed;
    esp_err_t src_err, app_err;
} item_t;
typedef struct { item_t *items; size_t n, cap; unsigned skipped; } listing_t;
typedef struct {
    action_t action;
    unsigned gen;
    char id[SZAPP_ID_MAX + 1];
    char path[FW_APP_ARGS_MAX];
} job_t;

static lv_obj_t *s_root, *s_list;
static lv_timer_t *s_script_watch;
static listing_t s_listing;
static atomic_uint s_generation;
static bool s_active, s_busy;
static size_t s_page, s_selected;
static page_t s_view;
static char s_notice[180];
static char s_link_path[FW_APP_ARGS_MAX];

static const char *explain(esp_err_t err)
{
    switch (err) {
    case ESP_OK: return "完成";
    case ESP_ERR_INVALID_ARG: return "目录路径或应用 ID 无效";
    case ESP_ERR_INVALID_RESPONSE: return "清单、权限或脚本无效";
    case ESP_ERR_INVALID_VERSION: return "版本号无效";
    case ESP_ERR_NOT_SUPPORTED: return "不支持此 API 版本";
    case ESP_ERR_INVALID_SIZE: return "包为空或超过 64 KB";
    case ESP_ERR_INVALID_STATE: return "入口已存在、应用占用或路径冲突";
    case ESP_ERR_NOT_FOUND: return "未找到文件，请检查 TF 卡";
    case ESP_ERR_NO_MEM: return "内存不足";
    case ESP_ERR_TIMEOUT: return "另一项操作正在进行";
    default: return "读写失败，请检查 TF 卡和剩余空间";
    }
}

static esp_err_t append_id(listing_t *l, const char *id)
{
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 16;
        item_t *items = realloc(l->items, cap * sizeof(*items));
        if (!items) return ESP_ERR_NO_MEM;
        l->items = items;
        l->cap = cap;
    }
    item_t *item = &l->items[l->n++];
    *item = (item_t){0};
    strcpy(item->id, id);
    return ESP_OK;
}

static esp_err_t scan_names(listing_t *l, bool source, unsigned gen)
{
    DIR *dir = opendir(source ? SZAPP_PACKAGES : SZAPP_APPS);
    if (!dir) return errno == ENOENT ? ESP_OK : ESP_FAIL;
    esp_err_t err = ESP_OK;
    while (gen == atomic_load(&s_generation)) {
        errno = 0;
        struct dirent *e = readdir(dir);
        if (!e) {
            if (errno) err = ESP_FAIL;
            break;
        }
        const char *name = e->d_name;
        if (name[0] == '.') continue;
        size_t n = strlen(name);
        if (source) {
            if (n <= 6 || strcmp(name+n-6, ".szapp")) continue;
            n -= 6;
        } else if (e->d_type != DT_DIR) continue;
        char id[SZAPP_ID_MAX + 1];
        if (n >= sizeof(id)) { ++l->skipped; continue; }
        memcpy(id, name, n);
        id[n] = 0;
        if (!szapp_valid_id(id)) { ++l->skipped; continue; }
        err = append_id(l, id);
        if (err != ESP_OK) break;
    }
    closedir(dir);
    return err;
}

static int by_id(const void *a, const void *b)
{
    return strcmp(((const item_t *)a)->id, ((const item_t *)b)->id);
}

static esp_err_t scan(listing_t *l, unsigned gen)
{
    struct stat st;
    if (stat(SZAPP_ROOT, &st) || !S_ISDIR(st.st_mode)) return ESP_ERR_NOT_FOUND;
    esp_err_t err = scan_names(l, true, gen);
    if (err == ESP_OK && gen == atomic_load(&s_generation)) err = scan_names(l, false, gen);
    if (err != ESP_OK || gen != atomic_load(&s_generation)) return err;
    if (l->n > 1) qsort(l->items, l->n, sizeof(*l->items), by_id);
    size_t count = 0;
    for (size_t i = 0; i < l->n && gen == atomic_load(&s_generation);) {
        item_t *p = &l->items[i++];
        while (i < l->n && !strcmp(p->id, l->items[i].id)) ++i;
        p->src_err = szapp_source_info(p->id, &p->source);
        if (gen != atomic_load(&s_generation)) break;
        p->app_err = szapp_status(p->id, &p->installed);
        if (p->src_err == ESP_ERR_NOT_FOUND && p->app_err == ESP_ERR_NOT_FOUND) continue;
        if (&l->items[count] != p) l->items[count] = *p;
        ++count;
    }
    l->n = count;
    return ESP_OK;
}

static void render(void);
static void start_job(action_t action);

static void watch_script(lv_timer_t *timer)
{
    if (xTaskGetHandle("script_task")) return;
    s_script_watch = NULL;
    lv_timer_delete(timer);
    const char *err = fw_script_last_error();
    if (s_active && err && *err) {
        snprintf(s_notice, sizeof(s_notice), "脚本错误：%.128s", err);
        render();
    }
}

static void worker(void *arg)
{
    job_t j = *(job_t *)arg;
    free(arg);
    esp_err_t err = ESP_OK;
    listing_t fresh = {0};
    switch (j.action) {
    case SCAN: err = scan(&fresh, j.gen); break;
    case SEED: err = szapp_seed_bundled(); break;
    case INSTALL: err = szapp_install(j.id); break;
    case LINK: err = szapp_link_directory(j.path); break;
    case REMOVE: err = szapp_remove(j.id); break;
    case RUN:
        if (j.gen == atomic_load(&s_generation)) err = szapp_launch(j.id);
        break;
    }
    lvgl_port_lock(0);
    s_busy = false;
    if (s_active && j.gen == atomic_load(&s_generation)) {
        if (j.action == SCAN) {
            free(s_listing.items);
            s_listing = fresh;
            fresh.items = NULL;
            if (err != ESP_OK) snprintf(s_notice, sizeof(s_notice), "扫描失败：%s", explain(err));
            if (s_view != LINK_CONFIRM) s_view = LIST;
            if (s_page * PAGE_SIZE >= s_listing.n) s_page = 0;
        } else {
            static const char *const verbs[] = {"扫描","导入","安装","启动","移除入口","登记"};
            snprintf(s_notice, sizeof(s_notice), "%s%s%s", verbs[j.action],
                     err == ESP_OK ? "完成" : "失败：", err == ESP_OK ? "" : explain(err));
            if (err == ESP_OK && j.action == RUN && !s_script_watch)
                s_script_watch = lv_timer_create(watch_script, 250, NULL);
            if (err == ESP_OK && j.action == LINK) {
                s_link_path[0] = 0;
                s_view = LIST;
            }
        }
        render();
        if (j.action != SCAN && j.action != RUN && !(j.action == LINK && err != ESP_OK))
            start_job(SCAN);
    } else if (s_active) {
        start_job(SCAN);
    }
    lvgl_port_unlock();
    if (err != ESP_OK) ESP_LOGW(TAG, "action %d: %s", j.action, esp_err_to_name(err));
    free(fresh.items);
    vTaskDelete(NULL);
}

static void start_job(action_t action)
{
    if (s_busy || !s_active) return;
    job_t *j = calloc(1, sizeof(*j));
    if (j) {
        j->gen = atomic_load(&s_generation);
        j->action = action;
        if (action == LINK) {
            strlcpy(j->path, s_link_path, sizeof(j->path));
        } else if (action == INSTALL || action == REMOVE || action == RUN) {
            if (s_selected >= s_listing.n) { free(j); return; }
            strcpy(j->id, s_listing.items[s_selected].id);
        }
        s_busy = true;
        if (xTaskCreate(worker, "catalog_io", 8192, j, 2, NULL) == pdPASS) {
            render();
            return;
        }
        s_busy = false;
        free(j);
    }
    strcpy(s_notice, "无法启动任务：内存不足");
    render();
}

static void action_cb(lv_event_t *e)
{
    action_t action = (action_t)(uintptr_t)lv_event_get_user_data(e);
    if (action == SCAN) s_notice[0] = 0;
    start_job(action);
}

static void select_cb(lv_event_t *e)
{
    size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
    if (idx >= s_listing.n || s_busy) return;
    s_selected = idx;
    s_view = DETAIL;
    s_notice[0] = 0;
    render();
}

static void nav_cb(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    if (s_view == LINK_CONFIRM) {
        s_link_path[0] = 0;
        s_notice[0] = 0;
        s_view = LIST;
        start_job(SCAN);
        return;
    }
    if (s_view == CONFIRM) s_view = DETAIL;
    else if (s_view == DETAIL) s_view = LIST;
    else if (delta > 0 && (s_page+1)*PAGE_SIZE < s_listing.n) ++s_page;
    else if (delta < 0 && s_page) --s_page;
    render();
}

static void confirm_cb(lv_event_t *e)
{
    (void)e;
    s_view = CONFIRM;
    render();
}

static void hint(const char *text)
{
    lv_obj_t *label = fw_ui_list_hint(s_list, text);
    lv_obj_set_width(label, lv_pct(100));
    lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_WRAP);
}

static void action_row(const char *label, action_t action)
{
    fw_ui_list_add(s_list, label, action_cb, (void *)(uintptr_t)action);
}

static void render(void)
{
    if (!s_list || !s_active) return;
    lv_obj_clean(s_list);
    lv_obj_scroll_to_y(s_list, 0, LV_ANIM_OFF);
    if (*s_notice) hint(s_notice);
    if (s_busy) { hint("正在处理…"); return; }
    if (s_view == LINK_CONFIRM) {
        hint("登记此应用目录？");
        hint(s_link_path);
        hint("仅登记可信目录。main.lua 需声明 @layout directory，应用 ID 应与目录名一致。");
        action_row("确认登记", LINK);
        fw_ui_list_add(s_list, "取消", nav_cb, NULL);
        return;
    }
    if (s_view == LIST) {
        action_row("导入内置包", SEED);
        action_row("刷新", SCAN);
        if (!s_listing.n) hint("未发现应用。可导入内置包，或在文件管理中长按 TF 卡目录登记。");
        if (s_listing.skipped) hint("已跳过文件名不合规的项目");
        for (size_t i=s_page*PAGE_SIZE; i<s_listing.n && i<(s_page+1)*PAGE_SIZE; ++i) {
            item_t *p = &s_listing.items[i];
            const char *title = p->app_err == ESP_OK ? p->installed.name :
                                p->src_err == ESP_OK ? p->source.name : p->id;
            const char *state = p->app_err == ESP_OK ? "已安装" :
                                p->app_err != ESP_ERR_NOT_FOUND ? "入口异常" :
                                p->src_err == ESP_OK ? "可安装" : "包异常";
            fw_ui_list_add_value(s_list, title, state, select_cb, (void *)(uintptr_t)i);
        }
        if (s_page) fw_ui_list_add(s_list, "上一页", nav_cb, (void *)(intptr_t)-1);
        if ((s_page+1)*PAGE_SIZE < s_listing.n)
            fw_ui_list_add(s_list, "下一页", nav_cb, (void *)(intptr_t)1);
        return;
    }
    item_t *p = &s_listing.items[s_selected];
    if (s_view == CONFIRM) {
        char msg[180];
        snprintf(msg, sizeof(msg), "卸载「%s」？只删除 main.lua，保留应用数据。", p->installed.name);
        hint(msg);
        fw_ui_list_add(s_list, "取消", nav_cb, NULL);
        action_row("确认卸载", REMOVE);
        return;
    }
    char text[220];
    snprintf(text, sizeof(text), "ID：%s", p->id);
    hint(text);
    if (p->app_err == ESP_OK) {
        snprintf(text, sizeof(text), "已安装：%s v%lu\n权限：%s", p->installed.name,
                 (unsigned long)p->installed.version, p->installed.perm);
        hint(text);
        action_row("启动", RUN);
        fw_ui_list_add(s_list, "卸载…", confirm_cb, NULL);
    } else if (p->app_err != ESP_ERR_NOT_FOUND) {
        snprintf(text, sizeof(text), "现有入口：%s", explain(p->app_err));
        hint(text);
    }
    if (p->src_err == ESP_OK) {
        snprintf(text, sizeof(text), "来源：%s v%lu\n权限：%s", p->source.name,
                 (unsigned long)p->source.version, p->source.perm);
        hint(text);
        hint("仅安装可信脚本。权限声明不提供强沙箱隔离。");
        if (p->app_err == ESP_ERR_NOT_FOUND) action_row("安装", INSTALL);
        else if (p->app_err == ESP_OK && p->source.version != p->installed.version)
            hint("更换版本请先卸载，数据会保留。");
    } else if (p->src_err != ESP_ERR_NOT_FOUND) {
        snprintf(text, sizeof(text), "来源包：%s", explain(p->src_err));
        hint(text);
    }
    fw_ui_list_add(s_list, "返回列表", nav_cb, NULL);
}

static void *create(void)
{
    lv_obj_t *body;
    s_root = fw_ui_page(&body);
    s_list = fw_ui_list(body, NULL);
    lv_obj_set_width(s_list, lv_pct(100));
    lv_obj_set_flex_grow(s_list, 1);
    return s_root;
}

static void resume(void *ctx)
{
    (void)ctx;
    if (s_active) return;
    s_active = true;
    s_view = LIST;
    s_notice[0] = 0;
    const char *args = fw_app_mgr_get_args();
    if (args && !strncmp(args, "link=", 5) && args[5] == '/' &&
        strlcpy(s_link_path, args + 5, sizeof(s_link_path)) < sizeof(s_link_path)) {
        s_view = LINK_CONFIRM;
        render();
        return;
    }
    start_job(SCAN);
    if (s_busy) render();
}

static void pause_page(void *ctx)
{
    (void)ctx;
    s_active = false;
    atomic_fetch_add(&s_generation, 1);
    if (s_script_watch) lv_timer_delete(s_script_watch);
    s_script_watch = NULL;
}

static void destroy(void *ctx)
{
    pause_page(ctx);
    lv_obj_delete(s_root);
    s_root = s_list = NULL;
    free(s_listing.items);
    s_listing = (listing_t){0};
    s_page = 0;
}

static bool back(void *ctx)
{
    (void)ctx;
    if (s_view == LIST || s_busy) return false;
    if (s_view == LINK_CONFIRM) {
        nav_cb(NULL);
        return true;
    }
    s_view = s_view == CONFIRM ? DETAIL : LIST;
    render();
    return true;
}

const fw_app_desc_t app_catalog_desc = {
    .name = "Catalog", .title = "应用中心", .icon = &icon_home_scripts,
    .on_create = create, .on_start = resume, .on_resume = resume, .on_pause = pause_page,
    .on_destroy = destroy, .on_back = back, .release_on_pause = true
};
