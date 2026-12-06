/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Framework - App Manager 实现
 *
 * 返回栈模型：栈底为 Home。launch() 把目标 App 压栈并暂停原前台 App；
 * back() 弹栈并恢复上一个 App。栈只存索引，允许 App 在暂停并切屏后释放界面。
 *
 * 换主题时只重建前台 App，其余已创建的 App 标为 stale（控件配色是写死在控件上的，
 * 不重建就还是旧配色），等下次显示前再按新主题重建 —— 否则 App 越多切换越慢，
 * 天气这类 App 还会白拉一次网络请求。
 */

#include "fw_common.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#include <stdlib.h>
#include <string.h>

static const char *TAG = "fw.app_mgr";

#define FW_APP_STACK_MAX  8

typedef struct {
    const fw_app_desc_t *desc;
    void *ctx;
    lv_obj_t *root;
    bool created;
    bool active;
    bool stale;      /* 换主题后界面还是旧配色，下次显示之前先重建 */
} fw_app_slot_t;

static fw_app_slot_t s_slots[FW_APP_MAX];
static size_t s_count = 0;
typedef struct {
    int idx;
    char *args;
} stack_entry_t;
static stack_entry_t s_stack[FW_APP_STACK_MAX];
static int s_top = -1;
static const char *s_launch_args = "";
static lv_obj_t *s_rebuild_screen;

static int app_find(const char *name)
{
    for (size_t i = 0; i < s_count; i++) {
        if (s_slots[i].desc != NULL && strcmp(s_slots[i].desc->name, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static int stack_find(int app_idx)
{
    for (int i = 0; i <= s_top; i++) {
        if (s_stack[i].idx == app_idx) return i;
    }
    return -1;
}

static void stack_remove(int pos)
{
    free(s_stack[pos].args);
    for (int i = pos; i < s_top; i++) {
        s_stack[i] = s_stack[i + 1];
    }
    s_top--;
}

static void slot_pause(int app_idx)
{
    fw_app_slot_t *a = &s_slots[app_idx];
    if (!a->active) return;

    a->active = false;
    if (a->desc->on_pause) a->desc->on_pause(a->ctx);
}

static void slot_destroy(fw_app_slot_t *a)
{
    a->desc->on_destroy(a->ctx);
    a->created = false;
    a->ctx = NULL;
    a->root = NULL;
    a->stale = false;
}

static bool slot_release_hidden(int idx)
{
    if (idx < 0) return false;
    fw_app_slot_t *a = &s_slots[idx];
    if (a->created && !a->active && a->desc->release_on_pause && a->root != lv_screen_active()) {
        slot_destroy(a);
        return true;
    }
    return false;
}

static void slot_resume(fw_app_slot_t *a)
{
    a->active = true;
    if (a->desc->on_resume) a->desc->on_resume(a->ctx);
}

/* 同步直切：LVGL 在本次调用中发完 LOADED / UNLOADED，释放旧屏前无需等动画。 */
static void switch_screen(lv_obj_t *root)
{
    fw_window_switch_to(root, LV_SCREEN_LOAD_ANIM_NONE, 0);
}

static void slot_show(fw_app_slot_t *a, bool start, bool resume)
{
    a->active = true;
    if (start && a->desc->on_start) a->desc->on_start(a->ctx);
    if (resume && a->desc->on_resume && (!start || a->desc->on_resume != a->desc->on_start)) {
        a->desc->on_resume(a->ctx);
    }
    switch_screen(a->root);
    if (s_rebuild_screen && s_rebuild_screen != lv_screen_active()) {
        lv_obj_delete(s_rebuild_screen);
        s_rebuild_screen = NULL;
    }
}

/* 保证 App 的界面已按当前主题创建好：stale 的先按 on_destroy 删掉旧界面再重建。
 * 返回 true 表示这次做了创建 / 重建，调用方要按"首次进入"发 on_start */
static bool slot_ensure_created(fw_app_slot_t *a)
{
    if (a->created && !a->stale) return false;

    if (a->stale) slot_destroy(a);

    a->root = (lv_obj_t *)a->desc->on_create();
    a->created = (a->root != NULL);
    a->ctx = a->root;
    return true;
}

esp_err_t fw_app_mgr_init(void)
{
    while (s_top >= 0) stack_remove(s_top);
    s_launch_args = "";
    memset(s_slots, 0, sizeof(s_slots));
    memset(s_stack, 0, sizeof(s_stack));
    s_count = 0;
    s_top = -1;

    ESP_LOGI(TAG, "initialized");
    return ESP_OK;
}

esp_err_t fw_app_mgr_register(const fw_app_desc_t *desc)
{
    if (desc == NULL || desc->name == NULL || desc->on_create == NULL ||
        (desc->release_on_pause && desc->on_destroy == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (app_find(desc->name) >= 0) {
        ESP_LOGW(TAG, "duplicate app: %s", desc->name);
        return ESP_ERR_INVALID_ARG;
    }
    if (s_count >= FW_APP_MAX) {
        return ESP_ERR_NO_MEM;
    }

    s_slots[s_count].desc = desc;
    s_count++;

    ESP_LOGI(TAG, "registered app: %s", desc->name);
    return ESP_OK;
}

typedef enum { NAV_LAUNCH, NAV_BACK, NAV_HOME } nav_action_t;

/* 调用者持有 LVGL 锁。launch 的 pos 为目标已有的栈位置（可为 -1），
 * back / home 的 pos 为返回后的栈顶。new_args 的所有权在此移交。 */
static esp_err_t navigate(nav_action_t action, int idx, int pos, char *new_args)
{
    const uint32_t began = lv_tick_get();
    const int prev = s_top >= 0 ? s_stack[s_top].idx : -1;
    fw_app_slot_t *target = &s_slots[idx];
    const bool launch = action == NAV_LAUNCH;
    const bool in_stack = pos >= 0 && pos <= s_top && s_stack[pos].idx == idx;
    const char *route = launch ? "launch" : (action == NAV_HOME ? "home" : "back");
    const char *from = prev >= 0 ? s_slots[prev].desc->name : "-";

    if (prev >= 0) slot_pause(prev);
    const char *previous_args = s_launch_args;
    const char *args = launch ? new_args : (in_stack ? s_stack[pos].args : NULL);
    s_launch_args = args ? args : "";
    bool fresh = slot_ensure_created(target);
    if (!target->created) {
        s_launch_args = previous_args;
        free(new_args);
        if (prev >= 0) slot_resume(&s_slots[prev]);
        ESP_LOGW(TAG, "nav=%s from=%s to=%s result=create_failed", route, from, target->desc->name);
        return ESP_FAIL;
    }

    if (launch) {
        if (in_stack) stack_remove(pos);
        s_stack[++s_top] = (stack_entry_t){.idx = idx, .args = new_args};
    } else {
        while (s_top > pos) stack_remove(s_top);
        if (!in_stack) {
            if (s_top == pos) stack_remove(pos);
            s_stack[++s_top] = (stack_entry_t){.idx = idx};
        }
    }
    slot_show(target, fresh || (launch && !in_stack), !launch || !fresh);
    bool released = slot_release_hidden(prev);
    ESP_LOGI(TAG, "nav=%s from=%s to=%s fresh=%d released=%d depth=%d manager_ms=%lu",
             route, from, target->desc->name, fresh, released, s_top + 1,
             (unsigned long)lv_tick_elaps(began));
    return ESP_OK;
}

static esp_err_t app_launch(const char *name, const char *args)
{
    if (name == NULL) return ESP_ERR_INVALID_ARG;

    int idx = app_find(name);
    if (idx < 0) {
        ESP_LOGW(TAG, "app not found: %s", name);
        return ESP_ERR_NOT_FOUND;
    }

    lvgl_port_lock(0);

    if (s_top >= 0 && idx == app_find(FW_APP_HOME_NAME)) {
        lvgl_port_unlock();
        return fw_app_mgr_back_to_home();
    }
    if (s_top >= 0 && s_stack[s_top].idx == idx) {
        lvgl_port_unlock();
        return ESP_OK;
    }

    /* 栈满要在动任何状态之前检查：否则会把目标 App 创建出来却压不进栈 */
    int pos = stack_find(idx);
    if (pos < 0 && s_top + 1 >= FW_APP_STACK_MAX) {
        lvgl_port_unlock();
        ESP_LOGW(TAG, "app stack full (%d)", FW_APP_STACK_MAX);
        return ESP_ERR_INVALID_STATE;
    }

    char *new_args = NULL;
    if (args && *args) {
        size_t n = strlen(args);
        if (n >= FW_APP_ARGS_MAX) n = FW_APP_ARGS_MAX - 1;
        new_args = malloc(n + 1);
        if (!new_args) {
            lvgl_port_unlock();
            return ESP_ERR_NO_MEM;
        }
        memcpy(new_args, args, n);
        new_args[n] = '\0';
    }
    esp_err_t err = navigate(NAV_LAUNCH, idx, pos, new_args);
    lvgl_port_unlock();
    return err;
}

esp_err_t fw_app_mgr_launch(const char *name)
{
    return app_launch(name, NULL);
}

esp_err_t fw_app_mgr_launch_with_args(const char *name, const char *args)
{
    return app_launch(name, args);
}

esp_err_t fw_app_mgr_launch_uri(const char *uri)
{
    if (uri == NULL) return ESP_ERR_INVALID_ARG;

    /* 形如 "szpi://Music?song=1" 或 "Music?song=1" */
    const char *p = strstr(uri, "://");
    p = (p != NULL) ? (p + 3) : uri;

    const char *q = strchr(p, '?');
    size_t n = (q != NULL) ? (size_t)(q - p) : strlen(p);
    if (n == 0 || n >= FW_APP_ARGS_MAX) return ESP_ERR_INVALID_ARG;

    char name[FW_APP_ARGS_MAX];
    memcpy(name, p, n);
    name[n] = '\0';

    return fw_app_mgr_launch_with_args(name, (q != NULL) ? (q + 1) : NULL);
}

const char *fw_app_mgr_get_args(void)
{
    return s_launch_args;
}

esp_err_t fw_app_mgr_back(void)
{
    /* 脚本页在前台时，返回键 = 结束脚本：fw_script 停止时会把屏还给启动脚本的那个 App
     *（正常就是脚本管理页），和「音乐 / 秒表 / 计时器」的"退出即停"手感一致。
     * 不这么做的话，脚本界面会一直悬在后台、再也回不去，脚本还在跑。 */
    if (fw_script_owns_screen()) {
        fw_script_stop();
        return ESP_OK;
    }

    lvgl_port_lock(0);

    if (s_top <= 0) {
        lvgl_port_unlock();
        return ESP_OK;
    }

    /* 先让当前 App 自己处理（如返回上一级页面） */
    fw_app_slot_t *cur = &s_slots[s_stack[s_top].idx];
    if (cur->desc->on_back != NULL && cur->desc->on_back(cur->ctx)) {
        lvgl_port_unlock();
        return ESP_OK;
    }

    esp_err_t err = navigate(NAV_BACK, s_stack[s_top - 1].idx, s_top - 1, NULL);
    lvgl_port_unlock();
    return err;
}

esp_err_t fw_app_mgr_back_to_home(void)
{
    /* 脚本页在前台时先结束脚本（同 fw_app_mgr_back()）：这里不用把屏还给脚本页，
     * 脚本任务收尾时发现前台已经不是它，就只删掉自己的页 */
    const bool from_script = fw_script_owns_screen();
    if (from_script) {
        fw_script_stop();
    }

    int home = app_find(FW_APP_HOME_NAME);
    if (home < 0) return ESP_ERR_NOT_FOUND;

    lvgl_port_lock(0);

    /* 栈底已经是桌面、脚本页也没在前台：真的什么都不用做。
     * 脚本页在前台时不能只看栈就提前返回：脚本任务可能抢在我们前面把屏切回脚本管理页
     * （它看到脚本页还在前台就切回去了），而这里已经/即将把栈压到桌面 —— 结果就是
     * 栈说"在桌面"、屏上却是脚本管理页，之后按返回也会因为栈底弹不动而回不来。
     * 真回到桌面这一条路径必须保证"桌面真的被切到前台"。 */
    if (!from_script && s_top == 0 && s_stack[0].idx == home &&
        lv_screen_active() == s_slots[home].root) {
        lvgl_port_unlock();
        return ESP_OK;
    }

    esp_err_t err = navigate(NAV_HOME, home, 0, NULL);
    lvgl_port_unlock();
    return err;
}

/* 换主题：立刻重建前台 App；其余已创建的 App 只标"待重建"，等它下次显示前再重建
 * （见文件头：全量重建随 App 数量线性变慢，天气这类 App 还会白拉一次网络请求） */
esp_err_t fw_app_mgr_rebuild_all(void)
{
    lvgl_port_lock(0);

    /* 换主题会把屏切到临时空屏再切回来：脚本页正显示时按"离开即停"处理（同 back /
     * back_to_home 的判断）。不这么做的话，重建会把前台换成脚本管理页，而脚本还在后台
     * 跑、它的页面再也回不去 */
    if (fw_script_owns_screen()) {
        fw_script_stop();
    }

    if (s_top < 0) {
        lvgl_port_unlock();
        return ESP_OK;
    }

    fw_app_slot_t *fg = &s_slots[s_stack[s_top].idx];
    for (size_t i = 0; i < s_count; ++i) {
        fw_app_slot_t *a = &s_slots[i];
        a->stale = a->created && a->desc->on_destroy != NULL;
    }
    if (!fg->stale) {
        lvgl_port_unlock();
        return ESP_OK;
    }

    s_rebuild_screen = lv_obj_create(NULL);
    if (!s_rebuild_screen) {
        fg->stale = false;
        lvgl_port_unlock();
        return ESP_ERR_NO_MEM;
    }
    /* 原地换主题：旧界面先退订，保留前台标记让音乐等 App 继续当前会话。 */
    if (fg->desc->on_pause) fg->desc->on_pause(fg->ctx);
    lv_obj_set_scrollable(s_rebuild_screen, false);
    lv_obj_set_style_bg_color(s_rebuild_screen, fw_theme_color_bg_primary(), 0);
    /* 两屏在同一个锁区内直切。临时屏只用来卸载旧屏，不提交它的整屏重绘。 */
    lv_display_t *disp = lv_obj_get_display(s_rebuild_screen);
    lv_display_enable_invalidation(disp, false);
    switch_screen(s_rebuild_screen);
    lv_display_enable_invalidation(disp, true);

    /* 建不起来就沿返回栈回退，显示的屏与栈顶始终属于同一个 App。 */
    esp_err_t err = ESP_OK;
    while (s_top >= 0) {
        fw_app_slot_t *a = &s_slots[s_stack[s_top].idx];
        s_launch_args = s_stack[s_top].args ? s_stack[s_top].args : "";
        /* 前台重建已失败时，保住栈上仍能显示的旧主题页。
         * stale 标记留到下次进入再处理，内存紧张时不继续拆掉可回退的屏幕。 */
        bool fresh = false;
        if (err == ESP_OK || !a->created) fresh = slot_ensure_created(a);
        if (a->created) {
            slot_show(a, fresh, true);
            ESP_LOGI(TAG, "nav=rebuild to=%s depth=%d fallback=%d", a->desc->name, s_top + 1,
                     err != ESP_OK);
            break;
        }
        ESP_LOGE(TAG, "rebuild failed: %s", a->desc->name);
        a->active = false;
        s_launch_args = "";
        stack_remove(s_top);
        err = ESP_FAIL;
    }
    if (s_top < 0) lv_obj_invalidate(s_rebuild_screen);
    lvgl_port_unlock();
    return err;
}

size_t fw_app_mgr_list(const fw_app_desc_t **out, size_t max){
    if (out == NULL) return 0;

    size_t n = (s_count < max) ? s_count : max;
    for (size_t i = 0; i < n; i++) {
        out[i] = s_slots[i].desc;
    }
    return n;
}

size_t fw_app_mgr_count(void)
{
    return s_count;
}

bool fw_app_mgr_is_home_screen(void)
{
    const int i = app_find(FW_APP_HOME_NAME);
    return i >= 0 && s_slots[i].created && s_slots[i].root != NULL &&
           s_slots[i].root == lv_screen_active();
}

bool fw_app_mgr_is_foreground(const char *name)
{
    if (name == NULL) return false;

    const int i = app_find(name);
    if (i < 0 || !s_slots[i].created) return false;

    /* slot_pause() 是先清 active 再回调 on_pause（= 真的离开），
     * rebuild_all() 是原地重建、不动 active（= 还当前台） */
    return s_slots[i].active;
}
