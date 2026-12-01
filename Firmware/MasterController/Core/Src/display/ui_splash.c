/**
  **********************************************************************************
  * START-UP SCREEN - DIGILOG CONSOLE (Master controller)
  **********************************************************************************
  * @file display/ui_splash.c
  * @brief See ui_splash.h. A black box over the whole screen with the DIGILOG logo in the middle and
  *        FIRMWARE_VERSION small in the bottom-right corner, like the buckets' start-up picture. The logo
  *        is an 8-bit alpha image drawn from the box's own draw event (the image widget is off in
  *        lv_conf.h); the logo and the version fade together. Deleted when done, so it costs no LVGL heap
  *        afterwards.
  **********************************************************************************
*/

#include "display/ui_splash.h"
#include "display/digilog_logo.h"
#include "FreeRTOS_apps/bucket_link.h"
#include "control_integration/control_interface.h"
#include "CONFIG.h"
#include "FreeRTOS.h"
#include "task.h"
#include "lvgl.h"
#include <stdio.h>

#define SCREEN_W 1024
#define SCREEN_H 600

#define C_VERSION 0xB4B4B4 // the version: light grey, as on the buckets

static struct
{
    lv_obj_t *box;     // black, over everything
    lv_obj_t *logo;    // an empty object the logo is drawn into
    lv_obj_t *version;
    TickType_t start;  // when it started fading in
    TickType_t out_at; // when it started fading out (0: not yet)
    bool fading_out;
    bool active;
    lv_opa_t opa;      // the logo's and the version's opacity now
} s;

static void draw_logo (lv_event_t *e)
{
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(lv_event_get_current_target_obj(e), &a);
    lv_draw_image_dsc_t d;
    lv_draw_image_dsc_init(&d);
    d.src = &digilog_logo;
    d.recolor = lv_color_hex(0xFFFFFF); // an alpha-only image is drawn in this colour
    d.recolor_opa = LV_OPA_COVER;
    d.opa = s.opa;
    if (s.opa > LV_OPA_MIN) lv_draw_image(layer, &d, &a);
}

static void set_opa (lv_opa_t opa)
{
    if (opa == s.opa) return;
    s.opa = opa;
    lv_obj_invalidate(s.logo);
    lv_obj_set_style_text_opa(s.version, opa, 0);
}

/** The master's first look for the buckets is over: each has answered, or has been given up as unplugged */
static bool buckets_settled (void)
{
    for (uint8_t b = 0; b < BUCKET_COUNT; b++)
    {
        const bucket_status_t st = bucket_link_status(b);
        if (st == BUCKET_ASKING || st == BUCKET_CONNECTING) return false;
    }
    return true;
}

void ui_splash_create (void)
{
    lv_obj_t *scr = lv_screen_active();

    s.box = lv_obj_create(scr); // created last: over the mixes screen and its alert box
    lv_obj_remove_style_all(s.box);
    lv_obj_set_style_bg_color(s.box, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s.box, LV_OPA_COVER, 0);
    lv_obj_set_pos(s.box, 0, 0);
    lv_obj_set_size(s.box, SCREEN_W, SCREEN_H);
    lv_obj_set_scrollable(s.box, false);

    s.logo = lv_obj_create(s.box);
    lv_obj_remove_style_all(s.logo);
    lv_obj_set_size(s.logo, (int32_t)digilog_logo.header.w, (int32_t)digilog_logo.header.h);
    lv_obj_align(s.logo, LV_ALIGN_CENTER, 0, -10);
    lv_obj_add_event_cb(s.logo, draw_logo, LV_EVENT_DRAW_MAIN, NULL);

    s.version = lv_label_create(s.box);
    lv_obj_set_style_text_font(s.version, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s.version, lv_color_hex(C_VERSION), 0);
    lv_label_set_text(s.version, FIRMWARE_VERSION);
    lv_obj_align(s.version, LV_ALIGN_BOTTOM_RIGHT, -12, -10);

    s.opa = LV_OPA_COVER;
    set_opa(LV_OPA_TRANSP); // fades in from nothing
    s.start = xTaskGetTickCount();
    s.out_at = 0;
    s.fading_out = false;
    s.active = true;
}

bool ui_splash_update (void)
{
    if (!s.active) return false;

    // the knob and the buttons under the screen do nothing meanwhile (thrown away, not kept for the mixes screen)
    screen_input_t in;
    control_take_screen_input(&in);

    const TickType_t now = xTaskGetTickCount();
    if (!s.fading_out)
    {
        const uint32_t t = (uint32_t)(now - s.start) * portTICK_PERIOD_MS;
        set_opa(t >= SPLASH_FADE_IN_MS ? LV_OPA_COVER : (lv_opa_t)(t * 255U / SPLASH_FADE_IN_MS));
        if ((t >= SPLASH_MIN_MS && buckets_settled()) || t >= SPLASH_MAX_MS)
        {
            s.fading_out = true;
            s.out_at = now;
        }
        return true;
    }

    const uint32_t o = (uint32_t)(now - s.out_at) * portTICK_PERIOD_MS;
    if (o < SPLASH_FADE_OUT_MS)
    {
        set_opa((lv_opa_t)(255U - o * 255U / SPLASH_FADE_OUT_MS));
        return true;
    }
    lv_obj_delete(s.box); // the logo and the version go with it
    s.box = s.logo = s.version = NULL;
    s.active = false;
    printf("\r\nStart-up screen done (%lu ms)\r\n", (unsigned long)((uint32_t)(now - s.start) * portTICK_PERIOD_MS));
    return false;
}
