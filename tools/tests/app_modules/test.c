/* 编译真实目录绑定，验证模块语义和 Lua 分配峰值；只访问测试工作目录。 */
#include <stdbool.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#include <direct.h>
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#ifndef S_ISREG
#define S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif
#define FW_SCRIPT_PATH_MAX 256

/* 包装仅覆盖真实绑定；测试夹具仍使用标准文件接口。 */
typedef enum {
    FAULT_NONE, FAULT_OPEN, FAULT_SHORT_READ, FAULT_READ_ERROR,
    FAULT_CLOSE, FAULT_GROW, FAULT_SHRINK, FAULT_OOM
} fault_t;
static fault_t fault;
static FILE *module_fp;
static size_t module_bytes, module_opens, module_closes;
static bool reject_allocations;
static unsigned allocation_delay, rejected_allocations;

static FILE *module_fopen(const char *path, const char *mode)
{
    if (fault == FAULT_OPEN) { errno = EIO; return NULL; }
    if (fault == FAULT_GROW || fault == FAULT_SHRINK) {
        FILE *changed = fopen(path, fault == FAULT_GROW ? "ab" : "wb");
        if (!changed) return NULL;
        if (fault == FAULT_GROW) fputc(' ', changed);
        else fputs("fault_runs=(fault_runs or 0)+1; return 17", changed);
        if (fclose(changed) != 0) return NULL;
    }
    FILE *fp = fopen(path, mode);
    if (fp) {
        module_fp = fp;
        ++module_opens;
        if (fault == FAULT_OOM) reject_allocations = true;
    }
    return fp;
}
static size_t module_fread(void *p, size_t size, size_t count, FILE *fp)
{
    if (fault == FAULT_SHORT_READ && count) --count;
    size_t n = fread(p, size, count, fp);
    module_bytes += size*n;
    return n;
}
static int module_ferror(FILE *fp)
{
    return fault == FAULT_READ_ERROR || ferror(fp);
}
static int module_fclose(FILE *fp)
{
    int rc = fclose(fp);
    ++module_closes;
    module_fp = NULL;
    return fault == FAULT_CLOSE ? EOF : rc;
}
#define fopen module_fopen
#define fread module_fread
#define ferror module_ferror
#define fclose module_fclose
#include "bindings.inc"
#undef fopen
#undef fread
#undef ferror
#undef fclose

typedef struct { size_t live, peak; } meter_t;
static void *tracked(void *ud, void *ptr, size_t old, size_t n)
{
    meter_t *m = ud;
    if (!ptr) old = 0;
    if (!n) { free(ptr); m->live -= old; return NULL; }
    if (reject_allocations && n > old) {
        if (allocation_delay) --allocation_delay;
        else { ++rejected_allocations; return NULL; }
    }
    void *p = realloc(ptr, n);
    if (p) { m->live = m->live - old + n; if (m->live > m->peak) m->peak = m->live; }
    return p;
}
static void require(bool ok, const char *why)
{
    if (!ok) { fprintf(stderr, "FAIL %s\n", why); exit(1); }
}
static void put(const char *name, const void *data, size_t n)
{
    char path[256]; snprintf(path, sizeof(path), "sdcard/apps/demo/modules/%s.lua", name);
    FILE *f = fopen(path, "wb"); require(f != NULL, "fixture open");
    require(fwrite(data, 1, n, f) == n, "fixture write"); require(fclose(f) == 0, "fixture close");
}
#define TEXT(name, text) put(name, text, sizeof(text)-1)
static void eval(lua_State *L, const char *s)
{
    int rc = luaL_dostring(L, s);
    if (rc) fprintf(stderr, "%s\n", lua_tostring(L,-1));
    require(rc == LUA_OK, s); lua_settop(L, 0);
}
static lua_State *session(meter_t *m)
{
    lua_State *L = lua_newstate(tracked, m, 42); require(L != NULL, "newstate");
    luaL_openlibs(L); register_package_app(L, "sdcard/apps/demo/main.lua"); return L;
}
static void prepare_module_call(lua_State *L, const char *name)
{
    lua_getglobal(L, "app"); lua_getfield(L, -1, "module");
    lua_remove(L, -2); lua_pushstring(L, name);
}
static void fault_tests(void)
{
    char source[4096];
    memset(source, ' ', sizeof(source));
    const char *body = "fault_runs=(fault_runs or 0)+1; return 17";
    memcpy(source, body, strlen(body));
    const fault_t faults[] = {FAULT_OPEN, FAULT_SHORT_READ, FAULT_READ_ERROR,
                              FAULT_CLOSE, FAULT_GROW, FAULT_SHRINK};
    for (size_t i=0; i<sizeof(faults)/sizeof(faults[0]); ++i) {
        put("iofault", source, sizeof(source));
        meter_t m={0}; lua_State *L=session(&m);
        prepare_module_call(L, "iofault");
        module_opens=module_closes=module_bytes=0; fault=faults[i];
        int rc=lua_pcall(L,1,1,0);
        fault=FAULT_NONE;
        require(rc != LUA_OK, "file fault must fail");
        require(module_fp==NULL && module_opens==module_closes, "file fault closes all streams");
        lua_settop(L,0); eval(L,"assert(fault_runs==nil)");
        put("iofault", source, sizeof(source));
        eval(L,"assert(app.module('iofault')==17); assert(fault_runs==1)");
        lua_close(L); require(m.live==0,"file fault cleanup");
    }

    /* 首块语法错误后无需继续读取，文件仍须恰好关闭一次。 */
    memset(source,' ',sizeof(source)); memcpy(source,"return )",8);
    put("earlybad",source,sizeof(source));
    meter_t m={0}; lua_State *L=session(&m);
    prepare_module_call(L,"earlybad");
    module_opens=module_closes=module_bytes=0;
    int rc=lua_pcall(L,1,1,0);
    require(rc!=LUA_OK && strstr(lua_tostring(L,-1),"unexpected symbol")!=NULL,
            "early syntax diagnostic");
    require(module_bytes<=1024 && module_opens==1 && module_closes==1 && !module_fp,
            "early syntax stops reading and closes once");
    lua_settop(L,0); TEXT("earlybad","return 19");
    eval(L,"assert(app.module('earlybad')==19)"); lua_close(L);
    require(m.live==0,"early syntax cleanup");

    /* 从打开文件起保持分配失败，直到最外层 pcall 返回后才恢复。 */
    const char *oom_names[] = {"oom", "long_module_name_beyond_forty_characters_for_oom_cleanup"};
    unsigned failures=0, after_read=0;
    for (size_t key=0;key<sizeof(oom_names)/sizeof(oom_names[0]);++key) {
      const char *oom_source="fault_runs=(fault_runs or 0)+1; local a={1,2,3,4,5,6,7,8}; return 17";
      put(oom_names[key],oom_source,strlen(oom_source));
      for (unsigned delay=0;delay<16;++delay) {
        m=(meter_t){0}; L=session(&m); prepare_module_call(L,oom_names[key]);
        module_opens=module_closes=module_bytes=0; rejected_allocations=0;
        allocation_delay=delay; fault=FAULT_OOM;
        rc=lua_pcall(L,1,1,0);
        reject_allocations=false; fault=FAULT_NONE;
        require(module_fp==NULL && module_opens==1 && module_closes==1,"OOM closes stream");
        require(rc==LUA_ERRMEM && rejected_allocations>0,"persistent parser OOM status");
        if (module_bytes) ++after_read;
        ++failures; lua_settop(L,0);
        eval(L,"assert(fault_runs==nil)");
        prepare_module_call(L,oom_names[key]); rc=lua_pcall(L,1,1,0);
        require(rc==LUA_OK && lua_tointeger(L,-1)==17,"OOM key cleanup and retry");
        lua_settop(L,0); eval(L,"assert(fault_runs==1)");
        lua_close(L); require(m.live==0,"OOM cleanup");
      }
    }
    require(after_read>0,"OOM coverage after reader consumption");
    printf("PASS file open/read/close faults, grow/shrink, early syntax, persistent OOM points=%u after_read=%u\n",failures,after_read);
}
int main(void)
{
    _mkdir("sdcard"); _mkdir("sdcard/apps"); _mkdir("sdcard/apps/demo");
    _mkdir("sdcard/apps/demo/modules"); _mkdir("sdcard/apps/demo/assets");
    TEXT("ok", "runs=(runs or 0)+1; return {value=42}");
    TEXT("no", "false_runs=(false_runs or 0)+1; return false");
    TEXT("empty", ""); TEXT("bom", "\xef\xbb\xbfreturn 7");
    TEXT("bad", "return )"); TEXT("cycle", "return app.module('cycle')");
    TEXT("nul", "return 1\0-- tail");
    TEXT("runerr", "error('runtime fault')");
    for (int i=1;i<=7;i++) {
        char name[24], text[80]; snprintf(name,sizeof(name),"depth%d",i);
        if (i==7) strcpy(text,"return 7"); else snprintf(text,sizeof(text),"return app.module('depth%d')",i+1);
        put(name,text,strlen(text));
    }
    size_t big_n = 120*1024; char *big = malloc(128*1024+1); require(big != NULL,"fixture allocation");
    memset(big, ' ', 128*1024+1); big[0]='-';big[1]='-';
    put("big",big,big_n); put("limit",big,128*1024); put("over",big,128*1024+1);
    big[big_n-1]=0;put("tailnul",big,big_n); free(big);
    meter_t m={0};lua_State *L=session(&m);
    eval(L,"assert(app.module('ok').value==42); assert(app.module('OK')==app.module('ok')); assert(runs==1)");
    eval(L,"assert(app.module('no')==false); assert(app.module('no')==false); assert(false_runs==1)");
    eval(L,"assert(app.module('empty')==true); assert(app.module('bom')==7)");
    eval(L,"for _,n in ipairs({'bad','nul','tailnul','over','cycle','runerr','../ok','x..y','CON',''}) do assert(not pcall(app.module,n),n) end");
    eval(L,"assert(not pcall(app.module,'depth1')); assert(app.module('depth2')==7)");
    TEXT("bad", "return 9"); TEXT("cycle","return 10"); TEXT("runerr","return 11");
    eval(L,"assert(app.module('bad')==9);assert(app.module('cycle')==10);assert(app.module('runerr')==11)");
    lua_gc(L,LUA_GCCOLLECT,0); size_t before=m.live;m.peak=m.live;
    eval(L,"assert(app.module('big')==true)");
    printf("module_bytes=%zu peak_extra=%zu retained_before_gc=%zu\n",big_n,m.peak-before,m.live-before);
    eval(L,"assert(app.module('limit')==true)");
    lua_close(L);require(m.live==0,"session cleanup");
    L=session(&m);eval(L,"assert(app.module('ok').value==42);assert(runs==1)");lua_close(L);
    require(m.live==0,"second session cleanup");
    fault_tests();
    puts("PASS module cache, false/nil, BOM, limits, errors/retry, paths, depth, session cleanup");
    return 0;
}
