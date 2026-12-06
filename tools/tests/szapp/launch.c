#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "szapp.h"
#include "fw_script.h"
#include "lauxlib.h"
#include "lualib.h"
#include "szapp_paths.h"
#define SCRIPT_APP_SD_ROOT SZAPP_ROOT

unsigned catalog_opens, preflight_states;
void *owned;
static unsigned states, compiles, releases, closes, file_loads, perm_opens, started, stopped, failed, ran;
static char s_current[64], s_last_error[128], s_notified_error[128], s_pending_path[224], s_exit_marker;
static bool s_starting, s_running, queued;
static lua_State *s_L;
static int s_runtime_lock=1, s_queue=1, s_task;
static void (*worker)(void *);
static void *arg;
static const char *mode;
static bool is(const char *v) { return !strcmp(mode,v); }
void release_buffer(void *p)
{
    if (p) { assert(p==owned); ++releases; owned=NULL; free(p); }
}
static lua_State *new_state(void) { ++states; return is("no_state") ? NULL : luaL_newstate(); }
static int load_buffer(lua_State *L, const char *p, size_t n, const char *name, const char *kind)
{
    assert(owned && (p==owned || p==(char *)owned+3));
    assert(*name == '@' && !strcmp(name + 1, s_pending_path) && !strcmp(kind,"t")); ++compiles;
    if (is("compile_stop")) fw_script_stop();
    return luaL_loadbufferx(L,p,n,name,kind);
}
static FILE *perm_open(const char *p,const char *m) { ++perm_opens; return fopen(p,m); }
static int file_load(lua_State *L,const char *path) { ++file_loads; return luaL_loadfile(L,path); }
static int marker(lua_State *L) { (void)L; assert(!owned); ++ran; return 0; }
static int exit_script(lua_State *L)
{
    assert(!owned);
    fw_script_stop();
    lua_pushlightuserdata(L, &s_exit_marker);
    return lua_error(L);
}
static int module(lua_State *L) { lua_newtable(L); return 1; }
static void open_safe_libs(lua_State *L)
{
    if (is("lib_error")) luaL_error(L,"library initialization failed");
    luaL_requiref(L,"_G",luaopen_base,1); lua_pop(L,1);
    lua_pushcfunction(L,marker); lua_setglobal(L,"observed");
    lua_pushcfunction(L,exit_script); lua_setglobal(L,"test_exit");
}
enum { SCRIPT_MODULE_BASE=1, SCRIPT_META_LINES=20, FW_SCRIPT_PATH_MAX=224,
       SCRIPT_INSN_BUDGET=20000000, CMD_STOP=1, pdTRUE=1, pdPASS=1,
       SVC_EVENT_SCRIPT_FAILED, SVC_EVENT_SCRIPT_STARTED, SVC_EVENT_SCRIPT_STOPPED };
static const struct {const char *name; lua_CFunction open; int flags;} SCRIPT_MODULES[] = {
    {"sys",module,1},{"ui",module,1},{"file",module,0},{"net",module,0}
};
#define SCRIPT_MODULE_COUNT 4
typedef struct {bool declared; bool allow[SCRIPT_MODULE_COUNT];} script_perm_t;
static size_t s_package_size;
static script_perm_t s_package_perm;
typedef int script_cmd_t;
static void script_hook(lua_State *L,lua_Debug *ar) { (void)ar; luaL_error(L,"budget"); }
static void teardown_script(void) { assert(s_L && !owned); lua_close(s_L); ++closes; s_L=NULL; }
static void script_error(const char *s,bool notify) { (void)notify; assert(s); ++failed; }
static void svc_event_bus_publish(int id, void *p,size_t n)
{
    (void)p; (void)n;
    if (id==SVC_EVENT_SCRIPT_STARTED) {++started; queued=true;}
    if (id==SVC_EVENT_SCRIPT_STOPPED) ++stopped;
}
static int spawn(void (*fn)(void *),void *p,int *task)
{
    if (is("no_task")) return 0;
    assert(!worker); worker=fn; arg=p; *task=1; return pdPASS;
}
void *xTaskGetHandle(const char *name) { (void)name; return s_task ? &s_task : NULL; }
#define ESP_LOGW(...)
#define ESP_LOGI(...)
#define ESP_LOGD(...)
#define toast(...)
#define timers_reset()
#define script_log_page_open()
#define script_log_reset()
#define flush_callback_queues()
#define drain_widget_events()
#define drain_bus_events()
#define drain_msg_events()
#define drain_gatt_notifications()
#define run_due_timers()
#define s_web_waiting 0
#define script_web_serve()
#define xSemaphoreTake(...)
#define xSemaphoreGive(...)
#define vTaskDeleteWithCaps(...)
#define xQueueReset(q) (queued=false)
#define xQueueOverwrite(q,c) (queued=true)
#define uxQueueMessagesWaiting(q) (queued)
#define xQueueReceive(q,c,t) (assert(queued),queued=false,*(c)=CMD_STOP,pdTRUE)
#define xTaskCreatePinnedToCoreWithCaps(f,n,s,a,p,h,...) spawn(f,a,h)
#define ensure_runtime() (is("no_queue") ? ESP_ERR_NO_MEM : ESP_OK)
#define free release_buffer
#define luaL_newstate new_state
#define luaL_loadbufferx load_buffer
#undef luaL_loadfile
#define luaL_loadfile file_load
#define fopen perm_open
#include "runtime.inc"
#undef fopen

int main(int argc,char **argv)
{
    assert(argc==3);
    mode=argv[1];
    if (is("plain") || is("plain_legacy")) {
        assert(fw_script_run("./apps/demo/main.lua")==ESP_OK);
        worker(arg);
        assert(!catalog_opens && perm_opens==1 && file_loads==1 && !compiles && !releases);
        assert(ran==1 && started==1 && stopped==1 && closes==1);
        return 0;
    }
    if (is("busy")) s_task=1;
    esp_err_t err=szapp_launch(argv[2]);
    unsigned expected_opens = is("external") ? 2 : 1;
    assert(catalog_opens==expected_opens && !preflight_states && !perm_opens && !file_loads);
    if (is("no_task") || is("no_queue") || is("busy") || is("invalid")) {
        assert(err!=ESP_OK && !worker && !owned && releases==1 && !states);
        return 0;
    }
    assert(err==ESP_OK && arg==owned && arg && s_starting);
    if (is("pending_stop")) fw_script_stop();
    if (is("replace") || is("external")) {
        if (is("external")) assert(!strcmp(s_pending_path,"./My Apps/deep/demo/main.lua"));
        FILE *f=fopen(s_pending_path,"wb"); assert(f);
        fputs("-- @perm net\nerror('wrong source')\n",f); assert(!fclose(f));
    }
    worker(arg);
    assert(!owned && releases==1 && !s_starting && !s_running && !s_task && !s_L);
    assert(!perm_opens && !file_loads && catalog_opens==expected_opens && !preflight_states);
    if (is("pending_stop")) assert(!states && !compiles && stopped==1 && !failed);
    else if (is("no_state")) assert(states==1 && !compiles && !closes && failed==1);
    else if (is("lib_error")) assert(states==1 && !compiles && closes==1 && failed==1);
    else {
        assert(states==1 && compiles==1 && closes==1);
        if (is("compile_stop") || is("self_exit")) assert(stopped==1 && !ran && !started && !failed);
        else if (is("syntax") || is("runtime")) assert(failed==1 && !started);
        else assert(started==1 && stopped==1 && ran==1 && !failed);
    }
    return 0;
}
