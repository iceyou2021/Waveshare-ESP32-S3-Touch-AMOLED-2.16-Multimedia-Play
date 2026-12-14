#include "assistant_scene.h"
#include "media_image.h"
#include "ui_fonts.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <time.h>
#include <string.h>

// Original upstream PNGs are embedded unchanged. Decode only the room and two
// character poses; changing expressions never keeps all eight RGBA frames live.
#define ASSET(name) \
    extern const uint8_t name##_start[] asm("_binary_" #name "_png_start"); \
    extern const uint8_t name##_end[] asm("_binary_" #name "_png_end")
ASSET(neutral); ASSET(speaking); ASSET(happy); ASSET(sad);
ASSET(thinking); ASSET(surprised); ASSET(angry); ASSET(blink);
ASSET(room_morning); ASSET(room_day); ASSET(room_evening); ASSET(room_night);
typedef struct { const uint8_t *start, *end; } encoded_image_t;
#define IMAGE(name) {name##_start,name##_end}
static const encoded_image_t poses[]={IMAGE(neutral),IMAGE(speaking),IMAGE(happy),IMAGE(sad),
    IMAGE(thinking),IMAGE(surprised),IMAGE(angry),IMAGE(blink)};
static const encoded_image_t rooms[]={IMAGE(room_morning),IMAGE(room_day),IMAGE(room_evening),IMAGE(room_night)};
static const char *room_names[]={"清晨陪伴","午后陪伴","傍晚陪伴","夜间陪伴"};
static lv_obj_t *root,*background,*person,*room_label;
static media_image_t room,frames[2];
static int room_id=-1,frame_ids[2]={-1,-1},current=-1;
static uint64_t next_update,preview_until;
static unsigned preview_step;

static bool decode(const encoded_image_t *encoded,media_image_t *image,bool keep_alpha)
{
    esp_err_t result=keep_alpha
        ? media_image_decode_alpha((uint8_t *)encoded->start,encoded->end-encoded->start,image)
        : media_image_decode((uint8_t *)encoded->start,encoded->end-encoded->start,image);
    if(result!=ESP_OK)ESP_LOGW("companion","PNG decode: %s",esp_err_to_name(result));
    return result==ESP_OK;
}

static void show_room(int id)
{
    if(id==room_id)return;
    media_image_t replacement;
    if(!decode(&rooms[id],&replacement,false))return;
    lv_image_set_src(background,NULL);
    lv_image_cache_drop(&room.descriptor);
    media_image_free(&room);
    room=replacement;room_id=id;
    lv_image_set_src(background,&room.descriptor);
    lv_image_set_pivot(background,0,0);
    lv_image_set_scale(background,480*256/room.descriptor.header.w);
    lv_obj_set_pos(background,0,-18);
    lv_label_set_text(room_label,room_names[id]);
    ESP_LOGI("companion","room=%d decoded=%u",id,(unsigned)room.descriptor.data_size);
}

static void show_pose(int id)
{
    if(current>=0 && frame_ids[current]==id)return;
    int slot=frame_ids[0]==id?0:frame_ids[1]==id?1:current==0?1:0;
    if(frame_ids[slot]!=id) {
        media_image_t replacement;
        if(!decode(&poses[id],&replacement,true))return;
        lv_image_cache_drop(&frames[slot].descriptor);
        media_image_free(&frames[slot]);
        frames[slot]=replacement;frame_ids[slot]=id;
    }
    current=slot;
    lv_image_set_src(person,&frames[slot].descriptor);
    lv_image_set_pivot(person,0,0);
    lv_image_set_scale(person,300);
    ESP_LOGI("companion","pose=%d cache=%d,%d",id,frame_ids[0],frame_ids[1]);
}

void assistant_scene_create(lv_obj_t *parent,lv_event_cb_t clicked)
{
    assistant_scene_close();
    root=lv_obj_create(parent);lv_obj_remove_style_all(root);
    lv_obj_set_pos(root,0,64);lv_obj_set_size(root,480,322);
    lv_obj_remove_flag(root,LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(root,clicked,LV_EVENT_CLICKED,NULL);
    background=lv_image_create(root);
    lv_obj_remove_flag(background,LV_OBJ_FLAG_CLICKABLE);
    lv_image_set_antialias(background,false);
    person=lv_image_create(root);
    lv_obj_remove_flag(person,LV_OBJ_FLAG_CLICKABLE);
    lv_image_set_antialias(person,false);
    room_label=lv_label_create(root);
    lv_obj_set_pos(room_label,20,8);
    lv_obj_set_style_text_font(room_label,&ui_font_chat,0);
    lv_obj_set_style_text_color(room_label,lv_color_hex(0xe5edf4),0);
    lv_obj_set_style_bg_color(room_label,lv_color_hex(0x172332),0);
    lv_obj_set_style_bg_opa(room_label,LV_OPA_80,0);
    lv_obj_set_style_pad_hor(room_label,10,0);lv_obj_set_style_pad_ver(room_label,4,0);
    lv_obj_set_style_radius(room_label,12,0);lv_label_set_text(room_label,"");
    next_update=0;
    assistant_scene_poll(ASSISTANT_VOICE_IDLE,ASSISTANT_EMOTION_NEUTRAL);
}

void assistant_scene_poll(assistant_voice_state_t voice,assistant_emotion_t emotion)
{
    if(!root || lv_obj_has_flag(root,LV_OBJ_FLAG_HIDDEN) ||
       lv_obj_has_flag(lv_obj_get_parent(root),LV_OBJ_FLAG_HIDDEN))return;
    uint64_t ms=esp_timer_get_time()/1000;
    if(ms<next_update)return;
    next_update=ms+100;
    // The firmware clock is UTC; the board's clock/settings use UTC+8.
    time_t now=time(NULL)+8*3600;struct tm local;gmtime_r(&now,&local);
    int scene=local.tm_year<124?1:local.tm_hour<5?3:local.tm_hour<9?0:
        local.tm_hour<17?1:local.tm_hour<20?2:3;
    int pose=emotion==ASSISTANT_EMOTION_HAPPY?2:emotion==ASSISTANT_EMOTION_SAD?3:
        emotion==ASSISTANT_EMOTION_SURPRISED?5:emotion==ASSISTANT_EMOTION_ANGRY?6:0;
    if(voice==ASSISTANT_VOICE_CONNECTING || voice==ASSISTANT_VOICE_WAITING)pose=4;
    else if(voice==ASSISTANT_VOICE_SPEAKING && (ms/900)%2==0)pose=1;
    else if(pose==0 && ms%5000>=4800)pose=7;
    if(preview_until>ms){scene=preview_step%4;pose=(preview_step/4)%8;}
    show_room(scene);show_pose(pose);
    int bob=((ms/700)%4==1 || (ms/700)%4==2)?1:0;
    lv_obj_set_pos(person,137,bob);
}

void assistant_scene_preview(void)
{
    if(!root)return;
    preview_step=(preview_until?preview_step+1:0)%32;
    preview_until=esp_timer_get_time()/1000+10000;
    next_update=0;
}
void assistant_scene_visible(bool visible)
{
    if(!root)return;
    if(visible)lv_obj_remove_flag(root,LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(root,LV_OBJ_FLAG_HIDDEN);
    next_update=0;
}

void assistant_scene_close(void)
{
    if(root)lv_obj_delete(root);
    root=background=person=room_label=NULL;
    lv_image_cache_drop(&room.descriptor);media_image_free(&room);
    for(int i=0;i<2;++i){lv_image_cache_drop(&frames[i].descriptor);media_image_free(&frames[i]);frame_ids[i]=-1;}
    current=room_id=-1;preview_until=next_update=0;preview_step=0;
}
