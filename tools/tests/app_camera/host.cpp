#ifdef NDEBUG
#undef NDEBUG
#endif
#include "host.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
constexpr int W=320, H=240, V=H-FW_STATUSBAR_H, crop=(H-V)/2;
static lv_display_t *display;
static lv_obj_t *root, *button;
static std::recursive_mutex ui;
static thread_local int locked;
static thread_local bool writer, deleted;
static std::mutex gate, heap;
static std::condition_variable cv;
static std::set<void *> allocations;
static std::vector<std::thread> threads;
static std::vector<uint16_t> sensor(W*H), saved(W*V);
static std::vector<std::string> toasts;
static std::atomic<int> preview_tasks, save_tasks, saves_entered, save_starts, releases;
static std::atomic<bool> allow_save, fail_write, fail_alloc, fail_open, synced;
static std::atomic<bool> allow_writer_start{true};
static std::string fail_task;
static int requests, response;
static bool waiting, opened, borrowed;
static int64_t saved_time;
static int opens, closes;

template<class Predicate> static void await(Predicate done)
{
    auto deadline=std::chrono::steady_clock::now()+3s;
    while (!done()) {
        assert(std::chrono::steady_clock::now()<deadline);
        std::this_thread::sleep_for(1ms);
    }
}

void lvgl_port_lock(unsigned) { ui.lock(); ++locked; }
void lvgl_port_unlock() { assert(locked); --locked; ui.unlock(); }
void lvgl_port_task_wake(unsigned,lv_display_t *d) { assert(locked && d==display); }
int64_t esp_timer_get_time() { static std::atomic<int64_t> ticks; return ++ticks; }
bool svc_time_is_synced() { return synced; }
int64_t svc_time_now() { return 123456789; }
static lv_image_dsc_t icon()
{
    static uint8_t pixel[2];
    lv_image_dsc_t d{};
    d.header.magic=LV_IMAGE_HEADER_MAGIC; d.header.cf=LV_COLOR_FORMAT_RGB565;
    d.header.w=d.header.h=1; d.header.stride=d.data_size=2; d.data=pixel;
    return d;
}
const lv_image_dsc_t icon_ui_camera=icon(), icon_ui_refresh=icon(), icon_home_camera=icon();
lv_obj_t *fw_ui_page(lv_obj_t **body)
{
    assert(locked); root=lv_obj_create(nullptr); *body=lv_obj_create(root); return root;
}
lv_obj_t *fw_ui_icon_btn(lv_obj_t *parent,const lv_image_dsc_t *ic,const char *,int32_t,lv_event_cb_t cb,void *arg)
{
    button=lv_button_create(parent);
    lv_image_set_src(lv_image_create(button),ic);
    lv_obj_add_event_cb(button,cb,LV_EVENT_SHORT_CLICKED,arg);
    return button;
}
lv_obj_t *fw_ui_toast(const char *msg,uint32_t) { assert(locked); toasts.emplace_back(msg); return nullptr; }
void *heap_caps_calloc(size_t n,size_t size,unsigned caps)
{
    assert(caps==(MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
    if (fail_alloc.exchange(false)) return nullptr;
    void *p=std::calloc(n,size);
    std::lock_guard<std::mutex> guard(heap); assert(p && allocations.insert(p).second); return p;
}
void *heap_caps_malloc(size_t n,unsigned caps) { return heap_caps_calloc(1,n,caps); }
void heap_caps_free(void *p)
{
    if (!p) return;
    std::lock_guard<std::mutex> guard(heap); assert(allocations.erase(p)==1); std::free(p);
}
static size_t live_allocs() { std::lock_guard<std::mutex> guard(heap); return allocations.size(); }

int xTaskCreate(void (*fn)(void *),const char *name,unsigned,void *arg,unsigned,TaskHandle_t *task)
{
    assert(locked);
    if (fail_task==name) { fail_task.clear(); return 0; }
    bool save=!std::strcmp(name,"app_cam_save");
    assert(save || !std::strcmp(name,"app_cam_prev"));
    if (save) { ++save_starts; ++save_tasks; assert(!task && arg); }
    else { ++preview_tasks; assert(task); *task=(void *)&preview_tasks; }
    threads.emplace_back([=] {
        writer=save;
        if (writer) await([]{return allow_writer_start.load();});
        fn(arg); assert(deleted && !locked);
        if (save) --save_tasks; else --preview_tasks;
    });
    return pdPASS;
}
void xTaskNotifyGive(TaskHandle_t h) { assert(h==(void *)&preview_tasks); }
void vTaskDelete(TaskHandle_t h) { assert(!h && !locked && !deleted); deleted=true; }

static uint16_t pixel(int x,int y,int seed)
{
    static const uint16_t primaries[]={0xf800,0x07e0,0x001f,0x0000,0xffff,0x07ff,0xf81f,0xffe0};
    if (y==crop && x<8) return primaries[x];
    return (uint16_t)(x*197+y*1301+seed*7907);
}
static uint16_t reversed(uint16_t p) { return (uint16_t)((p<<8)|(p>>8)); }
esp_err_t svc_camera_open_preview()
{
    assert(!writer && !locked && !opened);
    if (fail_open.exchange(false)) return ESP_FAIL;
    opened=true; ++opens; return ESP_OK;
}
esp_err_t svc_camera_open_exclusive(svc_camera_format_t fmt,svc_camera_size_t size)
{
    assert(fmt==SVC_CAMERA_FMT_RGB565 && size==SVC_CAMERA_SIZE_QVGA);
    return svc_camera_open_preview();
}
esp_err_t svc_camera_close() { assert(!writer && !locked && opened && !borrowed); opened=false; ++closes; return ESP_OK; }
esp_err_t svc_camera_capture(svc_camera_frame_t *out)
{
    assert(!writer && !locked && opened && !borrowed);
    std::unique_lock<std::mutex> lock(gate);
    waiting=true; ++requests; cv.notify_all();
    assert(cv.wait_for(lock,3s,[]{return response!=0;}));
    int seed=response; response=0; waiting=false;
    if (seed==-2) return ESP_FAIL;
    for (int y=0;y<H;++y) for (int x=0;x<W;++x) sensor[y*W+x]=reversed(pixel(x,y,seed));
    borrowed=true;
    *out={reinterpret_cast<const uint8_t *>(sensor.data()),sensor.size()*2,W,H,false};
    if (seed==-1) --out->len;
    return ESP_OK;
}
void svc_camera_release()
{
    assert(!writer && !locked && borrowed);
    std::fill(sensor.begin(),sensor.end(),0xdead);
    borrowed=false; ++releases;
}
esp_err_t svc_camera_save_photo(int64_t t,const uint16_t *buf,uint16_t w,uint16_t h)
{
    assert(writer && !locked && w==W && h==V);
    ++saves_entered;
    await([]{return allow_save.load();});
    std::copy_n(buf,W*V,saved.begin()); saved_time=t;
    return fail_write ? ESP_FAIL : ESP_OK;
}
static void supply(int seed,bool another)
{
    std::unique_lock<std::mutex> lock(gate);
    assert(cv.wait_for(lock,3s,[]{return waiting && !response;}));
    int n=requests;
    response=seed; cv.notify_all();
    if (another) assert(cv.wait_for(lock,3s,[&]{return requests>n;}));
}
static void create_page()
{
    lvgl_port_lock(0);
    assert(app_camera_desc.on_create());
    app_camera_desc.on_start(root);
    lvgl_port_unlock();
}
static void destroy_page()
{
    lvgl_port_lock(0); app_camera_desc.on_destroy(root); root=button=nullptr; lvgl_port_unlock();
}
static void click()
{
    lvgl_port_lock(0);
    assert(lv_obj_send_event(button,LV_EVENT_SHORT_CLICKED,nullptr)==LV_RESULT_OK);
    lvgl_port_unlock();
}
static void verify_view(int seed)
{
    lvgl_port_lock(0);
    auto *d=static_cast<const lv_image_dsc_t *>(lv_image_get_src(lv_obj_get_parent(button)));
    assert(d && d->header.cf==LV_COLOR_FORMAT_RGB565 && d->header.w==W && d->header.h==V &&
           d->header.stride==W*2 && d->data_size==W*V*2);
    auto *p=reinterpret_cast<const uint16_t *>(d->data);
    for (int y=0;y<V;++y) for (int x=0;x<W;++x) assert(p[y*W+x]==pixel(W-1-x,y+crop,seed));
    lvgl_port_unlock();
}
static void verify_saved(int seed,int64_t t)
{
    assert(saved_time==t);
    for (int y=0;y<V;++y) for (int x=0;x<W;++x) assert(saved[y*W+x]==reversed(pixel(x,y+crop,seed)));
}
static void stop_active()
{
    destroy_page(); supply(99,false); await([]{return preview_tasks==0;});
}
static void accepted_shot()
{
    allow_save=false;
    int prior=saves_entered;
    click(); await([&]{return saves_entered>prior;});
}
static void finish_save() { allow_save=true; await([]{return save_tasks==0;}); }
#ifdef SZPI_CAMERA_BENCH
extern "C" void app_camera_bench_legacy(bool on);
#endif
int main()
{
    lv_init(); display=lv_display_create(320,240);
#ifdef SZPI_CAMERA_BENCH
    app_camera_bench_legacy(true);
#endif
    lvgl_port_lock(0);
    fail_alloc=true; assert(!app_camera_desc.on_create() && !live_allocs());
    lvgl_port_unlock();
    fail_task="app_cam_prev"; create_page();
    assert(!preview_tasks && !save_tasks);
    fail_alloc=true; click(); await([]{return !preview_tasks;});
    fail_open=true; click(); await([]{return !preview_tasks;});
    click(); supply(1,true); verify_view(1);

    fail_alloc=true; click();
    fail_task="app_cam_save"; click();
    assert(!save_starts && live_allocs()==2);
    synced=true; accepted_shot();
    for (int seed=2;seed<27;++seed) { supply(seed,true); verify_view(seed); click(); }
    assert(save_starts==1 && live_allocs()==3);
    stop_active(); assert(live_allocs()==1 && save_tasks==1);
    create_page(); supply(31,true); verify_view(31); click();
    assert(save_starts==1);
    lvgl_port_lock(0); size_t prior=toasts.size(); lvgl_port_unlock();
    finish_save(); verify_saved(1,123456789);
    lvgl_port_lock(0); assert(toasts.size()==prior); lvgl_port_unlock();

    synced=false; fail_write=true; accepted_shot(); supply(32,true); finish_save();
    verify_saved(31,0);
    assert(toasts.back()=="拍照失败" && live_allocs()==2);
    fail_write=false; accepted_shot(); finish_save(); verify_saved(32,0);
    assert(toasts.back()=="已保存");

    allow_writer_start=false;
    click();
    assert(save_starts==4 && saves_entered==3 && live_allocs()==3);
    destroy_page(); create_page();
    supply(98,true);  /* 旧任务归还最后一帧，随后接手新页面。 */
    lvgl_port_lock(0);
    assert(lv_obj_has_state(button,LV_STATE_DISABLED));
    lvgl_port_unlock();
    supply(33,true); verify_view(33); click();
    assert(save_starts==4);
    lvgl_port_lock(0); prior=toasts.size(); lvgl_port_unlock();
    allow_writer_start=true;
    finish_save(); verify_saved(32,0);
    lvgl_port_lock(0); assert(toasts.size()==prior); lvgl_port_unlock();
    int released=releases;
    supply(-1,false); await([]{return !preview_tasks;});
    assert(releases==released+1 && !opened);
    click(); supply(-2,false); await([]{return !preview_tasks;});
    assert(releases==released+1);
    destroy_page();
    for (auto &t:threads) t.join();
    assert(opens==closes && !live_allocs() && !preview_tasks && !save_tasks && save_starts==4);
    lv_deinit();
}
