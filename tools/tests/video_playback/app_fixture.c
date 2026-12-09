/* 使用真实 LVGL、真实 App、真实视频 Service；仅平台与通用页面设施为主机适配。 */
#define main service_test_main
#include "service_fixture.c"
#undef main
#include "lvgl.h"
#include "jpeg_decoder.h"
static HANDLE final_decoded, allow_publish;
static bool gate_last_decode;
static unsigned decode_calls, gate_phase, gate_hits;
static uint32_t observed_index;
esp_err_t host_esp_jpeg_decode(esp_jpeg_image_cfg_t *cfg, esp_jpeg_image_output_t *img)
{
    esp_err_t error=esp_jpeg_decode(cfg,img);
    if (gate_last_decode && ++decode_calls==24) {
        assert(error==ESP_OK); SetEvent(final_decoded);
        assert(WaitForSingleObject(allow_publish,10000)==WAIT_OBJECT_0);
    }
    return error;
}
static void publish_final_and_join(void)
{
    assert(WaitForSingleObject(final_decoded,0)==WAIT_OBJECT_0);
    SetEvent(allow_publish); join_all();
}
static esp_err_t app_take(svc_video_t *v,svc_video_frame_t *frame)
{
    esp_err_t error=svc_video_take_frame(v,frame);
    if (error==ESP_OK) observed_index=frame->index;
    if (gate_phase==1 && error==ESP_ERR_NOT_FOUND) {
        gate_phase=0; ++gate_hits; publish_final_and_join();
    }
    return error;
}
static esp_err_t app_status(svc_video_t *v,svc_video_status_t *status)
{
    esp_err_t error=svc_video_get_status(v,status);
    if (gate_phase==2) {
        assert(error==ESP_OK && status->running);
        gate_phase=0; ++gate_hits; publish_final_and_join();
    }
    return error;
}
#define svc_video_take_frame app_take
#define svc_video_get_status app_status
#include "../../../main/apps/app_video/app_video.c"
#undef svc_video_take_frame
#undef svc_video_get_status

static uint8_t draw_pixels[320*10*2];
static unsigned flush_count, distinct_frames, deferred_completions;
static uint8_t *pending_draw;
static size_t pending_bytes;
static unsigned pending_hash;
static const uint8_t icon_pixel[2] = {0xff,0xff};
const lv_image_dsc_t icon_ui_play = {.header={.magic=LV_IMAGE_HEADER_MAGIC,.cf=LV_COLOR_FORMAT_RGB565,.w=1,.h=1,.stride=2},.data_size=2,.data=icon_pixel};
const lv_image_dsc_t icon_ui_stop = {.header={.magic=LV_IMAGE_HEADER_MAGIC,.cf=LV_COLOR_FORMAT_RGB565,.w=1,.h=1,.stride=2},.data_size=2,.data=icon_pixel};
const lv_image_dsc_t icon_home_camera = {.header={.magic=LV_IMAGE_HEADER_MAGIC,.cf=LV_COLOR_FORMAT_RGB565,.w=1,.h=1,.stride=2},.data_size=2,.data=icon_pixel};
const char *fw_app_mgr_get_args(void) { return "path=/sdcard/demo.mjpeg&fps=25"; }
lv_color_t fw_theme_color_text_primary(void) { return lv_color_white(); }
const lv_font_t *fw_asset_font_cn(void) { return LV_FONT_DEFAULT; }
lv_obj_t *fw_ui_page(lv_obj_t **body)
{
    lv_obj_t *root=lv_obj_create(NULL); lv_obj_set_style_bg_color(root,lv_color_black(),0);
    *body=lv_obj_create(root); lv_obj_set_size(*body,320,240); lv_obj_set_pos(*body,0,0);
    lv_obj_set_style_pad_all(*body,0,0); lv_obj_set_flex_flow(*body,LV_FLEX_FLOW_COLUMN);
    return root;
}
lv_obj_t *fw_ui_icon_btn(lv_obj_t *parent, const lv_image_dsc_t *icon, const char *text,
                         int32_t width, lv_event_cb_t callback, void *user)
{
    (void)icon;
    lv_obj_t *btn=lv_button_create(parent); lv_obj_set_size(btn,width,28);
    lv_obj_add_event_cb(btn,callback,LV_EVENT_SHORT_CLICKED,user);
    lv_obj_t *label=lv_label_create(btn); lv_label_set_text(label,text); return btn;
}
static void flush(lv_display_t *display,const lv_area_t *area,uint8_t *pixels)
{
    (void)display;
    /* 异步驱动持有真实 draw_buf 指针，直至下一次 flush_wait 才完成。 */
    assert(!pending_draw && pixels>=draw_pixels && pixels<draw_pixels+sizeof(draw_pixels));
    pending_bytes=(size_t)lv_area_get_width(area)*(size_t)lv_area_get_height(area)*2;
    assert(pending_bytes && pending_bytes<=sizeof(draw_pixels));
    pending_draw=pixels; pending_hash=checksum(pixels,pending_bytes); ++flush_count;
}
static void flush_wait(lv_display_t *display)
{
    if (!pending_draw) return;
    assert(checksum(pending_draw,pending_bytes)==pending_hash);
    pending_draw=NULL; ++deferred_completions; lv_display_flush_ready(display);
}
static void pump(unsigned rounds)
{
    for (unsigned i=0;i<rounds;++i) { lv_tick_inc(20); (void)lv_timer_handler(); Sleep(1); }
}
static void retire_root(lv_obj_t *root,lv_obj_t *empty)
{
    lv_screen_load(empty); app_video_desc.on_destroy(root);
    assert(!s_active && !s_video && !s_img && !s_status && !s_timer);
    poll_frame(NULL); /* 取消及销毁之后的晚到轮询不访问 UI。 */
    pump(3);
}
static void check_last_pixels(const char *reference_path)
{
    FILE *reference=fopen(reference_path,"rb"); assert(reference);
    uint8_t *last=malloc(153600); assert(last);
    assert(fseek(reference,23L*153600L,SEEK_SET)==0 && fread(last,1,153600,reference)==153600);
    assert(observed_index==23 && s_displayed>=0 && s_images[s_displayed].data_size==153600);
    assert(!memcmp(last,s_images[s_displayed].data,153600));
    free(last); assert(fclose(reference)==0);
}
static bool run_eof_gate(unsigned phase,lv_obj_t *empty,const char *reference_path)
{
    reset(); gate_last_decode=true; decode_calls=gate_phase=gate_hits=0;
    ResetEvent(final_decoded); ResetEvent(allow_publish);
    lv_obj_t *root=app_video_desc.on_create(); lv_screen_load(root);
    app_video_desc.on_start(root); assert(s_timer && s_video);
    lv_timer_pause(s_timer);
    assert(WaitForSingleObject(final_decoded,10000)==WAIT_OBJECT_0);
    svc_video_status_t before; assert(svc_video_get_status(s_video,&before)==ESP_OK);
    assert(before.running && before.decoded==23);
    poll_frame(NULL); assert(observed_index==22 && s_displayed>=0);
    svc_video_frame_t none; assert(svc_video_take_frame(s_video,&none)==ESP_ERR_NOT_FOUND);
    assert(pending_draw); /* In-flight pixels belong to LVGL, not the video slot. */
    lv_timer_resume(s_timer);
    if (phase==0) publish_final_and_join(); else gate_phase=phase;
    poll_frame(NULL);
    if (phase==1 && lv_timer_get_paused(s_timer) && observed_index==22) {
        svc_video_status_t end; assert(svc_video_get_status(s_video,&end)==ESP_OK && !end.running && end.decoded==24);
        svc_video_frame_t missed; assert(svc_video_take_frame(s_video,&missed)==ESP_OK && missed.index==23);
        assert(svc_video_release_frame(s_video,missed.slot)==ESP_OK);
        retire_root(root,empty); join_all(); assert(live==0 && files==0 && active==0);
        gate_last_decode=false;
        printf("REPRODUCED old EOF race: empty take -> actual final READY and worker EOF -> timer paused; missed_index=23 live=0 files=0 active=0\n");
        return false;
    }
    assert(!lv_timer_get_paused(s_timer));
    if (phase==1) { assert(gate_hits==1 && observed_index==22); poll_frame(NULL); }
    check_last_pixels(reference_path); assert(!lv_timer_get_paused(s_timer));
    poll_frame(NULL); assert(lv_timer_get_paused(s_timer));
    retire_root(root,empty); join_all(); assert(live==0 && files==0 && active==0);
    gate_last_decode=false;
    pass(phase==0?"eof_final_published_before_status":phase==1?"eof_final_after_empty_take_before_return":"eof_final_between_status_and_take");
    return true;
}
static void run_cancel_gate(lv_obj_t *empty)
{
    reset(); gate_last_decode=true; decode_calls=gate_phase=0;
    ResetEvent(final_decoded); ResetEvent(allow_publish);
    lv_obj_t *root=app_video_desc.on_create(); lv_screen_load(root); app_video_desc.on_start(root);
    lv_timer_pause(s_timer); assert(WaitForSingleObject(final_decoded,10000)==WAIT_OBJECT_0);
    retire_root(root,empty); assert(!s_video && !s_active && active==1);
    SetEvent(allow_publish); join_all(); gate_last_decode=false;
    poll_frame(NULL); pump(2); pass("cancel_while_final_decoder_gate_has_worker_reference");
}
int main(int argc,char **argv)
{
    assert(argc==6); asset=argv[1];
    start_gate=CreateEvent(NULL,TRUE,TRUE,NULL); read_gate=CreateEvent(NULL,TRUE,TRUE,NULL);
    read_entered=CreateEvent(NULL,TRUE,FALSE,NULL); assert(start_gate && read_gate && read_entered);
    final_decoded=CreateEvent(NULL,TRUE,FALSE,NULL); allow_publish=CreateEvent(NULL,TRUE,FALSE,NULL);
    assert(final_decoded && allow_publish);
    lv_init();
    lv_display_t *display=lv_display_create(320,240); assert(display);
    lv_display_set_color_format(display,LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(display,draw_pixels,NULL,sizeof(draw_pixels),LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display,flush);
    lv_display_set_flush_wait_cb(display,flush_wait);
    lv_obj_t *empty=lv_obj_create(NULL); lv_screen_load(empty);
    bool eof_ok=run_eof_gate(1,empty,argv[3]);
    if (!eof_ok) {
        assert(!strcmp(argv[4],"old")); flush_wait(display);
        lv_display_delete(display); lv_deinit();
        CloseHandle(start_gate); CloseHandle(read_gate); CloseHandle(read_entered);
        CloseHandle(final_decoded); CloseHandle(allow_publish);
        return 23;
    }
    assert(strcmp(argv[4],"old"));
    assert(run_eof_gate(0,empty,argv[3]));
    assert(run_eof_gate(2,empty,argv[3])); run_cancel_gate(empty);
    reset();
    lv_obj_t *root=app_video_desc.on_create(); lv_screen_load(root);
    app_video_desc.on_start(root); unsigned created=thread_count; app_video_desc.on_resume(root);
    assert(thread_count==created && s_video && s_timer);
    const void *previous=NULL;
    svc_video_status_t status={0};
    for (unsigned i=0;i<10000;++i) {
        pump(1);
        if (s_displayed>=0 && s_images[s_displayed].data!=previous) { previous=s_images[s_displayed].data; ++distinct_frames; }
        assert(svc_video_get_status(s_video,&status)==ESP_OK);
        if (!status.running && strstr(lv_label_get_text(s_status),"24")) break;
    }
    assert(!status.running && status.decoded==24 && status.error==ESP_OK);
    assert(flush_count>0 && distinct_frames>1 && s_displayed>=0);
    FILE *reference=fopen(argv[3],"rb"); assert(reference);
    uint8_t *last=malloc(153600); assert(last);
    assert(fseek(reference,23L*153600L,SEEK_SET)==0 && fread(last,1,153600,reference)==153600);
    assert(s_images[s_displayed].data_size==153600 && !memcmp(last,s_images[s_displayed].data,153600));
    free(last); assert(fclose(reference)==0);
    assert(pending_draw); /* 最后一笔异步 flush 尚未完成，但其源已经是独立 draw_buf。 */
    assert(svc_video_close(&s_video)==ESP_ERR_INVALID_STATE);
    app_video_desc.on_pause(root); assert(!s_video && !s_timer && s_displayed<0);
    join_all(); assert(live==0); pump(10);
    retire_root(root,empty); pass("native_lvgl_play_eof_refresh_barrier_pause_release");

    for (unsigned i=0;i<8;++i) {
        reset(); root=app_video_desc.on_create(); lv_screen_load(root);
        app_video_desc.on_start(root); pump(6);
        retire_root(root,empty); join_all(); assert(live==0 && !s_video && !s_timer);
        pass("native_lvgl_theme_destroy_and_recreate");
    }
    reset(); fail_at=1; root=app_video_desc.on_create(); lv_screen_load(root);
    app_video_desc.on_start(root); assert(!s_video && !s_timer); retire_root(root,empty);
    pass("native_lvgl_open_oom_without_poll_timer");

    reset(); asset=argv[2]; root=app_video_desc.on_create(); lv_screen_load(root);
    app_video_desc.on_start(root);
    for (unsigned i=0;i<10000;++i) { pump(1); assert(svc_video_get_status(s_video,&status)==ESP_OK); if (!status.running) break; }
    pump(3); assert(status.error!=ESP_OK && pixel_allocs==0 && s_displayed<0);
    retire_root(root,empty); pass("native_lvgl_bad_sof_error_then_destroy");
    reset(); asset=argv[5]; root=app_video_desc.on_create(); lv_screen_load(root);
    app_video_desc.on_start(root); assert(s_timer && s_video);
    join_all(); assert(svc_video_get_status(s_video,&status)==ESP_OK);
    assert(!status.running && status.decoded==0 && status.error!=ESP_OK && pixel_allocs==0);
    poll_frame(NULL); assert(lv_timer_get_paused(s_timer) && s_displayed<0);
    assert(strstr(lv_label_get_text(s_status),"播放失败"));
    retire_root(root,empty); assert(live==0 && files==0 && active==0);
    pass("native_lvgl_empty_file_stops_timer_and_releases_resources");
    reset();
    flush_wait(display); assert(!pending_draw && deferred_completions==flush_count);
    lv_display_delete(display); lv_deinit();
    CloseHandle(start_gate); CloseHandle(read_gate); CloseHandle(read_entered);
    CloseHandle(final_decoded); CloseHandle(allow_publish);
    printf("PASS App total=%u flushes=%u source_exchanges=%u live=%zu\n",tests,flush_count,distinct_frames,live);
    return 0;
}
